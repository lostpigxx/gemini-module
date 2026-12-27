#!/usr/bin/env tclsh
#
# TCL integration tests for the gemini_queue module (Redis 7 & Valkey 9).
# Usage: tclsh queue_test.tcl [path/to/gemini_queue.so]

package require Tcl 8.5

proc redis_connect {host port} {
  set fd [socket $host $port]
  fconfigure $fd -translation binary -buffering full
  return $fd
}

proc redis_read_reply_typed {fd} {
  gets $fd line
  set type [string index $line 0]
  set data [string trimright [string range $line 1 end] "\r"]

  switch $type {
    "+" { return [list "+" $data] }
    "-" { error $data }
    ":" { return [list ":" $data] }
    "," { return [list "," $data] }
    "#" { return [list "#" $data] }
    "_" { return [list "_" "(nil)"] }
    "$" {
      set len $data
      if {$len == -1} { return [list "$" "(nil)"] }
      set payload [read $fd [expr {$len + 2}]]
      return [list "$" [string range $payload 0 end-2]]
    }
    "*" {
      set count $data
      if {$count == -1} { return [list "*" "(nil)"] }
      set result {}
      for {set i 0} {$i < $count} {incr i} {
        lappend result [lindex [redis_read_reply_typed $fd] 1]
      }
      return [list "*" $result]
    }
    "%" {
      set count [expr {$data * 2}]
      set result {}
      for {set i 0} {$i < $count} {incr i} {
        lappend result [lindex [redis_read_reply_typed $fd] 1]
      }
      return [list "%" $result]
    }
    default {
      error "Unknown reply type: $type ($line)"
    }
  }
}

proc redis_send_raw {fd args} {
  set cmd "*[llength $args]\r\n"
  foreach arg $args {
    append cmd "\$[string length $arg]\r\n$arg\r\n"
  }
  puts -nonewline $fd $cmd
  flush $fd
}

proc redis_command {fd args} {
  redis_send_raw $fd {*}$args
  return [lindex [redis_read_reply_typed $fd] 1]
}

proc kv_get {flat key} {
  for {set i 0} {$i < [llength $flat]} {incr i 2} {
    if {[lindex $flat $i] eq $key} {
      return [lindex $flat [expr {$i + 1}]]
    }
  }
  error "Key '$key' not found in: $flat"
}

proc find_free_port {} {
  set s [socket -server {} 0]
  set port [lindex [fconfigure $s -sockname] 2]
  close $s
  return $port
}

proc find_redis_bin {} {
  foreach env_key {VALKEY_SERVER_BIN REDIS_SERVER_BIN REDIS_SERVER} {
    if {[info exists ::env($env_key)] && $::env($env_key) ne ""} {
      return $::env($env_key)
    }
  }
  if {![catch {exec which valkey-server} path]} {
    return $path
  }
  error "valkey-server not found in PATH"
}

proc start_server {bin mod_path port dir extra_args} {
  set cmd [list $bin --port $port --dir $dir --save "" --enable-debug-command yes --loadmodule $mod_path --daemonize no]
  foreach a $extra_args { lappend cmd $a }
  set pid [exec {*}$cmd >& "$dir/server.log" &]
  for {set i 0} {$i < 50} {incr i} {
    if {![catch {set fd [redis_connect 127.0.0.1 $port]}]} {
      if {![catch {redis_command $fd PING}]} {
        close $fd
        return $pid
      }
      close $fd
    }
    after 100
  }
  error "Server failed to start on port $port (see $dir/server.log)"
}

proc stop_server {pid} {
  catch {exec kill $pid}
  for {set i 0} {$i < 30} {incr i} {
    if {[catch {exec kill -0 $pid}]} { break }
    after 50
  }
}

set ::passed 0
set ::failed 0

proc test_assert {name body} {
  if {[catch {uplevel 1 $body} err]} {
    puts "  \[FAIL\] $name: $err"
    incr ::failed
  } else {
    puts "  \[PASS\] $name"
    incr ::passed
  }
}

proc assert_eq {actual expected {msg ""}} {
  if {$actual ne $expected} {
    error "Assertion failed ($msg): expected '$expected', got '$actual'"
  }
}

proc assert_true {cond {msg ""}} {
  if {![uplevel 1 [list expr $cond]]} {
    error "Assertion failed ($msg): $cond"
  }
}

proc check_persistence_metric {fd field} {
  set pattern [format {%s:([0-9]+)} $field]
  assert_true {[regexp $pattern [redis_command $fd INFO persistence] -> server_count]} "server $field exists"
  assert_true {[regexp $pattern [redis_command $fd INFO GeminiQueue] -> module_count]} "module $field exists"
  assert_true {$server_count > 0 && $module_count == $server_count} "$field matches the server"
}

set mod_path [expr {[llength $argv] >= 1 ? [lindex $argv 0] : "./build/gemini_queue.so"}]
set mod_path [file normalize $mod_path]
set bin [find_redis_bin]
set port [find_free_port]
set tmpdir "/tmp/gemini_queue_test_[pid]_$port"
file mkdir $tmpdir

puts "=== GeminiQueue TCL Integration Tests ==="
puts "Module: $mod_path"
puts "Server: $bin (port $port)"

set pid [start_server $bin $mod_path $port $tmpdir [list --GeminiQueue.tick-interval-ms 25]]
set fd [redis_connect 127.0.0.1 $port]

test_assert "Timer charges an entire DAG cascade and rotates overdue queues across databases" {
  set key "timer\x00cascade"
  set old_limit [lindex [redis_command $fd CONFIG GET GeminiQueue.tick-batch-limit] 1]
  set queues {1 {a c} 0 b}
  set timer_fd [redis_connect 127.0.0.1 $port]
  set timer_failed [catch {
    redis_command $timer_fd CONFIG SET GeminiQueue.tick-batch-limit 2
    # All leases are overdue when EXEC returns. Each parent and its two children
    # cost three units, so DB 0 must run between DB 1's two groups.
    redis_command $timer_fd MULTI
    foreach {db roots} $queues {
      redis_command $timer_fd SELECT $db
      foreach root $roots {
        redis_command $timer_fd Q.ENQUEUE $key p ID $root MAX_ATTEMPTS 1 NOW 1
        foreach suffix {1 2} {
          redis_command $timer_fd Q.ENQUEUE $key c ID $root$suffix DEPENDS_ON 1 $root NOW 1
        }
      }
      redis_command $timer_fd Q.DEQUEUE $key COUNT [llength $roots] LEASE_TTL 100 NOW 1
    }
    redis_command $timer_fd EXEC

    # Compare the actual tick timestamps, independent of how many timer periods elapse between polls.
    set timestamps {}
    foreach {db roots} $queues {
      redis_command $timer_fd SELECT $db
      for {set i 0} {$i < 100} {incr i} {
        if {[kv_get [redis_command $timer_fd Q.INFO $key] dead] == 3 * [llength $roots]} { break }
        after 20
      }
      foreach root $roots {
        foreach suffix {{} 1 2} {
          set id $root$suffix
          dict set timestamps $id [kv_get [redis_command $timer_fd Q.GET $key $id] completed_at_ms]
        }
      }
    }
  } err opts]
  # Closing this connection also discards a partial MULTI or unread EXEC replies.
  catch {close $timer_fd}
  redis_command $fd CONFIG SET GeminiQueue.tick-batch-limit $old_limit
  foreach db {1 0} {
    redis_command $fd SELECT $db
    redis_command $fd DEL $key
  }
  if {$timer_failed} { return -options $opts $err }

  set previous 0
  foreach root {a b c} {
    set timestamp [dict get $timestamps $root]
    assert_true {$timestamp > $previous} "one cascade per round in order a, b, c ($timestamps)"
    foreach suffix {1 2} {
      assert_eq [dict get $timestamps $root$suffix] $timestamp "atomic cascade for $root"
    }
    set previous $timestamp
  }
}

# 1. Basic Enqueue / Dequeue / Ack / Get / Info
test_assert "Basic Q.ENQUEUE + Q.DEQUEUE + Q.ACK + Q.GET + Q.INFO" {
  set r [redis_command $fd Q.ENQUEUE q1 "hello world" PRIORITY 5]
  set jid [kv_get $r id]
  assert_eq $jid "j1" "auto id"
  assert_eq [kv_get $r state] "READY" "initial state"
  assert_eq [kv_get $r duplicate] 0 "not dup"

  set jobs [redis_command $fd Q.DEQUEUE q1 WORKER w1 LEASE_TTL 5000]
  assert_eq [llength $jobs] 1 "1 job dequeued"
  set j0 [lindex $jobs 0]
  assert_eq [kv_get $j0 id] "j1" "id"
  assert_eq [kv_get $j0 payload] "hello world" "payload"
  set lid [kv_get $j0 lease_id]
  assert_true {$lid > 0} "lease_id > 0"

  # Wrong lease rejected
  assert_true {[catch {redis_command $fd Q.ACK q1 j1 LEASE [expr {$lid + 99}]}]} "lease mismatch"

  # Correct ACK with result
  set ack [redis_command $fd Q.ACK q1 j1 LEASE $lid RESULT "{\"tokens\":42}"]
  assert_eq [kv_get $ack ok] 1 "ack ok"

  set g [redis_command $fd Q.GET q1 j1]
  assert_eq [kv_get $g state] "COMPLETED" "completed state"
  assert_eq [kv_get $g result] "{\"tokens\":42}" "stored result"

  set info [redis_command $fd Q.INFO q1]
  assert_eq [kv_get $info completed] 1 "completed count"
  assert_eq [kv_get $info active] 0 "active count"
}

test_assert "Q.ENQUEUE repeated options, counted keyword IDs and zero defaults" {
  foreach parent {NOW MAX} {
    redis_command $fd Q.ENQUEUE q_options p ID $parent
  }
  set job [redis_command $fd Q.ENQUEUE q_options x id initial ID final priority 2147483647 PRIORITY -2147483648 \
    MAX_ATTEMPTS 1000000 backoff fixed 4 max 11 BACKOFF exp 7 LEASE_TTL 1 LEASE_TTL 0 \
    DEPENDS_ON 1 NOW depends_on 2 MAX NOW DEPENDS_ON 0 ON_DEP_FAIL fail on_dep_fail ignore \
    DEDUP_TTL 10 DEDUP_KEY dk DEDUP_TTL 0 DELAY 3 KEEP_COMPLETED 0 NOW 7 NOW 0]
  assert_eq [kv_get $job id] final
  set snapshot [redis_command $fd Q.GET q_options final]
  foreach {field expected} {
    state PENDING priority -2147483648 max_attempts 1000000 backoff_type EXP backoff_base_ms 7
    backoff_max_ms 11 lease_ttl_ms 30000 deps {NOW MAX} pending_deps 2 on_dep_fail IGNORE
    created_at_ms 0 delay_ms 3 dedup_key dk
  } {
    assert_eq [kv_get $snapshot $field] $expected $field
  }
  set before [redis_command $fd DEBUG DIGEST-VALUE q_options]
  set dup [redis_command $fd Q.ENQUEUE q_options x DEDUP_KEY dk ID final DEPENDS_ON 1 missing NOW 101]
  assert_eq [kv_get $dup duplicate] 1 "dedup precedes ID and parent checks"
  assert_eq [redis_command $fd DEBUG DIGEST-VALUE q_options] $before "dedup is not a write"
  redis_command $fd DEL q_options
}

test_assert "Q.ENQUEUE error priority, truncation and rollback" {
  redis_command $fd Q.ENQUEUE q_existing root ID root
  set before [redis_command $fd DEBUG DIGEST-VALUE q_existing]
  foreach {options expected} {
    {ID}                                {ERR syntax error: missing ID value}
    {ID {} ID good}                     {ERR ID cannot be empty}
    {PRIORITY 2147483648}               {ERR invalid PRIORITY}
    {PRIORITY -2147483649}              {ERR invalid PRIORITY}
    {DELAY -1 NOW bad}                  {ERR invalid DELAY}
    {MAX_ATTEMPTS 0}                    {ERR invalid MAX_ATTEMPTS}
    {MAX_ATTEMPTS 1000001}              {ERR invalid MAX_ATTEMPTS}
    {BACKOFF bad}                       {ERR syntax error: BACKOFF requires type and base}
    {BACKOFF bad -1}                    {ERR invalid BACKOFF type}
    {BACKOFF FIXED -1}                  {ERR invalid BACKOFF base_ms}
    {BACKOFF EXP 4 MAX}                 {ERR invalid BACKOFF MAX}
    {BACKOFF NONE 0 MAX -1}             {ERR invalid BACKOFF MAX}
    {LEASE_TTL -1}                      {ERR invalid LEASE_TTL}
    {DEDUP_KEY}                         {ERR syntax error: missing DEDUP_KEY value}
    {DEDUP_KEY {}}                      {ERR DEDUP_KEY cannot be empty}
    {DEDUP_TTL -1}                      {ERR invalid DEDUP_TTL}
    {DEDUP_TTL 1}                       {ERR DEDUP_TTL requires DEDUP_KEY}
    {DEDUP_TTL 1 bad}                   {ERR syntax error in Q.ENQUEUE}
    {DEPENDS_ON 2 NOW}                  {ERR invalid DEPENDS_ON count}
    {ON_DEP_FAIL}                       {ERR missing ON_DEP_FAIL value}
    {ON_DEP_FAIL bad}                   {ERR invalid ON_DEP_FAIL policy}
    {KEEP_COMPLETED 2}                  {ERR invalid KEEP_COMPLETED (expected 0 or 1)}
    {EVICT_TERMINALS 10000001}          {ERR invalid EVICT_TERMINALS}
    {NOW}                               {ERR invalid NOW}
    {ID self DEPENDS_ON 1 self}         {QDEPCYCLE dependency cycle detected}
    {DEPENDS_ON 1 missing}              {QDEPNOTFOUND dependency job not found}
  } {
    foreach key {q_empty q_existing} {
      assert_true {[catch {redis_command $fd Q.ENQUEUE $key p {*}$options} msg]} "$options rejected"
      assert_eq $msg $expected "$options on $key"
    }
  }
  assert_eq [redis_command $fd EXISTS q_empty] 0 "no orphan on failure"
  assert_eq [redis_command $fd DEBUG DIGEST-VALUE q_existing] $before "failed command leaves state intact"
  assert_eq [kv_get [redis_command $fd Q.ENQUEUE q_existing p DEDUP_TTL 0] id] j1 "no auto ID consumed"
  redis_command $fd DEL q_existing
}

