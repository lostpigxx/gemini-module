#!/usr/bin/env tclsh
#
# TCL integration tests for the redis_graph module (Redis 7 & Valkey 9).
# Usage: tclsh graph_test.tcl [path/to/redis_graph.so]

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

proc find_free_port {} {
  set s [socket -server {} 0]
  set port [lindex [fconfigure $s -sockname] 2]
  close $s
  return $port
}

proc wait_for_server {port {timeout_ms 5000}} {
  set start [clock milliseconds]
  while {[clock milliseconds] - $start < $timeout_ms} {
    set ok 0
    if {![catch {
      set fd [redis_connect 127.0.0.1 $port]
      set pong [redis_command $fd PING]
      close $fd
      if {$pong eq "PONG"} { set ok 1 }
    }]} {
      if {$ok} { return 1 }
    }
    after 50
  }
  return 0
}

set ::passed 0
set ::failed 0

proc assert_eq {actual expected msg} {
  if {$actual eq $expected} {
    incr ::passed
  } else {
    puts "FAIL: $msg (expected '$expected', got '$actual')"
    incr ::failed
  }
}

proc assert_true {cond msg} {
  if {$cond} {
    incr ::passed
  } else {
    puts "FAIL: $msg"
    incr ::failed
  }
}

proc assert_err {script substr msg} {
  if {[catch {uplevel 1 $script} err]} {
    if {[string first $substr $err] >= 0} {
      incr ::passed
    } else {
      puts "FAIL: $msg (expected error containing '$substr', got '$err')"
      incr ::failed
    }
  } else {
    puts "FAIL: $msg (expected error, succeeded)"
    incr ::failed
  }
}

proc kv_get {flat_list key} {
  for {set i 0} {$i < [llength $flat_list]} {incr i 2} {
    if {[lindex $flat_list $i] eq $key} {
      return [lindex $flat_list [expr {$i + 1}]]
    }
  }
  return ""
}

set module_path [file normalize [expr {$argc >= 1 ? [lindex $argv 0] : "./build/redis_graph.so"}]]
set server_bin [expr {[info exists ::env(REDIS_SERVER)] ? $::env(REDIS_SERVER) : "redis-server"}]

set port [find_free_port]
set tmpdir "/tmp/gemini_graph_test_$port"
file mkdir $tmpdir

set pid [exec $server_bin --port $port --dir $tmpdir --save "" --appendonly no --enable-debug-command local \
  --loadmodule $module_path --loglevel warning >& $tmpdir/redis.log &]

if {![wait_for_server $port]} {
  puts "ERROR: failed to start server on port $port"
  catch {exec kill $pid}
  exit 1
}

set fd [redis_connect 127.0.0.1 $port]

# 1. Node CRUD & Upsert & Label Scan
assert_eq [redis_command $fd G.NODE.SET g1 alice LABELS 2 Person Engineer PROPS 2 name Alice age 30] 1 "create alice"
assert_eq [redis_command $fd G.NODE.EXISTS g1 alice] 1 "alice exists"
assert_eq [redis_command $fd G.NODE.SET g1 alice LABELS 1 Lead PROPS 1 age 31] 0 "upsert alice"
assert_err {redis_command $fd G.NODE.SET g1 alice NX} "already exists" "NX fails on existing"
assert_err {redis_command $fd G.NODE.SET g1 nobody XX} "not found" "XX fails on missing"

set ninfo [redis_command $fd G.NODE.GET g1 alice]
assert_eq [kv_get $ninfo id] "alice" "node id"
assert_eq [llength [kv_get $ninfo labels]] 3 "merged 3 labels"
assert_eq [kv_get [kv_get $ninfo props] age] 31 "updated age prop"

assert_eq [redis_command $fd G.NODE.SET g1 bob LABELS 1 Person PROPS 1 name Bob] 1 "create bob"
set scan_res [redis_command $fd G.NODES g1 LABEL Person COUNT 10]
assert_eq [lindex $scan_res 0] 0 "scan cursor done"
assert_eq [llength [lindex $scan_res 1]] 2 "2 Person nodes"

