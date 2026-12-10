#!/usr/bin/env tclsh
#
# TCL integration tests for the gemini_ratelimit module (Redis 7 & Valkey 9).
# Usage: tclsh ratelimit_test.tcl [path/to/gemini_ratelimit.so]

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

proc redis_command {fd args} {
  set cmd "*[llength $args]\r\n"
  foreach arg $args {
    append cmd "\$[string length $arg]\r\n$arg\r\n"
  }
  puts -nonewline $fd $cmd
  flush $fd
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
  if {[info exists ::env(REDIS_SERVER_BIN)] && $::env(REDIS_SERVER_BIN) ne ""} {
    return $::env(REDIS_SERVER_BIN)
  }
  foreach bin {redis-server valkey-server} {
    if {![catch {exec which $bin} path]} {
      return $path
    }
  }
  error "Neither redis-server nor valkey-server found in PATH"
}

set passed 0
set failed 0

proc assert_eq {actual expected msg} {
  global passed failed
  if {$actual eq $expected} {
    incr passed
  } else {
    incr failed
    puts "FAIL: $msg (expected '$expected', got '$actual')"
  }
}

proc assert_err {script pattern msg} {
  global passed failed
  if {[catch {uplevel 1 $script} err]} {
    if {[string match $pattern $err]} {
      incr passed
    } else {
      incr failed
      puts "FAIL: $msg (expected error matching '$pattern', got '$err')"
    }
  } else {
    incr failed
    puts "FAIL: $msg (expected error matching '$pattern', succeeded with '$err')"
  }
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
  error "Server failed to start on port $port"
}

proc stop_server {pid port} {
  catch {
    set fd [redis_connect 127.0.0.1 $port]
    redis_command $fd SHUTDOWN NOSAVE
    close $fd
  }
  after 200
  catch {exec kill $pid}
}

set mod_path [expr {$argc > 0 ? [lindex $argv 0] : "./build/gemini_ratelimit.so"}]
set mod_path [file normalize $mod_path]
set server_bin [find_redis_bin]
set port [find_free_port]
set tmpdir "/tmp/gemini_rl_test_[pid]"
file mkdir $tmpdir

set pid [start_server $server_bin $mod_path $port $tmpdir {}]