# 2. Priority + FIFO tie-breaking + batch COUNT
test_assert "Priority ordering and FIFO tie-break" {
  redis_command $fd Q.ENQUEUE q_prio p_low1 ID low1 PRIORITY 1
  redis_command $fd Q.ENQUEUE q_prio p_hi1 ID hi1 PRIORITY 20
  redis_command $fd Q.ENQUEUE q_prio p_mid ID mid PRIORITY 10
  redis_command $fd Q.ENQUEUE q_prio p_hi2 ID hi2 PRIORITY 20

  set batch [redis_command $fd Q.DEQUEUE q_prio COUNT 4 WORKER w]
  assert_eq [llength $batch] 4 "batch size 4"
  assert_eq [kv_get [lindex $batch 0] id] "hi1" "1st"
  assert_eq [kv_get [lindex $batch 1] id] "hi2" "2nd"
  assert_eq [kv_get [lindex $batch 2] id] "mid" "3rd"
  assert_eq [kv_get [lindex $batch 3] id] "low1" "4th"
}

# 3. Real background timer promoting DELAYED job & reclaiming expired ACTIVE lease
test_assert "Background timer auto-promotes DELAYED job and reclaims expired lease" {
  set r [redis_command $fd Q.ENQUEUE q_timer "delayed_payload" ID d1 DELAY 120 LEASE_TTL 120 MAX_ATTEMPTS 2]
  assert_eq [kv_get $r state] "DELAYED" "initially delayed"
  assert_eq [llength [redis_command $fd Q.DEQUEUE q_timer]] 0 "not ready yet"

  # Wait for timer (tick-interval-ms=25) to promote d1 -> READY
  set promoted 0
  for {set i 0} {$i < 20} {incr i} {
    after 40
    set info [redis_command $fd Q.INFO q_timer]
    if {[kv_get $info ready] == 1} {
      set promoted 1
      break
    }
  }
  assert_true $promoted "timer promoted delayed job"

  # Dequeue attempt 1 and let lease expire without ACK
  set d1 [redis_command $fd Q.DEQUEUE q_timer]
  assert_eq [llength $d1] 1 "dequeued attempt 1"
  assert_eq [kv_get [lindex $d1 0] attempts] 1 "attempts 1"

  # Wait for timer to reclaim expired lease -> READY
  set reclaimed 0
  for {set i 0} {$i < 20} {incr i} {
    after 40
    set info [redis_command $fd Q.INFO q_timer]
    if {[kv_get $info ready] == 1} {
      set reclaimed 1
      break
    }
  }
  assert_true $reclaimed "timer reclaimed expired lease"

  # Dequeue attempt 2 and let it expire -> DEAD (max_attempts=2)
  set d2 [redis_command $fd Q.DEQUEUE q_timer]
  assert_eq [kv_get [lindex $d2 0] attempts] 2 "attempts 2"

  set dead 0
  for {set i 0} {$i < 20} {incr i} {
    after 40
    set info [redis_command $fd Q.INFO q_timer]
    if {[kv_get $info dead] == 1} {
      set dead 1
      break
    }
  }
  assert_true $dead "timer dead-lettered exhausted job"
}

# Synthetic future base timestamp for deterministic NOW tests so 25ms real-clock background timer never interferes
set base_now [expr {[clock milliseconds] + 600000}]

# 4. NACK + Exp Backoff + RENEW + DLQ operations
test_assert "Q.NACK, Q.RENEW, Q.DLQ.LIST, Q.DLQ.REPLAY, Q.DLQ.PURGE" {
  set t0 $base_now
  redis_command $fd Q.ENQUEUE q_dlq "work" ID job1 MAX_ATTEMPTS 3 BACKOFF EXP 200 MAX 1000 NOW $t0
  set dq [redis_command $fd Q.DEQUEUE q_dlq NOW $t0]
  set lid [kv_get [lindex $dq 0] lease_id]

  set new_exp [redis_command $fd Q.RENEW q_dlq job1 LEASE $lid TTL 5000 NOW [expr {$t0 + 500}]]
  assert_eq $new_exp [expr {$t0 + 5500}] "renewed expiry"

  set nr [redis_command $fd Q.NACK q_dlq job1 LEASE $lid ERROR "upstream 503" NOW [expr {$t0 + 600}]]
  assert_eq [kv_get $nr state] "DELAYED" "backed off"
  assert_eq [kv_get $nr next_visible_at_ms] [expr {$t0 + 800}] "exp backoff 200ms"

  set dq2 [redis_command $fd Q.DEQUEUE q_dlq NOW [expr {$t0 + 800}]]
  set lid2 [kv_get [lindex $dq2 0] lease_id]
  set nr2 [redis_command $fd Q.NACK q_dlq job1 LEASE $lid2 ERROR "fatal" DEAD NOW [expr {$t0 + 850}]]
  assert_eq [kv_get $nr2 state] "DEAD" "forced dead"

  set dlq [redis_command $fd Q.DLQ.LIST q_dlq OFFSET 0 COUNT 10]
  assert_eq [llength $dlq] 1 "dlq len 1"
  assert_eq [kv_get [lindex $dlq 0] last_error] "fatal" "dlq error"

  assert_eq [redis_command $fd Q.DLQ.REPLAY q_dlq ID job1 NOW [expr {$t0 + 1000}]] 1 "replayed 1"
  set dq3 [redis_command $fd Q.DEQUEUE q_dlq NOW [expr {$t0 + 1000}]]
  assert_eq [kv_get [lindex $dq3 0] attempts] 1 "attempts reset"

  redis_command $fd Q.NACK q_dlq job1 DEAD NOW [expr {$t0 + 1010}]
  assert_eq [redis_command $fd Q.DLQ.PURGE q_dlq] 1 "purged 1"
  assert_eq [llength [redis_command $fd Q.DLQ.LIST q_dlq]] 0 "dlq empty"
}

test_assert "Q.NACK rejects malformed options before key or lease checks without settling the job" {
  set t 4000000000000
  redis_command $fd SET q_nack_wrong text
  redis_command $fd Q.ENQUEUE q_nack_active p ID job NOW $t
  set job [lindex [redis_command $fd Q.DEQUEUE q_nack_active LEASE_TTL 100 NOW $t] 0]
  set deadline [kv_get $job lease_expire_at_ms]
  set digest [redis_command $fd DEBUG DIGEST-VALUE q_nack_active]
  foreach {options expected} {
    {LEASE}                           {ERR invalid LEASE id}
    {LEASE -1 ERROR}                  {ERR invalid LEASE id}
    {LEASE 9223372036854775808}       {ERR invalid LEASE id}
    {ERROR}                           {ERR missing ERROR message}
    {ERROR DEAD DELAY -1 DELAY 0}     {ERR invalid DELAY}
    {DEAD DELAY}                      {ERR invalid DELAY}
    {DELAY 9223372036854775808}       {ERR invalid DELAY}
    {NOW}                             {ERR invalid NOW}
    {NOW bad LEASE -1}                {ERR invalid NOW}
    {DEAD RESULT x}                   {ERR syntax error in Q.NACK}
  } {
    foreach key {q_nack_active q_nack_wrong q_nack_absent} {
      assert_true {[catch {redis_command $fd Q.NACK $key job {*}$options} msg]}
      assert_eq $msg $expected "$key $options"
    }
  }
  assert_true {[catch {redis_command $fd Q.NACK q_nack_active job LEASE 0 NOW $deadline} msg]}
  assert_eq $msg "QLEASEMISMATCH lease id mismatch" "explicit zero checks ownership before expiry"
  assert_true {[catch {redis_command $fd Q.NACK q_nack_active job DEAD NOW $deadline} msg]}
  assert_eq $msg "QLEASEEXPIRED lease expired" "omitting the lease does not bypass expiry"
  assert_eq [redis_command $fd DEBUG DIGEST-VALUE q_nack_active] $digest
  assert_eq [redis_command $fd EXISTS q_nack_absent] 0
  redis_command $fd DEL q_nack_wrong q_nack_active
}

test_assert "Q.DLQ.REPLAY validates tokens before selector conflicts and key type" {
  redis_command $fd SET q_replay_wrong text
  foreach {args expected} {
    {ID}                              {ERR missing ID value}
    {COUNT}                           {ERR invalid COUNT}
    {COUNT 0}                         {ERR invalid COUNT}
    {COUNT 100001}                    {ERR invalid COUNT}
    {DELAY}                           {ERR invalid DELAY}
    {NOW 9223372036854775808}         {ERR invalid NOW}
    {COUNT 1 ID x ID}                 {ERR missing ID value}
    {ID x COUNT 1 DELAY -1}           {ERR invalid DELAY}
    {ID x COUNT 1 NOW}                {ERR invalid NOW}
    {ID x COUNT 1 unknown}            {ERR syntax error in Q.DLQ.REPLAY}
    {ID x COUNT 1}                    {ERR ID and COUNT are mutually exclusive}
    {COUNT 1 ID count}                {ERR ID and COUNT are mutually exclusive}
  } {
    assert_true {[catch {redis_command $fd Q.DLQ.REPLAY q_replay_wrong {*}$args} msg]} $args
    assert_eq $msg $expected $args
  }
  assert_true {[catch {redis_command $fd Q.DLQ.REPLAY q_replay_wrong COUNT 100000} msg] &&
               [string match "WRONGTYPE*" $msg]} "valid selector reaches key lookup"
  assert_eq [redis_command $fd Q.DLQ.REPLAY q_replay_missing ID "" NOW -1] 0
  assert_eq [redis_command $fd EXISTS q_replay_missing] 0
  redis_command $fd DEL q_replay_wrong
}

test_assert "Q.DLQ.REPLAY distinguishes literal IDs, options and actual writes" {
  set t 4000000000000
  set key q_replay_options
  set binary "x\x00y"
  redis_command $fd Q.ENQUEUE $key root ID root NOW $t
  foreach id [list z a b c force count delay now ID $binary] {
    redis_command $fd Q.ENQUEUE $key child ID $id DEPENDS_ON 1 root NOW $t
  }
  redis_command $fd Q.CANCEL $key root NOW $t
  set other [redis_connect 127.0.0.1 $port]
  redis_command $fd WATCH $key
  assert_eq [redis_command $other Q.DLQ.REPLAY $key ID z force NOW $t] 0 "force is a literal ID"
  redis_command $fd MULTI
  redis_command $fd PING
  assert_eq [redis_command $fd EXEC] PONG "blocked parents do not invalidate WATCH"

  redis_command $fd WATCH $key
  assert_eq [redis_command $other Q.DLQ.REPLAY $key ID count force $binary $binary ID delay ID now ID ID \
    DELAY 0 FORCE delay 7 NOW 0 now $t] 6 "FORCE after DELAY is an option"
  redis_command $fd MULTI
  redis_command $fd PING
  assert_eq [redis_command $fd EXEC] "(nil)" "replay invalidates WATCH"
  close $other
  foreach id [list count force $binary delay now ID] {
    set job [redis_command $fd Q.GET $key $id]
    assert_eq [kv_get $job state] DELAYED
    assert_eq [kv_get $job visible_at_ms] [expr {$t+7}]
  }
  assert_eq [redis_command $fd Q.DLQ.REPLAY $key FORCE COUNT 100000 count 1 NOW $t] 1
  assert_eq [kv_get [redis_command $fd Q.GET $key z] state] READY "COUNT follows DLQ order"
  assert_eq [redis_command $fd Q.DLQ.REPLAY $key FORCE NOW $t] 1 "default count"
  assert_eq [redis_command $fd Q.DLQ.REPLAY $key FORCE ID c b c NOW $t] 2
  set jobs [redis_command $fd Q.DEQUEUE $key COUNT 4 NOW $t]
  assert_eq [llength $jobs] 4
  foreach job $jobs expected {z a c b} {
    assert_eq [kv_get $job id] $expected "COUNT follows DLQ order, ID follows request order"
  }
  redis_command $fd DEL $key
}

