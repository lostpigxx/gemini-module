#!/usr/bin/env tclsh
#
# TCL integration tests for the gemini_graph module (Redis 7 & Valkey 9).
# Usage: tclsh graph_test.tcl [path/to/gemini_graph.so]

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
    "#" { return [list "#" $data] }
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

proc write_command {fd args} {
  set cmd "*[llength $args]\r\n"
  foreach arg $args {
    append cmd "\$[string length $arg]\r\n$arg\r\n"
  }
  puts -nonewline $fd $cmd
  flush $fd
}

proc redis_command_typed {fd args} {
  write_command $fd {*}$args
  return [redis_read_reply_typed $fd]
}

proc redis_read_reply_tree {fd} {
  gets $fd line
  set type [string index $line 0]
  set data [string trimright [string range $line 1 end] "\r"]

  switch $type {
    "+" { return [list "+" $data] }
    "-" { error $data }
    ":" { return [list ":" $data] }
    "," { return [list "," $data] }
    "#" { return [list "#" $data] }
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
        lappend result [redis_read_reply_tree $fd]
      }
      return [list "*" $result]
    }
    "%" {
      set count [expr {$data * 2}]
      set result {}
      for {set i 0} {$i < $count} {incr i} {
        lappend result [redis_read_reply_tree $fd]
      }
      return [list "%" $result]
    }
    default {
      error "Unknown reply type: $type ($line)"
    }
  }
}

proc redis_command_tree {fd args} {
  write_command $fd {*}$args
  return [redis_read_reply_tree $fd]
}

proc tree_kv_get {map_node key} {
  set items [lindex $map_node 1]
  for {set i 0} {$i < [llength $items]} {incr i 2} {
    if {[lindex [lindex $items $i] 1] eq $key} {
      return [lindex $items [expr {$i + 1}]]
    }
  }
  return {}
}

proc redis_command {fd args} {
  write_command $fd {*}$args
  return [lindex [redis_read_reply_typed $fd] 1]
}

proc find_free_port {} {
  set s [socket -server {} 0]
  set port [lindex [fconfigure $s -sockname] 2]
  close $s
  return $port
}

