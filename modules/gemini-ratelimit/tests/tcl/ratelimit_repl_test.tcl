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
  redis_send_raw $fd {*}$args
  return [lindex [redis_read_reply_typed $fd] 1]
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

set mod_path [file normalize [expr {$argc > 0 ? [lindex $argv 0] : "./build/gemini_ratelimit.so"}]]
set server_bin [find_redis_bin]
set tmpdir "/tmp/gemini_rl_repl_[pid]"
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
  set m_port [find_free_port]
  set mfd [StartReplicaTestNode $server_bin $mod_path $m_port "$tmpdir/m" {}]
  set rfd [StartReplicaTestNode $server_bin $mod_path [find_free_port] "$tmpdir/r" \
      [list --replicaof 127.0.0.1 $m_port]]
  WaitForFullSync $mfd $rfd 1 5000

  # Set different default-lease-ttl-ms on replica to verify master replicates resolved effective TTL
  redis_command $rfd CONFIG SET GeminiRateLimit.default-lease-ttl-ms 1000

  # The primary admits more rules and leases than this replica would accept locally.
  redis_command $rfd CONFIG SET GeminiRateLimit.max-rules-per-key 2 GeminiRateLimit.max-leases-per-key 1
  redis_command $mfd RL.CREATE rl:quota RULE conc CONCURRENCY LIMIT 10 RULE one GCRA LIMIT 5 PERIOD 1000
  redis_command $mfd RL.RULE.SET rl:quota two GCRA LIMIT 5 PERIOD 1000
  # RULE.SET must also transmit the resolved primary default, even on a replica with a different TTL.
  redis_command $mfd RL.RULE.SET rl:quota more CONCURRENCY LIMIT 2 NOW 0
  redis_command $mfd RL.THROTTLE rl:quota 2 1000 1 NOW 0
  # Exercise both rule storage and canonical replication beyond their inline capacity.
  set rules {}
  for {set i 1} {$i <= 9} {incr i} {
    lappend rules RULE b$i TOKEN_BUCKET CAPACITY 100 REFILL $i PERIOD 500 MAX_DEBT $i
  }
  redis_command $mfd RL.CREATE rl:many {*}$rules
  # Exceed the eight inline cost slots, split the costs at LEASE and NOW, and
  # use the primary's default TTL despite the replica's local setting.
  set many [redis_command $mfd RL.ACQUIRE rl:many COST b1 1 b2 2 b3 3 b4 4 LEASE "id\x00many" \
    COST b5 5 b6 6 NOW 100 COST b7 7 b8 8 b9 9 NOW 0]
  assert_eq [dict get $many allowed] 1 "nine costs admitted"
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

  # Explicit logical time and a primary-resolved wall clock both survive rate changes.
  redis_command $mfd RL.CREATE rl:rates RULE g GCRA LIMIT 10 PERIOD 1000 BURST 10 \
      RULE b TOKEN_BUCKET CAPACITY 10 REFILL 1 PERIOD 60000
  redis_command $mfd RL.ACQUIRE rl:rates NOW 0 COST g 10 b 10
  redis_command $mfd RL.RULE.SET rl:rates g GCRA LIMIT 1 PERIOD 1000 BURST 10 NOW 250
  redis_command $mfd RL.RULE.SET rl:rates b TOKEN_BUCKET CAPACITY 10 REFILL 2 PERIOD 60000 NOW 20000
  redis_command $mfd RL.CREATE rl:wall RULE b TOKEN_BUCKET CAPACITY 10 REFILL 1 PERIOD 60000
  redis_command $mfd RL.ACQUIRE rl:wall COST b 10
  redis_command $mfd RL.RULE.SET rl:wall b TOKEN_BUCKET CAPACITY 10 REFILL 2 PERIOD 60000

  redis_command $mfd RL.CREATE rl:credit RULE default GCRA LIMIT 1 PERIOD 60000 BURST 2 \
      RULE b TOKEN_BUCKET CAPACITY 2 REFILL 1 PERIOD 60000
  redis_command $mfd RL.ACQUIRE rl:credit NOW 0 COST default 2 b 2
  redis_command $mfd RL.THROTTLE rl:credit 1 1000 2 COST 0 NOW 20000
  redis_command $mfd RL.RULE.SET rl:credit b TOKEN_BUCKET CAPACITY 2 REFILL 1 PERIOD 1000 NOW 20000

  # Wait for replication sync
  assert_eq [AssertReplicaCaughtUp $mfd $rfd] 1 "replica acknowledged all writes"
  assert_eq [redis_command $rfd DEBUG DIGEST-VALUE rl:quota] [redis_command $mfd DEBUG DIGEST-VALUE rl:quota] \
    "Replica replays RULE.SET, THROTTLE and ACQUIRE above local quotas"

  assert_eq [redis_command $rfd DEBUG DIGEST-VALUE rl:many] [redis_command $mfd DEBUG DIGEST-VALUE rl:many] \
    "Replica received all nine token buckets, costs and the lease"
  foreach key {rl:rates rl:wall rl:credit} {
    assert_eq [redis_command $rfd DEBUG DIGEST-VALUE $key] [redis_command $mfd DEBUG DIGEST-VALUE $key] \
      "replicated rate change uses primary timestamp for $key"
  }
  redis_command $mfd RL.THROTTLE rl:credit 1 60000 2 COST 0 NOW 21000
  redis_command $mfd RL.RULE.SET rl:credit b TOKEN_BUCKET CAPACITY 2 REFILL 1 PERIOD 60000 NOW 21000
  assert_eq [AssertReplicaCaughtUp $mfd $rfd] 1 "replica acknowledged restored periods"
  foreach now {60999 61000} {
    set peek [redis_command $rfd RL.PEEK rl:credit NOW $now COST default 2 b 2]
    assert_eq [dict get $peek allowed] [expr {$now == 61000}] "replica recovery at $now"
  }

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

StopReplicaTestNodes $failed
file delete -force $tmpdir

puts "=== gemini_ratelimit PSYNC replication tests: $passed passed, $failed failed ==="
if {$failed > 0} { exit 1 }
exit 0
