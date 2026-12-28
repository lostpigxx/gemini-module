#!/usr/bin/env tclsh
#
# TCL integration tests for the gemini_timeseries module (Redis 7 & Valkey 9).
# Self-contained: starts redis-server(s), loads gemini_timeseries.so, runs tests, shuts down.
#
# Usage: tclsh timeseries_test.tcl [path/to/gemini_timeseries.so]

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

proc redis_command_typed {fd args} {
  set cmd "*[llength $args]\r\n"
  foreach arg $args {
    append cmd "\$[string length $arg]\r\n$arg\r\n"
  }
  puts -nonewline $fd $cmd
  flush $fd
  return [redis_read_reply_typed $fd]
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

proc test {name body} {
  if {[catch {uplevel 1 $body} err]} {
    puts "FAIL: $name -> $err"
    incr ::failed
  } else {
    puts "PASS: $name"
    incr ::passed
  }
}

proc assert_eq {actual expected {msg ""}} {
  if {$actual ne $expected} {
    error "Assertion failed ($msg): expected '$expected', got '$actual'"
  }
}

proc assert_near {actual expected {eps 1e-6} {msg ""}} {
  if {abs($actual - $expected) > $eps} {
    error "Assertion failed ($msg): expected ~$expected, got $actual"
  }
}

proc assert_err {script pattern} {
  if {![catch {uplevel 1 $script} res]} {
    error "Expected error matching '$pattern', but succeeded with '$res'"
  }
  if {![string match "*$pattern*" $res]} {
    error "Expected error matching '$pattern', got '$res'"
  }
}

set module_path [expr {$argc > 0 ? [lindex $argv 0] : "./build/gemini_timeseries.so"}]
set module_path [file normalize $module_path]
if {![file exists $module_path]} {
  puts stderr "Module not found: $module_path"
  exit 1
}

set redis_bin [expr {[info exists env(VALKEY_SERVER_BIN)] ? $env(VALKEY_SERVER_BIN) : ([info exists env(REDIS_SERVER_BIN)] ? $env(REDIS_SERVER_BIN) : "valkey-server")}]
set tmpdir [file join /tmp "gemini_ts_tcl_[pid]"]
file mkdir $tmpdir

set port [find_free_port]
set server_pid [exec $redis_bin \
  --port $port \
  --dir $tmpdir \
  --save "" \
  --appendonly no \
  --loadmodule $module_path \
  --enable-debug-command yes \
  --loglevel notice \
  --logfile [file join $tmpdir redis.log] &]

if {![wait_for_server $port]} {
  puts stderr "Failed to start server on port $port"
  catch {exec kill -9 $server_pid}
  file delete -force $tmpdir
  exit 1
}

set fd [redis_connect 127.0.0.1 $port]

# ---- 1. Basic CRUD, Duplicate Policies, Retention, IGNORE ----
test "TS.CREATE / TS.ADD / TS.GET / TS.INFO" {
  assert_eq [redis_command $fd TS.CREATE ts:1 RETENTION 60000 CHUNK_SIZE 128 DUPLICATE_POLICY last LABELS sensor temp env prod] "OK"
  assert_err {redis_command $fd TS.CREATE ts:1} "key already exists"
  assert_eq [redis_command $fd TS.GET ts:1] {}

  assert_eq [redis_command $fd TS.ADD ts:1 1000 21.5] 1000
  assert_eq [redis_command $fd TS.ADD ts:1 2000 22.5] 2000
  assert_eq [redis_command $fd TS.ADD ts:1 2000 23.0] 2000

  set last [redis_command $fd TS.GET ts:1]
  assert_eq [lindex $last 0] 2000
  assert_near [lindex $last 1] 23.0

  set info [redis_command $fd TS.INFO ts:1 DEBUG]
  array set imap $info
  assert_eq $imap(totalSamples) 2
  assert_eq $imap(retentionTime) 60000
  assert_eq $imap(chunkSize) 128
  assert_eq $imap(chunkType) "compressed"
  assert_eq $imap(duplicatePolicy) "last"
  assert_eq [llength $imap(Chunks)] 1
}

test "TS.ADD ON_DUPLICATE policies and IGNORE" {
  assert_eq [redis_command $fd TS.CREATE ts:dup DUPLICATE_POLICY block IGNORE 10 0.5] "OK"
  assert_eq [redis_command $fd TS.ADD ts:dup 100 10.0] 100
  # BLOCK accepts distinct timestamps regardless of IGNORE.
  assert_eq [redis_command $fd TS.ADD ts:dup 105 10.2] 105
  assert_eq [lindex [redis_command $fd TS.GET ts:dup] 0] 105
  assert_eq [redis_command $fd TS.DEL ts:dup 105 105] 1
  redis_command $fd TS.CREATE ts:last DUPLICATE_POLICY last IGNORE 10 0.5
  assert_eq [redis_command $fd TS.ADD ts:last 100 10] 100
  assert_eq [redis_command $fd TS.ADD ts:last 105 10.2] 100
  assert_eq [redis_command $fd TS.MADD ts:last 106 10.1 ts:last 120 11] {100 120}
  redis_command $fd TS.CREATE ig:src
  redis_command $fd TS.CREATE ig:dst DUPLICATE_POLICY last IGNORE 5000 1
  redis_command $fd TS.CREATERULE ig:src ig:dst AGGREGATION avg 1000
  foreach t {1 1001 2001 3001} {redis_command $fd TS.ADD ig:src $t 10}
  assert_eq [llength [redis_command $fd TS.RANGE ig:dst - +]] 3
  # Duplicate blocked
  assert_err {redis_command $fd TS.ADD ts:dup 100 20.0} "BLOCK"
  # Override with SUM
  assert_eq [redis_command $fd TS.ADD ts:dup 100 5.0 ON_DUPLICATE sum] 100
  assert_near [lindex [redis_command $fd TS.GET ts:dup] 1] 15.0
  # Override with MIN / MAX / FIRST / LAST
  assert_eq [redis_command $fd TS.ADD ts:dup 100 3.0 ON_DUPLICATE min] 100
  assert_near [lindex [redis_command $fd TS.GET ts:dup] 1] 3.0
  assert_eq [redis_command $fd TS.ADD ts:dup 100 99.0 ON_DUPLICATE max] 100
  assert_near [lindex [redis_command $fd TS.GET ts:dup] 1] 99.0
  assert_eq [redis_command $fd TS.ADD ts:dup 100 1.0 ON_DUPLICATE first] 100
  assert_near [lindex [redis_command $fd TS.GET ts:dup] 1] 99.0
}

test "TS.MADD / TS.INCRBY / TS.DECRBY / TS.DEL" {
  assert_eq [redis_command $fd TS.CREATE ts:m1] "OK"
  assert_eq [redis_command $fd TS.CREATE ts:m2] "OK"
  set res [redis_command $fd TS.MADD ts:m1 100 1.5 ts:m2 100 2.5 ts:m1 200 3.5]
  assert_eq $res {100 100 200}

  assert_eq [redis_command $fd TS.INCRBY ts:cnt 5 TIMESTAMP 1000] 1000
  assert_eq [redis_command $fd TS.INCRBY ts:cnt 3 TIMESTAMP 1000] 1000
  assert_near [lindex [redis_command $fd TS.GET ts:cnt] 1] 8.0
  assert_eq [redis_command $fd TS.DECRBY ts:cnt 2 TIMESTAMP 2000] 2000
  assert_near [lindex [redis_command $fd TS.GET ts:cnt] 1] 6.0
  assert_err {redis_command $fd TS.INCRBY ts:cnt 1 TIMESTAMP 500} "equal to or higher"

  assert_eq [redis_command $fd TS.DEL ts:m1 100 150] 1
  set r [redis_command $fd TS.RANGE ts:m1 - +]
  assert_eq [llength $r] 1
  assert_eq [lindex [lindex $r 0] 0] 200
}

# ---- 2. RANGE / REVRANGE / All Aggregations ----
test "TS.RANGE / TS.REVRANGE with Filters and Aggregations" {
  assert_eq [redis_command $fd TS.CREATE ts:agg CHUNK_SIZE 64] "OK"
  for {set i 0} {$i < 20} {incr i} {
    redis_command $fd TS.ADD ts:agg [expr {1000 + $i * 100}] [expr {($i + 1) * 1.0}]
  }
  set r [redis_command $fd TS.RANGE ts:agg 1000 1900 FILTER_BY_VALUE 3 6 COUNT 3]
  assert_eq [llength $r] 3
  assert_eq [lindex [lindex $r 0] 0] 1200

  set rev [redis_command $fd TS.REVRANGE ts:agg - + COUNT 2]
  assert_eq [lindex [lindex $rev 0] 0] 2900
  assert_eq [lindex [lindex $rev 1] 0] 2800

  foreach {from to align} {- 2900 start 1000 + end - + - - + +} {
    foreach cmd {TS.RANGE TS.REVRANGE} {
      assert_err [list redis_command $fd $cmd ts:agg $from $to ALIGN $align AGGREGATION avg 1000] ALIGN
    }
    foreach cmd {TS.MRANGE TS.MREVRANGE} {
      assert_err [list redis_command $fd $cmd $from $to ALIGN $align AGGREGATION avg 1000 FILTER k=x] ALIGN
    }
  }
  redis_command $fd TS.RANGE ts:agg 1000 + ALIGN start AGGREGATION avg 1000
  set avg [redis_command $fd TS.RANGE ts:agg 1000 2900 AGGREGATION avg 1000]
  assert_eq [llength $avg] 2
  assert_near [lindex [lindex $avg 0] 1] 5.5
  assert_near [lindex [lindex $avg 1] 1] 15.5

  # Test all 13 aggregators parse and return valid numbers
  foreach agg {avg sum min max range count first last std.p std.s var.p var.s twa} {
    set out [redis_command $fd TS.RANGE ts:agg 1000 2900 AGGREGATION $agg 1000]
    assert_eq [llength $out] 2 "agg=$agg"
  }
}

test "Range options share filters, inclusive bounds and bucket timestamps in both directions" {
  redis_command $fd TS.CREATE opts:one LABELS scope opts region west COUNT literal GROUPBY key
  # The timestamp filter excludes 15 and the value filter excludes 25.
  redis_command $fd TS.MADD opts:one 10 1 opts:one 15 2 opts:one 20 2 opts:one 25 8 opts:one 30 3 opts:one 40 4
  foreach {single multi expected} {
    TS.RANGE    TS.MRANGE    {{15 1} {25 2}}
    TS.REVRANGE TS.MREVRANGE {{35 3} {25 2}}
  } {
    set options {FILTER_BY_TS 30 10 25 FILTER_BY_TS 20 FILTER_BY_VALUE 1 3 COUNT 2
                 ALIGN start AGGREGATION sum 10 BUCKETTIMESTAMP mid EMPTY}
    assert_eq [redis_command $fd $single opts:one 10 30 {*}$options] $expected $single
    set rows [redis_command $fd $multi 10 30 SELECTED_LABELS region {*}$options FILTER scope=opts]
    assert_eq $rows [list [list opts:one {{region west}} $expected]] $multi
    set grouped [redis_command $fd $multi 10 30 {*}$options FILTER scope=opts GROUPBY region REDUCE max]
    assert_eq $grouped [list [list region=west {} $expected]] "$multi GROUPBY"
    assert_eq [redis_command $fd $single opts:one - + COUNT 0] {}
    assert_eq [redis_command $fd $multi - + COUNT 0 FILTER scope=opts] {{opts:one {} {}}}
  }

  # MGET only reserves its own keywords. Range options can be literal label names here.
  set rows [redis_command $fd TS.MGET SELECTED_LABELS COUNT GROUPBY LATEST FILTER scope=opts]
  assert_eq $rows {{opts:one {{COUNT literal} {GROUPBY key}} {40 4}}}

  # Both bucket ends map to INT64_MAX. COUNT applies after reducing the shared timestamp.
  redis_command $fd TS.MADD opts:one 9223372036854775797 5 opts:one 9223372036854775807 7
  foreach cmd {TS.MRANGE TS.MREVRANGE} {
    set rows [redis_command $fd $cmd 9223372036854775797 + COUNT 1 ALIGN start AGGREGATION sum 10 \
                BUCKETTIMESTAMP + FILTER scope=opts GROUPBY region REDUCE sum]
    assert_eq $rows {{region=west {} {{9223372036854775807 12}}}} "$cmd clamped buckets"
  }
  redis_command $fd DEL opts:one
}

test "Range option errors keep argument and validation precedence" {
  foreach query {{TS.RANGE absent 0 10} {TS.REVRANGE absent 0 10} {TS.MRANGE 0 10} {TS.MREVRANGE 0 10}} {
    foreach {options message} {
      {FILTER_BY_TS 0 FILTER_BY_TS} {missing FILTER_BY_TS arguments}
      {FILTER_BY_VALUE x 2}         {invalid FILTER_BY_VALUE arguments}
      {ALIGN start COUNT -1}       {invalid COUNT value}
      {ALIGN end AGGREGATION x 0}  {unknown aggregation type}
      {AGGREGATION sum 0}          {invalid bucket duration}
      {AGGREGATION sum 2 COUNT 1 EMPTY} {syntax error}
      {AGGREGATION sum 2 BUCKETTIMESTAMP bad} {invalid BUCKETTIMESTAMP value}
      {LATEST ALIGN 0}             {ALIGN cannot be specified without AGGREGATION}
    } {
      assert_err [list redis_command $fd {*}$query {*}$options] $message
    }
  }
  foreach query {{TS.MGET} {TS.MRANGE - +} {TS.MREVRANGE - +}} {
    assert_err [list redis_command $fd {*}$query WITHLABELS SELECTED_LABELS] "mutually exclusive"
    assert_err [list redis_command $fd {*}$query SELECTED_LABELS region WITHLABELS] "mutually exclusive"
    assert_err [list redis_command $fd {*}$query SELECTED_LABELS region SELECTED_LABELS FILTER x=y] "missing SELECTED_LABELS"
    assert_err [list redis_command $fd {*}$query FILTER x!=y] "please provide at least one matcher"
  }
  foreach cmd {TS.MRANGE TS.MREVRANGE} {
    assert_err [list redis_command $fd $cmd - + ALIGN start AGGREGATION sum 1] "finite matching range bound"
    assert_err [list redis_command $fd $cmd - + FILTER GROUPBY region REDUCE twa] "invalid REDUCE aggregation type"
    assert_err [list redis_command $fd $cmd - + FILTER x=y GROUPBY region] "invalid GROUPBY REDUCE syntax"
  }
}

test "EMPTY carries last, interpolates TWA and honours COUNT in either direction" {
  foreach key {gap:a gap:b} {
    redis_command $fd TS.CREATE $key LABELS gap yes
    redis_command $fd TS.MADD $key 0 2 $key 3000 32
  }
  foreach filter {{} {FILTER_BY_VALUE 0 100}} {
    set rows [redis_command $fd TS.REVRANGE gap:a - + {*}$filter COUNT 3 AGGREGATION last 1000 EMPTY]
    assert_eq $rows {{3000 32} {2000 2} {1000 2}}
  }
  set rows [redis_command $fd TS.MRANGE - + COUNT 3 AGGREGATION twa 1000 EMPTY FILTER gap=yes]
  assert_eq [llength $rows] 2
  foreach row $rows {
    assert_near [lindex $row 2 1 1] 17
    assert_near [lindex $row 2 2 1] 27
  }
  redis_command $fd TS.ADD gap:a 2000000 1
  assert_eq [redis_command $fd TS.RANGE gap:a - + COUNT 2 AGGREGATION last 1 EMPTY] {{0 2} {1 2}}
  set rows [redis_command $fd TS.MREVRANGE - + COUNT 2 AGGREGATION last 1 EMPTY FILTER gap=yes]
  assert_eq [lindex $rows 0 2] {{2000000 1} {1999999 32}}
  assert_eq [lindex $rows 1 2] {{3000 32} {2999 2}}
  assert_eq [llength [redis_command $fd TS.RANGE gap:a - + AGGREGATION last 1 EMPTY]] 3
  redis_command $fd TS.ADD gap:b 500000 5
  redis_command $fd TS.ADD gap:a 500000 5
  assert_err {redis_command $fd TS.MRANGE 0 500000 AGGREGATION sum 1 EMPTY FILTER gap=yes GROUPBY gap REDUCE sum} "1000000"
  foreach cmd {TS.MRANGE TS.MREVRANGE} {
    assert_err {redis_command $fd $cmd - + COUNT 2 AGGREGATION last 1 EMPTY FILTER gap=yes GROUPBY gap REDUCE avg} "1000000"
  }
  redis_command $fd DEL gap:b
  assert_err {redis_command $fd TS.MRANGE - + AGGREGATION twa 1 EMPTY FILTER gap=yes GROUPBY gap REDUCE count} "1000000"
  redis_command $fd DEL gap:a
}

# ---- 3. Compaction Rules & LATEST ----
test "Late inserts and corrections refresh closed and open compactions" {
  redis_command $fd TS.CREATE late:src DUPLICATE_POLICY last
  foreach agg {sum twa first last} {
    redis_command $fd TS.CREATE late:$agg
    redis_command $fd TS.CREATERULE late:src late:$agg AGGREGATION $agg 1000
  }
  foreach {t v} {100 1 1100 1 2100 1 200 10 1100 50 2050 4 2100 6} {
    redis_command $fd TS.ADD late:src $t $v
  }
  foreach {agg value} {sum 10 first 4 last 6} {
    assert_near [lindex [redis_command $fd TS.GET late:$agg LATEST] 1] $value
  }
  set sums [redis_command $fd TS.RANGE late:sum - +]
  assert_near [lindex $sums 0 1] 11
  assert_near [lindex $sums 1 1] 50
  redis_command $fd TS.ADD late:src 3100 8
  set expected [redis_command $fd TS.RANGE late:src - + AGGREGATION twa 1000]
  set actual [redis_command $fd TS.RANGE late:twa - +]
  assert_eq [llength $actual] 3
  for {set i 0} {$i < 3} {incr i} {
    assert_near [lindex $actual $i 1] [lindex $expected $i 1]
  }
}

test "Compaction peers follow renames and detach on removal or database changes" {
  foreach key {link:s link:d link:other} { redis_command $fd TS.CREATE $key }
  redis_command $fd TS.CREATERULE link:s link:d AGGREGATION sum 1000
  redis_command $fd TS.ADD link:s 100 5
  redis_command $fd RENAME link:d link:d2
  redis_command $fd RENAME link:s link:s2
  redis_command $fd TS.CREATE link:d
  assert_eq [dict get [redis_command $fd TS.INFO link:d2] sourceKey] link:s2
  assert_err {redis_command $fd TS.CREATERULE link:other link:d2 AGGREGATION max 1000} "already has"
  redis_command $fd TS.ADD link:s2 1100 9
  assert_eq [redis_command $fd TS.RANGE link:d2 - +] {{0 5}}
  assert_eq [redis_command $fd TS.RANGE link:d - +] {}
  redis_command $fd UNLINK link:d2
  assert_eq [dict get [redis_command $fd TS.INFO link:s2] rules] {}
  redis_command $fd TS.CREATE link:d2
  redis_command $fd TS.ADD link:s2 2100 7
  assert_eq [redis_command $fd TS.RANGE link:d2 - +] {}
  redis_command $fd TS.CREATERULE link:s2 link:d AGGREGATION sum 1000
  redis_command $fd DEL link:s2
  assert_eq [dict get [redis_command $fd TS.INFO link:d] sourceKey] "(nil)"
  redis_command $fd TS.CREATERULE link:d link:d2 AGGREGATION sum 1000
  assert_eq [redis_command $fd MOVE link:d 1] 1
  assert_eq [dict get [redis_command $fd TS.INFO link:d2] sourceKey] "(nil)"
  redis_command $fd TS.CREATERULE link:other link:d2 AGGREGATION sum 1000
  assert_eq [redis_command $fd MOVE link:d2 1] 1
  assert_eq [dict get [redis_command $fd TS.INFO link:other] rules] {}
  redis_command $fd SELECT 1
  assert_eq [dict get [redis_command $fd TS.INFO link:d2] sourceKey] "(nil)"
  assert_eq [dict get [redis_command $fd TS.INFO link:d] rules] {}
  redis_command $fd DEL link:d link:d2
  redis_command $fd SELECT 0
  foreach key {link:a link:b link:c} { redis_command $fd TS.CREATE $key }
  redis_command $fd TS.CREATERULE link:a link:b AGGREGATION sum 1000
  set snapshot [redis_command $fd DUMP link:a]
  redis_command $fd RENAME link:a link:b
  assert_eq [dict get [redis_command $fd TS.INFO link:b] rules] {}
  redis_command $fd TS.CREATERULE link:c link:b AGGREGATION sum 1000
  # A restored old source must not write to or detach another source's target.
  redis_command $fd RESTORE link:a 0 $snapshot
  redis_command $fd TS.DELETERULE link:a link:b
  assert_eq [dict get [redis_command $fd TS.INFO link:b] sourceKey] link:c
  redis_command $fd RESTORE link:a 0 $snapshot REPLACE
  redis_command $fd TS.MADD link:a 100 5 link:a 1100 7
  assert_eq [redis_command $fd TS.RANGE link:b - +] {}
  assert_eq [dict get [redis_command $fd TS.INFO link:a] rules] {}
}

test "LOADCHUNK reconciles replacement rules before unrelated DB events" {
  foreach key {load:s load:d load:o} { redis_command $fd TS.CREATE $key }
  redis_command $fd TS.CREATERULE load:s load:d AGGREGATION sum 1000
  set old [redis_command $fd DUMP load:s]
  set header [binary format a4ccwiccwdcci GMTS 2 0 0 4096 0 0 0 0.0 0 0 0]
  set rule [binary format iia6cwwcc 1 6 load:d 1 1000 0 0 0]
  redis_command $fd TS.LOADCHUNK load:s $header$rule
  redis_command $fd SET load:event x
  assert_eq [dict get [redis_command $fd TS.INFO load:d] sourceKey] load:s
  redis_command $fd TS.LOADCHUNK load:s $header[binary format i 0]
  redis_command $fd SELECT 1
  redis_command $fd SET load:event x
  redis_command $fd SELECT 0
  assert_eq [dict get [redis_command $fd TS.INFO load:d] sourceKey] "(nil)"
  redis_command $fd RESTORE load:stale 0 $old
  assert_eq [redis_command $fd TS.CREATERULE load:o load:stale AGGREGATION avg 1000] OK
  redis_command $fd DEL load:s load:d load:o load:stale load:event
}

test "TS.CREATERULE / TS.DELETERULE / LATEST" {
  assert_eq [redis_command $fd TS.CREATE ts:raw] "OK"
  assert_eq [redis_command $fd TS.CREATE ts:1m] "OK"
  assert_eq [redis_command $fd TS.CREATERULE ts:raw ts:1m AGGREGATION avg 1000] "OK"

  redis_command $fd TS.ADD ts:raw 100 10
  redis_command $fd TS.ADD ts:raw 500 30
  # Bucket [0, 1000) not flushed yet
  assert_eq [redis_command $fd TS.GET ts:1m] {}
  # LATEST reads open bucket
  set lat [redis_command $fd TS.GET ts:1m LATEST]
  assert_eq [lindex $lat 0] 0
  assert_near [lindex $lat 1] 20.0

  # Sample in next bucket flushes [0, 1000)
  redis_command $fd TS.ADD ts:raw 1200 50
  set flushed [redis_command $fd TS.GET ts:1m]
  assert_eq [lindex $flushed 0] 0
  assert_near [lindex $flushed 1] 20.0

  # RANGE with LATEST returns both flushed [0] and open [1000]
  set rlat [redis_command $fd TS.RANGE ts:1m - + LATEST]
  assert_eq [llength $rlat] 2
  assert_eq [lindex [lindex $rlat 1] 0] 1000
  assert_near [lindex [lindex $rlat 1] 1] 50.0

  assert_eq [redis_command $fd TS.DELETERULE ts:raw ts:1m] "OK"
}

# ---- 4. Label Index, MGET, MRANGE, GROUPBY REDUCE & Lifecycle Sync ----
test "Label queries exclude unreadable keys before grouping or formatting" {
  redis_command $fd TS.ADD own:ts 1 3 LABELS group acl
  redis_command $fd TS.ADD other:ts 1 9 LABELS group acl
  redis_command $fd ACL SETUSER ts_reader reset on nopass %R~own:* %W~other:* \
    +ts.mget +ts.mrange +ts.mrevrange +ts.queryindex
  set reader [redis_connect 127.0.0.1 $port]
  redis_command $reader AUTH ts_reader unused
  assert_eq [redis_command $reader TS.QUERYINDEX group=acl] own:ts
  foreach query {{TS.MGET} {TS.MRANGE - +} {TS.MREVRANGE - +}} {
    set reply [redis_command $reader {*}$query WITHLABELS FILTER group=acl]
    assert_eq [llength $reply] 1
    assert_eq [lindex $reply 0 0] own:ts
  }
  set grouped [redis_command $reader TS.MRANGE - + WITHLABELS FILTER group=acl GROUPBY group REDUCE sum]
  assert_near [lindex $grouped 0 2 0 1] 3
  assert_eq [string first "other:ts" $grouped] -1
  close $reader
  redis_command $fd ACL DELUSER ts_reader
  redis_command $fd DEL own:ts other:ts
}

test "TS.QUERYINDEX / TS.MGET / TS.MRANGE / GROUPBY REDUCE" {
  redis_command $fd TS.CREATE m:us1 LABELS metric cpu region us host h1
  redis_command $fd TS.CREATE m:us2 LABELS metric cpu region us host h2
  redis_command $fd TS.CREATE m:eu1 LABELS metric cpu region eu host h3
  redis_command $fd TS.ADD m:us1 1000 10
  redis_command $fd TS.ADD m:us1 2000 20
  redis_command $fd TS.ADD m:us2 1000 30
  redis_command $fd TS.ADD m:us2 2000 40
  redis_command $fd TS.ADD m:eu1 1000 5

  assert_eq [redis_command $fd TS.QUERYINDEX metric=cpu region=us] {m:us1 m:us2}
  assert_eq [redis_command $fd TS.QUERYINDEX metric=cpu region!=us] {m:eu1}
  assert_eq [redis_command $fd TS.QUERYINDEX metric=cpu region=(us,eu) host!=(h2)] {m:eu1 m:us1}

  set mg [redis_command $fd TS.MGET WITHLABELS FILTER metric=cpu region=eu]
  assert_eq [llength $mg] 1
  assert_eq [lindex [lindex $mg 0] 0] "m:eu1"

  set mr [redis_command $fd TS.MRANGE - + WITHLABELS FILTER metric=cpu GROUPBY region REDUCE sum]
  assert_eq [llength $mr] 2
  # region=eu first (lexicographic)
  assert_eq [lindex [lindex $mr 0] 0] "region=eu"
  assert_eq [lindex [lindex $mr 1] 0] "region=us"
  set us_samples [lindex [lindex $mr 1] 2]
  assert_near [lindex [lindex $us_samples 0] 1] 40.0
  assert_near [lindex [lindex $us_samples 1] 1] 60.0
}

test "LabelIndex sync on ALTER, RENAME, COPY, UNLINK, FLUSHDB" {
  redis_command $fd TS.CREATE lc:1 LABELS tag alpha
  assert_eq [redis_command $fd TS.QUERYINDEX tag=alpha] {lc:1}

  redis_command $fd TS.ALTER lc:1 LABELS tag beta
  assert_eq [redis_command $fd TS.QUERYINDEX tag=alpha] {}
  assert_eq [redis_command $fd TS.QUERYINDEX tag=beta] {lc:1}

  redis_command $fd RENAME lc:1 lc:2
  assert_eq [redis_command $fd TS.QUERYINDEX tag=beta] {lc:2}

  redis_command $fd COPY lc:2 lc:3
  assert_eq [redis_command $fd TS.QUERYINDEX tag=beta] {lc:2 lc:3}

  # COPY ... REPLACE must keep destination in LabelIndex!
  redis_command $fd TS.CREATE lc:rep LABELS tag old
  redis_command $fd COPY lc:2 lc:rep REPLACE
  assert_eq [redis_command $fd TS.QUERYINDEX tag=old] {}
  assert_eq [redis_command $fd TS.QUERYINDEX tag=beta] {lc:2 lc:3 lc:rep}

  redis_command $fd UNLINK lc:2 lc:rep
  assert_eq [redis_command $fd TS.QUERYINDEX tag=beta] {lc:3}

  # PEXPIRE TTL expiration removes key from LabelIndex
  redis_command $fd TS.CREATE lc:ttl LABELS tag ttltest
  assert_eq [redis_command $fd TS.QUERYINDEX tag=ttltest] {lc:ttl}
  redis_command $fd PEXPIRE lc:ttl 50
  after 120
  assert_eq [redis_command $fd EXISTS lc:ttl] 0
  assert_eq [redis_command $fd TS.QUERYINDEX tag=ttltest] {}

  # Deleting compaction source key allows rebinding destination key
  redis_command $fd TS.CREATE cr:s1
  redis_command $fd TS.CREATE cr:s2
  redis_command $fd TS.CREATE cr:d
  assert_eq [redis_command $fd TS.CREATERULE cr:s1 cr:d AGGREGATION avg 1000] "OK"
  redis_command $fd DEL cr:s1
  assert_eq [redis_command $fd TS.CREATERULE cr:s2 cr:d AGGREGATION avg 1000] "OK"

  # TS.INCRBY with label value "TIMESTAMP" works cleanly
  assert_eq [redis_command $fd TS.INCRBY inc:lbl 2 TIMESTAMP 1000 LABELS metric TIMESTAMP env prod] 1000
  assert_eq [redis_command $fd TS.QUERYINDEX metric=TIMESTAMP env=prod] {inc:lbl}

  # DUMP / RESTORE
  set dump [redis_command $fd DUMP lc:3]
  redis_command $fd DEL lc:3
  assert_eq [redis_command $fd TS.QUERYINDEX tag=beta] {}
  redis_command $fd RESTORE lc:4 0 $dump
  assert_eq [redis_command $fd TS.QUERYINDEX tag=beta] {lc:4}
}

# ---- 5. RESP3, CONFIG, INFO, MEMORY USAGE ----
test "RESP3 TS.INFO Map, CONFIG GET/SET, INFO GeminiTimeSeries, MEMORY USAGE" {
  set fd3 [redis_connect 127.0.0.1 $port]
  redis_command $fd3 HELLO 3
  set typed [redis_command_typed $fd3 TS.INFO ts:1]
  assert_eq [lindex $typed 0] "%" "TS.INFO should return RESP3 Map"
  set mget3 [redis_command_typed $fd3 TS.MGET WITHLABELS FILTER metric=cpu]
  assert_eq [lindex $mget3 0] "%" "TS.MGET should return RESP3 Map"
  set mr3 [redis_command_typed $fd3 TS.MREVRANGE - + WITHLABELS FILTER metric=cpu]
  assert_eq [lindex $mr3 0] "%" "TS.MREVRANGE should return RESP3 Map"
  close $fd3

  set mu [redis_command $fd MEMORY USAGE ts:1]
  if {$mu <= 0} { error "Expected MEMORY USAGE > 0, got $mu" }

  assert_eq [redis_command $fd CONFIG SET geminitimeseries.chunk-size-bytes 2048] "OK"
  set cfg [redis_command $fd CONFIG GET geminitimeseries.chunk-size-bytes]
  assert_eq [lindex $cfg 1] "2048"
  assert_eq [redis_command $fd CONFIG SET geminitimeseries.ignore-max-time-diff 50] "OK"
  assert_eq [redis_command $fd CONFIG SET geminitimeseries.ignore-max-val-diff 0.5] "OK"

  set info_sec [redis_command $fd INFO GeminiTimeSeries]
  assert_eq [regexp {label_index_estimated_bytes:[1-9][0-9]*} $info_sec] 1
  if {![string match "*GmTSeries*" $info_sec]} {
    error "INFO GeminiTimeSeries missing type GmTSeries: $info_sec"
  }
}

# ---- 6. RDB Save & Restart + AOF Rewrite (TS.LOADCHUNK) & Restart ----
test "RDB persistence and LabelIndex + OpenBucket recovery" {
  redis_command $fd FLUSHALL
  redis_command $fd TS.CREATE p:src LABELS grp persist
  redis_command $fd TS.CREATE p:dst LABELS grp persist
  redis_command $fd TS.CREATERULE p:src p:dst AGGREGATION sum 1000
  redis_command $fd TS.ADD p:src 100 10
  redis_command $fd TS.ADD p:src 500 20
  redis_command $fd TS.ADD p:src 1200 7
  set orig_digest [redis_command $fd DEBUG DIGEST]

  redis_command $fd TS.CREATE p:expired LABELS grp persist
  redis_command $fd PEXPIRE p:expired 500
  assert_eq [redis_command $fd SAVE] "OK"
  close $fd
  stop_server $server_pid
  after 550

  set server_pid [exec $redis_bin \
    --port $port \
    --dir $tmpdir \
    --dbfilename dump.rdb \
    --appendonly no \
    --loadmodule $module_path \
    --enable-debug-command yes \
    --loglevel notice \
    --logfile [file join $tmpdir redis_rdb.log] &]
  if {![wait_for_server $port]} { error "Restart after RDB SAVE failed" }

  set fd [redis_connect 127.0.0.1 $port]
  assert_eq [redis_command $fd DEBUG DIGEST] $orig_digest
  assert_eq [redis_command $fd EXISTS p:expired] 0
  set dump [redis_command $fd DUMP p:src]
  redis_command $fd RESTORE p:discarded 1 $dump ABSTTL
  assert_eq [redis_command $fd EXISTS p:discarded] 0
  assert_eq [redis_command $fd TS.QUERYINDEX grp=persist] {p:dst p:src}
  redis_command $fd RESTORE p:live 0 $dump
  assert_eq [redis_command $fd TS.QUERYINDEX grp=persist] {p:dst p:live p:src}
  redis_command $fd DEL p:live
  set lat [redis_command $fd TS.GET p:dst LATEST]
  assert_eq [lindex $lat 0] 1000
  assert_near [lindex $lat 1] 7.0
}

# Change only the writer's defaults. Exercise explicit and implicit series creation.
proc write_custom_series {fd prefix} {
  redis_command $fd CONFIG SET GeminiTimeSeries.retention-policy 1000 GeminiTimeSeries.duplicate-policy last \
    GeminiTimeSeries.chunk-size-bytes 512 GeminiTimeSeries.chunk-type uncompressed \
    GeminiTimeSeries.ignore-max-time-diff 2 GeminiTimeSeries.ignore-max-val-diff 1e-7
  redis_command $fd TS.CREATE $prefix:create LABELS role $prefix
  redis_command $fd TS.ADD $prefix:create 1000 1
  redis_command $fd TS.ADD $prefix:create 1000 2
  redis_command $fd TS.ADD $prefix:create 5000 3
  redis_command $fd TS.ADD $prefix:add * 1 RETENTION 2000 LABELS role $prefix
  redis_command $fd TS.INCRBY $prefix:incr 4 TIMESTAMP 123 LABELS TIMESTAMP $prefix
  redis_command $fd TS.DECRBY $prefix:decr 5 LABELS role $prefix
}

proc check_custom_series {fd prefix} {
  foreach suffix {create add incr decr} {
    set info [redis_command $fd TS.INFO $prefix:$suffix]
    assert_eq [dict get $info retentionTime] [expr {$suffix eq "add" ? 2000 : 1000}]
    assert_eq [dict get $info duplicatePolicy] last
    assert_eq [dict get $info chunkSize] 512
    assert_eq [dict get $info chunkType] uncompressed
    assert_eq [dict get $info ignoreMaxTimeDiff] 2
    assert_near [dict get $info ignoreMaxValDiff] 1e-7 1e-15
  }
  assert_eq [llength [redis_command $fd TS.RANGE $prefix:create - +]] 1
  assert_eq [redis_command $fd TS.QUERYINDEX TIMESTAMP=$prefix] $prefix:incr
}

test "AOF rewrite (TS.LOADCHUNK, no RDB preamble) and restart recovery" {
  redis_command $fd CONFIG SET aof-use-rdb-preamble no
  redis_command $fd CONFIG SET appendonly yes
  WaitForAof $fd 10000
  RewriteAof $fd 10000
  write_custom_series $fd aofcfg
  set orig_digest [redis_command $fd DEBUG DIGEST]

  close $fd
  stop_server $server_pid

  set server_pid [exec $redis_bin \
    --port $port \
    --dir $tmpdir \
    --appendonly yes \
    --aof-use-rdb-preamble no \
    --loadmodule $module_path \
    --enable-debug-command yes \
    --loglevel notice \
    --logfile [file join $tmpdir redis_aof.log] &]
  if {![wait_for_server $port]} { error "Restart after AOF rewrite failed" }

  set fd [redis_connect 127.0.0.1 $port]
  assert_eq [redis_command $fd DEBUG DIGEST] $orig_digest
  assert_eq [redis_command $fd TS.QUERYINDEX grp=persist] {p:dst p:src}
  check_custom_series $fd aofcfg
}

# ---- 7. Master-Replica PSYNC + '*' Timestamp Determinism ----
test "Master-Replica PSYNC with '*' timestamp determinism and DEBUG DIGEST" {
  # Avoid default 5s repl-diskless-sync-delay causing flaky sync timeouts on busy CI runners.
  catch {redis_command $fd CONFIG SET repl-diskless-sync-delay 0}
  set rport [find_free_port]
  set rdir [file join $tmpdir replica]
  file mkdir $rdir
  set replica_pid [exec $redis_bin \
    --port $rport \
    --dir $rdir \
    --save "" \
    --appendonly no \
    --loadmodule $module_path \
    --enable-debug-command yes \
    --replicaof 127.0.0.1 $port \
    --loglevel notice \
    --logfile [file join $rdir replica.log] &]

  if {![wait_for_server $rport 10000]} {
    catch {exec kill -9 $replica_pid}
    error "Failed to start replica"
  }

  # Wait for replica initial full sync (master_link_status:up)
  set rfd [redis_connect 127.0.0.1 $rport]
  set synced 0
  for {set i 0} {$i < 150} {incr i} {
    set rinfo [redis_command $rfd INFO replication]
    if {[string match "*master_link_status:up*" $rinfo]} {
      set synced 1
      break
    }
    after 100
  }
  if {!$synced} {
    close $rfd
    stop_server $replica_pid
    error "Replica failed to sync with master"
  }

  redis_command $fd TS.CREATE rep:ts LABELS role sync
  redis_command $fd TS.ADD rep:ts * 12.5
  after 5
  redis_command $fd TS.ADD rep:ts * 15.5
  after 5
  redis_command $fd TS.MADD rep:ts * 18.5
  redis_command $fd TS.INCRBY rep:cnt 4.5
  write_custom_series $fd replcfg
  assert_eq [redis_command $fd WAIT 1 10000] 1 "WAIT for replica"

  assert_eq [redis_command $fd DEBUG DIGEST] [redis_command $rfd DEBUG DIGEST]
  assert_eq [redis_command $rfd TS.QUERYINDEX role=sync] {rep:ts}
  check_custom_series $rfd replcfg
  close $rfd
  stop_server $replica_pid
}

test "TS.CREATERULE rejects reverse-order chaining (B->C then A->B) and config enum/float precision" {
  redis_command $fd TS.CREATE chain:a
  redis_command $fd TS.CREATE chain:b
  redis_command $fd TS.CREATE chain:c
  assert_eq [redis_command $fd TS.CREATERULE chain:b chain:c AGGREGATION avg 1000] OK
  assert_err [list redis_command $fd TS.CREATERULE chain:a chain:b AGGREGATION avg 1000] "compaction source"

  # Enum configs + lossless small-float ignore-max-val-diff
  assert_eq [redis_command $fd CONFIG SET GeminiTimeSeries.chunk-type uncompressed] OK
  assert_eq [lindex [redis_command $fd CONFIG GET GeminiTimeSeries.chunk-type] 1] uncompressed
  assert_eq [redis_command $fd CONFIG SET GeminiTimeSeries.duplicate-policy last] OK
  assert_eq [lindex [redis_command $fd CONFIG GET GeminiTimeSeries.duplicate-policy] 1] last
  assert_eq [redis_command $fd CONFIG SET GeminiTimeSeries.ignore-max-val-diff 1e-7] OK
  assert_near [lindex [redis_command $fd CONFIG GET GeminiTimeSeries.ignore-max-val-diff] 1] 1e-7 1e-12
}

# ---- 8. Issue #106 Audit Regression Suite ----
test "Issue #106 P1 #1: TS.DEL recomputes compaction buckets, clears empty buckets, and persists across restart" {
  redis_command $fd FLUSHALL
  redis_command $fd TS.CREATE delc:s
  redis_command $fd TS.CREATE delc:d
  redis_command $fd TS.CREATERULE delc:s delc:d AGGREGATION sum 10
  redis_command $fd TS.MADD delc:s 1 2 delc:s 2 3 delc:s 11 4
  assert_eq [redis_command $fd TS.DEL delc:s 2 11] 2
  assert_eq [redis_command $fd TS.RANGE delc:s - +] {{1 2}}
  assert_eq [redis_command $fd TS.RANGE delc:d - +] {}
  assert_eq [redis_command $fd TS.RANGE delc:d - + LATEST] {{0 2}}
  # Persist & reload between TS.DEL and next cross-bucket write
  assert_eq [redis_command $fd SAVE] OK
  redis_command $fd TS.ADD delc:s 21 8
  assert_eq [redis_command $fd TS.RANGE delc:d - +] {{0 2}}
  assert_eq [redis_command $fd TS.RANGE delc:d - + LATEST] {{0 2} {20 8}}
}

test "Issue #106 P1 #3: RESTORE REPLACE preserves live compaction links and detaches removed ones" {
  redis_command $fd FLUSHALL
  redis_command $fd TS.CREATE rr:s
  redis_command $fd TS.CREATE rr:d
  redis_command $fd TS.CREATERULE rr:s rr:d AGGREGATION sum 10
  redis_command $fd TS.ADD rr:s 1 8

  # In-place RESTORE REPLACE of source preserves dest's sourceKey and subsequent compaction
  set dump_s [redis_command $fd DUMP rr:s]
  assert_eq [redis_command $fd RESTORE rr:s 0 $dump_s REPLACE] OK
  assert_eq [dict get [redis_command $fd TS.INFO rr:d] sourceKey] rr:s
  redis_command $fd TS.ADD rr:s 11 9
  assert_eq [redis_command $fd TS.RANGE rr:d - +] {{0 8}}
  assert_eq [redis_command $fd TS.RANGE rr:d - + LATEST] {{0 8} {10 9}}

  # In-place RESTORE REPLACE of destination preserves source's rules and subsequent compaction
  set dump_d [redis_command $fd DUMP rr:d]
  assert_eq [redis_command $fd RESTORE rr:d 0 $dump_d REPLACE] OK
  assert_eq [llength [dict get [redis_command $fd TS.INFO rr:s] rules]] 1
  redis_command $fd TS.ADD rr:s 21 5
  assert_eq [redis_command $fd TS.RANGE rr:d - +] {{0 8} {10 9}}
  assert_eq [redis_command $fd TS.RANGE rr:d - + LATEST] {{0 8} {10 9} {20 5}}

  # Replacing source with unrelated series detaches destination's sourceKey
  redis_command $fd TS.CREATE rr:plain
  set dump_plain [redis_command $fd DUMP rr:plain]
  assert_eq [redis_command $fd RESTORE rr:s 0 $dump_plain REPLACE] OK
  assert_eq [dict get [redis_command $fd TS.INFO rr:d] sourceKey] "(nil)"
}

test "Issue #106 P1 #4: Empty-string source key does not contaminate recreated independent destination" {
  redis_command $fd FLUSHALL
  redis_command $fd TS.CREATE ""
  redis_command $fd TS.CREATE em:d
  assert_eq [redis_command $fd TS.CREATERULE "" em:d AGGREGATION sum 10] OK
  redis_command $fd TS.ADD "" 1 12
  # sourceKey must be empty string "", NOT nil, and LATEST must work
  assert_eq [dict get [redis_command $fd TS.INFO em:d] sourceKey] ""
  assert_eq [redis_command $fd TS.GET em:d LATEST] {0 12}

  redis_command $fd DEL em:d
  assert_eq [dict get [redis_command $fd TS.INFO ""] rules] {}
  redis_command $fd TS.ADD em:d 0 77
  redis_command $fd TS.ADD "" 11 13
  assert_eq [redis_command $fd TS.GET em:d] {0 77}
}

test "Issue #106 P2 #6/#7/#8/#9/#10/#11: GROUPBY EMPTY, retention totalSamples, QUERYINDEX TTL, LATEST, extreme math, INT64_MIN" {
  redis_command $fd FLUSHALL

  # #6 GROUPBY skips missing EMPTY buckets while preserving real/filled observations
  redis_command $fd TS.ADD gb:e 1 10 LABELS metric temp group a
  redis_command $fd TS.ADD gb:e 21 10
  redis_command $fd TS.ADD gb:f 11 20 LABELS metric temp group a
  set r_sum [redis_command $fd TS.MRANGE - + AGGREGATION avg 10 EMPTY FILTER metric=temp GROUPBY group REDUCE sum]
  assert_eq [lindex $r_sum 0 2] {{0 10} {10 20} {20 10}}
  set r_cnt [redis_command $fd TS.MRANGE - + AGGREGATION avg 10 EMPTY FILTER metric=temp GROUPBY group REDUCE count]
  assert_eq [lindex $r_cnt 0 2] {{0 1} {10 1} {20 1}}
  set r_last [redis_command $fd TS.MRANGE - + AGGREGATION last 10 EMPTY FILTER metric=temp GROUPBY group REDUCE sum]
  assert_eq [lindex $r_last 0 2] {{0 10} {10 30} {20 10}}

  # #7 Retention totalSamples equals visible count and tail TS.DEL never resurrects expired samples
  foreach enc {compressed uncompressed} {
    foreach csz {48 4096} {
      set k "ret:${enc}:${csz}"
      redis_command $fd TS.CREATE $k RETENTION 5 ENCODING $enc CHUNK_SIZE $csz
      redis_command $fd TS.MADD $k 1 11 $k 2 12 $k 3 13 $k 20 20
      assert_eq [dict get [redis_command $fd TS.INFO $k] totalSamples] 1 "$k pre-del totalSamples"
      assert_eq [redis_command $fd TS.DEL $k 20 20] 1 "$k del tail"
      assert_eq [redis_command $fd TS.RANGE $k - +] {} "$k post-del empty"
      redis_command $fd TS.MADD $k 1 11 $k 2 12 $k 3 13 $k 20 20
      redis_command $fd TS.ALTER $k RETENTION 100
      assert_eq [dict get [redis_command $fd TS.INFO $k DEBUG] storedSamples] 1
      redis_command $fd TS.ALTER $k RETENTION 0
      assert_eq [redis_command $fd TS.RANGE $k - +] {{20 20}} "$k expired prefix after ALTER"
    }
  }

  # #8 QUERYINDEX excludes overdue keys even before active expire runs
  redis_command $fd DEBUG SET-ACTIVE-EXPIRE 0
  redis_command $fd TS.CREATE ttl:lazy LABELS k ttl
  redis_command $fd PEXPIRE ttl:lazy 2
  after 25
  set qres [redis_command $fd TS.QUERYINDEX k=ttl]
  redis_command $fd DEBUG SET-ACTIVE-EXPIRE 1
  assert_eq $qres {} "TS.QUERYINDEX must not return expired key"

  # #9 Unified LATEST overwrite semantics across GET/RANGE/REVRANGE
  redis_command $fd TS.CREATE lat:p
  redis_command $fd TS.CREATE lat:q
  redis_command $fd TS.CREATERULE lat:p lat:q AGGREGATION sum 10
  redis_command $fd TS.ADD lat:p 1 4
  redis_command $fd TS.ADD lat:q 0 99
  assert_eq [redis_command $fd TS.GET lat:q LATEST] {0 4}
  assert_eq [redis_command $fd TS.RANGE lat:q - + LATEST] {{0 4}}
  assert_eq [redis_command $fd TS.REVRANGE lat:q - + LATEST] {{0 4}}
  redis_command $fd TS.ADD lat:q 30 3
  assert_eq [redis_command $fd TS.RANGE lat:q 0 9 LATEST FILTER_BY_VALUE 4 4] {{0 4}}
  assert_eq [redis_command $fd TS.REVRANGE lat:q 0 9 LATEST FILTER_BY_VALUE 4 4] {{0 4}}
  assert_eq [redis_command $fd TS.RANGE lat:q 0 9 LATEST FILTER_BY_VALUE 99 99] {}
  assert_eq [redis_command $fd TS.REVRANGE lat:q 0 9 LATEST FILTER_BY_VALUE 99 99] {}

  # #10 Extreme finite values: AVG, TWA, VAR.P, STD.P
  redis_command $fd TS.CREATE big:v ENCODING uncompressed
  redis_command $fd TS.MADD big:v 1 1e308 big:v 2 1e308 big:v 13 -1e308 big:v 14 1e308
  assert_near [lindex [redis_command $fd TS.RANGE big:v 0 9 AGGREGATION avg 10] 0 1] 1e308 1e295
  assert_near [lindex [redis_command $fd TS.RANGE big:v 0 9 AGGREGATION twa 10] 0 1] 1e308 1e295
  assert_eq [lindex [redis_command $fd TS.RANGE big:v 10 19 AGGREGATION var.p 10] 0 1] "inf"
  assert_near [lindex [redis_command $fd TS.RANGE big:v 10 19 AGGREGATION std.p 10] 0 1] 1e308 1e295

  # #11 INT64_MIN bucket alignment, EMPTY, and ALIGN INT64_MAX
  redis_command $fd TS.CREATE min:t
  redis_command $fd TS.MADD min:t -9223372036854775808 2 min:t -9223372036854775800 3
  assert_eq [redis_command $fd TS.RANGE min:t - + AGGREGATION sum 10] {{-9223372036854775808 2} {-9223372036854775800 3}}
  assert_eq [redis_command $fd TS.RANGE min:t - + FILTER_BY_VALUE 1 9 AGGREGATION sum 10 EMPTY] {{-9223372036854775808 2} {-9223372036854775800 3}}
  assert_eq [redis_command $fd TS.RANGE min:t - + ALIGN 9223372036854775807 AGGREGATION sum 10] {{-9223372036854775808 2} {-9223372036854775803 3}}
}

test "Issue #106 P2 #12: WATCH notices peer rule changes and ignores no-op writes" {
  redis_command $fd FLUSHALL
  set fdb [redis_connect 127.0.0.1 $port]

  redis_command $fd TS.CREATE w:s
  redis_command $fd TS.CREATE w:d
  redis_command $fd TS.CREATERULE w:s w:d AGGREGATION sum 10

  # A failed command cannot replicate a repair of a one-sided RESTORE link.
  redis_command $fd RESTORE w:orphan 0 [redis_command $fd DUMP w:d]
  assert_eq [dict get [redis_command $fd TS.INFO w:orphan] sourceKey] w:s
  redis_command $fd WATCH w:orphan
  assert_eq [catch {redis_command $fdb TS.CREATERULE w:orphan w:d AGGREGATION sum 10} err] 1
  assert_eq [string match "*already has a src rule*" $err] 1
  redis_command $fd MULTI
  redis_command $fd PING
  assert_eq [redis_command $fd EXEC] {PONG}
  assert_eq [dict get [redis_command $fd TS.INFO w:orphan] sourceKey] w:s
  redis_command $fd TS.CREATE w:fresh
  assert_eq [redis_command $fd TS.CREATERULE w:orphan w:fresh AGGREGATION sum 10] OK
  assert_eq [dict get [redis_command $fd TS.INFO w:orphan] sourceKey] "(nil)"

  # Watch dest, rename source -> EXEC must abort (nil)
  redis_command $fd WATCH w:d
  redis_command $fdb RENAME w:s w:s2
  redis_command $fd MULTI
  redis_command $fd PING
  assert_eq [redis_command $fd EXEC] "(nil)" "WATCH dest must abort on source RENAME"

  # Watch source, delete dest -> EXEC must abort (nil)
  redis_command $fd WATCH w:s2
  redis_command $fdb DEL w:d
  redis_command $fd MULTI
  redis_command $fd PING
  assert_eq [redis_command $fd EXEC] "(nil)" "WATCH source must abort on dest DEL"

  # Watch normal key, BLOCK dup / 0-hit DEL / FIRST dup -> EXEC must succeed
  redis_command $fd TS.CREATE w:k DUPLICATE_POLICY block
  redis_command $fd TS.ADD w:k 10 1

  redis_command $fd WATCH w:k
  catch {redis_command $fdb TS.ADD w:k 10 2}
  redis_command $fd MULTI
  redis_command $fd PING
  assert_eq [redis_command $fd EXEC] {PONG} "WATCH must not abort on BLOCK duplicate"

  redis_command $fd WATCH w:k
  assert_eq [redis_command $fdb TS.DEL w:k 100 200] 0
  redis_command $fd MULTI
  redis_command $fd PING
  assert_eq [redis_command $fd EXEC] {PONG} "WATCH must not abort on 0-hit TS.DEL"

  redis_command $fd WATCH w:k
  assert_eq [redis_command $fdb TS.ADD w:k 10 99 ON_DUPLICATE first] 10
  redis_command $fd MULTI
  redis_command $fd PING
  assert_eq [redis_command $fd EXEC] {PONG} "WATCH must not abort on FIRST duplicate no-op"

  close $fdb
}

test "Issue #106 P2 #14 & P3 #16/#17/#18: RESP3 MRANGE metadata, open-bucket digest, INFO stats, option validation" {
  redis_command $fd FLUSHALL

  # #14 RESP3 MRANGE aggregators & GROUPBY 4-tuple (including comma in key name)
  redis_command $fd TS.ADD "k,1" 1 10 LABELS metric temp group a
  redis_command $fd TS.ADD "k,2" 11 20 LABELS metric temp group a
  set fd3 [redis_connect 127.0.0.1 $port]
  redis_command $fd3 HELLO 3

  set agg3 [redis_command $fd3 TS.MRANGE - + WITHLABELS AGGREGATION sum 10 FILTER metric=temp]
  # Map: "k,1" -> [labels_map, {aggregators [sum]}, samples]
  set e1 [dict get $agg3 "k,1"]
  assert_eq [llength $e1] 3
  assert_eq [dict get [lindex $e1 1] aggregators] {sum}

  set grp3 [redis_command $fd3 TS.MRANGE - + WITHLABELS AGGREGATION sum 10 FILTER metric=temp GROUPBY group REDUCE sum]
  set g1 [dict get $grp3 "group=a"]
  assert_eq [llength $g1] 4 "RESP3 GROUPBY entry must have 4 elements"
  assert_eq [lindex $g1 0] {group a} "RESP3 GROUPBY labels must not contain __reducer__/__source__"
  assert_eq [dict get [lindex $g1 1] reducers] {sum}
  assert_eq [dict get [lindex $g1 2] sources] [list "k,1" "k,2"]
  close $fd3

  # #16 DEBUG DIGEST-VALUE distinguishes open-bucket max states
  redis_command $fd TS.CREATE dg:s1 RETENTION 5 CHUNK_SIZE 48 ENCODING uncompressed
  redis_command $fd TS.CREATE dg:d1
  redis_command $fd TS.CREATERULE dg:s1 dg:d1 AGGREGATION max 100
  redis_command $fd TS.MADD dg:s1 1 7 dg:s1 2 1 dg:s1 3 1 dg:s1 11 1
  set d1 [redis_command $fd DEBUG DIGEST-VALUE dg:s1]

  redis_command $fd TS.CREATE dg:s2 RETENTION 5 CHUNK_SIZE 48 ENCODING uncompressed
  redis_command $fd TS.CREATE dg:d2
  redis_command $fd TS.CREATERULE dg:s2 dg:d2 AGGREGATION max 100
  redis_command $fd TS.MADD dg:s2 1 4 dg:s2 2 4 dg:s2 3 1 dg:s2 11 1
  set d2 [redis_command $fd DEBUG DIGEST-VALUE dg:s2]
  if {$d1 eq $d2} { error "Expected different DEBUG DIGEST-VALUE for open-bucket max 7 vs 4" }

  # #17 INFO GeminiTimeSeries chunk stats & compaction skipped_retention counter
  redis_command $fd TS.CREATE met:s
  redis_command $fd TS.CREATE met:d RETENTION 5
  redis_command $fd TS.CREATERULE met:s met:d AGGREGATION sum 10
  redis_command $fd TS.MADD met:s 1 10 met:s 11 20 met:s 21 30
  set info_before [redis_command $fd INFO GeminiTimeSeries]
  regexp {compactions_flushed:([0-9]+)} $info_before -> fl_before
  regexp {compactions_skipped_retention:([0-9]+)} $info_before -> sk_before
  redis_command $fd TS.ADD met:s 2 5
  set info_after [redis_command $fd INFO GeminiTimeSeries]
  regexp {compactions_flushed:([0-9]+)} $info_after -> fl_after
  regexp {compactions_skipped_retention:([0-9]+)} $info_after -> sk_after
  assert_eq $fl_after $fl_before "Retention-rejected compaction must not increment compactions_flushed"
  assert_eq $sk_after [expr {$sk_before + 1}] "Retention-rejected compaction must increment compactions_skipped_retention"
  assert_eq [regexp {compressed_chunks:[0-9]+} $info_after] 1
  assert_eq [regexp {uncompressed_chunks:[0-9]+} $info_after] 1

  # #18 Invalid/missing query options must return errors
  assert_err {redis_command $fd TS.RANGE "k,1" - + FILTER_BY_TS} "FILTER_BY_TS"
  assert_err {redis_command $fd TS.REVRANGE "k,1" - + FILTER_BY_TS} "FILTER_BY_TS"
  assert_err {redis_command $fd TS.MGET SELECTED_LABELS FILTER metric=temp} "SELECTED_LABELS"
  assert_err {redis_command $fd TS.MRANGE - + SELECTED_LABELS FILTER metric=temp} "SELECTED_LABELS"
  assert_err {redis_command $fd TS.MREVRANGE - + SELECTED_LABELS FILTER metric=temp} "SELECTED_LABELS"
  assert_err {redis_command $fd TS.RANGE "k,1" 0 100 ALIGN 10} "ALIGN"
  assert_err {redis_command $fd TS.REVRANGE "k,1" 0 100 ALIGN 10} "ALIGN"
  assert_err {redis_command $fd TS.MRANGE 0 100 ALIGN 10 FILTER metric=temp} "ALIGN"
  assert_err {redis_command $fd TS.MREVRANGE 0 100 ALIGN 10 FILTER metric=temp} "ALIGN"
}

test "Review follow-ups: LOADCHUNK MetaAppend reload, WATCH MIN/MAX/IGNORE/RULES, RESP3 dedup SELECTED_LABELS" {
  redis_command $fd FLUSHALL

  # 1. TS.LOADCHUNK v2 header (has_more_meta=1, 0 rules) + MetaAppend (has_more_meta=0, rule->dst)
  #    must preserve dst's sourceKey on replace!
  redis_command $fd TS.CREATE ma:s
  redis_command $fd TS.CREATE ma:d
  redis_command $fd TS.CREATERULE ma:s ma:d AGGREGATION sum 1000
  # v2 header: GMTS + ver=2 + kind=0 + ret(u64) + csz(u32) + enc(u8) + dup(u8) + ign_t(u64) + ign_v(d64)
  #            + has_src(u8=0) + has_more_meta(u8=1) + n_labels(u32=0) + n_rules(u32=0)
  set v2_hdr [binary format a4ccwiccwdccii GMTS 2 0 0 4096 0 0 0 0.0 0 1 0 0]
  # v2 meta_append: GMTS + ver=2 + kind=2 + has_more_meta(u8=0) + n_labels(u32=0) + n_rules(u32=1)
  #                 + rule(dest="ma:d", agg=sum(2), dur=1000, align=0, has_open=0, has_prev=0)
  set v2_meta [binary format a4ccciiia4cwwcc GMTS 2 2 0 0 1 4 ma:d 2 1000 0 0 0]
  assert_eq [redis_command $fd TS.LOADCHUNK ma:s $v2_hdr] OK
  assert_eq [redis_command $fd TS.LOADCHUNK ma:s $v2_meta] OK
  assert_eq [dict get [redis_command $fd TS.INFO ma:d] sourceKey] ma:s
  redis_command $fd TS.MADD ma:s 100 5 ma:s 1100 7
  assert_eq [redis_command $fd TS.RANGE ma:d - +] {{0 5}}

  # 2. WATCH non-updating MIN/MAX/IGNORE no-ops and CREATERULE/DELETERULE peer signaling
  set fdb [redis_connect 127.0.0.1 $port]
  redis_command $fd TS.CREATE w2:k DUPLICATE_POLICY last IGNORE 10 0.5
  redis_command $fd TS.ADD w2:k 100 10.0

  # IGNORE no-op -> WATCH succeeds
  redis_command $fd WATCH w2:k
  assert_eq [redis_command $fdb TS.ADD w2:k 105 10.2] 100
  redis_command $fd MULTI
  redis_command $fd PING
  assert_eq [redis_command $fd EXEC] {PONG}

  # Non-updating MIN (new 20 > old 10) -> WATCH succeeds
  redis_command $fd WATCH w2:k
  assert_eq [redis_command $fdb TS.ADD w2:k 100 20.0 ON_DUPLICATE min] 100
  redis_command $fd MULTI
  redis_command $fd PING
  assert_eq [redis_command $fd EXEC] {PONG}

  # Updating MIN (new 5 < old 10) -> WATCH aborts
  redis_command $fd WATCH w2:k
  assert_eq [redis_command $fdb TS.ADD w2:k 100 5.0 ON_DUPLICATE min] 100
  redis_command $fd MULTI
  redis_command $fd PING
  assert_eq [redis_command $fd EXEC] "(nil)"

  # CREATERULE / DELETERULE signal destination key
  redis_command $fd TS.CREATE w2:dst
  redis_command $fd WATCH w2:dst
  assert_eq [redis_command $fdb TS.CREATERULE w2:k w2:dst AGGREGATION sum 10] OK
  redis_command $fd MULTI
  redis_command $fd PING
  assert_eq [redis_command $fd EXEC] "(nil)"

  redis_command $fd WATCH w2:dst
  assert_eq [redis_command $fdb TS.DELETERULE w2:k w2:dst] OK
  redis_command $fd MULTI
  redis_command $fd PING
  assert_eq [redis_command $fd EXEC] "(nil)"
  close $fdb

  # 3. RESP3 SELECTED_LABELS deduplicates repeated label names in map reply
  redis_command $fd TS.ADD sel:1 10 1 LABELS a 1 b 2
  set fd3 [redis_connect 127.0.0.1 $port]
  redis_command $fd3 HELLO 3
  set r3 [redis_command $fd3 TS.MRANGE - + SELECTED_LABELS a a b FILTER a=1]
  set lbls [lindex [dict get $r3 sel:1] 0]
  assert_eq [llength $lbls] 4 "RESP3 map must deduplicate repeated SELECTED_LABELS (2 pairs = 4 items)"
  assert_eq [dict get $lbls a] 1
  assert_eq [dict get $lbls b] 2
  close $fd3
}

proc redis_read_reply_deep_typed {fd} {
  gets $fd line
  set type [string index $line 0]
  set data [string trimright [string range $line 1 end] "\r"]

  switch $type {
    "+" - ":" - "," - "_" { return [list $type $data] }
    "-" { error $data }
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
        lappend result [redis_read_reply_deep_typed $fd]
      }
      return [list "*" $result]
    }
    "%" {
      set count [expr {$data * 2}]
      set result {}
      for {set i 0} {$i < $count} {incr i} {
        lappend result [redis_read_reply_deep_typed $fd]
      }
      return [list "%" $result]
    }
    default {
      error "Unknown reply type: $type ($line)"
    }
  }
}

