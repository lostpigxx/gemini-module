#!/usr/bin/env tclsh
#
# TCL integration tests for the gemini_bloom module's Count-Min Sketch (CMS.*)
# commands. Self-contained: starts a redis-server, loads the module, runs
# tests, shuts down.
#
# This file is intentionally independent from bloom_test.tcl/cf_test.tcl
# (separate RESP client + test framework boilerplate) per project convention.
#
# Usage: tclsh cms_test.tcl [path/to/gemini_bloom.so]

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

set test_dir "/tmp/cms_tcl_test_[pid]"
file delete -force $test_dir
file mkdir $test_dir

source [file join [file dirname [info script]] server_helpers.tcl]

proc stop_redis {fd} {
  global test_dir
  catch {redis_command $fd SHUTDOWN NOSAVE}
  catch {close $fd}
  after 200
  catch {file delete -force $test_dir}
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
  puts "Usage: tclsh cms_test.tcl \[path/to/gemini_bloom.so\]"
  exit 1
}

puts "Module: $module_path"

# ============================================================
# Start server
# ============================================================

set port [find_free_port]
puts "Starting redis-server on port $port..."
set redis_fd [start_redis $port $::test_dir cms_tcl_test.rdb]
puts "Connected.\n"

# ============================================================
# Test cases
# ============================================================

puts "=== CMS.INITBYDIM ==="

test "CMS.INITBYDIM creates a new sketch" {
  r CMS.INITBYDIM cms_basic 1000 5
} {OK}

test_error "CMS.INITBYDIM on existing key returns error" {
  r CMS.INITBYDIM cms_basic 1000 5
} {ERR*exists*}

test_error "CMS.INITBYDIM with invalid width (0)" {
  r CMS.INITBYDIM cms_width0 0 5
} {ERR*width*}

test_error "CMS.INITBYDIM with invalid depth (0)" {
  r CMS.INITBYDIM cms_depth0 100 0
} {ERR*depth*}

puts "\n=== CMS.INITBYPROB ==="

test "CMS.INITBYPROB creates a new sketch" {
  r CMS.INITBYPROB cms_prob 0.01 0.01
} {OK}

test_error "CMS.INITBYPROB on existing key returns error" {
  r CMS.INITBYPROB cms_prob 0.01 0.01
} {ERR*exists*}

test_error "CMS.INITBYPROB with invalid error rate" {
  r CMS.INITBYPROB cms_prob_bad -1 0.01
} {ERR*}

puts "\n=== CMS.INCRBY / CMS.QUERY ==="

test_error "CMS.INCRBY on missing key returns error" {
  r CMS.INCRBY cms_missing item 1
} {ERR*}

test "CMS.INCRBY supports signed increments" {
  r CMS.INITBYDIM cms_signed 100 3
  r CMS.INCRBY cms_signed x 5
  r CMS.INCRBY cms_signed x -2
  r CMS.QUERY cms_signed x
} 3

test "CMS.INCRBY single item" {
  r CMS.INCRBY cms_basic foo 5
} {5}

test "CMS.QUERY returns incremented count" {
  r CMS.QUERY cms_basic foo
} {5}

test "CMS.INCRBY multiple items" {
  r CMS.INCRBY cms_basic bar 3 baz 7
} {3 7}

test "CMS.QUERY multiple items" {
  r CMS.QUERY cms_basic foo bar baz
} {5 3 7}

test "CMS.QUERY on absent item returns 0" {
  r CMS.QUERY cms_basic never_added
} {0}

test "CMS.INCRBY accumulates on repeated calls" {
  r CMS.INCRBY cms_basic foo 10
} {15}

test_error "CMS.QUERY on missing key returns error" {
  r CMS.QUERY cms_missing item
} {ERR*}

test_error "CMS.INCRBY on wrong type key returns error" {
  r DEL cms_wrongtype
  r SET cms_wrongtype somestring
  r CMS.INCRBY cms_wrongtype item 1
} {WRONGTYPE*}

puts "\n=== CMS.MERGE ==="

