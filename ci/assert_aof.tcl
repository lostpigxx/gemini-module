# Check the active base, not stale files left by an earlier rewrite.
proc ActiveAofBase {dir} {
  set aofdir [file join $dir appendonlydir]
  set manifest [open [file join $aofdir appendonly.aof.manifest] r]
  set contents [read $manifest]
  close $manifest
  if {![regexp -line {^file ([^ ]+\.base\.(?:aof|rdb)) seq [0-9]+ type b} $contents -> name]} {
    error "Missing active base in manifest: $contents"
  }
  set path [file join $aofdir $name]
  if {[file size $path] == 0} { error "Empty AOF base: $path" }
  return $path
}

proc assert_aof_chunks {dir command key minimum} {
  set name [ActiveAofBase $dir]
  if {[file extension $name] ne ".aof"} { error "Expected command-based AOF base: $name" }
  set base [open $name rb]
  set data [read $base]
  close $base
  set prefix "*5\r\n\$[string length $command]\r\n$command\r\n\$[string length $key]\r\n$key\r\n"
  set offset 0
  for {set i 0} {$i < $minimum} {incr i} {
    set pos [string first $prefix $data $offset]
    if {$pos < 0} { error "Expected at least $minimum $command records for $key in $name, found $i" }
    set offset [expr {$pos + [string length $prefix]}]
  }
}

# Enabling AOF starts an implicit rewrite. Wait for both scheduled and running work,
# and check the child exit status before inspecting the active base or restarting.
proc WaitForAof {fd timeout_ms} {
  set start [clock milliseconds]
  while {1} {
    set info [redis_command $fd INFO persistence]
    if {[string first "aof_rewrite_in_progress:0" $info] >= 0 &&
        [string first "aof_rewrite_scheduled:0" $info] >= 0} {
      if {[string first "aof_last_bgrewrite_status:ok" $info] < 0} {
        error "AOF rewrite failed: $info"
      }
      return
    }
    if {[clock milliseconds] - $start >= $timeout_ms} { error "AOF rewrite timeout: $info" }
    after 50
  }
}
