#!/usr/bin/env tclsh
#
# TCL integration tests for the redis_bitmap module (Redis 7 & Valkey 9).
# Self-contained: starts a redis-server, loads redis_bitmap.so, runs tests, shuts down.
#
# Usage: tclsh bitmap_test.tcl [path/to/redis_bitmap.so]

package require Tcl 8.5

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
  set data [string trimright [string range $line 1 end] "\r"]

  switch $type {
    "+" { return $data }
    "-" { error $data }
    ":" { return $data }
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
    "%" {
      set count [expr {$data * 2}]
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

set passed 0
set failed 0

proc assert_eq {name got expected} {
  global passed failed
  if {$got eq $expected} {
    incr passed
  } else {
    incr failed
    puts "FAIL: $name"
    puts "  expected: $expected"
    puts "  got:      $got"
  }
}

proc assert_err {name script pattern} {
  global passed failed
  if {[catch {uplevel 1 $script} err]} {
    if {[string match $pattern $err]} {
      incr passed
    } else {
      incr failed
      puts "FAIL: $name (wrong error)"
      puts "  expected pattern: $pattern"
      puts "  got error:        $err"
    }
  } else {
    incr failed
    puts "FAIL: $name (expected error matching $pattern, got success: $err)"
  }
}

proc find_free_port {} {
  set s [socket -server {apply {{a b c} {}}} 0]
  set port [lindex [fconfigure $s -sockname] 2]
  close $s
  return $port
}

set module_path [expr {$argc > 0 ? [lindex $argv 0] : "./build/redis_bitmap.so"}]
if {![file exists $module_path]} {
  puts "ERROR: module not found: $module_path"
  exit 1
}
set module_path [file normalize $module_path]

set tmpdir "/tmp/gemini_bitmap_tcl_[pid]"
file delete -force $tmpdir
file mkdir $tmpdir

set port [find_free_port]
set server_pid 0

proc start_server {extra_args} {
  global port module_path tmpdir server_pid
  set cmd [concat [list redis-server --port $port --dir $tmpdir --dbfilename dump.rdb \
      --loadmodule $module_path --loglevel warning --save "" --enable-debug-command yes] $extra_args]
  set server_pid [exec {*}$cmd >& "$tmpdir/server.log" &]
  for {set i 0} {$i < 50} {incr i} {
    after 100
    if {![catch {set fd [redis_connect 127.0.0.1 $port]}]} {
      if {![catch {set pong [redis_command $fd PING]}] && $pong eq "PONG"} {
        return $fd
      }
      catch {close $fd}
    }
  }
  puts "ERROR: server failed to start on port $port"
  exit 1
}

proc stop_server {fd} {
  global server_pid
  catch {redis_command $fd SHUTDOWN NOSAVE}
  catch {close $fd}
  after 200
  catch {exec kill -9 $server_pid}
}

set fd [start_server {}]

# 1. Basic ADD / GET / MGET / EXISTS / REM / SET / FLIP
assert_eq "ADD basic" [redis_command $fd RB.ADD bm1 0 10 42 42 1000000] "4"
assert_eq "CARD basic" [redis_command $fd RB.CARD bm1] "4"
assert_eq "GET set" [redis_command $fd RB.GET bm1 42] "1"
assert_eq "GET unset" [redis_command $fd RB.GET bm1 43] "0"
assert_eq "MGET" [redis_command $fd RB.MGET bm1 0 1 10 42 99 1000000] {1 0 1 1 0 1}
assert_eq "EXISTS" [redis_command $fd RB.EXISTS bm1 10 11] {1 0}
assert_eq "SET single prev=1->0" [redis_command $fd RB.SET bm1 42 0] "1"
assert_eq "SET single prev=0->1" [redis_command $fd RB.SET bm1 42 1] "0"
assert_eq "SET multi" [redis_command $fd RB.SET bm1 50 1 51 1 42 0] "3"
assert_eq "FLIP single" [redis_command $fd RB.FLIP bm1 50] "0"
assert_eq "FLIP multi" [redis_command $fd RB.FLIP bm1 50 51] {1 0}
assert_eq "REM" [redis_command $fd RB.REM bm1 0 10 50 1000000 999] "4"
assert_eq "Auto-delete when empty" [redis_command $fd EXISTS bm1] "0"

# 2. 64-bit offsets (including UINT64_MAX)
set u64_mid "4294967296"
set u64_big "1000000000000000"
set u64_max "18446744073709551615"
assert_eq "64-bit ADD" [redis_command $fd RB.ADD bm64 5 $u64_mid $u64_big $u64_max] "4"
assert_eq "64-bit CARD" [redis_command $fd RB.CARD bm64] "4"
assert_eq "64-bit MIN" [redis_command $fd RB.MIN bm64] "5"
assert_eq "64-bit MAX" [redis_command $fd RB.MAX bm64] $u64_max
assert_eq "64-bit RANK mid" [redis_command $fd RB.RANK bm64 $u64_mid] "2"
assert_eq "64-bit SELECT 2" [redis_command $fd RB.SELECT bm64 2] $u64_big
assert_eq "64-bit SELECT 3" [redis_command $fd RB.SELECT bm64 3] $u64_max
assert_eq "64-bit SELECT oob" [redis_command $fd RB.SELECT bm64 4] "(nil)"
assert_eq "64-bit NEXT" [redis_command $fd RB.NEXT bm64 6] $u64_mid
assert_eq "64-bit PREV" [redis_command $fd RB.PREV bm64 $u64_big] $u64_big
assert_eq "64-bit PREV before big" [redis_command $fd RB.PREV bm64 999999999999999] $u64_mid
set mem64 [redis_command $fd MEMORY USAGE bm64]
assert_eq "64-bit sparse memory < 2KB" [expr {$mem64 < 2048}] "1"

# 3. Range write + order stats + pagination + SCAN
assert_eq "SETRANGE" [redis_command $fd RB.SETRANGE bmr 100 100099] "100000"
assert_eq "CARD range" [redis_command $fd RB.CARD bmr 500 599] "100"
assert_eq "CLEARRANGE" [redis_command $fd RB.CLEARRANGE bmr 500 599] "100"
assert_eq "CARD after clear" [redis_command $fd RB.CARD bmr] "99900"
assert_eq "FLIPRANGE" [redis_command $fd RB.FLIPRANGE bmr 500 509] "99910"
assert_eq "RANGE limit" [redis_command $fd RB.RANGE bmr 498 505 LIMIT 1 4] {499 500 501 502}
assert_eq "RANGE rev" [redis_command $fd RB.RANGE bmr 498 505 LIMIT 0 3 REV] {505 504 503}

# Cursor SCAN
set cur "0"
set total_scanned 0
while {1} {
  set res [redis_command $fd RB.SCAN bmr $cur COUNT 10 MIN 495 MAX 515]
  set cur [lindex $res 0]
  set items [lindex $res 1]
  incr total_scanned [llength $items]
  if {$cur eq "0"} break
}
# [495..499] (5) + [500..509] (10) = 15 bits
assert_eq "SCAN total in (495..515)" $total_scanned "15"

# 4. Zero-materialization analytics + materialized RB.OP
redis_command $fd RB.SETRANGE s1 1 100
redis_command $fd RB.SETRANGE s2 50 150
redis_command $fd RB.SETRANGE s3 80 200
assert_eq "OPCARD AND" [redis_command $fd RB.OPCARD AND s1 s2 s3] "21"
assert_eq "OPCARD OR" [redis_command $fd RB.OPCARD OR s1 s2 s3] "200"
assert_eq "OPCARD DIFF" [redis_command $fd RB.OPCARD DIFF s1 s2 s3] "49"
assert_eq "OPCARD ANDOR" [redis_command $fd RB.OPCARD ANDOR s1 s2 s3] "51"
assert_eq "INTERSECTS true" [redis_command $fd RB.INTERSECTS s1 s2] "1"
assert_eq "SUBSET false" [redis_command $fd RB.SUBSET s1 s2] "0"
assert_eq "JACCARD" [expr {abs([redis_command $fd RB.JACCARD s1 s2] - (51.0 / 150.0)) < 1e-6}] "1"

assert_eq "OP AND" [redis_command $fd RB.OP AND dst_and s1 s2 s3] "21"
assert_eq "OP AND card" [redis_command $fd RB.CARD dst_and] "21"
assert_eq "SUBSET true" [redis_command $fd RB.SUBSET dst_and s1] "1"
assert_eq "OP NOT with bounds" [redis_command $fd RB.OP NOT dst_not s1 MIN 1 MAX 120] "20"
assert_eq "OP NOT min" [redis_command $fd RB.MIN dst_not] "101"
assert_eq "OP NOT empty src MIN 0 no MAX" [redis_command $fd RB.OP NOT dst_not_empty nonexistent_key MIN 0] "0"
assert_eq "OP NOT empty src MIN 0 no MAX key absent" [redis_command $fd EXISTS dst_not_empty] "0"
assert_eq "OP NOT empty src MIN 0 MAX 9" [redis_command $fd RB.OP NOT dst_not_range nonexistent_key MIN 0 MAX 9] "10"
assert_eq "COMMAND GETKEYS RB.OP NOT" [redis_command $fd COMMAND GETKEYS RB.OP NOT dst_not s1 MIN 1 MAX 120] {dst_not s1}
assert_eq "COMMAND GETKEYS RB.OP AND" [redis_command $fd COMMAND GETKEYS RB.OP AND dst_and s1 s2 s3] {dst_and s1 s2 s3}
assert_eq "COMMAND GETKEYS RB.OPCARD" [redis_command $fd COMMAND GETKEYS RB.OPCARD AND s1 s2 s3] {s1 s2 s3}

# Self-aliasing RB.OP (dest == k1)
redis_command $fd RB.SETRANGE s_alias 1 100
assert_eq "OP AND self-alias" [redis_command $fd RB.OP AND s_alias s_alias s2] "51"
assert_eq "OP AND self-alias card" [redis_command $fd RB.CARD s_alias] "51"
assert_eq "OP AND self-alias min" [redis_command $fd RB.MIN s_alias] "50"

# 5. OPTIMIZE, STAT, EXPORT/IMPORT, COPY, WRONGTYPE, Canonical DIGEST
redis_command $fd RB.ADD bm_a 1 2 3 4 5 6 7 8 9 10
redis_command $fd RB.SETRANGE bm_b 1 10
assert_eq "Canonical DIGEST across Array vs Run" \
    [redis_command $fd DEBUG DIGEST-VALUE bm_a] [redis_command $fd DEBUG DIGEST-VALUE bm_b]

set opt_res [redis_command $fd RB.OPTIMIZE bm_a]
assert_eq "OPTIMIZE returns 2 ints" [llength $opt_res] "2"
set stat_res [redis_command $fd RB.STAT bm64]
assert_eq "STAT contains bit_width 64" [expr {[lsearch -exact $stat_res "64"] >= 0}] "1"

set payload [redis_command $fd RB.EXPORT bm64]
assert_eq "IMPORT" [redis_command $fd RB.IMPORT bm64_imp $payload] "OK"
assert_eq "IMPORT matches" [redis_command $fd RB.OPCARD XOR bm64 bm64_imp] "0"

assert_eq "COPY" [redis_command $fd COPY bm64 bm64_copy] "1"
assert_eq "COPY matches" [redis_command $fd RB.OPCARD XOR bm64 bm64_copy] "0"

redis_command $fd SET strkey "hello"
assert_err "WRONGTYPE on GET" {redis_command $fd RB.GET strkey 1} "*WRONGTYPE*"
assert_err "WRONGTYPE on ADD" {redis_command $fd RB.ADD strkey 1} "*WRONGTYPE*"
assert_err "DoS range guard" {redis_command $fd RB.SETRANGE bad 0 18446744073709551615} "*safety limit*"

# Corrupted RB.LOADCHUNK with reset flag must not wipe existing key or leave partial new key
set bad_reset_chunk "GMBM\x01\x01\x00\x00\x00\x00\x00\x00\x00"
assert_err "LOADCHUNK corrupted on existing key" {redis_command $fd RB.LOADCHUNK bm64 $bad_reset_chunk} "*invalid bitmap chunk*"
assert_eq "Existing key intact after failed LOADCHUNK" [redis_command $fd RB.CARD bm64] "4"
assert_err "LOADCHUNK corrupted on new key" {redis_command $fd RB.LOADCHUNK bad_new_key $bad_reset_chunk} "*invalid bitmap chunk*"
assert_eq "New key not created after failed LOADCHUNK" [redis_command $fd EXISTS bad_new_key] "0"

# 6. RDB persistence test
assert_eq "SAVE" [redis_command $fd SAVE] "OK"
set digest_bm64 [redis_command $fd DEBUG DIGEST-VALUE bm64]
set digest_bmr  [redis_command $fd DEBUG DIGEST-VALUE bmr]
stop_server $fd

set fd [start_server {}]
assert_eq "RDB restore bm64 card" [redis_command $fd RB.CARD bm64] "4"
assert_eq "RDB restore bm64 digest" [redis_command $fd DEBUG DIGEST-VALUE bm64] $digest_bm64
assert_eq "RDB restore bmr card" [redis_command $fd RB.CARD bmr] "99910"
assert_eq "RDB restore bmr digest" [redis_command $fd DEBUG DIGEST-VALUE bmr] $digest_bmr

# 7. AOF rewrite persistence test (via RB.LOADCHUNK, without RDB preamble)
redis_command $fd CONFIG SET aof-use-rdb-preamble no
redis_command $fd CONFIG SET appendonly yes
for {set i 0} {$i < 50} {incr i} {
  after 100
  set info [redis_command $fd INFO persistence]
  if {[string first "aof_rewrite_in_progress:0" $info] >= 0} break
}
stop_server $fd

file delete -force "$tmpdir/dump.rdb"
set fd [start_server {--appendonly yes}]
assert_eq "AOF restore bm64 card" [redis_command $fd RB.CARD bm64] "4"
assert_eq "AOF restore bm64 max" [redis_command $fd RB.MAX bm64] $u64_max
assert_eq "AOF restore bmr card" [redis_command $fd RB.CARD bmr] "99910"
assert_eq "AOF restore bmr digest" [redis_command $fd DEBUG DIGEST-VALUE bmr] $digest_bmr

stop_server $fd
file delete -force $tmpdir

puts "=== gemini-bitmap TCL tests: $passed passed, $failed failed ==="
if {$failed > 0} { exit 1 }
exit 0
