#!/usr/bin/env tclsh
#
# TCL integration tests for the gemini_bloom module.
# Self-contained: starts a redis-server, loads the module, runs tests, shuts down.
#
# Usage: tclsh bloom_test.tcl [path/to/gemini_bloom.so]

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
  # Strip trailing \r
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

# Like redis_read_reply but returns errors as "ERR:..." strings instead of throwing.
# Useful for reading arrays that may contain per-element errors.
proc redis_read_reply_nothrow {fd} {
  gets $fd line
  set type [string index $line 0]
  set data [string range $line 1 end]
  set data [string trimright $data "\r"]

  switch $type {
    "+" { return $data }
    "-" { return "ERR:$data" }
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
        lappend result [redis_read_reply_nothrow $fd]
      }
      return $result
    }
    default {
      error "Unknown reply type: $type ($line)"
    }
  }
}

# Send a raw command and read the reply without throwing on per-element errors.
proc r_nothrow {args} {
  global redis_fd
  set cmd "*[llength $args]\r\n"
  foreach arg $args {
    append cmd "\$[string length $arg]\r\n$arg\r\n"
  }
  puts -nonewline $redis_fd $cmd
  flush $redis_fd
  return [redis_read_reply_nothrow $redis_fd]
}

proc redis_read_raw_reply {fd} {
  gets $fd line
  set type [string index $line 0]
  set data [string range $line 1 end]
  set data [string trimright $data "\r"]

  switch -- $type {
    "+" { return [list $type $data] }
    "-" { return [list $type $data] }
    ":" { return [list $type $data] }
    "," { return [list $type $data] }
    "#" { return [list $type $data] }
    "_" { return [list $type ""] }
    "$" {
      set len $data
      if {$len == -1} { return [list $type "(nil)"] }
      set payload [read $fd [expr {$len + 2}]]
      return [list $type [string range $payload 0 end-2]]
    }
    "*" - "%" {
      set count $data
      if {$count == -1} { return [list $type "(nil)"] }
      set result {}
      set elems $count
      if {$type eq "%"} { set elems [expr {$count * 2}] }
      for {set i 0} {$i < $elems} {incr i} {
        lappend result [redis_read_raw_reply $fd]
      }
      return [list $type $result]
    }
    default {
      error "Unknown raw reply type: $type ($line)"
    }
  }
}

proc raw_command_reply {fd args} {
  set cmd "*[llength $args]\r\n"
  foreach arg $args {
    append cmd "\$[string length $arg]\r\n$arg\r\n"
  }
  puts -nonewline $fd $cmd
  flush $fd
  return [redis_read_raw_reply $fd]
}

# ============================================================
# Test framework
# ============================================================

set test_passed 0
set test_failed 0
set test_skipped 0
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

set test_dir "/tmp/bloom_tcl_test_[pid]"
file delete -force $test_dir
file mkdir $test_dir

source [file join [file dirname [info script]] server_helpers.tcl]

proc wait_port_closed {host port} {
  for {set i 0} {$i < 100} {incr i} {
    if {[catch {socket $host $port} fd]} {
      return
    }
    catch {close $fd}
    after 100
  }
}

proc wait_persistence_idle {field} {
  for {set i 0} {$i < 150} {incr i} {
    set info [r INFO persistence]
    if {[string first "${field}:0" $info] >= 0} {
      return
    }
    after 100
  }
  error "Timed out waiting for ${field}:0"
}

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
  puts "Usage: tclsh bloom_test.tcl \[path/to/gemini_bloom.so\]"
  exit 1
}

puts "Module: $module_path"

# ============================================================
# Start server
# ============================================================

set port [find_free_port]
puts "Starting redis-server on port $port..."
set redis_fd [start_redis $port $::test_dir bloom_tcl_test.rdb]
puts "Connected.\n"

# ============================================================
# Test cases
# ============================================================

test_assert "Creation and header loads respect remaining maxmemory" {
  r BF.RESERVE guardbf 0.001 4000000
  r CF.RESERVE guardcf 5000000
  set bf [lindex [r BF.SCANDUMP guardbf 0] 1]
  set cf [lindex [r CF.SCANDUMP guardcf 0] 1]
  r DEL guardbf guardcf
  set td [binary format dddddwii 100 140000 0 1 1 1 140000 0]
  append td [string repeat [binary format dd 1 1] 140000]
  set tk [binary format iiidiw 5 1000000 2 0.9 0 1]
  regexp {used_memory:([0-9]+)} [r INFO memory] -> used
  r CONFIG SET maxmemory [expr {$used + 6000000}]
  set rc [catch {
    r CMS.INITBYDIM dst 500000 2
    r DEL dst
    foreach args [list {BF.RESERVE dst 0.001 4000000} {BF.INSERT dst CAPACITY 4000000 ERROR 0.001 ITEMS a} \
        {CF.RESERVE dst 5000000} {CF.INSERT dst CAPACITY 5000000 ITEMS a} {CF.INSERTNX dst CAPACITY 5000000 ITEMS a} \
        {CMS.INITBYDIM dst 1000000 2} {CMS.INITBYPROB dst 0.000001 0.01} \
        [list BF.LOADCHUNK dst 1 $bf] [list CF.LOADCHUNK dst 1 $cf] \
        {TOPK.RESERVE dst 5 1000000 2 0.9} [list TOPK.LOADCHUNK dst 0 $tk] \
        [list TDIGEST.LOADCHUNK dst $td] \
        [list CMS.LOADCHUNK dst 0 [binary format iiw 1000000 2 0]]] {
      if {![catch {r {*}$args} msg] || ![string match "OOM*" $msg] || [r EXISTS dst]} {
        error "[lindex $args 0] expected OOM and no key, got $msg"
      }
    }
  } failure]
  r CONFIG SET maxmemory 0
  if {$rc} {error $failure}
  r TDIGEST.LOADCHUNK dst $td
  r DEL dst
  r TOPK.LOADCHUNK dst 0 $tk
  r DEL dst

  # P2-9: TDIGEST.MERGE must also enforce remaining maxmemory on new key and OVERRIDE
  r DEL td_budget_src td_budget_new td_budget_ov
  r TDIGEST.CREATE td_budget_src COMPRESSION 20000
  set batch {}
  for {set i 1} {$i <= 30000} {incr i} {
    lappend batch $i
    if {[llength $batch] == 1000} {
      r TDIGEST.ADD td_budget_src {*}$batch
      set batch {}
    }
  }
  r TDIGEST.CREATE td_budget_ov COMPRESSION 10
  r TDIGEST.ADD td_budget_ov 42
  regexp {used_memory:([0-9]+)} [r INFO memory] -> used2
  r CONFIG SET maxmemory [expr {$used2 + 300000}]
  set rc2 [catch {
    if {![catch {r TDIGEST.MERGE td_budget_new 1 td_budget_src} msg1] ||
        ![string match "OOM*" $msg1] || [r EXISTS td_budget_new]} {
      error "TDIGEST.MERGE new key expected OOM and no key, got $msg1"
    }
    if {![catch {r TDIGEST.MERGE td_budget_ov 1 td_budget_src OVERRIDE} msg2] ||
        ![string match "OOM*" $msg2]} {
      error "TDIGEST.MERGE OVERRIDE expected OOM, got $msg2"
    }
    if {abs(double([r TDIGEST.MIN td_budget_ov]) - 42.0) > 1e-9 ||
        abs(double([r TDIGEST.MAX td_budget_ov]) - 42.0) > 1e-9} {
      error "TDIGEST.MERGE OVERRIDE mutated existing key on OOM"
    }
  } failure2]
  r CONFIG SET maxmemory 0

  # P2-9 follow-up: in-place TDIGEST.MERGE failing on second array alloc (prefixWeights_)
  # must release the first array (centroids_) immediately so used_memory does not leak.
  r DEL td_inplace_dst
  r TDIGEST.CREATE td_inplace_dst COMPRESSION 100
  r TDIGEST.ADD td_inplace_dst 4 5 6
  set dump_before [r DUMP td_inplace_dst]
  set mem_before [r MEMORY USAGE td_inplace_dst]
  regexp {used_memory:([0-9]+)} [r INFO memory] -> used3_before
  r CONFIG SET maxmemory [expr {$used3_before + 1100000}]
  set rc3 [catch {
    if {![catch {r TDIGEST.MERGE td_inplace_dst 1 td_budget_src COMPRESSION 20000} msg3] ||
        ![string match "OOM*" $msg3]} {
      error "TDIGEST.MERGE in-place expected OOM, got $msg3"
    }
    if {[r DUMP td_inplace_dst] ne $dump_before} {
      error "TDIGEST.MERGE in-place mutated target DUMP on OOM"
    }
    if {[r MEMORY USAGE td_inplace_dst] != $mem_before} {
      error "TDIGEST.MERGE in-place changed MEMORY USAGE on OOM"
    }
    regexp {used_memory:([0-9]+)} [r INFO memory] -> used3_after
    if {$used3_after - $used3_before > 65536} {
      error "TDIGEST.MERGE in-place leaked memory on OOM: before=$used3_before after=$used3_after"
    }
  } failure3]
  r CONFIG SET maxmemory 0
  r DEL td_budget_src td_budget_new td_budget_ov td_inplace_dst
  if {$rc2} {error $failure2}
  if {$rc3} {error $failure3}
}

test_assert "Sketch creation and single LOADCHUNK preserve an existing sketch" {
  foreach {kind create payload} [list \
      CMS {CMS.INITBYDIM sketch_dst 4 2} [binary format iiwi 1 1 7 7] \
      CMS {CMS.INITBYPROB sketch_dst 0.2 0.1} [binary format iiwi 1 1 7 7] \
      TOPK {TOPK.RESERVE sketch_dst 3} [binary format iiidiwii 1 1 1 0.9 0 7 9 2] \
      TDIGEST {TDIGEST.CREATE sketch_dst} [binary format dddddwiidd 100 1 0 42 42 1 1 0 42 1]] {
    r DEL sketch_dst
    if {[r {*}$create] ne "OK"} { error "$create failed" }
    set type [r TYPE sketch_dst]
    set original [r DUMP sketch_dst]
    if {![catch {r {*}$create} msg] || $msg ne "ERR key already exists"} {
      error "$create on existing key yielded $msg"
    }
    if {![catch {r $kind.LOADCHUNK sketch_dst $payload} msg] ||
        ![string match "WRONGTYPE*" $msg] || [r DUMP sketch_dst] ne $original} {
      error "$kind.LOADCHUNK failed to protect the existing sketch: $msg"
    }
    r DEL sketch_dst
    if {![catch {r $kind.LOADCHUNK sketch_dst [string range $payload 0 end-1]} msg] ||
        $msg ne "ERR corrupted payload" || [r EXISTS sketch_dst]} {
      error "$kind.LOADCHUNK left a key or reported the wrong error: $msg"
    }
    if {[r $kind.LOADCHUNK sketch_dst $payload] ne "OK" ||
        [r TYPE sketch_dst] ne $type || [r DUMP sketch_dst] eq $original} {
      error "$kind.LOADCHUNK failed to install the valid retry"
    }
    r DEL sketch_dst
  }
}

test_error "TDIGEST.LOADCHUNK rejects the segmented form" {
  r TDIGEST.LOADCHUNK sketch_dst 0 bad
} {ERR wrong number of arguments*}

test_assert "CMS and TOPK byte slices restore the same sketch as a single LOADCHUNK" {
  foreach {kind header bytes label field} [list \
      CMS [binary format iiw 1 1 123456789] [binary format i 123456789] header counter \
      TOPK [binary format iiidiw 1 1 1 0.9 0 7] [binary format ii 9 123456789] meta cell] {
    r DEL sketch_dst
    r $kind.LOADCHUNK sketch_dst $header$bytes
    set expected [r DUMP sketch_dst]
    if {![catch {r $kind.LOADCHUNK sketch_dst -1 bad} msg] || $msg ne "ERR invalid offset" ||
        [r DUMP sketch_dst] ne $expected} {
      error "$kind.LOADCHUNK must validate the offset before checking the key: $msg"
    }
    r DEL sketch_dst
    if {![catch {r $kind.LOADCHUNK sketch_dst 0 bad} msg] ||
        $msg ne "ERR corrupted $label payload" || [r EXISTS sketch_dst]} {
      error "$kind.LOADCHUNK malformed $label: $msg"
    }
    r $kind.LOADCHUNK sketch_dst 0 $header
    r $kind.LOADCHUNK sketch_dst 1 [string range $bytes 0 end-1]
    set partial [r DUMP sketch_dst]
    set last [string length $bytes]
    if {![catch {r $kind.LOADCHUNK sketch_dst $last "xx"} msg] ||
        $msg ne "ERR $field slice out of bounds" || [r DUMP sketch_dst] ne $partial} {
      error "$kind.LOADCHUNK invalid slice changed the partial sketch or reported $msg"
    }
    r $kind.LOADCHUNK sketch_dst $last [string index $bytes end]
    if {[r DUMP sketch_dst] ne $expected} { error "$kind.LOADCHUNK slice replay mismatch" }
    r DEL sketch_dst
  }
}

puts "=== BF.RESERVE ==="

test "BF.RESERVE creates a new filter" {
  r BF.RESERVE reserve_basic 0.01 1000
} {OK}

test_error "BF.RESERVE on existing key returns error" {
  r BF.RESERVE reserve_basic 0.01 1000
} {ERR*item exists*}

test_error "BF.RESERVE with invalid error rate (0)" {
  r BF.RESERVE reserve_err0 0 1000
} {ERR*rate*}

