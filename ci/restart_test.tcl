# Exercise the actual foreground child and socket on each engine.
source [file join [file dirname [info script]] restart.tcl]
set module_path [file normalize [lindex $argv 0]]
set test_dir [file join /tmp gemini_restart_[pid]]
file mkdir $test_dir
set listener [socket -server {} -myaddr 127.0.0.1 0]
set port [lindex [fconfigure $listener -sockname] 2]
close $listener

# Reject hostname lookups even on a host where localhost happens to resolve
# to IPv4 first. Retain the exact connection that passed the readiness probe.
rename redis_connect Connect
proc redis_connect {host port} {
  if {$host ne "127.0.0.1"} { error "Ambiguous endpoint $host" }
  return [Connect $host $port]
}
rename WaitForServer Probe
proc WaitForServer {port pid timeout} {
  set ::verified [Probe $port $pid $timeout]
  if {$::fail_start} {
    set ::failed_pid $pid
    close $::verified
    error "Injected startup error"
  }
  return $::verified
}
proc start_redis {module port args} {
  return [StartTestServer lifecycle $module $port $::test_dir {*}$args]
}
set fail_start 0
set redis_fd [start_redis $module_path $port]
if {$redis_fd ne $verified} { error "Discarded verified connection" }
r JSON.SET sample $ {{"value":42}}
RestartFromRdb BGSAVE
if {$redis_fd ne $verified} { error "Discarded verified RDB connection" }
if {[r JSON.GET sample .value] ne "42"} { error "RDB document missing" }
RestartFromRewrittenAof .aof
if {$redis_fd ne $verified} { error "Discarded verified AOF connection" }
if {[r JSON.GET sample .value] ne "42"} { error "AOF document missing" }
set secondary [TestServerClient $port]
if {$secondary ne $verified || $secondary eq $redis_fd} { error "Unexpected secondary connection" }

# Restart an independent instance without disturbing the primary. Exercise both
# persistence modes used by Search Phase 62 and the JSON command AOF test.
set primary_pid [TestServerPid $port]
proc ForeignServer {fd host port} {
  set ::foreign $fd
  fconfigure $fd -translation binary -buffering none
  set data "process_id:[pid]\r\nloading:0\r\n"
  puts -nonewline $fd "\$[string length $data]\r\n$data\r\n"
}
set listener [socket -server ForeignServer -myaddr 127.0.0.1 0]
set aux [lindex [fconfigure $listener -sockname] 2]
if {![catch {StartTestServer occupied $module_path $aux $test_dir} err] ||
    ![string match "*belongs to pid [pid], expected*" $err] || [info exists ::test_servers($aux)]} {
  error "Accepted an unrelated listener: $err"
}
close $foreign
close $listener
foreach mode {rdb aof} {
  set dir [file join $test_dir $mode]
  file mkdir $dir
  set fd [StartTestServer aux $module_path $aux $dir --save "" --appendonly [expr {$mode eq "aof" ? "yes" : "no"}] \
      --aof-use-rdb-preamble no]
  set old [TestServerPid $aux]
  redis_command $fd SET sentinel $mode
  if {$mode eq "rdb"} {
    redis_command $fd SAVE
  } else {
    RewriteAof $fd 6000
  }
  set fd [RestartTestServer $aux]
  if {$fd ne $verified || [TestServerPid $aux] eq $old || [redis_command $fd GET sentinel] ne $mode} {
    error "Did not load $mode in a new process"
  }
  ShutdownTestServer NOSAVE $aux
}

# Lose the SHUTDOWN connection without terminating the process. An immediate
# EOF must not allow a second launch or leave close blocked on the live child.
set lost [StartTestServer lost $module_path $aux $test_dir]
set old [TestServerPid $aux]
set control [TestServerClient $aux]
set lost_id [redis_command $lost CLIENT ID]
# Complete the injection before entering the deadline. Wait for real EOF using
# the normal command budget, then expire the same budget at the child wait.
if {[redis_command $control CLIENT KILL ID $lost_id] != 1} { error "Failed to disconnect test client" }
close $control
rename redis_send_raw Send
proc redis_send_raw {fd args} {
  if {$fd ne $::lost || $args ne "SHUTDOWN NOSAVE"} { error "Unexpected command: $args" }
}
rename SyncCommand RealSync
proc SyncCommand {fd deadline args} {
  set ::shutdown_deadline $deadline
  RealSync $fd $deadline {*}$args
}
rename WaitForTestServerExit RealWait
proc WaitForTestServerExit {server_pid deadline} {
  if {$deadline != $::shutdown_deadline || $server_pid ne $::old} { error "Wrong child or fresh deadline" }
  # Inspect the actual live child once, then reach the deadline on the
  # next clock tick. The socket read above used the real clock.
  set ::ticks 0
  rename clock RealClock
  proc clock {subcommand args} {
    if {$subcommand eq "milliseconds"} {
      return [expr {$::shutdown_deadline - ([incr ::ticks] == 1)}]
    }
    RealClock $subcommand {*}$args
  }
  set failed [catch {RealWait $server_pid $deadline} err opts]
  rename clock {}
  rename RealClock clock
  if {$failed} { return -options $opts $err }
}
set start [clock milliseconds]
set failed [catch {RestartTestServer $aux} err]
rename WaitForTestServerExit {}
rename RealWait WaitForTestServerExit
rename SyncCommand {}
rename RealSync SyncCommand
rename redis_send_raw {}
rename Send redis_send_raw
if {!$failed || ![string match "*pid $old *timeout waiting for child exit*" $err] || $ticks < 2 ||
    [clock milliseconds] - $start > 2000 || [info exists ::test_servers($aux)] || ![catch {exec kill -0 $old}]} {
  error "Lost SHUTDOWN connection: $err"
}
if {[TestServerPid $port] ne $primary_pid || [r JSON.GET sample .value] ne "42"} {
  error "Auxiliary shutdown affected the primary"
}

# A paused server must not turn a late successful INFO into a passing check.
r CONFIG SET appendonly yes
WaitForAof $redis_fd 3000
r CLIENT PAUSE 400 ALL
if {![catch {WaitForAof $secondary 50} err] || ![string match "*timeout*" $err]} {
  error "Stalled AOF INFO did not time out: $err"
}
if {[lsearch -exact [file channels] $secondary] >= 0} { error "Stalled socket still open" }
ShutdownTestServer NOSAVE

# The socket reaches EOF in both cases. Only the child status distinguishes
# a clean NOSAVE from the server dying as SHUTDOWN is sent.
set redis_fd [start_redis $module_path $port]
set kill_pid [TestServerPid $port]
rename redis_send_raw Send
proc redis_send_raw {fd args} {
  if {$args eq "SHUTDOWN NOSAVE"} {
    exec kill -KILL $::kill_pid
    return
  }
  Send $fd {*}$args
}
if {![catch {ShutdownTestServer NOSAVE} err] || ![string match "*CHILDKILLED*SIGKILL*" $err]} {
  error "Unexpected shutdown result: $err"
}
set fail_start 1
if {![catch {start_redis $module_path $port} err] || ![string match "*Injected startup error*" $err]} {
  error "Unexpected startup result: $err"
}
if {[array size ::test_servers] || ![catch {exec kill -0 $failed_pid}]} { error "Startup child leaked" }
file delete -force $test_dir
puts "PASS: verified sockets, independent restarts, lost SHUTDOWN, AOF deadline, exits and startup cleanup"
