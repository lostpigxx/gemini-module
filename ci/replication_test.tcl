# No database required. Exercise incomplete frames on real loopback sockets.
source [file join [file dirname [info script]] replication.tcl]

proc AcceptPeer {fd host port} {
  fconfigure $fd -translation binary -buffering none
  set ::peer $fd
}

set listener [socket -server AcceptPeer -myaddr 127.0.0.1 0]
set port [lindex [fconfigure $listener -sockname] 2]
foreach fragment [list "" "\$80\r\npartial" ":1\r"] {
  set client [socket 127.0.0.1 $port]
  fconfigure $client -translation binary
  vwait ::peer
  puts -nonewline $peer $fragment
  set command [expr {$fragment eq ":1\r" ? "WAIT 1" : "INFO replication"}]
  if {![catch {SyncCommand $client [expr {[clock milliseconds] + 50}] {*}$command} err] ||
      ![string match "*timeout*" $err]} {
    error "Stalled $command was not bounded: $err"
  }
  if {[lsearch -exact [file channels] $client] >= 0} { error "Timed-out socket still open" }
  close $peer
}
# Tcl integer parsing accepts signs, whitespace, hex and octal. RESP
# bulk lengths for INFO must be unambiguous ASCII decimal.
foreach length {3 +3 { 3} 0x3 03 3_0 -1} {
  set client [socket 127.0.0.1 $port]
  fconfigure $client -translation binary
  vwait ::peer
  puts -nonewline $peer "\$$length\r\nabc\r\n"
  set failed [catch {SyncCommand $client [expr {[clock milliseconds]+1000}] INFO persistence} err]
  if {$length eq "3"} {
    if {$failed || $err ne "abc"} { error "Rejected valid INFO: $err" }
    close $client
  } elseif {!$failed || ![string match "*Invalid INFO length*" $err]} {
    error "Expected an invalid INFO length for '$length', got $err"
  }
  close $peer
}
close $listener

source [file join [file dirname [info script]] restart.tcl]

# Force the Linux loopback race before a server has bound its port. A probe
# must close the self-connected socket without sending INFO to itself.
if {$tcl_platform(os) eq "Linux"} {
  set self [socket -myaddr 127.0.0.1 -myport $port 127.0.0.1 $port]
  fconfigure $self -translation binary -buffering full
  if {[fconfigure $self -sockname] ne [fconfigure $self -peername]} { error "Expected a self-connection" }
  rename redis_connect RealConnect
  proc redis_connect {host port} {
    if {[incr ::attempts] == 1} { return $::self }
    error "No listener"
  }
  set attempts 0
  set failed [catch {WaitForServer $port 42 200} err]
  rename redis_connect {}
  rename RealConnect redis_connect
  if {!$failed || ![string match "*did not finish loading*" $err] ||
      [lsearch -exact [file channels] $self] >= 0} {
    error "Self-connection was not discarded before INFO: $err"
  }
}

# The same bytes from a real listener are still a protocol error.
proc EchoProbe {fd host port} {
  set ::echo_peer $fd
  fconfigure $fd -translation binary -buffering none
  redis_send_raw $fd INFO server persistence
}
set listener [socket -server EchoProbe -myaddr 127.0.0.1 0]
set port [lindex [fconfigure $listener -sockname] 2]
set failed [catch {WaitForServer $port 42 1000} err]
close $listener
close $echo_peer
if {!$failed || ![string match "*Unexpected RESP header*" $err]} {
  error "Expected a protocol error from the listener: $err"
}

# A successful TCP connection is not proof of readiness or process identity.
proc SendStatus {fd host port} {
  fconfigure $fd -translation binary -buffering none
  lappend ::peers $fd
  set data "process_id:42\r\nloading:[expr {[llength $::peers] == 1}]\r\n"
  puts -nonewline $fd "\$[string length $data]\r\n$data\r\n"
}
set listener [socket -server SendStatus -myaddr 127.0.0.1 0]
set port [lindex [fconfigure $listener -sockname] 2]
set verified [WaitForServer $port 42 1000]
if {[llength $peers] != 2} { error "Accepted loading server" }
if {[lindex [fconfigure $verified -peername] 0] ne "127.0.0.1"} { error "Wrong server address" }
close $verified
if {![catch {WaitForServer $port 43 1000} err] || ![string match "*pid 42, expected 43*" $err]} {
  error "Accepted wrong server or lacked diagnostics: $err"
}
foreach fd $peers { close $fd }
close $listener

# A valid reply delivered to the caller after its deadline must still fail.
rename SyncCommand RealSyncCommand
proc SyncCommand {fd deadline args} {
  if {$fd eq "rewrite"} {
    lappend ::rewrites [list $deadline $args]
    if {[lindex $args 0] eq "BGREWRITEAOF"} { return "Background append only file rewriting started" }
    set count 4
    if {[llength $::rewrites] == 3} {
      set count $::new_count
      if {$::late} { after [expr {max(0, $deadline - [clock milliseconds] + 5)}] }
    }
    return "aof_rewrites:$count\r\naof_rewrite_in_progress:0\r\naof_rewrite_scheduled:0\r\naof_last_bgrewrite_status:ok"
  }
  if {[lindex $args 0] eq "WAIT"} { return 1 }
  if {$fd eq "primary"} { return "master_replid:id\r\nmaster_repl_offset:12\r\n" }
  after [expr {max(0, $deadline - [clock milliseconds] + 5)}]
  if {$fd eq "aof"} { return "aof_rewrite_in_progress:0\r\naof_rewrite_scheduled:0\r\naof_last_bgrewrite_status:ok" }
  return "master_link_status:up\r\nmaster_replid:id\r\nslave_repl_offset:12\r\n"
}
foreach {new_count late expected} {4 0 *did*not*advance* 5 1 *timeout* 5 0 ok} {
  set rewrites {}
  set failed [catch {RewriteAof rewrite 50} err]
  set deadline [lindex $rewrites 0 0]
  set info [list $deadline {INFO persistence}]
  if {$rewrites ne [list $info [list $deadline BGREWRITEAOF] $info]} { error "Wrong rewrite sequence: $rewrites" }
  if {$expected eq "ok" ? $failed : (!$failed || ![string match $expected $err])} {
    error "Unexpected rewrite result ($new_count, $late): $err"
  }
}
if {![catch {WaitForAof aof 50} err] || ![string match "*timeout*" $err]} {
  error "Late AOF completion was accepted: $err"
}
if {![catch {AssertReplicaCaughtUp primary replica 50} err] ||
    ![string match "*timeout*master_repl_offset:12*slave_repl_offset:12*" $err]} {
  error "Late catch-up was accepted or lacked diagnostics: $err"
}