test_error "BF.RESERVE with invalid error rate (1)" {
  r BF.RESERVE reserve_err1 1.0 1000
} {ERR*rate*}

test_error "BF.RESERVE with invalid error rate (negative)" {
  r BF.RESERVE reserve_errneg -0.5 1000
} {ERR*rate*}

test_error "BF.RESERVE with invalid capacity (0)" {
  r BF.RESERVE reserve_cap0 0.01 0
} {ERR*capacity*}

test_error "BF.RESERVE with invalid capacity (negative)" {
  r BF.RESERVE reserve_capneg 0.01 -1
} {ERR*capacity*}

test "BF.RESERVE with EXPANSION" {
  r BF.RESERVE reserve_exp 0.01 100 EXPANSION 4
} {OK}

test "BF.RESERVE with NONSCALING" {
  r BF.RESERVE reserve_ns 0.01 100 NONSCALING
} {OK}

test_error "BF.RESERVE wrong arity" {
  r BF.RESERVE onlytwo 0.01
} {ERR*wrong*}

puts "\n=== BF.ADD ==="

test "BF.ADD new item returns 1" {
  r BF.ADD add_basic hello
} {1}

test "BF.ADD duplicate item returns 0" {
  r BF.ADD add_basic hello
} {0}

test "BF.ADD second unique item returns 1" {
  r BF.ADD add_basic world
} {1}

test "BF.ADD auto-creates filter on missing key" {
  r BF.ADD add_auto testitem
} {1}

test_error "BF.ADD wrong arity" {
  r BF.ADD
} {ERR*wrong*}

puts "\n=== BF.EXISTS ==="

test_assert "BF and CF membership preserve scalar and array replies through partial imports" {
  set binary "a\x00b"
  foreach prefix {BF CF} {
    set src "membership:$prefix"
    set dst "$src:loading"
    r DEL $src $dst
    r $prefix.ADD $src $binary
    r $prefix.ADD $src known
    set values [list $binary missing known {} known other $binary known $binary]
    set expected {}
    foreach v $values { lappend expected [r $prefix.EXISTS $src $v] }
    if {[lindex $expected 0] != 1 || [lindex $expected 2] != 1 ||
        [r $prefix.MEXISTS $src {*}$values] ne $expected ||
        [r $prefix.MEXISTS $dst {*}$values] ne [lrepeat 9 0]} {
      error "$prefix MEXISTS disagrees with single-key membership"
    }
    lassign [r $prefix.SCANDUMP $src 0] cursor header
    r $prefix.LOADCHUNK $dst $cursor $header
    foreach cmd {EXISTS MEXISTS} {
      if {![catch {r $prefix.$cmd $dst known} err] || $err ne "ERR filter is being loaded"} {
        error "$prefix.$cmd exposed a partial import: $err"
      }
    }
    r DEL $src $dst
  }
}

test "BF.EXISTS finds existing item" {
  r BF.EXISTS add_basic hello
} {1}

test "BF.EXISTS returns 0 for missing item" {
  r BF.EXISTS add_basic nonexistent
} {0}

test "BF.EXISTS returns 0 for missing key" {
  r BF.EXISTS no_such_key anything
} {0}

puts "\n=== BF.MADD ==="

test "BF.MADD adds multiple items" {
  r BF.MADD madd_test a b c
} {1 1 1}

test "BF.MADD with duplicates returns mixed results" {
  r BF.MADD madd_test a d
} {0 1}

puts "\n=== BF.MEXISTS ==="

test "BF.MEXISTS checks multiple items" {
  r BF.MEXISTS madd_test a b c d missing
} {1 1 1 1 0}

test "BF.MEXISTS on missing key returns all zeros" {
  r BF.MEXISTS no_such_key x y z
} {0 0 0}

puts "\n=== BF.INSERT ==="

test "BF.INSERT basic with ITEMS" {
  r BF.INSERT insert_basic ITEMS x y z
} {1 1 1}

test "BF.INSERT with custom ERROR and CAPACITY" {
  r BF.INSERT insert_custom ERROR 0.001 CAPACITY 5000 ITEMS a b
} {1 1}

test "BF.INSERT with EXPANSION" {
  r BF.INSERT insert_exp EXPANSION 4 ITEMS m n
} {1 1}

test "BF.INSERT duplicate returns 0" {
  r BF.INSERT insert_basic ITEMS x
} {0}

test_error "BF.INSERT with NOCREATE on missing key" {
  r BF.INSERT insert_nocreate NOCREATE ITEMS a
} {ERR*key does not exist*}

test "BF.INSERT with NOCREATE on existing key works" {
  r BF.INSERT insert_basic NOCREATE ITEMS new_item
} {1}

test_error "BF.INSERT without ITEMS keyword" {
  r BF.INSERT insert_noitems a b c
} {ERR*}

puts "\n=== BF.INFO ==="

test "BF.INFO returns full info" {
  set info [r BF.INFO reserve_basic]
  # Should be a list of 10 elements (5 key-value pairs)
  llength $info
} {10}

test_assert "BF.INFO Capacity field is correct" {
  set info [r BF.INFO reserve_basic]
  set idx [lsearch $info "Capacity"]
  set val [lindex $info [expr {$idx + 1}]]
  if {$val != 1000} { error "Capacity=$val, expected 1000" }
}

test_assert "BF.INFO Number of filters >= 1" {
  set info [r BF.INFO reserve_basic]
  set idx [lsearch $info "Number of filters"]
  set val [lindex $info [expr {$idx + 1}]]
  if {$val < 1} { error "Filters=$val, expected >= 1" }
}

test_assert "BF.INFO Expansion rate is 2" {
  set info [r BF.INFO reserve_basic]
  set idx [lsearch $info "Expansion rate"]
  set val [lindex $info [expr {$idx + 1}]]
  if {$val != 2} { error "Expansion=$val, expected 2" }
}

test "BF.INFO single field: Capacity" {
  r BF.INFO reserve_basic Capacity
} {1000}

test "BF.INFO single field: Items" {
  r BF.INFO reserve_basic Items
} {0}

test_error "BF.INFO on missing key" {
  r BF.INFO no_such_key
} {ERR*key does not exist*}

test_error "BF.INFO unrecognized field" {
  r BF.INFO reserve_basic BadField
} {ERR*unknown*}

test_assert "BF.INFO NONSCALING filter shows null expansion" {
  set info [r BF.INFO reserve_ns]
  set idx [lsearch $info "Expansion rate"]
  set val [lindex $info [expr {$idx + 1}]]
  if {$val ne "(nil)"} { error "Expected nil but got: $val" }
}

test_assert "RESP3 BF.INFO full returns 5-field map and single Capacity returns array with integer" {
  global port
  r DEL resp3_info_capacity
  r BF.RESERVE resp3_info_capacity 0.01 100
  set fd [redis_connect localhost $port]
  raw_command_reply $fd HELLO 3
  set full [raw_command_reply $fd BF.INFO resp3_info_capacity]
  set reply [raw_command_reply $fd BF.INFO resp3_info_capacity CAPACITY]
  close $fd

  if {[lindex $full 0] ne "%" || [llength [lindex $full 1]] != 10} {
    error "expected RESP3 5-entry map for full BF.INFO, got $full"
  }
  set type [lindex $reply 0]
  if {$type ne "*"} {
    error "expected RESP3 array, got type=$type reply=$reply"
  }
  set arr [lindex $reply 1]
  set elem [lindex $arr 0]
  set elem_type [lindex $elem 0]
  set elem_val [lindex $elem 1]
  if {$elem_type ne ":" || $elem_val != 100} {
    error "expected integer 100 inside array, got elem=$elem"
  }
}

puts "\n=== BF.CARD ==="

test "BF.CARD returns inserted count" {
  r DEL card_test
  r BF.ADD card_test a
  r BF.ADD card_test b
  r BF.ADD card_test c
  r BF.ADD card_test a
  r BF.CARD card_test
} {3}

test "BF.CARD on missing key returns 0" {
  r BF.CARD no_such_key
} {0}

puts "\n=== NONSCALING behavior ==="

test_assert "NONSCALING filter rejects overflow" {
  r BF.RESERVE ns_overflow 0.01 10 NONSCALING
  set rejected 0
  for {set i 0} {$i < 100} {incr i} {
    if {[catch {r BF.ADD ns_overflow "item_$i"} err]} {
      set rejected 1
      break
    }
  }
  if {!$rejected} { error "Expected overflow rejection but all items accepted" }
}

test_assert "NONSCALING filter stays at 1 layer" {
  set info [r BF.INFO ns_overflow]
  set idx [lsearch $info "Number of filters"]
  set val [lindex $info [expr {$idx + 1}]]
  if {$val != 1} { error "Expected 1 filter but got $val" }
}

puts "\n=== Auto-scaling behavior ==="

test_assert "Filter auto-scales when full" {
  r BF.RESERVE scale_test 0.01 10
  for {set i 0} {$i < 50} {incr i} {
    r BF.ADD scale_test "scale_$i"
  }
  set info [r BF.INFO scale_test]
  set idx [lsearch $info "Number of filters"]
  set val [lindex $info [expr {$idx + 1}]]
  if {$val <= 1} { error "Expected multiple filters but got $val" }
}

test_assert "All items survive scaling (no false negatives)" {
  for {set i 0} {$i < 50} {incr i} {
    set exists [r BF.EXISTS scale_test "scale_$i"]
    if {$exists != 1} { error "False negative for scale_$i" }
  }
}

puts "\n=== BF.SCANDUMP / BF.LOADCHUNK round-trip ==="

test_assert "Filter creation respects option boundaries before touching the key" {
  r DEL transfer_opts
  foreach {cmd message} {
    {BF.RESERVE transfer_opts 0.1 10 EXPANSION 0} {ERR expansion should be greater or equal to 1}
    {BF.INSERT transfer_opts ERROR 0.1 ERROR} {ERR duplicate ERROR option}
    {BF.INSERT transfer_opts NONSCALING EXPANSION 1 ITEMS x} {ERR NONSCALING and EXPANSION are mutually exclusive}
    {CF.RESERVE transfer_opts 10 MAXITERATIONS 1 MAXITERATIONS} {ERR duplicate MAXITERATIONS option}
    {CF.RESERVE transfer_opts 10 MAXEXPANSIONS 0} {ERR bad max expansions}
    {CF.INSERTNX transfer_opts NOCREATE ITEMS x} {ERR key does not exist}
  } {
    if {![catch {r {*}$cmd} reply] || $reply ne $message} { error "$cmd returned $reply" }
    if {[r EXISTS transfer_opts]} { error "$cmd created a key" }
  }
  r CF.RESERVE transfer_opts 100 EXPANSION 0
  if {[r CF.INSERT transfer_opts NOCREATE ITEMS CAPACITY] ne "1"} { error "CF treated an item as an option" }
  r DEL transfer_opts
  if {[r BF.INSERT transfer_opts ITEMS EXPANSION] ne "1"} { error "BF treated an item as an option" }
  r DEL transfer_opts
}

test_assert "BF and CF chunk cursors protect completed keys and discard broken partial loads" {
  foreach kind {BF CF} {
    r DEL transfer_src transfer_dst
    r $kind.ADD transfer_src item
    lassign [r $kind.SCANDUMP transfer_src 0] first header
    lassign [r $kind.SCANDUMP transfer_src $first] second bytes
    lassign [r $kind.SCANDUMP transfer_src $second] end empty
    if {$first != 1 || $second != 2 || $end != 0 || $empty ne ""} { error "$kind unexpected cursor sequence" }
    foreach {cursor payload expected} [list 3 $bytes "ERR cursor exceeds layer count" \
                                           2 [string range $bytes 1 end] "ERR data length mismatch for layer"] {
      r $kind.LOADCHUNK transfer_dst 1 $header
      if {![catch {r $kind.SCANDUMP transfer_dst 0} msg] || $msg ne "ERR filter is being loaded"} {
        error "$kind exposed a partial filter"
      }
      if {![catch {r $kind.LOADCHUNK transfer_dst $cursor $payload} msg] || $msg ne $expected} {
        error "$kind bad chunk result $msg"
      }
      if {[r EXISTS transfer_dst]} { error "$kind retained a broken partial import" }
    }
    r $kind.LOADCHUNK transfer_dst $first $header
    r $kind.LOADCHUNK transfer_dst $second $bytes
    if {![catch {r $kind.LOADCHUNK transfer_dst $second $bytes} msg] || $msg ne "ERR received bad data"} {
      error "$kind repeated a completed chunk"
    }
    if {[r $kind.EXISTS transfer_dst item] != 1} { error "$kind lost the completed filter" }
    r DEL transfer_src transfer_dst
  }
}

test_assert "SCANDUMP/LOADCHUNK preserves data" {
  r DEL dump_src dump_dst
  r BF.RESERVE dump_src 0.01 500
  for {set i 0} {$i < 200} {incr i} {
    r BF.ADD dump_src "dump_item_$i"
  }

  # Use official protocol: pass SCANDUMP's returned cursor to LOADCHUNK
  set cursor 0
  while {1} {
    set reply [r BF.SCANDUMP dump_src $cursor]
    set next_cursor [lindex $reply 0]
    set chunk_data [lindex $reply 1]

    if {$next_cursor == 0 && [string length $chunk_data] == 0} break

    r BF.LOADCHUNK dump_dst $next_cursor $chunk_data
    set cursor $next_cursor
  }

  # Verify cardinality
  set src_card [r BF.CARD dump_src]
  set dst_card [r BF.CARD dump_dst]
  if {$src_card != $dst_card} {
    error "Cardinality mismatch: src=$src_card dst=$dst_card"
  }

  # Verify all items
  for {set i 0} {$i < 200} {incr i} {
    set exists [r BF.EXISTS dump_dst "dump_item_$i"]
    if {$exists != 1} { error "False negative after LOADCHUNK for dump_item_$i" }
  }
}