# 5. Deduplication + PAUSE/RESUME + CANCEL
test_assert "Deduplication, PAUSE/RESUME, and CANCEL" {
  set t0 $base_now
  set r1 [redis_command $fd Q.ENQUEUE q_dedup "a" ID j_a DEDUP_KEY k1 DEDUP_TTL 500 NOW $t0]
  assert_eq [kv_get $r1 duplicate] 0 "first not dup"
  set r2 [redis_command $fd Q.ENQUEUE q_dedup "b" ID j_b DEDUP_KEY k1 DEDUP_TTL 500 NOW [expr {$t0 + 200}]]
  assert_eq [kv_get $r2 duplicate] 1 "second is dup"
  assert_eq [kv_get $r2 id] "j_a" "returns original id"

  # Pause blocks dequeue
  assert_eq [redis_command $fd Q.PAUSE q_dedup] 1 "paused"
  assert_eq [llength [redis_command $fd Q.DEQUEUE q_dedup NOW [expr {$t0 + 300}]]] 0 "paused dequeue empty"
  assert_eq [redis_command $fd Q.RESUME q_dedup] 1 "resumed"

  set dq [redis_command $fd Q.DEQUEUE q_dedup NOW [expr {$t0 + 300}]]
  assert_eq [llength $dq] 1 "dequeued after resume"

  # Active cancel needs FORCE
  assert_true {[catch {redis_command $fd Q.CANCEL q_dedup j_a NOW [expr {$t0 + 310}]}]} "cancel active without force fails"
  set cr [redis_command $fd Q.CANCEL q_dedup j_a FORCE NOW [expr {$t0 + 310}]]
  assert_eq [kv_get $cr ok] 1 "force cancel ok"
}

# 6. DAG Dependencies & Failure Cascade (FAIL vs IGNORE)
test_assert "DAG Diamond workflow and ON_DEP_FAIL cascade" {
  set t0 $base_now
  redis_command $fd Q.ENQUEUE q_dag "stepA" ID A NOW $t0
  redis_command $fd Q.ENQUEUE q_dag "stepB" ID B DEPENDS_ON 1 A NOW $t0
  redis_command $fd Q.ENQUEUE q_dag "stepC" ID C DEPENDS_ON 1 A NOW $t0
  redis_command $fd Q.ENQUEUE q_dag "stepD" ID D DEPENDS_ON 2 B C NOW $t0

  set d1 [redis_command $fd Q.DEQUEUE q_dag COUNT 10 NOW $t0]
  assert_eq [llength $d1] 1 "only A ready"
  assert_eq [kv_get [lindex $d1 0] id] "A" "A dequeued"

  set ack_a [redis_command $fd Q.ACK q_dag A RESULT "outA" NOW [expr {$t0 + 10}]]
  assert_eq [kv_get $ack_a unblocked_ready] 2 "B and C unblocked"

  set d2 [redis_command $fd Q.DEQUEUE q_dag COUNT 10 NOW [expr {$t0 + 10}]]
  assert_eq [llength $d2] 2 "B and C dequeued"
  redis_command $fd Q.ACK q_dag B NOW [expr {$t0 + 20}]
  set ack_c [redis_command $fd Q.ACK q_dag C NOW [expr {$t0 + 30}]]
  assert_eq [kv_get $ack_c unblocked_ready] 1 "D unblocked"

  set d3 [redis_command $fd Q.DEQUEUE q_dag COUNT 10 NOW [expr {$t0 + 30}]]
  assert_eq [llength $d3] 1 "D dequeued"
  assert_eq [kv_get [lindex $d3 0] id] "D" "D id"

  # Cascade test
  redis_command $fd Q.ENQUEUE q_dag2 "root" ID R MAX_ATTEMPTS 1 NOW $t0
  redis_command $fd Q.ENQUEUE q_dag2 "fail_child" ID CF DEPENDS_ON 1 R ON_DEP_FAIL FAIL NOW $t0
  redis_command $fd Q.ENQUEUE q_dag2 "ignore_child" ID CI DEPENDS_ON 1 R ON_DEP_FAIL IGNORE NOW $t0

  redis_command $fd Q.DEQUEUE q_dag2 NOW $t0
  set nr [redis_command $fd Q.NACK q_dag2 R ERROR "crash" DEAD NOW [expr {$t0 + 10}]]
  assert_eq [kv_get $nr cascaded_dead] 1 "CF cascaded dead"
  assert_eq [kv_get $nr unblocked_ready] 1 "CI unblocked"
  assert_eq [kv_get [redis_command $fd Q.GET q_dag2 CF] state] "DEAD" "CF is DEAD"
  assert_eq [kv_get [redis_command $fd Q.GET q_dag2 CI] state] "READY" "CI is READY"
}

test_assert "Q.DEQUEUE rejects invalid options in order before opening the key" {
  redis_command $fd SET q_bad_type text
  redis_command $fd Q.ENQUEUE q_valid p
  set digest [redis_command $fd DEBUG DIGEST-VALUE q_valid]
  foreach {options expected} {
    {COUNT}                         {ERR invalid COUNT}
    {COUNT 0 COUNT 1}               {ERR invalid COUNT}
    {COUNT 10001 WORKER}            {ERR invalid COUNT}
    {LEASE_SEED 1}                  {ERR syntax error in Q.DEQUEUE}
    {WORKER}                        {ERR missing WORKER value}
    {LEASE_TTL 0}                   {ERR invalid LEASE_TTL}
    {BLOCK -1}                      {ERR invalid BLOCK timeout}
    {BLOCK 31536000001}             {ERR invalid BLOCK timeout}
    {MAX_COMPLETED 10000001}        {ERR invalid MAX_COMPLETED}
    {NOW}                           {ERR invalid NOW}
    {NOW bad COUNT 0}               {ERR invalid NOW}
    {WORKER w bogus}                {ERR syntax error in Q.DEQUEUE}
  } {
    foreach key {q_valid q_bad_type q_missing} {
      assert_true {[catch {redis_command $fd Q.DEQUEUE $key {*}$options} msg]} "reject $options"
      assert_eq $msg $expected "$key $options"
    }
  }
  assert_true {[catch {redis_command $fd Q.DEQUEUE q_bad_type COUNT 2} msg] && [string match "WRONGTYPE*" $msg]}
  assert_eq [redis_command $fd DEBUG DIGEST-VALUE q_valid] $digest "invalid options did not lease a job"
  assert_eq [redis_command $fd EXISTS q_missing] 0
  redis_command $fd DEL q_bad_type q_valid
}

test_assert "Q.DEQUEUE single, inline and larger batches preserve every view" {
  set t 4000000000000
  for {set i 1} {$i <= 130} {incr i} {
    redis_command $fd Q.ENQUEUE q_views payload$i NOW $t
  }
  set i 0
  foreach count {1 64 65} {
    set jobs [redis_command $fd Q.DEQUEUE q_views COUNT $count NOW $t]
    assert_eq [llength $jobs] $count
    foreach job $jobs {
      incr i
      assert_eq [kv_get $job id] j$i
      assert_eq [kv_get $job payload] payload$i
    }
  }
  redis_command $fd DEL q_views
}

test_assert "Q.DEQUEUE direct and resumed claims apply the same clock, batch, worker and retention" {
  set t 4000000000000
  set worker "owner\x00[string repeat x 90]"
  set options [list count 10000 COUNT 2 WORKER old worker $worker LEASE_TTL 1 lease_ttl 37 \
    MAX_COMPLETED 10000000 max_completed 0 NOW 0 now [expr {$t+10}]]
  foreach mode {direct resumed} {
    set key q_claim_$mode
    redis_command $fd Q.ENQUEUE $key p ID stale NOW $t
    redis_command $fd Q.CANCEL $key stale NOW $t
    redis_command $fd Q.ENQUEUE $key a ID first PRIORITY 3 NOW $t
    redis_command $fd Q.ENQUEUE $key b ID second NOW $t
    redis_command $fd Q.ENQUEUE $key c ID due DELAY 10 PRIORITY 7 NOW $t
    if {$mode eq "direct"} {
      set jobs [redis_command $fd Q.DEQUEUE $key {*}$options]
    } else {
      redis_command $fd Q.PAUSE $key
      set waiter [redis_connect 127.0.0.1 $port]
      set client [redis_command $waiter CLIENT ID]
      redis_send_raw $waiter Q.DEQUEUE $key BLOCK 31536000000 BLOCK 3000 {*}$options
      for {set retry 0} {$retry < 100} {incr retry} {
        if {[regexp {flags=[^ ]*b} [redis_command $fd CLIENT LIST ID $client]]} break
        after 10
      }
      assert_true {$retry < 100} "consumer actually blocked"
      redis_command $fd Q.RESUME $key
      set jobs [lindex [redis_read_reply_typed $waiter] 1]
      close $waiter
    }
    assert_eq [llength $jobs] 2 "$mode count"
    foreach job $jobs id {due first} {
      assert_eq [kv_get $job id] $id "$mode promotion and priority"
      assert_eq [kv_get $job lease_expire_at_ms] [expr {$t+47}] "$mode deadline"
      assert_eq [kv_get [redis_command $fd Q.GET $key $id] worker_id] $worker "$mode binary worker"
    }
    set first_id [kv_get [lindex $jobs 0] lease_id]
    assert_true {$first_id > 1 && [kv_get [lindex $jobs 1] lease_id] == $first_id + 1} "$mode lease sequence"
    assert_eq [kv_get [redis_command $fd Q.INFO $key] cancelled] 0 "$mode terminal eviction"
    assert_eq [kv_get [redis_command $fd Q.GET $key second] state] READY "$mode remaining job"
    redis_command $fd DEL $key
  }
}

# 7. Blocking Q.DEQUEUE (timeout, wakeup via ENQUEUE, wakeup via DAG ACK, wakeup via timer, MULTI/EXEC)
test_assert "Q.DEQUEUE BLOCK timeout, ENQUEUE/ACK/Timer wakeups, and MULTI non-blocking" {
  # Timeout returns empty
  set t0 [clock milliseconds]
  set empty [redis_command $fd Q.DEQUEUE q_block_timeout BLOCK 100]
  set dt [expr {[clock milliseconds] - $t0}]
  assert_eq [llength $empty] 0 "timeout returns empty"
  assert_true {$dt >= 80} "waited at least 80ms"

  # MULTI/EXEC must NOT block
  redis_command $fd MULTI
  redis_command $fd Q.DEQUEUE q_block_timeout BLOCK 5000
  set mres [redis_command $fd EXEC]
  assert_eq [llength [lindex $mres 0]] 0 "MULTI BLOCK returns empty immediately"

  # Wakeup via Q.ENQUEUE from second connection
  set fd_wait [redis_connect 127.0.0.1 $port]
  redis_send_raw $fd_wait Q.DEQUEUE q_blk BLOCK 3000 WORKER bw1
  after 80
  redis_command $fd Q.ENQUEUE q_blk "wake_payload" ID blk1
  set woken [lindex [redis_read_reply_typed $fd_wait] 1]
  assert_eq [llength $woken] 1 "woken by ENQUEUE"
  assert_eq [kv_get [lindex $woken 0] id] "blk1" "got blk1"
  assert_true {[kv_get [lindex $woken 0] lease_id] > 1} "blocked delivery seeds the lease sequence"

  # Wakeup via DAG Q.ACK unblocking child
  redis_command $fd Q.ENQUEUE q_blk "child_payload" ID blk_child DEPENDS_ON 1 blk1
  redis_send_raw $fd_wait Q.DEQUEUE q_blk BLOCK 3000 WORKER bw2
  after 80
  redis_command $fd Q.ACK q_blk blk1
  set woken2 [lindex [redis_read_reply_typed $fd_wait] 1]
  assert_eq [llength $woken2] 1 "woken by DAG ACK"
  assert_eq [kv_get [lindex $woken2 0] id] "blk_child" "got blk_child"

  # Wakeup via background timer promoting DELAYED job
  redis_command $fd Q.ENQUEUE q_blk_delay "timer_wake" ID d_wake DELAY 120
  redis_send_raw $fd_wait Q.DEQUEUE q_blk_delay BLOCK 3000 WORKER bw3
  set woken3 [lindex [redis_read_reply_typed $fd_wait] 1]
  assert_eq [llength $woken3] 1 "woken by background timer"
  assert_eq [kv_get [lindex $woken3 0] id] "d_wake" "got d_wake"
  close $fd_wait
}

# 8. COPY, DEBUG DIGEST, MEMORY USAGE, CONFIG, INFO, WRONGTYPE
test_assert "COPY, DEBUG DIGEST, MEMORY USAGE, CONFIG, INFO, WRONGTYPE" {
  assert_eq [redis_command $fd COPY q_dag q_dag_copy] 1 "COPY ok"
  set d1 [redis_command $fd DEBUG DIGEST-VALUE q_dag]
  set d2 [redis_command $fd DEBUG DIGEST-VALUE q_dag_copy]
  assert_eq $d1 $d2 "canonical digest matches after COPY"

  set mem [redis_command $fd MEMORY USAGE q_dag]
  assert_true {$mem > 0} "MEMORY USAGE > 0"

  redis_command $fd SET str_key "not_a_queue"
  assert_true {[catch {redis_command $fd Q.INFO str_key} err] && [string match "*WRONGTYPE*" $err]} "WRONGTYPE on Q.INFO"

  set cfg [redis_command $fd CONFIG GET GeminiQueue.max-jobs-per-key]
  assert_eq [lindex $cfg 1] "100000" "default config"
  assert_eq [redis_command $fd CONFIG SET GeminiQueue.max-jobs-per-key 50000] "OK" "config set"
  assert_eq [lindex [redis_command $fd CONFIG GET GeminiQueue.max-jobs-per-key] 1] "50000" "config updated"

  set info_str [redis_command $fd INFO GeminiQueue]
  assert_true {[string match "*enqueued:*" $info_str]} "INFO GeminiQueue has enqueued"
  assert_true {[string match "*blocked_waiters_served:*" $info_str]} "INFO GeminiQueue has blocked_waiters_served"
}

