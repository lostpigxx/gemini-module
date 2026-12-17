# Shared by Search and JSON standalone persistence tests.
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

proc TestServerClient {port} {
  return [WaitForServer $port [pid $::test_server] 10000]
}

# The blocking pipe owns the foreground child. Closing it waits for the
# process and reports both nonzero exit status and signal termination.
proc FinishTestServer {abort} {
  set child $::test_server
  unset ::test_server
  set server_pid [pid $child]
  if {$abort} { catch {exec kill -KILL $server_pid} }
  if {[catch {close $child} err opts]} {
    error "Server pid $server_pid exited abnormally ([dict get $opts -errorcode]): $err"
  }
}

proc StartTestServer {name module port dir args} {
  if {[info exists ::test_server]} { error "Previous server still active" }
  set log [file join $dir ${name}_tcl_test.log]
  set ::test_server [open [list | redis-server --bind 127.0.0.1 --port $port --daemonize no --loglevel warning \
      --dbfilename ${name}_tcl_test.rdb --dir $dir --enable-debug-command local \
      --loadmodule $module {*}$args >>& $log] w]
  if {[catch {TestServerClient $port} fd]} {
    catch {FinishTestServer 1} status
    set f [open $log r]
    puts stderr "Redis log:\n[read $f]"
    close $f
    error "redis-server failed to start on port $port: $fd, $status"
  }
  return $fd
}

proc ShutdownTestServer {mode} {
  global redis_fd
  set failed [catch {SyncCommand $redis_fd [expr {[clock milliseconds] + 10000}] SHUTDOWN $mode} err]
  catch {close $redis_fd}
  if {$failed} {
    catch {FinishTestServer 1} status
    error "SHUTDOWN $mode failed: $err, $status"
  }
  FinishTestServer 0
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
  r BGREWRITEAOF
  WaitForAof $redis_fd 3000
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
