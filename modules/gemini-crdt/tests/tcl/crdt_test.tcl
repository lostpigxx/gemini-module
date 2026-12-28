#!/usr/bin/env tclsh
#
# Single-server integration tests for the gemini_crdt module (Redis 7.2 and Valkey 9).
# Usage: tclsh crdt_test.tcl [path/to/gemini_crdt.so]

source [file join [file dirname [info script]] crdt_helpers.tcl]

set mod_path [file normalize [expr {$argc > 0 ? [lindex $argv 0] : "./build/gemini_crdt.so"}]]
set bin [find_redis_bin]
set port [find_free_port]
set dir [make_tmpdir single]
set site_args {--GeminiCRDT.site-id dc1}
set pid [start_server $bin $mod_path $port $dir $site_args]

proc resp_cmd {args} {
  set s "*[llength $args]\r\n"
  foreach a $args { append s "\$[string length $a]\r\n$a\r\n" }
  return $s
}

proc read_aof_commands {path} {
  set f [open $path r]
  fconfigure $f -translation binary
  set cmds {}
  while {1} {
    if {[catch {read_reply $f} r]} break
    lappend cmds [lindex $r 1]
  }
  close $f
  return $cmds
}

# Starts a server whose only AOF is the given base file content.
proc start_with_aof {bin mod_path port dir content extra} {
  file delete -force $dir
  file mkdir [file join $dir appendonlydir]
  set f [open [file join $dir appendonlydir appendonly.aof.1.base.aof] w]
  fconfigure $f -translation binary
  puts -nonewline $f $content
  close $f
  set f [open [file join $dir appendonlydir appendonly.aof.manifest] w]
  puts $f "file appendonly.aof.1.base.aof seq 1 type b"
  close $f
  return [start_server $bin $mod_path $port $dir [concat {--appendonly yes --aof-use-rdb-preamble no} $extra]]
}

