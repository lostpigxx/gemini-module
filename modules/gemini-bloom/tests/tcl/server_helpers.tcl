# Keep the verified connection for the lifetime of this server. A successful
# connect alone does not prove that our child won the race to bind the port.
proc start_redis {port dir dbfile args} {
  global module_path
  set log [file join $dir redis.log]
  set child [exec redis-server --bind 127.0.0.1 --port $port --daemonize no \
    --loglevel warning --logfile $log --dir $dir --dbfilename $dbfile \
    --enable-debug-command yes --repl-diskless-sync-delay 0 \
    --loadmodule $module_path {*}$args > /dev/null 2>@1 &]
  for {set i 0} {$i < 100} {incr i} {
    if {![catch {redis_connect 127.0.0.1 $port} fd]} {
      if {![catch {redis_command $fd INFO server} info] &&
          [regexp -line {^process_id:([0-9]+)\r?$} $info _ actual]} {
        if {$actual == $child} { return $fd }
        close $fd
        error "Port $port belongs to PID $actual, expected $child"
      }
      catch {close $fd}
    }
    after 100
  }
  if {[file exists $log]} {
    set f [open $log r]
    puts "Redis log:\n[read $f]"
    close $f
  }
  error "redis-server PID $child did not become ready on port $port"
}

proc start_redis_with_conf {conf_path port dir args} {
  set log [file join $dir redis.log]
  set child [exec redis-server $conf_path --bind 127.0.0.1 --port $port --daemonize no \
    --loglevel warning --logfile $log --dir $dir \
    --enable-debug-command yes --repl-diskless-sync-delay 0 \
    {*}$args > /dev/null 2>@1 &]
  for {set i 0} {$i < 100} {incr i} {
    if {![catch {redis_connect 127.0.0.1 $port} fd]} {
      if {![catch {redis_command $fd INFO server} info] &&
          [regexp -line {^process_id:([0-9]+)\r?$} $info _ actual]} {
        if {$actual == $child} { return $fd }
        close $fd
        error "Port $port belongs to PID $actual, expected $child"
      }
      catch {close $fd}
    }
    after 100
  }
  if {[file exists $log]} {
    set f [open $log r]
    puts "Redis log:\n[read $f]"
    close $f
  }
  error "redis-server PID $child (conf $conf_path) did not become ready on port $port"
}

# No TCP port or client commands. Inspect only the foreground child's output
# and exit status, distinguishing module rejection from an unrelated failure.
proc module_load_should_fail {name args} {
  global module_path test_dir
  set sock [file join $test_dir bad-config.sock]
  set pipe [open [list | redis-server --port 0 --unixsocket $sock --daemonize no \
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
