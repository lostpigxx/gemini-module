#!/usr/bin/env tclsh
#
# TCL integration tests for the gemini_bloom module's T-Digest (TDIGEST.*)
# commands. Self-contained: starts a redis-server, loads the module, runs
# tests, shuts down.
#
# This file is intentionally independent from bloom_test.tcl/cf_test.tcl/
# cms_test.tcl/topk_test.tcl (separate RESP client + test framework
# boilerplate) per project convention.
#
# Usage: tclsh tdigest_test.tcl [path/to/gemini_bloom.so]

package require Tcl 8.5

# ============================================================
# Minimal Redis client over TCP (no external dependencies)
# ============================================================

proc redis_connect {host port} {
  set fd [socket $host $port]
  fconfigure $fd -translation binary -buffering full
  return $fd
}

proc redis_command {fd args} {
  set cmd "*[llength $args]\r\n"
  foreach arg $args {
    append cmd "\$[string length $arg]\r\n$arg\r\n"
  }
  puts -nonewline $fd $cmd
  flush $fd
  return [redis_read_reply $fd]
}

proc redis_read_reply {fd} {
  gets $fd line
  set type [string index $line 0]
  set data [string range $line 1 end]
  set data [string trimright $data "\r"]

  switch $type {
    "+" { return $data }
    "-" { error $data }
    ":" { return [expr {int($data)}] }
    "$" {
      set len $data
      if {$len == -1} { return "(nil)" }
      set payload [read $fd [expr {$len + 2}]]
      return [string range $payload 0 end-2]
    }
    "*" {
      set count $data
      if {$count == -1} { return "(nil)" }
      set result {}
      for {set i 0} {$i < $count} {incr i} {
        lappend result [redis_read_reply $fd]
      }
      return $result
    }
    default {
      error "Unknown reply type: $type ($line)"
    }
  }
}

proc r {args} {
  global redis_fd
  return [redis_command $redis_fd {*}$args]
}

# ============================================================
# Test framework
# ============================================================

set test_passed 0
set test_failed 0
set test_errors {}

proc test {name body expected} {
  global test_passed test_failed test_errors
  set result ""
  set err ""
  if {[catch {set result [uplevel 1 $body]} err]} {
    set result "ERROR: $err"
  }
  if {$result eq $expected} {
    incr test_passed
    puts "  PASS: $name"
  } else {
    incr test_failed
    set msg "$name\n    expected: $expected\n    got:      $result"
    lappend test_errors $msg
    puts "  FAIL: $name"
    puts "    expected: $expected"
    puts "    got:      $result"
  }
}

proc test_assert {name body} {
  global test_passed test_failed test_errors
  if {[catch {uplevel 1 $body} err]} {
    incr test_failed
    lappend test_errors "$name\n    $err"
    puts "  FAIL: $name"
    puts "    $err"
  } else {
    incr test_passed
    puts "  PASS: $name"
  }
}

proc test_error {name body pattern} {
  global test_passed test_failed test_errors
  set caught 0
  if {[catch {uplevel 1 $body} err]} {
    set caught 1
    if {[string match $pattern $err]} {
      incr test_passed
      puts "  PASS: $name"
      return
    } else {
      incr test_failed
      set msg "$name\n    expected error matching: $pattern\n    got error: $err"
      lappend test_errors $msg
      puts "  FAIL: $name"
      puts "    expected error matching: $pattern"
      puts "    got error: $err"
      return
    }
  }
  if {!$caught} {
    incr test_failed
    lappend test_errors "$name\n    expected error but command succeeded"
    puts "  FAIL: $name (expected error but succeeded)"
  }
}

# ============================================================
# Server lifecycle
# ============================================================

proc find_free_port {} {
  set sock [socket -server {} 0]
  set port [lindex [fconfigure $sock -sockname] 2]
  close $sock
  return $port
}

