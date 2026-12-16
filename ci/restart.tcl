# Shared by Search and JSON standalone persistence tests.
source [file join [file dirname [info script]] resp_deadline.tcl]
source [file join [file dirname [info script]] assert_aof.tcl]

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
      close $fd
      set actual [InfoField $state process_id]
      if {$actual ne $pid} { error "Port $port belongs to pid $actual, expected $pid" }
      set loading [InfoField $state loading]
      if {$loading eq "0"} { return }
      if {$loading ne "1"} { error "Unexpected loading status: $state" }
    }
    after [expr {min(100, max(0, $deadline - [clock milliseconds]))}]
  }
  error "Server pid $pid on port $port did not finish loading: $state"
}

proc StartTestServer {name module port dir args} {
  set log [file join $dir ${name}_tcl_test.log]
  set pid [exec redis-server --bind 127.0.0.1 --port $port --daemonize no --loglevel warning \
      --dbfilename ${name}_tcl_test.rdb --dir $dir --enable-debug-command local \
      --loadmodule $module {*}$args >>& $log &]
  if {[catch {WaitForServer $port $pid 10000} err]} {
    set f [open $log r]
    puts stderr "Redis log:\n[read $f]"
    close $f
    error "redis-server failed to start on port $port: $err"
  }
}

proc ShutdownTestServer {mode} {
  global redis_fd
  catch {r SHUTDOWN $mode} result
  if {![eof $redis_fd]} { error "SHUTDOWN $mode failed: $result" }
  close $redis_fd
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
  start_redis $module_path $port --appendonly no
  set redis_fd [redis_connect localhost $port]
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

  start_redis $module_path $port --appendonly yes
  set redis_fd [redis_connect localhost $port]
  if {[lindex [r CONFIG GET appendonly] 1] ne "yes" || [r GET $marker] ne [file tail $base]} {
    error "Missing incremental AOF marker after restarting from $base"
  }
  r DEL $marker
  r CONFIG SET appendonly no
}