# 9. RDB persistence + Restart
test_assert "RDB SAVE and restart recovery with DEBUG DIGEST parity" {
  redis_command $fd Q.ENQUEUE q_persist "root_p" ID P1
  redis_command $fd Q.ENQUEUE q_persist "child_p" ID C1 DEPENDS_ON 1 P1
  set dp [redis_command $fd Q.DEQUEUE q_persist]
  redis_command $fd Q.ACK q_persist P1 LEASE [kv_get [lindex $dp 0] lease_id] RESULT "outP1"

  # Creating z before a makes a lexicographic restore distinguishable from creation order.
  redis_command $fd Q.ENQUEUE q_fifo p ID P
  redis_command $fd Q.ENQUEUE q_fifo p ID T
  foreach id {z a} {
    redis_command $fd Q.ENQUEUE q_fifo c ID $id DEPENDS_ON 2 P T
  }
  redis_command $fd Q.DEQUEUE q_fifo
  redis_command $fd Q.ACK q_fifo P
  set pre_digest [redis_command $fd DEBUG DIGEST-VALUE q_persist]
  redis_command $fd BGSAVE
  for {set retry 0} {$retry < 150} {incr retry} {
    set persistence [redis_command $fd INFO persistence]
    if {[string match "*rdb_bgsave_in_progress:0*" $persistence]} break
    after 20
  }
  assert_true {$retry < 150 && [string match "*rdb_last_bgsave_status:ok*" $persistence]} "BGSAVE finished"
  check_persistence_metric $fd rdb_saves
  assert_eq [redis_command $fd SAVE] "OK" "RDB SAVE"
  check_persistence_metric $fd rdb_saves
  close $fd
  stop_server $pid

  set pid [start_server $bin $mod_path $port $tmpdir [list --GeminiQueue.tick-interval-ms 25]]
  set fd [redis_connect 127.0.0.1 $port]
  set post_digest [redis_command $fd DEBUG DIGEST-VALUE q_persist]
  assert_eq $post_digest $pre_digest "digest preserved after RDB reload"
  assert_eq [kv_get [redis_command $fd Q.GET q_persist P1] result] "outP1" "result preserved"
  redis_command $fd Q.DEQUEUE q_fifo
  redis_command $fd Q.ACK q_fifo T
  set children [redis_command $fd Q.DEQUEUE q_fifo COUNT 2]
  assert_eq [kv_get [lindex $children 0] id] z "FIFO after restore"
  assert_eq [kv_get [lindex $children 1] id] a "second child after restore"
}

# 10. Pure-command multi-chunk AOF BGREWRITEAOF (Q.LOADCHUNK >64 KB, aof-use-rdb-preamble=no) + Restart
test_assert "Pure-command multi-chunk BGREWRITEAOF (>64 KB Q.LOADCHUNK) and AOF reload parity" {
  # Build a >130 KB queue to exercise >=3 Q.LOADCHUNK chunks on a single key during pure-command AOF rewrite & replay
  set big_payload [string repeat "x" 1200]
  for {set i 0} {$i < 100} {incr i} {
    redis_command $fd Q.ENQUEUE q_big_aof $big_payload ID "big_$i"
  }
  set pre_digest [redis_command $fd DEBUG DIGEST-VALUE q_big_aof]
  set pre_persist_digest [redis_command $fd DEBUG DIGEST-VALUE q_persist]
  assert_eq [redis_command $fd CONFIG SET aof-use-rdb-preamble no] "OK" "disable rdb preamble"
  assert_eq [redis_command $fd CONFIG SET appendonly yes] "OK" "enable aof"
  source [file join [file dirname [info script]] .. .. .. .. ci assert_aof.tcl]
  WaitForAof $fd 3000
  assert_eq [RewriteAof $fd 3000] "Background append only file rewriting started" "bgrewriteaof"
  check_persistence_metric $fd aof_rewrites
  # Appended commands use the propagated lease seed and dependency replay policy.
  set base 4000000000000
  redis_command $fd Q.ENQUEUE q_incr root ID P NOW $base
  redis_command $fd Q.ENQUEUE q_incr child ID C DEPENDS_ON 1 P NOW $base
  set dj [lindex [redis_command $fd Q.DEQUEUE q_incr NOW $base] 0]
  redis_command $fd Q.NACK q_incr P LEASE [kv_get $dj lease_id] DEAD NOW $base
  assert_eq [redis_command $fd Q.DLQ.REPLAY q_incr COUNT 2 NOW $base] 2
  set d2 [lindex [redis_command $fd Q.DEQUEUE q_incr LEASE_TTL 60000 NOW $base] 0]
  set incr_digest [redis_command $fd DEBUG DIGEST-VALUE q_incr]
  close $fd
  stop_server $pid
  assert_aof_chunks $tmpdir Q.LOADCHUNK q_big_aof 2

  # Delete dump.rdb so reload MUST come purely from multi-chunk Q.LOADCHUNK AOF commands
  file delete -force "$tmpdir/dump.rdb"
  set pid [start_server $bin $mod_path $port $tmpdir [list --appendonly yes --aof-use-rdb-preamble no --GeminiQueue.tick-interval-ms 25]]
  set fd [redis_connect 127.0.0.1 $port]
  assert_eq [redis_command $fd DEBUG DIGEST-VALUE q_big_aof] $pre_digest "multi-chunk >64KB digest preserved after pure AOF reload"
  assert_eq [redis_command $fd DEBUG DIGEST-VALUE q_persist] $pre_persist_digest "q_persist digest preserved after pure AOF reload"
  assert_eq [kv_get [redis_command $fd Q.INFO q_big_aof] ready] 100 "all 100 jobs restored from multi-chunk AOF"
  assert_eq [redis_command $fd DEBUG DIGEST-VALUE q_incr] $incr_digest "incremental AOF replay digest"
  assert_eq [kv_get [redis_command $fd Q.GET q_incr C] pending_deps] 1 "incremental AOF restored DAG"
  assert_eq [redis_command $fd Q.RENEW q_incr P LEASE [kv_get $d2 lease_id] NOW [expr {$base+1}]] [expr {$base+60001}]
  set mod_info [redis_command $fd INFO GeminiQueue]
  assert_true {[regexp {loadchunks_executed:([0-9]+)} $mod_info -> lc] && $lc >= 2} "multi-chunk Q.LOADCHUNK executed on AOF reload"
}

# 11. P0/P1/P2 Review Regression Suite (DEPENDS_ON overflow, orphan key, COPY/RENAME timer, inline-tick wakeup, DLQ validation)
test_assert "Review regressions: DEPENDS_ON overflow, orphan key, COPY/RENAME timer, inline wakeup" {
  # P0-1: signed overflow in DEPENDS_ON must return error, not SIGSEGV
  assert_true {[catch {redis_command $fd Q.ENQUEUE q_ovf "p" DEPENDS_ON 9223372036854775807}]} "DEPENDS_ON INT64_MAX rejected"
  # P0-5.2: failed enqueue on brand-new key must NOT leave an orphan empty key
  assert_true {[catch {redis_command $fd Q.ENQUEUE q_orphan "p" DEPENDS_ON 1 nonexistent}]} "missing dep rejected"
  assert_eq [redis_command $fd EXISTS q_orphan] 0 "no orphan key left after failed enqueue"

  # P2-3 & P2-4 & P2-5: validation checks
  assert_true {[catch {redis_command $fd Q.DLQ.REPLAY q_dag ID a COUNT 1}]} "ID and COUNT mutually exclusive"
  assert_true {[catch {redis_command $fd Q.DLQ.LIST q_dag OFFSET 4294967296}]} "OFFSET > UINT32_MAX rejected"
  assert_true {[catch {redis_command $fd Q.DEQUEUE q_dag BLOCK 9223372036854775807}]} "BLOCK > 1 year rejected"

  # P1-5: COPY and RENAME preserve timer auto-promotion of delayed jobs
  redis_command $fd Q.ENQUEUE q_ren_src "delayed_ren" ID r1 DELAY 120
  assert_eq [redis_command $fd COPY q_ren_src q_ren_copy] 1 "COPY delayed queue"
  assert_eq [redis_command $fd RENAME q_ren_src q_ren_dst] "OK" "RENAME delayed queue"
  set ok_copy 0
  set ok_ren 0
  for {set i 0} {$i < 25} {incr i} {
    after 40
    if {!$ok_copy && [kv_get [redis_command $fd Q.INFO q_ren_copy] ready] == 1} { set ok_copy 1 }
    if {!$ok_ren && [kv_get [redis_command $fd Q.INFO q_ren_dst] ready] == 1} { set ok_ren 1 }
    if {$ok_copy && $ok_ren} { break }
  }
  assert_true {$ok_copy && $ok_ren} "timer promoted delayed jobs after COPY and RENAME"

  # PR #94 Finding #1 & #9: short 1-char ID + empty-string key timer wakeup & RDB round-trip
  redis_command $fd Q.ENQUEUE q_short y ID x
  assert_eq [redis_command $fd SAVE] "OK" "RDB save short job"
  redis_command $fd Q.ENQUEUE "" "empty_key_delayed" ID e1 DELAY 100
  set fd_empty [redis_connect 127.0.0.1 $port]
  redis_send_raw $fd_empty Q.DEQUEUE "" BLOCK 3000 WORKER w_empty
  set woken_empty [lindex [redis_read_reply_typed $fd_empty] 1]
  assert_eq [llength $woken_empty] 1 "empty-string queue key woken by timer"
  assert_eq [kv_get [lindex $woken_empty 0] id] "e1" "got e1 from empty-string key"
  close $fd_empty

  # P1-1: non-blocking Q.DEQUEUE inline tick promoting >1 delayed jobs wakes blocked waiter
  redis_command $fd CONFIG SET GeminiQueue.tick-interval-ms 500
  redis_command $fd Q.ENQUEUE q_wake2 "m1" ID m1 DELAY 80
  redis_command $fd Q.ENQUEUE q_wake2 "m2" ID m2 DELAY 80
  set fd_blk2 [redis_connect 127.0.0.1 $port]
  redis_send_raw $fd_blk2 Q.DEQUEUE q_wake2 COUNT 1 BLOCK 3000 WORKER bw_extra
  after 120
  # Non-blocking dequeue takes 1 job and promotes both -> must wake fd_blk2 for the 2nd!
  set nb [redis_command $fd Q.DEQUEUE q_wake2 COUNT 1 WORKER nb_w]
  assert_eq [llength $nb] 1 "non-blocking got 1"
  set blk_got [lindex [redis_read_reply_typed $fd_blk2] 1]
  assert_eq [llength $blk_got] 1 "blocked waiter woken for 2nd promoted job"
  close $fd_blk2
  # PR #94 Round-2 regressions: Q.DLQ.PURGE COUNT 0, non-positive DEDUP_TTL expiry, keyword ID replay, MOVE timer, empty-key COPY & RDB reload
  redis_command $fd Q.ENQUEUE q_r2 "d1" ID count MAX_ATTEMPTS 1
  redis_command $fd Q.ENQUEUE q_r2 "d2" ID delay MAX_ATTEMPTS 1
  redis_command $fd Q.ENQUEUE q_r2 "d3" ID now MAX_ATTEMPTS 1
  set r2dq [redis_command $fd Q.DEQUEUE q_r2 COUNT 3]
  redis_command $fd Q.NACK q_r2 count DEAD
  redis_command $fd Q.NACK q_r2 delay DEAD
  redis_command $fd Q.NACK q_r2 now DEAD
  # Explicit COUNT 0 must return 0 and keep all 3 dead jobs
  assert_eq [redis_command $fd Q.DLQ.PURGE q_r2 COUNT 0] 0 "PURGE COUNT 0 returns 0"
  assert_eq [kv_get [redis_command $fd Q.INFO q_r2] dead] 3 "PURGE COUNT 0 preserves all dead jobs"
  # Keyword-named IDs can be replayed unambiguously
  assert_eq [redis_command $fd Q.DLQ.REPLAY q_r2 ID count] 1 "replay job named count"
  assert_eq [redis_command $fd Q.DLQ.REPLAY q_r2 ID delay ID now] 2 "replay jobs named delay and now"
  assert_eq [kv_get [redis_command $fd Q.INFO q_r2] ready] 3 "all 3 keyword-named jobs ready"

  # Non-positive explicit DEDUP_TTL expiry rejected
  assert_true {[catch {redis_command $fd Q.ENQUEUE q_r2 "x" DEDUP_KEY k DEDUP_TTL 1 NOW -2}]} "expire=-1 rejected"
  assert_true {[catch {redis_command $fd Q.ENQUEUE q_r2 "x" DEDUP_KEY k DEDUP_TTL 2 NOW -2}]} "expire=0 rejected"

  # Cross-DB MOVE preserves timer tracking: verify via read-only Q.INFO polling (no Q.DEQUEUE inline tick)
  redis_command $fd CONFIG SET GeminiQueue.tick-interval-ms 25
  redis_command $fd Q.ENQUEUE q_move "mv_payload" ID mv1 DELAY 120
  assert_eq [redis_command $fd MOVE q_move 1] 1 "MOVE to DB 1"
  set fd_db1 [redis_connect 127.0.0.1 $port]
  redis_command $fd_db1 SELECT 1
  set ok_move 0
  for {set i 0} {$i < 30} {incr i} {
    after 40
    if {[kv_get [redis_command $fd_db1 Q.INFO q_move] ready] == 1} {
      set ok_move 1
      break
    }
  }
  assert_true {$ok_move} "moved queue in DB 1 promoted to READY by timer (read-only Q.INFO poll)"
  set dq_mv [redis_command $fd_db1 Q.DEQUEUE q_move COUNT 1 WORKER w_db1]
  assert_eq [llength $dq_mv] 1 "dequeued mv1 in DB 1"
  assert_eq [kv_get [lindex $dq_mv 0] id] "mv1" "got mv1 in DB 1"
  close $fd_db1

  # Empty-string queue key COPY (as destination) + RDB restart reload: verify via read-only Q.INFO polling
  redis_command $fd DEL ""
  redis_command $fd Q.ENQUEUE q_src_for_empty "empty_copy_payload" ID ec1 DELAY 120
  assert_eq [redis_command $fd COPY q_src_for_empty ""] 1 "COPY to empty-string key"
  set ok_ecopy 0
  for {set i 0} {$i < 30} {incr i} {
    after 40
    if {[kv_get [redis_command $fd Q.INFO ""] ready] == 1} {
      set ok_ecopy 1
      break
    }
  }
  assert_true {$ok_ecopy} "empty-string key promoted to READY by timer after COPY (read-only Q.INFO poll)"

  redis_command $fd DEL ""
  redis_command $fd Q.ENQUEUE "" "empty_rdb_payload" ID er1 DELAY 250
  assert_eq [redis_command $fd SAVE] "OK" "RDB save empty key"
  # Restart server (RDB only) and verify empty-string key promotes via timer (read-only Q.INFO poll)
  close $fd
  stop_server $pid
  file delete -force "$tmpdir/appendonlydir" "$tmpdir/appendonly.aof"
  set pid [start_server $bin $mod_path $port $tmpdir [list --GeminiQueue.tick-interval-ms 25]]
  set fd [redis_connect 127.0.0.1 $port]
  set ok_erdb 0
  for {set i 0} {$i < 40} {incr i} {
    after 40
    if {[kv_get [redis_command $fd Q.INFO ""] ready] == 1} {
      set ok_erdb 1
      break
    }
  }
  assert_true {$ok_erdb} "empty-string key promoted to READY by timer after RDB restart (read-only Q.INFO poll)"
}

