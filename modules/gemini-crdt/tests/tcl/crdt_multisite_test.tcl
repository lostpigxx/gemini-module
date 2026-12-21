#!/usr/bin/env tclsh
#
# Multi-site integration tests for the gemini_crdt module (Redis 7.2 and Valkey 9).
# Usage: tclsh crdt_multisite_test.tcl [path/to/gemini_crdt.so]
#
# Three independent servers act as sites dc1, dc2 and dc3; a fourth server starts without a
# site-id. CRDT_TCL_SEED overrides the random seed of the partitioned workload.

source [file join [file dirname [info script]] crdt_helpers.tcl]

set mod_path [file normalize [expr {$argc > 0 ? [lindex $argv 0] : "./build/gemini_crdt.so"}]]
set bin [find_redis_bin]
set seed 20261211
if {[info exists ::env(CRDT_TCL_SEED)] && $::env(CRDT_TCL_SEED) ne ""} { set seed $::env(CRDT_TCL_SEED) }
expr {srand($seed)}

foreach n {A B C D} {
  set port($n) [find_free_port]
  set dir($n) [make_tmpdir multi_$n]
}
set args(A) {--GeminiCRDT.site-id dc1}
set args(B) {--GeminiCRDT.site-id dc2}
set args(C) {--GeminiCRDT.site-id dc3}
set args(D) {}
foreach n {A B C D} { set pid($n) 0 }

proc up {n} {
  global bin mod_path port dir args pid
  set pid($n) [start_server $bin $mod_path $port($n) $dir($n) $args($n)]
  return [redis_connect 127.0.0.1 $port($n)]
}

proc down {n {how NOSAVE}} {
  global port pid
  stop_server $pid($n) $port($n) $how
  set pid($n) 0
}

proc rand_int {n} { return [expr {int(rand() * $n)}] }

proc converged {fds keys msg} {
  set first [lindex $fds 0]
  foreach k $keys {
    set d [state_digest $first $k]
    foreach f [lrange $fds 1 end] {
      assert_eq [state_digest $f $k] $d "$msg: state_digest of $k"
    }
  }
}