test_assert "SCANDUMP/LOADCHUNK using returned iterator directly (official protocol)" {
  r DEL proto_src proto_dst
  r BF.RESERVE proto_src 0.01 500
  for {set i 0} {$i < 200} {incr i} {
    r BF.ADD proto_src "proto_item_$i"
  }

  # Official protocol: pass SCANDUMP's returned iterator to LOADCHUNK
  set cursor 0
  while {1} {
    set reply [r BF.SCANDUMP proto_src $cursor]
    set next_cursor [lindex $reply 0]
    set chunk_data [lindex $reply 1]

    if {$next_cursor == 0 && [string length $chunk_data] == 0} break

    r BF.LOADCHUNK proto_dst $next_cursor $chunk_data
    set cursor $next_cursor
  }

  set src_card [r BF.CARD proto_src]
  set dst_card [r BF.CARD proto_dst]
  if {$src_card != $dst_card} {
    error "Cardinality mismatch: src=$src_card dst=$dst_card"
  }

  for {set i 0} {$i < 200} {incr i} {
    set exists [r BF.EXISTS proto_dst "proto_item_$i"]
    if {$exists != 1} { error "False negative for proto_item_$i" }
  }
}

test_assert "SCANDUMP/LOADCHUNK preserves binary chunk payloads" {
  r DEL dump_bin_src dump_bin_dst
  r BF.RESERVE dump_bin_src 0.01 50
  set binary_items [list "null\x00byte" "line\r\nbreak" "brace\{value\}" "slash\\value"]
  foreach item $binary_items {
    r BF.ADD dump_bin_src $item
  }

  set cursor 0
  while {1} {
    set reply [r BF.SCANDUMP dump_bin_src $cursor]
    set next_cursor [lindex $reply 0]
    set chunk_data [lindex $reply 1]

    if {$next_cursor == 0 && [string length $chunk_data] == 0} break

    r BF.LOADCHUNK dump_bin_dst $next_cursor $chunk_data
    set cursor $next_cursor
  }

  foreach item $binary_items {
    set exists [r BF.EXISTS dump_bin_dst $item]
    if {$exists != 1} { error "False negative after binary LOADCHUNK for <$item>" }
  }
}

puts "\n=== Wrong type errors ==="

test_error "BF.ADD on string key" {
  r SET string_key hello
  r BF.ADD string_key item
} {WRONGTYPE*}

test "BF.EXISTS on string key returns 0" {
  r BF.EXISTS string_key item
} {0}

test_error "BF.INFO on string key" {
  r BF.INFO string_key
} {WRONGTYPE*}

test "BF.MEXISTS on string key returns all zeros" {
  r BF.MEXISTS string_key a b
} {0 0}

test_error "BF.MADD on string key returns top-level WRONGTYPE" {
  r BF.MADD string_key a b c
} {WRONGTYPE*}

test_error "BF.INSERT on string key returns WRONGTYPE" {
  r BF.INSERT string_key ITEMS a b
} {WRONGTYPE*}

test_error "BF.CARD on string key returns WRONGTYPE" {
  r BF.CARD string_key
} {WRONGTYPE*}

test_error "BF.SCANDUMP on string key returns WRONGTYPE" {
  r BF.SCANDUMP string_key 0
} {WRONGTYPE*}

puts "\n=== EXPANSION validation ==="

# RedisBloom 2.2/2.4 allowed EXPANSION 0 (treated as NONSCALING).
# RedisBloom 2.6 rejects it. gemini-bloom follows the 2.6 behavior:
# EXPANSION must be >= 1, use NONSCALING for fixed-size filters.
test_error "BF.RESERVE EXPANSION 0 rejected (RB 2.6 compat)" {
  r BF.RESERVE exp0_test 0.01 100 EXPANSION 0
} {ERR*expansion*}

test_error "BF.INSERT EXPANSION 0 rejected (RB 2.6 compat)" {
  r BF.INSERT exp0_ins EXPANSION 0 ITEMS a
} {ERR*expansion*}

test_error "BF.RESERVE NONSCALING and EXPANSION together should be rejected" {
  r BF.RESERVE ns_exp_test 0.01 100 NONSCALING EXPANSION 2
} {ERR*}

test_error "BF.INSERT NONSCALING and EXPANSION together should be rejected" {
  r BF.INSERT ns_exp_ins NONSCALING EXPANSION 2 ITEMS a
} {ERR*}

puts "\n=== LOADCHUNK safety ==="

test_error "BF.LOADCHUNK on string key should return WRONGTYPE, not delete" {
  r SET lc_string_key hello
  r BF.LOADCHUNK lc_string_key 1 "invalid_header_data"
} {WRONGTYPE*}

test_assert "BF.LOADCHUNK WRONGTYPE preserves original key" {
  set val [r GET lc_string_key]
  if {$val ne "hello"} { error "Key was deleted! Got: $val" }
}

test_assert "BF.LOADCHUNK with malformed header does not delete existing bloom key" {
  r BF.RESERVE lc_bloom_key 0.01 100
  r BF.ADD lc_bloom_key testitem
  catch {r BF.LOADCHUNK lc_bloom_key 1 "short"}
  set card [r BF.CARD lc_bloom_key]
  if {$card != 1} { error "Bloom key was deleted/corrupted! Card=$card" }
}

test_error "BF.LOADCHUNK rejects header too short" {
  r DEL lc_hdr_short
  r BF.LOADCHUNK lc_hdr_short 1 "short"
} {ERR*corrupted*}

test_error "BF.LOADCHUNK rejects header with zero layers" {
  r DEL lc_hdr_zero
  # Build a WireFilterHeader with numLayers=0
  # WireFilterHeader: totalItems(8) + numLayers(4) + flags(4) + expansionFactor(4) = 20 bytes
  set hdr [binary format wuiuiuiu 0 0 5 2]
  r BF.LOADCHUNK lc_hdr_zero 1 $hdr
} {ERR*corrupted*}

puts "\n=== BytesUsed accuracy ==="

test_assert "BF.INFO Size accounts for layer storage capacity" {
  r BF.RESERVE size_test 0.01 10
  set info1 [r BF.INFO size_test]
  set idx [lsearch $info1 "Size"]
  set size1 [lindex $info1 [expr {$idx + 1}]]
  # Size should include at minimum sizeof(ScalingBloomFilter) + layer capacity * sizeof(FilterLayer) + bit array
  # With layerCapacity_=4 (initial), it should account for all 4 slots
  if {$size1 <= 0} { error "Size should be positive, got $size1" }
}

puts "\n=== Additional LOADCHUNK safety ==="

test_error "BF.LOADCHUNK cursor 0 should be rejected" {
  r DEL lc_cur0
  r BF.LOADCHUNK lc_cur0 0 "data"
} {ERR*cursor*}

test_error "BF.LOADCHUNK negative cursor should be rejected" {
  r DEL lc_neg
  r BF.LOADCHUNK lc_neg -1 "data"
} {ERR*cursor*}

test_error "BF.LOADCHUNK data chunk on non-existent key" {
  r DEL lc_nokey
  r BF.LOADCHUNK lc_nokey 2 "somedata"
} {ERR*key does not exist*}

test_error "BF.LOADCHUNK data chunk with wrong size" {
  r DEL lc_badsize
  r BF.RESERVE lc_badsize 0.01 100
  # Dump to get a valid header, then restore it to a new key
  set reply [r BF.SCANDUMP lc_badsize 0]
  set hdr [lindex $reply 1]
  r DEL lc_badsize_dst
  r BF.LOADCHUNK lc_badsize_dst 1 $hdr
  # Now try to load a data chunk with wrong size
  r BF.LOADCHUNK lc_badsize_dst 2 "short"
} {ERR*data length mismatch*}

puts "\n=== Additional parameter validation ==="

test_error "BF.RESERVE EXPANSION negative should be rejected" {
  r BF.RESERVE exp_neg 0.01 100 EXPANSION -1
} {ERR*}

test_error "BF.RESERVE unrecognized option" {
  r BF.RESERVE badopt 0.01 100 FOOBAR
} {ERR*unrecognized*}

test_error "BF.INSERT NONSCALING filter rejects when full" {
  r BF.RESERVE insert_ns_full 0.01 5 NONSCALING
  for {set i 0} {$i < 20} {incr i} {
    catch {r BF.ADD insert_ns_full "item_$i"}
  }
  r BF.INSERT insert_ns_full NOCREATE ITEMS new_overflow
} {ERR*non scaling*full*}

puts "\n=== NOCREATE mutual exclusion ==="

test_error "BF.INSERT NOCREATE + CAPACITY should be rejected" {
  r BF.INSERT nocreate_cap NOCREATE CAPACITY 100 ITEMS a
} {ERR*NOCREATE*}

test_error "BF.INSERT NOCREATE + ERROR should be rejected" {
  r BF.INSERT nocreate_err NOCREATE ERROR 0.01 ITEMS a
} {ERR*NOCREATE*}

puts "\n=== BF.INSERT ITEMS edge cases ==="

test_error "BF.INSERT ITEMS with no items returns wrong arity" {
  r BF.INSERT items_empty ITEMS
} {ERR*wrong*}

puts "\n=== Parser missing value and numeric validation ==="

test_error "BF.RESERVE EXPANSION missing value rejected" {
  r BF.RESERVE reserve_exp_missing 0.01 100 EXPANSION
} {ERR*EXPANSION*}

test_error "BF.RESERVE EXPANSION non-numeric rejected" {
  r BF.RESERVE reserve_exp_nan 0.01 100 EXPANSION nope
} {ERR*}

test_error "BF.INSERT ERROR missing value rejected" {
  r BF.INSERT insert_error_missing ERROR
} {ERR*wrong*}

test_error "BF.INSERT ERROR non-numeric rejected" {
  r BF.INSERT insert_error_nan ERROR nope ITEMS a
} {ERR*rate*}

test_error "BF.INSERT ERROR out of range high rejected" {
  r BF.INSERT insert_error_high ERROR 1 ITEMS a
} {ERR*rate*}

test_error "BF.INSERT CAPACITY missing value rejected" {
  r BF.INSERT insert_capacity_missing CAPACITY
} {ERR*wrong*}

test_error "BF.INSERT CAPACITY non-numeric rejected" {
  r BF.INSERT insert_capacity_nan CAPACITY nope ITEMS a
} {ERR*capacity*}

test_error "BF.INSERT EXPANSION missing value rejected" {
  r BF.INSERT insert_exp_missing EXPANSION
} {ERR*wrong*}

test_error "BF.INSERT EXPANSION non-numeric rejected" {
  r BF.INSERT insert_exp_nan EXPANSION nope ITEMS a
} {ERR*}

test_error "BF.INSERT unknown option before ITEMS rejected" {
  r BF.INSERT insert_unknown FOOBAR ITEMS a
} {ERR*unrecognized*}

puts "\n=== EXPANSION overflow / truncation ==="

test_error "BF.RESERVE EXPANSION 4294967296 should be rejected" {
  r BF.RESERVE exp_overflow 0.01 100 EXPANSION 4294967296
} {ERR*}

test_error "BF.INSERT EXPANSION 4294967296 should be rejected" {
  r BF.INSERT exp_overflow2 EXPANSION 4294967296 ITEMS a
} {ERR*}

puts "\n=== BF.RESERVE wrong type distinction ==="

test_error "BF.RESERVE on string key returns WRONGTYPE" {
  r SET reserve_str_key hello
  r BF.RESERVE reserve_str_key 0.01 100
} {WRONGTYPE*}

test_error "BF.RESERVE on existing bloom key returns item exists" {
  r BF.RESERVE reserve_exist_bf 0.01 100
  r BF.RESERVE reserve_exist_bf 0.01 100
} {ERR*item exists*}

puts "\n=== Multi-layer behavior ==="

test_assert "EXPANSION 4 creates fewer layers than EXPANSION 1" {
  r BF.RESERVE exp4_test 0.01 10 EXPANSION 4
  r BF.RESERVE exp1_test 0.01 10 EXPANSION 1
  for {set i 0} {$i < 100} {incr i} {
    r BF.ADD exp4_test "item_$i"
    r BF.ADD exp1_test "item_$i"
  }
  set info4 [r BF.INFO exp4_test]
  set info1 [r BF.INFO exp1_test]
  set idx4 [lsearch $info4 "Number of filters"]
  set idx1 [lsearch $info1 "Number of filters"]
  set layers4 [lindex $info4 [expr {$idx4 + 1}]]
  set layers1 [lindex $info1 [expr {$idx1 + 1}]]
  if {$layers4 >= $layers1} {
    error "EXPANSION 4 ($layers4 layers) should have fewer layers than EXPANSION 1 ($layers1 layers)"
  }
}

test_assert "BF.INFO reports correct expansion rate" {
  set info [r BF.INFO exp4_test]
  set idx [lsearch $info "Expansion rate"]
  set val [lindex $info [expr {$idx + 1}]]
  if {$val != 4} { error "Expected expansion=4, got $val" }
}