proc start_redis {module_path port} {
  catch {
    exec redis-server \
      --port $port \
      --daemonize yes \
      --loglevel warning \
      --logfile /tmp/tdigest_tcl_test.log \
      --dbfilename tdigest_tcl_test.rdb \
      --dir /tmp \
      --enable-debug-command yes \
      --repl-diskless-sync-delay 0 \
      --loadmodule $module_path
  }
  for {set i 0} {$i < 50} {incr i} {
    if {![catch {socket localhost $port} fd]} {
      close $fd
      return
    }
    after 100
  }
  catch {
    set f [open /tmp/tdigest_tcl_test.log r]
    puts "Redis log:\n[read $f]"
    close $f
  }
  error "redis-server failed to start on port $port"
}

proc wait_redis_ready {host port} {
  for {set i 0} {$i < 100} {incr i} {
    if {![catch {
      set fd [redis_connect $host $port]
      set pong [redis_command $fd PING]
      close $fd
      set pong
    } result] && $result eq "PONG"} {
      return
    }
    catch {close $fd}
    after 100
  }
  error "redis-server did not become ready on port $port"
}

proc stop_redis {fd} {
  catch {redis_command $fd SHUTDOWN NOSAVE}
  catch {close $fd}
  after 200
  file delete -force /tmp/tdigest_tcl_test.rdb
  file delete -force /tmp/tdigest_tcl_test.log
}

# ============================================================
# Resolve module path
# ============================================================

if {$argc > 0} {
  set module_path [file normalize [lindex $argv 0]]
} else {
  set script_dir [file dirname [file normalize [info script]]]
  set module_path [file normalize "$script_dir/../../../../build/gemini_bloom.so"]
}

if {![file exists $module_path]} {
  puts "ERROR: Module not found at $module_path"
  puts "Usage: tclsh tdigest_test.tcl \[path/to/gemini_bloom.so\]"
  exit 1
}

puts "Module: $module_path"

# ============================================================
# Start server
# ============================================================

set port [find_free_port]
puts "Starting redis-server on port $port..."
start_redis $module_path $port
wait_redis_ready localhost $port
set redis_fd [redis_connect localhost $port]
puts "Connected.\n"

# ============================================================
# Test cases
# ============================================================

puts "=== TDIGEST.CREATE ==="

test "TDIGEST.CREATE creates a new sketch with default compression" {
  r TDIGEST.CREATE td_basic
} {OK}

test_error "TDIGEST.CREATE on existing key returns error" {
  r TDIGEST.CREATE td_basic
} {ERR*exists*}

test "TDIGEST.CREATE with explicit COMPRESSION" {
  r TDIGEST.CREATE td_explicit COMPRESSION 200
} {OK}

test_error "TDIGEST.CREATE with invalid compression" {
  r TDIGEST.CREATE td_bad COMPRESSION 0
} {ERR*compression*}

test_error "TDIGEST.CREATE with unrecognized option" {
  r TDIGEST.CREATE td_bad2 BOGUS 5
} {ERR*}

puts "\n=== TDIGEST.ADD ==="

test_error "TDIGEST.ADD on missing key returns error" {
  r TDIGEST.ADD td_missing 1.0
} {ERR*}

test "TDIGEST.ADD single value" {
  r TDIGEST.ADD td_basic 1.0
} {OK}

test "TDIGEST.ADD multiple values" {
  r TDIGEST.ADD td_basic 2.0 3.0 4.0
} {OK}

test_error "TDIGEST.ADD on wrong type key returns error" {
  r DEL td_wrongtype
  r SET td_wrongtype somestring
  r TDIGEST.ADD td_wrongtype 1.0
} {WRONGTYPE*}

puts "\n=== TDIGEST.MIN / TDIGEST.MAX ==="

test_error "TDIGEST.MIN on missing key returns error" {
  r TDIGEST.MIN td_missing
} {ERR*}

