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
  down D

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

  # -------------------------------------------------------------------------
  puts "-- V2 PR #118 regressions (DEL+SAVE+restart, DEL+COMPACT, stale CLEAR, client ADVANCE/FOLD)"
  set ab [list $a $b]
  proc fold_ab {a b key} {
    rc $a CRDT.COMPACT $key
    sync_all [list $a $b] [list $key] 2
    rc $a CRDT.COMPACT $key
    sync_all [list $a $b] [list $key] 2
    rc $a CRDT.COMPACT $key
    sync_all [list $a $b] [list $key] 2
  }

  # Scenario 1 (P1-A): folded to 10 (2,1), A runs DEL + SAVE + restart from RDB, then +7 -> both 17.
  rc $a CRDT.COUNTER.INCRBY s1c 10
  rc $a CRDT.MAP.INCRBY s1m f 10
  sync_all $ab {s1c s1m} 2
  fold_ab $a $b s1c
  fold_ab $a $b s1m
  assert_eq [crdt_info $a s1c folded_gen] 1 "s1c folded to 1"
  assert_eq [crdt_info $a s1m folded_gen] 1 "s1m folded to 1"
  rc $a DEL s1c s1m
  assert_eq [rc $a SAVE] OK "s1 SAVE after DEL persists AUX generation bounds"
  close $a
  down A
  set args(A) {--GeminiCRDT.site-id dc1}
  set a [up A]
  set ab [list $a $b]
  set sites [list $a $b $c]
  assert_eq [rc $a CRDT.COUNTER.INCRBY s1c 7] 7 "s1c recreated after DEL+SAVE+restart"
  assert_eq [rc $a CRDT.MAP.INCRBY s1m f 7] 7 "s1m recreated after DEL+SAVE+restart"
  assert_true {[crdt_info $a s1c write_gen] >= 2} "s1c restored write_gen >= 2 from RDB AUX"
  assert_true {[crdt_info $a s1m write_gen] >= 2} "s1m restored write_gen >= 2 from RDB AUX"
  sync_all $ab {s1c s1m} 3
  foreach f $ab {
    assert_eq [rc $f CRDT.COUNTER.GET s1c] 17 "Scenario 1 counter = 17 after DEL+SAVE+restart"
    assert_eq [rc $f CRDT.MAP.GET s1m f] 17 "Scenario 1 map counter = 17 after DEL+SAVE+restart"
  }
  converged $ab {s1c s1m} "Scenario 1"

  # Scenario 2 (P1-B): folded to 10 (2,1), A runs DEL + (+7) -> (2,0) peers=0 -> ordinary COMPACT must NOT overwrite B!
  rc $a CRDT.COUNTER.INCRBY s2c 10
  rc $a CRDT.MAP.INCRBY s2m f 10
  sync_all $ab {s2c s2m} 2
  fold_ab $a $b s2c
  fold_ab $a $b s2m
  rc $a DEL s2c s2m
  assert_eq [rc $a CRDT.COUNTER.INCRBY s2c 7] 7 "s2c recreated with +7"
  assert_eq [rc $a CRDT.MAP.INCRBY s2m f 7] 7 "s2m recreated with +7"
  set r2c [rc $a CRDT.COMPACT s2c]
  set r2m [rc $a CRDT.COMPACT s2m]
  assert_eq [kv_get $r2c folded_gen] 0 "Scenario 2 ordinary COMPACT blocked before baseline recovery (counter)"
  assert_eq [kv_get $r2m folded_gen] 0 "Scenario 2 ordinary COMPACT blocked before baseline recovery (map)"
  sync_all $ab {s2c s2m} 3
  foreach f $ab {
    assert_eq [rc $f CRDT.COUNTER.GET s2c] 17 "Scenario 2 counter = 17"
    assert_eq [rc $f CRDT.MAP.GET s2m f] 17 "Scenario 2 map counter = 17"
  }
  converged $ab {s2c s2m} "Scenario 2"

  # Scenario 3 (P1-C): 3 + 7 folded to 10 (2,1); B deletes, receives stale delta (3) -> rejected with CRDTSTALE,
  # both directions sync cleanly to 10 (never drops 7!), for both COUNTER and MAP counter field.
  rc $a CRDT.COUNTER.INCRBY s3c 3
  set stale_s3c [rc $a CRDT.DELTA s3c]
  rc $a CRDT.MAP.INCRBY s3m f 3
  set stale_s3m [rc $a CRDT.DELTA s3m]
  rc $b CRDT.COUNTER.INCRBY s3c 7
  rc $b CRDT.MAP.INCRBY s3m f 7
  sync_all $ab {s3c s3m} 2
  fold_ab $a $b s3c
  fold_ab $a $b s3m
  assert_eq [rc $a CRDT.COUNTER.GET s3c] 10 "s3c folded to 10"
  assert_eq [rc $a CRDT.MAP.GET s3m f] 10 "s3m folded to 10"
  rc $b DEL s3c s3m
  assert_err {rc $b CRDT.MERGE s3c $stale_s3c} "CRDTSTALE*" "Scenario 3 stale pre-fold counter delta rejected after DEL"
  assert_err {rc $b CRDT.MERGE s3m $stale_s3m} "CRDTSTALE*" "Scenario 3 stale pre-fold map delta rejected after DEL"
  # Sync B->A first (reverse direction) then A->B, verify both stay 10.
  sync_key $b $a s3c
  sync_key $a $b s3c
  sync_key $b $a s3m
  sync_key $a $b s3m
  foreach f $ab {
    assert_eq [rc $f CRDT.COUNTER.GET s3c] 10 "Scenario 3 counter preserves 10 (no over-clear)"
    assert_eq [rc $f CRDT.MAP.GET s3m f] 10 "Scenario 3 map counter preserves 10 (no over-clear)"
  }
  converged $ab {s3c s3m} "Scenario 3"

  # Scenario 4 (P1-D): synced at 10 (0,0), B adds 7 unsynced; A cannot skip stability with client ADVANCE 2 / FOLD 1.
  rc $a CRDT.COUNTER.INCRBY s4c 10
  rc $a CRDT.MAP.INCRBY s4m f 10
  sync_all $ab {s4c s4m} 2
  rc $b CRDT.COUNTER.INCRBY s4c 7
  rc $b CRDT.MAP.INCRBY s4m f 7
  assert_err {rc $a CRDT.COMPACT s4c ADVANCE 2} "ERR CRDT generation is not stable*" "Scenario 4 ADVANCE 2 rejected"
  assert_err {rc $a CRDT.COMPACT s4c FOLD 1} "ERR CRDT fold generation requires*" "Scenario 4 FOLD 1 rejected"
  assert_eq [kv_get [rc $a CRDT.COMPACT s4c ADVANCE 1] write_gen] 1 "Scenario 4 ADVANCE 1 allowed (Phase 1a)"
  assert_err {rc $a CRDT.COMPACT s4c ADVANCE 2} "ERR CRDT generation is not stable*" "Scenario 4 ADVANCE 2 still blocked before B syncs"
  assert_err {rc $a CRDT.COMPACT s4m ADVANCE 2} "ERR CRDT generation is not stable*" "Scenario 4 map ADVANCE 2 rejected"
  sync_all $ab {s4c s4m} 3
  foreach f $ab {
    assert_eq [rc $f CRDT.COUNTER.GET s4c] 17 "Scenario 4 counter = 17"
    assert_eq [rc $f CRDT.MAP.GET s4m f] 17 "Scenario 4 map counter = 17"
  }
  converged $ab {s4c s4m} "Scenario 4"

  # Scenario 5 (PR #118 rev2 P1-2a): synced at (0,0) peers=2; A deletes, +7, COMPACT/ADVANCE/FOLD must block!
  rc $a CRDT.COUNTER.INCRBY s5c 10
  rc $a CRDT.MAP.INCRBY s5m f 10
  sync_all $ab {s5c s5m} 2
  assert_eq [crdt_info $a s5c folded_gen] 0 "s5c unfolded"
  assert_eq [crdt_info $a s5c write_gen] 0 "s5c gen 0"
  rc $a DEL s5c s5m
  rc $a CRDT.COUNTER.INCRBY s5c 7
  rc $a CRDT.MAP.INCRBY s5m f 7
  assert_eq [kv_get [rc $a CRDT.COMPACT s5c] folded_gen] 0 "Scenario 5a ordinary COMPACT blocked at gen 0"
  assert_eq [kv_get [rc $a CRDT.COMPACT s5m] folded_gen] 0 "Scenario 5a map COMPACT blocked at gen 0"
  assert_err {rc $a CRDT.COMPACT s5c ADVANCE 1} "CRDTSTALE*" "Scenario 5a explicit ADVANCE blocked before peer recovery"
  sync_all $ab {s5c s5m} 3
  foreach f $ab {
    assert_eq [rc $f CRDT.COUNTER.GET s5c] 17 "Scenario 5a counter = 17"
    assert_eq [rc $f CRDT.MAP.GET s5m f] 17 "Scenario 5a map counter = 17"
  }
  converged $ab {s5c s5m} "Scenario 5a"

  # Scenario 5b (PR #118 rev2 P1-2b): 3 sites at (1,0) peers=3; A & B delete, add 3 & 4, sync only A<->B,
  # compaction must stay blocked until missing peer C reconnects!
  rc $a CRDT.COUNTER.INCRBY s5b 10
  sync_all $sites {s5b} 2
  rc $a CRDT.COMPACT s5b ADVANCE 1
  sync_all $sites {s5b} 2
  assert_eq [crdt_info $a s5b write_gen] 1 "s5b at write_gen=1"
  rc $a DEL s5b
  rc $b DEL s5b
  rc $a CRDT.COUNTER.INCRBY s5b 3
  rc $b CRDT.COUNTER.INCRBY s5b 4
  sync_all $ab {s5b} 2
  assert_eq [kv_get [rc $a CRDT.COMPACT s5b] folded_gen] 0 "Scenario 5b COMPACT blocked while dc3 missing"
  assert_err {rc $a CRDT.COMPACT s5b ADVANCE 2} "CRDTSTALE*" "Scenario 5b explicit ADVANCE blocked while dc3 missing"
  sync_all $sites {s5b} 3
  foreach f $sites {
    assert_eq [rc $f CRDT.COUNTER.GET s5b] 17 "Scenario 5b 3-site counter = 17 after dc3 reconnects"
  }
  converged $sites {s5b} "Scenario 5b"

  # Scenario 6 (PR #118 rev2 P1-3): old folded snapshot RESTORE + CLEAR / MAP.DEL / MAP.SET must return CRDTSTALE.
  rc $a CRDT.COUNTER.INCRBY s6c 3
  rc $a CRDT.MAP.INCRBY s6m f 3
  sync_all $ab {s6c s6m} 2
  fold_ab $a $b s6c
  fold_ab $a $b s6m
  set dump_s6c [rc $b DUMP s6c]
  set dump_s6m [rc $b DUMP s6m]
  rc $a CRDT.COUNTER.INCRBY s6c 7
  rc $a CRDT.MAP.INCRBY s6m f 7
  sync_all $ab {s6c s6m} 2
  fold_ab $a $b s6c
  fold_ab $a $b s6m
  assert_eq [rc $a CRDT.COUNTER.GET s6c] 10 "s6c folded to 10 at (4,3)"
  assert_eq [crdt_info $a s6c folded_gen] 3 "s6c folded_gen=3"
  rc $b DEL s6c s6m
  rc $b RESTORE s6c 0 $dump_s6c
  rc $b RESTORE s6m 0 $dump_s6m
  assert_eq [rc $b CRDT.COUNTER.GET s6c] 3 "restored old folded snapshot reads 3"
  assert_err {rc $b CRDT.CLEAR s6c} "CRDTSTALE*" "Scenario 6 CLEAR on restored old folded counter rejected"
  assert_err {rc $b CRDT.CLEAR s6m} "CRDTSTALE*" "Scenario 6 CLEAR on restored old folded map rejected"
  assert_err {rc $b CRDT.MAP.DEL s6m f} "CRDTSTALE*" "Scenario 6 MAP.DEL on restored old folded map rejected"
  assert_err {rc $b CRDT.MAP.SET s6m f x} "CRDTSTALE*" "Scenario 6 MAP.SET on restored old folded map rejected"
  # Sync starting B -> A first, then A -> B; both recover 10!
  sync_key $b $a s6c
  sync_key $a $b s6c
  sync_key $b $a s6m
  sync_key $a $b s6m
  foreach f $ab {
    assert_eq [rc $f CRDT.COUNTER.GET s6c] 10 "Scenario 6 counter stays 10"
    assert_eq [rc $f CRDT.MAP.GET s6m f] 10 "Scenario 6 map counter stays 10"
  }
  converged $ab {s6c s6m} "Scenario 6"

  # Scenario 7: >4096 unrelated single-site FIFO deletions never evict a multi-site key's per-key
  # pending_recovery_ entry, while brand-new unrelated keys from B still sync cleanly (even across SAVE + restart).
  rc $a CRDT.COUNTER.INCRBY s7k 10
  sync_all $ab {s7k} 2
  fold_ab $a $b s7k
  rc $a DEL s7k
  # Create, fold, and delete 4100 unrelated single-site keys on A to overflow the 4096 single-site FIFO.
  for {set i 0} {$i < 4100} {incr i} {
    set tk "s7ev:$i"
    rc $a CRDT.COUNTER.INCRBY $tk 1
    rc $a CRDT.COMPACT $tk
    rc $a DEL $tk
  }
  # 1. Multi-site key s7k retains its non-evictable per-key recovery record (write_gen >= 2) -> converges to 17.
  assert_eq [rc $a CRDT.COUNTER.INCRBY s7k 7] 7 "s7k recreated after 4100 single-site deletions"
  assert_true {[crdt_info $a s7k write_gen] >= 2} "s7k retained per-key pending_recovery write_gen >= 2"
  sync_all $ab {s7k} 3
  foreach f $ab {
    assert_eq [rc $f CRDT.COUNTER.GET s7k] 17 "Scenario 7 retained multi-site key = 17"
  }
  # 2. Brand-new unrelated key on B syncs cleanly to A on first MERGE (no false CRDTSTALE!).
  rc $b CRDT.COUNTER.INCRBY s7new1 5
  set d_new1 [rc $b CRDT.DELTA s7new1]
  assert_eq [kv_get [rc $a CRDT.MERGE s7new1 $d_new1] changed] 1 "Scenario 7 brand-new key accepted on first MERGE"
  assert_eq [rc $a CRDT.COUNTER.GET s7new1] 5 "Scenario 7 brand-new key value = 5"
  # 3. Same after SAVE + restart on A!
  assert_eq [rc $a SAVE] OK "Scenario 7 SAVE"
  close $a
  down A
  set a [up A]
  set ab [list $a $b]
  set sites [list $a $b $c]
  rc $b CRDT.COUNTER.INCRBY s7new2 9
  set d_new2 [rc $b CRDT.DELTA s7new2]
  assert_eq [kv_get [rc $a CRDT.MERGE s7new2 $d_new2] changed] 1 "Scenario 7 brand-new key accepted after SAVE+restart"
  assert_eq [rc $a CRDT.COUNTER.GET s7new2] 9 "Scenario 7 brand-new key after restart = 9"

  # Scenario 8 (PR #118 rev3 P1-1 / P1-2 / P1-3): 4096+ cache evictions MUST NOT drop live
  # recovery obligations (COMPACT or restored-snapshot CLEAR/MAP.DEL) or regress MERGE->write gen!
  # 8a: DEL -> INCRBY 7 -> 4100 unrelated evictions -> ordinary COMPACT still blocked (Counter & Map) -> 17.
  rc $a CRDT.COUNTER.INCRBY s8ac 10
  rc $a CRDT.MAP.INCRBY s8am f 10
  sync_all $ab {s8ac s8am} 2
  fold_ab $a $b s8ac
  fold_ab $a $b s8am
  rc $a DEL s8ac s8am
  rc $a CRDT.COUNTER.INCRBY s8ac 7
  rc $a CRDT.MAP.INCRBY s8am f 7
  # 8b: old folded snapshot RESTORE (3 at (2,1)) after folding 10 at (4,3) -> +1 -> 4100 evictions -> CLEAR/MAP.DEL blocked!
  rc $a CRDT.COUNTER.INCRBY s8bc 3
  rc $a CRDT.MAP.INCRBY s8bm f 3
  sync_all $ab {s8bc s8bm} 2
  fold_ab $a $b s8bc
  fold_ab $a $b s8bm
  set dump_s8bc [rc $a DUMP s8bc]
  set dump_s8bm [rc $a DUMP s8bm]
  rc $b CRDT.COUNTER.INCRBY s8bc 7
  rc $b CRDT.MAP.INCRBY s8bm f 7
  sync_all $ab {s8bc s8bm} 2
  fold_ab $a $b s8bc
  fold_ab $a $b s8bm
  rc $a DEL s8bc s8bm
  rc $a RESTORE s8bc 0 $dump_s8bc
  rc $a RESTORE s8bm 0 $dump_s8bm
  rc $a CRDT.COUNTER.INCRBY s8bc 1
  rc $a CRDT.MAP.INCRBY s8bm f 1
  # 8c: gen-0 DELTA saved before fold -> DEL -> 4100 evictions -> MERGE old DELTA -> +7 -> still writes at gen >= 2 -> 17!
  rc $a CRDT.COUNTER.INCRBY s8cc 10
  rc $a CRDT.MAP.INCRBY s8cm f 10
  sync_all $ab {s8cc s8cm} 2
  set old_s8cc [rc $b CRDT.DELTA s8cc]
  set old_s8cm [rc $b CRDT.DELTA s8cm]
  fold_ab $a $b s8cc
  fold_ab $a $b s8cm
  rc $a DEL s8cc s8cm
  # Force > 4096 unrelated key evictions on A!
  for {set i 0} {$i < 4100} {incr i} {
    set tk "s8ev:$i"
    rc $a CRDT.COUNTER.INCRBY $tk 1
    rc $a CRDT.COMPACT $tk
    rc $a DEL $tk
  }
  # Verify 8a: COMPACT still blocked even after 4100 evictions!
  assert_eq [kv_get [rc $a CRDT.COMPACT s8ac] folded_gen] 0 "Scenario 8a counter COMPACT blocked after 4100 evictions"
  assert_eq [kv_get [rc $a CRDT.COMPACT s8am] folded_gen] 0 "Scenario 8a map COMPACT blocked after 4100 evictions"
  sync_all $ab {s8ac s8am} 3
  foreach f $ab {
    assert_eq [rc $f CRDT.COUNTER.GET s8ac] 17 "Scenario 8a counter = 17"
    assert_eq [rc $f CRDT.MAP.GET s8am f] 17 "Scenario 8a map = 17"
  }
  # Verify 8b: CLEAR / MAP.DEL / MAP.SET still rejected after 4100 evictions (and survives SAVE+restart)!
  assert_err {rc $a CRDT.CLEAR s8bc} "CRDTSTALE*" "Scenario 8b counter CLEAR blocked after 4100 evictions"
  assert_err {rc $a CRDT.CLEAR s8bm} "CRDTSTALE*" "Scenario 8b map CLEAR blocked after 4100 evictions"
  assert_err {rc $a CRDT.MAP.DEL s8bm f} "CRDTSTALE*" "Scenario 8b MAP.DEL blocked after 4100 evictions"
  sync_all $ab {s8bc s8bm} 3
  foreach f $ab {
    assert_eq [rc $f CRDT.COUNTER.GET s8bc] 11 "Scenario 8b counter = 11 (preserves 7 + 3 + 1)"
    assert_eq [rc $f CRDT.MAP.GET s8bm f] 11 "Scenario 8b map = 11 (preserves 7 + 3 + 1)"
  }
  # Verify 8c: delayed old DELTA is STILL rejected with CRDTSTALE even after 4100 deletions!
  assert_err {rc $a CRDT.MERGE s8cc $old_s8cc} "CRDTSTALE*" "Scenario 8c delayed gen-0 counter DELTA still rejected after 4100 deletions"
  assert_err {rc $a CRDT.MERGE s8cm $old_s8cm} "CRDTSTALE*" "Scenario 8c delayed gen-0 map DELTA still rejected after 4100 deletions"
  assert_eq [rc $a CRDT.COUNTER.INCRBY s8cc 7] 7 "Scenario 8c local +7 after DEL+4100 deletions"
  assert_eq [rc $a CRDT.MAP.INCRBY s8cm f 7] 7 "Scenario 8c map +7 after DEL+4100 deletions"
  assert_true {[crdt_info $a s8cc write_gen] >= 2} "Scenario 8c write_gen >= 2"
  assert_true {[crdt_info $a s8cm write_gen] >= 2} "Scenario 8c map write_gen >= 2"
  # 8a-before (PR #118 rev4 P1-1): DEL -> 4100 deletions -> INCRBY 7 -> COMPACT STILL blocked!
  assert_eq [kv_get [rc $a CRDT.COMPACT s8cc] folded_gen] 0 "Scenario 8a-before counter COMPACT blocked when deletions precede rebuild"
  assert_eq [kv_get [rc $a CRDT.COMPACT s8cm] folded_gen] 0 "Scenario 8a-before map COMPACT blocked when deletions precede rebuild"
  set pr_before_sync [info_field $a GeminiCRDT GeminiCRDT_pending_recovery_entries]
  assert_true {$pr_before_sync >= 2} "INFO pending_recovery_entries tracks unrecovered multi-site keys"
  assert_true {[info_field $a GeminiCRDT GeminiCRDT_pending_recovery_bytes] > 0} "INFO pending_recovery_bytes > 0"
  assert_eq [info_field $a GeminiCRDT GeminiCRDT_single_site_remembered_entries] 4096 "INFO single_site_remembered_entries capped at 4096"
  sync_all $ab {s8cc s8cm} 3
  assert_eq [info_field $a GeminiCRDT GeminiCRDT_pending_recovery_entries] [expr {$pr_before_sync - 2}] "INFO pending_recovery_entries drops after recovery"
  foreach f $ab {
    assert_eq [rc $f CRDT.COUNTER.GET s8cc] 17 "Scenario 8c/8a-before counter converges to 17"
    assert_eq [rc $f CRDT.MAP.GET s8cm f] 17 "Scenario 8c/8a-before map converges to 17"
  }

  # 8b-before (PR #118 rev4 P1-1): fold 3 DUMP -> fold 10 -> DEL -> 4100 deletions BEFORE RESTORE -> +1 -> CLEAR/MAP.DEL blocked!
  rc $a CRDT.COUNTER.INCRBY s8dc 3
  rc $a CRDT.MAP.INCRBY s8dm f 3
  sync_all $ab {s8dc s8dm} 2
  fold_ab $a $b s8dc
  fold_ab $a $b s8dm
  set dump_s8dc [rc $a DUMP s8dc]
  set dump_s8dm [rc $a DUMP s8dm]
  rc $b CRDT.COUNTER.INCRBY s8dc 7
  rc $b CRDT.MAP.INCRBY s8dm f 7
  sync_all $ab {s8dc s8dm} 2
  fold_ab $a $b s8dc
  fold_ab $a $b s8dm
  rc $a DEL s8dc s8dm
  # Also keep unrelated live (0,0) keys (Counter + Map) NEVER deleted to test P2 (5000111756)!
  rc $a CRDT.COUNTER.INCRBY s8livec 5
  rc $a CRDT.MAP.INCRBY s8livem f 5
  sync_all $ab {s8livec s8livem} 2
  for {set i 0} {$i < 4100} {incr i} {
    set tk "s8ev2:$i"
    rc $a CRDT.COUNTER.INCRBY $tk 1
    rc $a CRDT.COMPACT $tk
    rc $a DEL $tk
  }
  rc $a RESTORE s8dc 0 $dump_s8dc
  rc $a RESTORE s8dm 0 $dump_s8dm
  rc $a CRDT.COUNTER.INCRBY s8dc 1
  rc $a CRDT.MAP.INCRBY s8dm f 1
  assert_err {rc $a CRDT.CLEAR s8dc} "CRDTSTALE*" "Scenario 8b-before counter CLEAR blocked when deletions precede RESTORE"
  assert_err {rc $a CRDT.CLEAR s8dm} "CRDTSTALE*" "Scenario 8b-before map CLEAR blocked when deletions precede RESTORE"
  assert_err {rc $a CRDT.MAP.DEL s8dm f} "CRDTSTALE*" "Scenario 8b-before MAP.DEL blocked when deletions precede RESTORE"
  sync_all $ab {s8dc s8dm} 3
  foreach f $ab {
    assert_eq [rc $f CRDT.COUNTER.GET s8dc] 11 "Scenario 8b-before counter = 11"
    assert_eq [rc $f CRDT.MAP.GET s8dm f] 11 "Scenario 8b-before map = 11"
  }
  # Verify P2 (5000111756) & PR #118 rev6 P1 (5000522148): unrelated live (0,0) keys stay at gen 0 after
  # 4100+ deletions, allow CLEAR/MAP.DEL, AND preserve concurrent peer +7 across subsequent folding to (2,1)!
  rc $b CRDT.COUNTER.INCRBY s8livec 7
  rc $b CRDT.MAP.INCRBY s8livem f 7
  assert_eq [rc $a CRDT.CLEAR s8livec] 1 "Scenario 8d unrelated live (0,0) counter CLEAR succeeds after 4100+ deletions"
  assert_eq [rc $a CRDT.MAP.DEL s8livem f] 1 "Scenario 8d unrelated live (0,0) map MAP.DEL succeeds after 4100+ deletions"
  assert_eq [crdt_info $a s8livec write_gen] 0 "Scenario 8d live counter stays at gen 0 (no generation skip)"
  assert_eq [crdt_info $a s8livem write_gen] 0 "Scenario 8d live map stays at gen 0 (no generation skip)"
  sync_all $ab {s8livec s8livem} 2
  fold_ab $a $b s8livec
  fold_ab $a $b s8livem
  foreach f $ab {
    assert_eq [crdt_info $f s8livec folded_gen] 1 "Scenario 8d counter folded to gen 1"
    assert_eq [crdt_info $f s8livem folded_gen] 1 "Scenario 8d map folded to gen 1"
    assert_eq [rc $f CRDT.COUNTER.GET s8livec] 7 "Scenario 8d counter preserves concurrent +7 after CLEAR+fold"
    assert_eq [rc $f CRDT.MAP.GET s8livem f] 7 "Scenario 8d map preserves concurrent +7 after MAP.DEL+fold"
  }

  # And a brand-new key on B still syncs to A immediately after 12300 deletions!
  rc $b CRDT.COUNTER.INCRBY s8brandnew 13
  set d_s8new [rc $b CRDT.DELTA s8brandnew]
  assert_eq [kv_get [rc $a CRDT.MERGE s8brandnew $d_s8new] changed] 1 "Scenario 8 brand-new key first MERGE succeeds"
  assert_eq [rc $a CRDT.COUNTER.GET s8brandnew] 13 "Scenario 8 brand-new key = 13"
  converged $ab {s8ac s8am s8bc s8bm s8cc s8cm s8dc s8dm s8brandnew} "Scenario 8"

  # Scenario 9 (PR #118 rev4 P1-2): replica promotion & incremental AOF replay both preserve pending_recovery_!
  # 9a: Replica R (same site-id=dc1) synced with A -> DEL + +7 + 4100 deletions -> promote R -> COMPACT blocked -> 17!
  set args(D) [list --GeminiCRDT.site-id dc1 --replicaof 127.0.0.1 $port(A)]
  set rep [up D]
  wait_replica_synced $a $rep
  rc $a CRDT.COUNTER.INCRBY s9rep 10
  sync_all $ab {s9rep} 2
  fold_ab $a $b s9rep
  wait_replica_synced $a $rep
  rc $a DEL s9rep
  rc $a CRDT.COUNTER.INCRBY s9rep 7
  for {set i 0} {$i < 4100} {incr i} {
    set tk "s9ev:$i"
    rc $a CRDT.COUNTER.INCRBY $tk 1
    rc $a CRDT.COMPACT $tk
    rc $a DEL $tk
  }
  wait_replica_synced $a $rep
  rc $rep REPLICAOF NO ONE
  assert_eq [kv_get [rc $rep CRDT.COMPACT s9rep] folded_gen] 0 "Scenario 9a promoted replica blocks COMPACT after 4100 deletions"
  sync_all [list $rep $b] {s9rep} 3
  assert_eq [rc $rep CRDT.COUNTER.GET s9rep] 17 "Scenario 9a promoted replica = 17"
  assert_eq [rc $b CRDT.COUNTER.GET s9rep] 17 "Scenario 9a peer B = 17"
  close $rep
  down D

  # 9b: Default AOF (aof-use-rdb-preamble yes) with BGREWRITEAOF BEFORE DEL + +7 + 4100 deletions in incremental AOF -> restart -> COMPACT blocked -> 17!
  rc $a CONFIG SET appendonly yes
  rc $a CONFIG SET aof-use-rdb-preamble yes
  wait_aof_rewrite $a
  rc $a CRDT.COUNTER.INCRBY s9aof 10
  sync_all $ab {s9aof} 2
  fold_ab $a $b s9aof
  rc $a BGREWRITEAOF
  wait_aof_rewrite $a
  rc $a DEL s9aof
  rc $a CRDT.COUNTER.INCRBY s9aof 7
  for {set i 0} {$i < 4100} {incr i} {
    set tk "s9aofev:$i"
    rc $a CRDT.COUNTER.INCRBY $tk 1
    rc $a CRDT.COMPACT $tk
    rc $a DEL $tk
  }
  close $a
  down A
  set args(A) {--GeminiCRDT.site-id dc1 --appendonly yes --aof-use-rdb-preamble yes}
  set a [up A]
  set ab [list $a $b]
  set sites [list $a $b $c]
  assert_eq [kv_get [rc $a CRDT.COMPACT s9aof] folded_gen] 0 "Scenario 9b AOF incremental replay blocks COMPACT after 4100 deletions"
  sync_all $ab {s9aof} 3
  foreach f $ab {
    assert_eq [rc $f CRDT.COUNTER.GET s9aof] 17 "Scenario 9b after AOF restart = 17"
  }
  converged $ab {s9aof} "Scenario 9b"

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
