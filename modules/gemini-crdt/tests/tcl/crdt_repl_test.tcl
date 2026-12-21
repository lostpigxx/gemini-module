#!/usr/bin/env tclsh
#
# Primary/replica integration tests for the gemini_crdt module (Redis 7.2 and Valkey 9).
# Usage: tclsh crdt_repl_test.tcl [path/to/gemini_crdt.so]
#
# Topology: site dc1 = primary P with replicas R1 (same site-id) and R2 (different site-id,
# auto-gc off); site dc2 = standalone S. Sites are synchronized inline with CRDT.CONTEXT /
# CRDT.DELTA / CRDT.MERGE.

source [file join [file dirname [info script]] crdt_helpers.tcl]

set mod_path [file normalize [expr {$argc > 0 ? [lindex $argv 0] : "./build/gemini_crdt.so"}]]
set bin [find_redis_bin]
foreach n {P R1 R2 S} {
  set port($n) [find_free_port]
  set dir($n) [make_tmpdir repl_$n]
}
set args(P) {--GeminiCRDT.site-id dc1}
set args(R1) [list --GeminiCRDT.site-id dc1 --replicaof 127.0.0.1 $port(P)]
set args(R2) [list --GeminiCRDT.site-id dcx --GeminiCRDT.auto-gc no --replicaof 127.0.0.1 $port(P)]
set args(S) {--GeminiCRDT.site-id dc2}
set pids {}

proc up {n} {
  global bin mod_path port dir args pid pids
  set pid($n) [start_server $bin $mod_path $port($n) $dir($n) $args($n)]
  lappend pids $pid($n) $port($n)
  return [redis_connect 127.0.0.1 $port($n)]
}

proc same_state {a b keys msg} {
  foreach k $keys {
    assert_eq [rc $b DEBUG DIGEST-VALUE $k] [rc $a DEBUG DIGEST-VALUE $k] "$msg: DEBUG DIGEST-VALUE of $k"
    if {[rc $a EXISTS $k]} {
      assert_eq [state_digest $b $k] [state_digest $a $k] "$msg: state_digest of $k"
      assert_eq [crdt_info $b $k tombstones] [crdt_info $a $k tombstones] "$msg: tombstones of $k"
    }
  }
}