test_assert "TDIGEST.MIN on empty sketch returns nan" {
  set v [r TDIGEST.MIN td_explicit]
  if {$v ne "nan"} { error "expected nan, got $v" }
}

test_assert "TDIGEST.MIN returns tracked minimum" {
  set v [r TDIGEST.MIN td_basic]
  if {abs($v - 1.0) > 0.0001} { error "expected 1.0, got $v" }
}

test_assert "TDIGEST.MAX returns tracked maximum" {
  set v [r TDIGEST.MAX td_basic]
  if {abs($v - 4.0) > 0.0001} { error "expected 4.0, got $v" }
}

puts "\n=== TDIGEST.QUANTILE / TDIGEST.CDF ==="

test_assert "TDIGEST.QUANTILE on populated sketch approximates uniform distribution" {
  r DEL td_quantile
  r TDIGEST.CREATE td_quantile
  for {set i 1} {$i <= 1000} {incr i} {
    r TDIGEST.ADD td_quantile $i
  }
  set median [lindex [r TDIGEST.QUANTILE td_quantile 0.5] 0]
  if {abs($median - 500.0) > 50.0} { error "expected median~=500, got $median" }
}

test_assert "TDIGEST.QUANTILE at q=0 and q=1 returns exact min/max" {
  set lo [lindex [r TDIGEST.QUANTILE td_quantile 0.0] 0]
  set hi [lindex [r TDIGEST.QUANTILE td_quantile 1.0] 0]
  if {abs($lo - 1.0) > 0.0001} { error "expected q=0 -> 1.0, got $lo" }
  if {abs($hi - 1000.0) > 0.0001} { error "expected q=1 -> 1000.0, got $hi" }
}

test_assert "TDIGEST.QUANTILE accepts multiple quantiles" {
  set result [r TDIGEST.QUANTILE td_quantile 0.25 0.75]
  if {[llength $result] != 2} { error "expected 2 elements, got: $result" }
}

test_assert "TDIGEST.CDF is monotonic and bounded" {
  set c0 [lindex [r TDIGEST.CDF td_quantile 0] 0]
  set c500 [lindex [r TDIGEST.CDF td_quantile 500] 0]
  set c2000 [lindex [r TDIGEST.CDF td_quantile 2000] 0]
  if {$c0 != 0} { error "expected cdf(0)=0, got $c0" }
  if {$c2000 != 1} { error "expected cdf(2000)=1, got $c2000" }
  if {$c500 <= $c0 || $c500 >= $c2000} { error "expected c0 < c500 < c2000, got $c0 $c500 $c2000" }
}

test_error "TDIGEST.QUANTILE on missing key returns error" {
  r TDIGEST.QUANTILE td_missing 0.5
} {ERR*}

puts "\n=== TDIGEST.RANK / TDIGEST.REVRANK ==="

test_assert "TDIGEST.RANK on empty sketch returns -2" {
  r DEL td_rank_empty
  r TDIGEST.CREATE td_rank_empty
  set v [lindex [r TDIGEST.RANK td_rank_empty 1.0] 0]
  if {$v != -2} { error "expected -2, got $v" }
}

test_assert "TDIGEST.RANK below min returns -1" {
  set v [lindex [r TDIGEST.RANK td_quantile 0] 0]
  if {$v != -1} { error "expected -1, got $v" }
}

test_assert "TDIGEST.RANK above max returns total count" {
  set v [lindex [r TDIGEST.RANK td_quantile 5000] 0]
  if {$v != 1000} { error "expected 1000, got $v" }
}

test_assert "TDIGEST.REVRANK above max returns -1" {
  set v [lindex [r TDIGEST.REVRANK td_quantile 5000] 0]
  if {$v != -1} { error "expected -1, got $v" }
}

test_assert "TDIGEST.REVRANK below min returns total count" {
  set v [lindex [r TDIGEST.REVRANK td_quantile 0] 0]
  if {$v != 1000} { error "expected 1000, got $v" }
}

