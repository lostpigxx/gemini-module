#!/usr/bin/env tclsh
#
# End-to-end AI Agent Memory / GraphRAG integration test combining
# gemini-search (FT.SEARCH / BM25) + gemini-graph (G.SUBGRAPH / G.PPR / Bi-temporal)
# in a single Redis 7 / Valkey 9 server (including 1-RTT Lua composition).
#
# Usage: tclsh graph_agent_e2e_test.tcl [path/to/gemini_search.so] [path/to/gemini_graph.so]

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

proc kv_get {flat_list key} {
  for {set i 0} {$i < [llength $flat_list]} {incr i 2} {
    if {[lindex $flat_list $i] eq $key} {
      return [lindex $flat_list [expr {$i + 1}]]
    }
  }
  return ""
}

set search_so [file normalize [expr {$argc >= 1 ? [lindex $argv 0] : "./build/gemini_search.so"}]]
set graph_so  [file normalize [expr {$argc >= 2 ? [lindex $argv 1] : "./build/gemini_graph.so"}]]
set server_bin [expr {[info exists ::env(VALKEY_SERVER_BIN)] ? $::env(VALKEY_SERVER_BIN) : ([info exists ::env(REDIS_SERVER)] ? $::env(REDIS_SERVER) : "valkey-server")}]

set port [find_free_port]
set tmpdir "/tmp/gemini_agent_e2e_$port"
file mkdir $tmpdir

set pid [exec $server_bin --port $port --dir $tmpdir --save "" --appendonly no \
  --loadmodule $search_so --loadmodule $graph_so --loglevel warning >& $tmpdir/redis.log &]

if {![wait_for_server $port]} {
  puts "ERROR: failed to start server on port $port"
  catch {exec kill $pid}
  exit 1
}

set fd [redis_connect 127.0.0.1 $port]

# 1. Create gemini-search index over entity summaries
assert_eq [redis_command $fd FT.CREATE idx:mem ON HASH PREFIX 1 "ent:" SCHEMA entity_id TAG summary TEXT] "OK" "FT.CREATE"
redis_command $fd HSET ent:alice entity_id alice summary "Alice principal engineer leading authentication platform"
redis_command $fd HSET ent:proj_old entity_id proj_old summary "Legacy monolith billing system"
redis_command $fd HSET ent:proj_new entity_id proj_new summary "Zero trust authentication gateway service"
redis_command $fd HSET ent:risk_1 entity_id risk_1 summary "Token rotation SLA risk under high load"

# 2. Build Bi-Temporal Agent Memory Graph in gemini-graph
set e0 [redis_command $fd G.EDGE.ADD mem:graph alice proj_old LEADS VALID_FROM 1000 AUTOCREATE]
set e1 [redis_command $fd G.EDGE.SUPERSEDE mem:graph $e0 alice proj_new LEADS AT 2000 AUTOCREATE]
redis_command $fd G.EDGE.ADD mem:graph proj_new risk_1 HAS_RISK VALID_FROM 2000 AUTOCREATE

# 3. Single-RTT Lua GraphRAG: FT.SEARCH finds seed -> G.SUBGRAPH expands current 2-hop context
set lua_script {
  local sres = redis.call('FT.SEARCH', KEYS[1], ARGV[1], 'RETURN', '1', 'entity_id')
  local seeds = {}
  for i = 3, #sres, 2 do
    local fields = sres[i]
    for j = 1, #fields, 2 do
      if fields[j] == 'entity_id' then
        table.insert(seeds, fields[j + 1])
      end
    end
  end
  if #seeds == 0 then return {} end
  local args = {'G.SUBGRAPH', KEYS[2], 'SEEDS', tostring(#seeds)}
  for _, s in ipairs(seeds) do table.insert(args, s) end
  table.insert(args, 'DEPTH')
  table.insert(args, ARGV[2])
  table.insert(args, 'AT')
  table.insert(args, ARGV[3])
  return redis.call(unpack(args))
}

# Current context (AT CURRENT): alice -> proj_new -> risk_1 (3 nodes, excludes superseded proj_old)
set cur_sub [redis_command $fd EVAL $lua_script 2 idx:mem mem:graph "@summary:Alice" 2 CURRENT]
assert_eq [llength [kv_get $cur_sub nodes]] 3 "1-RTT GraphRAG current subgraph has 3 nodes"

# Historical context (AT 1500): alice -> proj_old (2 nodes)
set hist_sub [redis_command $fd EVAL $lua_script 2 idx:mem mem:graph "@summary:Alice" 2 1500]
assert_eq [llength [kv_get $hist_sub nodes]] 2 "1-RTT GraphRAG historical subgraph at t=1500 has 2 nodes"

# Compact subgraph for lightweight LLM GraphRAG prompt assembly
set compact_sub [redis_command $fd G.SUBGRAPH mem:graph SEEDS 1 alice DEPTH 2 DIR OUT COMPACT]
assert_eq [llength [kv_get $compact_sub nodes]] 3 "COMPACT GraphRAG subgraph has 3 nodes"
assert_eq [lindex [kv_get $compact_sub edges] 0] {alice proj_new LEADS} "COMPACT edge triple matches"

# PPR reranking from discovered seed
set ppr [redis_command $fd G.PPR mem:graph SEEDS 1 alice 1.0 WEIGHTED_SEEDS ITER 20 TOPK 5 EXCLUDE_SEEDS]
assert_eq [llength $ppr] 2 "PPR returns proj_new and risk_1"
assert_eq [kv_get [lindex $ppr 0] node] "proj_new" "PPR top-1 is proj_new"

# A direct graph upload cannot silently take ownership of an indexed hash.
set empty_graph [binary format iiiiii 0x52474D47 1 0 0 0 0]
assert_eq [catch {redis_command $fd G.LOADCHUNK ent:alice 0 1 $empty_graph} message] 1 "reject indexed hash"
assert_eq [string match "WRONGTYPE*" $message] 1 "wrong type error"
assert_eq [redis_command $fd HGET ent:alice entity_id] alice "original document unchanged"
assert_eq [redis_command $fd FT.SEARCH idx:mem "@summary:Alice" NOCONTENT] {1 ent:alice} "index still matches"
redis_command $fd DEL ent:alice
assert_eq [redis_command $fd G.LOADCHUNK ent:alice 0 1 $empty_graph] OK "reuse explicitly deleted key"
assert_eq [redis_command $fd FT.SEARCH idx:mem "@summary:Alice" NOCONTENT] 0 "previous document removed"
redis_command $fd FT.DROPINDEX idx:mem DD
assert_eq [kv_get [redis_command $fd G.INFO ent:alice] node_count] 0 "dropping index leaves graph intact"

close $fd
catch {exec kill $pid}
after 100
file delete -force $tmpdir

puts "=== gemini-search + gemini-graph Agent E2E Tests: $::passed passed, $::failed failed ==="
if {$::failed > 0} { exit 1 }
exit 0
