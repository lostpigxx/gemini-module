# Shared helpers for the gemini_crdt Tcl integration tests (Redis 7.2 and Valkey 9).
#
# Environment:
#   REDIS_SERVER_BIN        server binary (default: redis-server or valkey-server from PATH)
#   GEMINI_TEST_PORT_BASE   allocate ports sequentially from this base instead of asking the OS
#   GEMINI_TEST_TMPDIR      parent directory for server data directories (default /tmp)

package require Tcl 8.5

set ::passed 0
set ::failed 0

# ---------------------------------------------------------------------------
# RESP client (RESP2 and RESP3)
# ---------------------------------------------------------------------------

proc redis_connect {host port} {
  set fd [socket $host $port]
  fconfigure $fd -translation binary -buffering full
  return $fd
}

# Returns {type value}. Errors are raised. Aggregates return a list of values.
proc read_reply {fd} {
  if {[gets $fd line] < 0} { error "connection closed" }
  set type [string index $line 0]
  set data [string trimright [string range $line 1 end] "\r"]
  switch -- $type {
    "+" { return [list "+" $data] }
    "-" { error $data }
    ":" { return [list ":" $data] }
    "," { return [list "," $data] }
    "(" { return [list "(" $data] }
    "#" { return [list "#" [expr {$data eq "t" ? 1 : 0}]] }
    "_" { return [list "_" "(nil)"] }
    "$" - "=" - "!" {
      if {$data == -1} { return [list $type "(nil)"] }
      set payload [read $fd [expr {$data + 2}]]
      set payload [string range $payload 0 end-2]
      if {$type eq "!"} { error $payload }
      if {$type eq "="} { set payload [string range $payload 4 end] }
      return [list $type $payload]
    }
    "*" - "~" - ">" {
      if {$data == -1} { return [list $type "(nil)"] }
      set result {}
      for {set i 0} {$i < $data} {incr i} {
        lappend result [lindex [read_reply $fd] 1]
      }
      return [list $type $result]
    }
    "%" - "|" {
      set result {}
      for {set i 0} {$i < $data * 2} {incr i} {
        lappend result [lindex [read_reply $fd] 1]
      }
      if {$type eq "|"} { return [read_reply $fd] }
      return [list "%" $result]
    }
    default { error "Unknown reply type: '$type' ($line)" }
  }
}

proc send_command {fd args} {
  set cmd "*[llength $args]\r\n"
  foreach arg $args {
    append cmd "\$[string length $arg]\r\n$arg\r\n"
  }
  puts -nonewline $fd $cmd
  flush $fd
}

proc rc {fd args} {
  send_command $fd {*}$args
  return [lindex [read_reply $fd] 1]
}

proc rc_typed {fd args} {
  send_command $fd {*}$args
  return [read_reply $fd]
}

proc kv_get {flat key} {
  for {set i 0} {$i < [llength $flat]} {incr i 2} {
    if {[lindex $flat $i] eq $key} {
      return [lindex $flat [expr {$i + 1}]]
    }
  }
  error "Key '$key' not found in: $flat"
}

proc info_field {fd section field} {
  set info [rc $fd INFO $section]
  foreach line [split $info "\n"] {
    set line [string trimright $line "\r"]
    if {[string match "${field}:*" $line]} {
      return [string range $line [expr {[string length $field] + 1}] end]
    }
  }
  return ""
}

proc crdt_info {fd key field} { return [kv_get [rc $fd CRDT.INFO $key] $field] }
proc state_digest {fd key} { return [crdt_info $fd $key state_digest] }

# ---------------------------------------------------------------------------
# Assertions
# ---------------------------------------------------------------------------

proc assert_eq {actual expected msg} {
  if {$actual eq $expected} {
    incr ::passed
  } else {
    incr ::failed
    puts "FAIL: $msg (expected '$expected', got '$actual')"
  }
}

proc assert_true {cond msg} {
  if {[uplevel 1 [list expr $cond]]} {
    incr ::passed
  } else {
    incr ::failed
    puts "FAIL: $msg (condition: $cond)"
  }
}

proc assert_match {pattern actual msg} {
  if {[string match $pattern $actual]} {
    incr ::passed
  } else {
    incr ::failed
    puts "FAIL: $msg (expected match '$pattern', got '$actual')"
  }
}

proc assert_err {script pattern msg} {
  if {[catch {uplevel 1 $script} err]} {
    if {[string match $pattern $err]} {
      incr ::passed
    } else {
      incr ::failed
      puts "FAIL: $msg (expected error matching '$pattern', got '$err')"
    }
  } else {
    incr ::failed
    puts "FAIL: $msg (expected error matching '$pattern', succeeded with '$err')"
  }
}

proc wait_until {script timeout_ms msg} {
  set deadline [expr {[clock milliseconds] + $timeout_ms}]
  while {[clock milliseconds] < $deadline} {
    if {![catch {uplevel 1 [list expr $script]} ok] && $ok} {
      incr ::passed
      return 1
    }
    after 50
  }
  incr ::failed
  puts "FAIL: $msg (timed out waiting for: $script)"
  return 0
}

# ---------------------------------------------------------------------------
# Servers
# ---------------------------------------------------------------------------

set ::next_port 0
proc find_free_port {} {
  if {[info exists ::env(GEMINI_TEST_PORT_BASE)] && $::env(GEMINI_TEST_PORT_BASE) ne ""} {
    set p [expr {$::env(GEMINI_TEST_PORT_BASE) + $::next_port}]
    incr ::next_port
    return $p
  }
  set s [socket -server {} 0]
  set port [lindex [fconfigure $s -sockname] 2]
  close $s
  return $port
}