test_assert "CMS.MERGE combines sources with weights" {
  r DEL cms_merge_dst cms_merge_a cms_merge_b
  r CMS.INITBYDIM cms_merge_dst 500 4
  r CMS.INITBYDIM cms_merge_a 500 4
  r CMS.INITBYDIM cms_merge_b 500 4
  r CMS.INCRBY cms_merge_a shared 10
  r CMS.INCRBY cms_merge_b shared 20
  r CMS.MERGE cms_merge_dst 2 cms_merge_a cms_merge_b WEIGHTS 1 2
  set result [r CMS.QUERY cms_merge_dst shared]
  if {$result < 50} { error "expected merged count >= 50, got $result" }
}

test_error "CMS.MERGE rejects mismatched width/depth" {
  r DEL cms_merge_dst2 cms_merge_small
  r CMS.INITBYDIM cms_merge_dst2 500 4
  r CMS.INITBYDIM cms_merge_small 100 4
  r CMS.MERGE cms_merge_dst2 1 cms_merge_small
} {ERR*}

test_error "CMS.MERGE on missing destination key returns error" {
  r CMS.MERGE cms_merge_missing 1 cms_merge_a
} {ERR*}

puts "\n=== CMS.INFO ==="

test "CMS.INFO returns width/depth/count fields" {
  r DEL cms_info_test
  r CMS.INITBYDIM cms_info_test 200 4
  r CMS.INCRBY cms_info_test x 3
  r CMS.INFO cms_info_test
} {width 200 depth 4 count 3}

test_error "CMS.INFO on missing key returns error" {
  r CMS.INFO cms_info_missing
} {ERR*}

puts "\n=== DEBUG DIGEST-VALUE / DEBUG RELOAD ==="

test_assert "DEBUG DIGEST-VALUE is stable across DEBUG RELOAD" {
  r DEL cms_digest_src
  r CMS.INITBYDIM cms_digest_src 500 4
  for {set i 0} {$i < 50} {incr i} {
    r CMS.INCRBY cms_digest_src "cmsdigest_item_$i" [expr {$i + 1}]
  }
  set before [r DEBUG DIGEST-VALUE cms_digest_src]
  r DEBUG RELOAD
  set after [r DEBUG DIGEST-VALUE cms_digest_src]
  if {$before ne $after} { error "Digest changed across DEBUG RELOAD: before=$before after=$after" }
}

test_assert "DEBUG DIGEST-VALUE changes after CMS.INCRBY" {
  set before [r DEBUG DIGEST-VALUE cms_digest_src]
  r CMS.INCRBY cms_digest_src cmsdigest_new_item 1
  set after [r DEBUG DIGEST-VALUE cms_digest_src]
  if {$before eq $after} { error "Digest did not change after CMS.INCRBY" }
}

test_assert "DEBUG RELOAD preserves counts" {
  r DEL cms_reload_test
  r CMS.INITBYDIM cms_reload_test 1000 5
  set items {}
  for {set i 0} {$i < 200} {incr i} {
    set item "cmsreload_item_$i"
    r CMS.INCRBY cms_reload_test $item [expr {$i + 1}]
    lappend items $item
  }
  set before {}
  foreach item $items { lappend before [r CMS.QUERY cms_reload_test $item] }
  r DEBUG RELOAD
  set after {}
  foreach item $items { lappend after [r CMS.QUERY cms_reload_test $item] }
  if {$before ne $after} { error "Counts changed after DEBUG RELOAD" }
}

test_assert "DUMP / RESTORE round-trips a sketch" {
  r DEL cms_dr_src cms_dr_dst
  r CMS.INITBYDIM cms_dr_src 300 4
  r CMS.INCRBY cms_dr_src dumpitem 42
  set dump [r DUMP cms_dr_src]
  r RESTORE cms_dr_dst 0 $dump
  set q [r CMS.QUERY cms_dr_dst dumpitem]
  if {$q != 42} { error "expected 42 after DUMP/RESTORE, got $q" }
}

# ============================================================
# Phase 1: Security, Atomicity, Self-Alias, Redis 7 KeySpecs
# ============================================================

puts "\n=== Phase 1: Security & KeySpecs ==="

test_assert "CMS.MERGE rejects huge numKeys (int32 wrap DoS)" {
  r CMS.INITBYDIM cms_dos_dst 100 3
  r CMS.INITBYDIM cms_dos_src 100 3
  set failed 0
  if {[catch {r CMS.MERGE cms_dos_dst 4294967296 cms_dos_src} err]} {
    set failed 1
  }
  if {!$failed} { error "expected error for numKeys=4294967296" }
}