# 12. PR #94 Round-3 regressions: multi-queue RR, single-step lease priority, reused-ID dedup state, DAG delayed metrics
test_assert "Round-3 regressions: multi-queue RR, LIMIT 1 lease priority, reused-ID dedup, failed-parent delayed metrics" {
  # P1-1: 120 due queues with tick-batch-limit=32 and tick-interval-ms=25 must ALL get ready>=1 quickly (4 ticks ~100ms)
  redis_command $fd CONFIG SET GeminiQueue.tick-batch-limit 32
  redis_command $fd CONFIG SET GeminiQueue.tick-interval-ms 25
  for {set j 0} {$j < 5} {incr j} {
    redis_command $fd Q.ENQUEUE q_rr_0 "p$j" ID "j$j" DELAY 150
  }
  for {set k 1} {$k < 120} {incr k} {
    redis_command $fd COPY q_rr_0 "q_rr_$k"
  }
  set all_rr_ready 0
  for {set iter 0} {$iter < 40} {incr iter} {
    after 50
    set ready_queues 0
    for {set k 0} {$k < 120} {incr k} {
      if {[kv_get [redis_command $fd Q.INFO "q_rr_$k"] ready] >= 1} {
        incr ready_queues
      }
    }
    if {$ready_queues == 120} {
      set all_rr_ready 1
      break
    }
  }
  assert_true {$all_rr_ready} "all 120 queues promoted within 4 RR ticks (no repeated-prefix starvation)"
  redis_command $fd CONFIG SET GeminiQueue.tick-batch-limit 256

  # P1-2: Explicit-time single-step Q.TICK LIMIT 1 prioritizes earlier-expiring lease over delayed backlog
  set t0 [expr {[clock milliseconds] + 600000}]
  redis_command $fd Q.ENQUEUE q_r3_tick "act" ID act1 MAX_ATTEMPTS 1 NOW $t0
  redis_command $fd Q.DEQUEUE q_r3_tick COUNT 1 LEASE_TTL 100 NOW $t0
  for {set i 0} {$i < 10} {incr i} {
    redis_command $fd Q.ENQUEUE q_r3_tick "del$i" ID "del_$i" DELAY 101 NOW $t0
  }
  redis_command $fd Q.TICK q_r3_tick NOW [expr {$t0 + 102}] LIMIT 1
  set ti [redis_command $fd Q.INFO q_r3_tick]
  assert_eq [kv_get $ti active] 0 "LIMIT 1 reclaimed earlier-expiring lease immediately"
  assert_eq [kv_get $ti dead] 1 "expired max_attempts=1 lease dead-lettered"
  assert_eq [kv_get $ti delayed] 10 "later-expiring delayed jobs still waiting"

  # P1-2 same-timestamp anti-starvation with LIMIT 1: 1 lease + 20 delayed at same T+100 -> lease reclaimed within <=2 ticks
  set t1 [expr {$t0 + 10000}]
  redis_command $fd Q.ENQUEUE q_r3_same "act" ID act_same MAX_ATTEMPTS 1 NOW $t1
  redis_command $fd Q.DEQUEUE q_r3_same COUNT 1 LEASE_TTL 100 NOW $t1
  for {set i 0} {$i < 20} {incr i} {
    redis_command $fd Q.ENQUEUE q_r3_same "d$i" ID "sd_$i" DELAY 100 NOW $t1
  }
  redis_command $fd Q.TICK q_r3_same NOW [expr {$t1 + 100}] LIMIT 1
  redis_command $fd Q.TICK q_r3_same NOW [expr {$t1 + 100}] LIMIT 1
  set ti2 [redis_command $fd Q.INFO q_r3_same]
  assert_eq [kv_get $ti2 dead] 1 "same-timestamp lease reclaimed within <=2 LIMIT 1 ticks"
  assert_eq [kv_get $ti2 ready] 1 "same-timestamp delay also promoted within <=2 LIMIT 1 ticks"

  # P1-3: Reused job ID preserves TTL dedup state (COMPLETED) across COPY and RDB restart
  redis_command $fd Q.ENQUEUE q_r3_dup a ID X DEDUP_KEY k DEDUP_TTL 60000 KEEP_COMPLETED 0
  set dq_x [redis_command $fd Q.DEQUEUE q_r3_dup]
  redis_command $fd Q.ACK q_r3_dup X LEASE [kv_get [lindex $dq_x 0] lease_id]
  redis_command $fd Q.ENQUEUE q_r3_dup b ID X
  assert_eq [redis_command $fd COPY q_r3_dup q_r3_dup2] 1 "COPY reused-ID queue"
  assert_eq [redis_command $fd DEBUG DIGEST-VALUE q_r3_dup] [redis_command $fd DEBUG DIGEST-VALUE q_r3_dup2] "digest matches after COPY"
  set r_orig [redis_command $fd Q.ENQUEUE q_r3_dup new DEDUP_KEY k]
  set r_copy [redis_command $fd Q.ENQUEUE q_r3_dup2 new DEDUP_KEY k]
  assert_eq [kv_get $r_orig id] "X" "orig dedup id=X"
  assert_eq [kv_get $r_orig state] "COMPLETED" "orig dedup state=COMPLETED"
  assert_eq [kv_get $r_orig duplicate] 1 "orig duplicate=1"
  assert_eq [kv_get $r_copy id] "X" "copy dedup id=X"
  assert_eq [kv_get $r_copy state] "COMPLETED" "copy dedup state=COMPLETED"
  assert_eq [kv_get $r_copy duplicate] 1 "copy duplicate=1"

  # Also verify across RDB SAVE & restart
  assert_eq [redis_command $fd SAVE] "OK" "RDB save reused-ID queue"
  close $fd
  stop_server $pid
  set pid [start_server $bin $mod_path $port $tmpdir [list --GeminiQueue.tick-interval-ms 25]]
  set fd [redis_connect 127.0.0.1 $port]
  set r_rdb [redis_command $fd Q.ENQUEUE q_r3_dup new2 DEDUP_KEY k]
  assert_eq [kv_get $r_rdb id] "X" "rdb dedup id=X"
  assert_eq [kv_get $r_rdb state] "COMPLETED" "rdb dedup state=COMPLETED"
  assert_eq [kv_get $r_rdb duplicate] 1 "rdb duplicate=1"

  # P2-4: Module-level INFO GeminiQueue dag_unblocked counts DELAYED children on CANCEL, NACK DEAD, lease expiry, and ACK
  proc get_mod_dag_unblocked {fd} {
    set info [redis_command $fd INFO GeminiQueue]
    if {[regexp {dag_unblocked:([0-9]+)} $info -> val]} { return $val }
    error "dag_unblocked not found in INFO GeminiQueue"
  }

  set t_dag [expr {[clock milliseconds] + 600000}]
  # 1) CANCEL
  set before_m [get_mod_dag_unblocked $fd]
  redis_command $fd Q.ENQUEUE q_r3_dag_c p ID p1 MAX_ATTEMPTS 1 NOW $t_dag
  redis_command $fd Q.ENQUEUE q_r3_dag_c c ID c1 DEPENDS_ON 1 p1 ON_DEP_FAIL IGNORE DELAY 60000 NOW $t_dag
  redis_command $fd Q.CANCEL q_r3_dag_c p1 NOW $t_dag
  assert_eq [kv_get [redis_command $fd Q.INFO q_r3_dag_c] delayed] 1 "CANCEL unblocked child to DELAYED"
  assert_eq [kv_get [redis_command $fd Q.INFO q_r3_dag_c] dag_unblocked] 1 "CANCEL Q.INFO dag_unblocked=1"
  assert_eq [expr {[get_mod_dag_unblocked $fd] - $before_m}] 1 "CANCEL INFO GeminiQueue dag_unblocked +1"

  # 2) NACK DEAD
  set before_m [get_mod_dag_unblocked $fd]
  redis_command $fd Q.ENQUEUE q_r3_dag_n p ID p1 MAX_ATTEMPTS 1 NOW $t_dag
  redis_command $fd Q.ENQUEUE q_r3_dag_n c ID c1 DEPENDS_ON 1 p1 ON_DEP_FAIL IGNORE DELAY 60000 NOW $t_dag
  set dn [redis_command $fd Q.DEQUEUE q_r3_dag_n COUNT 1 NOW $t_dag]
  redis_command $fd Q.NACK q_r3_dag_n p1 LEASE [kv_get [lindex $dn 0] lease_id] DEAD NOW $t_dag
  assert_eq [kv_get [redis_command $fd Q.INFO q_r3_dag_n] delayed] 1 "NACK DEAD unblocked child to DELAYED"
  assert_eq [kv_get [redis_command $fd Q.INFO q_r3_dag_n] dag_unblocked] 1 "NACK DEAD Q.INFO dag_unblocked=1"
  assert_eq [expr {[get_mod_dag_unblocked $fd] - $before_m}] 1 "NACK DEAD INFO GeminiQueue dag_unblocked +1"

  # 3) Final lease expiry via Q.TICK
  set before_m [get_mod_dag_unblocked $fd]
  redis_command $fd Q.ENQUEUE q_r3_dag_t p ID p1 MAX_ATTEMPTS 1 NOW $t_dag
  redis_command $fd Q.ENQUEUE q_r3_dag_t c ID c1 DEPENDS_ON 1 p1 ON_DEP_FAIL IGNORE DELAY 60000 NOW $t_dag
  redis_command $fd Q.DEQUEUE q_r3_dag_t COUNT 1 LEASE_TTL 100 NOW $t_dag
  redis_command $fd Q.TICK q_r3_dag_t NOW [expr {$t_dag + 200}]
  assert_eq [kv_get [redis_command $fd Q.INFO q_r3_dag_t] delayed] 1 "lease expiry unblocked child to DELAYED"
  assert_eq [kv_get [redis_command $fd Q.INFO q_r3_dag_t] dag_unblocked] 1 "lease expiry Q.INFO dag_unblocked=1"
  assert_eq [expr {[get_mod_dag_unblocked $fd] - $before_m}] 1 "lease expiry INFO GeminiQueue dag_unblocked +1"

  # 4) ACK control
  set before_m [get_mod_dag_unblocked $fd]
  redis_command $fd Q.ENQUEUE q_r3_dag_a p ID p1 MAX_ATTEMPTS 1 NOW $t_dag
  redis_command $fd Q.ENQUEUE q_r3_dag_a c ID c1 DEPENDS_ON 1 p1 ON_DEP_FAIL IGNORE DELAY 60000 NOW $t_dag
  set da [redis_command $fd Q.DEQUEUE q_r3_dag_a COUNT 1 NOW $t_dag]
  redis_command $fd Q.ACK q_r3_dag_a p1 LEASE [kv_get [lindex $da 0] lease_id] NOW $t_dag
  assert_eq [kv_get [redis_command $fd Q.INFO q_r3_dag_a] delayed] 1 "ACK unblocked child to DELAYED"
  assert_eq [expr {[get_mod_dag_unblocked $fd] - $before_m}] 1 "ACK INFO GeminiQueue dag_unblocked +1"
}

