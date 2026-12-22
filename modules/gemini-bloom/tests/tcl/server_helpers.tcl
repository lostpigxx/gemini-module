# Keep the verified connection for the lifetime of this server. A successful
# connect alone does not prove that our child won the race to bind the port.
proc valkey_server_bin {} {
  foreach k {VALKEY_SERVER_BIN REDIS_SERVER_BIN REDIS_SERVER} {
    if {[info exists ::env($k)] && $::env($k) ne ""} { return $::env($k) }
  }
  return "valkey-server"
}

proc start_redis {port dir dbfile args} {
  global module_path
  set log [file join $dir redis.log]
  set child [open [list | [valkey_server_bin] --bind 127.0.0.1 --port $port --daemonize no \
    --loglevel warning --logfile $log --dir $dir --dbfilename $dbfile \
    --enable-debug-command yes --repl-diskless-sync-delay 0 \
    --loadmodule $module_path {*}$args >>& $log] w]
  return [wait_bloom_server $port $child $log]
}

proc start_redis_with_conf {conf_path port dir args} {
  set log [file join $dir redis.log]
  set child [open [list | [valkey_server_bin] $conf_path --bind 127.0.0.1 --port $port --daemonize no \
    --loglevel warning --logfile $log --dir $dir \
    --enable-debug-command yes --repl-diskless-sync-delay 0 \
    {*}$args >>& $log] w]
  return [wait_bloom_server $port $child $log]
}

# INFO server is available while RDB or AOF replay still rejects data commands.
# Keep the original ten-second budget and return only the socket verified at idle.
proc wait_bloom_server {port child log} {
  if {![catch {BloomAof::WaitForServer $port [pid $child] 10000} fd opts]} {
    # Ordinary suites take over shutdown via the verified socket. Detach only
    # after startup, so even a failed probe has a handle for kill and wait.
    fconfigure $child -blocking 0
    close $child
    return $fd
  }
  BloomAof::AbortTestServer $child
  if {[file exists $log]} {
    set f [open $log r]
    puts stderr "Redis log:\n[read $f]"
    close $f
  }
  return -options $opts $fd
}

# No TCP port or client commands. Inspect only the foreground child's output
# and exit status, distinguishing module rejection from an unrelated failure.
proc module_load_should_fail {name args} {
  global module_path test_dir
  set sock [file join $test_dir bad-config.sock]
  set pipe [open [list | [valkey_server_bin] --port 0 --unixsocket $sock --daemonize no \
    --dir $test_dir --dbfilename bad-config.rdb --loadmodule $module_path {*}$args 2>@1] r]
  fconfigure $pipe -blocking 0
  set output ""
  for {set i 0} {$i < 200} {incr i} {
    append output [read $pipe]
    if {[eof $pipe] || [string match "*Ready to accept connections*" $output]} { break }
    after 25
  }
  set running [expr {![eof $pipe]}]
  if {$running} { catch {exec kill -TERM [pid $pipe]} }
  # A blocking close waits for the child and reports its exit status.
  fconfigure $pipe -blocking 1
  set failed [catch {close $pipe} err opts]
  if {$running || !$failed || [lindex [dict get $opts -errorcode] 0] ne "CHILDSTATUS" ||
      [string first "initialization failed" $output] < 0} {
    error "$name: expected module initialization failure, got $err\n$output"
  }
}

proc wait_replica_link {fd} {
  for {set i 0} {$i < 100} {incr i} {
    if {[string first "master_link_status:up" [redis_command $fd INFO replication]] >= 0} { return }
    after 100
  }
  error "Replica link did not come up"
}

# Keep these suites' independent RESP clients. The isolated AOF instance
# also needs a child handle, since a deadline failure closes its socket.
namespace eval BloomAof {
  source [file join [file dirname [info script]] .. .. .. .. ci restart.tcl]
}

proc WithBloomAofServer {body {preamble no}} {
  upvar 1 afd fd aof_dir dir aof_port port
  set port [find_free_port]
  set dir [file join $::test_dir "aof_${port}_[clock clicks]"]
  file mkdir $dir
  set fd [BloomAof::StartTestServer bloom $::module_path $port $dir \
    --save "" --appendonly yes --aof-use-rdb-preamble $preamble]
  set original [BloomAof::TestServerPid $port]
  if {[catch {
    uplevel 1 $body
    if {[BloomAof::TestServerPid $port] eq $original} { error "AOF test did not restart pid $original" }
  } err opts]} {
    BloomAof::CleanupTestServers
    return -options $opts $err
  }
  BloomAof::ShutdownTestServer NOSAVE $port
  file delete -force $dir
}
