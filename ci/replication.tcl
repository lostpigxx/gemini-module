# Shared by the Queue and RateLimit PSYNC suites. Each suite supplies its RESP client.
source [file join [file dirname [info script]] resp_deadline.tcl]

proc StartReplicaTestNode {bin module port dir options} {
  file mkdir $dir
  # There is exactly one replica. Don't spend the test window batching other replicas.
  set cmd [list $bin --bind 127.0.0.1 --port $port --dir $dir --save "" --enable-debug-command yes \
      --repl-diskless-sync yes --repl-diskless-sync-delay 0 --loadmodule $module --daemonize no]
  set pid [exec {*}$cmd {*}$options >& "$dir/server.log" &]
  lappend ::nodes [list $pid $dir]
  set deadline [expr {[clock milliseconds] + 5000}]
  while {[clock milliseconds] < $deadline} {
    lassign [ConnectForProbe $port] fd
    if {$fd ne ""} {
      set info [SyncCommand $fd $deadline INFO server]
      if {[InfoField $info process_id] ne $pid} {
        close $fd
        error "Port $port belongs to another process (expected pid $pid)"
      }
      return $fd
    }
    after 100
  }
  error "Server pid $pid failed to start on port $port"
}

proc StopReplicaTestNodes {failed} {
  foreach node [lreverse $::nodes] {
    lassign $node pid dir
    catch {exec kill $pid}
    for {set i 0} {$i < 30 && ![catch {exec kill -0 $pid}]} {incr i} { after 50 }
    if {$i == 30} { catch {exec kill -KILL $pid} }
    if {$failed && [file exists "$dir/server.log"]} {
      set log [open "$dir/server.log"]
      puts stderr "=== $dir/server.log ===\n[read $log]"
      close $log
    }
  }
}

proc WaitForFullSync {mfd rfd expected timeout} {
  set start [clock milliseconds]
  set deadline [expr {$start + $timeout}]
  set last ""
  set m "not received"
  set r "not received"
  while {1} {
    if {[catch {
      set m [SyncCommand $mfd $deadline INFO replication]
      set r [SyncCommand $rfd $deadline INFO replication]
      set full [InfoField [SyncCommand $mfd $deadline INFO stats] sync_full]
    } err]} {
      set elapsed [expr {[clock milliseconds] - $start}]
      error "PSYNC #$expected +${elapsed}ms: $err\nprimary: $m\nreplica: $r"
    }
    set online [expr {[string first "state=online" $m] >= 0}]
    set link [InfoField $r master_link_status]
    set loading [InfoField $r master_sync_in_progress]
    set history [InfoField $m master_replid]
    set elapsed [expr {[clock milliseconds] - $start}]
    set state "full=$full online=$online link=$link syncing=$loading bytes=[InfoField $r master_sync_read_bytes]"
    if {$state ne $last} {
      puts "PSYNC +${elapsed}ms $state"
      set last $state
    }
    if {$elapsed >= $timeout} {
      error "PSYNC #$expected timeout after ${elapsed}ms: $state\nprimary: $m\nreplica: $r"
    }
    if {$online && $link eq "up" && $loading eq "0" && $history ne "" &&
        $history eq [InfoField $r master_replid]} {
      if {$full ne $expected} { error "Expected full PSYNC #$expected, got $full\n$m\n$r" }
      return
    }
    after [expr {min(50, $timeout - $elapsed)}]
  }
}

proc AssertReplicaCaughtUp {mfd rfd {timeout 5000}} {
  # WAIT covers this client. Timer jobs and blocked clients can write on other connections.
  set start [clock milliseconds]
  set deadline [expr {$start + $timeout}]
  set primary "not received"
  set replica "not received"
  if {[catch {
    set primary [SyncCommand $mfd $deadline INFO replication]
    set target [InfoField $primary master_repl_offset]
    set history [InfoField $primary master_replid]
    if {$history eq "" || ![string is wideinteger -strict $target]} { error "Missing primary history or offset" }
    if {[SyncCommand $mfd $deadline WAIT 1] != 1} { error "Missing replication ACK for offset $target" }
    while {1} {
      set replica [SyncCommand $rfd $deadline INFO replication]
      set applied [InfoField $replica slave_repl_offset]
      set remaining [expr {$deadline - [clock milliseconds]}]
      if {$remaining <= 0} { error "timeout waiting for offset $target" }
      if {[InfoField $replica master_link_status] eq "up" &&
          [InfoField $replica master_replid] eq $history &&
          [string is wideinteger -strict $applied] && $applied >= $target} { break }
      after [expr {min(10, $remaining)}]
    }
  } err]} {
    set elapsed [expr {[clock milliseconds] - $start}]
    error "Replica catch-up +${elapsed}ms: $err\nprimary: $primary\nreplica: $replica"
  }
  return 1
}