# 2. Bi-Temporal Edge ADD / SUPERSEDE / EXPIRE / AT slicing
set e0 [redis_command $fd G.EDGE.ADD g1 alice proj_a WORKS_ON WEIGHT 1.0 VALID_FROM 1000 PROPS 1 role dev AUTOCREATE]
assert_eq $e0 0 "first edge id 0"
set e1 [redis_command $fd G.EDGE.SUPERSEDE g1 $e0 alice proj_b WORKS_ON AT 2000 WEIGHT 2.0 PROPS 1 role lead AUTOCREATE]
assert_eq $e1 1 "superseded edge id 1"

set old_e [redis_command $fd G.EDGE.GET g1 $e0]
assert_eq [kv_get $old_e valid_to] 2000 "old edge expired at 2000"
assert_eq [kv_get $old_e superseded_by] $e1 "old edge superseded_by new"

# Current neighbors: only proj_b
set cur_nbrs [redis_command $fd G.NEIGHBORS g1 alice DIR OUT]
assert_eq [llength $cur_nbrs] 1 "current neighbors count"
assert_eq [kv_get [lindex $cur_nbrs 0] node] "proj_b" "current neighbor is proj_b"

# Historical neighbors at t=1500: only proj_a
set hist_nbrs [redis_command $fd G.NEIGHBORS g1 alice DIR OUT AT 1500]
assert_eq [llength $hist_nbrs] 1 "historical neighbors count"
assert_eq [kv_get [lindex $hist_nbrs 0] node] "proj_a" "historical neighbor is proj_a"

# All history neighbors: both
set all_nbrs [redis_command $fd G.NEIGHBORS g1 alice DIR OUT AT ALL]
assert_eq [llength $all_nbrs] 2 "all history neighbors count"

# 3. Subgraph, ShortestPath (unweighted vs weighted), PPR
set e2 [redis_command $fd G.EDGE.ADD g1 proj_b svc_auth DEPENDS_ON WEIGHT 1.0 AUTOCREATE]
set e3 [redis_command $fd G.EDGE.ADD g1 svc_auth db_pg DEPENDS_ON WEIGHT 2.0 AUTOCREATE]
set e4 [redis_command $fd G.EDGE.ADD g1 proj_b db_pg DEPENDS_ON WEIGHT 10.0 AUTOCREATE]

set sub [redis_command $fd G.SUBGRAPH g1 SEEDS 1 alice DEPTH 2 DIR OUT]
assert_eq [llength [kv_get $sub nodes]] 4 "2-hop current subgraph has 4 nodes"
assert_eq [kv_get $sub truncated] 0 "not truncated"

set sp_uw [redis_command $fd G.SHORTESTPATH g1 proj_b db_pg]
assert_eq [kv_get $sp_uw found] 1 "unweighted path found"
assert_eq [kv_get $sp_uw length] 1 "unweighted path length 1"

set sp_w [redis_command $fd G.SHORTESTPATH g1 proj_b db_pg WEIGHTED]
assert_eq [kv_get $sp_w found] 1 "weighted path found"
assert_eq [kv_get $sp_w length] 2 "weighted path length 2"
assert_eq [kv_get $sp_w total_weight] "3" "weighted total_weight 3"

set ppr [redis_command $fd G.PPR g1 SEEDS 1 alice 1.0 WEIGHTED_SEEDS ITER 20 TOPK 5 EXCLUDE_SEEDS]
assert_eq [llength $ppr] 3 "PPR returns 3 reachable nodes"
assert_eq [lindex [lindex $ppr 0] 0] "proj_b" "PPR top-1 is proj_b"

# 4. G.INFO, MEMORY USAGE, COPY, DEBUG DIGEST, INFO GeminiGraph
set ginfo [redis_command $fd G.INFO g1]
assert_eq [kv_get $ginfo active_edge_count] 4 "4 active edges"
assert_eq [kv_get $ginfo expired_edge_count] 1 "1 expired edge"

