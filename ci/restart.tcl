# Shared by the standalone persistence tests for Search, JSON and Bloom.
source [file join [file dirname [info script]] assert_aof.tcl]

proc redis_connect {host port} {
  set fd [socket $host $port]
  fconfigure $fd -translation binary -buffering full
  return $fd
}

proc redis_command {fd args} {
  redis_send_raw $fd {*}$args
  return [redis_read_reply $fd]
}

proc redis_read_reply {fd} {
  gets $fd line
  set type [string index $line 0]
  set data [string range $line 1 end]
  set data [string trimright $data "\r"]

  switch $type {
    "+" { return $data }
    "-" { error $data }
    ":" { return [expr {int($data)}] }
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
    default {
      error "Unknown reply type: $type ($line)"
    }
  }
}

proc r {args} {
  global redis_fd
  return [redis_command $redis_fd {*}$args]
}

# A listening socket can still serve LOADING errors while RDB/AOF replay is in progress.
proc WaitForServer {port pid timeout} {
  set deadline [expr {[clock milliseconds] + $timeout}]
  set state "not connected"
  while {[clock milliseconds] < $deadline} {
    if {![catch {redis_connect 127.0.0.1 $port} fd]} {
      set source [fconfigure $fd -sockname]
      if {[catch {SyncCommand $fd $deadline INFO server persistence} state]} {
        catch {close $fd}
        error "Probe from $source to port $port (expected pid $pid): $state"
      }
      set actual [InfoField $state process_id]
      set loading [InfoField $state loading]
      if {$actual eq $pid && $loading eq "0"} { return $fd }
      close $fd
      if {$actual ne $pid} { error "Port $port belongs to pid $actual, expected $pid" }
      if {$loading ne "1"} { error "Unexpected loading status: $state" }
    }
    after [expr {min(100, max(0, $deadline - [clock milliseconds]))}]
  }
  error "Server pid $pid on port $port did not finish loading: $state"
}

# Keep the process handle and the exact verified connection for each instance.
proc TestServerPid {port} {
  return [pid [dict get $::test_servers($port) child]]
}

proc TestServerClient {port} {
  return [WaitForServer $port [TestServerPid $port] 10000]
}

# A blocking pipeline close reports CHILDSTATUS and CHILDKILLED, but has no
# timeout. Only close after the owned child is waitable or has been killed.
proc WaitForTestServerExit {server_pid deadline} {
  while {[clock milliseconds] < $deadline} {
    if {$::tcl_platform(os) eq "Linux"} {
      set f [open /proc/$server_pid/stat r]
      set exited [regexp {^\d+ \(.*\) [ZX] } [read $f]]
      close $f
    } else {
      set exited [string match Z* [string trim [exec ps -p $server_pid -o stat=]]]
    }
    if {$exited} { return }
    after [expr {min(10, max(0, $deadline - [clock milliseconds]))}]
  }
  error "timeout waiting for child exit"
}

# A failed test can leave the verified socket closed or out of sync. Reap
# the child through its handle without issuing further commands on that socket.
proc AbortTestServer {child} {
  catch {exec kill -KILL [pid $child]}
  catch {close $child} status
  return $status
}

proc ValkeyServerBin {} {
  foreach k {VALKEY_SERVER_BIN REDIS_SERVER_BIN REDIS_SERVER} {
    if {[info exists ::env($k)] && $::env($k) ne ""} { return $::env($k) }
  }
  return "valkey-server"
}

proc StartTestServer {name module port dir args} {
  if {[info exists ::test_servers($port)]} { error "Server already active on port $port" }
  set log [file join $dir ${name}_tcl_test.log]
  set child [open [list | [ValkeyServerBin] --bind 127.0.0.1 --port $port --daemonize no --loglevel warning \
      --dbfilename ${name}_tcl_test.rdb --dir $dir --enable-debug-command local \
      --loadmodule $module {*}$args >>& $log] w]
  set server_pid [pid $child]
  if {[catch {WaitForServer $port $server_pid 10000} fd]} {
    set status [AbortTestServer $child]
    set f [open $log r]
    puts stderr "Redis log:\n[read $f]"
    close $f
    error "redis-server pid $server_pid failed to start on port $port: $fd, $status"
  }
  set ::test_servers($port) [dict create child $child fd $fd log $log start [list $name $module $port $dir {*}$args]]
  return $fd
}