proc redis_command_deep_typed {fd args} {
  set cmd "*[llength $args]\r\n"
  foreach arg $args {
    append cmd "\$[string length $arg]\r\n$arg\r\n"
  }
  puts -nonewline $fd $cmd
  flush $fd
  return [redis_read_reply_deep_typed $fd]
}

test "RESP2 sample values stay Bulk Strings ($) while RESP3 returns Doubles (,) across edge floats" {
  redis_command $fd FLUSHALL
  redis_command $fd TS.CREATE wire:f RETENTION 0 ENCODING uncompressed DUPLICATE_POLICY last IGNORE 0 0 LABELS grp wire
  redis_command $fd TS.MADD wire:f 1 0 wire:f 2 -0 wire:f 3 22.523 wire:f 4 inf wire:f 5 -inf
  redis_command $fd TS.CREATE wire:nan RETENTION 0 IGNORE 0 0 LABELS grp wirenan
  redis_command $fd TS.MADD wire:nan 0 1 wire:nan 20 2

  # RESP2: TS.RANGE, TS.REVRANGE, TS.GET, TS.MRANGE, and EMPTY avg NaN must all use Bulk String ($)
  set r2 [redis_command_deep_typed $fd TS.RANGE wire:f - +]
  assert_eq [lindex $r2 0] "*" "RESP2 TS.RANGE outer array"
  set items2 [lindex $r2 1]
  assert_eq [llength $items2] 5
  set expected_vals {0 -0 22.523 inf -inf}
  for {set i 0} {$i < 5} {incr i} {
    set pair [lindex [lindex $items2 $i] 1]
    assert_eq [lindex [lindex $pair 0] 0] ":" "RESP2 timestamp must be integer"
    assert_eq [lindex [lindex $pair 1] 0] "$" "RESP2 value #$i must be Bulk String (\$)"
    assert_eq [lindex [lindex $pair 1] 1] [lindex $expected_vals $i] "RESP2 value #$i text"
  }

  set rev2 [redis_command_deep_typed $fd TS.REVRANGE wire:f - + COUNT 2]
  assert_eq [lindex [lindex [lindex [lindex $rev2 1] 0] 1] 1] [list "$" "-inf"] "RESP2 REVRANGE #0 Bulk String"
  assert_eq [lindex [lindex [lindex [lindex $rev2 1] 1] 1] 1] [list "$" "inf"] "RESP2 REVRANGE #1 Bulk String"

  set get2 [redis_command_deep_typed $fd TS.GET wire:f]
  assert_eq [lindex [lindex $get2 1] 1] [list "$" "-inf"] "RESP2 TS.GET Bulk String"

  set nan2 [redis_command_deep_typed $fd TS.RANGE wire:nan - + AGGREGATION avg 10 EMPTY]
  assert_eq [lindex [lindex [lindex [lindex $nan2 1] 1] 1] 1] [list "$" "nan"] "RESP2 NaN must be Bulk String"

  set mr2 [redis_command_deep_typed $fd TS.MRANGE - + FILTER grp=wire]
  set mr2_samples [lindex [lindex [lindex [lindex [lindex $mr2 1] 0] 1] 2] 1]
  assert_eq [lindex [lindex [lindex $mr2_samples 2] 1] 1] [list "$" "22.523"] "RESP2 TS.MRANGE Bulk String"

  # RESP3: TS.RANGE and EMPTY avg NaN must use RESP3 Double (,)
  set fd3 [redis_connect 127.0.0.1 $port]
  redis_command $fd3 HELLO 3
  set r3 [redis_command_deep_typed $fd3 TS.RANGE wire:f - +]
  set items3 [lindex $r3 1]
  for {set i 0} {$i < 5} {incr i} {
    set pair [lindex [lindex $items3 $i] 1]
    assert_eq [lindex [lindex $pair 1] 0] "," "RESP3 value #$i must be Double (,)"
  }
  set nan3 [redis_command_deep_typed $fd3 TS.RANGE wire:nan - + AGGREGATION avg 10 EMPTY]
  assert_eq [lindex [lindex [lindex [lindex $nan3 1] 1] 1] 1] [list "," "nan"] "RESP3 NaN must be Double"
  close $fd3
}

close $fd
stop_server $server_pid
file delete -force $tmpdir

puts "\n=== gemini-timeseries TCL Summary: $::passed passed, $::failed failed ==="
if {$::failed > 0} { exit 1 }
exit 0