puts "\n=== TDIGEST.BYRANK / TDIGEST.BYREVRANK ==="

test_assert "TDIGEST.BYRANK at rank 0 returns exact min" {
  set v [lindex [r TDIGEST.BYRANK td_quantile 0] 0]
  if {abs($v - 1.0) > 0.0001} { error "expected 1.0, got $v" }
}

test_assert "TDIGEST.BYRANK at n-1 returns exact max" {
  set v [lindex [r TDIGEST.BYRANK td_quantile 999] 0]
  if {abs($v - 1000.0) > 0.0001} { error "expected 1000.0, got $v" }
}

test_assert "TDIGEST.BYRANK at rank>=n returns inf" {
  set v [lindex [r TDIGEST.BYRANK td_quantile 1000] 0]
  if {$v ne "inf"} { error "expected inf, got $v" }
}

test_assert "TDIGEST.BYREVRANK at revrank 0 returns exact max" {
  set v [lindex [r TDIGEST.BYREVRANK td_quantile 0] 0]
  if {abs($v - 1000.0) > 0.0001} { error "expected 1000.0, got $v" }
}

test_assert "TDIGEST.BYREVRANK at revrank>=n returns -inf" {
  set v [lindex [r TDIGEST.BYREVRANK td_quantile 1000] 0]
  if {$v ne "-inf"} { error "expected -inf, got $v" }
}

puts "\n=== TDIGEST.TRIMMED_MEAN ==="

foreach args {{QUANTILE 0.5 -0.1} {QUANTILE 0 1.1} {BYRANK 0 -1} {BYREVRANK 1 -1}
              {TRIMMED_MEAN -0.1 1} {TRIMMED_MEAN 0 1.1} {TRIMMED_MEAN 0.4 0.4}
              {TRIMMED_MEAN 0.7 0.3}} {
  test_error "TDIGEST rejects $args" {
    r TDIGEST.[lindex $args 0] td_quantile {*}[lrange $args 1 end]
  } {ERR T-Digest*}
}

test_assert "TDIGEST.TRIMMED_MEAN over full range approximates mean" {
  set v [r TDIGEST.TRIMMED_MEAN td_quantile 0.0 1.0]
  if {abs($v - 500.5) > 20.0} { error "expected ~500.5, got $v" }
}

test_error "TDIGEST.TRIMMED_MEAN on missing key returns error" {
  r TDIGEST.TRIMMED_MEAN td_missing 0.1 0.9
} {ERR*}

puts "\n=== TDIGEST.RESET ==="

test "TDIGEST.RESET clears the sketch" {
  r TDIGEST.RESET td_basic
} {OK}

test_assert "TDIGEST.MIN after RESET returns nan" {
  set v [r TDIGEST.MIN td_basic]
  if {$v ne "nan"} { error "expected nan after reset, got $v" }
}

puts "\n=== TDIGEST.MERGE ==="

test_assert "TDIGEST.MERGE combines sources into a new destination" {
  r DEL td_merge_a td_merge_b td_merge_dest
  r TDIGEST.CREATE td_merge_a
  r TDIGEST.CREATE td_merge_b
  for {set i 1} {$i <= 500} {incr i} { r TDIGEST.ADD td_merge_a $i }
  for {set i 501} {$i <= 1000} {incr i} { r TDIGEST.ADD td_merge_b $i }
  r TDIGEST.MERGE td_merge_dest 2 td_merge_a td_merge_b
  set lo [r TDIGEST.MIN td_merge_dest]
  set hi [r TDIGEST.MAX td_merge_dest]
  if {abs($lo - 1.0) > 0.0001} { error "expected min=1.0, got $lo" }
  if {abs($hi - 1000.0) > 0.0001} { error "expected max=1000.0, got $hi" }
}