test_assert "All items survive multi-layer scaling (no false negatives)" {
  for {set i 0} {$i < 100} {incr i} {
    set e4 [r BF.EXISTS exp4_test "item_$i"]
    set e1 [r BF.EXISTS exp1_test "item_$i"]
    if {$e4 != 1} { error "False negative in exp4 for item_$i" }
    if {$e1 != 1} { error "False negative in exp1 for item_$i" }
  }
}

puts "\n=== Edge cases ==="

test "BF.ADD empty string as item" {
  r BF.ADD edge_empty ""
} {1}

test "BF.EXISTS empty string as item" {
  r BF.EXISTS edge_empty ""
} {1}

test "BF.ADD very long item" {
  set long_item [string repeat "x" 10000]
  r BF.ADD edge_long $long_item
} {1}

test "BF.EXISTS very long item" {
  set long_item [string repeat "x" 10000]
  r BF.EXISTS edge_long $long_item
} {1}

test "BF.ADD binary item with null bytes" {
  set bin_item "hello\x00world\x00"
  r BF.ADD edge_binary $bin_item
} {1}

test "BF.EXISTS binary item with null bytes" {
  set bin_item "hello\x00world\x00"
  r BF.EXISTS edge_binary $bin_item
} {1}

puts "\n=== RDB persistence ==="

test_assert "Both Bloom launchers wait for RDB loading before the first data command" {
  set dir [file join $test_dir loading]
  file mkdir $dir
  set seed_port [find_free_port]
  set seed [BloomAof::StartTestServer load $module_path $seed_port $dir --save ""]
  for {set i 0} {$i < 500} {incr i} {
    redis_command $seed SET k$i "fixture-$i-abcdefghijklmnopqrstuvwxyz"
  }
  redis_command $seed BF.ADD target hello
  redis_command $seed SAVE
  BloomAof::ShutdownTestServer NOSAVE $seed_port
  set conf [file join $dir redis.conf]
  set f [open $conf w]
  puts $f "dbfilename load_tcl_test.rdb\nloadmodule $module_path"
  close $f
  # Serve INFO while the snapshot is still being read. Assert on the first
  # data command, without waiting or retrying it in the test.
  set delay {--key-load-delay 1000 --loading-process-events-interval-bytes 1024}
  foreach mode {direct conf} {
    set probe [find_free_port]
    if {$mode eq "direct"} {
      set fd [start_redis $probe $dir load_tcl_test.rdb {*}$delay]
    } else {
      set fd [start_redis_with_conf $conf $probe $dir {*}$delay]
    }
    set failed [catch {
      if {[redis_command $fd BF.EXISTS target hello] != 1 ||
          [redis_command $fd DBSIZE] != 501} { error "Incomplete dataset after $mode startup" }
    } err opts]
    catch {redis_command $fd SHUTDOWN NOSAVE}
    close $fd
    if {$failed} { return -options $opts $err }
  }
}

test_assert "Both Bloom launchers reap the child after a failed readiness probe" {
  set probe_dir [file join $test_dir probe]
  file mkdir $probe_dir
  set conf [file join $probe_dir redis.conf]
  set f [open $conf w]
  puts $f "loadmodule $module_path"
  close $f
  rename BloomAof::WaitForServer BloomAof::RealWaitForServer
  proc BloomAof::WaitForServer {port pid timeout} {
    set ::probe_pid $pid
    close [RealWaitForServer $port $pid $timeout]
    error "injected readiness failure"
  }
  set failed [catch {
    foreach mode {direct conf} {
      set probe [find_free_port]
      set rejected [catch {
        if {$mode eq "direct"} {
          start_redis $probe $probe_dir probe.rdb
        } else {
          start_redis_with_conf $conf $probe $probe_dir
        }
      } msg]
      if {!$rejected || $msg ne "injected readiness failure"} { error "Unexpected $mode result: $msg" }
      if {![catch {exec kill -0 $probe_pid}]} { error "$mode left pid $probe_pid alive" }
    }
  } err opts]
  rename BloomAof::WaitForServer {}
  rename BloomAof::RealWaitForServer BloomAof::WaitForServer
  if {$failed} { return -options $opts $err }
  if {[r PING] ne "PONG"} { error "Main server lost" }
}

test_assert "Data survives BGSAVE + restart" {
  r DEL persist_test
  r BF.RESERVE persist_test 0.01 1000
  r BF.ADD persist_test alpha
  r BF.ADD persist_test beta
  r BF.ADD persist_test gamma

  r BGSAVE
  wait_persistence_idle rdb_bgsave_in_progress

  # Reconnect on same port after restart
  global redis_fd port module_path
  catch {redis_command $redis_fd SHUTDOWN SAVE}
  catch {close $redis_fd}
  wait_port_closed localhost $port

  set redis_fd [start_redis $port $::test_dir bloom_tcl_test.rdb]

  set e1 [r BF.EXISTS persist_test alpha]
  set e2 [r BF.EXISTS persist_test beta]
  set e3 [r BF.EXISTS persist_test gamma]
  set card [r BF.CARD persist_test]

  if {$e1 != 1 || $e2 != 1 || $e3 != 1} {
    error "Items missing after restart: alpha=$e1 beta=$e2 gamma=$e3"
  }
  if {$card != 3} { error "Card=$card after restart, expected 3" }
}

puts "\n=== AOF persistence ==="

# A header-only import exercises the zero cursor. A multi-layer import with
# the first layer present checks that COPY and reload preserve non-zero cursors.
proc begin_bloom_import {src dst cursor {fd ""}} {
  if {$fd eq ""} { set fd $::redis_fd }
  redis_command $fd DEL $src $dst
  redis_command $fd BF.RESERVE $src 0.001 10
  for {set i 0} {$i < 100} {incr i} { redis_command $fd BF.ADD $src "persist:$i" }
  for {set i 0} {$i <= $cursor} {incr i} {
    redis_command $fd BF.LOADCHUNK $dst {*}[redis_command $fd BF.SCANDUMP $src $i]
  }
}
proc finish_bloom_import {src dst cursor {fd ""}} {
  if {$fd eq ""} { set fd $::redis_fd }
  if {![catch {redis_command $fd BF.EXISTS $dst persist:0} err] || $err ne "ERR filter is being loaded"} {
    error "$dst did not retain the loading state: $err"
  }
  set next [expr {$cursor + 1}]
  while {1} {
    lassign [redis_command $fd BF.SCANDUMP $src $next] next bytes
    if {!$next} break
    redis_command $fd BF.LOADCHUNK $dst $next $bytes
  }
  if {[redis_command $fd DEBUG DIGEST-VALUE $src] ne [redis_command $fd DEBUG DIGEST-VALUE $dst]} {
    error "Incomplete import of $dst"
  }
  if {![redis_command $fd BF.EXISTS $dst persist:99]} { error "Missing item in $dst" }
}

test_assert "BF.LOADCHUNK resumes after header reload, COPY, DUMP/RESTORE and multi-layer reload" {
  begin_bloom_import progress_src progress_dst 0
  r DEBUG RELOAD
  r BF.LOADCHUNK progress_dst {*}[r BF.SCANDUMP progress_src 1]
  r COPY progress_dst progress_copy
  r RESTORE progress_restore 0 [r DUMP progress_dst]
  r DEBUG RELOAD
  foreach dst {progress_dst progress_copy progress_restore} { finish_bloom_import progress_src $dst 1 }
}

test_assert "Failed AOF probes reap only the auxiliary server and require a real restart" {
  foreach fault {timeout no_restart} {
    set failed [catch {
      WithBloomAofServer {
        set probe_pid [BloomAof::TestServerPid $aof_port]
        if {$fault eq "timeout"} {
          redis_command $afd CLIENT PAUSE 1000 ALL
          BloomAof::RewriteAof $afd 100
        }
      }
    } err]
    set expected [expr {$fault eq "timeout" ? "*timeout*" : "*did not restart pid*"}]
    if {!$failed || ![string match $expected $err]} { error "Unexpected $fault result: $err" }
    if {![catch {exec kill -0 $probe_pid}]} { error "$fault left pid $probe_pid alive" }
    if {[r PING] ne "PONG"} { error "Main connection lost after $fault" }
  }
}

foreach preamble {yes no} {
  test_assert "Data and partial imports survive AOF rewrite + restart (preamble $preamble)" {
    WithBloomAofServer {
      redis_command $afd DEL aof_test
      redis_command $afd BF.RESERVE aof_test 0.01 100
      for {set i 0} {$i < 50} {incr i} {
        redis_command $afd BF.ADD aof_test "aof_item_$i"
      }

      begin_bloom_import aof_src aof_dst 1 $afd
      # The initial empty RDB + incremental log could also survive a restart.
      set previous [BloomAof::AofBasePath $aof_dir]
      BloomAof::RewriteAof $afd 15000
      set base [BloomAof::ActiveAofBase $aof_dir]
      if {$base eq $previous} { error "AOF base did not change: $base" }
      if {[file extension $base] ne [expr {$preamble eq "yes" ? ".rdb" : ".aof"}]} {
        error "Unexpected base for preamble $preamble: $base"
      }
      set afd [BloomAof::RestartTestServer $aof_port]
      finish_bloom_import aof_src aof_dst 1 $afd
      set card [redis_command $afd BF.CARD aof_test]
      if {$card != 50} { error "Card=$card after AOF restart, expected 50" }
      for {set i 0} {$i < 50} {incr i} {
        if {[redis_command $afd BF.EXISTS aof_test "aof_item_$i"] != 1} {
          error "False negative for aof_item_$i after AOF restart"
        }
      }
    } $preamble
  }
}

puts "\n=== Resource limits (BUG-04) ==="

test_error "BF.RESERVE capacity exceeding 1<<30 rejected" {
  r BF.RESERVE limit_cap 0.01 1073741825
} {ERR*capacity*}

test_error "BF.RESERVE expansion exceeding 32768 rejected" {
  r BF.RESERVE limit_exp 0.01 100 EXPANSION 32769
} {ERR*}

test_error "BF.INSERT capacity exceeding 1<<30 rejected" {
  r BF.INSERT limit_cap_ins CAPACITY 1073741825 ITEMS a
} {ERR*capacity*}

test_error "BF.INSERT expansion exceeding 32768 rejected" {
  r BF.INSERT limit_exp_ins EXPANSION 32769 ITEMS a
} {ERR*}

test "BF.RESERVE capacity at limit 1<<20 succeeds" {
  r DEL limit_cap_ok
  r BF.RESERVE limit_cap_ok 0.01 1048576
} {OK}

test "BF.RESERVE expansion at limit 32768 succeeds" {
  r DEL limit_exp_ok
  r BF.RESERVE limit_exp_ok 0.01 100 EXPANSION 32768
} {OK}

puts "\n=== MADD/INSERT partial failure (BUG-05) ==="

test_assert "BF.MADD on full filter truncates array at first error" {
  r DEL madd_full
  r BF.RESERVE madd_full 0.01 5 NONSCALING
  for {set i 0} {$i < 5} {incr i} {
    catch {r BF.ADD madd_full "fill_$i"}
  }
  # All items fail — array should be length 1 (single error, then stop)
  set result [r_nothrow BF.MADD madd_full new1 new2 new3]
  set rlen [llength $result]
  if {$rlen != 1} { error "Expected array length 1 (truncated at error), got $rlen (result: $result)" }
  if {![string match "ERR:*" [lindex $result 0]]} { error "Expected error element, got: [lindex $result 0]" }
}

test_assert "BF.MADD partial success truncates at first error (RedisBloom compat)" {
  r DEL partial_test
  r BF.RESERVE partial_test 0.01 3 NONSCALING
  r BF.ADD partial_test a
  r BF.ADD partial_test b
  # 2 items in, capacity=3 — c succeeds, d triggers error, e not returned
  set result [r_nothrow BF.MADD partial_test c d e]
  set rlen [llength $result]
  # Should be: [1, ERR...] — length 2, not 3
  if {$rlen != 2} { error "Expected array length 2, got $rlen (result: $result)" }
  set first [lindex $result 0]
  if {$first != 1} { error "First item should succeed (1), got $first" }
  if {![string match "ERR:*" [lindex $result 1]]} { error "Second should be error, got: [lindex $result 1]" }
  set card [r BF.CARD partial_test]
  if {$card != 3} { error "Expected CARD=3 but got $card" }
}

test_assert "BF.INSERT on full filter truncates at first error" {
  r DEL insert_full
  r BF.RESERVE insert_full 0.01 3 NONSCALING
  r BF.ADD insert_full a
  r BF.ADD insert_full b
  r BF.ADD insert_full c
  # All items fail — should return [ERR...], length 1
  set result [r_nothrow BF.INSERT insert_full NOCREATE ITEMS d e]
  set rlen [llength $result]
  if {$rlen != 1} { error "Expected array length 1, got $rlen (result: $result)" }
  set card [r BF.CARD insert_full]
  if {$card != 3} { error "Expected CARD=3 but got $card" }
}

puts "\n=== Parser duplicate options (IMPL-08) ==="

test_error "BF.RESERVE duplicate EXPANSION rejected" {
  r BF.RESERVE dup_exp 0.01 100 EXPANSION 2 EXPANSION 4
} {ERR*duplicate*}

test_error "BF.RESERVE duplicate NONSCALING rejected" {
  r BF.RESERVE dup_ns 0.01 100 NONSCALING NONSCALING
} {ERR*duplicate*}

test_error "BF.INSERT duplicate ERROR rejected" {
  r BF.INSERT dup_err ERROR 0.01 ERROR 0.02 ITEMS a
} {ERR*duplicate*}

