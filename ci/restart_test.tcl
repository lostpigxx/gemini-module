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
rename redis_send_raw Send
proc redis_send_raw {fd args} {
  if {$args eq "SHUTDOWN NOSAVE"} {
    exec kill -KILL [pid $::test_server]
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
if {[info exists ::test_server] || ![catch {exec kill -0 $failed_pid}]} { error "Startup child leaked" }
file delete -force $test_dir
puts "PASS: verified sockets, AOF deadline, normal and abnormal exits, startup cleanup"
