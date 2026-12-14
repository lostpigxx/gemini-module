#!/usr/bin/env tclsh
#
# Master-Replica PSYNC deterministic replication test for gemini_ratelimit.
# Usage: tclsh ratelimit_repl_test.tcl [path/to/gemini_ratelimit.so]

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
  set cmd "*[llength $args]\r\n"
  foreach arg $args {
    append cmd "\$[string length $arg]\r\n$arg\r\n"
  }
  puts -nonewline $fd $cmd
  flush $fd
  return [lindex [redis_read_reply_typed $fd] 1]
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
    if {![catch {exec which $bin} path]} { return $path }
  }
  error "Neither redis-server nor valkey-server found in PATH"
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

set mod_path [file normalize [expr {$argc > 0 ? [lindex $argv 0] : "./build/gemini_ratelimit.so"}]]
set server_bin [find_redis_bin]
set m_port [find_free_port]
set r_port [find_free_port]
set tmpdir "/tmp/gemini_rl_repl_[pid]"
file mkdir "$tmpdir/m"
file mkdir "$tmpdir/r"

set m_pid [start_server $server_bin $mod_path $m_port "$tmpdir/m" {}]
set r_pid [start_server $server_bin $mod_path $r_port "$tmpdir/r" [list --replicaof 127.0.0.1 $m_port]]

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

