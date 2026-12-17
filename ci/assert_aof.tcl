source [file join [file dirname [info script]] resp_deadline.tcl]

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
  WaitForAofUntil $fd [expr {[clock milliseconds] + $timeout_ms}]
}

# The counter probe, command and completion poll share one wall-clock budget.
proc RewriteAof {fd timeout_ms} {
  set deadline [expr {[clock milliseconds] + $timeout_ms}]
  set before [InfoField [SyncCommand $fd $deadline INFO persistence] aof_rewrites]
  if {![string is wideinteger -strict $before]} { error "Missing AOF rewrite counter" }
  SyncCommand $fd $deadline BGREWRITEAOF
  WaitForAofUntil $fd $deadline $before
}

proc WaitForAofUntil {fd deadline {before ""}} {
  set info "not received"
  while {1} {
    if {[catch {SyncCommand $fd $deadline INFO persistence} reply]} {
      error "AOF rewrite: $reply, last INFO: $info"
    }
    set info $reply
    set remaining [expr {$deadline - [clock milliseconds]}]
    if {$remaining <= 0} { error "AOF rewrite timeout: $info" }
    if {[InfoField $info aof_rewrite_in_progress] eq "0" && [InfoField $info aof_rewrite_scheduled] eq "0"} {
      if {[InfoField $info aof_last_bgrewrite_status] ne "ok"} {
        error "AOF rewrite failed: $info"
      }
      if {$before ne ""} {
        set count [InfoField $info aof_rewrites]
        if {![string is wideinteger -strict $count] || $count <= $before} {
          error "AOF rewrite count did not advance from $before: $info"
        }
      }
      if {[clock milliseconds] >= $deadline} { error "AOF rewrite timeout: $info" }
      return
    }
    after [expr {min(50, $remaining)}]
  }
}