set mem [redis_command $fd MEMORY USAGE g1]
assert_true [expr {$mem > 0}] "MEMORY USAGE > 0"

assert_eq [redis_command $fd COPY g1 g1_copy] 1 "COPY succeeds"
set d1 [redis_command $fd DEBUG DIGEST-VALUE g1]
set d2 [redis_command $fd DEBUG DIGEST-VALUE g1_copy]
assert_eq $d1 $d2 "COPY digest matches original"

set mod_info [redis_command $fd INFO GeminiGraph]
assert_true [expr {[string first "GmGraph--" $mod_info] >= 0}] "INFO GeminiGraph reports type"

# 5. RDB Persistence (SAVE + Restart)
assert_eq [redis_command $fd SAVE] "OK" "RDB SAVE"
set pre_digest [redis_command $fd DEBUG DIGEST-VALUE g1]
close $fd
catch {exec kill $pid}
after 200

set pid2 [exec $server_bin --port $port --dir $tmpdir --save "" --appendonly no --enable-debug-command local \
  --loadmodule $module_path --loglevel warning >& $tmpdir/redis2.log &]
assert_true [wait_for_server $port] "restart after RDB SAVE"
set fd [redis_connect 127.0.0.1 $port]
set post_digest [redis_command $fd DEBUG DIGEST-VALUE g1]
assert_eq $post_digest $pre_digest "digest identical after RDB reload"

# 6. AOF Rewrite (G.LOADCHUNK) + Restart
assert_eq [redis_command $fd CONFIG SET appendonly yes] "OK" "enable AOF"
after 300
assert_eq [redis_command $fd BGREWRITEAOF] "Background append only file rewriting started" "BGREWRITEAOF"
after 500
close $fd
catch {exec kill $pid2}
after 200

file delete -force $tmpdir/dump.rdb
set pid3 [exec $server_bin --port $port --dir $tmpdir --save "" --appendonly yes --enable-debug-command local \
  --loadmodule $module_path --loglevel warning >& $tmpdir/redis3.log &]
assert_true [wait_for_server $port] "restart from AOF"
set fd [redis_connect 127.0.0.1 $port]
set aof_digest [redis_command $fd DEBUG DIGEST-VALUE g1]
assert_eq $aof_digest $pre_digest "digest identical after AOF reload"

# 7. Security & Edge-Case Regression Tests (Review P0/P1/P2)
# Signed int overflow in count arguments must return error, not crash
assert_err {redis_command $fd G.NODE.SET g1 x LABELS 2147483648 foo} "invalid LABELS" "LABELS overflow rejected"
assert_err {redis_command $fd G.NODE.SET g1 x PROPS 1073741824 k v} "invalid PROPS" "PROPS overflow rejected"
assert_err {redis_command $fd G.PPR g1 SEEDS 1073741824 a 1.0 WEIGHTED_SEEDS} "invalid SEEDS" "PPR SEEDS overflow rejected"

# Failed write on non-existent key must not leave empty Graph key behind
assert_err {redis_command $fd G.EDGE.ADD err_key a b T WEIGHT -1 AUTOCREATE} "invalid weight" "negative weight rejected"
assert_eq [redis_command $fd EXISTS err_key] 0 "no empty key left on G.EDGE.ADD error"
assert_err {redis_command $fd G.NODE.SET err_key2 ""} "invalid argument" "empty ext_id rejected"
assert_eq [redis_command $fd EXISTS err_key2] 0 "no empty key left on G.NODE.SET error"

# G.EDGE.EXPIRE with INT64_MAX rejected; G.EDGE.SET / G.EDGE.DEL / G.DEGREE / WRONGTYPE
assert_err {redis_command $fd G.EDGE.EXPIRE g1 $e1 AT 9223372036854775807} "invalid temporal" "EXPIRE INT64_MAX rejected"
assert_eq [redis_command $fd G.EDGE.SET g1 $e1 WEIGHT 3.5 PROPS 1 tag hot] "OK" "G.EDGE.SET succeeds"
assert_eq [redis_command $fd G.DEGREE g1 alice DIR OUT] 1 "G.DEGREE OUT == 1"
assert_eq [redis_command $fd G.EDGE.DEL g1 $e1] 1 "G.EDGE.DEL removes superseding edge"
set old_after_del [redis_command $fd G.EDGE.GET g1 $e0]
assert_eq [kv_get $old_after_del superseded_by] "(nil)" "superseded_by cleared after deleting replacement edge"