# 13. PR #94 Round-4 regressions: TTL dedup terminal state, timer cleanup budget, Q.GET deps order, BLOCK NOW
test_assert "Round-4 regressions: TTL dedup terminal state, timer cleanup budget, Q.GET deps order, BLOCK NOW" {
  # P1-1: TTL dedup preserves real terminal state (CANCELLED, DEAD, COMPLETED) after slot cleanup, COPY, and RDB restart
  redis_command $fd CONFIG SET GeminiQueue.completed-ttl-ms 500
  set t_r4 [expr {[clock milliseconds] + 600000}]

  # (a) CANCEL with KEEP_COMPLETED 0
  redis_command $fd Q.ENQUEUE q_r4_dedup v ID xc0 DEDUP_KEY dk_c0 DEDUP_TTL 60000 KEEP_COMPLETED 0 NOW $t_r4
  redis_command $fd Q.CANCEL q_r4_dedup xc0 NOW $t_r4
  set rc0 [redis_command $fd Q.ENQUEUE q_r4_dedup retry DEDUP_KEY dk_c0 NOW [expr {$t_r4 + 10}]]
  assert_eq [kv_get $rc0 id] "xc0" "cancel keep=0 dedup id"
  assert_eq [kv_get $rc0 state] "CANCELLED" "cancel keep=0 dedup state=CANCELLED"
  assert_eq [kv_get $rc0 duplicate] 1 "cancel keep=0 duplicate=1"

  # (b) CANCEL with KEEP_COMPLETED 1 before & after terminal expiry at +500ms
  redis_command $fd Q.ENQUEUE q_r4_dedup v ID xc1 DEDUP_KEY dk_c1 DEDUP_TTL 60000 KEEP_COMPLETED 1 NOW $t_r4
  redis_command $fd Q.CANCEL q_r4_dedup xc1 NOW $t_r4
  set rc1_before [redis_command $fd Q.ENQUEUE q_r4_dedup retry DEDUP_KEY dk_c1 NOW [expr {$t_r4 + 499}]]
  assert_eq [kv_get $rc1_before state] "CANCELLED" "cancel keep=1 before eviction state=CANCELLED"
  redis_command $fd Q.TICK q_r4_dedup NOW [expr {$t_r4 + 500}]
  assert_eq [redis_command $fd Q.GET q_r4_dedup xc1] "(nil)" "xc1 evicted at +500ms"
  set rc1_after [redis_command $fd Q.ENQUEUE q_r4_dedup retry DEDUP_KEY dk_c1 NOW [expr {$t_r4 + 501}]]
  assert_eq [kv_get $rc1_after state] "CANCELLED" "cancel keep=1 after eviction state=CANCELLED"

  # (c) NACK DEAD + Q.DLQ.PURGE
  redis_command $fd Q.ENQUEUE q_r4_dedup v ID xd DEDUP_KEY dk_d DEDUP_TTL 60000 MAX_ATTEMPTS 1 NOW $t_r4
  set dqd [redis_command $fd Q.DEQUEUE q_r4_dedup COUNT 1 NOW $t_r4]
  redis_command $fd Q.NACK q_r4_dedup xd LEASE [kv_get [lindex $dqd 0] lease_id] DEAD NOW [expr {$t_r4 + 10}]
  set rd_before [redis_command $fd Q.ENQUEUE q_r4_dedup retry DEDUP_KEY dk_d NOW [expr {$t_r4 + 20}]]
  assert_eq [kv_get $rd_before state] "DEAD" "dead before purge state=DEAD"
  assert_eq [redis_command $fd Q.DLQ.PURGE q_r4_dedup] 1 "purge dead job"
  set rd_after [redis_command $fd Q.ENQUEUE q_r4_dedup retry DEDUP_KEY dk_d NOW [expr {$t_r4 + 30}]]
  assert_eq [kv_get $rd_after state] "DEAD" "dead after purge state=DEAD"

  # (d) Normal ACK control
  redis_command $fd Q.ENQUEUE q_r4_dedup v ID xok DEDUP_KEY dk_ok DEDUP_TTL 60000 KEEP_COMPLETED 0 NOW $t_r4
  set dqok [redis_command $fd Q.DEQUEUE q_r4_dedup COUNT 1 NOW $t_r4]
  redis_command $fd Q.ACK q_r4_dedup xok LEASE [kv_get [lindex $dqok 0] lease_id] NOW [expr {$t_r4 + 10}]
  set rok [redis_command $fd Q.ENQUEUE q_r4_dedup retry DEDUP_KEY dk_ok NOW [expr {$t_r4 + 20}]]
  assert_eq [kv_get $rok state] "COMPLETED" "acked control state=COMPLETED"

  # Verify COPY preserves exact terminal dedup states
  assert_eq [redis_command $fd COPY q_r4_dedup q_r4_dedup_copy] 1 "COPY terminal dedup queue"
  assert_eq [kv_get [redis_command $fd Q.ENQUEUE q_r4_dedup_copy r DEDUP_KEY dk_c0 NOW [expr {$t_r4 + 600}]] state] "CANCELLED" "COPY dk_c0=CANCELLED"
  assert_eq [kv_get [redis_command $fd Q.ENQUEUE q_r4_dedup_copy r DEDUP_KEY dk_c1 NOW [expr {$t_r4 + 600}]] state] "CANCELLED" "COPY dk_c1=CANCELLED"
  assert_eq [kv_get [redis_command $fd Q.ENQUEUE q_r4_dedup_copy r DEDUP_KEY dk_d NOW [expr {$t_r4 + 600}]] state] "DEAD" "COPY dk_d=DEAD"
  assert_eq [kv_get [redis_command $fd Q.ENQUEUE q_r4_dedup_copy r DEDUP_KEY dk_ok NOW [expr {$t_r4 + 600}]] state] "COMPLETED" "COPY dk_ok=COMPLETED"

  # P2-3: Q.GET deps preserves input order [z b a] across COPY and RDB restart
  redis_command $fd Q.ENQUEUE q_r4_deps p ID z
  redis_command $fd Q.ENQUEUE q_r4_deps p ID b
  redis_command $fd Q.ENQUEUE q_r4_deps p ID a
  redis_command $fd Q.ENQUEUE q_r4_deps c ID child_zba DEPENDS_ON 3 z b a
  assert_eq [kv_get [redis_command $fd Q.GET q_r4_deps child_zba] deps] [list z b a] "orig Q.GET deps preserves (z b a)"
  assert_eq [redis_command $fd COPY q_r4_deps q_r4_deps_copy] 1 "COPY deps queue"
  assert_eq [kv_get [redis_command $fd Q.GET q_r4_deps_copy child_zba] deps] [list z b a] "COPY Q.GET deps preserves (z b a)"

  # Save RDB, restart, verify both P1-1 terminal dedup states and P2-3 deps order
  assert_eq [redis_command $fd SAVE] "OK" "RDB save round-4 queues"
  close $fd
  stop_server $pid
  set pid [start_server $bin $mod_path $port $tmpdir [list --GeminiQueue.tick-interval-ms 25]]
  set fd [redis_connect 127.0.0.1 $port]
  assert_eq [kv_get [redis_command $fd Q.ENQUEUE q_r4_dedup r DEDUP_KEY dk_c0 NOW [expr {$t_r4 + 700}]] state] "CANCELLED" "RDB dk_c0=CANCELLED"
  assert_eq [kv_get [redis_command $fd Q.ENQUEUE q_r4_dedup r DEDUP_KEY dk_c1 NOW [expr {$t_r4 + 700}]] state] "CANCELLED" "RDB dk_c1=CANCELLED"
  assert_eq [kv_get [redis_command $fd Q.ENQUEUE q_r4_dedup r DEDUP_KEY dk_d NOW [expr {$t_r4 + 700}]] state] "DEAD" "RDB dk_d=DEAD"
  assert_eq [kv_get [redis_command $fd Q.ENQUEUE q_r4_dedup r DEDUP_KEY dk_ok NOW [expr {$t_r4 + 700}]] state] "COMPLETED" "RDB dk_ok=COMPLETED"
  assert_eq [kv_get [redis_command $fd Q.GET q_r4_deps child_zba] deps] [list z b a] "RDB Q.GET deps preserves (z b a)"

  # P2-4: Blocking Q.DEQUEUE with explicit NOW preserves explicit NOW on wakeup (matches immediate dequeue)
  set t_blk [expr {[clock milliseconds] + 600000}]
  redis_command $fd Q.ENQUEUE q_r4_imm p ID imm1 NOW $t_blk
  set r_imm [redis_command $fd Q.DEQUEUE q_r4_imm LEASE_TTL 1000 NOW $t_blk]
  assert_eq [expr {[kv_get [lindex $r_imm 0] lease_expire_at_ms] - $t_blk}] 1000 "immediate dequeue lease_expire_at_ms == T+1000"

  set fd_bnow [redis_connect 127.0.0.1 $port]
  redis_send_raw $fd_bnow Q.DEQUEUE q_r4_blk BLOCK 2000 LEASE_TTL 1000 NOW $t_blk
  after 80
  redis_command $fd Q.ENQUEUE q_r4_blk p ID blk1 NOW $t_blk
  set r_blk [lindex [redis_read_reply_typed $fd_bnow] 1]
  close $fd_bnow
  assert_eq [llength $r_blk] 1 "blocked dequeue with NOW woken"
  assert_eq [expr {[kv_get [lindex $r_blk 0] lease_expire_at_ms] - $t_blk}] 1000 "blocked dequeue preserves explicit NOW (lease_expire_at_ms == T+1000)"

  # P2-2: Timer round budget strictly bounds combined terminal + dedup cleanup across multiple queues
  redis_command $fd FLUSHALL
  redis_command $fd CONFIG SET GeminiQueue.completed-ttl-ms 200
  redis_command $fd CONFIG SET GeminiQueue.tick-batch-limit 128
  redis_command $fd CONFIG SET GeminiQueue.tick-interval-ms 800
  for {set i 0} {$i < 64} {incr i} {
    redis_command $fd Q.ENQUEUE q_bgt_0 "p$i" ID "j$i" DEDUP_KEY "dk$i" DEDUP_TTL 200 KEEP_COMPLETED 1
    redis_command $fd Q.CANCEL q_bgt_0 "j$i"
  }
  for {set q 1} {$q < 32} {incr q} {
    redis_command $fd COPY q_bgt_0 "q_bgt_$q"
  }
  # Wait for items to expire and let exactly 1 timer tick run
  set ticks_before 0
  regexp {ticks_executed:([0-9]+)} [redis_command $fd INFO GeminiQueue] -> ticks_before
  for {set iter 0} {$iter < 40} {incr iter} {
    after 50
    set ticks_now 0
    regexp {ticks_executed:([0-9]+)} [redis_command $fd INFO GeminiQueue] -> ticks_now
    if {$ticks_now > $ticks_before} { break }
  }
  # Immediately freeze timer so we inspect the exact single-round work
  redis_command $fd CONFIG SET GeminiQueue.tick-interval-ms 5000
  set rem_terms 0
  set rem_dedups 0
  for {set q 0} {$q < 32} {incr q} {
    set qi [redis_command $fd Q.INFO "q_bgt_$q"]
    incr rem_terms [kv_get $qi cancelled]
    incr rem_dedups [kv_get $qi dedup_entries]
  }
  set cleaned_terms [expr {32 * 64 - $rem_terms}]
  set cleaned_dedups [expr {32 * 64 - $rem_dedups}]
  set cleaned_total [expr {$cleaned_terms + $cleaned_dedups}]
  assert_true {$cleaned_terms > 0 && $cleaned_dedups > 0} "both terminal and dedup cleanup made progress ($cleaned_terms, $cleaned_dedups)"
  assert_true {$cleaned_total <= 128} "single timer round cleanup strictly <= tick-batch-limit=128 (got $cleaned_total = $cleaned_terms + $cleaned_dedups)"
  redis_command $fd CONFIG SET GeminiQueue.tick-interval-ms 25
  redis_command $fd CONFIG SET GeminiQueue.tick-batch-limit 256
  redis_command $fd CONFIG SET GeminiQueue.completed-ttl-ms 3600000
}