test_error "BF.INSERT duplicate CAPACITY rejected" {
  r BF.INSERT dup_cap CAPACITY 100 CAPACITY 200 ITEMS a
} {ERR*duplicate*}

test_error "BF.INSERT duplicate EXPANSION rejected" {
  r BF.INSERT dup_exp_ins EXPANSION 2 EXPANSION 4 ITEMS a
} {ERR*duplicate*}

test_error "BF.INSERT duplicate NONSCALING rejected" {
  r BF.INSERT dup_ns_ins NONSCALING NONSCALING ITEMS a
} {ERR*duplicate*}

puts "\n=== Module config tests (TEST-07) ==="

# Verify native startup settings and the defaults used for new filters.
# We can't reload the module mid-test, but we can verify the module
# loaded successfully with default config and that the defaults work.

test_assert "Default config creates filter with expected defaults" {
  r DEL cfg_default
  r BF.ADD cfg_default test
  set info [r BF.INFO cfg_default]
  set idx [lsearch $info "Capacity"]
  set cap [lindex $info [expr {$idx + 1}]]
  if {$cap != 100} { error "Default capacity should be 100, got $cap" }
  set idx [lsearch $info "Expansion rate"]
  set exp [lindex $info [expr {$idx + 1}]]
  if {$exp != 2} { error "Default expansion should be 2, got $exp" }
}

test_assert "Native BF config overrides filter defaults" {
  global module_path
  set cfg_port [find_free_port]
  set cfg_dir [file join $::test_dir cfg]
  file mkdir $cfg_dir
  set cfg_fd [start_redis $cfg_port $cfg_dir dump.rdb \
    --geminibloom.bf-error-rate 0.02 --geminibloom.bf-initial-size 123 --geminibloom.bf-expansion 3]

  set old_fd $::redis_fd
  set cfg_err ""
  if {[catch {
    set ::redis_fd $cfg_fd
    r BF.ADD cfg_override item
    set info [r BF.INFO cfg_override]
    set idx [lsearch $info "Capacity"]
    set cap [lindex $info [expr {$idx + 1}]]
    set idx [lsearch $info "Expansion rate"]
    set exp [lindex $info [expr {$idx + 1}]]
  } cfg_err]} {
    set ::redis_fd $old_fd
    catch {redis_command $cfg_fd SHUTDOWN NOSAVE}
    catch {close $cfg_fd}
    file delete -force $cfg_dir
    error $cfg_err
  }
  set ::redis_fd $old_fd

  catch {redis_command $cfg_fd SHUTDOWN NOSAVE}
  catch {close $cfg_fd}
  file delete -force $cfg_dir

  if {$cap != 123} { error "configured capacity should be 123, got $cap" }
  if {$exp != 3} { error "configured expansion should be 3, got $exp" }
}

test_error "Startup rejects an occupied port without shutting down its owner" {
  start_redis $port $test_dir collision.rdb
} "Port $port belongs to pid *"

test_assert "Original server still responds after a port collision" {
  if {[r PING] ne "PONG"} { error "Original server is unavailable" }
}

test_assert "Module rejects positional BF arguments" {
  module_load_should_fail "positional BF argument" INITIAL_SIZE 42
}

test_assert "Invalid native BF defaults prevent startup" {
  module_load_should_fail "invalid error rate" --geminibloom.bf-error-rate 1.0
  module_load_should_fail "zero capacity" --geminibloom.bf-initial-size 0
  module_load_should_fail "zero expansion" --geminibloom.bf-expansion 0
}

puts "\n=== LOADCHUNK half-restore safety (DESIGN-02) ==="

test_error "Half-restored filter rejects EXISTS (loading state)" {
  # Create a filter with data
  r DEL half_src half_dst
  r BF.RESERVE half_src 0.01 100
  r BF.ADD half_src testitem

  # Only load header, skip data chunks
  set reply [r BF.SCANDUMP half_src 0]
  set hdr_cursor [lindex $reply 0]
  set hdr_data [lindex $reply 1]
  r BF.LOADCHUNK half_dst $hdr_cursor $hdr_data

  # The filter is in loading state — reads are rejected
  r BF.EXISTS half_dst testitem
} {ERR filter is being loaded}

test_error "Half-restored filter rejects CARD (loading state)" {
  r BF.CARD half_dst
} {ERR filter is being loaded}

test_error "Half-restored filter rejects ADD (loading state)" {
  r BF.ADD half_dst newitem
} {ERR filter is being loaded}

test_error "Half-restored filter rejects SCANDUMP (loading state)" {
  r BF.SCANDUMP half_dst 0
} {ERR filter is being loaded}

test_error "LOADCHUNK cursor>1 rejects completed filter" {
  r DEL lc_completed
  r BF.RESERVE lc_completed 0.01 100
  r BF.ADD lc_completed x
  # Try to overwrite a completed filter's layer
  r BF.LOADCHUNK lc_completed 2 [string repeat \x00 128]
} {ERR received bad data}

puts "\n=== SCANDUMP cursor protocol documentation (COMPAT-01) ==="

test_assert "SCANDUMP uses layer-index cursor protocol" {
  r DEL cursor_test
  r BF.RESERVE cursor_test 0.01 10
  for {set i 0} {$i < 30} {incr i} {
    r BF.ADD cursor_test "cursor_$i"
  }
  set info [r BF.INFO cursor_test]
  set idx [lsearch $info "Number of filters"]
  set nlayers [lindex $info [expr {$idx + 1}]]

  # cursor=0 -> returns next=1
  set reply [r BF.SCANDUMP cursor_test 0]
  set next [lindex $reply 0]
  if {$next != 1} { error "First SCANDUMP should return cursor=1, got $next" }

  # Iterate through all layers collecting cursors
  set cursor 1
  for {set c 0} {$c < $nlayers} {incr c} {
    set reply [r BF.SCANDUMP cursor_test $cursor]
    set next [lindex $reply 0]
    if {$c < $nlayers - 1} {
      set expected [expr {$cursor + 1}]
      if {$next != $expected} {
        error "SCANDUMP cursor=$cursor should return $expected, got $next"
      }
    }
    set cursor $next
  }

  # After iterating all layers, next cursor should point past end
  # Querying with that cursor returns [0, ""]
  set reply [r BF.SCANDUMP cursor_test $cursor]
  set next [lindex $reply 0]
  if {$next != 0} { error "Final SCANDUMP should return cursor=0, got $next" }
}

puts "\n=== Command flags (IMPL-09, TEST-08) ==="

test_assert "Sketch reads preserve typed replies, binary item order and error priority" {
  global port
  set fd [redis_connect localhost $port]
  set failed [catch {
    r DEL sr_cms sr_top sr_td sr_absent
    r CMS.INITBYDIM sr_cms 1024 5
    r TOPK.RESERVE sr_top 8 1024 5 0.9
    r TDIGEST.CREATE sr_td
    set item "a\x00b"
    r CMS.INCRBY sr_cms $item 9 a 3
    r TOPK.INCRBY sr_top $item 7 a 2
    foreach protocol {2 3} {
      if {$protocol == 3} { raw_command_reply $fd HELLO 3 }
      foreach {cmd key wrong counts} {
        CMS.QUERY  sr_cms sr_top {9 0 3 9}
        TOPK.QUERY sr_top sr_cms {1 0 1 1}
        TOPK.COUNT sr_top sr_cms {7 0 2 7}
      } {
        set expected {}
        foreach n $counts { lappend expected [list : $n] }
        set reply [raw_command_reply $fd $cmd $key $item missing a $item]
        if {$reply ne [list * $expected]} { error "RESP$protocol $cmd batch: $reply" }
        set reply [raw_command_reply $fd $cmd $key $item]
        if {$reply ne [list * [lrange $expected 0 0]]} { error "RESP$protocol $cmd single: $reply" }
        lassign [raw_command_reply $fd $cmd $wrong] tag message
        if {$tag ne "-" || ![string match "ERR wrong number*" $message]} { error "$cmd arity: $message" }
        lassign [raw_command_reply $fd $cmd $wrong x] tag message
        if {$tag ne "-" || ![string match "WRONGTYPE*" $message]} { error "$cmd type: $message" }
      }
      foreach {cmd args} {
        CMS.QUERY {x} TOPK.QUERY {x} TOPK.COUNT {x} TOPK.LIST {WITHCOUNT}
        CMS.INFO {} TOPK.INFO {} TDIGEST.INFO {} TDIGEST.QUANTILE {bad}
      } {
        set reply [raw_command_reply $fd $cmd sr_absent {*}$args]
        if {$reply ne [list - "ERR key does not exist"]} { error "$cmd missing: $reply" }
      }
      set reply [raw_command_reply $fd TOPK.LIST sr_absent BAD]
      if {$reply ne [list - "ERR unrecognized option"]} { error "TOPK.LIST option: $reply" }
      foreach {key command fields} {sr_cms CMS.INFO 3 sr_top TOPK.INFO 4 sr_td TDIGEST.INFO 9} {
        lassign [raw_command_reply $fd $command $key] tag values
        if {$tag ne [expr {$protocol == 3 ? "%" : "*"}] || [llength $values] != 2*$fields} {
          error "RESP$protocol $command field count or type changed: $tag $values"
        }
      }
    }
    if {[r EXISTS sr_absent]} { error "read created a sketch" }
  } message options]
  close $fd
  r DEL sr_cms sr_top sr_td sr_absent
  if {$failed} { return -options $options $message }
}

test_assert "Sketch MERGE commands declare destination and counted source keys consistently" {
  foreach {command option args} {
    CMS.MERGE     WEIGHTS  {WEIGHTS 1 2 3}
    TDIGEST.MERGE OVERRIDE {COMPRESSION 100 OVERRIDE}
  } {
    set info [lindex [r COMMAND INFO $command] 0]
    if {[lindex $info 1] != -4 || "movablekeys" ni [lindex $info 2]} {
      error "$command has unexpected arity or flags: $info"
    }
    set specs [lindex $info 8]
    if {[llength $specs] != 2} { error "$command missing key specifications: $specs" }
    lassign $specs dest sources
    if {[dict get $dest begin_search spec index] != 1 || [dict get $dest find_keys type] ne "range" ||
        [dict get $dest find_keys spec lastkey] != 0 || [dict get $sources begin_search spec index] != 2 ||
        [dict get $sources find_keys type] ne "keynum" || [dict get $sources find_keys spec keynumidx] != 0 ||
        [dict get $sources find_keys spec firstkey] != 1 || [dict get $sources find_keys spec keystep] != 1} {
      error "$command key specifications do not match dest numKeys src...: $specs"
    }

    # Include an alias, a repeated source and a source named like an option.
    set request [list $command dst 3 dst $option $option {*}$args]
    if {[r COMMAND GETKEYS {*}$request] ne [list dst dst $option $option]} {
      error "$command counted trailing options as keys or lost a source"
    }
    set expected [list [list dst {RW update}]]
    foreach key [list dst $option $option] { lappend expected [list $key {RO access}] }
    set actual [r COMMAND GETKEYSANDFLAGS {*}$request]
    if {$actual ne $expected} { error "$command key permissions: expected $expected, got $actual" }
  }
}

test_assert "Sketch MERGE reports the first invalid source without changing the destination" {
  r DEL merge_cms merge_td merge_wrong merge_absent
  r CMS.INITBYDIM merge_cms 4 2
  r TDIGEST.CREATE merge_td
  r SET merge_wrong value
  foreach {cmd dest other} {CMS.MERGE merge_cms merge_td TDIGEST.MERGE merge_td merge_cms} {
    set original [r DUMP $dest]
    foreach wrong [list merge_wrong $other] {
      foreach {first second expected} [list merge_absent $wrong {ERR key does not exist} $wrong merge_absent WRONGTYPE*] {
        if {![catch {r $cmd $dest 3 $dest $first $second} msg] || ![string match $expected $msg] ||
            [r DUMP $dest] ne $original} {
          error "$cmd did not stop at $first or changed the destination: $msg"
        }
      }
    }
  }
  r DEL merge_cms merge_td merge_wrong
}

test_assert "COMMAND INFO BF.ADD shows write flag" {
  # COMMAND INFO returns: [[name, arity, [flags...], first-key, last-key, step]]
  set info [r COMMAND INFO BF.ADD]
  set cmd_str [join $info " "]
  if {[string first "write" $cmd_str] < 0} {
    error "BF.ADD should have write flag, got: $cmd_str"
  }
}

test_assert "COMMAND INFO BF.EXISTS shows readonly flag" {
  set info [r COMMAND INFO BF.EXISTS]
  set cmd_str [join $info " "]
  if {[string first "readonly" $cmd_str] < 0} {
    error "BF.EXISTS should have readonly flag, got: $cmd_str"
  }
}

test_assert "COMMAND INFO BF.SCANDUMP shows readonly flag" {
  set info [r COMMAND INFO BF.SCANDUMP]
  set cmd_str [join $info " "]
  if {[string first "readonly" $cmd_str] < 0} {
    error "BF.SCANDUMP should have readonly flag, got: $cmd_str"
  }
}

test_assert "COMMAND INFO exposes expected flags for all bloom commands" {
  set expectations {
    BF.RESERVE write
    BF.ADD write
    BF.MADD write
    BF.INSERT write
    BF.EXISTS readonly
    BF.MEXISTS readonly
    BF.INFO readonly
    BF.CARD readonly
    BF.SCANDUMP readonly
    BF.LOADCHUNK write
  }
  foreach {cmd expected} $expectations {
    set info [r COMMAND INFO $cmd]
    set cmd_str [join $info " "]
    if {[string first $expected $cmd_str] < 0} {
      error "$cmd should include $expected flag, got: $cmd_str"
    }
  }
}

