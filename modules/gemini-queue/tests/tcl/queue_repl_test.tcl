#!/usr/bin/env tclsh
#
# Master-Replica PSYNC deterministic replication test for gemini_queue.
# Verifies deterministic NOW/ID replication, background timer Q.TICK replication,
# blocking Q.DEQUEUE wakeup replication, and AOF Q.LOADCHUNK digest parity.
# Usage: tclsh queue_repl_test.tcl [path/to/gemini_queue.so]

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
    default { error "Unknown reply type: $type ($line)" }
  }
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
  if {![catch {exec which valkey-server} path]} { return $path }
  error "valkey-server not found in PATH"
}

source [file join [file dirname [info script]] .. .. .. .. ci replication.tcl]
set ::nodes {}

proc assert_digest_match {mfd rfd key label} {
  AssertReplicaCaughtUp $mfd $rfd
  set md [redis_command $mfd DEBUG DIGEST-VALUE $key]
  set rd [redis_command $rfd DEBUG DIGEST-VALUE $key]
  if {$md ne $rd} {
    error "$label: digest mismatch for '$key' (master=$md vs replica=$rd)"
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

set mod_path [expr {[llength $argv] >= 1 ? [lindex $argv 0] : "./build/gemini_queue.so"}]
set mod_path [file normalize $mod_path]
set bin [find_redis_bin]

set tmpdir "/tmp/gemini_queue_repl_[pid]"
puts "=== GeminiQueue Master-Replica PSYNC Tests ==="
if {[catch {
  set mport [find_free_port]
  set args [list --GeminiQueue.tick-interval-ms 25]
  set mfd [StartReplicaTestNode $bin $mod_path $mport "$tmpdir/m" $args]
  set rfd [StartReplicaTestNode $bin $mod_path [find_free_port] "$tmpdir/r" \
      [concat $args [list --replicaof 127.0.0.1 $mport]]]
  WaitForFullSync $mfd $rfd 1 6000
} err]} {
  puts stderr $err
  StopReplicaTestNodes 1
  file delete -force $tmpdir
  exit 1
}

test_assert "Deterministic PSYNC across ENQUEUE/DEQUEUE/ACK/NACK/RENEW/DAG/DLQ" {
  # Configure DIFFERENT default-lease-ttl-ms, max-jobs-per-key, completed-ttl-ms, and max-completed-per-key on replica!
  redis_command $rfd CONFIG SET GeminiQueue.default-lease-ttl-ms 1000
  redis_command $rfd CONFIG SET GeminiQueue.max-jobs-per-key 2
  redis_command $rfd CONFIG SET GeminiQueue.completed-ttl-ms 0
  redis_command $rfd CONFIG SET GeminiQueue.max-completed-per-key 0

  # Failed enqueue with missing dep must NOT desync next_job_seq_ or create orphan key
  catch {redis_command $mfd Q.ENQUEUE rq "bad" DEPENDS_ON 1 missing_parent}

  redis_command $mfd Q.ENQUEUE rq "root_job" PRIORITY 10 DEDUP_KEY dk1 DEDUP_TTL 60000
  # Duplicate hit must NOT diverge DEBUG DIGEST
  redis_command $mfd Q.ENQUEUE rq "dup_root" DEDUP_KEY dk1 DEDUP_TTL 60000
  redis_command $mfd Q.ENQUEUE rq "child_job" DEPENDS_ON 1 j1
  redis_command $mfd Q.ENQUEUE rq "fail_job" ID fj1 MAX_ATTEMPTS 1
  redis_command $mfd Q.ENQUEUE rq "cascade_child" ID cc1 DEPENDS_ON 1 fj1

  # Dequeue j1 (priority 10), renew WITHOUT explicit TTL (must replicate resolved effective TTL), ack with result
  set dq1 [redis_command $mfd Q.DEQUEUE rq WORKER w1]
  set lid1 [kv_get [lindex $dq1 0] lease_id]
  redis_command $mfd Q.RENEW rq j1 LEASE $lid1
  redis_command $mfd Q.ACK rq j1 LEASE $lid1 RESULT "root_out"

  # Dequeue fj1 and dead-letter it -> cascades cc1
  set dq2 [redis_command $mfd Q.DEQUEUE rq COUNT 2 WORKER w2]
  foreach item $dq2 {
    if {[kv_get $item id] eq "fj1"} {
      redis_command $mfd Q.NACK rq fj1 LEASE [kv_get $item lease_id] ERROR "boom" DEAD
    }
  }
  redis_command $mfd Q.DLQ.REPLAY rq ID fj1
  redis_command $mfd Q.PAUSE rq
  redis_command $mfd Q.RESUME rq

  assert_digest_match $mfd $rfd rq "core commands PSYNC"
}

test_assert "ENQUEUE resolves repeated options and preserves counted dependencies during PSYNC" {
  # The replica has a different lease default and admits only two jobs per key locally.
  foreach parent {NOW ID} {
    redis_command $mfd Q.ENQUEUE opts_q p ID $parent NOW 0
  }
  redis_command $mfd Q.ENQUEUE opts_q "child\x00payload" DEPENDS_ON 1 NOW DEPENDS_ON 2 ID NOW \
    ON_DEP_FAIL IGNORE DELAY 17 PRIORITY -11 BACKOFF FIXED 3 MAX 40 BACKOFF EXP 5 MAX_ATTEMPTS 4 \
    DEDUP_TTL 30000 DEDUP_KEY "dedup\x00key" KEEP_COMPLETED 0 LEASE_TTL 0 NOW 4000000000000
  assert_digest_match $mfd $rfd opts_q "generated ID and non-default enqueue settings"
  redis_command $mfd Q.CANCEL opts_q NOW NOW 4000000000001
  redis_command $mfd Q.CANCEL opts_q ID NOW 4000000000002
  assert_digest_match $mfd $rfd opts_q "IGNORE and delayed child"
}

test_assert "Q.NACK replicates the final lease, binary error, retry delay and clock" {
  set key q_nack_options
  set t 4000000000000
  set message "timeout\x00[string repeat x 80]"
  redis_command $mfd Q.ENQUEUE $key p ID root MAX_ATTEMPTS 5 BACKOFF FIXED 40 NOW $t
  redis_command $mfd Q.ENQUEUE $key c ID child DEPENDS_ON 1 root NOW $t
  set job [lindex [redis_command $mfd Q.DEQUEUE $key LEASE_TTL 100 NOW $t] 0]
  set at [expr {$t+99}]
  set reply [redis_command $mfd Q.NACK $key root LEASE 0 lease [kv_get $job lease_id] ERROR DEAD error $message \
    DELAY 500 delay 0 NOW [expr {$t+100}] now $at]
  if {[kv_get $reply state] ne "READY" || [kv_get $reply next_visible_at_ms] != $at} {error $reply}
  assert_digest_match $mfd $rfd $key "zero delay overrides backoff"
  if {[kv_get [redis_command $rfd Q.GET $key root] last_error] ne $message} {error "binary error lost"}

  # Omitting DELAY restores backoff. Empty ERROR leaves the last non-empty message intact.
  redis_command $mfd Q.DEQUEUE $key NOW $at
  set reply [redis_command $mfd Q.NACK $key root ERROR "" NOW $at]
  if {[kv_get $reply state] ne "DELAYED" || [kv_get $reply next_visible_at_ms] != $at+40} {error $reply}
  assert_digest_match $mfd $rfd $key "implicit delay and omitted lease"
  if {[kv_get [redis_command $rfd Q.GET $key root] last_error] ne $message} {error "empty ERROR cleared history"}

  incr at 40
  redis_command $mfd Q.DEQUEUE $key NOW $at
  set reply [redis_command $mfd Q.NACK $key root DEAD DELAY 8 dead ERROR NOW NOW $at]
  if {[kv_get $reply state] ne "DEAD" || [kv_get $reply cascaded_dead] != 1} {error $reply}
  assert_digest_match $mfd $rfd $key "explicit death wins over delay"
  if {[kv_get [redis_command $rfd Q.GET $key root] last_error] ne "NOW"} {error "keyword error lost"}
}

test_assert "DLQ FIFO order preserved across RDB/PSYNC for COUNT replay and purge" {
  # Dead-letter z_job BEFORE a_job (reverse lexicographical order)
  redis_command $mfd Q.ENQUEUE dlq_ord "z" ID z_job MAX_ATTEMPTS 1
  redis_command $mfd Q.ENQUEUE dlq_ord "a" ID a_job MAX_ATTEMPTS 1
  set dq [redis_command $mfd Q.DEQUEUE dlq_ord COUNT 2]
  redis_command $mfd Q.NACK dlq_ord z_job DEAD
  redis_command $mfd Q.NACK dlq_ord a_job DEAD
  # Replay COUNT 1 must replay z_job on BOTH master and replica
  redis_command $mfd Q.DLQ.REPLAY dlq_ord COUNT 1
  assert_digest_match $mfd $rfd dlq_ord "DLQ FIFO order PSYNC"
}

test_assert "PR #94 #5 & #6: capacity eviction on ENQUEUE and terminal retention drift immunity" {
  # Replica already has max-completed-per-key=0, completed-ttl-ms=0 while master keeps completed jobs
  redis_command $mfd CONFIG SET GeminiQueue.max-jobs-per-key 1
  redis_command $mfd CONFIG SET GeminiQueue.completed-ttl-ms 500
  redis_command $mfd CONFIG SET GeminiQueue.max-completed-per-key 10

  set tbase [expr {[clock milliseconds] + 600000}]
  redis_command $mfd Q.ENQUEUE cap_q "first" ID f1 NOW $tbase
  set d [redis_command $mfd Q.DEQUEUE cap_q NOW $tbase]
  redis_command $mfd Q.ACK cap_q f1 LEASE [kv_get [lindex $d 0] lease_id] RESULT "done" NOW $tbase

  # Enqueue f2 after f1 completed TTL expired -> master evicts f1 and replicates EVICT_TERMINALS
  redis_command $mfd Q.ENQUEUE cap_q "second" ID f2 NOW [expr {$tbase + 1000}]
  assert_digest_match $mfd $rfd cap_q "capacity eviction PSYNC"

  # Restore master max-jobs-per-key and verify child depending on retained COMPLETED parent on replica
  redis_command $mfd CONFIG SET GeminiQueue.max-jobs-per-key 100000
  redis_command $mfd CONFIG SET GeminiQueue.completed-ttl-ms 3600000
  redis_command $mfd Q.ENQUEUE ret_q "p" ID P_DONE
  set dp [redis_command $mfd Q.DEQUEUE ret_q]
  redis_command $mfd Q.ACK ret_q P_DONE LEASE [kv_get [lindex $dp 0] lease_id] RESULT "kept"
  # Even though replica has max-completed-per-key=0, replicated COMPLETED_TTL/MAX_COMPLETED keeps P_DONE alive!
  redis_command $mfd Q.ENQUEUE ret_q "c" ID C_AFTER DEPENDS_ON 1 P_DONE
  assert_digest_match $mfd $rfd ret_q "completed retention drift PSYNC"

  # Also verify Q.CANCEL retention drift immunity (master retains CANCELLED job while replica has max-completed=0)
  redis_command $mfd Q.ENQUEUE ret_q "to_cancel" ID P_CANCEL
  redis_command $mfd Q.CANCEL ret_q P_CANCEL
  assert_digest_match $mfd $rfd ret_q "Q.CANCEL retention drift PSYNC"

  # Verify Q.DLQ.REPLAY replication for keyword-named job IDs
  redis_command $mfd Q.ENQUEUE kw_q "p1" ID count MAX_ATTEMPTS 1
  redis_command $mfd Q.ENQUEUE kw_q "p2" ID delay MAX_ATTEMPTS 1
  redis_command $mfd Q.ENQUEUE kw_q "p3" ID now MAX_ATTEMPTS 1
  redis_command $mfd Q.DEQUEUE kw_q COUNT 3
  redis_command $mfd Q.NACK kw_q count DEAD
  redis_command $mfd Q.NACK kw_q delay DEAD
  redis_command $mfd Q.NACK kw_q now DEAD
  redis_command $mfd Q.DLQ.REPLAY kw_q ID count ID delay ID now
  assert_digest_match $mfd $rfd kw_q "keyword-named Q.DLQ.REPLAY PSYNC"
}

test_assert "Master background timer Q.TICK replicates deterministically to replica" {
  redis_command $mfd Q.ENQUEUE tq "delayed_item" ID d1 DELAY 120 LEASE_TTL 120 MAX_ATTEMPTS 2
  # Wait for timer to promote d1 -> READY on master
  for {set i 0} {$i < 25} {incr i} {
    after 40
    set info [redis_command $mfd Q.INFO tq]
    if {[kv_get $info ready] == 1} { break }
  }
  if {[kv_get $info ready] != 1} { error "Q.TICK did not make d1 ready: $info" }
  assert_digest_match $mfd $rfd tq "timer delayed promotion PSYNC"

  # Dequeue and let lease expire via timer
  set leased [redis_command $mfd Q.DEQUEUE tq]
  if {[kv_get [lindex $leased 0] id] ne "d1"} { error "Failed to lease d1" }
  for {set i 0} {$i < 25} {incr i} {
    after 40
    set info [redis_command $mfd Q.INFO tq]
    if {[kv_get $info ready] == 1} { break }
  }
  if {[kv_get $info ready] != 1} { error "Q.TICK did not make d1 ready: $info" }
  assert_digest_match $mfd $rfd tq "timer lease reclaim PSYNC"
}

test_assert "Blocking Q.DEQUEUE wakeup replicates deterministically to replica" {
  set wfd [redis_connect 127.0.0.1 $mport]
  redis_send_raw $wfd Q.DEQUEUE bq BLOCK 3000 WORKER blk_w
  after 80
  redis_command $mfd Q.ENQUEUE bq "hello_block" ID b1
  set res [lindex [redis_read_reply_typed $wfd] 1]
  if {[llength $res] != 1} { error "expected 1 job from blocked dequeue" }
  close $wfd

  assert_digest_match $mfd $rfd bq "blocked dequeue PSYNC"
}

test_assert "Q.DEQUEUE replays inline cleanup without a claim and binary workers on later claims" {
  set t 4000000000000
  set key q_claim_psync
  redis_command $mfd Q.ENQUEUE $key p ID old NOW $t
  redis_command $mfd Q.CANCEL $key old NOW $t
  set empty [redis_command $mfd Q.DEQUEUE $key MAX_COMPLETED 0 NOW $t]
  if {[llength $empty] || [kv_get [redis_command $mfd Q.INFO $key] cancelled] != 0} { error "expected cleanup only" }
  assert_digest_match $mfd $rfd $key "cleanup-only dequeue"
  foreach job {seed next} {
    redis_command $mfd Q.ENQUEUE $key data ID $job NOW $t
    redis_command $mfd Q.DEQUEUE $key WORKER "w\x00$job" LEASE_TTL 5000 COUNT 65 NOW $t
    assert_digest_match $mfd $rfd $key "$job lease and worker"
  }
}

test_assert "Full DB DEBUG DIGEST matches between Master and Replica" {
  AssertReplicaCaughtUp $mfd $rfd
  set md [redis_command $mfd DEBUG DIGEST]
  set rd [redis_command $rfd DEBUG DIGEST]
  if {$md ne $rd} {
    error "Full DB DEBUG DIGEST mismatch (master=$md vs replica=$rd)"
  }
}

test_assert "Reused job ID TTL dedup state matches after PSYNC and replica promotion" {
  redis_command $mfd Q.ENQUEUE q_r3_repl a ID X DEDUP_KEY k DEDUP_TTL 60000 KEEP_COMPLETED 0
  set dq [redis_command $mfd Q.DEQUEUE q_r3_repl]
  redis_command $mfd Q.ACK q_r3_repl X LEASE [kv_get [lindex $dq 0] lease_id]
  redis_command $mfd Q.ENQUEUE q_r3_repl b ID X
  assert_digest_match $mfd $rfd q_r3_repl "reused-ID dedup PSYNC"

  # Promote replica and compare actual business reply fields (id, state, duplicate) on both nodes
  redis_command $rfd REPLICAOF NO ONE
  set m_res [redis_command $mfd Q.ENQUEUE q_r3_repl new DEDUP_KEY k]
  set r_res [redis_command $rfd Q.ENQUEUE q_r3_repl new DEDUP_KEY k]
  if {[kv_get $m_res id] ne "X" || [kv_get $m_res state] ne "COMPLETED" || [kv_get $m_res duplicate] != 1} {
    error "master unexpected dedup reply: $m_res"
  }
  if {[kv_get $r_res id] ne "X" || [kv_get $r_res state] ne "COMPLETED" || [kv_get $r_res duplicate] != 1} {
    error "promoted replica unexpected dedup reply: $r_res"
  }
}

test_assert "Q.GET deps order and CANCEL/DEAD TTL dedup states match across full PSYNC" {
  # Re-attach replica to master to force a fresh full PSYNC
  redis_command $mfd Q.ENQUEUE q_r4_repl_deps p ID z
  redis_command $mfd Q.ENQUEUE q_r4_repl_deps p ID b
  redis_command $mfd Q.ENQUEUE q_r4_repl_deps p ID a
  redis_command $mfd Q.ENQUEUE q_r4_repl_deps c ID child_zba DEPENDS_ON 3 z b a

  redis_command $mfd Q.ENQUEUE q_r4_repl_dedup v ID xc DEDUP_KEY dk_c DEDUP_TTL 60000 KEEP_COMPLETED 0
  redis_command $mfd Q.CANCEL q_r4_repl_dedup xc
  redis_command $mfd Q.ENQUEUE q_r4_repl_dedup v ID xd DEDUP_KEY dk_d DEDUP_TTL 60000 MAX_ATTEMPTS 1
  set dq [redis_command $mfd Q.DEQUEUE q_r4_repl_dedup]
  redis_command $mfd Q.NACK q_r4_repl_dedup xd LEASE [kv_get [lindex $dq 0] lease_id] DEAD
  redis_command $mfd Q.DLQ.PURGE q_r4_repl_dedup

  redis_command $rfd REPLICAOF 127.0.0.1 $mport
  WaitForFullSync $mfd $rfd 2 6000
  assert_digest_match $mfd $rfd q_r4_repl_deps "deps order full PSYNC"
  assert_digest_match $mfd $rfd q_r4_repl_dedup "terminal dedup full PSYNC"

  set m_deps [kv_get [redis_command $mfd Q.GET q_r4_repl_deps child_zba] deps]
  set r_deps [kv_get [redis_command $rfd Q.GET q_r4_repl_deps child_zba] deps]
  if {$m_deps ne [list z b a] || $r_deps ne [list z b a]} {
    error "Q.GET deps mismatch across PSYNC: master=$m_deps replica=$r_deps"
  }

  redis_command $rfd REPLICAOF NO ONE
  set m_c [redis_command $mfd Q.ENQUEUE q_r4_repl_dedup r DEDUP_KEY dk_c]
  set r_c [redis_command $rfd Q.ENQUEUE q_r4_repl_dedup r DEDUP_KEY dk_c]
  if {[kv_get $m_c state] ne "CANCELLED" || [kv_get $r_c state] ne "CANCELLED"} {
    error "CANCELLED dedup mismatch after PSYNC promotion: master=$m_c replica=$r_c"
  }
  set m_d [redis_command $mfd Q.ENQUEUE q_r4_repl_dedup r DEDUP_KEY dk_d]
  set r_d [redis_command $rfd Q.ENQUEUE q_r4_repl_dedup r DEDUP_KEY dk_d]
  if {[kv_get $m_d state] ne "DEAD" || [kv_get $r_d state] ne "DEAD"} {
    error "DEAD dedup mismatch after PSYNC promotion: master=$m_d replica=$r_d"
  }
}

test_assert "Small-limit Tick RR phase and cleanup under backlog stay identical across full PSYNC" {
  set t_r5 [expr {[clock milliseconds] + 600000}]
  redis_command $mfd CONFIG SET GeminiQueue.completed-ttl-ms 100
  redis_command $mfd Q.ENQUEUE q_r5_repl "c" ID C DEDUP_KEY dk_c DEDUP_TTL 100 KEEP_COMPLETED 1 NOW $t_r5
  redis_command $mfd Q.CANCEL q_r5_repl C NOW $t_r5
  for {set i 0} {$i < 64} {incr i} {
    redis_command $mfd Q.ENQUEUE q_r5_repl "d$i" ID "d_$i" DELAY 101 NOW $t_r5
  }
  # Advance 1 step before full PSYNC so tick_rr_phase_ is non-zero in RDB transfer
  redis_command $mfd Q.TICK q_r5_repl NOW [expr {$t_r5 + 101}] LIMIT 1

  redis_command $rfd REPLICAOF 127.0.0.1 $mport
  WaitForFullSync $mfd $rfd 3 6000
  assert_digest_match $mfd $rfd q_r5_repl "initial small-limit phase full PSYNC"

  for {set s 0} {$s < 5} {incr s} {
    redis_command $mfd Q.TICK q_r5_repl NOW [expr {$t_r5 + 101}] LIMIT 1
    assert_digest_match $mfd $rfd q_r5_repl "small-limit step $s PSYNC"
  }
  if {[kv_get [redis_command $rfd Q.INFO q_r5_repl] cancelled] != 0 ||
      [kv_get [redis_command $rfd Q.INFO q_r5_repl] dedup_entries] != 0} {
    error "replica did not clean expired terminal/dedup under LIMIT 1 backlog"
  }
  # Reuse ID C on master and confirm digest parity on replica
  redis_command $mfd Q.ENQUEUE q_r5_repl "reused" ID C NOW [expr {$t_r5 + 101}]
  assert_digest_match $mfd $rfd q_r5_repl "reused ID C after LIMIT 1 cleanup PSYNC"
}

test_assert "Continuous short-TTL dedup writes with odd cleanup budget stay identical across PSYNC" {
  set t_r6 [expr {[clock milliseconds] + 600000}]
  redis_command $mfd CONFIG SET GeminiQueue.completed-ttl-ms 100
  redis_command $mfd Q.ENQUEUE q_r6_repl "c0" ID C0 KEEP_COMPLETED 1 NOW $t_r6
  redis_command $mfd Q.CANCEL q_r6_repl C0 NOW $t_r6
  redis_command $mfd Q.ENQUEUE q_r6_repl "c1" ID C1 KEEP_COMPLETED 1 NOW $t_r6
  redis_command $mfd Q.CANCEL q_r6_repl C1 NOW $t_r6
  redis_command $mfd Q.ENQUEUE q_r6_repl "l" ID L DEDUP_KEY life_L NOW $t_r6

  # Round 0 before full PSYNC advances phase to 2
  redis_command $mfd Q.ENQUEUE q_r6_repl "x0" ID X_0 DEDUP_KEY fresh DEDUP_TTL 50 KEEP_COMPLETED 0 NOW $t_r6
  redis_command $mfd Q.CANCEL q_r6_repl X_0 NOW $t_r6
  redis_command $mfd Q.ENQUEUE q_r6_repl "d" ID D_0_0 DELAY 50 NOW $t_r6
  redis_command $mfd Q.ENQUEUE q_r6_repl "d" ID D_0_1 DELAY 50 NOW $t_r6
  redis_command $mfd Q.TICK q_r6_repl NOW [expr {$t_r6 + 100}] LIMIT 3

  # Force a fresh full PSYNC
  redis_command $rfd REPLICAOF NO ONE
  redis_command $rfd REPLICAOF 127.0.0.1 $mport
  WaitForFullSync $mfd $rfd 4 6000
  assert_digest_match $mfd $rfd q_r6_repl "round-6 initial full PSYNC"

  for {set i 1} {$i <= 4} {incr i} {
    set ti [expr {$t_r6 + 100 * $i}]
    redis_command $mfd Q.ENQUEUE q_r6_repl "x$i" ID "X_$i" DEDUP_KEY fresh DEDUP_TTL 50 KEEP_COMPLETED 0 NOW $ti
    redis_command $mfd Q.CANCEL q_r6_repl "X_$i" NOW $ti
    redis_command $mfd Q.ENQUEUE q_r6_repl "d" ID "D_${i}_0" DELAY 50 NOW $ti
    redis_command $mfd Q.ENQUEUE q_r6_repl "d" ID "D_${i}_1" DELAY 50 NOW $ti
    redis_command $mfd Q.TICK q_r6_repl NOW [expr {$ti + 100}] LIMIT 3
    assert_digest_match $mfd $rfd q_r6_repl "round-6 step $i PSYNC"
  }
  if {[kv_get [redis_command $rfd Q.INFO q_r6_repl] cancelled] != 0} {
    error "replica still has cancelled terminals under continuous dedup writes"
  }
  redis_command $mfd Q.ENQUEUE q_r6_repl "reused0" ID C0 NOW [expr {$t_r6 + 600}]
  redis_command $mfd Q.ENQUEUE q_r6_repl "reused1" ID C1 NOW [expr {$t_r6 + 600}]
  assert_digest_match $mfd $rfd q_r6_repl "round-6 reused C0/C1 PSYNC"
}

test_assert "Issue #108 deterministic delivery seed, DAG replay policy and dormant retention" {
  set t 4000000000000
  redis_command $mfd Q.ENQUEUE q_dag108 p ID A NOW $t
  redis_command $mfd Q.ENQUEUE q_dag108 p ID B DELAY 10000 NOW $t
  redis_command $mfd Q.ENQUEUE q_dag108 c ID C DEPENDS_ON 2 A B PRIORITY 99 NOW $t
  set d [lindex [redis_command $mfd Q.DEQUEUE q_dag108 LEASE_TTL 50000 NOW $t] 0]
  set lid [kv_get $d lease_id]
  redis_command $mfd Q.RENEW q_dag108 A LEASE $lid NOW [expr {$t+1}]
  assert_digest_match $mfd $rfd q_dag108 "seed and implicit renewal"
  redis_command $mfd Q.NACK q_dag108 A LEASE $lid DEAD NOW [expr {$t+2}]
  redis_command $mfd Q.DLQ.REPLAY q_dag108 COUNT 2 NOW [expr {$t+3}]
  assert_digest_match $mfd $rfd q_dag108 "replayed dependency edges"
  if {[kv_get [redis_command $rfd Q.GET q_dag108 C] pending_deps] != 2} {error "DAG bypassed"}
  redis_command $mfd Q.CANCEL q_dag108 A NOW [expr {$t+4}]
  redis_command $mfd Q.DLQ.REPLAY q_dag108 FORCE ID C NOW [expr {$t+5}]
  assert_digest_match $mfd $rfd q_dag108 "forced child replay"

  # Reattach in reverse order. A full restore and the original queue must agree on child FIFO.
  redis_command $mfd Q.ENQUEUE q_fifo108 p ID P NOW $t
  foreach id {z a} {
    redis_command $mfd Q.ENQUEUE q_fifo108 c ID $id DEPENDS_ON 1 P NOW $t
  }
  redis_command $mfd Q.DEQUEUE q_fifo108 NOW $t
  redis_command $mfd Q.NACK q_fifo108 P DEAD NOW $t
  redis_command $mfd Q.DLQ.REPLAY q_fifo108 ID P ID a ID z NOW $t
  redis_command $rfd REPLICAOF NO ONE
  redis_command $rfd REPLICAOF 127.0.0.1 $mport
  WaitForFullSync $mfd $rfd 5 6000
  assert_digest_match $mfd $rfd q_fifo108 "reattached children full PSYNC"
  redis_command $mfd Q.DEQUEUE q_fifo108 NOW $t
  redis_command $mfd Q.ACK q_fifo108 P NOW $t
  set fifo [redis_command $mfd Q.DEQUEUE q_fifo108 COUNT 2 NOW $t]
  if {[kv_get [lindex $fifo 0] id] ne "z" || [kv_get [lindex $fifo 1] id] ne "a"} {error "child FIFO mismatch"}
  assert_digest_match $mfd $rfd q_fifo108 "child FIFO after PSYNC"

  redis_command $mfd CONFIG SET GeminiQueue.completed-ttl-ms 0
  redis_command $mfd CONFIG SET GeminiQueue.max-completed-per-key 200
  redis_command $mfd CONFIG SET GeminiQueue.tick-batch-limit 10
  for {set i 0} {$i < 80} {incr i} {
    redis_command $mfd Q.ENQUEUE q_cap108 p ID $i
    redis_command $mfd Q.CANCEL q_cap108 $i
  }
  assert_digest_match $mfd $rfd q_cap108 "retained dormant terminals"
  redis_command $mfd CONFIG SET GeminiQueue.max-completed-per-key 1
  for {set retry 0} {$retry < 150} {incr retry} {
    if {[kv_get [redis_command $mfd Q.INFO q_cap108] cancelled] == 1} break
    after 20
  }
  if {$retry == 150} {error "master did not reach lowered terminal cap"}
  assert_digest_match $mfd $rfd q_cap108 "timer cleanup with different replica cap"
}

# A timed-out replication command retires its socket.
catch {close $mfd}
catch {close $rfd}
StopReplicaTestNodes $::failed
file delete -force $tmpdir

puts "\n=== Summary: $::passed passed, $::failed failed ==="
if {$::failed > 0} { exit 1 }
exit 0