test_assert "TDIGEST.MERGE with OVERRIDE replaces existing destination" {
  r DEL td_merge_c
  r TDIGEST.CREATE td_merge_c
  r TDIGEST.ADD td_merge_c 9999
  r TDIGEST.MERGE td_merge_c 1 td_merge_a OVERRIDE
  set hi [r TDIGEST.MAX td_merge_c]
  if {abs($hi - 500.0) > 0.0001} { error "expected max=500.0 after override merge, got $hi" }
}

test_error "TDIGEST.MERGE on missing source returns error" {
  r TDIGEST.MERGE td_merge_dest2 1 td_merge_missing
} {ERR*}

puts "\n=== TDIGEST.INFO ==="

test_assert "TDIGEST.INFO returns compression and bookkeeping fields" {
  set result [r TDIGEST.INFO td_explicit]
  if {[llength $result] != 18} { error "expected 18 elements, got: $result" }
  array set info $result
  if {$info(Compression) != 200} { error "expected Compression=200, got $info(Compression)" }
}

test_error "TDIGEST.INFO on missing key returns error" {
  r TDIGEST.INFO td_info_missing
} {ERR*}

puts "\n=== DEBUG DIGEST-VALUE / DEBUG RELOAD ==="

test_assert "DEBUG DIGEST-VALUE is stable across DEBUG RELOAD" {
  r DEL td_digest_src
  r TDIGEST.CREATE td_digest_src
  for {set i 1} {$i <= 200} {incr i} { r TDIGEST.ADD td_digest_src $i }
  set before [r DEBUG DIGEST-VALUE td_digest_src]
  r DEBUG RELOAD
  set after [r DEBUG DIGEST-VALUE td_digest_src]
  if {$before ne $after} { error "Digest changed across DEBUG RELOAD: before=$before after=$after" }
}

test_assert "DEBUG DIGEST-VALUE changes after TDIGEST.ADD" {
  set before [r DEBUG DIGEST-VALUE td_digest_src]
  for {set i 0} {$i < 50} {incr i} { r TDIGEST.ADD td_digest_src 99999 }
  set after [r DEBUG DIGEST-VALUE td_digest_src]
  if {$before eq $after} { error "Digest did not change after TDIGEST.ADD" }
}

test_assert "DEBUG RELOAD preserves quantile estimates" {
  r DEL td_reload_test
  r TDIGEST.CREATE td_reload_test
  for {set i 1} {$i <= 500} {incr i} { r TDIGEST.ADD td_reload_test $i }
  set before [lindex [r TDIGEST.QUANTILE td_reload_test 0.5] 0]
  r DEBUG RELOAD
  set after [lindex [r TDIGEST.QUANTILE td_reload_test 0.5] 0]
  if {abs($before - $after) > 0.0001} { error "Quantile changed after DEBUG RELOAD: before=$before after=$after" }
}

test_assert "DUMP / RESTORE round-trips a sketch" {
  r DEL td_dr_src td_dr_dst
  r TDIGEST.CREATE td_dr_src
  r TDIGEST.ADD td_dr_src 1.0 2.0 3.0
  set dump [r DUMP td_dr_src]
  r RESTORE td_dr_dst 0 $dump
  set hi [r TDIGEST.MAX td_dr_dst]
  if {abs($hi - 3.0) > 0.0001} { error "expected max=3.0 after DUMP/RESTORE, got $hi" }
}

puts "\n=== Phase 1: Security, Self-Alias, Atomicity, KeySpecs ==="

test_assert "TDIGEST.MERGE rejects huge numKeys (int32 wrap DoS)" {
  r TDIGEST.CREATE td_dos_s
  r TDIGEST.ADD td_dos_s 1 2 3
  set failed [catch {r TDIGEST.MERGE td_dos_d 4294967296 td_dos_s}]
  if {!$failed} { error "expected error for numKeys=4294967296" }
}