# Malicious G.LOADCHUNK payload with huge num_nodes (0xFFFFFFFF) must fail cleanly
set bad_payload [binary format iiiiii 0x52474D47 1 0 0xFFFFFFFF 0 0]
assert_err {redis_command $fd G.LOADCHUNK evil_key 0 1 $bad_payload} "corrupt" "malicious G.LOADCHUNK rejected"
assert_eq [redis_command $fd EXISTS evil_key] 0 "no key created on corrupt G.LOADCHUNK"

# Empty label rejected; max-depth cap error; PPR node named weighted_seeds not misparsed
assert_err {redis_command $fd G.NODE.SET g1 bad_lbl_node LABELS 1 ""} "invalid argument" "empty label rejected"
assert_err {redis_command $fd G.SUBGRAPH g1 SEEDS 1 alice DEPTH 99} "max-depth" "DEPTH exceeding max-depth rejected"
assert_err {redis_command $fd G.SHORTESTPATH g1 alice db_pg MAX_DEPTH 99} "max-depth" "MAX_DEPTH exceeding max-depth rejected"

assert_eq [redis_command $fd G.NODE.SET ppr_kw weighted_seeds LABELS 1 Entity] 1 "create node named weighted_seeds"
redis_command $fd G.EDGE.ADD ppr_kw weighted_seeds target_n WEIGHTED_SEEDS AUTOCREATE
set ppr_kw_res [redis_command $fd G.PPR ppr_kw SEEDS 1 weighted_seeds TYPES 1 WEIGHTED_SEEDS ITER 5 TOPK 5]
assert_eq [llength $ppr_kw_res] 2 "PPR handles node/type literally named weighted_seeds"
set ppr_kw_w [redis_command $fd G.PPR ppr_kw WEIGHTED_SEEDS SEEDS 1 weighted_seeds 2.0 ITER 5 TOPK 5]
assert_eq [llength $ppr_kw_w] 2 "PPR supports WEIGHTED_SEEDS before SEEDS"

# WRONGTYPE check
assert_eq [redis_command $fd SET str_key hello] "OK" "SET string key"
assert_err {redis_command $fd G.INFO str_key} "WRONGTYPE" "WRONGTYPE on string key"

# 8. Multi-chunk AOF rewrite (> 64 KB graph), EdgeId stability with holes, & Master-Replica PSYNC determinism
for {set k 0} {$k < 600} {incr k} {
  redis_command $fd G.NODE.SET big_g "node_$k" LABELS 1 Entity PROPS 1 payload "long_property_value_for_chunk_testing_$k"
}
for {set k 0} {$k < 599} {incr k} {
  redis_command $fd G.EDGE.ADD big_g "node_$k" "node_[expr {$k + 1}]" NEXT WEIGHT 1.5
}
# Delete low edge IDs to create holes before PSYNC and BGREWRITEAOF
assert_eq [redis_command $fd G.EDGE.DEL big_g 0 1 2] 3 "delete edges 0,1,2 to create holes"
set big_pre_digest [redis_command $fd DEBUG DIGEST-VALUE big_g]

# Verify COPY preserves EdgeId 598 even with holes at 0..2
assert_eq [redis_command $fd COPY big_g big_g_copy] 1 "COPY big_g with holes"
set copy_e598 [redis_command $fd G.EDGE.GET big_g_copy 598]
assert_eq [kv_get $copy_e598 id] 598 "COPY preserves EdgeId 598 despite holes"
redis_command $fd DEL big_g_copy

