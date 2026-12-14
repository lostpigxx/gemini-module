# Check the active base, not stale files left by an earlier rewrite.
proc assert_aof_chunks {dir command key minimum} {
  set aofdir [file join $dir appendonlydir]
  set manifest [open [file join $aofdir appendonly.aof.manifest] r]
  set contents [read $manifest]
  close $manifest
  if {![regexp -line {^file ([^ ]+\.base\.aof) seq [0-9]+ type b} $contents -> name]} {
    error "Expected command-based AOF base in manifest: $contents"
  }
  set base [open [file join $aofdir $name] rb]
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