proc find_redis_bin {} {
  if {[info exists ::env(REDIS_SERVER_BIN)] && $::env(REDIS_SERVER_BIN) ne ""} {
    return $::env(REDIS_SERVER_BIN)
  }
  foreach bin {redis-server valkey-server} {
    if {![catch {exec which $bin} path]} {
      return $path
    }
  }
  error "Neither redis-server nor valkey-server found in PATH"
}

proc make_tmpdir {name} {
  set root "/tmp"
  if {[info exists ::env(GEMINI_TEST_TMPDIR)] && $::env(GEMINI_TEST_TMPDIR) ne ""} {
    set root $::env(GEMINI_TEST_TMPDIR)
  }
  set dir [file join $root "gemini_crdt_${name}_[pid]"]
  file delete -force $dir
  file mkdir $dir
  return $dir
}

proc parse_info_field {info_text field} {
  foreach line [split $info_text "\n"] {
    set line [string trimright $line "\r"]
    if {[string match "${field}:*" $line]} {
      return [string range $line [expr {[string length $field] + 1}] end]
    }
  }
  return ""
}

proc start_server {bin mod_path port dir extra_args {mod_args {}}} {
  set cmd [list $bin --bind 127.0.0.1 --port $port --dir $dir --save "" --enable-debug-command yes --daemonize no \
               --loadmodule $mod_path {*}$mod_args]
  foreach a $extra_args { lappend cmd $a }
  set pid [exec {*}$cmd >>& "$dir/server.log" &]
  for {set i 0} {$i < 300} {incr i} {
    if {[catch {exec kill -0 $pid}]} {
      error "Server pid $pid exited before binding port $port (see $dir/server.log)"
    }
    if {![catch {set fd [redis_connect 127.0.0.1 $port]}]} {
      if {![catch {rc $fd INFO server persistence} info]} {
        set actual [parse_info_field $info process_id]
        set loading [parse_info_field $info loading]
        if {$actual ne "" && $actual ne $pid} {
          catch {close $fd}
          catch {exec kill $pid}
          error "Port $port belongs to pid $actual, expected $pid"
        }
        if {$actual eq $pid && $loading eq "0"} {
          if {![catch {rc $fd EXISTS __probe__}]} {
            close $fd
            return $pid
          }
        }
      }
      catch {close $fd}
    }
    after 50
  }
  catch {exec kill $pid}
  error "Server pid $pid failed to start on port $port (see $dir/server.log)"
}

proc stop_server {pid port {how NOSAVE}} {
  catch {
    set fd [redis_connect 127.0.0.1 $port]
    set info [rc $fd INFO server]
    set actual [parse_info_field $info process_id]
    if {$actual eq $pid} {
      if {$how eq "SAVE"} {
        rc $fd SHUTDOWN SAVE
      } else {
        rc $fd SHUTDOWN NOSAVE
      }
    }
    close $fd
  }
  for {set i 0} {$i < 100} {incr i} {
    if {[catch {exec kill -0 $pid}]} break
    after 50
  }
  if {![catch {exec kill -0 $pid}]} {
    catch {exec kill $pid}
    for {set i 0} {$i < 60} {incr i} {
      if {[catch {exec kill -0 $pid}]} break
      after 50
    }
    catch {exec kill -KILL $pid}
  }
}

proc wait_aof_rewrite {fd} {
  for {set i 0} {$i < 200} {incr i} {
    set pinfo [rc $fd INFO persistence]
    if {[string first "aof_rewrite_in_progress:0" $pinfo] >= 0 &&
        [string first "aof_rewrite_scheduled:0" $pinfo] >= 0} {
      return
    }
    after 50
  }
  error "AOF rewrite did not finish"
}

proc wait_replica_synced {primary replica} {
  set deadline [expr {[clock milliseconds] + 15000}]
  while {[clock milliseconds] < $deadline} {
    set p [info_field $primary replication master_repl_offset]
    set r [info_field $replica replication master_link_status]
    set ro [info_field $replica replication slave_repl_offset]
    if {$r eq "up" && $p ne "" && $p == $ro} { return }
    after 50
  }
  error "replica did not catch up"
}

# ---------------------------------------------------------------------------
# Synchronization between sites (the syncer loop of the design, inline)
# ---------------------------------------------------------------------------

# Pushes key from src to dst once using dst's current context. Returns the MERGE changed flag,
# or -1 when the key does not exist on src.
proc sync_key {src dst key {db 0}} {
  set ctx [rc $dst CRDT.CONTEXT $key]
  for {set attempt 0} {$attempt < 3} {incr attempt} {
    if {$ctx eq "(nil)"} {
      set delta [rc $src CRDT.DELTA $key]
    } else {
      set delta [rc $src CRDT.DELTA $key CONTEXT $ctx]
    }
    if {$delta eq "(nil)"} { return -1 }
    if {[catch {rc $dst CRDT.MERGE $key $delta} reply]} {
      if {[string match "CRDTSTALE*" $reply]} {
        set ctx [rc $dst CRDT.CONTEXT $key]
        continue
      }
      error $reply
    }
    return [kv_get $reply changed]
  }
  error "sync of $key kept failing with CRDTSTALE"
}

proc sync_all {fds keys {rounds 2}} {
  for {set r 0} {$r < $rounds} {incr r} {
    foreach a $fds {
      foreach b $fds {
        if {$a eq $b} continue
        foreach k $keys { sync_key $a $b $k }
      }
    }
  }
}

proc finish_tests {name} {
  puts "=== $name: $::passed passed, $::failed failed ==="
  if {$::failed > 0} { exit 1 }
  exit 0
}