test_assert "CMS.MERGE self-alias preserves destination data" {
  r CMS.INITBYDIM cms_self_a 200 4
  r CMS.INITBYDIM cms_self_b 200 4
  r CMS.INCRBY cms_self_a foo 10
  r CMS.INCRBY cms_self_b foo 5
  r CMS.MERGE cms_self_a 2 cms_self_a cms_self_b WEIGHTS 2 3
  set q [r CMS.QUERY cms_self_a foo]
  if {$q != 35} { error "expected 35, got $q" }
}

test_assert "CMS.MERGE rejects NaN and negative weights" {
  set failed1 [catch {r CMS.MERGE cms_self_a 1 cms_self_b WEIGHTS nan}]
  set failed2 [catch {r CMS.MERGE cms_self_a 1 cms_self_b WEIGHTS -1}]
  if {!$failed1 || !$failed2} { error "expected NaN and negative weights to fail" }
}

test_assert "CMS.MERGE fractional weights accumulate before truncating (P2-7)" {
  r DEL cms_frac_dst cms_frac_a cms_frac_b
  r CMS.INITBYDIM cms_frac_dst 100 4
  r CMS.INITBYDIM cms_frac_a 100 4
  r CMS.INITBYDIM cms_frac_b 100 4
  r CMS.INCRBY cms_frac_a elem 1
  r CMS.INCRBY cms_frac_b elem 1
  r CMS.MERGE cms_frac_dst 2 cms_frac_a cms_frac_b WEIGHTS 0.5 0.5
  set q [lindex [r CMS.QUERY cms_frac_dst elem] 0]
  set info [r CMS.INFO cms_frac_dst]
  set cnt [lindex $info 5]
  if {$q != 1 || $cnt != 1} { error "expected query=1 count=1, got q=$q cnt=$cnt" }

  # Same source repeated and destination aliased as source
  r CMS.MERGE cms_frac_dst 2 cms_frac_dst cms_frac_dst WEIGHTS 0.5 0.5
  set q2 [lindex [r CMS.QUERY cms_frac_dst elem] 0]
  set cnt2 [lindex [r CMS.INFO cms_frac_dst] 5]
  if {$q2 != 1 || $cnt2 != 1} { error "self-alias fractional merge mismatch: q=$q2 cnt=$cnt2" }

  # Order-independence across weight permutations and 10 x 0.1
  r CMS.MERGE cms_frac_dst 3 cms_frac_a cms_frac_a cms_frac_a WEIGHTS 0.7 0.2 0.1
  set c_desc [lindex [r CMS.INFO cms_frac_dst] 5]
  set q_desc [lindex [r CMS.QUERY cms_frac_dst elem] 0]
  r CMS.MERGE cms_frac_dst 3 cms_frac_a cms_frac_a cms_frac_a WEIGHTS 0.1 0.2 0.7
  set c_asc [lindex [r CMS.INFO cms_frac_dst] 5]
  set q_asc [lindex [r CMS.QUERY cms_frac_dst elem] 0]
  if {$c_desc != 1 || $q_desc != 1 || $c_asc != 1 || $q_asc != 1} {
    error "weight permutation mismatch: desc=($q_desc,$c_desc) asc=($q_asc,$c_asc)"
  }

  r CMS.MERGE cms_frac_dst 10 {*}[lrepeat 10 cms_frac_a] WEIGHTS {*}[lrepeat 10 0.1]
  set c_ten [lindex [r CMS.INFO cms_frac_dst] 5]
  set q_ten [lindex [r CMS.QUERY cms_frac_dst elem] 0]
  if {$c_ten != 1 || $q_ten != 1} {
    error "10 x 0.1 mismatch: q=$q_ten cnt=$c_ten"
  }

  # Sub-integer sum must stay 0
  r CMS.MERGE cms_frac_dst 1 cms_frac_a WEIGHTS 0.999999
  if {[lindex [r CMS.QUERY cms_frac_dst elem] 0] != 0 || [lindex [r CMS.INFO cms_frac_dst] 5] != 0} {
    error "expected 0 for sub-integer weight 0.999999"
  }
}