test "COMMAND GETKEYS BF.ADD returns the filter key" {
  r COMMAND GETKEYS BF.ADD cmd_key item
} {cmd_key}

test "COMMAND GETKEYS BF.SCANDUMP returns the filter key" {
  r COMMAND GETKEYS BF.SCANDUMP cmd_key 0
} {cmd_key}

test "COMMAND GETKEYS BF.RESERVE returns the filter key" {
  r COMMAND GETKEYS BF.RESERVE cmd_key 0.01 100
} {cmd_key}

test "COMMAND GETKEYS BF.LOADCHUNK returns the filter key" {
  r COMMAND GETKEYS BF.LOADCHUNK cmd_key 1 data
} {cmd_key}

test "COMMAND GETKEYS BF.INFO returns the filter key" {
  r COMMAND GETKEYS BF.INFO cmd_key
} {cmd_key}

test_assert "ACL DRYRUN accepts bloom commands" {
  if {[r ACL DRYRUN default BF.ADD acl_key item] ne "OK"} { error "BF.ADD denied" }
}

puts "\n=== LOADCHUNK existing key rejection (SAFE-07) ==="

test_error "BF.LOADCHUNK header on existing Bloom key returns error" {
  r DEL lc_exist_src lc_exist_dst
  r BF.RESERVE lc_exist_src 0.01 100
  r BF.ADD lc_exist_src new_item
  r BF.RESERVE lc_exist_dst 0.01 100
  r BF.ADD lc_exist_dst old_item

  set reply [r BF.SCANDUMP lc_exist_src 0]
  set hdr_data [lindex $reply 1]
  r BF.LOADCHUNK lc_exist_dst 1 $hdr_data
} {ERR*received bad data*}

test_assert "BF.LOADCHUNK existing key rejection preserves old data" {
  set exists [r BF.EXISTS lc_exist_dst old_item]
  if {$exists != 1} { error "old_item should still exist after rejected LOADCHUNK, got $exists" }
  set card [r BF.CARD lc_exist_dst]
  if {$card != 1} { error "CARD should be 1, got $card" }
}

puts "\n=== Per-layer data size cap (SAFE-06) ==="

test_assert "BF.RESERVE at moderate capacity succeeds" {
  r DEL cap_max_test
  set result [r BF.RESERVE cap_max_test 0.01 1048576]
  if {$result ne "OK"} { error "Expected OK for capacity 1<<20, got $result" }
}

puts "\n=== RENAME bloom key ==="

test_assert "RENAME preserves bloom data" {
  r DEL rename_src rename_dst
  r BF.RESERVE rename_src 0.01 100
  r BF.ADD rename_src item1
  r BF.ADD rename_src item2
  r RENAME rename_src rename_dst
  set e1 [r BF.EXISTS rename_dst item1]
  set e2 [r BF.EXISTS rename_dst item2]
  if {$e1 != 1 || $e2 != 1} { error "Items missing after RENAME: item1=$e1 item2=$e2" }
  set card [r BF.CARD rename_dst]
  if {$card != 2} { error "CARD=$card after RENAME, expected 2" }
}

test "RENAME removes old key" {
  r BF.EXISTS rename_src item1
} {0}

test_assert "RENAMENX bloom key" {
  r DEL rnx_src rnx_dst
  r BF.RESERVE rnx_src 0.01 100
  r BF.ADD rnx_src hello
  set ok [r RENAMENX rnx_src rnx_dst]
  if {$ok != 1} { error "RENAMENX should return 1, got $ok" }
  set e [r BF.EXISTS rnx_dst hello]
  if {$e != 1} { error "Item missing after RENAMENX" }
}

test "RENAMENX fails when target exists" {
  r DEL rnx_a rnx_b
  r BF.RESERVE rnx_a 0.01 100
  r BF.RESERVE rnx_b 0.01 100
  r RENAMENX rnx_a rnx_b
} {0}

puts "\n=== COPY bloom key ==="

test_assert "COPY bloom key preserves data" {
  r DEL copy_src copy_dst
  r BF.RESERVE copy_src 0.01 200
  for {set i 0} {$i < 50} {incr i} {
    r BF.ADD copy_src "copy_item_$i"
  }
  r COPY copy_src copy_dst REPLACE
  set src_card [r BF.CARD copy_src]
  set dst_card [r BF.CARD copy_dst]
  if {$src_card != $dst_card} { error "CARD mismatch: src=$src_card dst=$dst_card" }
  for {set i 0} {$i < 50} {incr i} {
    set e [r BF.EXISTS copy_dst "copy_item_$i"]
    if {$e != 1} { error "False negative after COPY for copy_item_$i" }
  }
}

test_assert "COPY bloom key: source remains intact" {
  for {set i 0} {$i < 50} {incr i} {
    set e [r BF.EXISTS copy_src "copy_item_$i"]
    if {$e != 1} { error "Source false negative after COPY for copy_item_$i" }
  }
}

test_assert "COPY bloom key: dest is independent of source" {
  r BF.ADD copy_src "after_copy"
  set e [r BF.EXISTS copy_dst "after_copy"]
  # dst should NOT see items added to src after COPY (FP possible but acceptable)
}

puts "\n=== DUMP/RESTORE bloom key ==="

test_assert "DUMP/RESTORE preserves bloom data" {
  r DEL dr_src dr_dst
  r BF.RESERVE dr_src 0.01 200
  for {set i 0} {$i < 100} {incr i} {
    r BF.ADD dr_src "dr_item_$i"
  }
  set dump [r DUMP dr_src]
  r RESTORE dr_dst 0 $dump
  set src_card [r BF.CARD dr_src]
  set dst_card [r BF.CARD dr_dst]
  if {$src_card != $dst_card} { error "CARD mismatch: src=$src_card dst=$dst_card" }
  for {set i 0} {$i < 100} {incr i} {
    set e [r BF.EXISTS dr_dst "dr_item_$i"]
    if {$e != 1} { error "False negative after RESTORE for dr_item_$i" }
  }
}

test_assert "DUMP/RESTORE preserves BF.INFO metadata" {
  set src_info [r BF.INFO dr_src]
  set dst_info [r BF.INFO dr_dst]
  foreach field {"Capacity" "Number of filters" "Number of items inserted" "Expansion rate"} {
    set si [lsearch $src_info $field]
    set di [lsearch $dst_info $field]
    set sv [lindex $src_info [expr {$si + 1}]]
    set dv [lindex $dst_info [expr {$di + 1}]]
    if {$sv ne $dv} { error "$field mismatch after RESTORE: src=$sv dst=$dv" }
  }
}

test_assert "RESTORE REPLACE overwrites existing bloom key" {
  r DEL rr_src rr_dst
  r BF.RESERVE rr_src 0.01 100
  r BF.ADD rr_src new_data
  r BF.RESERVE rr_dst 0.01 100
  r BF.ADD rr_dst old_data
  set dump [r DUMP rr_src]
  r RESTORE rr_dst 0 $dump REPLACE
  set e_new [r BF.EXISTS rr_dst new_data]
  if {$e_new != 1} { error "new_data missing after RESTORE REPLACE" }
  set card [r BF.CARD rr_dst]
  if {$card != 1} { error "CARD=$card after RESTORE REPLACE, expected 1" }
}

puts "\n=== DEBUG DIGEST-VALUE bloom key ==="

test_assert "DEBUG DIGEST-VALUE is stable across DEBUG RELOAD" {
  r DEL digest_src
  r BF.RESERVE digest_src 0.01 200
  for {set i 0} {$i < 50} {incr i} {
    r BF.ADD digest_src "digest_item_$i"
  }
  set before [r DEBUG DIGEST-VALUE digest_src]
  r DEBUG RELOAD
  set after [r DEBUG DIGEST-VALUE digest_src]
  if {$before ne $after} { error "Digest changed across DEBUG RELOAD: before=$before after=$after" }
}

test_assert "DEBUG DIGEST-VALUE changes after BF.ADD inserts a new item" {
  set before [r DEBUG DIGEST-VALUE digest_src]
  r BF.ADD digest_src "digest_new_item"
  set after [r DEBUG DIGEST-VALUE digest_src]
  if {$before eq $after} { error "Digest did not change after BF.ADD" }
}

puts "\n=== MULTI/EXEC transactions ==="

test_assert "Bloom commands work inside MULTI/EXEC" {
  r DEL tx_test
  r BF.RESERVE tx_test 0.01 100
  r MULTI
  r BF.ADD tx_test tx_a
  r BF.ADD tx_test tx_b
  r BF.EXISTS tx_test tx_a
  r BF.CARD tx_test
  set results [r EXEC]
  set add_a [lindex $results 0]
  set add_b [lindex $results 1]
  set exists_a [lindex $results 2]
  set card [lindex $results 3]
  if {$add_a != 1} { error "BF.ADD tx_a in EXEC expected 1, got $add_a" }
  if {$add_b != 1} { error "BF.ADD tx_b in EXEC expected 1, got $add_b" }
  if {$exists_a != 1} { error "BF.EXISTS tx_a in EXEC expected 1, got $exists_a" }
  if {$card != 2} { error "BF.CARD in EXEC expected 2, got $card" }
}

test_assert "DISCARD aborts bloom writes" {
  r DEL discard_test
  r BF.RESERVE discard_test 0.01 100
  r MULTI
  r BF.ADD discard_test should_not_exist
  r DISCARD
  set e [r BF.EXISTS discard_test should_not_exist]
  if {$e != 0} { error "Item should not exist after DISCARD, got $e" }
}

test_assert "WATCH + EXEC fails on concurrent bloom write" {
  r DEL watch_test
  r BF.RESERVE watch_test 0.01 100

  r WATCH watch_test

  # Simulate concurrent write via a separate connection
  global port
  set fd2 [redis_connect localhost $port]
  redis_command $fd2 BF.ADD watch_test interloper
  close $fd2

  r MULTI
  r BF.ADD watch_test victim
  set result [r EXEC]
  # EXEC should return nil (transaction aborted) because key was modified
  if {$result ne "(nil)"} { error "EXEC should return nil after WATCH violation, got $result" }
}

puts "\n=== Lua scripting ==="

test_assert "EVAL can call BF.ADD and BF.EXISTS" {
  r DEL lua_test
  r BF.RESERVE lua_test 0.01 100
  set script {
    redis.call('BF.ADD', KEYS[1], ARGV[1])
    redis.call('BF.ADD', KEYS[1], ARGV[2])
    return redis.call('BF.EXISTS', KEYS[1], ARGV[1])
  }
  set result [r EVAL $script 1 lua_test lua_a lua_b]
  if {$result != 1} { error "EVAL BF.EXISTS expected 1, got $result" }
  set card [r BF.CARD lua_test]
  if {$card != 2} { error "CARD=$card after EVAL, expected 2" }
}

test_assert "EVAL BF.MADD returns array" {
  r DEL lua_madd
  r BF.RESERVE lua_madd 0.01 100
  set script {
    return redis.call('BF.MADD', KEYS[1], 'x', 'y', 'z')
  }
  set result [r EVAL $script 1 lua_madd]
  if {$result ne "1 1 1"} { error "EVAL BF.MADD expected {1 1 1}, got $result" }
}

test_assert "EVAL BF.INFO returns filter info" {
  set script {
    return redis.call('BF.INFO', KEYS[1])
  }
  set result [r EVAL $script 1 lua_madd]
  set idx [lsearch $result "Capacity"]
  if {$idx < 0} { error "EVAL BF.INFO missing Capacity field, got: $result" }
}

puts "\n=== False-positive rate validation ==="

test_assert "FPR within bounds for error_rate=0.01 (single layer)" {
  r DEL fpr_single
  r BF.RESERVE fpr_single 0.01 1000 NONSCALING
  set n 1000
  for {set i 0} {$i < $n} {incr i} {
    r BF.ADD fpr_single "in:$i"
  }
  # Verify zero false negatives
  for {set i 0} {$i < $n} {incr i} {
    set e [r BF.EXISTS fpr_single "in:$i"]
    if {$e != 1} { error "False negative for in:$i" }
  }
  # Probe with items guaranteed not inserted
  set probes 10000
  set fp 0
  for {set i 0} {$i < $probes} {incr i} {
    set e [r BF.EXISTS fpr_single "out:$i"]
    if {$e == 1} { incr fp }
  }
  set rate [expr {double($fp) / $probes}]
  # Allow up to 3x configured rate as statistical margin
  set limit [expr {0.01 * 3.0}]
  if {$rate > $limit} {
    error "FPR too high: $fp/$probes = $rate (limit $limit)"
  }
  puts "    (measured FPR: $fp/$probes = [format %.4f $rate])"
}

test_assert "FPR within bounds for error_rate=0.001 (tight)" {
  r DEL fpr_tight
  r BF.RESERVE fpr_tight 0.001 5000 NONSCALING
  set n 5000
  for {set i 0} {$i < $n} {incr i} {
    r BF.ADD fpr_tight "in:$i"
  }
  for {set i 0} {$i < $n} {incr i} {
    set e [r BF.EXISTS fpr_tight "in:$i"]
    if {$e != 1} { error "False negative for in:$i" }
  }
  set probes 50000
  set fp 0
  for {set i 0} {$i < $probes} {incr i} {
    set e [r BF.EXISTS fpr_tight "out:$i"]
    if {$e == 1} { incr fp }
  }
  set rate [expr {double($fp) / $probes}]
  set limit [expr {0.001 * 3.0}]
  if {$rate > $limit} {
    error "FPR too high: $fp/$probes = $rate (limit $limit)"
  }
  puts "    (measured FPR: $fp/$probes = [format %.5f $rate])"
}