proc ShutdownTestServer {mode {port ""} {timeout_ms 10000}} {
  if {$port eq ""} { set port $::port }
  set server_pid [TestServerPid $port]
  set server $::test_servers($port)
  unset ::test_servers($port)
  set fd [dict get $server fd]
  set child [dict get $server child]
  set deadline [expr {[clock milliseconds] + $timeout_ms}]
  set failed [catch {
    SyncCommand $fd $deadline SHUTDOWN $mode
    WaitForTestServerExit $server_pid $deadline
  } err]
  catch {close $fd}
  set context "Server pid $server_pid port $port log [dict get $server log]"
  if {$failed} { error "$context SHUTDOWN $mode failed: $err, [AbortTestServer $child]" }
  if {[catch {close $child} status opts]} {
    error "$context exited abnormally ([dict get $opts -errorcode]): $status"
  }
  if {[clock milliseconds] >= $deadline} { error "$context SHUTDOWN $mode timeout" }
}

proc RestartTestServer {port {timeout_ms 10000}} {
  set old [TestServerPid $port]
  set start [dict get $::test_servers($port) start]
  ShutdownTestServer NOSAVE $port $timeout_ms
  set fd [StartTestServer {*}$start]
  if {[TestServerPid $port] eq $old} { error "Server pid $old unchanged after restart on port $port" }
  return $fd
}

# A failed assertion may bypass normal cleanup of an auxiliary instance.
proc CleanupTestServers {} {
  foreach port [array names ::test_servers] {
    if {$port ne $::port} {
      set server $::test_servers($port)
      unset ::test_servers($port)
      catch {close [dict get $server fd]}
      AbortTestServer [dict get $server child]
    }
  }
}

proc SaveSnapshot {} {
  global redis_fd
  r BGSAVE
  set deadline [expr {[clock milliseconds] + 3000}]
  while {1} {
    set info [SyncCommand $redis_fd $deadline INFO persistence]
    if {[InfoField $info rdb_bgsave_in_progress] eq "0"} {
      if {[InfoField $info rdb_last_bgsave_status] ne "ok"} { error "BGSAVE failed: $info" }
      return
    }
    after 50
  }
}

proc RestartFromRdb {mode} {
  global redis_fd module_path port
  set marker "snapshot:[pid]"
  set value [clock clicks]
  r SET $marker $value
  if {$mode eq "BGSAVE"} {
    SaveSnapshot
    # This marker must come from the completed child, never a later shutdown save.
    r DEL $marker
    ShutdownTestServer NOSAVE
  } elseif {$mode eq "SAVE"} {
    ShutdownTestServer SAVE
  } else {
    error "Unexpected RDB mode: $mode"
  }
  set redis_fd [start_redis $module_path $port --appendonly no]
  if {[r GET $marker] ne $value} { error "Missing $mode snapshot marker after restart" }
  r DEL $marker
}

# Search and JSON Tcl suites share the same server lifecycle. Verify both
# the new base and a write made only to its incremental tail.
proc RestartFromRewrittenAof {extension} {
  global redis_fd test_dir module_path port
  set rdb [file join $test_dir [lindex [r CONFIG GET dbfilename] 1]]
  r CONFIG SET appendonly yes
  WaitForAof $redis_fd 3000
  set previous [ActiveAofBase $test_dir]
  if {$extension eq ".aof"} { r CONFIG SET aof-use-rdb-preamble no }
  RewriteAof $redis_fd 3000
  set base [ActiveAofBase $test_dir]
  if {$base eq $previous || [file extension $base] ne $extension} {
    error "Expected a new $extension base, got $previous -> $base"
  }
  set marker "aof-tail:[pid]"
  r SET $marker [file tail $base]
  ShutdownTestServer NOSAVE
  if {[file exists $rdb]} { file rename -force $rdb "$rdb.before-aof" }

  set redis_fd [start_redis $module_path $port --appendonly yes]
  if {[lindex [r CONFIG GET appendonly] 1] ne "yes" || [r GET $marker] ne [file tail $base]} {
    error "Missing incremental AOF marker after restarting from $base"
  }
  r DEL $marker
  r CONFIG SET appendonly no
}