test_assert "CMS.MERGE rejects total count overflow without mutating destination (P2-8)" {
  r DEL cms_ovf_dst cms_ovf_src cms_bad_total cms_max_total
  r CMS.INITBYDIM cms_ovf_dst 100 4
  r CMS.INITBYDIM cms_ovf_src 100 4
  r CMS.INCRBY cms_ovf_dst keep 9
  r CMS.INCRBY cms_ovf_src big 4294967295
  set failed [catch {r CMS.MERGE cms_ovf_dst 1 cms_ovf_src WEIGHTS 4294967295}]
  if {!$failed} { error "expected overflow error for 4294967295 * 4294967295" }
  set q [lindex [r CMS.QUERY cms_ovf_dst keep] 0]
  set cnt [lindex [r CMS.INFO cms_ovf_dst] 5]
  if {$q != 9 || $cnt != 9} { error "destination mutated after rejected overflow: q=$q cnt=$cnt" }

  # Corrupted LOADCHUNK payload with totalCount > INT64_MAX must be rejected
  set bad_payload [binary format iiw 4 1 -8589934591]
  append bad_payload [string repeat "\x00" 16]
  if {![catch {r CMS.LOADCHUNK cms_bad_total $bad_payload}]} {
    error "expected CMS.LOADCHUNK with totalCount > INT64_MAX to be rejected"
  }
  if {[r EXISTS cms_bad_total] != 0} {
    error "rejected CMS.LOADCHUNK must not create key"
  }

  # Exact INT64_MAX loads cleanly and rejects further positive INCRBY without mutating
  set max_payload [binary format iiw 4 1 9223372036854775807]
  append max_payload [string repeat "\x00" 16]
  r CMS.LOADCHUNK cms_max_total $max_payload
  if {[lindex [r CMS.INFO cms_max_total] 5] != 9223372036854775807} {
    error "expected INT64_MAX count after LOADCHUNK"
  }
  if {![catch {r CMS.INCRBY cms_max_total z 1}]} {
    error "expected positive INCRBY at INT64_MAX to fail"
  }
  if {[lindex [r CMS.QUERY cms_max_total z] 0] != 0} {
    error "rejected INCRBY mutated counter"
  }
}

test_assert "CMS.INCRBY multi-item overflow rolls back atomically" {
  r CMS.INITBYDIM cms_atom 100 3
  r CMS.INCRBY cms_atom item1 10
  set failed [catch {r CMS.INCRBY cms_atom item1 5 item2 4294967296}]
  if {!$failed} { error "expected overflow error" }
  set q1 [r CMS.QUERY cms_atom item1]
  if {$q1 != 10} { error "expected atomic rollback to 10, got $q1" }
}

test_assert "CMS.MERGE uses the declared key count at the inline buffer boundary" {
  r DEL cms_edge_d cms_edge_s
  r CMS.INITBYDIM cms_edge_d 8 2
  r CMS.INITBYDIM cms_edge_s 8 2
  r CMS.INCRBY cms_edge_s x 2
  foreach n {1 32 33} {
    set keys [lrepeat $n cms_edge_s]
    set args [list CMS.MERGE cms_edge_d $n {*}$keys WEIGHTS {*}[lrepeat $n 0.5]]
    if {[r COMMAND GETKEYS {*}$args] ne [linsert $keys 0 cms_edge_d]} { error "bad key positions for $n" }
    r {*}$args
    if {[r CMS.QUERY cms_edge_d x] != $n} { error "lost contributions for $n" }
  }
  foreach weights {{0.75 0.25} {0.25 0.75}} {
    r CMS.MERGE cms_edge_d 2 cms_edge_s cms_edge_s WEIGHTS {*}$weights
    if {[r CMS.QUERY cms_edge_d x] != 2} { error "order-dependent fractional weights" }
  }
  set before [r DUMP cms_edge_d]
  foreach tail {{0 cms_edge_s} {2 cms_edge_s} {1 cms_edge_s WEIGHTS} {2 cms_edge_s absent}} {
    if {![catch {r CMS.MERGE cms_edge_d {*}$tail}]} { error "accepted $tail" }
    if {[r DUMP cms_edge_d] ne $before} { error "failed merge modified destination" }
  }
}