# Start a replica attached to current server (pid3)
set rport [find_free_port]
set rtmpdir "/tmp/gemini_graph_replica_$rport"
file mkdir $rtmpdir
set rpid [exec $server_bin --port $rport --dir $rtmpdir --save "" --appendonly no --enable-debug-command local \
  --replicaof 127.0.0.1 $port --loadmodule $module_path --loglevel warning >& $rtmpdir/redis.log &]
assert_true [wait_for_server $rport] "start replica"

# Issue live replicated commands: mutate high EdgeId 598 after holes, plus wall-clock timestamps (*)
assert_eq [redis_command $fd G.EDGE.SET big_g 598 WEIGHT 4.25] "OK" "mutate EdgeId 598 on master with holes"
set big_pre_digest [redis_command $fd DEBUG DIGEST-VALUE big_g]
set re0 [redis_command $fd G.EDGE.ADD repl_g u1 p1 WORKS_ON VALID_FROM * AUTOCREATE]
after 5
set re1 [redis_command $fd G.EDGE.SUPERSEDE repl_g $re0 u1 p2 WORKS_ON AUTOCREATE]
after 5
redis_command $fd G.EDGE.EXPIRE repl_g $re1

# Wait deterministically for replica to finish full PSYNC and apply all writes
set synced 0
for {set attempt 0} {$attempt < 50} {incr attempt} {
  if {[redis_command $fd WAIT 1 100] >= 1} {
    set synced 1
    break
  }
  after 100
}
assert_true $synced "replica synced via PSYNC"

set rfd [redis_connect 127.0.0.1 $rport]
set m_big_d [redis_command $fd DEBUG DIGEST-VALUE big_g]
set r_big_d [redis_command $rfd DEBUG DIGEST-VALUE big_g]
assert_eq $r_big_d $m_big_d "replica big_g digest matches master"
set r_e598 [redis_command $rfd G.EDGE.GET big_g 598]
assert_eq [kv_get $r_e598 weight] "4.25" "replica preserved EdgeId 598 and applied incremental G.EDGE.SET"

set m_repl_d [redis_command $fd DEBUG DIGEST-VALUE repl_g]
set r_repl_d [redis_command $rfd DEBUG DIGEST-VALUE repl_g]
assert_eq $r_repl_d $m_repl_d "replica repl_g digest matches master (deterministic timestamps)"

close $rfd
catch {exec kill $rpid}
after 150
file delete -force $rtmpdir

# Trigger multi-chunk BGREWRITEAOF on big_g, then issue incremental G.EDGE.SET on EdgeId 598, and restart from AOF
assert_eq [redis_command $fd BGREWRITEAOF] "Background append only file rewriting started" "multi-chunk BGREWRITEAOF"
after 600
assert_eq [redis_command $fd G.EDGE.SET big_g 598 WEIGHT 7.75] "OK" "post-rewrite G.EDGE.SET on EdgeId 598"
set big_pre_digest [redis_command $fd DEBUG DIGEST-VALUE big_g]
close $fd
catch {exec kill $pid3}
after 200

file delete -force $tmpdir/dump.rdb
set pid4 [exec $server_bin --port $port --dir $tmpdir --save "" --appendonly yes --enable-debug-command local \
  --loadmodule $module_path --loglevel warning >& $tmpdir/redis4.log &]
assert_true [wait_for_server $port] "restart from multi-chunk AOF"
set fd [redis_connect 127.0.0.1 $port]
set big_post_digest [redis_command $fd DEBUG DIGEST-VALUE big_g]
assert_eq $big_post_digest $big_pre_digest "multi-chunk AOF reload digest matches"
set aof_e598 [redis_command $fd G.EDGE.GET big_g 598]
assert_eq [kv_get $aof_e598 weight] "7.75" "AOF reload preserved EdgeId 598 and replayed incremental G.EDGE.SET"

close $fd
catch {exec kill $pid4}
after 100
file delete -force $tmpdir

puts "=== gemini-graph TCL Tests: $::passed passed, $::failed failed ==="
if {$::failed > 0} { exit 1 }
exit 0