# 14. PR #94 Round-5 regressions: DAG cascade budget accounting and small-limit (LIMIT 1/2) cleanup fairness
test_assert "Round-5 regressions: DAG cascade budget cap and LIMIT 1/2 cleanup under delay backlog" {
  # P2-1: 256 parents x 3 children (group size 4), Q.TICK LIMIT 256 stops at 64 groups = 256 transitions
  set t_r5 [expr {[clock milliseconds] + 600000}]
  for {set p 0} {$p < 256} {incr p} {
    redis_command $fd Q.ENQUEUE q_r5_dag "p$p" ID "p_$p" MAX_ATTEMPTS 1 LEASE_TTL 100 NOW $t_r5
  }
  set dq_all [redis_command $fd Q.DEQUEUE q_r5_dag COUNT 256 LEASE_TTL 100 NOW $t_r5]
  assert_eq [llength $dq_all] 256 "dequeued all 256 parents"
  for {set p 0} {$p < 256} {incr p} {
    for {set c 0} {$c < 3} {incr c} {
      redis_command $fd Q.ENQUEUE q_r5_dag "c" ID "c_${p}_${c}" DEPENDS_ON 1 "p_$p" NOW $t_r5
    }
  }
  set tr_cnt [redis_command $fd Q.TICK q_r5_dag NOW [expr {$t_r5 + 100}] LIMIT 256]
  assert_eq $tr_cnt 256 "DAG cascade Q.TICK LIMIT 256 capped at 256 transitions (64 groups x 4)"
  set qi_dag [redis_command $fd Q.INFO q_r5_dag]
  assert_eq [kv_get $qi_dag dead] 256 "exact 256 dead jobs after LIMIT 256"
  assert_eq [kv_get $qi_dag active] 192 "remaining 192 active parents"
  assert_eq [kv_get $qi_dag pending] 576 "remaining 576 pending children"

  # P2-2: LIMIT 1 and LIMIT 2 clean expired terminal + dedup under continuous delay backlog, and COPY stays in lockstep
  redis_command $fd CONFIG SET GeminiQueue.completed-ttl-ms 100
  foreach lim {1 2} {
    set qk "q_r5_sm_$lim"
    redis_command $fd Q.ENQUEUE $qk "c" ID C DEDUP_KEY "dk_c" DEDUP_TTL 100 KEEP_COMPLETED 1 NOW $t_r5
    redis_command $fd Q.CANCEL $qk C NOW $t_r5
    for {set i 0} {$i < 256} {incr i} {
      redis_command $fd Q.ENQUEUE $qk "d$i" ID "d_$i" DELAY 101 NOW $t_r5
    }
    # Step 1 advances tick_rr_phase_, then COPY and verify lockstep across subsequent steps
    redis_command $fd Q.TICK $qk NOW [expr {$t_r5 + 101}] LIMIT $lim
    assert_eq [redis_command $fd COPY $qk "${qk}_copy"] 1 "COPY after step 1 (LIMIT $lim)"
    for {set s 0} {$s < 5} {incr s} {
      set r_o [redis_command $fd Q.TICK $qk NOW [expr {$t_r5 + 101}] LIMIT $lim]
      set r_c [redis_command $fd Q.TICK "${qk}_copy" NOW [expr {$t_r5 + 101}] LIMIT $lim]
      assert_eq $r_o $r_c "step $s return matches COPY (LIMIT $lim)"
      assert_eq [redis_command $fd DEBUG DIGEST-VALUE $qk] [redis_command $fd DEBUG DIGEST-VALUE "${qk}_copy"] "step $s digest matches COPY (LIMIT $lim)"
    }
    set qi_sm [redis_command $fd Q.INFO $qk]
    assert_eq [kv_get $qi_sm cancelled] 0 "cancelled terminal evicted under backlog (LIMIT $lim)"
    assert_eq [kv_get $qi_sm dedup_entries] 0 "expired dedup cleaned under backlog (LIMIT $lim)"
    assert_true {[kv_get $qi_sm delayed] > 200} "delayed backlog still present when cleanup completed (LIMIT $lim)"
    # Job ID C can now be reused cleanly
    set r_reuse [redis_command $fd Q.ENQUEUE $qk "new_c" ID C NOW [expr {$t_r5 + 101}]]
    assert_eq [kv_get $r_reuse id] "C" "reused ID C succeeded (LIMIT $lim)"
    assert_eq [kv_get $r_reuse duplicate] 0 "reused ID C is not duplicate (LIMIT $lim)"
  }
  redis_command $fd CONFIG SET GeminiQueue.completed-ttl-ms 3600000
}

# 15. PR #94 Round-6 regression: odd cleanup budget under continuous short-TTL dedup writes (no transitions & with transitions)
test_assert "Round-6 regression: odd cleanup budget cleans expired terminal under continuous dedup writes" {
  redis_command $fd CONFIG SET GeminiQueue.completed-ttl-ms 100
  set t_r6 [expr {[clock milliseconds] + 600000}]

  foreach mode {no_trans with_trans} {
    set qk "q_r6_$mode"
    set lim [expr {$mode eq "with_trans" ? 3 : 1}]
    # Two cancelled terminals + READY job L with lifecycle dedup (pins old parity odd)
    redis_command $fd Q.ENQUEUE $qk "c0" ID C0 KEEP_COMPLETED 1 NOW $t_r6
    redis_command $fd Q.CANCEL $qk C0 NOW $t_r6
    redis_command $fd Q.ENQUEUE $qk "c1" ID C1 KEEP_COMPLETED 1 NOW $t_r6
    redis_command $fd Q.CANCEL $qk C1 NOW $t_r6
    redis_command $fd Q.ENQUEUE $qk "l" ID L DEDUP_KEY life_L NOW $t_r6

    # Round 0 advances persisted phase, then COPY and verify lockstep across rounds 1..4
    redis_command $fd Q.ENQUEUE $qk "x0" ID X_0 DEDUP_KEY fresh DEDUP_TTL 50 KEEP_COMPLETED 0 NOW $t_r6
    redis_command $fd Q.CANCEL $qk X_0 NOW $t_r6
    if {$mode eq "with_trans"} {
      redis_command $fd Q.ENQUEUE $qk "d" ID D_0_0 DELAY 50 NOW $t_r6
      redis_command $fd Q.ENQUEUE $qk "d" ID D_0_1 DELAY 50 NOW $t_r6
    }
    redis_command $fd Q.TICK $qk NOW [expr {$t_r6 + 100}] LIMIT $lim
    assert_eq [redis_command $fd COPY $qk "${qk}_copy"] 1 "COPY after round 0 ($mode)"

    for {set i 1} {$i <= 4} {incr i} {
      set ti [expr {$t_r6 + 100 * $i}]
      foreach target [list $qk "${qk}_copy"] {
        redis_command $fd Q.ENQUEUE $target "x$i" ID "X_$i" DEDUP_KEY fresh DEDUP_TTL 50 KEEP_COMPLETED 0 NOW $ti
        redis_command $fd Q.CANCEL $target "X_$i" NOW $ti
        if {$mode eq "with_trans"} {
          redis_command $fd Q.ENQUEUE $target "d" ID "D_${i}_0" DELAY 50 NOW $ti
          redis_command $fd Q.ENQUEUE $target "d" ID "D_${i}_1" DELAY 50 NOW $ti
        }
      }
      set ro [redis_command $fd Q.TICK $qk NOW [expr {$ti + 100}] LIMIT $lim]
      set rc [redis_command $fd Q.TICK "${qk}_copy" NOW [expr {$ti + 100}] LIMIT $lim]
      assert_eq $ro $rc "round $i return matches COPY ($mode)"
      assert_eq [redis_command $fd DEBUG DIGEST-VALUE $qk] [redis_command $fd DEBUG DIGEST-VALUE "${qk}_copy"] "round $i digest matches COPY ($mode)"
    }

    assert_eq [kv_get [redis_command $fd Q.INFO $qk] cancelled] 0 "both C0 and C1 evicted under continuous writes ($mode)"
    set r_re0 [redis_command $fd Q.ENQUEUE $qk "re0" ID C0 NOW [expr {$t_r6 + 600}]]
    set r_re1 [redis_command $fd Q.ENQUEUE $qk "re1" ID C1 NOW [expr {$t_r6 + 600}]]
    assert_eq [kv_get $r_re0 id] "C0" "C0 reusable under continuous writes ($mode)"
    assert_eq [kv_get $r_re1 id] "C1" "C1 reusable under continuous writes ($mode)"
  }
  redis_command $fd CONFIG SET GeminiQueue.completed-ttl-ms 3600000
}

# 16. PR #94 Round-7 regression: MEMORY USAGE accounts for TTL dedup key and job_id dynamic strings
test_assert "Round-7 regression: MEMORY USAGE reflects TTL dedup key and job_id dynamic string lengths" {
  proc fill_cancelled_dedup {fd qkey dk_len jid_len} {
    redis_command $fd DEL $qkey
    set jid [string repeat "j" $jid_len]
    for {set i 0} {$i < 50} {incr i} {
      set prefix "k${i}_"
      set pad_len [expr {$dk_len - [string length $prefix]}]
      set dk [expr {$pad_len > 0 ? "${prefix}[string repeat d $pad_len]" : $prefix}]
      redis_command $fd Q.ENQUEUE $qkey p ID $jid DEDUP_KEY $dk DEDUP_TTL 60000 KEEP_COMPLETED 0
      redis_command $fd Q.CANCEL $qkey $jid
    }
    set qi [redis_command $fd Q.INFO $qkey]
    assert_eq [kv_get $qi cancelled] 0 "$qkey has 0 live jobs"
    assert_eq [kv_get $qi dedup_entries] 50 "$qkey has 50 TTL dedup entries"
    return [redis_command $fd MEMORY USAGE $qkey SAMPLES 0]
  }

  set m_dk8 [fill_cancelled_dedup $fd q_mem_dk8 8 1]
  set m_dk128 [fill_cancelled_dedup $fd q_mem_dk128 128 1]
  set m_dk1024 [fill_cancelled_dedup $fd q_mem_dk1024 1024 1]
  set m_id1024 [fill_cancelled_dedup $fd q_mem_id1024 8 1024]

  assert_true {$m_dk128 > $m_dk8} "MEMORY USAGE grows for 128B dedup keys ($m_dk128 > $m_dk8)"
  assert_true {$m_dk1024 > $m_dk128} "MEMORY USAGE grows for 1024B dedup keys ($m_dk1024 > $m_dk128)"
  assert_true {($m_dk1024 - $m_dk8) > 90000} "1024B dedup keys add >90KB to MEMORY USAGE (delta=[expr {$m_dk1024 - $m_dk8}])"
  assert_true {$m_id1024 > $m_dk8} "MEMORY USAGE grows for 1024B job IDs ($m_id1024 > $m_dk8)"
  assert_true {($m_id1024 - $m_dk8) > 45000} "1024B job IDs add >45KB to MEMORY USAGE (delta=[expr {$m_id1024 - $m_dk8}])"
}