if {[catch {
  set fd [redis_connect 127.0.0.1 $port]

  # -------------------------------------------------------------------------
  puts "-- command table"
  assert_match "*GeminiCRDT*" [rc $fd MODULE LIST] "module is loaded"
  assert_eq [llength [rc $fd COMMAND LIST FILTERBY PATTERN crdt.*]] 26 "26 CRDT commands are registered"
  assert_eq [rc $fd COMMAND GETKEYS CRDT.SET.ADD s a b] {s} "COMMAND GETKEYS on a write command"
  assert_eq [rc $fd COMMAND GETKEYS CRDT.MERGE m x] {m} "COMMAND GETKEYS on CRDT.MERGE"
  assert_eq [rc $fd COMMAND GETKEYS CRDT.DELTA m CONTEXT x] {m} "COMMAND GETKEYS on CRDT.DELTA with CONTEXT"
  set ci [lindex [rc $fd COMMAND INFO crdt.set.add] 0]
  assert_eq [lindex $ci 1] -3 "CRDT.SET.ADD arity"
  assert_eq [kv_get [lindex [lindex $ci 8] 0] flags] {RW update} "write commands use RW UPDATE key specs"
  set ci [lindex [rc $fd COMMAND INFO crdt.set.members] 0]
  assert_eq [kv_get [lindex [lindex $ci 8] 0] flags] {RO access} "read commands use RO ACCESS key specs"
  assert_true {[lsearch -exact [lindex $ci 6] @read] >= 0} "read command carries @read"

  # -------------------------------------------------------------------------
  puts "-- PN-Counter"
  assert_eq [rc $fd CRDT.COUNTER.GET c] "(nil)" "COUNTER.GET on a missing key"
  assert_eq [rc $fd CRDT.COUNTER.INCRBY c 5] 5 "INCRBY creates the counter"
  assert_eq [rc $fd CRDT.COUNTER.DECRBY c 2] 3 "DECRBY"
  assert_eq [rc $fd CRDT.COUNTER.INCRBY c -1] 2 "negative INCRBY"
  assert_eq [rc $fd CRDT.COUNTER.GET c] 2 "COUNTER.GET"
  assert_err {rc $fd CRDT.COUNTER.INCRBY c abc} "ERR value is not an integer or out of range*" "non-integer delta"
  assert_err {rc $fd CRDT.COUNTER.INCRBY c 9223372036854775808} "ERR value is not an integer*" "delta beyond int64"
  assert_err {rc $fd CRDT.COUNTER.INCRBY c} "ERR wrong number of arguments*" "INCRBY arity"
  assert_eq [rc $fd CRDT.COUNTER.DECRBY c -9223372036854775808] 9223372036854775810 \
    "DECRBY INT64_MIN does not overflow"
  assert_eq [rc $fd CRDT.COUNTER.GET c] 9223372036854775810 "value beyond int64 is returned as a big number"
  rc $fd CRDT.COUNTER.INCRBY big 9223372036854775807
  assert_eq [rc $fd CRDT.COUNTER.INCRBY big 9223372036854775807] 18446744073709551614 "slot accumulates to 2^64-2"
  assert_eq [rc $fd CRDT.COUNTER.INCRBY big 1] 18446744073709551615 "slot reaches 2^64-1"
  assert_err {rc $fd CRDT.COUNTER.INCRBY big 1} "ERR CRDT counter overflow*" "slot overflow is rejected"
  assert_eq [rc $fd CRDT.COUNTER.GET big] 18446744073709551615 "rejected INCRBY leaves the value unchanged"
  assert_eq [rc $fd CRDT.COUNTER.DECRBY big 5] 18446744073709551610 "negative slot is independent"
  assert_eq [rc $fd CRDT.CLEAR c] 1 "CLEAR of a counter"
  assert_eq [rc $fd CRDT.COUNTER.GET c] 0 "counter reads 0 after CLEAR"
  assert_eq [rc $fd CRDT.CLEAR c] 0 "second CLEAR has nothing to reset"
  assert_eq [rc $fd CRDT.COUNTER.INCRBY c 4] 4 "counter continues after CLEAR"
  assert_eq [rc $fd CRDT.CLEAR nosuchkey] 0 "CLEAR of a missing key"
  assert_eq [rc $fd EXISTS nosuchkey] 0 "CLEAR does not create a key"

  # -------------------------------------------------------------------------
  puts "-- OR-Set"
  assert_eq [rc $fd CRDT.SET.MEMBERS s] {} "MEMBERS of a missing key"
  assert_eq [rc $fd CRDT.SET.CARD s] 0 "CARD of a missing key"
  assert_eq [rc $fd CRDT.SET.ISMEMBER s a] 0 "ISMEMBER of a missing key"
  assert_eq [rc $fd CRDT.SET.ADD s c b a] 3 "ADD three members"
  assert_eq [rc $fd CRDT.SET.ADD s a d] 1 "re-adding a member is not counted"
  assert_eq [rc $fd CRDT.SET.ADD s B ""] 2 "upper case and empty members"
  assert_eq [rc $fd CRDT.SET.MEMBERS s] [list "" B a b c d] "MEMBERS in byte order"
  assert_eq [rc $fd CRDT.SET.ISMEMBER s a] 1 "ISMEMBER present"
  assert_eq [rc $fd CRDT.SET.ISMEMBER s z] 0 "ISMEMBER absent"
  assert_eq [rc $fd CRDT.SET.CARD s] 6 "CARD"
  assert_eq [rc $fd CRDT.SET.REM s a x] 1 "REM counts only present members"
  assert_eq [rc $fd CRDT.SET.REM s x] 0 "REM of an absent member"
  assert_eq [rc $fd CRDT.SET.MEMBERS s] [list "" B b c d] "MEMBERS after REM"
  assert_eq [rc $fd CRDT.SET.ADD s [string repeat m 65536]] 1 "member of 64 KiB is accepted"
  assert_err {rc $fd CRDT.SET.ADD s [string repeat m 65537]} "ERR CRDT member or field too long*" "member over 64 KiB"
  assert_err {rc $fd CRDT.SET.REM s [string repeat m 65537]} "ERR CRDT member or field too long*" "REM member over 64 KiB"
  assert_err {rc $fd CRDT.SET.ADD s} "ERR wrong number of arguments*" "ADD arity"
  assert_err {rc $fd CRDT.SET.ISMEMBER s} "ERR wrong number of arguments*" "ISMEMBER arity"
  assert_eq [rc $fd CRDT.CLEAR s] 6 "CLEAR returns the number of removed members"
  assert_eq [rc $fd CRDT.SET.CARD s] 0 "set is empty after CLEAR"
  assert_eq [rc $fd EXISTS s] 1 "CLEAR keeps the key"
  assert_eq [rc $fd CRDT.CLEAR s] 0 "CLEAR of an empty set"

  # -------------------------------------------------------------------------
  puts "-- LWW-Register and MV-Register"
  assert_eq [rc $fd CRDT.LWW.GET l] "(nil)" "LWW.GET of a missing key"
  assert_eq [rc $fd CRDT.LWW.SET l v1] OK "LWW.SET"
  assert_eq [rc $fd CRDT.LWW.SET l v2] OK "LWW.SET again"
  assert_eq [rc $fd CRDT.LWW.GET l] v2 "LWW.GET returns the latest value"
  assert_eq [crdt_info $fd l entries] 1 "LWW.SET supersedes the observed value"
  assert_err {rc $fd CRDT.LWW.SET l [string repeat v [expr {16 * 1024 * 1024 + 1}]]} "ERR CRDT value too long*" \
    "value over 16 MiB"
  assert_eq [rc $fd CRDT.CLEAR l] 1 "CLEAR of a register"
  assert_eq [rc $fd CRDT.LWW.GET l] "(nil)" "register is empty after CLEAR"
  assert_eq [rc $fd CRDT.MVREG.GET mv] {} "MVREG.GET of a missing key"
  assert_eq [rc $fd CRDT.MVREG.SET mv x] OK "MVREG.SET"
  assert_eq [rc $fd CRDT.MVREG.SET mv y] OK "MVREG.SET again"
  assert_eq [rc $fd CRDT.MVREG.GET mv] {y} "MVREG.GET after sequential writes"
  assert_err {rc $fd CRDT.MVREG.SET mv} "ERR wrong number of arguments*" "MVREG.SET arity"

  # -------------------------------------------------------------------------
  puts "-- OR-Map"
  assert_eq [rc $fd CRDT.MAP.GETALL h] {} "GETALL of a missing key"
  assert_eq [rc $fd CRDT.MAP.LEN h] 0 "LEN of a missing key"
  assert_eq [rc $fd CRDT.MAP.GET h f] "(nil)" "GET of a missing key"
  assert_eq [rc $fd CRDT.MAP.SET h f1 v1 f2 v2] 2 "SET two fields"
  assert_eq [rc $fd CRDT.MAP.SET h f1 v3 f3 v4 f3 v5] 1 "only newly visible fields are counted"
  assert_eq [rc $fd CRDT.MAP.GET h f1] v3 "GET updated field"
  assert_eq [rc $fd CRDT.MAP.GET h f3] v5 "repeated field in one command: last value wins"
  assert_eq [rc $fd CRDT.MAP.INCRBY h n 5] 5 "INCRBY creates a counter field"
  assert_eq [rc $fd CRDT.MAP.INCRBY h n -7] -2 "INCRBY negative"
  assert_eq [rc $fd CRDT.MAP.GET h n] -2 "GET of a counter field"
  assert_eq [rc $fd CRDT.MAP.GETALL h] {f1 v3 f2 v2 f3 v5 n -2} "GETALL in field order"
  assert_eq [rc $fd CRDT.MAP.LEN h] 4 "LEN"
  assert_err {rc $fd CRDT.MAP.INCRBY h f1 1} "ERR CRDT map field is not a counter*" "INCRBY on a register field"
  assert_err {rc $fd CRDT.MAP.SET h f1} "ERR wrong number of arguments for*" "SET arity"
  assert_err {rc $fd CRDT.MAP.SET h f1 v f2} "ERR wrong number of arguments for 'crdt.map.set' command*" \
    "SET with an odd number of arguments"
  assert_err {rc $fd CRDT.MAP.INCRBY h n x} "ERR value is not an integer*" "INCRBY non-integer"
  assert_err {rc $fd CRDT.MAP.SET h [string repeat f 65537] v} "ERR CRDT member or field too long*" "field over 64 KiB"
  assert_eq [rc $fd CRDT.MAP.DEL h f2 zz] 1 "DEL counts visible fields"
  assert_eq [rc $fd CRDT.MAP.DEL h n] 1 "DEL of a counter field"
  assert_eq [rc $fd CRDT.MAP.GET h n] "(nil)" "deleted counter field is invisible"
  assert_eq [rc $fd CRDT.MAP.INCRBY h n 1] 1 "deleted counter field restarts from zero"
  assert_eq [rc $fd CRDT.CLEAR h] 3 "CLEAR of a map"
  assert_eq [rc $fd CRDT.MAP.LEN h] 0 "map is empty after CLEAR"

  # -------------------------------------------------------------------------
  puts "-- type checks"
  rc $fd SET plain x
  assert_err {rc $fd CRDT.SET.ADD plain a} "WRONGTYPE Operation against a key holding the wrong kind of value*" \
    "CRDT write on a string key"
  assert_err {rc $fd CRDT.COUNTER.GET plain} "WRONGTYPE Operation*" "CRDT read on a string key"
  assert_err {rc $fd CRDT.INFO plain} "WRONGTYPE Operation*" "CRDT.INFO on a string key"
  rc $fd CRDT.SET.ADD s2 a
  assert_err {rc $fd CRDT.COUNTER.INCRBY s2 1} "WRONGTYPE CRDT key holds a different CRDT type (SET)*" \
    "counter write on a set key"
  assert_err {rc $fd CRDT.MAP.GET s2 f} "WRONGTYPE CRDT key holds a different CRDT type (SET)*" "map read on a set key"
  assert_eq [rc $fd TYPE s2] GmCRDT--- "TYPE reports the module type"

  # -------------------------------------------------------------------------
  puts "-- CONTEXT, DELTA, MERGE, INFO, GC"
  assert_eq [rc $fd CRDT.CONTEXT nokey] "(nil)" "CONTEXT of a missing key"
  assert_eq [rc $fd CRDT.DELTA nokey] "(nil)" "DELTA of a missing key"
  rc $fd CRDT.SET.ADD src a b c
  set ctx0 [rc $fd CRDT.CONTEXT src]
  set d0 [rc $fd CRDT.DELTA src]
  assert_eq [string range $ctx0 0 3] GMCD "CONTEXT encoding starts with the magic"
  set r [rc $fd CRDT.MERGE dst $d0]
  assert_eq [kv_get $r changed] 1 "MERGE into a new key"
  assert_eq [kv_get $r context] $ctx0 "MERGE replies with the new context"
  assert_eq [rc $fd CRDT.SET.MEMBERS dst] {a b c} "merged members"
  assert_eq [state_digest $fd dst] [state_digest $fd src] "merged key converges with the source"
  assert_eq [kv_get [rc $fd CRDT.MERGE dst $d0] changed] 0 "merging the same delta again changes nothing"
  set small [rc $fd CRDT.DELTA src CONTEXT $ctx0]
  assert_true {[string length $small] < [string length $d0]} "DELTA against a covering context is small"
  assert_eq [kv_get [rc $fd CRDT.MERGE dst $small] changed] 0 "small delta changes nothing"
  rc $fd CRDT.MERGE lag $d0
  rc $fd CRDT.SET.ADD src e
  set ctx1 [rc $fd CRDT.CONTEXT src]
  rc $fd CRDT.SET.ADD src f
  set d2 [rc $fd CRDT.DELTA src CONTEXT $ctx1]
  set lag_digest [rc $fd DEBUG DIGEST-VALUE lag]
  assert_err {rc $fd CRDT.MERGE lag $d2} "CRDTSTALE delta base context is not covered by this key*" \
    "delta whose base is not covered is rejected"
  assert_eq [rc $fd DEBUG DIGEST-VALUE lag] $lag_digest "rejected MERGE leaves the state unchanged"
  assert_err {rc $fd CRDT.MERGE fresh $d2} "CRDTSTALE*" "stale delta into a missing key"
  assert_eq [rc $fd EXISTS fresh] 0 "rejected MERGE does not create the key"
  set d3 [rc $fd CRDT.DELTA src CONTEXT [rc $fd CRDT.CONTEXT lag]]
  assert_eq [kv_get [rc $fd CRDT.MERGE lag $d3] changed] 1 "re-extracting with the current context succeeds"
  assert_eq [rc $fd CRDT.SET.MEMBERS lag] {a b c e f} "lagging key caught up"
  assert_err {rc $fd CRDT.MERGE dst garbage} "ERR invalid CRDT payload*" "garbage delta"
  assert_err {rc $fd CRDT.MERGE dst [string replace $d0 4 4 [format %c 1]]} \
    "ERR unsupported CRDT encoding version*" "unsupported encoding version (v1)"
  assert_err {rc $fd CRDT.MERGE dst [string replace $d0 4 4 [format %c 3]]} \
    "ERR unsupported CRDT encoding version*" "unsupported encoding version (v3)"
  assert_err {rc $fd CRDT.MERGE dst $ctx0} "ERR invalid CRDT payload*" "a CONTEXT encoding is not a DELTA"
  assert_err {rc $fd CRDT.MERGE dst [rc $fd CRDT.DELTA c]} "WRONGTYPE CRDT key holds a different CRDT type (SET)*" \
    "counter delta into a set key"
  assert_err {rc $fd CRDT.DELTA src CONTEXT garbage} "ERR invalid CRDT payload*" "garbage requester context"
  assert_err {rc $fd CRDT.DELTA src FOO bar} "ERR syntax error*" "unknown DELTA option"
  assert_err {rc $fd CRDT.DELTA src CONTEXT} "ERR syntax error*" "CONTEXT without a value"
  assert_err {rc $fd CRDT.MERGE dst} "ERR wrong number of arguments*" "MERGE arity"

  # GMCD v2 SET with no dots or base and one peer (x) at write generation 1.
  # Only the local write generation varies. A peer alone cannot create a key.
  set prefix "GMCD[binary format c* {2 1 2 0 1 1 120 0 0}]"
  set suffix [binary format c* {0 0 0 1 0 1 0 0 0}]
  set merges_before [info_field $fd GeminiCRDT GeminiCRDT_merges]
  set changed_before [info_field $fd GeminiCRDT GeminiCRDT_merges_changed]
  foreach gen {0 1 1} changed {0 1 0} {
    set delta "$prefix[binary format c $gen]$suffix"
    set expected "GMCD[binary format c* [list 2 2 0 0 0 0 $gen 0 0]]"
    set result [rc $fd CRDT.MERGE empty_set $delta]
    assert_eq [kv_get $result changed] $changed "empty MERGE at generation $gen"
    assert_eq [kv_get $result context] $expected "empty MERGE returns the committed generation"
    assert_eq [rc $fd EXISTS empty_set] $gen "only a generation watermark creates the empty key"
  }
  assert_eq [info_field $fd GeminiCRDT GeminiCRDT_merges] [expr {$merges_before + 3}] "all accepted merges count"
  assert_eq [info_field $fd GeminiCRDT GeminiCRDT_merges_changed] [expr {$changed_before + 1}] \
    "only the committed generation counts as changed"
  rc $fd DEL empty_set

  set info [rc $fd CRDT.INFO src]
  assert_eq [kv_get $info type] SET "INFO type"
  assert_eq [kv_get $info binding] ok "INFO binding"
  assert_eq [kv_get $info sites] 1 "INFO sites"
  assert_eq [kv_get $info writers] 1 "INFO writers"
  assert_eq [kv_get $info values] 5 "INFO values"
  assert_eq [kv_get $info context_intervals] 1 "INFO context_intervals"
  assert_eq [kv_get $info peers] 0 "INFO peers"
  assert_eq [llength [kv_get $info vv]] 2 "INFO vv has one writer"
  assert_match "dc1/g0/????????????????" [lindex [kv_get $info vv] 0] "INFO vv names the writer"
  assert_eq [kv_get $info gc_floor_intervals] 0 "INFO gc_floor_intervals"
  assert_true {[kv_get $info memory_bytes] > 0} "INFO memory_bytes"
  assert_eq [kv_get $info write_gen] 0 "INFO write_gen"
  assert_eq [kv_get $info folded_gen] 0 "INFO folded_gen"
  assert_true {[regexp {^[0-9a-f]{32}$} [kv_get $info state_digest]]} "INFO state_digest is 32 hex digits"
  assert_eq [rc $fd CRDT.INFO nokey] "(nil)" "INFO of a missing key"
  assert_eq [crdt_info $fd c type] COUNTER "INFO type of a counter"
  assert_eq [crdt_info $fd big values] 1 "INFO values of a counter is its slot count"
  assert_true {[rc $fd MEMORY USAGE src] > 0} "MEMORY USAGE works"

  rc $fd CRDT.SET.REM src a b
  assert_true {[crdt_info $fd src tombstones] > 0} "REM leaves tombstones"
  assert_true {[rc $fd CRDT.GC src] > 0} "GC collects on a single site"
  assert_eq [crdt_info $fd src tombstones] 0 "no tombstones after GC"
  assert_eq [crdt_info $fd src gc_floor_intervals] 1 "GC raises the collection floor"
  assert_eq [rc $fd CRDT.GC src] 0 "second GC collects nothing"
  assert_eq [rc $fd CRDT.GC nokey] 0 "GC of a missing key"
  assert_err {rc $fd CRDT.GC src FLOOR} "ERR syntax error*" "FLOOR without a value"
  assert_err {rc $fd CRDT.GC src BAD x} "ERR syntax error*" "unknown GC option"
  assert_err {rc $fd CRDT.GC src FLOOR garbage} "ERR invalid CRDT payload*" "garbage floor"
  set full_before [info_field $fd GeminiCRDT GeminiCRDT_full_deltas_served]
  rc $fd CRDT.MERGE old $d0
  set full [rc $fd CRDT.DELTA src CONTEXT [rc $fd CRDT.CONTEXT old]]
  assert_eq [info_field $fd GeminiCRDT GeminiCRDT_full_deltas_served] [expr {$full_before + 1}] \
    "requester below the collection floor gets a full delta"
  assert_eq [kv_get [rc $fd CRDT.MERGE old $full] changed] 1 "full delta merges"
  assert_eq [rc $fd CRDT.SET.MEMBERS old] {c e f} "collected removes are not undone by an old replica"
  assert_eq [state_digest $fd old] [state_digest $fd src] "full delta converges"
  rc $fd CRDT.SET.ADD g x y
  rc $fd CRDT.SET.REM g x
  assert_eq [rc $fd CRDT.GC g FLOOR [rc $fd CRDT.CONTEXT g]] 1 "GC FLOOR collects up to the given context"

  # -------------------------------------------------------------------------
  puts "-- RESP3"
  rc $fd HELLO 3
  assert_eq [lindex [rc_typed $fd CRDT.MAP.GETALL h] 0] "%" "RESP3 GETALL is a map"
  rc $fd CRDT.MAP.SET h3 a 1
  assert_eq [rc_typed $fd CRDT.MAP.GETALL h3] {% {a 1}} "RESP3 GETALL content"
  assert_eq [lindex [rc_typed $fd CRDT.INFO src] 0] "%" "RESP3 CRDT.INFO is a map"
  assert_eq [lindex [rc_typed $fd CRDT.MERGE dst $d0] 0] "%" "RESP3 MERGE reply is a map"
  assert_eq [rc_typed $fd CRDT.COUNTER.GET big] {( 18446744073709551610} "RESP3 big number"
  assert_eq [rc_typed $fd CRDT.COUNTER.GET c] {: 4} "RESP3 integer"
  assert_eq [rc_typed $fd CRDT.LWW.GET nokey] {_ (nil)} "RESP3 null"
  assert_eq [rc_typed $fd CRDT.SET.MEMBERS dst] {* {a b c}} "RESP3 MEMBERS is an array"
  rc $fd HELLO 2
  assert_eq [rc_typed $fd CRDT.COUNTER.GET big] [list "\$" 18446744073709551610] "RESP2 big number is a bulk string"
  assert_eq [rc_typed $fd CRDT.MAP.GETALL h3] {* {a 1}} "RESP2 GETALL is a flat array"
  assert_eq [rc_typed $fd CRDT.LWW.GET nokey] [list "\$" "(nil)"] "RESP2 null bulk"

  # -------------------------------------------------------------------------
  puts "-- CONFIG and INFO"
  assert_eq [rc $fd CONFIG GET GeminiCRDT.site-id] {GeminiCRDT.site-id dc1} "site-id"
  assert_err {rc $fd CONFIG SET GeminiCRDT.site-id dc9} "*immutable*" "site-id cannot change at run time"
  assert_eq [rc $fd CONFIG GET GeminiCRDT.max-clock-drift-ms] {GeminiCRDT.max-clock-drift-ms 5000} "drift default"
  assert_eq [rc $fd CONFIG SET GeminiCRDT.max-clock-drift-ms 10000] OK "drift can be changed"
  assert_eq [rc $fd CONFIG GET GeminiCRDT.max-clock-drift-ms] {GeminiCRDT.max-clock-drift-ms 10000} "drift changed"
  assert_err {rc $fd CONFIG SET GeminiCRDT.max-clock-drift-ms 86400001} "ERR*" "drift above the range"
  assert_err {rc $fd CONFIG SET GeminiCRDT.max-clock-drift-ms -1} "ERR*" "negative drift"
  assert_eq [rc $fd CONFIG GET GeminiCRDT.auto-gc] {GeminiCRDT.auto-gc yes} "auto-gc default"
  assert_eq [rc $fd CONFIG SET GeminiCRDT.auto-gc no] OK "auto-gc can be disabled"
  assert_eq [rc $fd CONFIG GET GeminiCRDT.auto-gc] {GeminiCRDT.auto-gc no} "auto-gc disabled"
  rc $fd CONFIG SET GeminiCRDT.auto-gc yes
  assert_eq [llength [rc $fd CONFIG GET GeminiCRDT.*]] 10 "five module configs"
  foreach f {version git_sha type rdb_version site_id hlc hlc_physical_ms epoch writers_created local_events
             merges merges_changed stale_base_rejections invalid_delta_rejections key_binding_rejections
             deltas_served full_deltas_served tombstones_collected tombstone_cap_compactions
             writers_reclaimed writer_compactions clock_drift_clamps
             dot_conflicts loadchunks_executed loadchunk_incomplete_keys rdb_loads rdb_saves aof_rewrites
             pending_recovery_entries pending_recovery_bytes single_site_remembered_entries} {
    assert_true {[info_field $fd GeminiCRDT GeminiCRDT_$f] ne ""} "INFO GeminiCRDT has $f"
  }
  assert_eq [info_field $fd GeminiCRDT GeminiCRDT_site_id] dc1 "INFO site_id"
  assert_eq [info_field $fd GeminiCRDT GeminiCRDT_type] GmCRDT--- "INFO type"
  assert_eq [info_field $fd GeminiCRDT GeminiCRDT_rdb_version] 2 "INFO rdb_version"
  assert_true {[info_field $fd GeminiCRDT GeminiCRDT_stale_base_rejections] >= 2} "INFO counts stale rejections"
  assert_eq [info_field $fd GeminiCRDT GeminiCRDT_dot_conflicts] 0 "no dot conflicts"
  set hlc [info_field $fd GeminiCRDT GeminiCRDT_hlc]
  assert_eq [expr {$hlc >> 16}] [info_field $fd GeminiCRDT GeminiCRDT_hlc_physical_ms] "hlc physical part"

  # -------------------------------------------------------------------------
  puts "-- ACL"
  # Redis 7.2 leaves module commands out of ACL CAT listings, so categories are read from COMMAND INFO.
  proc cmd_cats {fd name} { return [lsort [lindex [lindex [rc $fd COMMAND INFO $name] 0] 6]] }
  set has_crdt_cat [expr {[lsearch -exact [rc $fd ACL CAT] crdt] >= 0}]
  if {$has_crdt_cat} {
    assert_true {[lsearch -exact [rc $fd ACL CAT] crdt-sync] >= 0} "@crdt-sync exists with @crdt"
    assert_eq [cmd_cats $fd crdt.set.add] {@crdt @fast @write} "CRDT.SET.ADD categories"
    assert_eq [cmd_cats $fd crdt.set.members] {@crdt @read @slow} "CRDT.SET.MEMBERS categories"
    assert_eq [cmd_cats $fd crdt.merge] {@crdt @crdt-sync @slow @write} "CRDT.MERGE categories"
    assert_eq [cmd_cats $fd crdt.context] {@crdt @crdt-sync @fast @read} "CRDT.CONTEXT categories"
    set n_sync 0
    set n_all 0
    foreach c [rc $fd COMMAND LIST FILTERBY PATTERN crdt.*] {
      set cats [cmd_cats $fd $c]
      if {[lsearch -exact $cats @crdt] >= 0} { incr n_all }
      if {[lsearch -exact $cats @crdt-sync] >= 0} { incr n_sync }
    }
    assert_eq $n_all 26 "every command is in @crdt"
    assert_eq $n_sync 5 "five commands are in @crdt-sync"
    puts "   custom ACL categories: present"
  } else {
    assert_eq [cmd_cats $fd crdt.set.add] {@fast @write} "CRDT.SET.ADD categories"
    assert_eq [cmd_cats $fd crdt.set.members] {@read @slow} "CRDT.SET.MEMBERS categories"
    assert_eq [cmd_cats $fd crdt.merge] {@slow @write} "CRDT.MERGE categories"
    assert_eq [cmd_cats $fd crdt.context] {@fast @read} "CRDT.CONTEXT categories"
    puts "   custom ACL categories: not provided by this server; built-in categories only"
  }
  rc $fd ACL SETUSER writer on nopass ~* -@all +@write
  rc $fd ACL SETUSER reader on nopass ~* -@all +@read
  set wu [redis_connect 127.0.0.1 $port]
  rc $wu AUTH writer any
  assert_eq [rc $wu CRDT.SET.ADD aclw a] 1 "+@write allows CRDT writes"
  assert_err {rc $wu CRDT.SET.MEMBERS aclw} "NOPERM*" "+@write alone does not allow CRDT reads"
  close $wu
  set ru [redis_connect 127.0.0.1 $port]
  rc $ru AUTH reader any
  assert_eq [rc $ru CRDT.SET.MEMBERS aclw] {a} "+@read allows CRDT reads"
  assert_err {rc $ru CRDT.SET.ADD aclw b} "NOPERM*" "+@read alone does not allow CRDT writes"
  assert_err {rc $ru CRDT.MERGE aclw $d0} "NOPERM*" "+@read does not allow MERGE"
  close $ru
  rc $fd ACL SETUSER crdt-syncer on nopass resetkeys ~* resetchannels "&__keyevent@0__:crdt.*" \
    -@all +crdt.context +crdt.delta +crdt.merge +crdt.gc +scan +ping +psubscribe
  rc $fd ACL SETUSER app on nopass ~* +@read +@write +@connection -crdt.merge -crdt.gc
  set su [redis_connect 127.0.0.1 $port]
  rc $su AUTH crdt-syncer any
  assert_eq [kv_get [rc $su CRDT.MERGE acl1 $d0] changed] 1 "syncer may MERGE"
  assert_true {[string length [rc $su CRDT.DELTA acl1]] > 0} "syncer may DELTA"
  assert_err {rc $su CRDT.SET.ADD acl1 z} "NOPERM*" "syncer may not write locally"
  assert_eq [lindex [rc $su PSUBSCRIBE __keyevent@0__:crdt.*] 0] psubscribe "syncer may subscribe to CRDT events"
  close $su
  set au [redis_connect 127.0.0.1 $port]
  rc $au AUTH app any
  assert_eq [rc $au CRDT.SET.ADD acl2 z] 1 "application may write"
  assert_eq [rc $au CRDT.SET.MEMBERS acl2] {z} "application may read"
  assert_err {rc $au CRDT.MERGE acl2 $d0} "NOPERM*" "application may not MERGE"
  assert_err {rc $au CRDT.GC acl2 FLOOR $ctx0} "NOPERM*" "application may not GC"
  close $au
  if {$has_crdt_cat} {
    rc $fd ACL SETUSER sync2 on nopass ~* -@all +@crdt-sync
    rc $fd ACL SETUSER app2 on nopass ~* +@read +@write +@connection -@crdt-sync
    set su [redis_connect 127.0.0.1 $port]
    rc $su AUTH sync2 any
    assert_eq [kv_get [rc $su CRDT.MERGE acl3 $d0] changed] 1 "+@crdt-sync allows MERGE"
    assert_eq [kv_get [rc $su CRDT.COMPACT acl3] write_gen] 2 "+@crdt-sync allows COMPACT"
    assert_err {rc $su CRDT.SET.ADD acl3 z} "NOPERM*" "+@crdt-sync does not allow local writes"
    close $su
    set au [redis_connect 127.0.0.1 $port]
    rc $au AUTH app2 any
    assert_err {rc $au CRDT.MERGE acl3 $d0} "NOPERM*" "-@crdt-sync denies MERGE"
    assert_err {rc $au CRDT.COMPACT acl3} "NOPERM*" "-@crdt-sync denies COMPACT"
    assert_eq [rc $au CRDT.SET.ADD acl4 z] 1 "-@crdt-sync keeps local writes"
    close $au
  }

  # -------------------------------------------------------------------------
  puts "-- keyspace notifications"
  rc $fd CONFIG SET notify-keyspace-events Ed
  set sub [redis_connect 127.0.0.1 $port]
  rc $sub PSUBSCRIBE __keyevent@0__:crdt.*
  rc $fd CRDT.SET.ADD n1 a
  rc $fd CRDT.SET.ADD n1 a
  rc $fd CRDT.SET.REM n1 zz
  rc $fd CRDT.COUNTER.INCRBY n2 1
  assert_eq [kv_get [rc $fd CRDT.MERGE n2 [rc $fd CRDT.DELTA n2]] changed] 1 \
    "a new peer context commits without a crdt.merge event"
  rc $fd CRDT.MERGE n3 $d0
  rc $fd CRDT.MERGE n3 $d0
  rc $fd CRDT.CLEAR n1
  rc $fd CRDT.SET.REM n3 a
  rc $fd CRDT.GC n3
  rc $fd CRDT.LWW.SET n4 v
  rc $fd CRDT.MAP.SET n5 f v
  rc $fd CRDT.COMPACT n2
  send_command $sub PING
  set events {}
  while {1} {
    set m [lindex [read_reply $sub] 1]
    if {[lindex $m 0] eq "pong"} break
    lappend events "[lindex $m 2] [lindex $m 3]"
  }
  close $sub
  assert_eq $events [list "__keyevent@0__:crdt.set.add n1" "__keyevent@0__:crdt.set.add n1" \
                       "__keyevent@0__:crdt.counter.incrby n2" "__keyevent@0__:crdt.merge n3" \
                       "__keyevent@0__:crdt.clear n1" "__keyevent@0__:crdt.set.rem n3" \
                       "__keyevent@0__:crdt.gc n3" "__keyevent@0__:crdt.lww.set n4" \
                       "__keyevent@0__:crdt.map.set n5" "__keyevent@0__:crdt.compact n2"] \
    "events only for state changes, named after the command"
  rc $fd CONFIG SET notify-keyspace-events ""

  # -------------------------------------------------------------------------
  puts "-- key binding: COPY, RENAME, MOVE, SWAPDB, RESTORE"
  rc $fd CRDT.SET.ADD kb a b
  set kb_digest [state_digest $fd kb]
  set kb_delta [rc $fd CRDT.DELTA kb]
  set rej_before [info_field $fd GeminiCRDT GeminiCRDT_key_binding_rejections]
  rc $fd COPY kb kbcopy
  assert_eq [rc $fd CRDT.SET.MEMBERS kbcopy] {a b} "COPY: reads work"
  assert_eq [crdt_info $fd kbcopy binding] mismatch "COPY: INFO reports the mismatch"
  assert_eq [state_digest $fd kbcopy] $kb_digest "COPY: same content"
  assert_err {rc $fd CRDT.SET.ADD kbcopy c} "CRDTKEY key was created under another key name or database*" \
    "COPY: local write rejected"
  assert_err {rc $fd CRDT.CLEAR kbcopy} "CRDTKEY*" "COPY: CLEAR rejected"
  assert_err {rc $fd CRDT.MERGE kbcopy garbage} "ERR invalid CRDT payload*" "decode before checking binding"
  assert_err {rc $fd CRDT.MERGE kbcopy [rc $fd CRDT.DELTA c]} "WRONGTYPE*" "check type before binding"
  assert_err {rc $fd CRDT.MERGE kbcopy $kb_delta} "CRDTKEY*" "COPY: MERGE rejected"
  assert_err {rc $fd CRDT.CONTEXT kbcopy} "CRDTKEY*" "COPY: CONTEXT rejected"
  assert_err {rc $fd CRDT.DELTA kbcopy} "CRDTKEY*" "COPY: DELTA rejected"
  assert_err {rc $fd CRDT.GC kbcopy} "CRDTKEY*" "COPY: GC rejected"
  assert_eq [info_field $fd GeminiCRDT GeminiCRDT_key_binding_rejections] [expr {$rej_before + 6}] \
    "binding rejections are counted"
  rc $fd RENAME kb kb2
  assert_err {rc $fd CRDT.SET.ADD kb2 c} "CRDTKEY*" "RENAME: write rejected under the new name"
  assert_eq [rc $fd CRDT.SET.MEMBERS kb2] {a b} "RENAME: reads work"
  rc $fd RENAME kb2 kb
  assert_eq [rc $fd CRDT.SET.ADD kb c] 1 "RENAME back: writes work again"
  assert_eq [rc $fd MOVE kb 1] 1 "MOVE to db 1"
  rc $fd SELECT 1
  assert_eq [crdt_info $fd kb binding] mismatch "MOVE: binding mismatch in db 1"
  assert_err {rc $fd CRDT.SET.ADD kb d} "CRDTKEY*" "MOVE: write rejected in db 1"
  assert_eq [rc $fd MOVE kb 0] 1 "MOVE back"
  rc $fd SELECT 0
  assert_eq [rc $fd CRDT.SET.ADD kb d] 1 "MOVE back: writes work again"
  rc $fd SWAPDB 0 1
  rc $fd SELECT 1
  assert_err {rc $fd CRDT.SET.ADD kb e} "CRDTKEY*" "SWAPDB: write rejected"
  rc $fd SWAPDB 0 1
  rc $fd SELECT 0
  assert_eq [rc $fd CRDT.SET.ADD kb e] 1 "SWAPDB back: writes work again"
  set writers_before [crdt_info $fd kb writers]
  set dump [rc $fd DUMP kb]
  set kb_digest [rc $fd DEBUG DIGEST-VALUE kb]
  rc $fd RESTORE kbr 0 $dump
  assert_err {rc $fd CRDT.SET.ADD kbr x} "CRDTKEY*" "RESTORE under another name: write rejected"
  assert_eq [rc $fd CRDT.SET.MEMBERS kbr] {a b c d e} "RESTORE under another name: reads work"
  rc $fd DEL kb
  rc $fd RESTORE kb 0 $dump
  assert_eq [rc $fd DEBUG DIGEST-VALUE kb] $kb_digest "RESTORE under the same name keeps the state"
  assert_eq [rc $fd CRDT.SET.ADD kb f] 1 "RESTORE under the same name: writes work"
  assert_eq [crdt_info $fd kb writers] [expr {$writers_before + 1}] "a restored object writes with a new writer"
  rc $fd DEL kbcopy
  assert_eq [rc $fd CRDT.SET.ADD kbcopy z] 1 "a deleted key can be written again"
  assert_eq [crdt_info $fd kbcopy binding] ok "re-created key is bound to its name"

  # -------------------------------------------------------------------------
  puts "-- RDB: SAVE, restart, DEBUG RELOAD"
  set keys {c big s l mv h src dst lag old g h3 kb kbr kbcopy}
  array set before {}
  foreach k $keys {
    set before($k) [list [rc $fd DEBUG DIGEST-VALUE $k] [state_digest $fd $k]]
  }
  assert_eq [rc $fd SAVE] OK "SAVE"
  set saves [info_field $fd GeminiCRDT GeminiCRDT_rdb_saves]
  assert_true {$saves >= [llength $keys]} "rdb_saves counts saved keys"
  close $fd
  stop_server $pid $port
  set pid [start_server $bin $mod_path $port $dir $site_args]
  set fd [redis_connect 127.0.0.1 $port]
  foreach k $keys {
    assert_eq [list [rc $fd DEBUG DIGEST-VALUE $k] [state_digest $fd $k]] $before($k) "restart keeps $k"
  }
  assert_true {[info_field $fd GeminiCRDT GeminiCRDT_rdb_loads] >= [llength $keys]} "rdb_loads after restart"
  set w [crdt_info $fd s writers]
  rc $fd CRDT.SET.ADD s after-restart
  assert_eq [crdt_info $fd s writers] [expr {$w + 1}] "first write after restart uses a new writer"
  set k_digest [rc $fd DEBUG DIGEST-VALUE s]
  rc $fd DEBUG RELOAD
  assert_eq [rc $fd DEBUG DIGEST-VALUE s] $k_digest "DEBUG RELOAD keeps the state"
  assert_eq [rc $fd DEBUG DIGEST-VALUE kb] [lindex $before(kb) 0] "DEBUG RELOAD keeps other keys"

  # -------------------------------------------------------------------------
  puts "-- AOF rewrite without RDB preamble"
  assert_err {rc $fd CRDT.LOADCHUNK k 0 1 x} "ERR CRDT.LOADCHUNK is only accepted while loading*" \
    "LOADCHUNK outside loading"
  rc $fd CONFIG SET aof-use-rdb-preamble no
  for {set i 0} {$i < 3000} {incr i} {
    lappend members [format "member-%06d-%s" $i [string repeat x 24]]
    if {[llength $members] == 200} {
      rc $fd CRDT.SET.ADD bigset {*}$members
      set members {}
    }
  }
  for {set i 0} {$i < 1500} {incr i} {
    rc $fd CRDT.MAP.SET bigmap [format "field-%05d" $i] [string repeat v 40]
  }
  rc $fd CRDT.SET.REM bigset member-000001-[string repeat x 24]
  assert_true {[string length [rc $fd CRDT.DELTA bigset]] > 131072} "big set encodes to more than two chunks"
  rc $fd CRDT.COUNTER.INCRBY aof_fold 42
  rc $fd CRDT.COMPACT aof_fold
  rc $fd CRDT.COUNTER.INCRBY aof_fold 8
  rc $fd CONFIG SET appendonly yes
  wait_aof_rewrite $fd
  rc $fd BGREWRITEAOF
  wait_aof_rewrite $fd
  set base [lindex [glob -directory [file join $dir appendonlydir] *.base.aof] 0]
  set chunks 0
  foreach cmd [read_aof_commands $base] {
    if {[string toupper [lindex $cmd 0]] eq "CRDT.LOADCHUNK" && [lindex $cmd 1] eq "bigset"} { incr chunks }
  }
  assert_true {$chunks >= 3} "big set is written as several CRDT.LOADCHUNK commands ($chunks)"
  # Writes after the rewrite go to the incremental file as CRDT.MERGE / CRDT.GC / CRDT.COMPACT.
  rc $fd CRDT.SET.ADD bigset tail-1
  rc $fd CRDT.COUNTER.INCRBY c 7
  rc $fd CRDT.GC bigset
  rc $fd CRDT.COUNTER.INCRBY aof_inc 19
  rc $fd CRDT.COMPACT aof_inc
  set keys [concat $keys bigset bigmap aof_fold aof_inc]
  foreach k $keys {
    set before($k) [list [rc $fd DEBUG DIGEST-VALUE $k] [state_digest $fd $k]]
  }
  close $fd
  stop_server $pid $port
  set pid [start_server $bin $mod_path $port $dir [concat $site_args {--appendonly yes --aof-use-rdb-preamble no}]]
  set fd [redis_connect 127.0.0.1 $port]
  foreach k $keys {
    assert_eq [list [rc $fd DEBUG DIGEST-VALUE $k] [state_digest $fd $k]] $before($k) "AOF replay keeps $k"
  }
  assert_true {[info_field $fd GeminiCRDT GeminiCRDT_loadchunks_executed] >= $chunks} "chunks were loaded"
  assert_eq [info_field $fd GeminiCRDT GeminiCRDT_loadchunk_incomplete_keys] 0 "no incomplete chunked keys"

  # Crafted AOF files: chunk staging across FLUSHDB / SWAPDB and an unfinished key.
  set big_chunks {}
  foreach cmd [read_aof_commands $base] {
    if {[string toupper [lindex $cmd 0]] eq "CRDT.LOADCHUNK" && [lindex $cmd 1] eq "bigset"} {
      lappend big_chunks $cmd
    }
  }
  set base_digest [lindex [lindex $before(bigset) 0] 0]
  close $fd
  stop_server $pid $port
  set cdir [make_tmpdir crafted]

  set content [resp_cmd SELECT 0]
  foreach cmd $big_chunks { append content [resp_cmd {*}$cmd] }
  set pid [start_with_aof $bin $mod_path $port $cdir $content $site_args]
  set fd [redis_connect 127.0.0.1 $port]
  assert_eq [rc $fd CRDT.SET.ISMEMBER bigset member-000002-[string repeat x 24]] 1 "crafted AOF: chunks load"
  assert_eq [crdt_info $fd bigset binding] ok "crafted AOF: binding preserved"
  close $fd
  stop_server $pid $port

  set content [resp_cmd SELECT 0]
  append content [resp_cmd {*}[lindex $big_chunks 0]]
  set pid [start_with_aof $bin $mod_path $port $cdir $content $site_args]
  set fd [redis_connect 127.0.0.1 $port]
  assert_eq [rc $fd EXISTS bigset] 0 "unfinished chunked key is not created"
  assert_eq [info_field $fd GeminiCRDT GeminiCRDT_loadchunk_incomplete_keys] 1 "unfinished chunked key is counted"
  close $fd
  stop_server $pid $port

  set content [resp_cmd SELECT 0]
  append content [resp_cmd {*}[lindex $big_chunks 0]]
  append content [resp_cmd FLUSHDB]
  foreach cmd [lrange $big_chunks 1 end] { append content [resp_cmd {*}$cmd] }
  set pid [start_with_aof $bin $mod_path $port $cdir $content $site_args]
  set fd [redis_connect 127.0.0.1 $port]
  assert_eq [rc $fd EXISTS bigset] 0 "FLUSHDB during loading discards staged chunks"
  assert_eq [info_field $fd GeminiCRDT GeminiCRDT_loadchunk_incomplete_keys] 0 "nothing left staged after FLUSHDB"
  close $fd
  stop_server $pid $port

  set content [resp_cmd SELECT 0]
  append content [resp_cmd {*}[lindex $big_chunks 0]]
  append content [resp_cmd SWAPDB 0 1]
  append content [resp_cmd SELECT 1]
  foreach cmd [lrange $big_chunks 1 end] { append content [resp_cmd {*}$cmd] }
  set pid [start_with_aof $bin $mod_path $port $cdir $content $site_args]
  set fd [redis_connect 127.0.0.1 $port]
  rc $fd SELECT 1
  assert_eq [rc $fd CRDT.SET.ISMEMBER bigset member-000002-[string repeat x 24]] 1 \
    "SWAPDB during loading moves staged chunks with the database"
  assert_eq [crdt_info $fd bigset binding] mismatch "key loaded into the other database is read-only"
  assert_eq [info_field $fd GeminiCRDT GeminiCRDT_loadchunk_incomplete_keys] 0 "nothing left staged after SWAPDB"
  close $fd
  stop_server $pid $port
  file delete -force $cdir
  set pid [start_server $bin $mod_path $port $dir $site_args]

  # -------------------------------------------------------------------------
  puts "-- server without site-id"
  set port2 [find_free_port]
  set dir2 [make_tmpdir nosite]
  set pid2 [start_server $bin $mod_path $port2 $dir2 {}]
  set fd [redis_connect 127.0.0.1 $port]
  set f2 [redis_connect 127.0.0.1 $port2]
  assert_eq [info_field $f2 GeminiCRDT GeminiCRDT_site_id] "" "site_id is empty"
  assert_err {rc $f2 CRDT.SET.ADD k a} "ERR CRDT site-id is not configured*" "local write without site-id"
  assert_err {rc $f2 CRDT.COUNTER.INCRBY k 1} "ERR CRDT site-id is not configured*" "counter without site-id"
  assert_err {rc $f2 CRDT.CLEAR k} "ERR CRDT site-id is not configured*" "CLEAR without site-id"
  assert_err {rc $f2 CRDT.GC k} "ERR CRDT site-id is not configured*" "GC without FLOOR needs site-id"
  assert_err {rc $f2 CRDT.COMPACT k} "ERR CRDT site-id is not configured*" "COMPACT without site-id"
  set d [rc $fd CRDT.DELTA src]
  assert_eq [kv_get [rc $f2 CRDT.MERGE k $d] changed] 1 "MERGE works without site-id"
  assert_eq [rc $f2 CRDT.SET.MEMBERS k] {c e f} "reads work without site-id"
  set back [rc $f2 CRDT.DELTA k]
  assert_eq [kv_get [rc $fd CRDT.MERGE back $back] changed] 1 "DELTA works without site-id"
  assert_eq [crdt_info $fd back peers] 1 "a delta without origin only forwards the entries it holds"
  rc $fd CRDT.SET.REM src c
  set d [rc $fd CRDT.DELTA src CONTEXT [rc $f2 CRDT.CONTEXT k]]
  assert_eq [kv_get [rc $f2 CRDT.MERGE k $d] changed] 1 "remove arrives at the read-only site"
  assert_true {[crdt_info $f2 k tombstones] > 0} "tombstone arrives at the read-only site"
  assert_true {[rc $f2 CRDT.GC k FLOOR [rc $f2 CRDT.CONTEXT k]] > 0} "GC FLOOR works without site-id"
  close $f2
  stop_server $pid2 $port2
  file delete -force $dir2

  # -------------------------------------------------------------------------
  puts "-- tombstone watermark compaction and invalid delta metrics"
  assert_eq [lindex [rc $fd CONFIG GET GeminiCRDT.max-tombstones] 1] 10000 "default max-tombstones"
  assert_err {rc $fd CONFIG SET GeminiCRDT.max-tombstones -1} "ERR*" "negative max-tombstones rejected"
  assert_eq [rc $fd CONFIG SET GeminiCRDT.max-tombstones 10] OK "set max-tombstones"
  set comp_before [info_field $fd GeminiCRDT GeminiCRDT_tombstone_cap_compactions]
  for {set i 0} {$i <= 15} {incr i} {
    rc $fd CRDT.LWW.SET caplww "v$i"
  }
  assert_eq [rc $fd CRDT.LWW.GET caplww] v15 "value preserved across tombstone cap compaction"
  assert_true {[crdt_info $fd caplww tombstones] <= 10} "tombstones stayed within cap"
  assert_true {[info_field $fd GeminiCRDT GeminiCRDT_tombstone_cap_compactions] > $comp_before} \
    "tombstone_cap_compactions incremented"
  set inv_before [info_field $fd GeminiCRDT GeminiCRDT_invalid_delta_rejections]
  assert_err {rc $fd CRDT.MERGE caplww "not-a-delta"} "ERR invalid CRDT payload*" "invalid delta rejected"
  assert_eq [info_field $fd GeminiCRDT GeminiCRDT_invalid_delta_rejections] [expr {$inv_before + 1}] \
    "invalid_delta_rejections incremented"
  assert_eq [rc $fd CONFIG SET GeminiCRDT.max-tombstones 10000] OK "restore default max-tombstones"

  # -------------------------------------------------------------------------
  puts "-- V2 writer compaction (CRDT.COMPACT)"
  assert_eq [lindex [rc $fd CONFIG GET GeminiCRDT.writer-compact-threshold] 1] 256 "default writer-compact-threshold"
  assert_err {rc $fd CONFIG SET GeminiCRDT.writer-compact-threshold -1} "ERR*" "negative threshold rejected"
  assert_eq [kv_get [rc $fd CRDT.COMPACT nokey_cmp] write_gen] 0 "COMPACT on missing key"
  assert_err {rc $fd CRDT.COMPACT c BAD} "ERR syntax error*" "COMPACT unknown option"
  assert_err {rc $fd CRDT.COMPACT c ADVANCE -1} "ERR value is not an integer*" "COMPACT negative gen"
  assert_err {rc $fd CRDT.COMPACT c FOLD 1} "ERR CRDT fold generation requires write_gen >= folded_gen + 1*" \
    "COMPACT FOLD without write_gen >= folded_gen + 1"
  assert_err {rc $fd CRDT.COMPACT kbr} "CRDTKEY*" "COMPACT rejects binding mismatch"
  rc $fd SET str_cmp plain
  assert_err {rc $fd CRDT.COMPACT str_cmp} "WRONGTYPE*" "COMPACT rejects non-CRDT key"
  rc $fd DEL str_cmp

  # Create 5 distinct writers on a counter via DUMP/DEL/RESTORE cycles, then fold gen 0 -> 1.
  rc $fd CRDT.COUNTER.INCRBY cmpc 10
  for {set i 0} {$i < 4} {incr i} {
    set dmp [rc $fd DUMP cmpc]
    rc $fd DEL cmpc
    rc $fd RESTORE cmpc 0 $dmp
    rc $fd CRDT.COUNTER.INCRBY cmpc 5
  }
  assert_eq [rc $fd CRDT.COUNTER.GET cmpc] 30 "counter sum before compact"
  assert_eq [crdt_info $fd cmpc writers] 5 "5 writers before compact"
  set rec_before [info_field $fd GeminiCRDT GeminiCRDT_writers_reclaimed]
  set cmp_before [info_field $fd GeminiCRDT GeminiCRDT_writer_compactions]
  set cres [rc $fd CRDT.COMPACT cmpc]
  assert_eq [kv_get $cres write_gen] 2 "COMPACT advances write_gen to 2 on single site"
  assert_eq [kv_get $cres folded_gen] 1 "COMPACT folds folded_gen to 1 on single site"
  assert_eq [kv_get $cres writers_reclaimed] 5 "COMPACT reclaims all 5 counter writers"
  assert_eq [crdt_info $fd cmpc writers] 0 "0 active writers after counter fold"
  assert_eq [rc $fd CRDT.COUNTER.GET cmpc] 30 "counter sum preserved after fold"
  assert_eq [info_field $fd GeminiCRDT GeminiCRDT_writers_reclaimed] [expr {$rec_before + 5}] "writers_reclaimed metric"
  assert_eq [info_field $fd GeminiCRDT GeminiCRDT_writer_compactions] [expr {$cmp_before + 1}] "writer_compactions metric"
  # Re-running CRDT.COMPACT on an idle compacted key must not advance write_gen unnecessarily.
  set idle_res [rc $fd CRDT.COMPACT cmpc]
  assert_eq [kv_get $idle_res write_gen] 2 "idle COMPACT keeps write_gen at 2"
  assert_eq [kv_get $idle_res folded_gen] 1 "idle COMPACT keeps folded_gen at 1"
  assert_eq [kv_get $idle_res writers_reclaimed] 0 "idle COMPACT reclaims 0"
  assert_eq [rc $fd CRDT.COUNTER.INCRBY cmpc 7] 37 "writes continue after fold"
  assert_eq [crdt_info $fd cmpc writers] 1 "new write creates gen=2 writer"
  assert_match "dc1/g2/????????????????" [lindex [crdt_info $fd cmpc vv] 0] "new writer is at gen 2"
  assert_eq [rc $fd CRDT.CLEAR cmpc] 1 "CLEAR resets both folded baseline and gen=2 slot"
  assert_eq [rc $fd CRDT.COUNTER.GET cmpc] 0 "counter is 0 after CLEAR"

  # Client ADVANCE / FOLD enforces step-by-step stability (no skipping) and rejects > kMaxGeneration.
  rc $fd CRDT.COUNTER.INCRBY cmp_step 11
  assert_err {rc $fd CRDT.COMPACT cmp_step ADVANCE 2} "ERR CRDT generation is not stable*" \
    "client ADVANCE cannot skip from gen 0 to 2"
  assert_err {rc $fd CRDT.COMPACT cmp_step ADVANCE 1000000000000} "ERR CRDT generation is not stable*" \
    "client ADVANCE cannot jump arbitrarily"
  assert_err {rc $fd CRDT.COMPACT cmp_step ADVANCE 9223372036854775806} "ERR value is not an integer*" \
    "ADVANCE above kMaxGeneration rejected"
  assert_eq [kv_get [rc $fd CRDT.COMPACT cmp_step ADVANCE 1] write_gen] 1 "client ADVANCE 1 succeeds"
  assert_eq [kv_get [rc $fd CRDT.COMPACT cmp_step ADVANCE 2] write_gen] 2 "client ADVANCE 2 succeeds after gen 1"
  assert_eq [kv_get [rc $fd CRDT.COMPACT cmp_step FOLD 1] folded_gen] 1 "client FOLD 1 succeeds when stable"
  assert_eq [rc $fd CRDT.COUNTER.GET cmp_step] 11 "counter value preserved across step-by-step fold"

  # UNLINK remembers write_gen synchronously before lazyfree so recreate does not regress write_gen.
  rc $fd CRDT.COUNTER.INCRBY cmp_unlink 9
  rc $fd CRDT.COMPACT cmp_unlink
  assert_eq [crdt_info $fd cmp_unlink write_gen] 2 "write_gen=2 before UNLINK"
  assert_eq [rc $fd UNLINK cmp_unlink] 1 "UNLINK folded key"
  assert_eq [rc $fd CRDT.COUNTER.INCRBY cmp_unlink 4] 4 "recreate after UNLINK"
  assert_true {[crdt_info $fd cmp_unlink write_gen] >= 2} "recreated key after UNLINK preserves write_gen >= 2"

  # RESP3 map reply for CRDT.COMPACT.
  set r3 [redis_connect 127.0.0.1 $port]
  rc $r3 HELLO 3
  set r3rep [rc_typed $r3 CRDT.COMPACT cmpc]
  assert_eq [lindex $r3rep 0] "%" "COMPACT returns a RESP3 map"
  close $r3

  # CRDT.COMPACT FORCE reclaims dead writers with tombstones.
  rc $fd CRDT.SET.ADD cmps a b
  rc $fd CRDT.SET.REM cmps a b
  set fres [rc $fd CRDT.COMPACT cmps FORCE]
  assert_eq [kv_get $fres folded_gen] 1 "FORCE folds to 1"
  assert_eq [kv_get $fres writers_reclaimed] 1 "FORCE reclaims dead set writer"
  assert_eq [crdt_info $fd cmps tombstones] 0 "FORCE collects tombstones"
  assert_eq [crdt_info $fd cmps writers] 0 "0 writers left on empty folded set"

  # -------------------------------------------------------------------------
  puts "-- WATCH / MULTI / EXEC (no-op writes/merges do not abort WATCH)"
  rc $fd CRDT.SET.ADD wk a
  set wk_d [rc $fd CRDT.DELTA wk]
  # First merge populates peer entry; subsequent replay is a true no-op (changed=0).
  set wfd [redis_connect 127.0.0.1 $port]
  rc $wfd WATCH wk
  assert_eq [kv_get [rc $fd CRDT.MERGE wk $wk_d] changed] 1 "self MERGE adds a peer context"
  rc $wfd MULTI
  rc $wfd CRDT.SET.CARD wk
  assert_eq [rc $wfd EXEC] "(nil)" "WATCH aborts on a peer-only change"
  # 1. No-op MERGE (changed=0) must NOT abort WATCH.
  rc $wfd WATCH wk
  assert_eq [kv_get [rc $fd CRDT.MERGE wk $wk_d] changed] 0 "replay MERGE is no-op"
  rc $wfd MULTI
  rc $wfd CRDT.SET.CARD wk
  assert_eq [rc $wfd EXEC] {1} "WATCH survives no-op CRDT.MERGE"
  # 2. No-op SET.REM of absent member must NOT abort WATCH.
  rc $wfd WATCH wk
  assert_eq [rc $fd CRDT.SET.REM wk absent] 0 "REM of absent member is no-op"
  rc $wfd MULTI
  rc $wfd CRDT.SET.CARD wk
  assert_eq [rc $wfd EXEC] {1} "WATCH survives no-op CRDT.SET.REM"
  # 3. Failed write (WRONGTYPE) must NOT abort WATCH.
  rc $wfd WATCH wk
  assert_err {rc $fd CRDT.COUNTER.INCRBY wk 1} "WRONGTYPE*" "wrongtype write rejected"
  rc $wfd MULTI
  rc $wfd CRDT.SET.CARD wk
  assert_eq [rc $wfd EXEC] {1} "WATCH survives failed write"
  # 4. Real state-changing write MUST abort WATCH.
  rc $wfd WATCH wk
  assert_eq [rc $fd CRDT.SET.ADD wk b] 1 "real SET.ADD changes state"
  rc $wfd MULTI
  rc $wfd CRDT.SET.CARD wk
  assert_eq [rc $wfd EXEC] "(nil)" "WATCH aborts on real state change"
  close $wfd

  # -------------------------------------------------------------------------
  puts "-- test harness PID verification on port conflict"
  set conflict_dir [make_tmpdir conflict]
  set conflict_err ""
  catch {start_server $bin $mod_path $port $conflict_dir $site_args} conflict_err
  assert_true {$conflict_err ne ""} "start_server fails on already-bound port"
  assert_eq [rc $fd PING] PONG "original server untouched after port conflict"
  assert_eq [rc $fd CRDT.SET.CARD wk] 2 "original server data intact after port conflict"
  file delete -force $conflict_dir
  close $fd
} err]} {
  puts "FATAL ERROR: $err"
  puts $::errorInfo
  incr ::failed
}

stop_server $pid $port
file delete -force $dir
finish_tests "gemini_crdt Tcl tests"