proc wait_for_server {port {timeout_ms 10000}} {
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

source [file join [file dirname [info script]] .. .. .. .. ci assert_aof.tcl]

proc stop_server {pid {timeout_ms 10000}} {
  catch {exec kill $pid}
  set start [clock milliseconds]
  while {[clock milliseconds] - $start < $timeout_ms} {
    if {[catch {exec kill -0 $pid}]} {
      return
    }
    after 50
  }
  catch {exec kill -9 $pid}
  after 100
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

set module_path [file normalize [expr {$argc >= 1 ? [lindex $argv 0] : "./build/gemini_graph.so"}]]
set server_bin [expr {[info exists ::env(VALKEY_SERVER_BIN)] ? $::env(VALKEY_SERVER_BIN) : ([info exists ::env(REDIS_SERVER)] ? $::env(REDIS_SERVER) : "valkey-server")}]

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
redis_command $fd G.NODE.SET exact a PROPS 1 price 1.10 STRING_PROPS 4 zip 007 flag true huge 18446744073709551617 nil null
set edge [redis_command $fd G.EDGE.ADD exact a b T STRING_PROPS 1 code 1e3 AUTOCREATE]
redis_command $fd G.EDGE.SET exact $edge STRING_PROPS 1 phone +8613800000000
set next [redis_command $fd G.EDGE.SUPERSEDE exact $edge a b T STRING_PROPS 1 price 1.10]
redis_command $fd RESTORE recovered 0 [redis_command $fd DUMP exact]
set props [kv_get [redis_command $fd G.NODE.GET recovered a] props]
foreach {k v} {zip 007 flag true huge 18446744073709551617 nil null price 1.1} {
  assert_eq [kv_get $props $k] $v "preserve node property $k"
}
set props [kv_get [redis_command $fd G.EDGE.GET recovered $edge] props]
assert_eq [kv_get $props code] 1e3 "literal exponent"
assert_eq [kv_get $props phone] +8613800000000 "phone bytes"
set props [kv_get [redis_command $fd G.EDGE.GET recovered $next] props]
assert_eq [kv_get $props price] 1.10 "literal price"
redis_command $fd DEL exact recovered

assert_eq [redis_command $fd G.NODE.SET g1 alice LABELS 2 Person Engineer PROPS 2 name Alice age 30] 1 "create alice"
assert_eq [redis_command $fd G.NODE.EXISTS g1 alice] 1 "alice exists"
assert_eq [redis_command $fd G.NODE.SET g1 alice LABELS 1 Lead PROPS 1 age 31] 0 "upsert alice"
assert_err {redis_command $fd G.NODE.SET g1 alice NX} "GNODEEXISTS" "NX fails on existing with typed prefix"
assert_err {redis_command $fd G.NODE.SET g1 nobody XX} "GNODENOTFOUND" "XX fails on missing with typed prefix"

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

set replacement [redis_command $fd G.EDGE.GET g1 $e1]
assert_true [expr {[kv_get $replacement created_at] > 2000}] "creation time independent from AT"
assert_err {redis_command $fd G.EDGE.SUPERSEDE g1 $e0 alice proj_c WORKS_ON AT 3000 AUTOCREATE} "GSUPERSEDED" "reject repeated supersede with typed prefix"
set old_e [redis_command $fd G.EDGE.GET g1 $e0]
assert_eq [kv_get $old_e valid_to] 2000 "old edge expired at 2000"
assert_eq [kv_get $old_e superseded_by] $e1 "old edge superseded_by new"

foreach cmd {NODE.GET NODE.SET EDGE.ADD EDGE.SET EDGE.EXPIRE EDGE.SUPERSEDE NEIGHBORS DEGREE INFO} {
  set flags [lindex [redis_command $fd COMMAND INFO G.$cmd] 0 2]
  assert_true [expr {"module" in $flags && "fast" ni $flags}] "G.$cmd omits fast flag"
}
set future 4102444800000
set open_edge [redis_command $fd G.EDGE.ADD windows a b R VALID_FROM $future CREATED_AT * AUTOCREATE]
redis_command $fd G.EDGE.ADD windows a c R VALID_TO $future AUTOCREATE
set ending [redis_command $fd G.EDGE.ADD windows a d R AUTOCREATE]
redis_command $fd G.EDGE.EXPIRE windows $ending AT $future
assert_eq [kv_get [lindex [redis_command $fd G.NEIGHBORS windows a] 0] node] b "CURRENT includes future starts"
assert_eq [redis_command $fd G.DEGREE windows a] 1 "CURRENT excludes future ends immediately"
assert_eq [redis_command $fd G.DEGREE windows a AT [expr {$future - 1}]] 2 "AT before window boundary"
assert_eq [redis_command $fd G.DEGREE windows a AT $future] 1 "AT uses half-open windows"
assert_eq [kv_get [redis_command $fd G.INFO windows] expired_edge_count] 2 "INFO counts finite ends"
redis_command $fd G.EDGE.DEL windows $open_edge
assert_eq [redis_command $fd G.EDGE.ADD windows a e R AUTOCREATE] $open_edge "deleted edge ID reused"
redis_command $fd DEL windows

# Report #104. A rejected update cannot change another field or invalidate WATCH.
set peer [redis_connect 127.0.0.1 $port]
redis_command $peer WATCH g1 absent
assert_err {redis_command $fd G.EDGE.SET g1 $e0 VALID_TO 9223372036854775807 WEIGHT 3} "invalid temporal" "no reopen"
assert_err {redis_command $fd G.EDGE.SET g1 $e1 VALID_FROM 1999} "invalid temporal" "no overlapping start"
assert_err {redis_command $fd G.EDGE.EXPIRE g1 $e0 AT 2001} "invalid temporal" "no overlapping expiry"
assert_eq [redis_command $fd G.EDGE.GET g1 $e0] $old_e "rejected write preserves edge"
assert_err {redis_command $fd G.NODE.SET absent ""} "invalid argument" "invalid create"
assert_err {redis_command $fd G.NODE.SET g1 alice NX} "already exists" "failed NX"
redis_command $fd G.NODE.SET g1 alice LABELS 1 Person PROPS 2 age 32 age 31
redis_command $fd G.NODE.DEL g1 missing
redis_command $fd G.EDGE.DEL g1 999
redis_command $fd G.EDGE.SET g1 $e0 WEIGHT 1 REPLACE_PROPS PROPS 1 role dev
redis_command $fd G.EDGE.EXPIRE g1 $e0 AT 2000
redis_command $peer MULTI
redis_command $peer PING
assert_eq [redis_command $peer EXEC] PONG "failed or unchanged writes preserve WATCH"
redis_command $peer WATCH g1
redis_command $fd G.NODE.SET g1 bob PROPS 1 name Robert
redis_command $peer MULTI
redis_command $peer PING
assert_eq [redis_command $peer EXEC] "(nil)" "actual update invalidates WATCH"
close $peer

assert_err {redis_command $fd G.NODES g1 LABEL ""} "invalid LABEL" "empty label cannot scan everything"
foreach n {x a b c} { redis_command $fd G.NODE.SET page $n LABELS 1 Entity }
set scan [redis_command $fd G.NODES page LABEL Entity COUNT 2]
redis_command $fd G.NODE.DEL page x
set scan [redis_command $fd G.NODES page LABEL Entity COUNT 2 CURSOR [lindex $scan 0]]
assert_eq [lindex $scan 1] {b c} "deleting an earlier label entry preserves surviving entries"
redis_command $fd DEL page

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

# G.SUBGRAPH COMPACT returns [src, dst, type] 3-element arrays for edges
set sub_compact [redis_command $fd G.SUBGRAPH g1 SEEDS 1 alice DEPTH 2 DIR OUT COMPACT]
assert_eq [llength [kv_get $sub_compact nodes]] 4 "COMPACT subgraph has 4 nodes"
set compact_edges [kv_get $sub_compact edges]
assert_eq [llength $compact_edges] [llength [kv_get $sub edges]] "COMPACT subgraph edge count matches"
foreach ce $compact_edges {
  assert_eq [llength $ce] 3 "COMPACT edge is 3-element (src dst type) array"
}
assert_eq [lindex $compact_edges 0] {alice proj_b WORKS_ON} "COMPACT first edge is alice->proj_b WORKS_ON"
assert_eq [kv_get $sub_compact truncated] 0 "COMPACT not truncated"

foreach cap {0 1} {
  set sub [redis_command $fd G.SUBGRAPH g1 SEEDS 3 alice alice proj_b DIR BOTH MAX_NODES $cap WITH_PROPS]
  assert_eq [llength [kv_get $sub nodes]] $cap "seed cap $cap"
  assert_eq [kv_get $sub truncated] 1 "seed truncation reported"
  assert_eq [kv_get $sub edges] {} "no edge to excluded seed"
}
redis_command $fd G.EDGE.ADD heavy a b R WEIGHT 1e308 AUTOCREATE
redis_command $fd G.EDGE.ADD heavy b c R WEIGHT 1e308 AUTOCREATE
assert_err {redis_command $fd G.SHORTESTPATH heavy a c WEIGHTED} "GOVERFLOW" "unrepresentable shortest path with typed prefix"
redis_command $fd DEL heavy
assert_true [expr {[string first "persistence_counter_scope:process_local_key_callbacks" \
    [redis_command $fd INFO GeminiGraph]] >= 0}] "INFO states persistence scope"

set sp_uw [redis_command $fd G.SHORTESTPATH g1 proj_b db_pg]
assert_eq [kv_get $sp_uw found] 1 "unweighted path found"
assert_eq [kv_get $sp_uw length] 1 "unweighted path length 1"

set sp_w [redis_command $fd G.SHORTESTPATH g1 proj_b db_pg WEIGHTED]
assert_eq [kv_get $sp_w found] 1 "weighted path found"
assert_eq [kv_get $sp_w length] 2 "weighted path length 2"
assert_eq [kv_get $sp_w total_weight] "3" "weighted total_weight 3"

set ppr [redis_command $fd G.PPR g1 SEEDS 1 alice 1.0 WEIGHTED_SEEDS ITER 20 TOPK 5 EXCLUDE_SEEDS]
assert_eq [llength $ppr] 3 "PPR returns 3 reachable nodes"
assert_eq [kv_get [lindex $ppr 0] node] "proj_b" "PPR top-1 is proj_b"
assert_true [expr {[kv_get [lindex $ppr 0] score] > 0.0}] "PPR top-1 score > 0"

# 3b. RESP3 Native Types (Bool, Double, Map) verification on a dedicated RESP3 connection
set fd3 [redis_connect 127.0.0.1 $port]
redis_command $fd3 HELLO 3
set sp3 [redis_command_tree $fd3 G.SHORTESTPATH g1 proj_b db_pg WEIGHTED]
assert_eq [lindex $sp3 0] "%" "RESP3 G.SHORTESTPATH is Map"
assert_eq [tree_kv_get $sp3 found] [list "#" "t"] "RESP3 G.SHORTESTPATH found is Bool true"
assert_eq [lindex [tree_kv_get $sp3 total_weight] 0] "," "RESP3 G.SHORTESTPATH total_weight is Double"
assert_true [expr {[lindex [tree_kv_get $sp3 total_weight] 1] == 3.0}] "RESP3 total_weight value == 3.0"
set sp3_miss [redis_command_tree $fd3 G.SHORTESTPATH g1 db_pg alice]
assert_eq [tree_kv_get $sp3_miss found] [list "#" "f"] "RESP3 G.SHORTESTPATH miss found is Bool false"

set sub3 [redis_command_tree $fd3 G.SUBGRAPH g1 SEEDS 1 alice DEPTH 2 DIR OUT]
assert_eq [tree_kv_get $sub3 truncated] [list "#" "f"] "RESP3 G.SUBGRAPH truncated is Bool false"
set sub3_edges [lindex [tree_kv_get $sub3 edges] 1]
assert_eq [lindex [tree_kv_get [lindex $sub3_edges 0] weight] 0] "," "RESP3 G.SUBGRAPH edge weight is Double"
set sub3_trunc [redis_command_tree $fd3 G.SUBGRAPH g1 SEEDS 1 alice DEPTH 2 DIR OUT MAX_NODES 1]
assert_eq [tree_kv_get $sub3_trunc truncated] [list "#" "t"] "RESP3 G.SUBGRAPH truncated is Bool true"
set sub3_empty [redis_command_tree $fd3 G.SUBGRAPH no_such_graph SEEDS 1 alice]
assert_eq [tree_kv_get $sub3_empty truncated] [list "#" "f"] "RESP3 G.SUBGRAPH missing key truncated is Bool false"

set nbr3 [redis_command_tree $fd3 G.NEIGHBORS g1 alice DIR OUT]
assert_eq [lindex [lindex [lindex $nbr3 1] 0] 0] "%" "RESP3 G.NEIGHBORS item is Map"
assert_eq [lindex [tree_kv_get [lindex [lindex $nbr3 1] 0] weight] 0] "," "RESP3 G.NEIGHBORS weight is Double"

set edge3 [redis_command_tree $fd3 G.EDGE.GET g1 $e1]
assert_eq [lindex [tree_kv_get $edge3 weight] 0] "," "RESP3 G.EDGE.GET weight is Double"

set ppr3 [redis_command_tree $fd3 G.PPR g1 SEEDS 1 alice 1.0 WEIGHTED_SEEDS ITER 20 TOPK 5 EXCLUDE_SEEDS]
set ppr3_first [lindex [lindex $ppr3 1] 0]
assert_eq [lindex $ppr3_first 0] "%" "RESP3 G.PPR item is Map"
assert_eq [lindex [tree_kv_get $ppr3_first node] 1] "proj_b" "RESP3 G.PPR top-1 node is proj_b"
assert_eq [lindex [tree_kv_get $ppr3_first score] 0] "," "RESP3 G.PPR score is Double"
close $fd3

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
stop_server $pid

set pid2 [exec $server_bin --port $port --dir $tmpdir --save "" --appendonly no --enable-debug-command local \
  --loadmodule $module_path --loglevel warning >& $tmpdir/redis2.log &]
assert_true [wait_for_server $port] "restart after RDB SAVE"
set fd [redis_connect 127.0.0.1 $port]
set post_digest [redis_command $fd DEBUG DIGEST-VALUE g1]
assert_eq $post_digest $pre_digest "digest identical after RDB reload"

# 6. Command-based AOF rewrite and G.LOADCHUNK replay
redis_command $fd CONFIG SET aof-use-rdb-preamble no
assert_eq [redis_command $fd CONFIG SET appendonly yes] "OK" "enable AOF"
WaitForAof $fd 15000
assert_eq [RewriteAof $fd 15000] "Background append only file rewriting started" "BGREWRITEAOF"
assert_aof_chunks $tmpdir G.LOADCHUNK g1 1
# Split within a binary string. Mixing either half of two valid graphs
# would still decode, so verify the entire value before and after AOF replay.
proc graph_chunks {value} {
  set head [binary format iiiiii 0x52474D47 1 1 1 0 0]
  append head [binary format ia*ia*iiici 1 p 1 n 0 1 0 4 [string length $value]]
  return [list $head [string range $value 0 39999] [string range $value 40000 end]]
}
set data_a [string repeat "a\x00" 40000]
set data_b [string repeat "b\xff" 40000]
lassign [graph_chunks $data_a] header a1 a2
lassign [graph_chunks $data_b] header b1 b2
set peer [redis_connect 127.0.0.1 $port]
redis_command $fd G.NODE.SET upload original
redis_command $peer WATCH upload
redis_command $fd G.LOADCHUNK upload 0 2 $header$a1
assert_err {redis_command $peer G.LOADCHUNK upload 0 2 $header$b1} "another client" "reject second client"
assert_err {redis_command $peer G.LOADCHUNK upload 1 2 $b2} "another client" "reject second client tail"
assert_err {redis_command $peer G.LOADCHUNK upload 0 1 $header$b1$b2} "another client" "reject single chunk override"
assert_eq [redis_command $fd G.NODE.EXISTS upload original] 1 "incomplete transfer preserves key"
redis_command $peer MULTI
redis_command $peer PING
assert_eq [redis_command $peer EXEC] PONG "staging does not invalidate WATCH"
redis_command $peer WATCH upload
redis_command $fd G.LOADCHUNK upload 1 2 $a2
redis_command $peer MULTI
redis_command $peer PING
assert_eq [redis_command $peer EXEC] "(nil)" "finished transfer invalidates WATCH"
close $peer
redis_command $fd G.LOADCHUNK upload 0 2 $header$a1
assert_err {redis_command $fd G.LOADCHUNK upload 0 2 $header$b1} "conflicting" "invalidate same-client conflict"
assert_err {redis_command $fd G.LOADCHUNK upload 1 2 $b2} "out-of-order" "conflicting tail cannot commit"
assert_err {redis_command $fd G.LOADCHUNK upload 0 1 invalid} "corrupt" "invalid replacement"
assert_true [expr {[kv_get [kv_get [redis_command $fd G.NODE.GET upload n] props] p] eq $data_a}] "exact upload"
redis_command $fd G.LOADCHUNK changes_type 0 2 $header$a1
redis_command $fd HSET changes_type text original
assert_err {redis_command $fd G.LOADCHUNK changes_type 1 2 $a2} "WRONGTYPE" "target changed during upload"
assert_err {redis_command $fd G.LOADCHUNK changes_type 0 2 $header$a1} "WRONGTYPE" "reject hash at start"
assert_err {redis_command $fd G.LOADCHUNK changes_type 0 1 $header$a1$a2} "WRONGTYPE" "reject single chunk on hash"
assert_eq [redis_command $fd HGET changes_type text] original "hash preserved"
# A conflicting chunk 0 must still cancel the in-flight stage even if the key temporarily holds another type.
redis_command $fd G.LOADCHUNK conflict_foreign 0 2 $header$a1
redis_command $fd HSET conflict_foreign p temp
assert_err {redis_command $fd G.LOADCHUNK conflict_foreign 0 2 $header$b1} "conflicting" "conflict cancels stage over temporary hash"
redis_command $fd DEL conflict_foreign
assert_err {redis_command $fd G.LOADCHUNK conflict_foreign 1 2 $b2} "out-of-order" "tail after conflict over temporary hash rejected"
assert_eq [redis_command $fd EXISTS conflict_foreign] 0 "key remains absent after cancelled conflict"

# Recover the current incremental command after the rewritten base.
redis_command $fd G.EDGE.ADD chain a b R CREATED_AT 10 AUTOCREATE
redis_command $fd G.EDGE.SUPERSEDE chain 0 a c R AT 20 AUTOCREATE
set created [kv_get [redis_command $fd G.EDGE.GET chain 1] created_at]
close $fd
stop_server $pid2

# Simulate valid commands emitted before the stricter write checks.
set fixture [open [ActiveAofBase $tmpdir] ab]
write_command $fixture SELECT 0
write_command $fixture HSET legacy_hash text previous
write_command $fixture G.LOADCHUNK legacy_hash 0 2 $header$b1
write_command $fixture G.LOADCHUNK legacy_hash 1 2 $b2
write_command $fixture G.EDGE.ADD legacy a b R VALID_FROM 1 CREATED_AT 2 PROPS 1 role previous AUTOCREATE
write_command $fixture G.EDGE.SUPERSEDE legacy 0 a c R AT 20 CREATED_AT 3 PROPS 1 role current AUTOCREATE
write_command $fixture G.EDGE.SET legacy 1 VALID_FROM 15
write_command $fixture G.EDGE.EXPIRE legacy 0 AT 25
close $fixture

file delete -force $tmpdir/dump.rdb
set pid3 [exec $server_bin --port $port --dir $tmpdir --save "" --appendonly yes --aof-use-rdb-preamble no --enable-debug-command local \
  --loadmodule $module_path --loglevel warning >& $tmpdir/redis3.log &]
assert_true [wait_for_server $port] "restart from AOF"
set fd [redis_connect 127.0.0.1 $port]
assert_eq [kv_get [redis_command $fd G.EDGE.GET chain 1] created_at] $created "AOF preserves creation time"
assert_err {redis_command $fd G.EDGE.SUPERSEDE chain 0 a d R AT 30} "not current" "replacement remains strict"
assert_true [expr {[kv_get [kv_get [redis_command $fd G.NODE.GET upload n] props] p] eq $data_a}] "AOF exact upload"
assert_true [expr {[kv_get [kv_get [redis_command $fd G.NODE.GET legacy_hash n] props] p] eq $data_b}] "legacy replace"
assert_eq [redis_command $fd G.DEGREE legacy a AT 22] 2 "legacy overlapping windows recover"
assert_err {redis_command $fd G.EDGE.EXPIRE legacy 0 AT 26} "invalid temporal" "live overlap rejected"
set legacy_edges [list [redis_command $fd G.EDGE.GET legacy 0] [redis_command $fd G.EDGE.GET legacy 1]]
assert_eq [kv_get [lindex $legacy_edges 0] superseded_by] 1 "legacy successor link"
foreach id {0 1} dst {b c} role {previous current} {
  set edge [lindex $legacy_edges $id]
  assert_eq [kv_get $edge dst] $dst "legacy edge $id destination"
  assert_eq [kv_get [kv_get $edge props] role] $role "legacy edge $id property"
}
redis_command $fd COPY legacy legacy_copy
foreach id {0 1} {
  assert_eq [redis_command $fd G.EDGE.GET legacy_copy $id] [lindex $legacy_edges $id] "COPY edge $id and successor"
}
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
assert_err {redis_command $fd G.SUBGRAPH g1 SEEDS 1 alice DEPTH 99} "GDEPTHLIMIT" "DEPTH exceeding max-depth rejected with typed prefix"
assert_err {redis_command $fd G.SHORTESTPATH g1 alice db_pg MAX_DEPTH 99} "GDEPTHLIMIT" "MAX_DEPTH exceeding max-depth rejected with typed prefix"

assert_eq [redis_command $fd G.NODE.SET ppr_kw weighted_seeds LABELS 1 Entity] 1 "create node named weighted_seeds"
redis_command $fd G.EDGE.ADD ppr_kw weighted_seeds target_n WEIGHTED_SEEDS AUTOCREATE
set ppr_kw_res [redis_command $fd G.PPR ppr_kw SEEDS 1 weighted_seeds TYPES 1 WEIGHTED_SEEDS ITER 5 TOPK 5]
assert_eq [llength $ppr_kw_res] 2 "PPR handles node/type literally named weighted_seeds"
set ppr_kw_w [redis_command $fd G.PPR ppr_kw WEIGHTED_SEEDS SEEDS 1 weighted_seeds 2.0 ITER 5 TOPK 5]
assert_eq [llength $ppr_kw_w] 2 "PPR supports WEIGHTED_SEEDS before SEEDS"

redis_command $fd G.NODE.SET ppr_kw 1
set rows [redis_command $fd G.PPR ppr_kw SEEDS 2 weighted_seeds target_n TYPES 1 WEIGHTED_SEEDS ITER 1]
assert_eq [llength $rows] 2 "multiple unweighted seeds with keyword type"
assert_err {redis_command $fd G.PPR ppr_kw SEEDS 2 weighted_seeds 1 TYPES 1 WEIGHTED_SEEDS ITER 1} \
    "ambiguous" "two parses"
set rows [redis_command $fd G.PPR ppr_kw TYPES 1 WEIGHTED_SEEDS SEEDS 2 weighted_seeds 1 ITER 1]
assert_eq [llength $rows] 3 "literal type and numeric seed disambiguated"
set rows [redis_command $fd G.PPR ppr_kw WEIGHTED_SEEDS SEEDS 2 weighted_seeds 1 TYPES 1 ITER 1]
assert_eq [llength $rows] 2 "weighted marker disambiguates numeric weights"
assert_err {redis_command $fd G.PPR ppr_kw SEEDS 2 weighted_seeds target_n WEIGHTED_SEEDS} \
    "invalid SEEDS" "weights required"
assert_err {redis_command $fd G.PPR ppr_kw SEEDS 1 1 SEEDS 1 1} "repeated" "reject repeated seeds"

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
catch {redis_command $fd CONFIG SET repl-diskless-sync-delay 0}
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
set replica_prop [kv_get [kv_get [redis_command $rfd G.NODE.GET upload n] props] p]
assert_true [expr {$replica_prop eq $data_a}] "full sync preserves complete binary upload"
redis_command $fd G.LOADCHUNK upload 0 2 $header$b1
redis_command $fd G.LOADCHUNK upload 1 2 $b2
assert_eq [redis_command $fd WAIT 1 5000] 1 "incremental upload replicated"
set replica_prop [kv_get [kv_get [redis_command $rfd G.NODE.GET upload n] props] p]
assert_true [expr {$replica_prop eq $data_b}] "incremental sync preserves complete binary upload"
foreach id {0 1} {
  assert_eq [redis_command $rfd G.EDGE.GET legacy $id] [lindex $legacy_edges $id] "PSYNC edge $id and successor"
}
set m_big_d [redis_command $fd DEBUG DIGEST-VALUE big_g]
set r_big_d [redis_command $rfd DEBUG DIGEST-VALUE big_g]
assert_eq $r_big_d $m_big_d "replica big_g digest matches master"
set r_e598 [redis_command $rfd G.EDGE.GET big_g 598]
assert_eq [kv_get $r_e598 weight] "4.25" "replica preserved EdgeId 598 and applied incremental G.EDGE.SET"

set m_repl_d [redis_command $fd DEBUG DIGEST-VALUE repl_g]
set r_repl_d [redis_command $rfd DEBUG DIGEST-VALUE repl_g]
assert_eq $r_repl_d $m_repl_d "replica repl_g digest matches master (deterministic timestamps)"

close $rfd
stop_server $rpid
file delete -force $rtmpdir

# Trigger multi-chunk BGREWRITEAOF on big_g, then issue incremental G.EDGE.SET on EdgeId 598, and restart from AOF
WaitForAof $fd 15000
assert_eq [RewriteAof $fd 15000] "Background append only file rewriting started" "multi-chunk BGREWRITEAOF"
assert_aof_chunks $tmpdir G.LOADCHUNK big_g 2
assert_eq [redis_command $fd G.EDGE.SET big_g 598 WEIGHT 7.75] "OK" "post-rewrite G.EDGE.SET on EdgeId 598"
set big_pre_digest [redis_command $fd DEBUG DIGEST-VALUE big_g]
close $fd
stop_server $pid3

file delete -force $tmpdir/dump.rdb
set pid4 [exec $server_bin --port $port --dir $tmpdir --save "" --appendonly yes --aof-use-rdb-preamble no --enable-debug-command local \
  --loadmodule $module_path --loglevel warning >& $tmpdir/redis4.log &]
assert_true [wait_for_server $port] "restart from multi-chunk AOF"
set fd [redis_connect 127.0.0.1 $port]
foreach id {0 1} {
  assert_eq [redis_command $fd G.EDGE.GET legacy $id] [lindex $legacy_edges $id] "AOF edge $id and successor"
}
set big_post_digest [redis_command $fd DEBUG DIGEST-VALUE big_g]
assert_eq $big_post_digest $big_pre_digest "multi-chunk AOF reload digest matches"
set aof_e598 [redis_command $fd G.EDGE.GET big_g 598]
assert_eq [kv_get $aof_e598 weight] "7.75" "AOF reload preserved EdgeId 598 and replayed incremental G.EDGE.SET"

# 9. CONFIG GET/SET, SWAPDB + Chunk Staging, G.LOADCHUNK edge cases
foreach {cfg_name def_val new_val} {
  GeminiGraph.max-depth 10 12
  GeminiGraph.default-max-nodes 1000 2000
  GeminiGraph.default-max-edges 5000 6000
  GeminiGraph.ppr-max-iters 50 60
} {
  set cur_cfg [redis_command $fd CONFIG GET $cfg_name]
  assert_eq [lindex $cur_cfg 1] $def_val "CONFIG GET $cfg_name default"
  assert_eq [redis_command $fd CONFIG SET $cfg_name $new_val] "OK" "CONFIG SET $cfg_name"
  set upd_cfg [redis_command $fd CONFIG GET $cfg_name]
  assert_eq [lindex $upd_cfg 1] $new_val "CONFIG GET $cfg_name updated"
  assert_eq [redis_command $fd CONFIG SET $cfg_name $def_val] "OK" "CONFIG SET $cfg_name restore"
}
assert_err {redis_command $fd CONFIG SET GeminiGraph.max-depth 0} "ERR" "CONFIG SET max-depth out of range"

# G.LOADCHUNK error paths & multi-chunk assembly & SWAPDB staging migration
assert_err {redis_command $fd G.LOADCHUNK lc_key 0 0 "x"} "invalid chunk_idx" "LOADCHUNK total=0 rejected"
assert_err {redis_command $fd G.LOADCHUNK lc_key 2 2 "x"} "invalid chunk_idx" "LOADCHUNK idx>=total rejected"
assert_err {redis_command $fd G.LOADCHUNK lc_key bad 1 "x"} "invalid chunk_idx" "LOADCHUNK bad idx rejected"
assert_err {redis_command $fd G.LOADCHUNK lc_key 1 2 "x"} "out-of-order" "LOADCHUNK out-of-order without chunk 0"
assert_err {redis_command $fd G.LOADCHUNK lc_key 0} "wrong number of arguments" "LOADCHUNK wrong arity"

# Build a minimal valid 24-byte empty GMGR v1 graph payload (magic, ver=1, syms=0, nodes=0, edges=0, slots=0)
set valid_empty_graph [binary format iiiiii 0x52474D47 1 0 0 0 0]
set part1 [string range $valid_empty_graph 0 11]
set part2 [string range $valid_empty_graph 12 23]

# Start 2-chunk transfer in DB 0, test mismatched total_chunks, then SWAPDB 0 1 and finish in DB 1!
assert_eq [redis_command $fd G.LOADCHUNK swap_lc 0 2 $part1] "OK" "LOADCHUNK chunk 0/2 in DB 0"
assert_err {redis_command $fd G.LOADCHUNK swap_lc 1 3 $part2} "out-of-order" "LOADCHUNK mismatched total rejected"
assert_eq [redis_command $fd SWAPDB 0 1] "OK" "SWAPDB 0 1 with active chunk staging"
assert_eq [redis_command $fd SELECT 1] "OK" "SELECT 1"
assert_eq [redis_command $fd G.LOADCHUNK swap_lc 1 2 $part2] "OK" "LOADCHUNK chunk 1/2 succeeds in DB 1 after SWAPDB"
assert_eq [redis_command $fd EXISTS swap_lc] 1 "swap_lc created in DB 1"
# Re-send chunk 0/2 to exercise staging overwrite + FLUSHDB cleanup
assert_eq [redis_command $fd G.LOADCHUNK stale_lc 0 2 $part1] "OK" "LOADCHUNK stale chunk 0/2 in DB 1"
assert_eq [redis_command $fd G.LOADCHUNK stale_lc 0 2 $part1] "OK" "LOADCHUNK overwrite chunk 0/2 in DB 1"
assert_eq [redis_command $fd FLUSHDB] "OK" "FLUSHDB DB 1 clears staging"
assert_err {redis_command $fd G.LOADCHUNK stale_lc 1 2 $part2} "out-of-order" "stale staging cleared by FLUSHDB"
assert_eq [redis_command $fd SELECT 0] "OK" "SELECT 0"
assert_eq [redis_command $fd SWAPDB 0 1] "OK" "SWAPDB 0 1 restore"

# 10. Comprehensive command options & negative/error branch coverage
assert_eq [redis_command $fd SET str_key hello] "OK" "re-create str_key for WRONGTYPE tests"
assert_eq [redis_command $fd G.NODE.SET cov_g n1 LABELS 2 Person VIP PROPS 2 name Alice score 10] 1 "cov_g n1"
assert_eq [redis_command $fd G.NODE.SET cov_g n1 REPLACE_PROPS PROPS 1 name Alicia] 0 "G.NODE.SET REPLACE_PROPS"
assert_eq [redis_command $fd G.NODE.SET cov_g n2 LABELS 1 Service PROPS 1 active true] 1 "cov_g n2"
assert_eq [redis_command $fd G.NODE.SET cov_g n3 LABELS 1 Person] 1 "cov_g n3"
set ce0 [redis_command $fd G.EDGE.ADD cov_g n1 n2 CALLS WEIGHT 2.0 VALID_FROM 100 VALID_TO 500 PROPS 1 env prod]
set ce1 [redis_command $fd G.EDGE.ADD cov_g n1 n2 OWNS WEIGHT 1.0 VALID_FROM 100]
set ce2 [redis_command $fd G.EDGE.ADD cov_g n2 n3 OWNS WEIGHT 1.5]

# G.DEGREE: DIR IN / OUT / BOTH, TYPES (hit & miss), AT (ts / ALL / CURRENT), missing key/node, errors
assert_eq [redis_command $fd G.DEGREE cov_g n1 DIR OUT] 1 "G.DEGREE OUT current"
assert_eq [redis_command $fd G.DEGREE cov_g n1 DIR OUT AT ALL] 2 "G.DEGREE OUT AT ALL"
assert_eq [redis_command $fd G.DEGREE cov_g n1 DIR OUT AT 200] 2 "G.DEGREE OUT AT 200"
assert_eq [redis_command $fd G.DEGREE cov_g n1 DIR OUT AT CURRENT] 1 "G.DEGREE OUT AT CURRENT"
assert_eq [redis_command $fd G.DEGREE cov_g n2 DIR IN AT ALL] 2 "G.DEGREE IN AT ALL"
assert_eq [redis_command $fd G.DEGREE cov_g n2 DIR BOTH AT CURRENT] 2 "G.DEGREE BOTH current"
assert_eq [redis_command $fd G.DEGREE cov_g n1 DIR OUT TYPES 1 OWNS] 1 "G.DEGREE TYPES hit"
assert_eq [redis_command $fd G.DEGREE cov_g n1 DIR OUT TYPES 1 NO_SUCH_TYPE] 0 "G.DEGREE TYPES miss"
assert_eq [redis_command $fd G.DEGREE cov_g missing_node] 0 "G.DEGREE missing node"
assert_eq [redis_command $fd G.DEGREE no_such_key n1] 0 "G.DEGREE missing key"
assert_err {redis_command $fd G.DEGREE str_key n1} "WRONGTYPE" "G.DEGREE WRONGTYPE"
assert_err {redis_command $fd G.DEGREE cov_g n1 DIR BAD} "invalid DIR" "G.DEGREE invalid DIR"
assert_err {redis_command $fd G.DEGREE cov_g n1 TYPES 5 a} "invalid TYPES" "G.DEGREE invalid TYPES"
assert_err {redis_command $fd G.DEGREE cov_g n1 AT nope} "invalid AT" "G.DEGREE invalid AT"
assert_err {redis_command $fd G.DEGREE cov_g n1 BOGUS} "syntax error" "G.DEGREE syntax error"
assert_err {redis_command $fd G.DEGREE cov_g} "wrong number of arguments" "G.DEGREE wrong arity"

# G.EDGE.SET: REPLACE_PROPS, errors
assert_eq [redis_command $fd G.EDGE.SET cov_g $ce1 WEIGHT 2.5 REPLACE_PROPS PROPS 1 owner bob] "OK" "G.EDGE.SET REPLACE_PROPS"
assert_err {redis_command $fd G.EDGE.SET cov_g $ce1 WEIGHT -1} "invalid weight" "G.EDGE.SET negative weight"
assert_err {redis_command $fd G.EDGE.SET cov_g $ce1 PROPS 3 k1} "invalid PROPS" "G.EDGE.SET invalid PROPS"
assert_err {redis_command $fd G.EDGE.SET cov_g $ce1 BOGUS} "syntax error" "G.EDGE.SET syntax error"
assert_err {redis_command $fd G.EDGE.SET cov_g bad_id WEIGHT 1} "invalid edge_id" "G.EDGE.SET bad id"
assert_err {redis_command $fd G.EDGE.SET cov_g 9999 WEIGHT 1} "GEDGENOTFOUND" "G.EDGE.SET missing edge with typed prefix"
assert_err {redis_command $fd G.EDGE.SET no_such_key 0 WEIGHT 1} "GEDGENOTFOUND" "G.EDGE.SET missing key with typed prefix"
assert_err {redis_command $fd G.EDGE.SET str_key 0 WEIGHT 1} "WRONGTYPE" "G.EDGE.SET WRONGTYPE"
assert_err {redis_command $fd G.EDGE.SET cov_g} "wrong number of arguments" "G.EDGE.SET wrong arity"

# G.SUBGRAPH: LABELS filter (hit & miss), TYPES, AT, MAX_NODES, MAX_EDGES, DIR IN/BOTH, missing key, errors
set sub_lbl [redis_command $fd G.SUBGRAPH cov_g SEEDS 1 n1 DEPTH 2 DIR OUT LABELS 1 Person]
assert_eq [llength [kv_get $sub_lbl nodes]] 1 "G.SUBGRAPH LABELS Person filters out Service"
set sub_lbl_miss [redis_command $fd G.SUBGRAPH cov_g SEEDS 1 n1 DEPTH 2 LABELS 1 NoSuchLabel]
assert_eq [llength [kv_get $sub_lbl_miss nodes]] 1 "G.SUBGRAPH unknown label keeps only seed"
set sub_opts [redis_command $fd G.SUBGRAPH cov_g SEEDS 1 n2 DEPTH 2 DIR BOTH TYPES 1 OWNS AT ALL MAX_NODES 2 MAX_EDGES 2]
assert_true [expr {[llength [kv_get $sub_opts nodes]] <= 2}] "G.SUBGRAPH MAX_NODES respected"
set sub_miss [redis_command $fd G.SUBGRAPH no_such_key SEEDS 1 n1]
assert_eq [llength [kv_get $sub_miss nodes]] 0 "G.SUBGRAPH missing key returns empty"
assert_err {redis_command $fd G.SUBGRAPH str_key SEEDS 1 n1} "WRONGTYPE" "G.SUBGRAPH WRONGTYPE"
assert_err {redis_command $fd G.SUBGRAPH cov_g DEPTH 2} "SEEDS is required" "G.SUBGRAPH missing SEEDS"
assert_err {redis_command $fd G.SUBGRAPH cov_g SEEDS 1 n1 DIR BAD} "invalid DIR" "G.SUBGRAPH invalid DIR"
assert_err {redis_command $fd G.SUBGRAPH cov_g SEEDS 1 n1 TYPES 2 a} "invalid TYPES" "G.SUBGRAPH invalid TYPES"
assert_err {redis_command $fd G.SUBGRAPH cov_g SEEDS 1 n1 LABELS 2 a} "invalid LABELS" "G.SUBGRAPH invalid LABELS"
assert_err {redis_command $fd G.SUBGRAPH cov_g SEEDS 1 n1 AT nope} "invalid AT" "G.SUBGRAPH invalid AT"
assert_err {redis_command $fd G.SUBGRAPH cov_g SEEDS 1 n1 MAX_NODES bad} "invalid MAX_NODES" "G.SUBGRAPH MAX_NODES bad"
assert_err {redis_command $fd G.SUBGRAPH cov_g SEEDS 1 n1 MAX_EDGES bad} "invalid MAX_EDGES" "G.SUBGRAPH MAX_EDGES bad"
assert_err {redis_command $fd G.SUBGRAPH cov_g SEEDS 1 n1 BOGUS} "syntax error" "G.SUBGRAPH syntax error"

# G.NEIGHBORS, G.SHORTESTPATH, G.PPR options & error paths
set nbr_props [redis_command $fd G.NEIGHBORS cov_g n1 DIR BOTH TYPES 1 OWNS AT CURRENT LIMIT 1 WITH_PROPS]
assert_eq [llength $nbr_props] 1 "G.NEIGHBORS WITH_PROPS + LIMIT + TYPES"
assert_eq [llength [redis_command $fd G.NEIGHBORS no_such_key n1]] 0 "G.NEIGHBORS missing key"
assert_eq [llength [redis_command $fd G.NEIGHBORS cov_g n1 TYPES 1 NO_TYPE]] 0 "G.NEIGHBORS unknown type"
assert_err {redis_command $fd G.NEIGHBORS str_key n1} "WRONGTYPE" "G.NEIGHBORS WRONGTYPE"
assert_err {redis_command $fd G.NEIGHBORS cov_g n1 DIR BAD} "invalid DIR" "G.NEIGHBORS invalid DIR"
assert_err {redis_command $fd G.NEIGHBORS cov_g n1 LIMIT bad} "invalid LIMIT" "G.NEIGHBORS invalid LIMIT"
assert_err {redis_command $fd G.NEIGHBORS cov_g n1 AT bad} "invalid AT" "G.NEIGHBORS invalid AT"
assert_err {redis_command $fd G.NEIGHBORS cov_g n1 BOGUS} "syntax error" "G.NEIGHBORS syntax error"

set sp_miss [redis_command $fd G.SHORTESTPATH no_such_key n1 n3]
assert_eq [kv_get $sp_miss found] 0 "G.SHORTESTPATH missing key"
set sp_in [redis_command $fd G.SHORTESTPATH cov_g n3 n1 DIR IN TYPES 1 OWNS AT ALL MAX_DEPTH 5]
assert_eq [kv_get $sp_in found] 1 "G.SHORTESTPATH DIR IN + TYPES + AT"
assert_err {redis_command $fd G.SHORTESTPATH str_key n1 n3} "WRONGTYPE" "G.SHORTESTPATH WRONGTYPE"
assert_err {redis_command $fd G.SHORTESTPATH cov_g n1 n3 DIR BAD} "invalid DIR" "G.SHORTESTPATH invalid DIR"
assert_err {redis_command $fd G.SHORTESTPATH cov_g n1 n3 TYPES 2 a} "invalid TYPES" "G.SHORTESTPATH invalid TYPES"
assert_err {redis_command $fd G.SHORTESTPATH cov_g n1 n3 AT bad} "invalid AT" "G.SHORTESTPATH invalid AT"
assert_err {redis_command $fd G.SHORTESTPATH cov_g n1 n3 BOGUS} "syntax error" "G.SHORTESTPATH syntax error"

set ppr_miss [redis_command $fd G.PPR no_such_key SEEDS 1 n1]
assert_eq [llength $ppr_miss] 0 "G.PPR missing key"
set ppr_opts [redis_command $fd G.PPR cov_g SEEDS 1 n3 DIR IN TYPES 1 NO_TYPE AT ALL ALPHA 0.5 ITER 5 TOPK 3]
assert_eq [llength $ppr_opts] 1 "G.PPR unknown type retains seed"
assert_err {redis_command $fd G.PPR str_key SEEDS 1 n1} "WRONGTYPE" "G.PPR WRONGTYPE"
assert_err {redis_command $fd G.PPR cov_g ITER 5} "SEEDS is required" "G.PPR missing SEEDS"
assert_err {redis_command $fd G.PPR cov_g SEEDS 1 n1 ALPHA 1.5} "invalid ALPHA" "G.PPR invalid ALPHA"
assert_err {redis_command $fd G.PPR cov_g SEEDS 1 n1 ITER 0} "invalid ITER" "G.PPR invalid ITER"
assert_err {redis_command $fd G.PPR cov_g SEEDS 1 n1 TOPK bad} "invalid TOPK" "G.PPR invalid TOPK"
assert_err {redis_command $fd G.PPR cov_g SEEDS 1 n1 DIR BAD} "invalid DIR" "G.PPR invalid DIR"
assert_err {redis_command $fd G.PPR cov_g SEEDS 1 n1 AT bad} "invalid AT" "G.PPR invalid AT"
assert_err {redis_command $fd G.PPR cov_g SEEDS 1 n1 BOGUS} "syntax error" "G.PPR syntax error"

# Remaining node/edge/info error branches
assert_eq [redis_command $fd G.NODE.GET no_such_key n1] "(nil)" "G.NODE.GET missing key"
assert_eq [redis_command $fd G.NODE.GET cov_g missing_node] "(nil)" "G.NODE.GET missing node"
assert_err {redis_command $fd G.NODE.GET str_key n1} "WRONGTYPE" "G.NODE.GET WRONGTYPE"
assert_eq [redis_command $fd G.NODE.EXISTS no_such_key n1] 0 "G.NODE.EXISTS missing key"
assert_eq [redis_command $fd G.NODE.EXISTS cov_g missing_node] 0 "G.NODE.EXISTS missing node"
assert_err {redis_command $fd G.NODE.EXISTS str_key n1} "WRONGTYPE" "G.NODE.EXISTS WRONGTYPE"
assert_eq [redis_command $fd G.NODE.DEL no_such_key n1] 0 "G.NODE.DEL missing key"
assert_eq [redis_command $fd G.NODE.DEL cov_g missing_node] 0 "G.NODE.DEL missing node"
assert_err {redis_command $fd G.NODE.DEL str_key n1} "WRONGTYPE" "G.NODE.DEL WRONGTYPE"
assert_eq [lindex [redis_command $fd G.NODES no_such_key] 0] 0 "G.NODES missing key"
assert_eq [llength [lindex [redis_command $fd G.NODES cov_g CURSOR 0 COUNT 1] 1]] 1 "G.NODES CURSOR + COUNT pagination"
assert_err {redis_command $fd G.NODES str_key} "WRONGTYPE" "G.NODES WRONGTYPE"
assert_err {redis_command $fd G.NODES cov_g CURSOR bad} "invalid CURSOR" "G.NODES bad cursor"
assert_err {redis_command $fd G.NODES cov_g COUNT 0} "invalid COUNT" "G.NODES COUNT 0"
assert_err {redis_command $fd G.NODES cov_g BOGUS} "syntax error" "G.NODES syntax error"
assert_eq [redis_command $fd G.EDGE.GET no_such_key 0] "(nil)" "G.EDGE.GET missing key"
assert_eq [redis_command $fd G.EDGE.GET cov_g 9999] "(nil)" "G.EDGE.GET missing edge"
assert_err {redis_command $fd G.EDGE.GET cov_g bad_id} "invalid edge_id" "G.EDGE.GET bad id"
assert_err {redis_command $fd G.EDGE.GET str_key 0} "WRONGTYPE" "G.EDGE.GET WRONGTYPE"
assert_eq [redis_command $fd G.EDGE.DEL no_such_key 0] 0 "G.EDGE.DEL missing key"
assert_err {redis_command $fd G.EDGE.DEL cov_g bad_id} "invalid edge_id" "G.EDGE.DEL bad id"
assert_err {redis_command $fd G.EDGE.DEL str_key 0} "WRONGTYPE" "G.EDGE.DEL WRONGTYPE"
assert_err {redis_command $fd G.EDGE.ADD cov_g ghost1 ghost2 T} "GNODENOTFOUND" "G.EDGE.ADD missing nodes without AUTOCREATE with typed prefix"
assert_err {redis_command $fd G.EDGE.ADD cov_g n1 n2 T VALID_FROM 500 VALID_TO 100} "invalid temporal" "G.EDGE.ADD bad window"
assert_err {redis_command $fd G.EDGE.ADD cov_g n1 n2 T BOGUS} "syntax error" "G.EDGE.ADD syntax error"
assert_eq [redis_command $fd G.EDGE.EXPIRE no_such_key 0] 0 "G.EDGE.EXPIRE missing key"
assert_err {redis_command $fd G.EDGE.EXPIRE cov_g bad_id} "invalid edge_id" "G.EDGE.EXPIRE bad id"
assert_err {redis_command $fd G.EDGE.EXPIRE cov_g $ce1 AT bad} "invalid AT" "G.EDGE.EXPIRE bad AT"
assert_err {redis_command $fd G.EDGE.EXPIRE cov_g $ce1 BOGUS 123} "syntax error" "G.EDGE.EXPIRE syntax error"
assert_err {redis_command $fd G.EDGE.EXPIRE cov_g $ce1 BOGUS} "wrong number of arguments" "G.EDGE.EXPIRE wrong arity"
assert_err {redis_command $fd G.EDGE.SUPERSEDE no_such_key 0 n1 n2 T} "GEDGENOTFOUND" "G.EDGE.SUPERSEDE missing key with typed prefix"
assert_err {redis_command $fd G.EDGE.SUPERSEDE cov_g bad_id n1 n2 T} "invalid old_edge_id" "G.EDGE.SUPERSEDE bad id"
assert_err {redis_command $fd G.EDGE.SUPERSEDE cov_g $ce1 n1 n2 T WEIGHT -1} "invalid weight" "G.EDGE.SUPERSEDE bad weight"
assert_err {redis_command $fd G.EDGE.SUPERSEDE cov_g $ce1 n1 n2 T BOGUS} "syntax error" "G.EDGE.SUPERSEDE syntax error"
assert_err {redis_command $fd G.INFO no_such_key} "does not exist" "G.INFO missing key"
assert_err {redis_command $fd G.NODE.SET cov_g n1 NX XX} "NX and XX" "G.NODE.SET NX+XX rejected"
assert_err {redis_command $fd G.NODE.SET cov_g n1 BOGUS} "syntax error" "G.NODE.SET syntax error"

close $fd
catch {exec kill $pid4}
after 100
file delete -force $tmpdir

puts "=== gemini-graph TCL Tests: $::passed passed, $::failed failed ==="
if {$::failed > 0} { exit 1 }
exit 0
