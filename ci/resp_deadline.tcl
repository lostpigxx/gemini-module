# The child may not have bound its port yet. Linux can assign the same
# loopback endpoint to the client and connect it to itself. Discard that
# socket before writing INFO. The caller keeps its original startup deadline.
proc ConnectForProbe {port} {
  set host 127.0.0.1
  if {[catch {redis_connect $host $port} fd]} { return {} }
  set source [fconfigure $fd -sockname]
  if {[lindex $source 0] eq $host && [lindex $source 2] == $port} {
    close $fd
    return {}
  }
  return [list $fd $source]
}

proc redis_send_raw {fd args} {
  set cmd "*[llength $args]\r\n"
  foreach arg $args {
    append cmd "\$[string length $arg]\r\n$arg\r\n"
  }
  puts -nonewline $fd $cmd
  flush $fd
}

proc InfoField {info key} {
  foreach line [split $info "\n"] {
    if {[string first "$key:" $line] == 0} {
      return [string trim [string range $line [expr {[string length $key] + 1}] end]]
    }
  }
  return ""
}

# Only accept the expected RESP2 type, with one deadline for the entire reply.
proc ReadSyncReply {fd deadline command} {
  set reply ""
  while {1} {
    set remaining [expr {$deadline - [clock milliseconds]}]
    if {$remaining <= 0} { error "timeout waiting for reply" }
    set timer [after $remaining [list set ::syncReadable($fd) 0]]
    fileevent $fd readable [list set ::syncReadable($fd) 1]
    vwait ::syncReadable($fd)
    fileevent $fd readable {}
    after cancel $timer
    set ready $::syncReadable($fd)
    unset ::syncReadable($fd)
    if {!$ready} { error "timeout waiting for reply" }
    append reply [read $fd]
    if {[eof $fd]} {
      if {$command eq "SHUTDOWN" && $reply eq ""} { return }
      error "EOF reading $fd"
    }
    set end [string first "\r\n" $reply]
    if {$end < 0} { continue }
    set data [string range $reply 1 [expr {$end - 1}]]
    switch -- [string index $reply 0] {
      - { error $data }
      + {
        if {$command ne "BGREWRITEAOF" || $data eq "" || [string length $reply] != $end + 2} {
          error "Unexpected status for $command: $data"
        }
        return $data
      }
      : {
        if {$command ne "WAIT" || ![string is integer -strict $data] || [string length $reply] != $end + 2} {
          error "Invalid WAIT response: $data"
        }
        return $data
      }
      $ {
        if {$command ne "INFO"} { error "Unexpected bulk reply for $command" }
        if {![regexp {^(0|[1-9][0-9]*)$} $data]} { error "Invalid INFO length: $data" }
        if {[string length $reply] < $end + 4 + $data} { continue }
        if {[string length $reply] != $end + 4 + $data || [string range $reply end-1 end] ne "\r\n"} {
          error "Invalid INFO response"
        }
        return [string range $reply [expr {$end + 2}] end-2]
      }
      default {
        binary scan [string range $reply 0 63] H* prefix
        error "Unexpected RESP header (first bytes in hex): $prefix"
      }
    }
  }
}

proc SyncCommand {fd deadline args} {
  set remaining [expr {$deadline - [clock milliseconds]}]
  if {$remaining <= 0} { error "timeout before $args" }
  if {[lindex $args 0] eq "WAIT"} { lappend args $remaining }
  fconfigure $fd -blocking 0
  if {[catch {
    redis_send_raw $fd {*}$args
    set reply [ReadSyncReply $fd $deadline [lindex $args 0]]
    if {[clock milliseconds] >= $deadline} { error "timeout after $args" }
  } err]} {
    # A late reply must never be consumed by the next command on this socket.
    catch {close $fd}
    error "$args: $err"
  }
  fconfigure $fd -blocking 1
  return $reply
}