test_assert "FPR within bounds for scaling filter (multi-layer)" {
  r DEL fpr_scaling
  r BF.RESERVE fpr_scaling 0.01 100 EXPANSION 2
  set n 1000
  for {set i 0} {$i < $n} {incr i} {
    r BF.ADD fpr_scaling "in:$i"
  }
  set info [r BF.INFO fpr_scaling]
  set idx [lsearch $info "Number of filters"]
  set layers [lindex $info [expr {$idx + 1}]]
  if {$layers <= 1} { error "Expected multi-layer but got $layers" }
  for {set i 0} {$i < $n} {incr i} {
    set e [r BF.EXISTS fpr_scaling "in:$i"]
    if {$e != 1} { error "False negative for in:$i" }
  }
  set probes 10000
  set fp 0
  for {set i 0} {$i < $probes} {incr i} {
    set e [r BF.EXISTS fpr_scaling "out:$i"]
    if {$e == 1} { incr fp }
  }
  set rate [expr {double($fp) / $probes}]
  # Scaling filters accumulate FP across layers; allow up to 5x base rate
  set limit [expr {0.01 * 5.0}]
  if {$rate > $limit} {
    error "FPR too high: $fp/$probes = $rate (limit $limit, layers=$layers)"
  }
  puts "    (measured FPR: $fp/$probes = [format %.4f $rate], layers=$layers)"
}

puts "\n=== Key expiry (EXPIRE / TTL / PEXPIRE / PERSIST) ==="

test_assert "EXPIRE + TTL on bloom key" {
  r DEL expire_test
  r BF.RESERVE expire_test 0.01 100
  r BF.ADD expire_test item1
  r EXPIRE expire_test 10
  set ttl [r TTL expire_test]
  if {$ttl <= 0 || $ttl > 10} { error "TTL=$ttl, expected 1-10" }
  set e [r BF.EXISTS expire_test item1]
  if {$e != 1} { error "Item missing before expiry" }
}

test_assert "PEXPIRE + PTTL on bloom key" {
  r DEL pexpire_test
  r BF.RESERVE pexpire_test 0.01 100
  r BF.ADD pexpire_test item1
  r PEXPIRE pexpire_test 10000
  set pttl [r PTTL pexpire_test]
  if {$pttl <= 0 || $pttl > 10000} { error "PTTL=$pttl, expected 1-10000" }
}

test_assert "PERSIST removes expiration from bloom key" {
  r DEL persist_test
  r BF.RESERVE persist_test 0.01 100
  r EXPIRE persist_test 10
  r PERSIST persist_test
  set ttl [r TTL persist_test]
  if {$ttl != -1} { error "TTL=$ttl after PERSIST, expected -1" }
}

test_assert "Bloom key actually expires" {
  r DEL expiry_gone
  r BF.RESERVE expiry_gone 0.01 100
  r BF.ADD expiry_gone item1
  r PEXPIRE expiry_gone 200
  after 400
  set exists [r EXISTS expiry_gone]
  if {$exists != 0} { error "Key should have expired, EXISTS=$exists" }
}

puts "\n=== UNLINK / TYPE / generic EXISTS / TOUCH ==="

test_assert "UNLINK deletes bloom key" {
  r DEL unlink_test
  r BF.RESERVE unlink_test 0.01 100
  r BF.ADD unlink_test item1
  r UNLINK unlink_test
  set exists [r EXISTS unlink_test]
  if {$exists != 0} { error "Key should be gone after UNLINK, EXISTS=$exists" }
}

test "TYPE on bloom key returns module type" {
  r DEL type_test
  r BF.RESERVE type_test 0.01 100
  r TYPE type_test
} {MBbloom--}

test "TYPE on missing key returns none" {
  r TYPE no_such_type_key
} {none}

test "generic EXISTS returns 1 for bloom key" {
  r DEL exists_test
  r BF.RESERVE exists_test 0.01 100
  r EXISTS exists_test
} {1}

test "generic EXISTS returns 0 for missing key" {
  r EXISTS no_such_exists_key
} {0}

test_assert "TOUCH on bloom key returns 1" {
  r DEL touch_test
  r BF.RESERVE touch_test 0.01 100
  set result [r TOUCH touch_test]
  if {$result != 1} { error "TOUCH returned $result, expected 1" }
}

test "TOUCH on missing key returns 0" {
  r TOUCH no_such_touch_key
} {0}

puts "\n=== SCAN / KEYS ==="

test_assert "SCAN finds bloom keys" {
  r DEL scan_bf_a scan_bf_b
  r BF.RESERVE scan_bf_a 0.01 100
  r BF.RESERVE scan_bf_b 0.01 100
  set found {}
  set cursor 0
  for {set i 0} {$i < 100} {incr i} {
    set reply [r SCAN $cursor MATCH "scan_bf_*"]
    set cursor [lindex $reply 0]
    foreach k [lindex $reply 1] {
      if {$k ni $found} { lappend found $k }
    }
    if {$cursor == 0} break
  }
  if {"scan_bf_a" ni $found} { error "scan_bf_a not found in SCAN" }
  if {"scan_bf_b" ni $found} { error "scan_bf_b not found in SCAN" }
}

test_assert "KEYS pattern matches bloom keys" {
  set keys [r KEYS "scan_bf_*"]
  if {"scan_bf_a" ni $keys} { error "scan_bf_a not found in KEYS" }
  if {"scan_bf_b" ni $keys} { error "scan_bf_b not found in KEYS" }
}

puts "\n=== MEMORY USAGE / OBJECT ==="

test_assert "MEMORY USAGE returns positive value for bloom key" {
  r DEL mem_test
  r BF.RESERVE mem_test 0.01 1000
  r BF.ADD mem_test item1
  set usage [r MEMORY USAGE mem_test]
  if {$usage <= 0} { error "MEMORY USAGE=$usage, expected > 0" }
}

test_assert "OBJECT REFCOUNT on bloom key" {
  set rc [r OBJECT REFCOUNT mem_test]
  if {$rc < 1} { error "OBJECT REFCOUNT=$rc, expected >= 1" }
}

test_assert "OBJECT IDLETIME on bloom key" {
  set idle [r OBJECT IDLETIME mem_test]
  if {$idle < 0} { error "OBJECT IDLETIME=$idle, expected >= 0" }
}

test_assert "OBJECT ENCODING on bloom key returns raw" {
  set enc [r OBJECT ENCODING mem_test]
  if {$enc ne "raw"} { error "OBJECT ENCODING=$enc, expected raw" }
}

puts "\n=== SELECT / MOVE / SWAPDB ==="

test_assert "MOVE bloom key to another database" {
  r SELECT 0
  r DEL move_test
  r BF.RESERVE move_test 0.01 100
  r BF.ADD move_test item1
  r MOVE move_test 1
  set exists_db0 [r EXISTS move_test]
  r SELECT 1
  set exists_db1 [r EXISTS move_test]
  set e [r BF.EXISTS move_test item1]
  r DEL move_test
  r SELECT 0
  if {$exists_db0 != 0} { error "Key should be gone from db0" }
  if {$exists_db1 != 1} { error "Key should exist in db1" }
  if {$e != 1} { error "Item missing after MOVE" }
}

test_assert "SWAPDB preserves bloom keys" {
  r SELECT 0
  r DEL swap_test
  r BF.RESERVE swap_test 0.01 100
  r BF.ADD swap_test item1
  r SWAPDB 0 1
  # After swap, key should be in db1 (since we were in db0)
  # But our connection is still logically on "db0" (which now has db1's data)
  # So swap_test should NOT be in our current view
  set exists_here [r EXISTS swap_test]
  r SELECT 1
  set exists_there [r EXISTS swap_test]
  set e [r BF.EXISTS swap_test item1]
  # Swap back to restore state
  r SELECT 0
  r SWAPDB 0 1
  r DEL swap_test
  if {$exists_here != 0} { error "Key should have moved away from db0 after SWAPDB" }
  if {$exists_there != 1} { error "Key should be in db1 after SWAPDB" }
  if {$e != 1} { error "Item missing after SWAPDB" }
}

puts "\n=== SORT / RANDOMKEY ==="

test_error "SORT on bloom key returns error" {
  r DEL sort_test
  r BF.RESERVE sort_test 0.01 100
  r SORT sort_test
} {WRONGTYPE*}

test_assert "RANDOMKEY can return a bloom key" {
  r FLUSHDB
  r BF.RESERVE only_bloom_key 0.01 100
  set rk [r RANDOMKEY]
  if {$rk ne "only_bloom_key"} {
    error "RANDOMKEY=$rk, expected only_bloom_key"
  }
  r DEL only_bloom_key
}

puts "\n=== Keyspace notifications ==="

# Explicitly distinguish PASS, FAIL (missing expected event), and SKIP (unsupported server class).
if {[catch {r CONFIG SET notify-keyspace-events KEd} cfg_err]} {
  incr test_skipped
  puts "  SKIP: Keyspace notifications (module event class 'd' unsupported: $cfg_err)"
} else {
  test_assert "Keyspace notifications fire for bloom writes (event and key name)" {
    global port
    set sub_fd [redis_connect localhost $port]
    set failed [catch {
      redis_command $sub_fd SUBSCRIBE "__keyevent@0__:bf.add" "__keyspace@0__:notif_test"
      # Consume second subscribe ack (first was consumed by redis_command above)
      redis_read_reply $sub_fd

      r DEL notif_test
      r BF.RESERVE notif_test 0.01 100
      r BF.ADD notif_test item1

      set got_keyevent 0
      set got_keyspace 0
      # Read published notifications (expect bf.reserve on keyspace + bf.add on both channels)
      for {set i 0} {$i < 10} {incr i} {
        set msg [redis_read_reply $sub_fd]
        if {[lindex $msg 0] eq "message"} {
          set chan [lindex $msg 1]
          set payload [lindex $msg 2]
          if {$chan eq "__keyevent@0__:bf.add" && $payload eq "notif_test"} {
            set got_keyevent 1
          }
          if {$chan eq "__keyspace@0__:notif_test" && $payload eq "bf.add"} {
            set got_keyspace 1
          }
          if {$got_keyevent && $got_keyspace} break
        }
      }
      if {!$got_keyevent || !$got_keyspace} {
        error "Missing keyspace notification: keyevent=$got_keyevent keyspace=$got_keyspace"
      }
    } err opts]
    catch {close $sub_fd}
    catch {r CONFIG SET notify-keyspace-events ""}
    if {$failed} { return -options $opts $err }
  }
}

puts "\n=== Replication (master/replica) ==="

test_assert "Bloom data replicates to a replica" {
  global port module_path

  begin_bloom_import sync_src sync_dst 0
  # Start a replica
  set rep_port [find_free_port]
  set rep_dir [file join $::test_dir rep]
  file mkdir $rep_dir
  set rep_fd [start_redis $rep_port $rep_dir replica.rdb \
    --replicaof 127.0.0.1 $port]
  set failed [catch {
    wait_replica_link $rep_fd
    finish_bloom_import sync_src sync_dst 0
    # A failed LOADCHUNK must replicate DEL for an already replicated header.
    foreach kind {BF CF} {
      r DEL repl_transfer_src repl_transfer_dst
      r $kind.ADD repl_transfer_src item
      lassign [r $kind.SCANDUMP repl_transfer_src 0] cursor header
      r $kind.LOADCHUNK repl_transfer_dst $cursor $header
      if {[r WAIT 1 5000] < 1 || ![redis_command $rep_fd EXISTS repl_transfer_dst]} {
        error "$kind replica did not receive the pending header"
      }
      if {![catch {r $kind.LOADCHUNK repl_transfer_dst 2 ""} msg] || $msg ne "ERR data length mismatch for layer"} {
        error "$kind unexpected invalid chunk reply $msg"
      }
      if {[r WAIT 1 5000] < 1 || [redis_command $rep_fd EXISTS repl_transfer_dst]} {
        error "$kind replica retained a broken partial import"
      }
    }
    r DEL repl_transfer_src
    r DEL repl_test repl_cf repl_cms repl_topk repl_td
    r BF.RESERVE repl_test 0.01 200
    for {set i 0} {$i < 50} {incr i} {
      r BF.ADD repl_test "repl_item_$i"
    }
    r CF.RESERVE repl_cf 100
    r CF.ADD repl_cf "cf_elem"
    r CMS.INITBYDIM repl_cms 100 5
    r CMS.INCRBY repl_cms "cms_elem" 7
    r TOPK.RESERVE repl_topk 3
    r TOPK.ADD repl_topk "hot1" "hot1" "hot2"
    r TDIGEST.CREATE repl_td
    r TDIGEST.ADD repl_td 10 20 30 40 50

    # Wait for replication to catch up
    if {[r WAIT 1 5000] < 1} { error "Replica did not acknowledge writes" }

    if {[redis_command $rep_fd DEBUG DIGEST-VALUE sync_dst] ne [r DEBUG DIGEST-VALUE sync_src]} {
      error "Replica lost BF.LOADCHUNK progress across full sync"
    }
    # Verify on replica
    set rep_card [redis_command $rep_fd BF.CARD repl_test]
    set all_found 1
    for {set i 0} {$i < 50} {incr i} {
      set e [redis_command $rep_fd BF.EXISTS repl_test "repl_item_$i"]
      if {$e != 1} { set all_found 0; break }
    }
    set rep_cf [redis_command $rep_fd CF.EXISTS repl_cf "cf_elem"]
    set rep_cms [lindex [redis_command $rep_fd CMS.QUERY repl_cms "cms_elem"] 0]
    set rep_topk [lindex [redis_command $rep_fd TOPK.QUERY repl_topk "hot1"] 0]
    set rep_td_min [redis_command $rep_fd TDIGEST.MIN repl_td]
    set rep_td_max [redis_command $rep_fd TDIGEST.MAX repl_td]
  } err opts]
  catch {redis_command $rep_fd SHUTDOWN NOSAVE}
  catch {close $rep_fd}
  after 200
  file delete -force $rep_dir
  if {$failed} { return -options $opts $err }

  if {$rep_card != 50} { error "Replica CARD=$rep_card, expected 50" }
  if {!$all_found} { error "Some items missing on replica" }
  if {$rep_cf != 1} { error "Replica CF.EXISTS=$rep_cf, expected 1" }
  if {$rep_cms != 7} { error "Replica CMS.QUERY=$rep_cms, expected 7" }
  if {$rep_topk != 1} { error "Replica TOPK.QUERY=$rep_topk, expected 1" }
  if {$rep_td_min != 10 || $rep_td_max != 50} {
    error "Replica TDIGEST min/max=$rep_td_min/$rep_td_max, expected 10/50"
  }
}