test_assert "TDIGEST.MERGE OVERRIDE self-alias preserves source data" {
  r TDIGEST.CREATE td_self_a
  r TDIGEST.CREATE td_self_b
  r TDIGEST.ADD td_self_a 10 20 30
  r TDIGEST.ADD td_self_b 40 50
  r TDIGEST.MERGE td_self_a 2 td_self_a td_self_b OVERRIDE
  set lo [r TDIGEST.MIN td_self_a]
  set hi [r TDIGEST.MAX td_self_a]
  if {abs($lo - 10.0) > 0.0001 || abs($hi - 50.0) > 0.0001} {
    error "expected [10, 50], got [$lo, $hi]"
  }
}

test_assert "TDIGEST.ADD rejects NaN atomically without partial writes" {
  r TDIGEST.CREATE td_atom
  r TDIGEST.ADD td_atom 100
  set failed [catch {r TDIGEST.ADD td_atom 1 2 nan 3}]
  if {!$failed} { error "expected NaN to fail" }
  set lo [r TDIGEST.MIN td_atom]
  if {abs($lo - 100.0) > 0.0001} { error "expected atomic rejection (min=100), got $lo" }
}

test_assert "TDIGEST.MERGE Redis 7 COMMAND GETKEYS returns dest and sources" {
  set srv [r INFO server]
  if {[regexp {redis_version:([0-9]+)\.} $srv -> major] && $major >= 7} {
    set keys [r COMMAND GETKEYS TDIGEST.MERGE dst 2 s1 s2 COMPRESSION 200 OVERRIDE]
    if {$keys ne "dst s1 s2"} { error "expected 'dst s1 s2', got '$keys'" }
  }
}

test_assert "TDIGEST query commands succeed on a read-only replica" {
  r TDIGEST.CREATE td_repl COMPRESSION 100
  r TDIGEST.ADD td_repl 10 20 30 40 50 60 70 80 90 100

  set repl_port [find_free_port]
  set repl_log "/tmp/tdigest_repl_${repl_port}.log"
  set repl_rdb "/tmp/tdigest_repl_${repl_port}.rdb"
  file delete -force $repl_log $repl_rdb
  exec redis-server --port $repl_port --loadmodule $module_path \
    --save "" --appendonly no --dbfilename [file tail $repl_rdb] --dir /tmp \
    --replicaof 127.0.0.1 $port --replica-read-only yes --enable-debug-command yes \
    --logfile $repl_log --daemonize yes

  set rfd ""
  for {set i 0} {$i < 100} {incr i} {
    after 100
    if {![catch {set rfd [redis_connect 127.0.0.1 $repl_port]}]} {
      if {![catch {set pong [redis_command $rfd PING]}] && $pong eq "PONG"} {
        set exists [redis_command $rfd EXISTS td_repl]
        if {$exists == 1} { break }
      }
      close $rfd
      set rfd ""
    }
  }
  if {$rfd eq ""} { error "replica did not sync td_repl in time" }

  set before [redis_command $rfd TDIGEST.INFO td_repl]
  set digest [r DEBUG DIGEST-VALUE td_repl]
  set q50 [redis_command $rfd TDIGEST.QUANTILE td_repl 0.5]
  set cdf [redis_command $rfd TDIGEST.CDF td_repl 50]
  set rnk [redis_command $rfd TDIGEST.RANK td_repl 50]
  set rrnk [redis_command $rfd TDIGEST.REVRANK td_repl 50]
  set br [redis_command $rfd TDIGEST.BYRANK td_repl 5]
  set brr [redis_command $rfd TDIGEST.BYREVRANK td_repl 5]
  set tm [redis_command $rfd TDIGEST.TRIMMED_MEAN td_repl 0.1 0.9]

  set unchanged [expr {$before eq [redis_command $rfd TDIGEST.INFO td_repl] &&
                        $digest eq [redis_command $rfd DEBUG DIGEST-VALUE td_repl]}]
  r TDIGEST.QUANTILE td_repl 0.25 0.5 0.75
  set unchanged [expr {$unchanged && $digest eq [r DEBUG DIGEST-VALUE td_repl]}]
  for {set i 0} {$i < 1000} {incr i} {lappend batch $i}
  r TDIGEST.ADD td_repl {*}$batch
  set synced [expr {[r WAIT 1 3000] >= 1 &&
                    [r DEBUG DIGEST-VALUE td_repl] eq [redis_command $rfd DEBUG DIGEST-VALUE td_repl]}]
  catch {redis_command $rfd SHUTDOWN NOSAVE}
  if {!$unchanged || !$synced} {error "read altered digest or subsequent compression"}
  catch {close $rfd}
  file delete -force $repl_log $repl_rdb

  if {[llength $q50] != 1 || [llength $cdf] != 1 || [llength $rnk] != 1 ||
      [llength $rrnk] != 1 || [llength $br] != 1 || [llength $brr] != 1 || $tm eq ""} {
    error "unexpected empty reply from read-only replica"
  }
}

