source [file join [file dirname [info script]] resp_deadline.tcl]

# Check the active base, not stale files left by an earlier rewrite.
proc AofBasePath {dir} {
  set aofdir [file join $dir appendonlydir]
  set manifest [open [file join $aofdir appendonly.aof.manifest] r]
  set contents [read $manifest]
  close $manifest
  if {![regexp -line {^file ([^ ]+\.base\.(?:aof|rdb)) seq [0-9]+ type b} $contents -> name]} {
    error "Missing active base in manifest: $contents"
  }
  return [file join $aofdir $name]
}

proc ActiveAofBase {dir} {
  set path [AofBasePath $dir]
  if {[file size $path] == 0} { error "Empty AOF base: $path" }
  return $path
}

# Walk real RESP records. Binary payloads can contain fake command headers;
# seek over them instead of buffering a whole multi-MiB base in Tcl.
proc CountAofChunks {base command key argc} {
  set count 0
  set cursor 0
  while {[gets $base header] >= 0} {
    if {![regexp {^\*([1-9][0-9]*)\r$} $header -> n]} { error "Malformed AOF command header" }
    set match [expr {$n == $argc}]
    for {set i 0} {$i < $n} {incr i} {
      if {[gets $base header] < 0 || ![regexp {^\$([0-9]+)\r$} $header -> len]} {
        error "Malformed AOF argument header"
      }
      if {$match && $i < 2} {
        set expected [lindex [list $command $key] $i]
        if {[string length $expected] != $len} {
          set match 0
          seek $base $len current
        } else {
          set match [expr {[read $base $len] eq $expected}]
        }
      } elseif {$match && $argc == 4 && $i == 2} {
        if {$len != [string length $cursor] || [read $base $len] ne $cursor} {
          error "Unexpected $command cursor for $key, expected $cursor"
        }
      } else {
        seek $base $len current
      }
      if {[read $base 2] ne "\r\n"} { error "Truncated AOF argument" }
    }
    if {$match} {
      if {!$len} { error "Empty $command payload for $key" }
      # Bloom uses a metadata record at zero, then one-based byte offsets.
      if {$argc == 4} { set cursor [expr {$count == 0 ? 1 : $cursor + $len}] }
      incr count
    }
  }
  return $count
}

proc assert_aof_chunks {dir command key minimum {argc 5}} {
  set name [ActiveAofBase $dir]
  if {[file extension $name] ne ".aof"} { error "Expected command-based AOF base: $name" }
  set base [open $name rb]
  set failed [catch {CountAofChunks $base $command $key $argc} count opts]
  close $base
  if {$failed} { return -options $opts $count }
  if {$count < $minimum || ($argc == 3 && $count != 1)} {
    error "Expected $minimum $command records (argc=$argc) for $key in $name, found $count"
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
  set status [SyncCommand $fd $deadline BGREWRITEAOF]
  WaitForAofUntil $fd $deadline $before
  return $status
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