test_assert "CMS.MERGE Redis 7 COMMAND GETKEYS returns dest and sources" {
  set keys [r COMMAND GETKEYS CMS.MERGE dst 2 s1 s2 WEIGHTS 1 2]
  if {$keys ne "dst s1 s2"} { error "expected 'dst s1 s2', got '$keys'" }
}

puts "\n=== CMS.LOADCHUNK & AOF Rewrite ==="

test_error "CMS.LOADCHUNK wrong arity" {
  r CMS.LOADCHUNK cms_lc_err
} {ERR*wrong*}

test_error "CMS.LOADCHUNK corrupted single chunk payload" {
  r DEL cms_lc_bad
  r CMS.LOADCHUNK cms_lc_bad "not_valid_payload"
} {ERR*corrupted*}

test_error "CMS.LOADCHUNK on existing key returns WRONGTYPE" {
  r SET cms_lc_existing "hello"
  r CMS.LOADCHUNK cms_lc_existing "dummy"
} {WRONGTYPE*}

test_error "CMS.LOADCHUNK invalid negative offset" {
  r CMS.LOADCHUNK cms_lc_bad -1 "dummy"
} {ERR*invalid offset*}

test_error "CMS.LOADCHUNK cursor 0 on existing key returns WRONGTYPE" {
  r CMS.LOADCHUNK cms_lc_existing 0 "dummy"
} {WRONGTYPE*}

test_error "CMS.LOADCHUNK cursor 0 corrupted header payload" {
  r DEL cms_lc_hdr_bad
  r CMS.LOADCHUNK cms_lc_hdr_bad 0 "bad_hdr"
} {ERR*corrupted*}

test_error "CMS.LOADCHUNK cursor > 0 on missing key" {
  r DEL cms_lc_missing
  r CMS.LOADCHUNK cms_lc_missing 1 "slice"
} {ERR*does not exist*}

test_error "CMS.LOADCHUNK cursor > 0 on wrongtype key" {
  r CMS.LOADCHUNK cms_lc_existing 1 "slice"
} {WRONGTYPE*}

test_error "CMS.LOADCHUNK cursor > 0 out of bounds slice" {
  r DEL cms_lc_oob
  r CMS.INITBYDIM cms_lc_oob 10 2
  r CMS.LOADCHUNK cms_lc_oob 999999 "slice"
} {ERR*out of bounds*}

proc CheckCmsAof {afd} {
  set q1 [redis_command $afd CMS.QUERY cms_small alpha]
  set q2 [redis_command $afd CMS.QUERY cms_small beta]
  set q3 [redis_command $afd CMS.QUERY cms_large bigkey]
  set minfo [redis_command $afd INFO modules]

  if {$q1 != 7 || $q2 != 13 || $q3 != 99} {
    error "AOF reload mismatch: q1=$q1 q2=$q2 q3=$q3"
  }
  if {![string match "*GeminiBloom*" $minfo] && ![string match "*bloom*" $minfo]} {
    error "expected module info section, got: $minfo"
  }
}

test_assert "CMS AOF rewrite and reload via CMS.LOADCHUNK (single & multi chunk)" {
  WithBloomAofServer {
    # Small sketch -> single-chunk CMS.LOADCHUNK (argc==3)
    redis_command $afd CMS.INITBYDIM cms_small 100 3
    redis_command $afd CMS.INCRBY cms_small alpha 7 beta 13
    # Large sketch (width*depth*4 > 32 MiB) -> multi-chunk CMS.LOADCHUNK (argc==4)
    redis_command $afd CMS.INITBYDIM cms_large 1700000 5
    redis_command $afd CMS.INCRBY cms_large bigkey 99

    BloomAof::RewriteAof $afd 5000
    BloomAof::assert_aof_chunks $aof_dir CMS.LOADCHUNK cms_small 1 3
    BloomAof::assert_aof_chunks $aof_dir CMS.LOADCHUNK cms_large 3 4

    if {[redis_command $afd DEBUG LOADAOF] ne "OK"} { error "DEBUG LOADAOF failed" }
    CheckCmsAof $afd
    set afd [BloomAof::RestartTestServer $aof_port]
    CheckCmsAof $afd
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

exit [expr {$test_failed != 0}]