if {[catch {
  set p [up P]
  set s [up S]

  # -------------------------------------------------------------------------
  puts "-- full synchronization of existing data"
  rc $p CRDT.COUNTER.INCRBY pc 10
  rc $p CRDT.SET.ADD ps a b c
  rc $p CRDT.LWW.SET pl v1
  set r1 [up R1]
  set r2 [up R2]
  wait_replica_synced $p $r1
  wait_replica_synced $p $r2
  same_state $p $r1 {pc ps pl} "full sync R1"
  same_state $p $r2 {pc ps pl} "full sync R2"
  assert_eq [info_field $r2 GeminiCRDT GeminiCRDT_site_id] dcx "R2 has its own site-id"

  # -------------------------------------------------------------------------
  puts "-- streamed local writes, merges and collection"
  rc $p CRDT.COUNTER.DECRBY pc 3
  rc $p CRDT.CLEAR pc
  rc $p CRDT.COUNTER.INCRBY pc 5
  rc $p CRDT.SET.REM ps a
  rc $p CRDT.LWW.SET pl v2
  rc $p CRDT.MVREG.SET pm x
  rc $p CRDT.MAP.SET ph f v g w
  rc $p CRDT.MAP.INCRBY ph n 2
  rc $p CRDT.MAP.DEL ph f
  rc $s CRDT.SET.ADD ps s1
  rc $s CRDT.SET.ADD ps2 s1 s2
  sync_key $s $p ps2
  sync_all [list $p $s] {ps pc pl pm ph} 2
  assert_eq [crdt_info $p ps tombstones] 0 "auto-gc collected the remove once dc2 reported it"
  assert_true {[info_field $p GeminiCRDT GeminiCRDT_tombstones_collected] > 0} "collection is counted"
  rc $p CRDT.SET.ADD pg x y z
  rc $p CRDT.SET.REM pg x y
  assert_eq [rc $p CRDT.GC pg FLOOR [rc $p CRDT.CONTEXT pg]] 1 "manual GC FLOOR collects the one remove event"
  rc $p CRDT.SET.ADD pg2 x y
  rc $p CRDT.SET.REM pg2 x
  sync_all [list $p $s] {pg2} 1
  rc $s CRDT.SET.REM pg2 y
  sync_key $s $p pg2
  set keys {pc ps pl pm ph ps2 pg pg2}
  wait_replica_synced $p $r1
  wait_replica_synced $p $r2
  same_state $p $r1 $keys "streamed R1"
  same_state $p $r2 $keys "streamed R2 (different site-id, auto-gc off)"
  assert_eq [crdt_info $r2 ps tombstones] 0 "R2 collects only through the replicated floor"
  assert_eq [rc $r1 CRDT.COUNTER.GET pc] 5 "replica counter value"
  assert_eq [rc $r1 CRDT.MAP.GETALL ph] {g w n 2} "replica map value"

  # Tombstone watermark compaction on the primary replicates as CRDT.GC FLOOR so replicas with
  # a different max-tombstones setting stay byte-for-byte identical.
  rc $p CONFIG SET GeminiCRDT.max-tombstones 6
  rc $r2 CONFIG SET GeminiCRDT.max-tombstones 0
  for {set i 0} {$i <= 10} {incr i} {
    rc $p CRDT.LWW.SET pcap "v$i"
  }
  rc $p CONFIG SET GeminiCRDT.max-tombstones 10000
  lappend keys pcap
  wait_replica_synced $p $r1
  wait_replica_synced $p $r2
  same_state $p $r1 {pcap} "tombstone cap replicated to R1"
  same_state $p $r2 {pcap} "tombstone cap replicated to R2 (max-tombstones=0)"
  assert_true {[crdt_info $r2 pcap tombstones] <= 6} "R2 applied replicated cap floor"

  # V2 CRDT.COMPACT (ADVANCE / FOLD / FORCE) replicates deterministically to replicas.
  rc $r2 CONFIG SET GeminiCRDT.writer-compact-threshold 0
  rc $p CRDT.COUNTER.INCRBY pcmp 12
  rc $p CRDT.COUNTER.INCRBY pcmp 8
  set cres [rc $p CRDT.COMPACT pcmp]
  assert_eq [kv_get $cres folded_gen] 1 "primary folded pcmp"
  assert_eq [kv_get $cres writers_reclaimed] 1 "primary reclaimed pcmp writer"
  rc $p CRDT.COUNTER.INCRBY pcmp 5
  rc $p CRDT.SET.ADD pcmp_s a b
  rc $p CRDT.SET.REM pcmp_s a
  rc $p CRDT.COMPACT pcmp_s FORCE
  lappend keys pcmp pcmp_s
  wait_replica_synced $p $r1
  wait_replica_synced $p $r2
  same_state $p $r1 {pcmp pcmp_s} "V2 CRDT.COMPACT replicated to R1"
  same_state $p $r2 {pcmp pcmp_s} "V2 CRDT.COMPACT replicated to R2"
  assert_eq [crdt_info $r2 pcmp folded_gen] 1 "R2 has folded_gen=1"
  assert_eq [rc $r2 CRDT.COUNTER.GET pcmp] 25 "R2 counter value after fold + incr"

  # -------------------------------------------------------------------------
  puts "-- replicas reject CRDT writes from clients"
  set ctx [rc $p CRDT.CONTEXT ps]
  set delta [rc $s CRDT.DELTA ps]
  assert_err {rc $r2 CRDT.SET.ADD ps z} "READONLY*" "read-only replica rejects local writes"
  rc $r1 CONFIG SET replica-read-only no
  assert_err {rc $r1 CRDT.SET.ADD ps z} "READONLY You can't write against a read only replica.*" \
    "writable replica rejects CRDT.SET.ADD"
  assert_err {rc $r1 CRDT.COUNTER.INCRBY pc 1} "READONLY*" "writable replica rejects counter writes"
  assert_err {rc $r1 CRDT.CLEAR ps} "READONLY*" "writable replica rejects CLEAR"
  assert_err {rc $r1 CRDT.MERGE ps $delta} "READONLY*" "writable replica rejects client MERGE"
  assert_err {rc $r1 CRDT.GC ps} "READONLY*" "writable replica rejects GC"
  assert_err {rc $r1 CRDT.GC ps FLOOR $ctx} "READONLY*" "writable replica rejects client GC FLOOR"
  assert_err {rc $r1 CRDT.COMPACT ps} "READONLY*" "writable replica rejects COMPACT"
  assert_err {rc $r1 CRDT.COMPACT ps ADVANCE 5} "READONLY*" "writable replica rejects client COMPACT ADVANCE"
  assert_err {rc $r1 CRDT.COMPACT ps FOLD 1} "READONLY*" "writable replica rejects client COMPACT FOLD"
  assert_eq [rc $r1 SET plain v] OK "writable replica accepts plain writes"
  assert_eq [rc $r1 CRDT.CONTEXT ps] $ctx "replica serves CONTEXT"
  assert_true {[string length [rc $r1 CRDT.DELTA ps]] > 0} "replica serves DELTA"
  rc $r1 DEL plain
  rc $r1 CONFIG SET replica-read-only yes

  # -------------------------------------------------------------------------
  puts "-- partial resynchronization"
  set partial [info_field $p stats sync_partial_ok]
  rc $r1 CLIENT KILL TYPE master
  rc $p CRDT.SET.ADD ps during-reconnect
  rc $p CRDT.COUNTER.INCRBY pc 1
  wait_until {[info_field $p stats sync_partial_ok] > $partial} 10000 "replica continues with PSYNC"
  wait_replica_synced $p $r1
  same_state $p $r1 $keys "after PSYNC"

  # -------------------------------------------------------------------------
  puts "-- failover with a lost tail"
  rc $p CRDT.COUNTER.INCRBY fc 10
  rc $p CRDT.SET.ADD fs a
  wait_replica_synced $p $r1
  wait_replica_synced $p $r2
  set epoch [info_field $r1 GeminiCRDT GeminiCRDT_epoch]
  # R1 is promoted before the tail reaches it.
  rc $r1 REPLICAOF NO ONE
  assert_eq [info_field $r1 GeminiCRDT GeminiCRDT_epoch] [expr {$epoch + 1}] "promotion starts a new epoch"
  rc $p CRDT.COUNTER.INCRBY fc 5
  rc $p CRDT.SET.ADD fs tail
  rc $p CRDT.SET.REM fs a
  # The tail reached site dc2 before the old primary failed.
  sync_key $p $s fc
  sync_key $p $s fs
  stop_server $pid(P) $port(P)
  close $p
  assert_eq [rc $r1 CRDT.COUNTER.INCRBY fc 1] 11 "new primary continues from what it received"
  assert_eq [crdt_info $r1 fc writers] 2 "new primary writes with a new writer"
  rc $r1 CRDT.SET.ADD fs b
  rc $r2 REPLICAOF 127.0.0.1 $port(R1)
  sync_all [list $r1 $s] {fc fs} 2
  assert_eq [rc $r1 CRDT.COUNTER.GET fc] 16 "no increment is lost after failover"
  assert_eq [rc $s CRDT.COUNTER.GET fc] 16 "remote site has every increment"
  assert_eq [rc $r1 CRDT.SET.MEMBERS fs] {b tail} "tail remove and new add both apply"
  same_state $r1 $s {fc fs} "sites converge after failover"
  wait_replica_synced $r1 $r2
  same_state $r1 $r2 [concat $keys fc fs] "R2 follows the new primary"
  foreach c [list $r1 $r2 $s] {
    assert_eq [info_field $c GeminiCRDT GeminiCRDT_dot_conflicts] 0 "no dot conflicts"
  }

  # The failed primary comes back empty as a replica of the new primary.
  set args(P) [list --GeminiCRDT.site-id dc1 --replicaof 127.0.0.1 $port(R1)]
  set p [up P]
  wait_replica_synced $r1 $p
  same_state $r1 $p [concat $keys fc fs] "old primary rejoins as a replica"
  close $p
  close $r1
  close $r2
  close $s
} err]} {
  puts "FATAL ERROR: $err"
  puts $::errorInfo
  incr ::failed
}

foreach {pd pt} $pids { stop_server $pd $pt }
foreach n {P R1 R2 S} { file delete -force $dir($n) }
finish_tests "gemini_crdt replication Tcl tests"