if {[catch {
  set a [up A]
  set b [up B]
  set c [up C]
  set sites [list $a $b $c]

  # -------------------------------------------------------------------------
  puts "-- random operations under random partitions (seed $seed)"
  set keys {k:c k:s k:l k:m k:h}
  set counter_sum 0
  set members {m0 m1 m2 m3 m4 m5}
  set groups [list $sites]
  for {set step 0} {$step < 400} {incr step} {
    set roll [rand_int 100]
    if {$roll < 55} {
      set f [lindex $sites [rand_int 3]]
      set m [lindex $members [rand_int 6]]
      switch [rand_int 9] {
        0 { set d [expr {[rand_int 21] - 10}]; rc $f CRDT.COUNTER.INCRBY k:c $d; incr counter_sum $d }
        1 { rc $f CRDT.SET.ADD k:s $m }
        2 { rc $f CRDT.SET.REM k:s $m }
        3 { rc $f CRDT.LWW.SET k:l "v$step" }
        4 { rc $f CRDT.MVREG.SET k:m "v$step" }
        5 { rc $f CRDT.MAP.SET k:h $m "v$step" }
        6 { rc $f CRDT.MAP.DEL k:h $m }
        7 { rc $f CRDT.MAP.INCRBY k:h "n$m" [expr {[rand_int 9] - 4}] }
        8 { if {[rand_int 4] == 0} { rc $f CRDT.CLEAR k:s } else { rc $f CRDT.SET.ADD k:s $m } }
      }
    } elseif {$roll < 92} {
      # Sync one key between two sites of the same partition group.
      set g [lindex $groups [rand_int [llength $groups]]]
      if {[llength $g] >= 2} {
        set i [rand_int [llength $g]]
        set j [rand_int [llength $g]]
        if {$i != $j} { sync_key [lindex $g $i] [lindex $g $j] [lindex $keys [rand_int 5]] }
      }
    } elseif {$roll < 96} {
      # New partition: one site is cut off.
      set cut [rand_int 3]
      set rest {}
      foreach f $sites { if {$f ne [lindex $sites $cut]} { lappend rest $f } }
      set groups [list $rest [list [lindex $sites $cut]]]
    } else {
      set groups [list $sites]
    }
  }
  sync_all $sites $keys 3
  converged $sites $keys "random workload"
  foreach f $sites {
    assert_eq [rc $f CRDT.COUNTER.GET k:c] $counter_sum "counter equals the sum of all increments"
    assert_eq [rc $f CRDT.SET.MEMBERS k:s] [rc $a CRDT.SET.MEMBERS k:s] "set reads agree"
    assert_eq [rc $f CRDT.LWW.GET k:l] [rc $a CRDT.LWW.GET k:l] "LWW reads agree"
    assert_eq [rc $f CRDT.MVREG.GET k:m] [rc $a CRDT.MVREG.GET k:m] "MV reads agree"
    assert_eq [rc $f CRDT.MAP.GETALL k:h] [rc $a CRDT.MAP.GETALL k:h] "map reads agree"
    foreach k $keys {
      assert_eq [crdt_info $f $k tombstones] 0 "tombstones of $k are collected after full synchronization"
    }
    assert_eq [info_field $f GeminiCRDT GeminiCRDT_dot_conflicts] 0 "no dot conflicts"
  }

  # -------------------------------------------------------------------------
  puts "-- concurrent register writes"
  rc $a CRDT.MVREG.SET reg x
  rc $b CRDT.MVREG.SET reg y
  rc $a CRDT.LWW.SET lww x
  after 2
  rc $b CRDT.LWW.SET lww y
  sync_all $sites {reg lww} 2
  foreach f $sites {
    assert_eq [rc $f CRDT.MVREG.GET reg] {x y} "concurrent MV writes are both kept in dot order"
    assert_eq [rc $f CRDT.LWW.GET lww] y "the later concurrent LWW write wins"
  }
  rc $c CRDT.MVREG.SET reg z
  sync_all $sites {reg} 2
  foreach f $sites { assert_eq [rc $f CRDT.MVREG.GET reg] {z} "a write that observed both values supersedes them" }

  # -------------------------------------------------------------------------
  puts "-- add-wins and long offline site"
  rc $a CRDT.SET.ADD aw x
  sync_all $sites {aw} 2
  rc $a CRDT.SET.REM aw x
  rc $b CRDT.SET.ADD aw x
  sync_all $sites {aw} 2
  foreach f $sites { assert_eq [rc $f CRDT.SET.MEMBERS aw] {x} "concurrent add wins over remove" }
  rc $a CRDT.SET.ADD off a b c d
  sync_all $sites {off} 2
  # dc3 goes offline; dc1 and dc2 keep removing. dc3's progress is still in their peers table, so
  # nothing dc3 has not seen can be collected automatically; an operator floor forces it.
  rc $a CRDT.SET.REM off a
  rc $b CRDT.SET.REM off b
  rc $a CRDT.SET.ADD off e
  sync_all [list $a $b] {off} 2
  assert_true {[crdt_info $a off tombstones] > 0} "tombstones wait for the offline site"
  set floor [rc $b CRDT.CONTEXT off]
  assert_true {[rc $a CRDT.GC off FLOOR $floor] > 0} "operator floor collects without the offline site"
  rc $b CRDT.GC off FLOOR $floor
  set full_before [info_field $a GeminiCRDT GeminiCRDT_full_deltas_served]
  assert_eq [sync_key $a $c off] 1 "offline site catches up"
  assert_eq [info_field $a GeminiCRDT GeminiCRDT_full_deltas_served] [expr {$full_before + 1}] \
    "offline site below the floor receives a full delta"
  sync_all $sites {off} 2
  foreach f $sites {
    assert_eq [rc $f CRDT.SET.MEMBERS off] {c d e} "collected removes stay removed everywhere"
    assert_eq [crdt_info $f off tombstones] 0 "no tombstones after everyone synchronized"
  }
  converged $sites {off aw reg lww} "after offline catch-up"

  # -------------------------------------------------------------------------
  puts "-- local DEL and re-creation"
  rc $a CRDT.SET.ADD del a b
  sync_all $sites {del} 2
  set old_ctx_a [rc $a CRDT.CONTEXT del]
  rc $b CRDT.SET.ADD del c
  set cached [rc $b CRDT.DELTA del CONTEXT $old_ctx_a]
  rc $a DEL del
  rc $a CRDT.SET.ADD del n
  assert_err {rc $a CRDT.MERGE del $cached} "CRDTSTALE*" "cached delta for the deleted key is rejected"
  assert_eq [rc $a CRDT.SET.MEMBERS del] {n} "rejected delta leaves the re-created key unchanged"
  assert_eq [crdt_info $a del writers] 1 "re-created key starts with a new writer"
  sync_all $sites {del} 2
  foreach f $sites {
    assert_eq [rc $f CRDT.SET.MEMBERS del] {a b c n} "re-created key merges with the content of the other sites"
  }
  converged $sites {del} "after DEL and re-creation"

  # -------------------------------------------------------------------------
  puts "-- restart with an unflushed AOF tail"
  close $a
  down A
  set args(A) {--GeminiCRDT.site-id dc1 --appendonly yes --appendfsync no --aof-use-rdb-preamble yes}
  set a [up A]
  rc $a CRDT.COUNTER.INCRBY tail 100
  rc $a CRDT.SET.ADD tails base
  set incr [lindex [glob -directory [file join $dir(A) appendonlydir] *.incr.aof] 0]
  set keep [file size $incr]
  rc $a CRDT.COUNTER.INCRBY tail 7
  rc $a CRDT.SET.ADD tails lost
  # The tail reached dc2 before the process died.
  sync_key $a $b tail
  sync_key $a $b tails
  close $a
  # The process stops, then the tail is cut from the file as if the operating system had not
  # written it back before a crash.
  down A
  set fh [open $incr r+]
  chan truncate $fh $keep
  close $fh
  set a [up A]
  set sites [list $a $b $c]
  assert_eq [rc $a CRDT.COUNTER.GET tail] 100 "restart lost the unflushed tail locally"
  assert_eq [rc $a CRDT.SET.MEMBERS tails] {base} "restart lost the unflushed set add"
  assert_eq [rc $a CRDT.COUNTER.INCRBY tail 1] 101 "writes continue after the restart"
  rc $a CRDT.SET.ADD tails after
  sync_all $sites {tail tails} 2
  foreach f $sites {
    assert_eq [rc $f CRDT.COUNTER.GET tail] 108 "the lost increment comes back from dc2"
    assert_eq [rc $f CRDT.SET.MEMBERS tails] {after base lost} "the lost add comes back from dc2"
    assert_eq [info_field $f GeminiCRDT GeminiCRDT_dot_conflicts] 0 "no dot conflicts after the restart"
  }
  assert_eq [crdt_info $a tail writers] 2 "the restarted site writes with a new writer"

  # -------------------------------------------------------------------------
  puts "-- read-only site without site-id"
  set d [up D]
  rc $a CRDT.SET.ADD ro a b c d e f
  sync_all $sites {ro} 2
  sync_key $a $d ro
  set full_rounds 0
  foreach m {a b c} {
    rc $b CRDT.SET.REM ro $m
    sync_all $sites {ro} 2
    set before [info_field $a GeminiCRDT GeminiCRDT_full_deltas_served]
    sync_key $a $d ro
    if {[info_field $a GeminiCRDT GeminiCRDT_full_deltas_served] > $before} { incr full_rounds }
    sync_key $d $a ro
  }
  assert_eq $full_rounds 3 "a site without site-id falls below the floor every round"
  assert_eq [rc $d CRDT.SET.MEMBERS ro] {d e f} "the read-only site still converges"
  close $d
  down D
  set args(D) {--GeminiCRDT.site-id dc4}
  set d [up D]
  sync_key $a $d ro
  sync_key $d $a ro
  sync_all $sites {ro} 2
  set full_rounds 0
  foreach m {d e} {
    rc $b CRDT.SET.REM ro $m
    sync_all $sites {ro} 2
    set before [info_field $a GeminiCRDT GeminiCRDT_full_deltas_served]
    sync_key $a $d ro
    if {[info_field $a GeminiCRDT GeminiCRDT_full_deltas_served] > $before} { incr full_rounds }
    sync_key $d $a ro
    sync_all $sites {ro} 1
  }
  assert_eq $full_rounds 0 "with a site-id the read-only site joins the members and gets normal deltas"
  assert_eq [rc $d CRDT.SET.MEMBERS ro] {f} "read-only site converges"
  assert_eq [crdt_info $a ro sites] 4 "dc1 knows the progress of dc1 to dc4"
  close $d

  # -------------------------------------------------------------------------
  puts "-- V2 two-phase generation folding and auto-compaction across 3 sites"
  rc $a CONFIG SET GeminiCRDT.writer-compact-threshold 4
  rc $a CRDT.COUNTER.INCRBY v2c 10
  rc $b CRDT.COUNTER.INCRBY v2c 20
  rc $c CRDT.COUNTER.INCRBY v2c -5
  rc $a CRDT.MAP.INCRBY v2m dead 9
  rc $b CRDT.MAP.INCRBY v2m live 11
  sync_all $sites {v2c v2m} 2
  rc $c CRDT.MAP.DEL v2m dead
  # Simulate multiple restarts via DUMP/DEL/RESTORE on dc1 so gen=0 crosses threshold=4.
  for {set i 0} {$i < 3} {incr i} {
    set dmp [rc $a DUMP v2c]
    rc $a DEL v2c
    rc $a RESTORE v2c 0 $dmp
    rc $a CRDT.COUNTER.INCRBY v2c 1
  }
  assert_true {[crdt_info $a v2c writers] >= 5} "accumulated >= 5 writers before auto-compact"
  # Several sync rounds allow AutoCompact on dc1 to drive write_gen 0->1->2 and fold 0->1,
  # then propagate the FULL delta to dc2 and dc3.
  sync_all $sites {v2c v2m} 5
  foreach f $sites {
    assert_eq [rc $f CRDT.COUNTER.GET v2c] 28 "counter sum exact after auto-compaction"
    assert_true {[crdt_info $f v2c folded_gen] >= 1} "folded_gen advanced on all sites"
    assert_true {[crdt_info $f v2c writers] <= 2} "gen-0 counter writers reclaimed on all sites"
  }
  converged $sites {v2c} "after auto-compaction"
  # Verify DEL + recreate after fold remembers write_gen so new writes are never dropped.
  rc $b DEL v2c
  rc $b CRDT.COUNTER.INCRBY v2c 7
  sync_all $sites {v2c} 2
  foreach f $sites {
    assert_eq [rc $f CRDT.COUNTER.GET v2c] 35 "DEL+recreate after fold preserves new write"
  }
  # Manual two-phase compaction on map reclaims deleted counter field too.
  rc $a CRDT.COMPACT v2m
  sync_all $sites {v2m} 2
  rc $a CRDT.COMPACT v2m
  sync_all $sites {v2m} 2
  rc $a CRDT.COMPACT v2m
  sync_all $sites {v2m} 2
  foreach f $sites {
    assert_true {[crdt_info $f v2m folded_gen] >= 1} "map folded_gen >= 1"
    assert_eq [crdt_info $f v2m writers] 0 "map retired writers reclaimed"
    assert_eq [rc $f CRDT.MAP.GETALL v2m] {live 11} "map visible fields after fold"
  }
  converged $sites {v2c v2m} "after V2 multi-site compaction"
  rc $a CONFIG SET GeminiCRDT.writer-compact-threshold 256
  foreach f $sites { close $f }
} err]} {
  puts "FATAL ERROR: $err"
  puts $::errorInfo
  incr ::failed
}

foreach n {A B C D} {
  if {$pid($n) != 0} { down $n }
  file delete -force $dir($n)
}
finish_tests "gemini_crdt multi-site Tcl tests"