if {[catch {
  set fd [redis_connect 127.0.0.1 $port]

  # 1. RL.CREATE with all 4 rule types
  set ok [redis_command $fd RL.CREATE rl:acme \
    RULE rpm GCRA LIMIT 60 PERIOD 60000 BURST 5 \
    RULE tpm TOKEN_BUCKET CAPACITY 10000 REFILL 10000 PERIOD 60000 MAX_DEBT 3000 \
    RULE rpd SLIDING_WINDOW LIMIT 100 PERIOD 86400000 \
    RULE conc CONCURRENCY LIMIT 2 DEFAULT_TTL 10000]
  assert_eq $ok "OK" "RL.CREATE succeeds"

  assert_err {redis_command $fd RL.CREATE rl:acme RULE x GCRA LIMIT 1 PERIOD 1000} "*already exists*" \
    "RL.CREATE rejects duplicate key"

  # 2. Composite RL.ACQUIRE (RPM + TPM + RPD + Concurrency)
  set r1 [redis_command $fd RL.ACQUIRE rl:acme LEASE req1 TTL 5000 NOW 10000 COST rpm 1 tpm 4000 rpd 1 conc 1]
  assert_eq [kv_get $r1 allowed] 1 "Composite ACQUIRE #1 allowed"
  assert_eq [kv_get $r1 lease_id] "req1" "Composite ACQUIRE #1 returns lease_id"

  set r2 [redis_command $fd RL.ACQUIRE rl:acme LEASE req2 TTL 8000 NOW 10000 COST rpm 1 tpm 4000 rpd 1 conc 1]
  assert_eq [kv_get $r2 allowed] 1 "Composite ACQUIRE #2 allowed"

  # 3. All-or-nothing rollback when conc hits limit
  set r3 [redis_command $fd RL.ACQUIRE rl:acme LEASE req3 TTL 5000 NOW 10000 COST rpm 1 tpm 1000 rpd 1 conc 1]
  assert_eq [kv_get $r3 allowed] 0 "Composite ACQUIRE #3 rejected on concurrency"
  assert_eq [kv_get $r3 blocking_rule] "conc" "Blocking rule is conc"
  assert_eq [kv_get $r3 retry_after_ms] 5000 "retry_after_ms matches earliest lease expiry"

  # Verify RPM/TPM were NOT deducted by rejected req3 via RL.PEEK
  set pk [redis_command $fd RL.PEEK rl:acme NOW 10000]
  set pk_rules [kv_get $pk rules]
  assert_eq [kv_get [kv_get $pk_rules rpm] remaining] 3 "RPM not deducted on rollback"
  assert_eq [kv_get [kv_get $pk_rules tpm] remaining] 2000 "TPM not deducted on rollback"

  # 4. RL.SETTLE ACTUAL (refund unused tokens + release concurrency slot)
  set st1 [redis_command $fd RL.SETTLE rl:acme req1 NOW 10000 ACTUAL tpm 1500]
  assert_eq [kv_get $st1 settled] 1 "RL.SETTLE req1 succeeds"
  assert_eq [kv_get $st1 status] "settled" "RL.SETTLE status is settled"
  set adj1 [kv_get [kv_get $st1 adjustments] tpm]
  assert_eq [kv_get $adj1 delta] -2500 "RL.SETTLE refunded 2500 tokens"
  assert_eq [kv_get $adj1 remaining] 4500 "TPM remaining updated to 4500"

  # Idempotent second settle
  set st1_dup [redis_command $fd RL.SETTLE rl:acme req1 NOW 10000 ACTUAL tpm 1500]
  assert_eq [kv_get $st1_dup settled] 0 "Duplicate RL.SETTLE is idempotent no-op"
  assert_eq [kv_get $st1_dup status] "not_found" "Duplicate RL.SETTLE returns not_found"

  # 5. RL.SETTLE ADJUST with overage into debt
  set st2 [redis_command $fd RL.SETTLE rl:acme req2 NOW 10000 ADJUST tpm 6000]
  assert_eq [kv_get $st2 settled] 1 "RL.SETTLE ADJUST req2 succeeds"
  set info [redis_command $fd RL.INFO rl:acme NOW 10000]
  assert_eq [kv_get $info active_leases] 0 "All leases released"
  assert_eq [kv_get [kv_get [kv_get $info rules] tpm] debt] 1500 "TPM debt recorded as 1500"

  # 6. RL.RENEW and RL.RELEASE REFUND_ALL (at t=31000, 21s later: -1500 + 3500 = 2000 tokens)
  set r4 [redis_command $fd RL.ACQUIRE rl:acme LEASE req4 TTL 5000 NOW 31000 COST rpm 1 tpm 2000 conc 1]
  assert_eq [kv_get $r4 allowed] 1 "ACQUIRE after refill allowed"
  set new_exp [redis_command $fd RL.RENEW rl:acme req4 TTL 20000 NOW 32000]
  assert_eq $new_exp 52000 "RL.RENEW extends lease expiry"
  set rel4 [redis_command $fd RL.RELEASE rl:acme req4 REFUND_ALL NOW 32000]
  assert_eq [kv_get $rel4 settled] 1 "RL.RELEASE REFUND_ALL succeeds"

  # 7. RL.THROTTLE fast path
  set th1 [redis_command $fd RL.THROTTLE rl:fast 10 10000 3 COST 2 NOW 1000]
  assert_eq [lindex $th1 0] 1 "RL.THROTTLE #1 allowed"
  assert_eq [lindex $th1 2] 1 "RL.THROTTLE #1 remaining=1"
  set th2 [redis_command $fd RL.THROTTLE rl:fast 10 10000 3 COST 2 NOW 1000]
  assert_eq [lindex $th2 0] 0 "RL.THROTTLE #2 rejected"
  assert_eq [lindex $th2 3] 1000 "RL.THROTTLE #2 retry_after_ms=1000"

  # 8. RL.RULE.SET / RL.RULE.DEL / RL.RESET & review regression checks
  assert_eq [redis_command $fd RL.RULE.SET rl:acme extra GCRA LIMIT 10 PERIOD 1000] "OK" "RL.RULE.SET adds rule"
  assert_eq [redis_command $fd RL.RULE.DEL rl:acme extra] 1 "RL.RULE.DEL deletes rule"
  assert_eq [redis_command $fd RL.RULE.DEL rl:acme extra] 0 "RL.RULE.DEL missing returns 0"
  assert_err {redis_command $fd RL.RULE.SET rl:acme NOW GCRA LIMIT 10 PERIOD 1000} "*invalid*" \
    "Reserved keyword rule name rejected"
  assert_err {redis_command $fd RL.LOADCHUNK rl:bad 1 2 "abc"} "*out-of-order*" \
    "Out-of-order RL.LOADCHUNK rejected"
  assert_err {redis_command $fd RL.LOADCHUNK rl:bad 0 1 "corrupt"} "*corrupt*" \
    "Corrupt RL.LOADCHUNK rejected"
  assert_eq [redis_command $fd RL.CREATE rl:ttl_key TTL 60000 RULE rpm GCRA LIMIT 10 PERIOD 1000] "OK" \
    "RL.CREATE with TTL succeeds"
  set pttl [redis_command $fd PTTL rl:ttl_key]
  assert_eq [expr {$pttl > 0 && $pttl <= 60000}] 1 "RL.CREATE TTL sets key expiry"

  # 9. COPY + DEBUG DIGEST + WRONGTYPE
  assert_eq [redis_command $fd COPY rl:acme rl:acme_copy] 1 "COPY succeeds"
  set d1 [redis_command $fd DEBUG DIGEST-VALUE rl:acme]
  set d2 [redis_command $fd DEBUG DIGEST-VALUE rl:acme_copy]
  assert_eq $d1 $d2 "COPY preserves canonical DEBUG DIGEST"

  redis_command $fd SET plain_str hello
  assert_err {redis_command $fd RL.INFO plain_str} "*WRONGTYPE*" "WRONGTYPE on non-RL key"

  # 10. CONFIG GET/SET & INFO GeminiRateLimit
  set cfg [redis_command $fd CONFIG GET GeminiRateLimit.max-rules-per-key]
  assert_eq [lindex $cfg 1] 16 "Default max-rules-per-key is 16"
  assert_eq [redis_command $fd CONFIG SET GeminiRateLimit.max-rules-per-key 32] "OK" "CONFIG SET works"
  set info_mod [redis_command $fd INFO GeminiRateLimit]
  assert_eq [expr {[string first "acquires:" $info_mod] >= 0}] 1 "INFO GeminiRateLimit exposes metrics"

  # 11. RESP3 verification
  redis_command $fd HELLO 3
  set r3_resp [redis_command $fd RL.INFO rl:acme NOW 31000]
  assert_eq [kv_get $r3_resp rule_count] 4 "RESP3 RL.INFO works"

  # 12. RDB persistence (BGSAVE + restart)
  set digest_before [redis_command $fd DEBUG DIGEST-VALUE rl:acme]
  redis_command $fd SAVE
  close $fd
  stop_server $pid $port

  set pid [start_server $server_bin $mod_path $port $tmpdir {}]
  set fd [redis_connect 127.0.0.1 $port]
  set digest_after_rdb [redis_command $fd DEBUG DIGEST-VALUE rl:acme]
  assert_eq $digest_after_rdb $digest_before "RDB reload preserves exact canonical DEBUG DIGEST"

  # 13. AOF rewrite + restart replay
  redis_command $fd CONFIG SET appendonly yes
  for {set i 0} {$i < 50} {incr i} {
    set pinfo [redis_command $fd INFO persistence]
    if {[string first "aof_rewrite_in_progress:0" $pinfo] >= 0} break
    after 100
  }
  close $fd
  stop_server $pid $port

  set pid [start_server $server_bin $mod_path $port $tmpdir {--appendonly yes}]
  set fd [redis_connect 127.0.0.1 $port]
  set digest_after_aof [redis_command $fd DEBUG DIGEST-VALUE rl:acme]
  assert_eq $digest_after_aof $digest_before "AOF rewrite & replay preserves exact canonical DEBUG DIGEST"

  close $fd
} err]} {
  puts "FATAL ERROR: $err"
  incr failed
}

stop_server $pid $port
file delete -force $tmpdir

puts "=== gemini_ratelimit TCL tests: $passed passed, $failed failed ==="
if {$failed > 0} { exit 1 }
exit 0
