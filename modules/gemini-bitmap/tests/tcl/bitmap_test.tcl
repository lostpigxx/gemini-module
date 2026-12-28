#!/usr/bin/env tclsh
#
# TCL integration tests for the gemini_bitmap module (Redis 7 & Valkey 9).
# Self-contained: starts a redis-server, loads gemini_bitmap.so, runs tests, shuts down.
#
# Usage: tclsh bitmap_test.tcl [path/to/gemini_bitmap.so]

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

proc redis_read_reply_typed {fd} {
  gets $fd line
  set type [string index $line 0]
  set data [string trimright [string range $line 1 end] "\r"]

  switch $type {
    "+" { return [list "+" $data] }
    "-" { error $data }
    ":" { return [list ":" $data] }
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
    ">" {
      set count $data
      set result {}
      for {set i 0} {$i < $count} {incr i} {
        lappend result [lindex [redis_read_reply_typed $fd] 1]
      }
      return [list ">" $result]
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

proc redis_read_reply {fd} {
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

set module_path [expr {$argc > 0 ? [lindex $argv 0] : "./build/gemini_bitmap.so"}]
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

proc find_valkey_bin {} {
  foreach k {VALKEY_SERVER_BIN REDIS_SERVER_BIN REDIS_SERVER} {
    if {[info exists ::env($k)] && $::env($k) ne ""} { return $::env($k) }
  }
  return "valkey-server"
}

proc start_server {extra_args} {
  global port module_path tmpdir server_pid
  set cmd [concat [list [find_valkey_bin] --port $port --dir $tmpdir --dbfilename dump.rdb \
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
foreach shift {16 32} {
  set offsets {}
  for {set i 2048} {$i >= 1} {incr i -1} {lappend offsets [expr {$i << $shift}]}
  assert_eq "descending add $shift" [redis_command $fd RB.ADD bulk {*}$offsets] 2048
  assert_eq "duplicate flips $shift" [redis_command $fd RB.FLIP bulk 9 7 9 7 9] {1 1 0 0 1}
  assert_eq "duplicate sets $shift" [redis_command $fd RB.SET bulk 9 0 7 1 9 1 7 0 9 0] 5
  assert_eq "bulk remove $shift" [redis_command $fd RB.REM bulk {*}$offsets] 2048
  assert_eq "empty bulk $shift" [redis_command $fd EXISTS bulk] 0
}
assert_eq "full shard" [redis_command $fd RB.SETRANGE bulk 0 4294967295] 4294967296
assert_eq "flip full shard" [redis_command $fd RB.FLIPRANGE bulk 0 4294967295] 0
redis_command $fd RB.SETRANGE bulk 0 4294967295
assert_eq "clear interior" [redis_command $fd RB.CLEARRANGE bulk 1 4294967294] 4294967294
assert_eq "boundary survivors" [redis_command $fd RB.CARD bulk] 2
redis_command $fd DEL bulk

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

# 5b. Parameter validation & boundary edge cases
assert_err "Negative offset rejected" {redis_command $fd RB.ADD bad_in -1} "*unsigned 64-bit*"
assert_err "Plus-prefixed offset rejected" {redis_command $fd RB.ADD bad_in +1} "*unsigned 64-bit*"
assert_err "Empty offset rejected" {redis_command $fd RB.ADD bad_in ""} "*unsigned 64-bit*"
assert_err "UINT64_MAX+1 overflow rejected" {redis_command $fd RB.ADD bad_in 18446744073709551616} "*unsigned 64-bit*"
assert_err "Non-numeric offset rejected" {redis_command $fd RB.ADD bad_in abc} "*unsigned 64-bit*"
assert_err "Invalid bit value rejected" {redis_command $fd RB.SET bad_in 10 2} "*0 or 1*"
assert_err "SETRANGE start > end rejected" {redis_command $fd RB.SETRANGE bad_in 100 50} "*start must be <= end*"
assert_err "SCAN COUNT 0 rejected" {redis_command $fd RB.SCAN bm64 0 COUNT 0} "*positive integer*"
assert_eq "SCAN MIN > MAX returns empty" [redis_command $fd RB.SCAN bm64 0 MIN 100 MAX 50] {0 {}}

# UINT64_MAX range, flip, next/prev, and SCAN termination
set u64_m5 "18446744073709551610"
assert_eq "SETRANGE at UINT64_MAX" [redis_command $fd RB.SETRANGE bm_u64 $u64_m5 $u64_max] "6"
assert_eq "NEXT at UINT64_MAX" [redis_command $fd RB.NEXT bm_u64 $u64_max] $u64_max
assert_eq "PREV at 0 missing" [redis_command $fd RB.PREV bm_u64 0] "(nil)"
set scan_u64 [redis_command $fd RB.SCAN bm_u64 $u64_m5 COUNT 6]
assert_eq "SCAN ending at UINT64_MAX resets cursor to 0" [lindex $scan_u64 0] "0"
assert_eq "SCAN ending at UINT64_MAX count" [llength [lindex $scan_u64 1]] "6"
assert_eq "FLIPRANGE at UINT64_MAX clears all" [redis_command $fd RB.FLIPRANGE bm_u64 $u64_m5 $u64_max] "0"
assert_eq "Auto-deleted after FLIPRANGE clears all" [redis_command $fd EXISTS bm_u64] "0"

# RB.OP self-XOR / self-DIFF deletes existing dest; single-source OP; empty IMPORT deletes key
redis_command $fd RB.ADD dst_del 1 2 3
assert_eq "OP XOR self clears dst" [redis_command $fd RB.OP XOR dst_del s1 s1] "0"
assert_eq "OP XOR self deletes dst" [redis_command $fd EXISTS dst_del] "0"
redis_command $fd RB.ADD dst_del 1 2 3
assert_eq "OP DIFF self clears dst" [redis_command $fd RB.OP DIFF dst_del s1 s1] "0"
assert_eq "OP DIFF self deletes dst" [redis_command $fd EXISTS dst_del] "0"
# In-place RB.OP AND overwriting existing bitmap clears TTL, handles empty deletion, and preserves aliased dest==src
redis_command $fd RB.SETRANGE dst_ip 0 10000
redis_command $fd EXPIRE dst_ip 300
assert_eq "dst_ip has TTL before overwrite" [expr {[redis_command $fd PTTL dst_ip] > 0}] "1"
assert_eq "OP AND in-place overwrite" [redis_command $fd RB.OP AND dst_ip s1 s2] "51"
assert_eq "OP AND in-place clears TTL" [redis_command $fd PTTL dst_ip] "-1"
assert_eq "OP AND in-place cardinality" [redis_command $fd RB.CARD dst_ip] "51"
redis_command $fd RB.ADD disj_src 999999
assert_eq "OP AND in-place empty deletes dst" [redis_command $fd RB.OP AND dst_ip s1 disj_src] "0"
assert_eq "OP AND in-place empty key absent" [redis_command $fd EXISTS dst_ip] "0"
redis_command $fd RB.ADD alias_a 10 20 30 40
redis_command $fd RB.ADD alias_b 20 40 60
assert_eq "OP AND aliased dest==src" [redis_command $fd RB.OP AND alias_a alias_a alias_b] "2"
assert_eq "OP AND aliased dest==src contains 20" [redis_command $fd RB.GET alias_a 20] "1"
assert_eq "OP AND aliased dest==src drops 10" [redis_command $fd RB.GET alias_a 10] "0"
redis_command $fd DEL disj_src alias_a alias_b

# Keyspace "del" notification parity on non-empty in-place RB.OP AND vs RB.OP OR overwrite
set saved_nke [lindex [redis_command $fd CONFIG GET notify-keyspace-events] 1]
redis_command $fd CONFIG SET notify-keyspace-events Kg
redis_command $fd RB.SETRANGE dst_ks_and 0 500
redis_command $fd RB.SETRANGE dst_ks_or 0 500
redis_command $fd SET dst_ks_sentinel 1
set fd_ks_sub [redis_connect 127.0.0.1 $port]
redis_command $fd_ks_sub SUBSCRIBE __keyspace@0__:dst_ks_and __keyspace@0__:dst_ks_or __keyspace@0__:dst_ks_sentinel
redis_read_reply $fd_ks_sub
redis_read_reply $fd_ks_sub
assert_eq "OP AND in-place keyspace overwrite" [redis_command $fd RB.OP AND dst_ks_and s1 s2] "51"
assert_eq "OP OR keyspace overwrite" [redis_command $fd RB.OP OR dst_ks_or s1 s2] "150"
redis_command $fd DEL dst_ks_sentinel
set ks_ev_and [redis_read_reply $fd_ks_sub]
set ks_ev_or [redis_read_reply $fd_ks_sub]
assert_eq "OP AND in-place emits del keyspace event" $ks_ev_and {message __keyspace@0__:dst_ks_and del}
assert_eq "OP OR emits del keyspace event" $ks_ev_or {message __keyspace@0__:dst_ks_or del}
close $fd_ks_sub
redis_command $fd CONFIG SET notify-keyspace-events $saved_nke
redis_command $fd DEL dst_ks_and dst_ks_or
assert_eq "OP single source AND" [redis_command $fd RB.OP AND dst_single s1] "100"
assert_eq "OPCARD single source" [redis_command $fd RB.OPCARD OR s1] "100"
set empty_payload "GMBM\x01\x00\x00\x00\x00"
assert_eq "IMPORT empty deletes existing key" [redis_command $fd RB.IMPORT dst_single $empty_payload] "OK"
assert_eq "Key deleted after empty IMPORT" [redis_command $fd EXISTS dst_single] "0"

# RB.RANGE default limit (100,000) truncation
redis_command $fd RB.SETRANGE bm_lim 0 119999
set lim_res [redis_command $fd RB.RANGE bm_lim 0 119999]
assert_eq "RANGE default limit caps at 100000" [llength $lim_res] "100000"
set scan_limit [redis_command $fd RB.SCAN bm_lim 0 COUNT 100001]
assert_eq "SCAN clamps count" [llength [lindex $scan_limit 1]] 100000
assert_eq "SCAN resumes at first omitted value" [lindex $scan_limit 0] 100000
foreach cmd {CARD RANK SELECT INTERSECTS STAT ADD REM SET FLIP} {
  set flags [lindex [redis_command $fd COMMAND INFO RB.$cmd] 0 2]
  assert_eq "$cmd omits fast flag" [expr {"fast" ni $flags && "module" in $flags}] 1
}
# UNLINK exercises FreeEffortBitmap2 + RoaringBitmap::FreeEffort()
assert_eq "UNLINK bitmap key" [redis_command $fd UNLINK bm_lim] "1"

# Module INFO section callback (gemini_bitmap_module.cc)
set mod_info [redis_command $fd INFO GeminiBitmap]
assert_eq "INFO GeminiBitmap contains GmBitmap-" [expr {[string first "GmBitmap-" $mod_info] >= 0}] "1"
assert_eq "INFO GeminiBitmap contains simd_backend" [expr {[string first "simd_backend:" $mod_info] >= 0}] "1"
assert_eq "INFO GeminiBitmap contains ops_executed" [expr {[string first "ops_executed:" $mod_info] >= 0}] "1"
assert_eq "INFO GeminiBitmap contains opcards_executed" [expr {[string first "opcards_executed:" $mod_info] >= 0}] "1"
assert_eq "INFO GeminiBitmap contains rdb_saves" [expr {[string first "rdb_saves:" $mod_info] >= 0}] "1"

# Non-existent key fast paths across all commands
assert_eq "REM missing key" [redis_command $fd RB.REM no_such_key 1 2] "0"
assert_eq "SET 0 missing key" [redis_command $fd RB.SET no_such_key 10 0] "0"
assert_eq "CLEARRANGE missing key" [redis_command $fd RB.CLEARRANGE no_such_key 0 100] "0"
assert_eq "CARD missing key" [redis_command $fd RB.CARD no_such_key] "0"
assert_eq "MIN missing key" [redis_command $fd RB.MIN no_such_key] "(nil)"
assert_eq "MAX missing key" [redis_command $fd RB.MAX no_such_key] "(nil)"
assert_eq "RANK missing key" [redis_command $fd RB.RANK no_such_key 10] "0"
assert_eq "SELECT missing key" [redis_command $fd RB.SELECT no_such_key 0] "(nil)"
assert_eq "NEXT missing key" [redis_command $fd RB.NEXT no_such_key 0] "(nil)"
assert_eq "PREV missing key" [redis_command $fd RB.PREV no_such_key 10] "(nil)"
assert_eq "RANGE missing key" [redis_command $fd RB.RANGE no_such_key 0 100] {}
assert_eq "SCAN missing key" [redis_command $fd RB.SCAN no_such_key 0] {0 {}}
assert_eq "OPTIMIZE missing key" [redis_command $fd RB.OPTIMIZE no_such_key] {0 0}
assert_eq "STAT missing key" [redis_command $fd RB.STAT no_such_key] "(nil)"
assert_eq "EXPORT missing key" [redis_command $fd RB.EXPORT no_such_key] "(nil)"
assert_eq "INTERSECTS missing key" [redis_command $fd RB.INTERSECTS no_such_key s1] "0"
assert_eq "SUBSET missing lhs" [redis_command $fd RB.SUBSET no_such_key s1] "1"
assert_eq "SUBSET missing rhs" [redis_command $fd RB.SUBSET s1 no_such_key] "0"
assert_eq "JACCARD missing keys" [redis_command $fd RB.JACCARD no_such_key no_such_key2] "1"

# Command syntax, bad op, corrupted IMPORT, and arity error paths
assert_err "IMPORT corrupted payload" {redis_command $fd RB.IMPORT bad_imp "not-a-bitmap"} "*invalid or corrupted*"
assert_err "OP invalid op name" {redis_command $fd RB.OP BADOP dst s1 s2} "*unsupported operation*"
assert_err "OPCARD invalid op name" {redis_command $fd RB.OPCARD BADOP s1 s2} "*unsupported operation*"
assert_err "OPCARD NOT disallowed" {redis_command $fd RB.OPCARD NOT s1} "*unsupported operation*"
assert_err "OP NOT bad option" {redis_command $fd RB.OP NOT dst s1 FOO 10} "*syntax error*"
assert_err "OP NOT bad MIN" {redis_command $fd RB.OP NOT dst s1 MIN -5} "*unsigned 64-bit*"
assert_err "OP NOT bad MAX" {redis_command $fd RB.OP NOT dst s1 MAX -5} "*unsigned 64-bit*"
assert_err "OP NOT span overflow" {redis_command $fd RB.OP NOT dst s1 MIN 0 MAX 18446744073709551615} "*safety limit*"
assert_err "RANGE bad syntax" {redis_command $fd RB.RANGE s1 0 10 BOGUS} "*syntax error*"
assert_err "RANGE bad LIMIT arity" {redis_command $fd RB.RANGE s1 0 10 LIMIT 0} "*syntax error*"
assert_err "RANGE bad LIMIT val" {redis_command $fd RB.RANGE s1 0 10 LIMIT -1 5} "*unsigned*"
assert_err "SCAN bad cursor" {redis_command $fd RB.SCAN s1 -1} "*invalid cursor*"
assert_err "SCAN bad option" {redis_command $fd RB.SCAN s1 0 BOGUS 1} "*syntax error*"
assert_err "SCAN bad MIN" {redis_command $fd RB.SCAN s1 0 MIN -1} "*unsigned 64-bit*"
assert_err "SCAN bad MAX" {redis_command $fd RB.SCAN s1 0 MAX -1} "*unsigned 64-bit*"
assert_err "CLEARRANGE start > end" {redis_command $fd RB.CLEARRANGE s1 50 10} "*start must be <= end*"
assert_err "FLIPRANGE start > end" {redis_command $fd RB.FLIPRANGE s1 50 10} "*start must be <= end*"
assert_err "FLIPRANGE span overflow" {redis_command $fd RB.FLIPRANGE s1 0 18446744073709551615} "*safety limit*"
assert_err "Wrong arity ADD" {redis_command $fd RB.ADD s1} "*wrong number of arguments*"
assert_err "Wrong arity SET odd" {redis_command $fd RB.SET s1 1} "*wrong number of arguments*"

# 5c. RESP int64/bulk-string boundary, op aliases, full WRONGTYPE matrix, RESP3, Interop, ACL & OOM
set i64_max "9223372036854775807"
set u64_over_i64 "9223372036854775808"
redis_command $fd RB.ADD bm_resp_boundary $i64_max $u64_over_i64 $u64_max
assert_eq "ReplyU64 <= INT64_MAX returns RESP Integer (:)" \
    [redis_command_typed $fd RB.MIN bm_resp_boundary] [list ":" $i64_max]
assert_eq "ReplyU64 == 2^63 returns RESP Bulk String ($)" \
    [redis_command_typed $fd RB.SELECT bm_resp_boundary 1] [list "$" $u64_over_i64]
assert_eq "ReplyU64 == UINT64_MAX returns RESP Bulk String ($)" \
    [redis_command_typed $fd RB.MAX bm_resp_boundary] [list "$" $u64_max]

# Operator aliases, case-insensitive keywords, and materialized OR/ANDOR/SYMDIFF/NOT defaults
assert_eq "OPCARD SYMDIFF" [redis_command $fd RB.OPCARD SYMDIFF s1 s2] "99"
assert_err "OPCARD rejects DIFF1" {redis_command $fd RB.OPCARD DIFF1 s1 s2} "*unsupported operation*"
assert_err "OP rejects DIFF1" {redis_command $fd RB.OP diff1 s1 s1 s2} "*unsupported operation*"
assert_eq "failed OP preserves destination" [redis_command $fd RB.CARD s1] 100
assert_eq "OP ANDNOT alias" [redis_command $fd RB.OP ANDNOT dst_andnot s1 s2] 49
assert_eq "OPCARD ANDNOT alias" [redis_command $fd RB.OPCARD ANDNOT s1 s2] "49"
assert_eq "OPCARD lowercase and" [redis_command $fd RB.OPCARD and s1 s2 s3] "21"
assert_eq "OP OR materialized" [redis_command $fd RB.OP or dst_or s1 s2] "150"
assert_eq "OP ANDOR materialized" [redis_command $fd RB.OP andor dst_andor s1 s2 s3] "51"
assert_eq "OP SYMDIFF materialized" [redis_command $fd RB.OP symdiff dst_sym s1 s2] "99"
assert_eq "OP NOT default (0..max)" [redis_command $fd RB.OP not dst_not_def s1] "1"
assert_eq "OP NOT default contains 0" [redis_command $fd RB.MIN dst_not_def] "0"
assert_eq "OP NOT MIN > MAX clears dst" [redis_command $fd RB.OP NOT dst_not_def s1 min 50 max 10] "0"
assert_eq "OP NOT MIN > MAX deletes dst" [redis_command $fd EXISTS dst_not_def] "0"
assert_eq "OP NOT MIN > src.Max() clears dst" [redis_command $fd RB.OP NOT dst_not_hi s1 MIN 200] "0"
assert_eq "OP NOT MIN > src.Max() key absent" [redis_command $fd EXISTS dst_not_hi] "0"

# Overwriting existing non-bitmap key with RB.OP and RB.IMPORT
redis_command $fd SET str_overwrite "old"
assert_eq "OP overwrites existing string dest" [redis_command $fd RB.OP AND str_overwrite s1 s2] "51"
assert_eq "TYPE after OP overwrite" [redis_command $fd TYPE str_overwrite] "GmBitmap-"
redis_command $fd SET str_overwrite2 "old"
assert_eq "IMPORT overwrites existing string key" [redis_command $fd RB.IMPORT str_overwrite2 $payload] "OK"
assert_eq "TYPE after IMPORT overwrite" [redis_command $fd TYPE str_overwrite2] "GmBitmap-"

# Additional command edge cases: CARD/RANGE start>end, LIMIT 0 0, SET self-cancel, OPTIMIZE shrinkage
assert_eq "CARD start > end returns 0" [redis_command $fd RB.CARD s1 80 20] "0"
assert_eq "RANGE start > end returns empty" [redis_command $fd RB.RANGE s1 80 20] {}
assert_eq "RANGE LIMIT 0 0 returns empty" [redis_command $fd RB.RANGE s1 1 100 limit 0 0] {}
assert_eq "SET multi duplicate cancel deletes empty key" [redis_command $fd RB.SET bm_cancel 10 1 10 0] "2"
assert_eq "SET self-cancel key absent" [redis_command $fd EXISTS bm_cancel] "0"

# Build a contiguous Bitset (5000 bits added via RB.ADD so it promotes to Bitset), then verify RB.OPTIMIZE shrinks it to Run
for {set batch 0} {$batch < 5000} {incr batch 1000} {
  set add_args [list RB.ADD bm_opt_shrink]
  for {set j $batch} {$j < $batch + 1000} {incr j} {
    lappend add_args $j
  }
  redis_command $fd {*}$add_args
}
set many_runs [list RB.ADD bm_many_runs]
for {set i 0} {$i < 8800} {incr i 4} {
  lappend many_runs $i [expr {$i+1}] [expr {$i+2}]
}
redis_command $fd {*}$many_runs
for {set pass 0} {$pass < 3} {incr pass} {
  redis_command $fd RB.OPTIMIZE bm_many_runs
  assert_eq "2200 runs stay bitset on pass $pass" [dict get [redis_command $fd RB.STAT bm_many_runs] containers_bitset] 1
  assert_eq "2200 runs retain members" [redis_command $fd RB.CARD bm_many_runs] 6600
}
set opt_pair [redis_command $fd RB.OPTIMIZE bm_opt_shrink]
assert_eq "OPTIMIZE shrinks contiguous Bitset to Run (after < before)" \
    [expr {[lindex $opt_pair 1] < [lindex $opt_pair 0]}] "1"
assert_eq "OPTIMIZE preserves cardinality" [redis_command $fd RB.CARD bm_opt_shrink] "5000"

# Comprehensive WRONGTYPE matrix across command surface
foreach wt_case {
  {RB.REM strkey 1}
  {RB.SET strkey 1 1}
  {RB.FLIP strkey 1}
  {RB.SETRANGE strkey 0 10}
  {RB.CLEARRANGE strkey 0 10}
  {RB.FLIPRANGE strkey 0 10}
  {RB.MGET strkey 1 2}
  {RB.EXISTS strkey 1}
  {RB.CARD strkey}
  {RB.MIN strkey}
  {RB.MAX strkey}
  {RB.RANK strkey 1}
  {RB.SELECT strkey 0}
  {RB.NEXT strkey 0}
  {RB.PREV strkey 10}
  {RB.RANGE strkey 0 10}
  {RB.SCAN strkey 0}
  {RB.OPCARD AND s1 strkey}
  {RB.OP AND dst_wt s1 strkey}
  {RB.OP NOT dst_wt strkey MIN 0 MAX 10}
  {RB.INTERSECTS s1 strkey}
  {RB.SUBSET s1 strkey}
  {RB.JACCARD s1 strkey}
  {RB.OPTIMIZE strkey}
  {RB.STAT strkey}
  {RB.EXPORT strkey}
  {RB.LOADCHUNK strkey "GMBM\x01\x01"}
} {
  assert_err "WRONGTYPE on [lindex $wt_case 0]" [list redis_command $fd {*}$wt_case] "*WRONGTYPE*"
}

# RESP3 protocol verification (HELLO 3): Map for RB.STAT and Null (_) for missing MIN/MAX
set fd3 [redis_connect 127.0.0.1 $port]
redis_command $fd3 HELLO 3
set stat_r3 [redis_command_typed $fd3 RB.STAT bm64]
assert_eq "RESP3 RB.STAT returns Map (%)" [lindex $stat_r3 0] "%"
assert_eq "RESP3 RB.MIN missing returns Null (_)" [redis_command_typed $fd3 RB.MIN no_such_r3] [list "_" "(nil)"]
assert_eq "RESP3 RB.STAT missing returns Null (_)" [redis_command_typed $fd3 RB.STAT no_such_r3] [list "_" "(nil)"]
close $fd3

# Native Redis interop: DUMP / RESTORE, RENAME, MULTI / EXEC, Lua EVAL
set dumped [redis_command $fd DUMP bm64]
assert_eq "RESTORE bitmap" [redis_command $fd RESTORE bm64_restored 0 $dumped REPLACE] "OK"
assert_eq "RESTORE digest matches" \
    [redis_command $fd DEBUG DIGEST-VALUE bm64] [redis_command $fd DEBUG DIGEST-VALUE bm64_restored]
assert_eq "RENAME bitmap" [redis_command $fd RENAME bm64_restored bm64_renamed] "OK"
assert_eq "RENAME card matches" [redis_command $fd RB.CARD bm64_renamed] "4"

assert_eq "MULTI" [redis_command $fd MULTI] "OK"
assert_eq "MULTI queue ADD" [redis_command $fd RB.ADD bm_tx 10 20 30] "QUEUED"
assert_eq "MULTI queue CARD" [redis_command $fd RB.CARD bm_tx] "QUEUED"
assert_eq "EXEC" [redis_command $fd EXEC] {3 3}

set lua_res [redis_command $fd EVAL {
  redis.call('RB.ADD', KEYS[1], 1, 2, 3)
  redis.call('RB.OP', 'NOT', KEYS[2], KEYS[1], 'MIN', 0, 'MAX', 5)
  return redis.call('RB.OPCARD', 'OR', KEYS[1], KEYS[2])
} 2 bm_lua_src bm_lua_not]
assert_eq "Lua EVAL with RB.ADD + RB.OP NOT + RB.OPCARD" $lua_res "6"

redis_command $fd ACL SETUSER rb_reader reset on >readerpass +@all %R~s* %W~dst:*
set rd [redis_connect 127.0.0.1 $port]
redis_command $rd AUTH rb_reader readerpass
assert_eq "read-only source" [redis_command $rd RB.CARD s1] [redis_command $fd RB.CARD s1]
assert_eq "separate source and destination access" [redis_command $rd RB.OP AND dst:1 s1 s2] 51
assert_err "cannot modify read-only key" {redis_command $rd RB.ADD s1 1} "*NOPERM*"
set specs [redis_command $fd COMMAND GETKEYSANDFLAGS RB.OP NOT dst:1 s1 MIN 1 MAX 5]
assert_eq "NOT only reports two keys" [llength $specs] 2
assert_eq "NOT destination overwrite" [lindex $specs 0 1 0] OW
assert_eq "NOT source read" [lindex $specs 1 1 0] RO
close $rd
redis_command $fd ACL DELUSER rb_reader
redis_command $fd DEL dst:1

# ACL enforcement: readonly user & key-restricted user (including RB.OP NOT getkeys-api)
assert_eq "ACL create ro_user" [redis_command $fd ACL SETUSER ro_user on >ropass +@read -@write ~*] "OK"
assert_eq "ACL create k_user" [redis_command $fd ACL SETUSER k_user on >kpass +@all ~acl:*] "OK"
set fd_ro [redis_connect 127.0.0.1 $port]
redis_command $fd_ro AUTH ro_user ropass
assert_eq "ACL ro_user allowed RB.CARD" [redis_command $fd_ro RB.CARD bm64] "4"
assert_eq "ACL ro_user allowed RB.OPCARD" [redis_command $fd_ro RB.OPCARD AND s1 s2] "51"
assert_err "ACL ro_user denied RB.ADD" {redis_command $fd_ro RB.ADD bm64 999} "*NOPERM*"
assert_err "ACL ro_user denied RB.OP" {redis_command $fd_ro RB.OP AND acl:dst s1 s2} "*NOPERM*"
close $fd_ro

set fd_k [redis_connect 127.0.0.1 $port]
redis_command $fd_k AUTH k_user kpass
assert_eq "ACL k_user allowed RB.ADD on acl:*" [redis_command $fd_k RB.ADD acl:src 1 2 3] "3"
assert_eq "ACL k_user allowed RB.OP NOT on acl:* (MIN/MAX not treated as keys)" \
    [redis_command $fd_k RB.OP NOT acl:dst acl:src MIN 0 MAX 5] "3"
assert_err "ACL k_user denied RB.OP NOT on forbidden key" \
    {redis_command $fd_k RB.OP NOT other:dst acl:src MIN 0 MAX 5} "*NOPERM*"
close $fd_k
redis_command $fd ACL DELUSER ro_user k_user

# OOM / deny-oom enforcement: under maxmemory + noeviction, deny-oom writes fail while REM/CLEARRANGE/OPTIMIZE succeed
redis_command $fd RB.SETRANGE bm_oom_target 0 500
redis_command $fd CONFIG SET maxmemory-policy noeviction
redis_command $fd CONFIG SET maxmemory 100000
assert_err "OOM rejects deny-oom RB.ADD" {redis_command $fd RB.ADD bm_oom_new 1 2 3} "*OOM*"
assert_err "OOM rejects deny-oom RB.SETRANGE" {redis_command $fd RB.SETRANGE bm_oom_new 0 100} "*OOM*"
assert_err "OOM rejects deny-oom RB.OP" {redis_command $fd RB.OP OR bm_oom_new s1 s2} "*OOM*"
assert_eq "OOM allows RB.REM" [redis_command $fd RB.REM bm_oom_target 0 1] "2"
assert_eq "OOM allows RB.CLEARRANGE" [redis_command $fd RB.CLEARRANGE bm_oom_target 2 10] "9"
assert_eq "OOM allows RB.OPTIMIZE" [llength [redis_command $fd RB.OPTIMIZE bm_oom_target]] "2"
redis_command $fd CONFIG SET maxmemory 0

# 5d. Build large multi-bitset key (> 96 KB serialized) to exercise real multi-chunk (> 64 KB) AOF rewrite
for {set c 0} {$c < 12} {incr c} {
  set base [expr {$c * 65536}]
  for {set batch 0} {$batch < 4100} {incr batch 1025} {
    set args [list RB.ADD bm_large]
    set end_b [expr {min($batch + 1025, 4100)}]
    for {set j $batch} {$j < $end_b} {incr j} {
      lappend args [expr {$base + $j * 2}]
    }
    redis_command $fd {*}$args
  }
}
assert_eq "Large multi-bitset card" [redis_command $fd RB.CARD bm_large] "49200"
set large_export [redis_command $fd RB.EXPORT bm_large]
assert_eq "Large multi-bitset export > 96KB" [expr {[string length $large_export] > 98304}] "1"

# 5e. Issue #103 regressions:
# - #3: Contiguous 4096-bit complement chooses Run directly (no Array expansion)
redis_command $fd RB.SETRANGE bm_gap4096 4096 65535
assert_eq "NOT 4096 contiguous card" [redis_command $fd RB.OP NOT bm_not4096 bm_gap4096 MAX 65535] "4096"
set st4096 [redis_command $fd RB.STAT bm_not4096]
assert_eq "NOT 4096 uses Run container" [dict get $st4096 containers_run] "1"
assert_eq "NOT 4096 uses 0 Array containers" [dict get $st4096 containers_array] "0"
assert_eq "NOT 4096 memory is compact (< 256B)" [expr {[dict get $st4096 memory_bytes] < 256}] "1"
redis_command $fd RB.OPTIMIZE bm_not4096
set opt4096 [redis_command $fd RB.OPTIMIZE bm_not4096]
assert_eq "NOT 4096 repeated OPTIMIZE is idempotent" [lindex $opt4096 0] [lindex $opt4096 1]

# - #6: No-op & error writes must not abort WATCH, while real writes & representation-changing OPTIMIZE do
set fd_watch [redis_connect 127.0.0.1 $port]
redis_command $fd RB.ADD bm_watch 1 2 3
redis_command $fd_watch WATCH bm_watch
assert_eq "WATCH no-op RB.ADD" [redis_command $fd RB.ADD bm_watch 1] "0"
assert_eq "WATCH no-op RB.REM" [redis_command $fd RB.REM bm_watch 99] "0"
assert_eq "WATCH no-op RB.SET" [redis_command $fd RB.SET bm_watch 1 1] "1"
assert_eq "WATCH no-op RB.FLIP self-cancel" [redis_command $fd RB.FLIP bm_watch 50 50] {1 0}
assert_err "WATCH bad RB.LOADCHUNK errors" {redis_command $fd RB.LOADCHUNK bm_watch badchunk} "*invalid bitmap chunk*"
redis_command $fd_watch MULTI
redis_command $fd_watch PING
assert_eq "WATCH survives no-ops & invalid LOADCHUNK" [redis_command $fd_watch EXEC] "PONG"

# Representation-changing OPTIMIZE invalidates WATCH; subsequent idempotent OPTIMIZE does not
redis_command $fd_watch WATCH bm_watch
redis_command $fd RB.OPTIMIZE bm_watch
redis_command $fd_watch MULTI
redis_command $fd_watch PING
assert_eq "WATCH invalidated by changing OPTIMIZE" [redis_command $fd_watch EXEC] "(nil)"

redis_command $fd_watch WATCH bm_watch
redis_command $fd RB.OPTIMIZE bm_watch
redis_command $fd_watch MULTI
redis_command $fd_watch PING
assert_eq "WATCH survives idempotent OPTIMIZE" [redis_command $fd_watch EXEC] "PONG"

# Real write invalidates WATCH
redis_command $fd_watch WATCH bm_watch
assert_eq "WATCH real RB.ADD" [redis_command $fd RB.ADD bm_watch 4] "1"
redis_command $fd_watch MULTI
redis_command $fd_watch PING
assert_eq "WATCH invalidated by real RB.ADD" [redis_command $fd_watch EXEC] "(nil)"

# - Round-2 P2 #1: RB.SETRANGE on full Bitset preserves representation & WATCH / CLIENT TRACKING;
#   first conversion (0..65534 -> 0..65535) notifies WATCH & CLIENT TRACKING; repeated call is a no-op.
set fd_track [redis_connect 127.0.0.1 $port]
redis_command $fd_track HELLO 3
redis_command $fd_track CLIENT TRACKING ON

proc check_tracking_invalidated {fd_t expected_key} {
  # Send PING; if an invalidation push arrived before PING, read push(es) then PONG.
  set cmd "*1\r\n\$4\r\nPING\r\n"
  puts -nonewline $fd_t $cmd
  flush $fd_t
  set got_inval 0
  while {1} {
    set rep [redis_read_reply_typed $fd_t]
    set t [lindex $rep 0]
    set v [lindex $rep 1]
    if {$t eq ">"} {
      if {[lindex $v 0] eq "invalidate" && [lsearch -exact [lindex $v 1] $expected_key] >= 0} {
        set got_inval 1
      }
    } elseif {$t eq "+" && $v eq "PONG"} {
      break
    }
  }
  return $got_inval
}

# Build full Bitset [0..65535] via RB.ADD
for {set base 0} {$base < 65535} {incr base 4096} {
  set batch [list RB.ADD bm_full_bs]
  set hi [expr {min($base + 4096, 65535)}]
  for {set v $base} {$v < $hi} {incr v} { lappend batch $v }
  redis_command $fd {*}$batch
}
redis_command $fd RB.ADD bm_full_bs 65535
set exp_full_before [redis_command $fd_track RB.EXPORT bm_full_bs]
set st_full_before [redis_command $fd_track RB.STAT bm_full_bs]
assert_eq "full_bs starts as Bitset" [dict get $st_full_before containers_bitset] "1"
redis_command $fd_watch WATCH bm_full_bs
assert_eq "SETRANGE full Bitset returns 0" [redis_command $fd RB.SETRANGE bm_full_bs 0 65535] "0"
redis_command $fd_watch MULTI
redis_command $fd_watch PING
assert_eq "WATCH survives no-op SETRANGE on full Bitset" [redis_command $fd_watch EXEC] "PONG"
assert_eq "CLIENT TRACKING no invalidation on no-op SETRANGE full Bitset" \
    [check_tracking_invalidated $fd_track bm_full_bs] "0"
assert_eq "full_bs export unchanged after no-op SETRANGE" \
    [string length [redis_command $fd RB.EXPORT bm_full_bs]] [string length $exp_full_before]
assert_eq "full_bs remains Bitset after no-op SETRANGE" \
    [dict get [redis_command $fd RB.STAT bm_full_bs] containers_bitset] "1"

# Almost-full Bitset [0..65534]: first SETRANGE 0 65535 converts to Run & notifies WATCH + TRACKING;
# second SETRANGE 0 65535 is a no-op and does NOT notify.
for {set base 0} {$base < 65535} {incr base 4096} {
  set batch [list RB.ADD bm_almost_bs]
  set hi [expr {min($base + 4096, 65535)}]
  for {set v $base} {$v < $hi} {incr v} { lappend batch $v }
  redis_command $fd {*}$batch
}
redis_command $fd_track RB.EXPORT bm_almost_bs
redis_command $fd_watch WATCH bm_almost_bs
assert_eq "SETRANGE almost-full Bitset adds 1" [redis_command $fd RB.SETRANGE bm_almost_bs 0 65535] "1"
redis_command $fd_watch MULTI
redis_command $fd_watch PING
assert_eq "WATCH aborted by converting SETRANGE" [redis_command $fd_watch EXEC] "(nil)"
assert_eq "CLIENT TRACKING invalidated by converting SETRANGE" \
    [check_tracking_invalidated $fd_track bm_almost_bs] "1"
assert_eq "almost_bs converted to Run" [dict get [redis_command $fd RB.STAT bm_almost_bs] containers_run] "1"

# Repeat SETRANGE on already-full Run: must NOT notify WATCH or TRACKING
redis_command $fd_track RB.EXPORT bm_almost_bs
redis_command $fd_watch WATCH bm_almost_bs
assert_eq "Repeated SETRANGE on full Run returns 0" [redis_command $fd RB.SETRANGE bm_almost_bs 0 65535] "0"
redis_command $fd_watch MULTI
redis_command $fd_watch PING
assert_eq "WATCH survives repeated SETRANGE on full Run" [redis_command $fd_watch EXEC] "PONG"
assert_eq "CLIENT TRACKING no invalidation on repeated SETRANGE" \
    [check_tracking_invalidated $fd_track bm_almost_bs] "0"

# - Round-2 P2 #3: RB.LOADCHUNK duplicate append vs partial add vs reset vs delete-empty
redis_command $fd RB.ADD bm_chunk_w 7
redis_command $fd EXPIRE bm_chunk_w 500
set ttl_before [redis_command $fd PEXPIRETIME bm_chunk_w]
set chunk_dup_7 [binary format H* "474d424d01000000000000000000000700"]
set chunk_part_7_8 [binary format H* "474d424d010000000000000000010007000800"]
set chunk_reset_9 [binary format H* "474d424d01010000000000000000000900"]
set chunk_reset_empty [binary format H* "474d424d0101"]

# 1) Duplicate append (non-reset subset) must NOT abort WATCH or invalidate tracking, and keeps TTL
for {set r 0} {$r < 2} {incr r} {
  redis_command $fd_track RB.EXPORT bm_chunk_w
  redis_command $fd_watch WATCH bm_chunk_w
  assert_eq "LOADCHUNK duplicate append OK ($r)" [redis_command $fd RB.LOADCHUNK bm_chunk_w $chunk_dup_7] "OK"
  redis_command $fd_watch MULTI
  redis_command $fd_watch PING
  assert_eq "WATCH survives duplicate LOADCHUNK ($r)" [redis_command $fd_watch EXEC] "PONG"
  assert_eq "TRACKING no invalidation on duplicate LOADCHUNK ($r)" \
      [check_tracking_invalidated $fd_track bm_chunk_w] "0"
}
assert_eq "Duplicate LOADCHUNK preserves PEXPIRETIME" [redis_command $fd PEXPIRETIME bm_chunk_w] $ttl_before

# 2) Partial new append (7 + 8) MUST abort WATCH and invalidate tracking
redis_command $fd_track RB.EXPORT bm_chunk_w
redis_command $fd_watch WATCH bm_chunk_w
assert_eq "LOADCHUNK partial add OK" [redis_command $fd RB.LOADCHUNK bm_chunk_w $chunk_part_7_8] "OK"
redis_command $fd_watch MULTI
redis_command $fd_watch PING
assert_eq "WATCH aborted by partial LOADCHUNK" [redis_command $fd_watch EXEC] "(nil)"
assert_eq "TRACKING invalidated by partial LOADCHUNK" [check_tracking_invalidated $fd_track bm_chunk_w] "1"
assert_eq "LOADCHUNK partial add card" [redis_command $fd RB.CARD bm_chunk_w] "2"

# 3) Reset chunk MUST abort WATCH and invalidate tracking
redis_command $fd_track RB.EXPORT bm_chunk_w
redis_command $fd_watch WATCH bm_chunk_w
assert_eq "LOADCHUNK reset OK" [redis_command $fd RB.LOADCHUNK bm_chunk_w $chunk_reset_9] "OK"
redis_command $fd_watch MULTI
redis_command $fd_watch PING
assert_eq "WATCH aborted by reset LOADCHUNK" [redis_command $fd_watch EXEC] "(nil)"
assert_eq "TRACKING invalidated by reset LOADCHUNK" [check_tracking_invalidated $fd_track bm_chunk_w] "1"
assert_eq "LOADCHUNK reset card" [redis_command $fd RB.CARD bm_chunk_w] "1"

# 4) Reset-empty chunk MUST delete key, abort WATCH, and invalidate tracking
redis_command $fd_track RB.EXPORT bm_chunk_w
redis_command $fd_watch WATCH bm_chunk_w
assert_eq "LOADCHUNK reset-empty OK" [redis_command $fd RB.LOADCHUNK bm_chunk_w $chunk_reset_empty] "OK"
redis_command $fd_watch MULTI
redis_command $fd_watch PING
assert_eq "WATCH aborted by reset-empty LOADCHUNK" [redis_command $fd_watch EXEC] "(nil)"
assert_eq "TRACKING invalidated by reset-empty LOADCHUNK" [check_tracking_invalidated $fd_track bm_chunk_w] "1"
assert_eq "LOADCHUNK reset-empty deletes key" [redis_command $fd EXISTS bm_chunk_w] "0"

close $fd_track
close $fd_watch

# - #8: RB.STAT memory_bytes closely tracks MEMORY USAGE across small Run containers
redis_command $fd RB.SETRANGE bm_mem_runs 0 6553599
set st_mem [redis_command $fd RB.STAT bm_mem_runs]
set mem_usage [redis_command $fd MEMORY USAGE bm_mem_runs]
assert_eq "MEMORY USAGE >= RB.STAT memory_bytes" [expr {$mem_usage >= [dict get $st_mem memory_bytes]}] "1"
assert_eq "MEMORY USAGE within 256B of RB.STAT memory_bytes" \
    [expr {$mem_usage - [dict get $st_mem memory_bytes] < 256}] "1"

# 6. RDB persistence test
assert_eq "SAVE" [redis_command $fd SAVE] "OK"
# - #9: INFO GeminiBitmap reports parent-visible persistence job count & in-process key count
set info_after_save [redis_command $fd INFO GeminiBitmap]
assert_eq "INFO GeminiBitmap rdb_saves >= 1 after SAVE" \
    [expr {[regexp {GeminiBitmap_rdb_saves:([0-9]+)} $info_after_save _ rs] && $rs >= 1}] "1"
assert_eq "INFO GeminiBitmap rdb_keys_saved_in_process >= 1 after SAVE" \
    [expr {[regexp {GeminiBitmap_rdb_keys_saved_in_process:([0-9]+)} $info_after_save _ rk] && $rk >= 1}] "1"
set digest_bm64 [redis_command $fd DEBUG DIGEST-VALUE bm64]
set digest_bmr  [redis_command $fd DEBUG DIGEST-VALUE bmr]
set digest_large [redis_command $fd DEBUG DIGEST-VALUE bm_large]
stop_server $fd

set fd [start_server {}]
assert_eq "RDB restore bm64 card" [redis_command $fd RB.CARD bm64] "4"
assert_eq "RDB restore bm64 digest" [redis_command $fd DEBUG DIGEST-VALUE bm64] $digest_bm64
assert_eq "RDB restore bmr card" [redis_command $fd RB.CARD bmr] "99910"
assert_eq "RDB restore bmr digest" [redis_command $fd DEBUG DIGEST-VALUE bmr] $digest_bmr
assert_eq "RDB restore bm_large card" [redis_command $fd RB.CARD bm_large] "49200"
assert_eq "RDB restore bm_large digest" [redis_command $fd DEBUG DIGEST-VALUE bm_large] $digest_large

# 7. AOF rewrite persistence test (via multi-chunk RB.LOADCHUNK, without RDB preamble)
redis_command $fd CONFIG SET aof-use-rdb-preamble no
redis_command $fd CONFIG SET appendonly yes
source [file join [file dirname [info script]] .. .. .. .. ci assert_aof.tcl]
WaitForAof $fd 5000
set info_after_aof [redis_command $fd INFO GeminiBitmap]
assert_eq "INFO GeminiBitmap aof_rewrites >= 1 after BGREWRITEAOF" \
    [expr {[regexp {GeminiBitmap_aof_rewrites:([0-9]+)} $info_after_aof _ ar] && $ar >= 1}] "1"
stop_server $fd

file delete -force "$tmpdir/dump.rdb"
set fd [start_server {--appendonly yes}]
assert_eq "AOF restore bm64 card" [redis_command $fd RB.CARD bm64] "4"
assert_eq "AOF restore bm64 max" [redis_command $fd RB.MAX bm64] $u64_max
assert_eq "AOF restore bmr card" [redis_command $fd RB.CARD bmr] "99910"
assert_eq "AOF restore bmr digest" [redis_command $fd DEBUG DIGEST-VALUE bmr] $digest_bmr
assert_eq "AOF multi-chunk restore bm_large card" [redis_command $fd RB.CARD bm_large] "49200"
assert_eq "AOF multi-chunk restore bm_large digest" [redis_command $fd DEBUG DIGEST-VALUE bm_large] $digest_large

stop_server $fd

# 8. Cross-module P1 #103 overwrite regression (Search Hash/JSON + FT.DROPINDEX DD & TimeSeries sourceKey)
set mod_dir [file dirname $module_path]
set search_so "$mod_dir/gemini_search.so"
set json_so "$mod_dir/gemini_json.so"
set ts_so "$mod_dir/gemini_timeseries.so"
set extra_mods {}
if {[file exists $json_so]} { lappend extra_mods --loadmodule $json_so }
if {[file exists $search_so]} { lappend extra_mods --loadmodule $search_so }
if {[file exists $ts_so]} { lappend extra_mods --loadmodule $ts_so }
if {[llength $extra_mods] > 0} {
  file delete -force "$tmpdir/dump.rdb" "$tmpdir/appendonlydir"
  set fd [start_server $extra_mods]
  redis_command $fd RB.ADD bm_src 7
  set bm_src_exp [redis_command $fd RB.EXPORT bm_src]

  if {[file exists $search_so]} {
    redis_command $fd FT.CREATE ix_bm_h ON HASH PREFIX 1 bmdoc: SCHEMA t TEXT
    redis_command $fd HSET bmdoc:1 t hello
    redis_command $fd HSET bmdoc:2 t hello
    redis_command $fd HSET bmdoc:3 t hello
    assert_eq "Cross-module Hash indexed before overwrite" [lindex [redis_command $fd FT.SEARCH ix_bm_h hello] 0] "3"
    assert_eq "Cross-module RB.OP OR overwrites Hash" [redis_command $fd RB.OP OR bmdoc:1 bm_src] "1"
    assert_eq "Cross-module RB.IMPORT overwrites Hash" [redis_command $fd RB.IMPORT bmdoc:2 $bm_src_exp] "OK"
    assert_eq "Cross-module RB.OP XOR deletes Hash" [redis_command $fd RB.OP XOR bmdoc:3 bm_src bm_src] "0"
    assert_eq "Cross-module Hash search drops overwritten docs" [lindex [redis_command $fd FT.SEARCH ix_bm_h hello] 0] "0"
    assert_eq "Cross-module FT.DROPINDEX DD OK (Hash)" [redis_command $fd FT.DROPINDEX ix_bm_h DD] "OK"
    assert_eq "Cross-module DD retains RB.OP bitmap (Hash)" [redis_command $fd EXISTS bmdoc:1] "1"
    assert_eq "Cross-module DD retains RB.IMPORT bitmap (Hash)" [redis_command $fd EXISTS bmdoc:2] "1"
    assert_eq "Cross-module deleted key stays absent (Hash)" [redis_command $fd EXISTS bmdoc:3] "0"

    if {[file exists $json_so]} {
      redis_command $fd FT.CREATE ix_bm_j ON JSON PREFIX 1 bmjdoc: SCHEMA {$.t} AS t TEXT
      redis_command $fd JSON.SET bmjdoc:1 {$} {{"t":"world"}}
      redis_command $fd JSON.SET bmjdoc:2 {$} {{"t":"world"}}
      assert_eq "Cross-module JSON indexed before overwrite" [lindex [redis_command $fd FT.SEARCH ix_bm_j world] 0] "2"
      assert_eq "Cross-module RB.OP OR overwrites JSON" [redis_command $fd RB.OP OR bmjdoc:1 bm_src] "1"
      assert_eq "Cross-module RB.IMPORT overwrites JSON" [redis_command $fd RB.IMPORT bmjdoc:2 $bm_src_exp] "OK"
      assert_eq "Cross-module JSON search drops overwritten docs" [lindex [redis_command $fd FT.SEARCH ix_bm_j world] 0] "0"
      assert_eq "Cross-module FT.DROPINDEX DD OK (JSON)" [redis_command $fd FT.DROPINDEX ix_bm_j DD] "OK"
      assert_eq "Cross-module DD retains RB.OP bitmap (JSON)" [redis_command $fd EXISTS bmjdoc:1] "1"
      assert_eq "Cross-module DD retains RB.IMPORT bitmap (JSON)" [redis_command $fd EXISTS bmjdoc:2] "1"
    }
  }

  if {[file exists $ts_so]} {
    redis_command $fd TS.CREATE bm_ts:src
    redis_command $fd TS.CREATE bm_ts:dst
    redis_command $fd TS.CREATERULE bm_ts:src bm_ts:dst AGGREGATION avg 1000
    assert_eq "Cross-module TS sourceKey set before overwrite" \
        [dict get [redis_command $fd TS.INFO bm_ts:dst] sourceKey] "bm_ts:src"
    assert_eq "Cross-module RB.OP OR overwrites TS source" [redis_command $fd RB.OP OR bm_ts:src bm_src] "1"
    assert_eq "Cross-module TS sourceKey cleared after overwrite" \
        [dict get [redis_command $fd TS.INFO bm_ts:dst] sourceKey] "(nil)"
  }

  stop_server $fd
}

file delete -force $tmpdir

puts "=== gemini-bitmap TCL tests: $passed passed, $failed failed ==="
if {$failed > 0} { exit 1 }
exit 0