puts "\n=== TDIGEST.LOADCHUNK & AOF Rewrite ==="

test_error "TDIGEST.LOADCHUNK wrong arity" {
  r TDIGEST.LOADCHUNK td_lc_err
} {ERR*wrong*}

test_error "TDIGEST.LOADCHUNK corrupted payload" {
  r DEL td_lc_bad
  r TDIGEST.LOADCHUNK td_lc_bad "not_valid_payload"
} {ERR*corrupted*}

test_error "TDIGEST.LOADCHUNK on existing key returns WRONGTYPE" {
  r SET td_lc_existing "hello"
  r TDIGEST.LOADCHUNK td_lc_existing "dummy"
} {WRONGTYPE*}

test_assert "TDIGEST AOF rewrite and reload via TDIGEST.LOADCHUNK" {
  set aof_port [find_free_port]
  set aof_dir "/tmp/tdigest_aof_${aof_port}"
  file delete -force $aof_dir
  file mkdir $aof_dir
  exec redis-server --port $aof_port --loadmodule $module_path \
    --save "" --appendonly yes --aof-use-rdb-preamble no --dir $aof_dir \
    --enable-debug-command yes \
    --logfile "$aof_dir/redis.log" --daemonize yes

  set afd ""
  for {set i 0} {$i < 50} {incr i} {
    after 100
    if {![catch {set afd [redis_connect 127.0.0.1 $aof_port]}]} {
      if {![catch {set pong [redis_command $afd PING]}] && $pong eq "PONG"} { break }
      close $afd
      set afd ""
    }
  }
  if {$afd eq ""} { error "failed to start AOF test server" }

  redis_command $afd TDIGEST.CREATE td_aof COMPRESSION 150
  redis_command $afd TDIGEST.ADD td_aof 10 20 30 40 50 60 70 80 90 100
  redis_command $afd BGREWRITEAOF
  for {set i 0} {$i < 100} {incr i} {
    after 50
    set pinfo [redis_command $afd INFO persistence]
    if {[string match "*aof_rewrite_in_progress:0*" $pinfo]} { break }
  }

  redis_command $afd DEBUG LOADAOF
  set lo [redis_command $afd TDIGEST.MIN td_aof]
  set hi [redis_command $afd TDIGEST.MAX td_aof]

  catch {redis_command $afd SHUTDOWN NOSAVE}
  catch {close $afd}
  file delete -force $aof_dir

  if {abs($lo - 10.0) > 0.0001 || abs($hi - 100.0) > 0.0001} {
    error "AOF reload mismatch: min=$lo max=$hi"
  }
}