if {[catch {
  set mfd [redis_connect 127.0.0.1 $m_port]
  set rfd [redis_connect 127.0.0.1 $r_port]

  # Wait for replica online
  for {set i 0} {$i < 50} {incr i} {
    set info [redis_command $mfd INFO replication]
    if {[string first "state=online" $info] >= 0} break
    after 100
  }

  # Set different default-lease-ttl-ms on replica to verify master replicates resolved effective TTL
  redis_command $rfd CONFIG SET GeminiRateLimit.default-lease-ttl-ms 1000

  # The primary admits more rules and leases than this replica would accept locally.
  redis_command $rfd CONFIG SET GeminiRateLimit.max-rules-per-key 2 GeminiRateLimit.max-leases-per-key 1
  redis_command $mfd RL.CREATE rl:quota RULE conc CONCURRENCY LIMIT 10 RULE one GCRA LIMIT 5 PERIOD 1000
  redis_command $mfd RL.RULE.SET rl:quota two GCRA LIMIT 5 PERIOD 1000
  foreach id {first second} {
    redis_command $mfd RL.ACQUIRE rl:quota LEASE $id TTL 60000 NOW 1000 COST conc 1
  }

  # Execute time-dependent commands WITHOUT explicit NOW (master resolves server clock and replicates deterministically)
  redis_command $mfd RL.CREATE rl:gw \
    RULE rpm GCRA LIMIT 60 PERIOD 60000 BURST 5 \
    RULE tpm TOKEN_BUCKET CAPACITY 10000 REFILL 10000 PERIOD 60000 MAX_DEBT 2000 \
    RULE win SLIDING_WINDOW LIMIT 100 PERIOD 60000 \
    RULE conc CONCURRENCY LIMIT 3 DEFAULT_TTL 30000

  redis_command $mfd RL.ACQUIRE rl:gw LEASE l1 TTL 15000 COST rpm 1 tpm 4000 win 2 conc 1
  redis_command $mfd RL.ACQUIRE rl:gw LEASE l2 COST rpm 1 tpm 4000 win 2 conc 1
  redis_command $mfd RL.ACQUIRE rl:gw LEASE l_adj TTL 15000 COST tpm 1000 conc 1
  # Rejected acquire (must not diverge master/replica)
  redis_command $mfd RL.ACQUIRE rl:gw LEASE l3 TTL 15000 COST rpm 1 tpm 1000 conc 1
  # Renew + Settle (ACTUAL & ADJUST) + Release (with and without REFUND_ALL)
  redis_command $mfd RL.RENEW rl:gw l1 TTL 20000
  redis_command $mfd RL.SETTLE rl:gw l1 ACTUAL tpm 1200
  redis_command $mfd RL.SETTLE rl:gw l_adj ADJUST tpm 500
  redis_command $mfd RL.RELEASE rl:gw l2
  # RL.RULE.SET + RL.RULE.DEL + RL.RESET (single-rule & full on separate key)
  redis_command $mfd RL.RULE.SET rl:gw extra GCRA LIMIT 10 PERIOD 1000
  redis_command $mfd RL.RULE.DEL rl:gw extra
  redis_command $mfd RL.CREATE rl:reset_k RULE rpm GCRA LIMIT 10 PERIOD 1000 BURST 2 RULE conc CONCURRENCY LIMIT 2
  redis_command $mfd RL.ACQUIRE rl:reset_k LEASE rk1 TTL 5000 COST rpm 2 conc 1
  redis_command $mfd RL.RESET rl:reset_k RULE conc
  redis_command $mfd RL.RESET rl:reset_k

  # Fast path throttle + RL.CREATE with TTL (absolute PEXPIREAT replication)
  redis_command $mfd RL.THROTTLE rl:simple 100 60000 10 COST 3
  redis_command $mfd RL.CREATE rl:expiring TTL 60000 RULE rpm GCRA LIMIT 10 PERIOD 1000

  # Failing RL.RENEW on expired/missing lease must NOT diverge Master & Replica
  redis_command $mfd RL.ACQUIRE rl:gw LEASE l_short TTL 100 NOW 1000 COST conc 1
  catch {redis_command $mfd RL.RENEW rl:gw l_short TTL 5000 NOW 5000}
  catch {redis_command $mfd RL.RENEW rl:gw no_such_lease TTL 5000 NOW 5000}
  # Eviction-only RL.SETTLE on expired lease replicates eviction deterministically
  redis_command $mfd RL.SETTLE rl:gw l_short NOW 5000

  # Wait for replication sync
  assert_eq [redis_command $mfd WAIT 1 5000] 1 "replica acknowledged all writes"
  assert_eq [redis_command $rfd DEBUG DIGEST-VALUE rl:quota] [redis_command $mfd DEBUG DIGEST-VALUE rl:quota] \
    "Replica replays RL.RULE.SET and RL.ACQUIRE above local quotas"

  set md1 [redis_command $mfd DEBUG DIGEST-VALUE rl:gw]
  set rd1 [redis_command $rfd DEBUG DIGEST-VALUE rl:gw]
  assert_eq $rd1 $md1 "Master and Replica DEBUG DIGEST match for composite rl:gw (incl. SLIDING_WINDOW, ADJUST, eviction-only SETTLE, failing RENEW)"

  set md2 [redis_command $mfd DEBUG DIGEST-VALUE rl:simple]
  set rd2 [redis_command $rfd DEBUG DIGEST-VALUE rl:simple]
  assert_eq $rd2 $md2 "Master and Replica DEBUG DIGEST match for rl:simple"

  set md3 [redis_command $mfd DEBUG DIGEST-VALUE rl:expiring]
  set rd3 [redis_command $rfd DEBUG DIGEST-VALUE rl:expiring]
  assert_eq $rd3 $md3 "Master and Replica DEBUG DIGEST match for rl:expiring"
  set r_pttl [redis_command $rfd PTTL rl:expiring]
  assert_eq [expr {$r_pttl > 0}] 1 "Replica received absolute expiry for RL.CREATE TTL"

  set md4 [redis_command $mfd DEBUG DIGEST-VALUE rl:reset_k]
  set rd4 [redis_command $rfd DEBUG DIGEST-VALUE rl:reset_k]
  assert_eq $rd4 $md4 "Master and Replica DEBUG DIGEST match for rl:reset_k (single & full RL.RESET)"

  close $mfd
  close $rfd
} err]} {
  puts "FATAL ERROR: $err"
  incr failed
}

stop_server $r_pid $r_port
stop_server $m_pid $m_port
file delete -force $tmpdir

puts "=== gemini_ratelimit PSYNC replication tests: $passed passed, $failed failed ==="
if {$failed > 0} { exit 1 }
exit 0