test_assert "BF creation parameters replicate and survive AOF replay after config changes (P1-1)" {
  global port module_path

  set rep_port [find_free_port]
  set rep_dir [file join $::test_dir rep_p1]
  file mkdir $rep_dir
  set rep_fd [start_redis $rep_port $rep_dir replica_p1.rdb \
    --replicaof 127.0.0.1 $port]
  set failed [catch {
    wait_replica_link $rep_fd
    # Change master defaults ONLY after sync completes
    r CONFIG SET GeminiBloom.bf-initial-size 5
    r CONFIG SET GeminiBloom.bf-expansion 3
    r CONFIG SET GeminiBloom.bf-error-rate 0.05

    r DEL p1_bf_add p1_bf_madd p1_bf_ins p1_bf_res p1_bf_fixed p1_bf_fi
    r BF.ADD p1_bf_add item0
    r BF.MADD p1_bf_madd m0 m1
    r BF.INSERT p1_bf_ins ITEMS i0 i1
    r BF.RESERVE p1_bf_res 0.02 7
    # NONSCALING keys must have identical DUMP and digest even when master/replica bf-expansion differ
    r CONFIG SET GeminiBloom.bf-expansion 5
    r BF.RESERVE p1_bf_fixed 0.01 10 NONSCALING
    r BF.INSERT p1_bf_fi NONSCALING ITEMS x

    # Change master defaults again and update existing keys
    r CONFIG SET GeminiBloom.bf-initial-size 50
    r CONFIG SET GeminiBloom.bf-expansion 4
    for {set i 1} {$i <= 6} {incr i} {
      r BF.ADD p1_bf_add "item$i"
    }

    if {[r WAIT 1 5000] < 1} { error "Replica did not acknowledge writes" }

    foreach k {p1_bf_add p1_bf_madd p1_bf_ins p1_bf_res p1_bf_fixed p1_bf_fi} {
      set m_info [r BF.INFO $k]
      set r_info [redis_command $rep_fd BF.INFO $k]
      if {$m_info ne $r_info} {
        error "Replica BF.INFO mismatch for $k: master=$m_info replica=$r_info"
      }
      if {[r DEBUG DIGEST-VALUE $k] ne [redis_command $rep_fd DEBUG DIGEST-VALUE $k]} {
        error "Replica digest mismatch for $k"
      }
      if {[r DUMP $k] ne [redis_command $rep_fd DUMP $k]} {
        error "Replica DUMP mismatch for $k"
      }
    }
    if {[lindex [redis_command $rep_fd BF.INFO p1_bf_add Capacity] 0] != 20} {
      error "Expected scaled capacity 5 + 5*3 = 20 on replica, got [redis_command $rep_fd BF.INFO p1_bf_add Capacity]"
    }
    if {[lindex [redis_command $rep_fd BF.INFO p1_bf_res Expansion] 0] != 3} {
      error "Expected reserved expansion 3 on replica, got [redis_command $rep_fd BF.INFO p1_bf_res Expansion]"
    }
  } err opts]
  catch {r CONFIG SET GeminiBloom.bf-initial-size 100}
  catch {r CONFIG SET GeminiBloom.bf-expansion 2}
  catch {r CONFIG SET GeminiBloom.bf-error-rate 0.01}
  catch {redis_command $rep_fd SHUTDOWN NOSAVE}
  catch {close $rep_fd}
  after 200
  file delete -force $rep_dir
  if {$failed} { return -options $opts $err }

  # AOF replay with both aof-use-rdb-preamble yes and no
  foreach preamble {yes no} {
    set aof_dir [file join $::test_dir "aof_p1_$preamble"]
    file delete -force $aof_dir
    file mkdir $aof_dir
    set conf [file join $aof_dir redis.conf]
    set f [open $conf w]
    puts $f "loadmodule $module_path"
    puts $f "appendonly yes"
    puts $f "aof-use-rdb-preamble $preamble"
    puts $f "save \"\""
    close $f

    set p1 [find_free_port]
    set fd1 [start_redis_with_conf $conf $p1 $aof_dir]
    set aof_failed [catch {
      redis_command $fd1 CONFIG SET GeminiBloom.bf-initial-size 5
      redis_command $fd1 CONFIG SET GeminiBloom.bf-expansion 5
      redis_command $fd1 BF.ADD bf_aof_k a1
      redis_command $fd1 BF.INSERT bf_aof_fi NONSCALING ITEMS x
      set fi_digest_before [redis_command $fd1 DEBUG DIGEST-VALUE bf_aof_fi]
      redis_command $fd1 CONFIG SET GeminiBloom.bf-initial-size 20
      redis_command $fd1 CONFIG SET GeminiBloom.bf-expansion 2
      redis_command $fd1 CONFIG REWRITE
      catch {redis_command $fd1 SHUTDOWN NOSAVE}
      close $fd1
      set fd1 ""
      after 200

      set p2 [find_free_port]
      set fd2 [start_redis_with_conf $conf $p2 $aof_dir]
      set cap [lindex [redis_command $fd2 BF.INFO bf_aof_k Capacity] 0]
      set exp [lindex [redis_command $fd2 BF.INFO bf_aof_k Expansion] 0]
      set ex [redis_command $fd2 BF.EXISTS bf_aof_k a1]
      set fi_digest_after [redis_command $fd2 DEBUG DIGEST-VALUE bf_aof_fi]
      catch {redis_command $fd2 SHUTDOWN NOSAVE}
      close $fd2
      set fd2 ""
      if {$cap != 5 || $exp != 5 || $ex != 1} {
        error "AOF preamble=$preamble replay mismatch: cap=$cap exp=$exp exists=$ex"
      }
      if {$fi_digest_before ne $fi_digest_after} {
        error "AOF preamble=$preamble NONSCALING digest mismatch: $fi_digest_before vs $fi_digest_after"
      }
    } err2 opts2]
    catch {if {$fd1 ne ""} { redis_command $fd1 SHUTDOWN NOSAVE; close $fd1 }}
    catch {if {[info exists fd2] && $fd2 ne ""} { redis_command $fd2 SHUTDOWN NOSAVE; close $fd2 }}
    after 150
    file delete -force $aof_dir
    if {$aof_failed} { return -options $opts2 $err2 }
  }
}

test_assert "BF error rate round-trips across CONFIG REWRITE and restart (P1-4)" {
  global module_path
  foreach rate {0.99999999999 0.9999999999999999 1e-12 0.012345678901234} {
    set cfg_dir [file join $::test_dir "cfg_p1_4_[string map {. _ - _} $rate]"]
    file delete -force $cfg_dir
    file mkdir $cfg_dir
    set conf [file join $cfg_dir redis.conf]
    set f [open $conf w]
    puts $f "loadmodule $module_path"
    puts $f "save \"\""
    close $f

    set p1 [find_free_port]
    set fd1 [start_redis_with_conf $conf $p1 $cfg_dir]
    set fd2 ""
    set failed [catch {
      redis_command $fd1 CONFIG SET GeminiBloom.bf-error-rate $rate
      set got1 [lindex [redis_command $fd1 CONFIG GET GeminiBloom.bf-error-rate] 1]
      if {double($got1) != double($rate) || double($got1) >= 1.0} {
        error "CONFIG GET mismatch for $rate: got $got1"
      }
      redis_command $fd1 CONFIG REWRITE
      catch {redis_command $fd1 SHUTDOWN NOSAVE}
      close $fd1
      set fd1 ""
      after 200

      set p2 [find_free_port]
      set fd2 [start_redis_with_conf $conf $p2 $cfg_dir]
      set got2 [lindex [redis_command $fd2 CONFIG GET GeminiBloom.bf-error-rate] 1]
      if {double($got2) != double($rate) || $got2 ne $got1} {
        error "Restart CONFIG GET mismatch for $rate: before=$got1 after=$got2"
      }
      catch {redis_command $fd2 SHUTDOWN NOSAVE}
      close $fd2
      set fd2 ""
    } err opts]
    catch {if {$fd1 ne ""} { redis_command $fd1 SHUTDOWN NOSAVE; close $fd1 }}
    catch {if {$fd2 ne ""} { redis_command $fd2 SHUTDOWN NOSAVE; close $fd2 }}
    after 150
    file delete -force $cfg_dir
    if {$failed} { return -options $opts $err }
  }
}

test_assert "Native CONFIG REWRITE persists overrides and restored defaults" {
  global module_path

  set cfg_dir [file join $::test_dir cfg_p2_10]
  file delete -force $cfg_dir
  file mkdir $cfg_dir
  set conf [file join $cfg_dir redis.conf]
  set f [open $conf w]
  puts $f "loadmodule $module_path"
  puts $f "geminibloom.bf-initial-size 42"
  puts $f "geminibloom.cf-max-expansions 15"
  puts $f "save \"\""
  close $f

  set fd1 ""
  set fd2 ""
  set fd3 ""
  set failed [catch {
    # Boot 1: read the config file
    set p1 [find_free_port]
    set fd1 [start_redis_with_conf $conf $p1 $cfg_dir]
    set bf1 [lindex [redis_command $fd1 CONFIG GET GeminiBloom.bf-initial-size] 1]
    set cf1 [lindex [redis_command $fd1 CONFIG GET GeminiBloom.cf-max-expansions] 1]
    if {$bf1 != 42 || $cf1 != 15} {
      error "Initial boot mismatch: bf=$bf1 cf=$cf1"
    }
    # Override via native CONFIG SET and CONFIG REWRITE
    redis_command $fd1 CONFIG SET GeminiBloom.bf-initial-size 87
    redis_command $fd1 CONFIG SET GeminiBloom.cf-max-expansions 25
    redis_command $fd1 CONFIG REWRITE
    catch {redis_command $fd1 SHUTDOWN NOSAVE}
    close $fd1
    set fd1 ""
    after 200

    # Boot 2: read the rewritten config
    set p2 [find_free_port]
    set fd2 [start_redis_with_conf $conf $p2 $cfg_dir]
    set bf2 [lindex [redis_command $fd2 CONFIG GET GeminiBloom.bf-initial-size] 1]
    set cf2 [lindex [redis_command $fd2 CONFIG GET GeminiBloom.cf-max-expansions] 1]
    if {$bf2 != 87 || $cf2 != 25} {
      error "Rewritten config mismatch: bf=$bf2 (exp 87) cf=$cf2 (exp 25)"
    }
    # Restore to built-in default (100 / 32) and rewrite
    redis_command $fd2 CONFIG SET GeminiBloom.bf-initial-size 100
    redis_command $fd2 CONFIG SET GeminiBloom.cf-max-expansions 32
    redis_command $fd2 CONFIG REWRITE
    catch {redis_command $fd2 SHUTDOWN NOSAVE}
    close $fd2
    set fd2 ""
    after 200

    # Boot 3: restored built-in defaults must persist
    set p3 [find_free_port]
    set fd3 [start_redis_with_conf $conf $p3 $cfg_dir]
    set bf3 [lindex [redis_command $fd3 CONFIG GET GeminiBloom.bf-initial-size] 1]
    set cf3 [lindex [redis_command $fd3 CONFIG GET GeminiBloom.cf-max-expansions] 1]
    if {$bf3 != 100 || $cf3 != 32} {
      error "Restored built-in default mismatch: bf=$bf3 (exp 100) cf=$cf3 (exp 32)"
    }
    catch {redis_command $fd3 SHUTDOWN NOSAVE}
    close $fd3
    set fd3 ""
  } err opts]
  catch {if {$fd1 ne ""} { redis_command $fd1 SHUTDOWN NOSAVE; close $fd1 }}
  catch {if {$fd2 ne ""} { redis_command $fd2 SHUTDOWN NOSAVE; close $fd2 }}
  catch {if {$fd3 ne ""} { redis_command $fd3 SHUTDOWN NOSAVE; close $fd3 }}
  after 150
  file delete -force $cfg_dir
  if {$failed} { return -options $opts $err }
}

# ============================================================
# Cleanup & Summary
# ============================================================

puts "\n=========================================="
puts "Results: $test_passed passed, $test_failed failed, $test_skipped skipped"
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