# 17. PR #94 Round-8 regression: FreeSlot releases JobRecord heap memory across CANCEL, ACK, DLQ.PURGE & slot reuse
test_assert "Round-8 regression: FreeSlot reclaims payload/field heap memory across CANCEL, ACK, DLQ.PURGE and reuse" {
  proc get_used_memory {fd} {
    set info [redis_command $fd INFO memory]
    if {[regexp {used_memory:([0-9]+)} $info -> val]} { return $val }
    error "used_memory not found in INFO memory"
  }

  proc measure_empty_queue_drop {fd qkey payload_bytes} {
    redis_command $fd DEL $qkey
    set payload [string repeat "p" $payload_bytes]
    for {set i 0} {$i < 256} {incr i} {
      redis_command $fd Q.ENQUEUE $qkey $payload ID "j_$i" KEEP_COMPLETED 0
    }
    for {set i 0} {$i < 256} {incr i} {
      redis_command $fd Q.CANCEL $qkey "j_$i"
    }
    set qi [redis_command $fd Q.INFO $qkey]
    foreach st {pending delayed ready active completed dead cancelled} {
      assert_eq [kv_get $qi $st] 0 "$qkey $st == 0 after cancel all"
    }
    set before_del [get_used_memory $fd]
    redis_command $fd DEL $qkey
    set after_del [get_used_memory $fd]
    return [expr {$before_del - $after_del}]
  }

  # Compare DEL drop for 1B vs 32KiB vs 64KiB (256 jobs -> 16MiB total payload in 64KiB case)
  set drop_1b [measure_empty_queue_drop $fd q_r8_1b 1]
  set drop_32k [measure_empty_queue_drop $fd q_r8_32k 32768]
  set drop_64k [measure_empty_queue_drop $fd q_r8_64k 65536]
  # Previously libstdc++ retained ~10 MiB (32KiB) and ~20 MiB (64KiB) until DEL; delta vs 1B must now be tiny (<1 MiB)
  assert_true {abs($drop_32k - $drop_1b) < 1048576} "32KiB empty queue DEL drop ($drop_32k) matches 1B baseline ($drop_1b)"
  assert_true {abs($drop_64k - $drop_1b) < 1048576} "64KiB empty queue DEL drop ($drop_64k) matches 1B baseline ($drop_1b)"

  # Cover ACK and NACK DEAD + DLQ.PURGE with large payload, ID, WORKER, RESULT, ERROR + slot reuse & TTL dedup
  set big_p [string repeat "P" 32768]
  set big_w [string repeat "W" 2048]
  set big_r [string repeat "R" 4096]
  set big_e [string repeat "E" 4096]
  set big_id_pfx [string repeat "I" 1024]

  redis_command $fd DEL q_r8_paths
  # 64 ACKed jobs (KEEP_COMPLETED 0)
  set first_ack_lease 0
  for {set i 0} {$i < 64} {incr i} {
    set jid "${big_id_pfx}_ack_$i"
    if {$i == 0} {
      redis_command $fd Q.ENQUEUE q_r8_paths $big_p ID $jid DEDUP_KEY dk_r8_ack DEDUP_TTL 60000 KEEP_COMPLETED 0
    } else {
      redis_command $fd Q.ENQUEUE q_r8_paths $big_p ID $jid KEEP_COMPLETED 0
    }
    set dq [redis_command $fd Q.DEQUEUE q_r8_paths COUNT 1 WORKER $big_w]
    set lid [kv_get [lindex $dq 0] lease_id]
    if {$i == 0} { set first_ack_lease $lid }
    redis_command $fd Q.ACK q_r8_paths $jid LEASE $lid RESULT $big_r
  }

  # 64 NACK DEAD + DLQ.PURGE jobs
  set first_dead_lease 0
  for {set i 0} {$i < 64} {incr i} {
    set jid "${big_id_pfx}_dead_$i"
    if {$i == 0} {
      redis_command $fd Q.ENQUEUE q_r8_paths $big_p ID $jid MAX_ATTEMPTS 1 DEDUP_KEY dk_r8_dead DEDUP_TTL 60000
    } else {
      redis_command $fd Q.ENQUEUE q_r8_paths $big_p ID $jid MAX_ATTEMPTS 1
    }
    set dq [redis_command $fd Q.DEQUEUE q_r8_paths COUNT 1 WORKER $big_w]
    set lid [kv_get [lindex $dq 0] lease_id]
    if {$i == 0} { set first_dead_lease $lid }
    redis_command $fd Q.NACK q_r8_paths $jid LEASE $lid ERROR $big_e DEAD
  }
  assert_eq [redis_command $fd Q.DLQ.PURGE q_r8_paths] 64 "purged all 64 dead jobs"

  # Reuse slots: verify old leases fail and TTL dedup still preserves COMPLETED and DEAD
  set reuse_ack_id "${big_id_pfx}_ack_0"
  redis_command $fd Q.ENQUEUE q_r8_paths "tiny" ID $reuse_ack_id KEEP_COMPLETED 0
  set dq_reuse [redis_command $fd Q.DEQUEUE q_r8_paths COUNT 1 WORKER w_small]
  set new_lid [kv_get [lindex $dq_reuse 0] lease_id]
  assert_true {[catch {redis_command $fd Q.ACK q_r8_paths $reuse_ack_id LEASE $first_ack_lease}]} "stale lease rejected on reused slot"
  redis_command $fd Q.ACK q_r8_paths $reuse_ack_id LEASE $new_lid

  set r_dup_ack [redis_command $fd Q.ENQUEUE q_r8_paths "dup" DEDUP_KEY dk_r8_ack]
  assert_eq [kv_get $r_dup_ack state] "COMPLETED" "TTL dedup preserves COMPLETED after ACK+reuse"
  set r_dup_dead [redis_command $fd Q.ENQUEUE q_r8_paths "dup" DEDUP_KEY dk_r8_dead]
  assert_eq [kv_get $r_dup_dead state] "DEAD" "TTL dedup preserves DEAD after DLQ.PURGE+reuse"

  # DEL drop must be small (<1 MiB), proving 128 x 32KiB+ (~4+ MiB) buffers were reclaimed immediately on FreeSlot
  set before_del_p [get_used_memory $fd]
  redis_command $fd DEL q_r8_paths
  set after_del_p [get_used_memory $fd]
  set drop_paths [expr {$before_del_p - $after_del_p}]
  assert_true {$drop_paths < 1048576} "ACK+DLQ.PURGE empty queue DEL drop is small ($drop_paths < 1MiB)"
}

test_assert "Issue #108 command arity aborts transactions and restore arguments are internal" {
  foreach {name arity args} {Q.ENQUEUE -3 {q_tx} Q.PAUSE 2 {q_tx extra} Q.LOADCHUNK 5 {q_tx}} {
    set info [lindex [redis_command $fd COMMAND INFO $name] 0]
    assert_eq [lindex $info 1] $arity "$name arity"
    redis_command $fd MULTI
    redis_command $fd SET q_tx_side 1
    set rejected [catch {redis_command $fd $name {*}$args}]
    set aborted [catch {redis_command $fd EXEC} msg]
    assert_true {$rejected && $aborted && [string match "EXECABORT*" $msg]} "$name aborts at queue time"
    assert_eq [redis_command $fd EXISTS q_tx_side] 0 "no side effects"
  }
  set other [redis_connect 127.0.0.1 $port]
  foreach conn [list $fd $other] {
    assert_true {[catch {redis_command $conn Q.LOADCHUNK q_tx 0 2 data} msg] && [string match "*reserved*" $msg]}
    assert_true {[catch {redis_command $conn Q.DEQUEUE q_tx LEASE_SEED 1}]}
    assert_true {[catch {redis_command $conn Q.DLQ.REPLAY q_tx CHECK_DEPS}]}
  }
  close $other
  assert_eq [redis_command $fd EXISTS q_tx] 0
}

test_assert "Issue #108 WATCH ignores no-ops and expired leases, and observes real writes" {
  proc watched_exec {fd} {
    redis_command $fd MULTI
    redis_command $fd PING
    return [redis_command $fd EXEC]
  }
  set other [redis_connect 127.0.0.1 $port]
  redis_command $fd WATCH q_watch
  redis_command $other Q.DEQUEUE q_watch
  redis_command $other Q.TICK q_watch
  assert_eq [watched_exec $fd] PONG "missing queue"
  set t 4000000000000
  redis_command $fd Q.ENQUEUE q_watch payload ID j DEDUP_KEY dk KEEP_COMPLETED 0 NOW $t
  redis_command $fd WATCH q_watch
  assert_eq [kv_get [redis_command $other Q.ENQUEUE q_watch dup DEDUP_KEY dk NOW $t] duplicate] 1
  redis_command $other Q.RESUME q_watch
  redis_command $other Q.DLQ.PURGE q_watch
  redis_command $other Q.TICK q_watch NOW $t
  assert_true {[catch {redis_command $other Q.ACK q_watch missing NOW $t}]}
  assert_eq [watched_exec $fd] PONG "no-op on existing queue"
  redis_command $fd WATCH q_watch
  set j [lindex [redis_command $other Q.DEQUEUE q_watch LEASE_TTL 200 NOW $t] 0]
  set lid [kv_get $j lease_id]
  assert_eq [watched_exec $fd] "(nil)" "successful dequeue"
  redis_command $fd WATCH q_watch
  foreach cmd {Q.ACK Q.NACK Q.RENEW} {
    assert_true {[catch {redis_command $other $cmd q_watch j LEASE $lid NOW [expr {$t + 200}]} msg] &&
                 $msg eq "QLEASEEXPIRED lease expired"} "$cmd rejects deadline"
  }
  assert_eq [watched_exec $fd] PONG "rejected leases"
  redis_command $fd WATCH q_watch
  redis_command $other Q.ACK q_watch j LEASE $lid NOW [expr {$t + 199}]
  assert_eq [watched_exec $fd] "(nil)" "successful ACK"
  redis_command $fd WATCH q_watch
  redis_command $other Q.DEQUEUE q_watch
  assert_eq [watched_exec $fd] PONG "retained empty queue"
  close $other
}

test_assert "Issue #108 expired queue cannot acknowledge replacement using an old lease" {
  redis_command $fd Q.ENQUEUE q_epoch old ID same
  set old [kv_get [lindex [redis_command $fd Q.DEQUEUE q_epoch] 0] lease_id]
  redis_command $fd PEXPIRE q_epoch 1
  after 10
  redis_command $fd Q.ENQUEUE q_epoch new ID same
  set new [kv_get [lindex [redis_command $fd Q.DEQUEUE q_epoch] 0] lease_id]
  assert_true {$old != $new && $new > 1 && $new <= 4503599627370496} "independent seed"
  foreach cmd {Q.ACK Q.NACK Q.RENEW} {
    assert_true {[catch {redis_command $fd $cmd q_epoch same LEASE $old} msg] && $msg eq "QLEASEMISMATCH lease id mismatch"}
  }
  redis_command $fd Q.ACK q_epoch same LEASE $new
}

test_assert "Issue #108 forced DAG replay and keyword-named IDs" {
  redis_command $fd Q.ENQUEUE q_force p ID root
  foreach name {force child check_deps} {
    redis_command $fd Q.ENQUEUE q_force c ID $name DEPENDS_ON 1 root
  }
  redis_command $fd Q.CANCEL q_force root
  assert_eq [redis_command $fd Q.DLQ.REPLAY q_force ID force] 0
  assert_eq [redis_command $fd Q.DLQ.REPLAY q_force FORCE ID child force check_deps] 3
  assert_eq [kv_get [redis_command $fd Q.INFO q_force] ready] 3
}

test_assert "Issue #108 lowered retention cap drains dormant queues over bounded timer rounds" {
  redis_command $fd FLUSHDB
  redis_command $fd CONFIG SET GeminiQueue.completed-ttl-ms 0
  redis_command $fd CONFIG SET GeminiQueue.max-completed-per-key 500
  redis_command $fd CONFIG SET GeminiQueue.tick-interval-ms 20
  redis_command $fd CONFIG SET GeminiQueue.tick-batch-limit 12
  for {set i 0} {$i < 90} {incr i} {
    redis_command $fd Q.ENQUEUE q_cap p ID $i
    redis_command $fd Q.CANCEL q_cap $i
  }
  assert_eq [kv_get [redis_command $fd Q.INFO q_cap] cancelled] 90
  redis_command $fd COPY q_cap q_cap2
  redis_command $fd RENAME q_cap2 q_cap3
  redis_command $fd CONFIG SET GeminiQueue.max-completed-per-key 1
  for {set retry 0} {$retry < 150} {incr retry} {
    if {[kv_get [redis_command $fd Q.INFO q_cap] cancelled] == 1 &&
        [kv_get [redis_command $fd Q.INFO q_cap3] cancelled] == 1} break
    after 20
  }
  assert_true {$retry < 150} "both queues reached cap without new writes"
}

test_assert "RESP3 native booleans, attempts field alignment, and typed Q* error prefixes" {
  # Verify typed Q* domain errors in RESP2
  assert_true {[catch {redis_command $fd Q.ACK q_err_missing j1} msg] && [string match "QNOTFOUND*" $msg]} "QNOTFOUND"
  redis_command $fd Q.ENQUEUE q_err "p" ID dup1
  assert_true {[catch {redis_command $fd Q.ENQUEUE q_err "p" ID dup1} msg] && [string match "QEXISTS*" $msg]} "QEXISTS"
  assert_true {[catch {redis_command $fd Q.ACK q_err dup1} msg] && [string match "QBADSTATE*" $msg]} "QBADSTATE"
  assert_true {[catch {redis_command $fd Q.ENQUEUE q_err "p" ID c1 DEPENDS_ON 1 no_such_parent} msg] && [string match "QDEPNOTFOUND*" $msg]} "QDEPNOTFOUND"
  assert_true {[catch {redis_command $fd Q.ENQUEUE q_err "p" ID cyc1 DEPENDS_ON 1 cyc1} msg] && [string match "QDEPCYCLE*" $msg]} "QDEPCYCLE"
  redis_command $fd CONFIG SET GeminiQueue.max-jobs-per-key 1
  assert_true {[catch {redis_command $fd Q.ENQUEUE q_err "p" ID over1} msg] && [string match "QMAXJOBS*" $msg]} "QMAXJOBS"
  redis_command $fd CONFIG SET GeminiQueue.max-jobs-per-key 100000

  # Verify RESP3 native booleans (#t / #f) on a HELLO 3 connection
  set fd3 [redis_connect 127.0.0.1 $port]
  redis_command $fd3 HELLO 3
  set r3 [redis_command $fd3 Q.ENQUEUE q_r3 "payload" ID j_r3 DEDUP_KEY dk_r3]
  assert_eq [kv_get $r3 duplicate] "f" "RESP3 duplicate=false (#f)"
  set r3dup [redis_command $fd3 Q.ENQUEUE q_r3 "payload" ID j_r3_dup DEDUP_KEY dk_r3]
  assert_eq [kv_get $r3dup duplicate] "t" "RESP3 duplicate=true (#t)"
  set info3 [redis_command $fd3 Q.INFO q_r3]
  assert_eq [kv_get $info3 paused] "f" "RESP3 paused=false (#f)"
  redis_command $fd3 Q.PAUSE q_r3
  set info3p [redis_command $fd3 Q.INFO q_r3]
  assert_eq [kv_get $info3p paused] "t" "RESP3 paused=true (#t)"
  redis_command $fd3 Q.RESUME q_r3
  set dq3 [redis_command $fd3 Q.DEQUEUE q_r3 WORKER w3]
  assert_eq [kv_get [lindex $dq3 0] attempts] 1 "Q.DEQUEUE returns attempts field"
  set ack3 [redis_command $fd3 Q.ACK q_r3 j_r3 LEASE [kv_get [lindex $dq3 0] lease_id]]
  assert_eq [kv_get $ack3 ok] "t" "RESP3 ack ok=true (#t)"
  redis_command $fd3 Q.ENQUEUE q_r3 "p2" ID j_r3_cancel
  set cancel3 [redis_command $fd3 Q.CANCEL q_r3 j_r3_cancel]
  assert_eq [kv_get $cancel3 ok] "t" "RESP3 cancel ok=true (#t)"
  close $fd3
}

close $fd
stop_server $pid
file delete -force $tmpdir

puts "\n=== Summary: $::passed passed, $::failed failed ==="
if {$::failed > 0} { exit 1 }
exit 0