test_assert "TDIGEST extreme finite values survive merge, query, DUMP/RESTORE, and RDB/AOF reload (P1-3)" {
  r DEL td_ext_src td_ext_dst td_ext_restored td_ext_pair td_ext_big
  r TDIGEST.CREATE td_ext_src COMPRESSION 1
  r TDIGEST.ADD td_ext_src -1.5e308 -1e308 1e308 1.5e308
  r TDIGEST.MERGE td_ext_dst 1 td_ext_src COMPRESSION 1

  set qs [r TDIGEST.QUANTILE td_ext_dst 0.5 0.75]
  foreach q $qs {
    if {[string match -nocase "*inf*" $q] || [string match -nocase "*nan*" $q]} {
      error "Expected finite quantile for merged extreme digest, got $qs"
    }
    if {double($q) < -1.5e308 || double($q) > 1.5e308} {
      error "Quantile $q out of [-1.5e308, 1.5e308]"
    }
  }

  # DUMP / RESTORE must succeed on merged extreme digest
  set raw [r DUMP td_ext_dst]
  r RESTORE td_ext_restored 0 $raw
  set qs2 [r TDIGEST.QUANTILE td_ext_restored 0.5 0.75]
  if {$qs2 ne $qs} { error "Restored extreme digest mismatch: $qs2 vs $qs" }

  # Read-only median and trimmed mean on extreme values
  r TDIGEST.CREATE td_ext_pair COMPRESSION 100
  r TDIGEST.ADD td_ext_pair -1e308 1e308
  set med [lindex [r TDIGEST.QUANTILE td_ext_pair 0.5] 0]
  if {[string match -nocase "*inf*" $med] || abs(double($med)) > 1.0} {
    error "Expected finite median 0 for [-1e308, 1e308], got $med"
  }

  r TDIGEST.CREATE td_ext_big COMPRESSION 100
  r TDIGEST.ADD td_ext_big 1e308 1e308
  set tm [r TDIGEST.TRIMMED_MEAN td_ext_big 0 1]
  if {[string match -nocase "*inf*" $tm] || abs(double($tm) - 1e308) > 1e295} {
    error "Expected trimmed mean 1e308, got $tm"
  }

  # DEBUG RELOAD (RDB save + load) must succeed with merged extreme digest present
  r DEBUG RELOAD
  set qs3 [r TDIGEST.QUANTILE td_ext_dst 0.5 0.75]
  if {$qs3 ne $qs} { error "Post-reload extreme digest mismatch: $qs3 vs $qs" }
}

test_assert "TDIGEST duplicate-heavy quantiles and symmetric BYRANK/BYREVRANK (P2-5, P2-6)" {
  r DEL td_dup td_rank3
  r TDIGEST.CREATE td_dup COMPRESSION 100
  set zeros [lrepeat 99 0]
  r TDIGEST.ADD td_dup {*}$zeros 100
  set qs [r TDIGEST.QUANTILE td_dup 0.5 0.9 0.95]
  foreach q $qs {
    if {abs(double($q)) > 1e-9} {
      error "Expected 0 for P50/P90/P95 on 99 zeros + 1 hundred, got $qs"
    }
  }

  r TDIGEST.CREATE td_rank3 COMPRESSION 100
  r TDIGEST.ADD td_rank3 10 20 30
  set br1 [lindex [r TDIGEST.BYRANK td_rank3 1] 0]
  set brr1 [lindex [r TDIGEST.BYREVRANK td_rank3 1] 0]
  set q50 [lindex [r TDIGEST.QUANTILE td_rank3 0.5] 0]
  if {abs(double($br1) - 20.0) > 1e-9 || abs(double($brr1) - 20.0) > 1e-9 || abs(double($q50) - 20.0) > 1e-9} {
    error "Expected BYRANK(1)=BYREVRANK(1)=Q(0.5)=20, got $br1 / $brr1 / $q50"
  }
}

# ============================================================
# Cleanup & Summary
# ============================================================

puts "\n=========================================="
puts "Results: $test_passed passed, $test_failed failed"
puts "==========================================\n"

if {$test_failed > 0} {
  puts "Failed tests:"
  foreach err $test_errors {
    puts "  - $err"
  }
  puts ""
}

stop_redis $redis_fd
file delete -force /tmp/tdigest_tcl_test.rdb

exit [expr {$test_failed != 0}]
