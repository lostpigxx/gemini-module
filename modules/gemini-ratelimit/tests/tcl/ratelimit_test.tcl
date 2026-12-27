#!/usr/bin/env tclsh
#
# TCL integration tests for the gemini_ratelimit module (Redis 7 & Valkey 9).
# Usage: tclsh ratelimit_test.tcl [path/to/gemini_ratelimit.so]

package require Tcl 8.5

proc redis_connect {host port} {
  set fd [socket $host $port]
  fconfigure $fd -translation binary -buffering full
  return $fd
}

proc redis_read_reply_typed {fd} {
  gets $fd line
  set type [string index $line 0]
  set data [string trimright [string range $line 1 end] "\r"]

  switch $type {
    "+" { return [list "+" $data] }
    "-" { error $data }
    ":" { return [list ":" $data] }
    "#" { return [list "#" $data] }
    "," { return [list "," $data] }
    "_" { return [list "_" "(nil)"] }
    "$" {
      set len $data
      if {$len == -1} { return [list "$" "(nil)"] }
      set payload [read $fd [expr {$len + 2}]]
      return [list "$" [string range $payload 0 end-2]]
    }
    "*" {
      set count $data
      if {$count == -1} { return [list "*" "(nil)"] }
      set result {}
      for {set i 0} {$i < $count} {incr i} {
        lappend result [lindex [redis_read_reply_typed $fd] 1]
      }
      return [list "*" $result]
    }
    "%" {
      set count [expr {$data * 2}]
      set result {}
      for {set i 0} {$i < $count} {incr i} {
        lappend result [lindex [redis_read_reply_typed $fd] 1]
      }
      return [list "%" $result]
    }
    default {
      error "Unknown reply type: $type ($line)"
    }
  }
}

proc redis_command {fd args} {
  set cmd "*[llength $args]\r\n"
  foreach arg $args {
    append cmd "\$[string length $arg]\r\n$arg\r\n"
  }
  puts -nonewline $fd $cmd
  flush $fd
  return [lindex [redis_read_reply_typed $fd] 1]
}

proc kv_get {flat key} {
  for {set i 0} {$i < [llength $flat]} {incr i 2} {
    if {[lindex $flat $i] eq $key} {
      return [lindex $flat [expr {$i + 1}]]
    }
  }
  error "Key '$key' not found in: $flat"
}

# Preserve the sub-tick credit between the two period changes in PR #114.
proc create_period_credit {fd key} {
  redis_command $fd RL.THROTTLE $key 1 86400000 2 COST 2 NOW 0
  redis_command $fd RL.RULE.SET $key b TOKEN_BUCKET CAPACITY 2 REFILL 1 PERIOD 86400000 NOW 0
  redis_command $fd RL.ACQUIRE $key NOW 0 COST b 2
  redis_command $fd RL.THROTTLE $key 1 1 2 COST 0 NOW 80000
  redis_command $fd RL.RULE.SET $key b TOKEN_BUCKET CAPACITY 2 REFILL 1 PERIOD 1 NOW 80000
  return [redis_command $fd DEBUG DIGEST-VALUE $key]
}

proc check_period_credit {fd key digest source} {
  assert_eq [redis_command $fd DEBUG DIGEST-VALUE $key] $digest "$source preserves period credit"
  redis_command $fd COPY $key rl:period_probe
  redis_command $fd RL.THROTTLE rl:period_probe 1 86400000 2 COST 0 NOW 80001
  redis_command $fd RL.RULE.SET rl:period_probe b TOKEN_BUCKET CAPACITY 2 REFILL 1 PERIOD 86400000 NOW 80001
  set early [redis_command $fd RL.PEEK rl:period_probe NOW 86400000 COST default 2 b 2]
  foreach name {default b} {
    assert_eq [dict get $early rules $name retry_after_ms] 1 "$source $name needs exactly one more millisecond"
  }
  set g [redis_command $fd RL.THROTTLE rl:period_probe 1 86400000 2 COST 2 NOW 86400001]
  set b [redis_command $fd RL.ACQUIRE rl:period_probe NOW 86400001 COST b 2]
  assert_eq [lindex $g 0] 1 "$source GCRA admits exactly on time"
  assert_eq [dict get $b allowed] 1 "$source token bucket admits exactly on time"
  redis_command $fd DEL rl:period_probe
}

# Read the actual binary snapshots written by this build, including embedded NULs.
proc limiter_payload {dir key} {
  set path [ActiveAofBase $dir]
  set base [open $path rb]
  set payload ""
  while {[tell $base] < [file size $path]} {
    set cmd [lindex [redis_read_reply_typed $base] 1]
    if {[lindex $cmd 0] eq "RL.LOADCHUNK" && [lindex $cmd 1] eq $key} {
      append payload [lindex $cmd 4]
    }
  }
  close $base
  return $payload
}

proc check_chunk_import {fd port payload digest} {
  set metric GeminiRateLimit_loadchunks_executed
  set before [InfoField [redis_command $fd INFO GeminiRateLimit] $metric]
  set key rl:import
  redis_command $fd RL.CREATE $key TTL 60000 RULE g GCRA LIMIT 2 PERIOD 1000
  set original [redis_command $fd DEBUG DIGEST-VALUE $key]
  set expires [redis_command $fd PEXPIRETIME $key]
  set watch [redis_connect 127.0.0.1 $port]
  redis_command $watch WATCH $key

  # Decode and policy checks precede destination type checks.
  redis_command $fd SET rl:other text
  assert_err {redis_command $fd RL.LOADCHUNK rl:other 0 1 bad} "*corrupt*" "malformed before WRONGTYPE"
  assert_err {redis_command $fd RL.LOADCHUNK rl:other 0 1 $payload} "WRONGTYPE*" "valid import rejects other types"
  assert_eq [redis_command $fd GET rl:other] text "wrong type preserved"

  set config GeminiRateLimit.max-leases-per-key
  set saved [lindex [redis_command $fd CONFIG GET $config] 1]
  redis_command $fd CONFIG SET $config 1
  assert_err {redis_command $fd RL.LOADCHUNK $key 0 1 $payload} "RLMAXLEASES*" "direct import obeys client policy"
  redis_command $fd CONFIG SET $config $saved

  # Malformed indices fail before staging. A rejected final decode consumes the stage.
  set head [string range $payload 0 2]
  set tail [string range $payload 3 end]
  assert_eq [redis_command $fd RL.LOADCHUNK $key 0 2 $head] OK "partial header accepted"
  assert_err {redis_command $fd RL.LOADCHUNK $key 2 2 $tail} "*invalid*index*" "invalid index leaves stage intact"
  assert_err {redis_command $fd RL.LOADCHUNK $key 1 2 "$tail!"} "*corrupt*" "trailing byte rejects complete import"
  assert_err {redis_command $fd RL.LOADCHUNK $key 1 2 $tail} "*out-of-order*" "failed stage was released"
  assert_eq [redis_command $fd RL.LOADCHUNK $key 0 2 $head] OK "retry from start"
  assert_eq [redis_command $fd DEBUG DIGEST-VALUE $key] $original "failed and partial imports preserve old state"
  assert_eq [redis_command $fd PEXPIRETIME $key] $expires "old expiry survives until installation"
  redis_command $watch MULTI
  redis_command $watch PING
  assert_eq [redis_command $watch EXEC] PONG "partial or failed loads do not signal a write"

  redis_command $watch WATCH $key
  assert_eq [redis_command $fd RL.LOADCHUNK $key 1 2 $tail] OK "complete import accepts a client chunk over 64 KiB"
  redis_command $watch MULTI
  redis_command $watch PING
  assert_eq [redis_command $watch EXEC] "(nil)" "installation signals a write"
  close $watch
  assert_eq [redis_command $fd DEBUG DIGEST-VALUE $key] $digest "replacement preserves large limiter"
  assert_eq [redis_command $fd PTTL $key] -1 "replacement removes prior expiry"
  set after [InfoField [redis_command $fd INFO GeminiRateLimit] $metric]
  assert_eq [expr {$after - $before}] 7 "count accepted chunks even on decode or type errors"
}

proc find_free_port {} {
  set s [socket -server {} 0]
  set port [lindex [fconfigure $s -sockname] 2]
  close $s
  return $port
}

proc find_redis_bin {} {
  foreach env_key {VALKEY_SERVER_BIN REDIS_SERVER_BIN REDIS_SERVER} {
    if {[info exists ::env($env_key)] && $::env($env_key) ne ""} {
      return $::env($env_key)
    }
  }
  if {![catch {exec which valkey-server} path]} {
    return $path
  }
  error "valkey-server not found in PATH"
}

set passed 0
set failed 0

proc assert_eq {actual expected msg} {
  global passed failed
  if {$actual eq $expected} {
    incr passed
  } else {
    incr failed
    puts "FAIL: $msg (expected '$expected', got '$actual')"
  }
}

proc assert_err {script pattern msg} {
  global passed failed
  if {[catch {uplevel 1 $script} err]} {
    if {[string match $pattern $err]} {
      incr passed
    } else {
      incr failed
      puts "FAIL: $msg (expected error matching '$pattern', got '$err')"
    }
  } else {
    incr failed
    puts "FAIL: $msg (expected error matching '$pattern', succeeded with '$err')"
  }
}

proc start_server {bin mod_path port dir extra_args} {
  set cmd [list $bin --port $port --dir $dir --save "" --enable-debug-command yes --loadmodule $mod_path --daemonize no]
  foreach a $extra_args { lappend cmd $a }
  set pid [exec {*}$cmd >& "$dir/server.log" &]
  for {set i 0} {$i < 50} {incr i} {
    if {![catch {set fd [redis_connect 127.0.0.1 $port]}]} {
      if {![catch {redis_command $fd PING}]} {
        close $fd
        return $pid
      }
      close $fd
    }
    after 100
  }
  error "Server failed to start on port $port"
}

proc stop_server {pid port} {
  catch {
    set fd [redis_connect 127.0.0.1 $port]
    redis_command $fd SHUTDOWN NOSAVE
    close $fd
  }
  after 200
  catch {exec kill $pid}
}

set mod_path [expr {$argc > 0 ? [lindex $argv 0] : "./build/gemini_ratelimit.so"}]
set mod_path [file normalize $mod_path]
set server_bin [find_redis_bin]
set port [find_free_port]
set tmpdir "/tmp/gemini_rl_test_[pid]"
file mkdir $tmpdir

set pid [start_server $server_bin $mod_path $port $tmpdir {}]

if {[catch {
  set fd [redis_connect 127.0.0.1 $port]

  assert_err {redis_command $fd RL.CREATE rl:bad TTL 9223372036854775807 RULE x GCRA LIMIT 1 PERIOD 1000} \
    "*invalid TTL*" "absolute expiry overflow rejected"
  assert_eq [redis_command $fd EXISTS rl:bad] 0 "invalid TTL leaves no key"
  redis_command $fd RL.CREATE rl:long TTL 60000 RULE x GCRA LIMIT 1 PERIOD 1000
  set ttl [redis_command $fd PTTL rl:long]
  assert_eq [expr {$ttl > 0 && $ttl <= 60000}] 1 "valid TTL installed"
  redis_command $fd DEL rl:long

  # Both commands accept repeated options. Resolve defaults only after the last value.
  set ttl_config GeminiRateLimit.default-lease-ttl-ms
  set original_ttl [lindex [redis_command $fd CONFIG GET $ttl_config] 1]
  redis_command $fd CONFIG SET $ttl_config 4321
  set specs {
    {g gcra limit 1 period 50 LIMIT 7}
    {b TOKEN_BUCKET max_debt 3 CAPACITY 9 REFILL 2 PERIOD 80 MAX_DEBT 5}
    {s SLIDING_WINDOW period 60 limit 8}
    {c concurrency LIMIT 2}
    {e CONCURRENCY DEFAULT_TTL 500 LIMIT 1 default_ttl 987}
  }
  set create_args {}
  foreach spec $specs {
    lappend create_args RULE {*}$spec
    redis_command $fd RL.RULE.SET rl:spec_set {*}$spec NOW 100
  }
  redis_command $fd RL.CREATE rl:spec_create TTL 60000 {*}$create_args
  redis_command $fd CONFIG SET $ttl_config $original_ttl
  foreach key {rl:spec_create rl:spec_set} {
    set rules [dict get [redis_command $fd RL.INFO $key NOW 100] rules]
    foreach {name field expected} {
      g limit 7 g burst 7 g period_ms 50 b limit 9 b refill_rate 2 b period_ms 80 b max_debt 5
      s limit 8 s period_ms 60 c default_ttl_ms 4321 e default_ttl_ms 987
    } {
      assert_eq [dict get $rules $name $field] $expected "$key $name $field"
    }
  }

  # A malformed later spec cannot install earlier rules or modify an existing limiter.
  set before [redis_command $fd DEBUG DIGEST-VALUE rl:spec_set]
  foreach {spec error} {
    {g GCRA LIMIT 1}                       {ERR GCRA requires LIMIT and PERIOD}
    {g GCRA PERIOD 3 LIMIT}                {ERR invalid GCRA LIMIT}
    {g GCRA PERIOD 3 LIMIT RULE}           {ERR invalid GCRA LIMIT}
    {g GCRA LIMIT 0 PERIOD 1}              {ERR invalid ratelimit argument}
    {g GCRA LIMIT 1 PERIOD 1 BURST 0}      {ERR invalid ratelimit argument}
    {b TOKEN_BUCKET CAPACITY 3 PERIOD 2}   {ERR TOKEN_BUCKET requires CAPACITY, REFILL, and PERIOD}
    {b TOKEN_BUCKET CAPACITY 0 MAX_DEBT}   {ERR invalid TOKEN_BUCKET MAX_DEBT}
    {b TOKEN_BUCKET LIMIT 3}               {ERR unknown TOKEN_BUCKET option}
    {s SLIDING_WINDOW LIMIT 3 PERIOD}      {ERR invalid SLIDING_WINDOW PERIOD}
    {s SLIDING_WINDOW LIMIT 3 BURST 1}     {ERR unknown SLIDING_WINDOW option}
    {c CONCURRENCY DEFAULT_TTL 1}          {ERR CONCURRENCY requires LIMIT}
    {c CONCURRENCY LIMIT 1 DEFAULT_TTL}    {ERR invalid CONCURRENCY DEFAULT_TTL}
    {c CONCURRENCY LIMIT 1 PERIOD 1}       {ERR unknown CONCURRENCY option}
  } {
    assert_err [list redis_command $fd RL.CREATE rl:spec_bad RULE ok CONCURRENCY LIMIT 1 RULE {*}$spec] \
      $error "CREATE rejects $spec"
    assert_err [list redis_command $fd RL.RULE.SET rl:spec_set {*}$spec] $error "RULE.SET rejects $spec"
  }
  assert_err {redis_command $fd RL.CREATE rl:spec_bad RULE good CONCURRENCY LIMIT 1 RULE} \
    "ERR incomplete RULE specification" "CREATE requires another full rule"
  assert_err {redis_command $fd RL.RULE.SET rl:spec_set g GCRA LIMIT 1 PERIOD 2 RULE} \
    "ERR trailing arguments" "RULE.SET accepts a single rule"
  assert_eq [redis_command $fd EXISTS rl:spec_bad] 0 "failed CREATE leaves no partial limiter"
  assert_eq [redis_command $fd DEBUG DIGEST-VALUE rl:spec_set] $before "failed RULE.SET preserves state"
  redis_command $fd DEL rl:spec_create rl:spec_set

  # NOW ends a list only at a rule boundary. COST inside the list is a name.
  redis_command $fd RL.CREATE rl:costs RULE b TOKEN_BUCKET CAPACITY 10 REFILL 1 PERIOD 1000 \
    RULE g GCRA LIMIT 5 PERIOD 1000 RULE c CONCURRENCY LIMIT 1
  set before [redis_command $fd DEBUG DIGEST-VALUE rl:costs]
  foreach command {RL.ACQUIRE RL.PEEK} {
    foreach {args expected} {
      {COST b}                         {ERR COST expects <rule> <cost> pairs}
      {COST b NOW 1}                   {ERR invalid COST value}
      {COST b -1 NOW bad}              {ERR invalid COST value}
      {COST b 9223372036854775808}     {ERR invalid COST value}
      {COST b 1 NOW bad}               {ERR invalid NOW timestamp}
      {COST NOW}                       {ERR invalid NOW timestamp}
      {COST b 1 NOW 0 g 1}             {ERR syntax error}
      {COST b 1 COST}                  {ERR COST expects <rule> <cost> pairs}
      {COST b 1 COST 2}                {RLRULENOTFOUND rule not found}
      {COST b 2 NOW 1 COST b 0}        {ERR duplicate ratelimit rule name}
    } {
      assert_err [list redis_command $fd $command rl:costs NOW 0 {*}$args] $expected "$command $args"
    }
  }
  # LEASE is a separator only for ACQUIRE. In PEEK a name is looked up after parsing its cost.
  foreach {args expected} {
    {LEASE id COST b 1}                {ERR syntax error}
    {COST b 1 LEASE}                   {ERR COST expects <rule> <cost> pairs}
    {COST b 1 LEASE id}                {ERR invalid COST value}
    {COST b 1 lease 3}                 {RLRULENOTFOUND rule not found}
  } {
    assert_err [list redis_command $fd RL.PEEK rl:costs {*}$args] $expected "PEEK $args"
  }
  foreach {args expected} {
    {COST NOW 1}                       {ERR COST <rule> <cost> is required}
    {COST lease 3}                     {ERR COST <rule> <cost> is required}
    {COST b 1 LEASE}                   {ERR invalid or duplicate LEASE id}
    {COST b 1 LEASE id TTL}            {ERR invalid LEASE TTL}
    {LEASE id TTL 0 COST b 1}          {ERR invalid LEASE TTL}
    {LEASE id NOW 0 TTL 1 COST b 1}    {ERR syntax error}
    {COST b 1 LEASE id LEASE other}    {ERR invalid or duplicate LEASE id}
  } {
    assert_err [list redis_command $fd RL.ACQUIRE rl:costs {*}$args] $expected "ACQUIRE $args"
  }
  set all [redis_command $fd RL.PEEK rl:costs COST NOW 0]
  assert_eq [dict size [dict get $all rules]] 3 "empty PEEK costs default to all rules"
  set args {COST b 2 now 90 COST g 1 c 0 NOW 0}
  set peek [redis_command $fd RL.PEEK rl:costs {*}$args]
  assert_eq [redis_command $fd DEBUG DIGEST-VALUE rl:costs] $before "errors and PEEK leave state unchanged"
  assert_eq [redis_command $fd RL.ACQUIRE rl:costs {*}$args] $peek "same prediction and committed balances"
  set leased [redis_command $fd RL.ACQUIRE rl:costs COST c 1 lease "x\x00y" ttl 17 NOW 90 now 0 COST b 1]
  assert_eq [dict get $leased lease_id] "x\x00y" "binary lease after COST"
  foreach {time allowed} {16 0 17 1} {
    assert_eq [dict get [redis_command $fd RL.PEEK rl:costs COST c 1 NOW $time] allowed] $allowed "expiry at $time"
  }
  redis_command $fd DEL rl:costs

  # Issue #105. Validate metadata and queue-time arity checks for all commands.
  foreach {name arity} {
    CREATE -7 RULE.SET -6 RULE.DEL 3 RESET -2 ACQUIRE -5 SETTLE -3
    RELEASE -3 RENEW -5 THROTTLE -5 PEEK -2 INFO -2 LOADCHUNK 5
  } {
    set cmd RL.$name
    set spec [lindex [redis_command $fd COMMAND INFO $cmd] 0]
    assert_eq [lindex $spec 1] $arity "$cmd arity"
    assert_eq [lrange $spec 3 5] {1 1 1} "$cmd key positions"
    set expected [expr {$name in {PEEK INFO} ? "RO access" : "RW update"}]
    assert_eq [lsort [kv_get [lindex $spec 8 0] flags]] [lsort $expected] "$cmd key flags"
    assert_eq [lsearch -exact [lindex $spec 2] fast] -1 "$cmd avoids fast for unbounded work"
    redis_command $fd MULTI
    redis_command $fd SET rl:marker changed
    set short {}
    if {abs($arity) > 2} { set short [lrepeat [expr {abs($arity) - 2}] arg] }
    assert_err {redis_command $fd $cmd {*}$short} "*wrong number*" "$cmd rejects short call before EXEC"
    assert_err {redis_command $fd EXEC} "*EXECABORT*" "$cmd aborts transaction on arity error"
    assert_eq [redis_command $fd EXISTS rl:marker] 0 "$cmd aborted transaction keeps marker absent"
  }
  set log [open "$tmpdir/server.log" r]
  assert_eq [string match "*mutually exclusive*" [read $log]] 0 "command registration has no key flag conflicts"
  close $log

  redis_command $fd RL.CREATE rl:guard RULE c CONCURRENCY LIMIT 1 RULE b TOKEN_BUCKET CAPACITY 10 REFILL 1 PERIOD 1000
  redis_command $fd RL.ACQUIRE rl:guard LEASE x TTL 500 NOW 0 COST c 1 b 8
  set before [redis_command $fd DEBUG DIGEST-VALUE rl:guard]
  set watch [redis_connect 127.0.0.1 $port]
  redis_command $watch WATCH rl:guard
  foreach {call pattern} {
    {RL.RESET rl:guard RULE {} NOW 0} "*ERR*"
    {RL.RESET rl:guard RULE b RULE c} "*ERR*"
    {RL.RESET rl:guard NOW 1 NOW 2} "*ERR*"
    {RL.RESET rl:guard RULE missing} "RLRULENOTFOUND*"
    {RL.ACQUIRE rl:guard LEASE {} TTL 10 NOW 0 COST b 1} "*ERR*"
    {RL.ACQUIRE rl:guard LEASE x LEASE y NOW 0 COST b 1} "*ERR*"
    {RL.ACQUIRE rl:guard LEASE x TTL 10 NOW 0 COST b 1} "RLDUPLEASE*"
    {RL.SETTLE rl:guard x NOW 0 ACTUAL} "*ERR*"
    {RL.SETTLE rl:guard x ADJUST NOW 0} "*ERR*"
    {RL.RENEW rl:guard missing TTL 10 NOW 0} "*ERR*"
    {RL.RENEW rl:guard x TTL 9223372036854775807 NOW 1} "RLOVERFLOW*"
    {RL.RULE.SET rl:guard b TOKEN_BUCKET CAPACITY 10 REFILL 3 PERIOD 1000 NOW 0} "RLCONFLICT*"
  } {
    assert_err {redis_command $fd {*}$call} $pattern "reject $call"
    assert_eq [redis_command $fd DEBUG DIGEST-VALUE rl:guard] $before "atomic failure of $call"
  }
  set rejected [redis_command $fd RL.ACQUIRE rl:guard LEASE y NOW 0 COST c 1 b 2]
  set current [redis_command $fd RL.INFO rl:guard NOW 0]
  assert_eq [kv_get $rejected allowed] 0 "composite rejection"
  foreach name {b c} {
    foreach field {remaining reset_after_ms} {
      assert_eq [dict get $rejected rules $name $field] [dict get $current rules $name $field] "rejected $name $field"
    }
  }
  assert_eq [kv_get $rejected reset_after_ms] 8000 "no hypothetical balance in reset delay"
  redis_command $fd RL.PEEK rl:guard NOW 0 COST c 1
  redis_command $fd RL.RULE.SET rl:guard c CONCURRENCY LIMIT 1 NOW 0
  redis_command $fd RL.RULE.DEL rl:guard missing
  redis_command $fd RL.RENEW rl:guard x TTL 500 NOW 0
  redis_command $fd RL.RELEASE rl:guard missing NOW 0
  redis_command $fd RL.SETTLE rl:guard missing NOW 0
  redis_command $watch MULTI
  redis_command $watch PING
  assert_eq [redis_command $watch EXEC] PONG "WATCH survives no-op, rejected and failed writes"
  set settled [redis_command $fd RL.SETTLE rl:guard x NOW 0 ACTUAL b 2]
  assert_eq [dict get $settled adjustments b delta] -6 "well-formed settlement still refunds"
  foreach call {
    {RL.ACQUIRE rl:guard LEASE first TTL 10 NOW 0 COST b 1 c 1}
    {RL.RELEASE rl:guard missing NOW 10}
    {RL.ACQUIRE rl:guard LEASE second TTL 10 NOW 10 COST b 1 c 1}
    {RL.RESET rl:guard RULE c NOW 10}
    {RL.SETTLE rl:guard second NOW 10}
    {RL.RESET rl:guard NOW 10}
  } {
    redis_command $watch WATCH rl:guard
    redis_command $fd {*}$call
    redis_command $watch MULTI
    redis_command $watch PING
    assert_eq [redis_command $watch EXEC] "(nil)" "WATCH detects mutation by $call"
  }

  # RULE.SET and THROTTLE may both create a key. Only an admitted write may publish it.
  redis_command $fd SET rl:foreign marker
  foreach {call pattern} {
    {RL.RULE.SET rl:foreign g GCRA LIMIT 1 PERIOD 1000} "WRONGTYPE*"
    {RL.THROTTLE rl:foreign 1 1000 1} "WRONGTYPE*"
    {RL.RULE.SET rl:foreign g GCRA LIMIT 1 PERIOD 1000 NOW bad} "ERR invalid NOW timestamp"
    {RL.THROTTLE rl:foreign 1 1000 1 COST -1} "ERR invalid COST"
  } {
    assert_err {redis_command $fd {*}$call} $pattern "validation order for $call"
  }
  assert_eq [redis_command $fd GET rl:foreign] marker "wrong type remains untouched"

  # An empty limiter remains a live key after deleting its last rule.
  redis_command $fd RL.CREATE rl:empty TTL 60000 RULE g GCRA LIMIT 1 PERIOD 1000
  redis_command $fd RL.RULE.DEL rl:empty g
  set expires [redis_command $fd PEXPIRETIME rl:empty]
  assert_eq [expr {$expires > 0}] 1 "empty limiter retains its expiration"
  redis_command $watch WATCH rl:empty rl:absent
  foreach key {rl:empty rl:absent} {
    set before [redis_command $fd DEBUG DIGEST-VALUE $key]
    set denied [redis_command $fd RL.THROTTLE $key 1 1000 1 COST 2 NOW 0]
    assert_eq [lindex $denied 0] 0 "reject first throttle on $key"
    assert_eq [redis_command $fd DEBUG DIGEST-VALUE $key] $before "reject preserves $key"
  }
  redis_command $watch MULTI
  redis_command $watch PING
  assert_eq [redis_command $watch EXEC] PONG "rejections preserve both watches"

  foreach {call result} {
    {RL.THROTTLE rl:absent 1 1000 1 COST 0 NOW 0} "(nil)"
    {RL.THROTTLE rl:empty 1 1000 1 COST 0 NOW 0} "(nil)"
    {RL.THROTTLE rl:empty 1 1000 1 COST 0 NOW 0} PONG
    {RL.RULE.SET rl:empty default GCRA LIMIT 1 PERIOD 1000 NOW 0} PONG
    {RL.RULE.SET rl:empty default GCRA LIMIT 2 PERIOD 1000 NOW 0} "(nil)"
    {RL.THROTTLE rl:empty 1 1000 1 COST 2 NOW 0} PONG
  } {
    redis_command $watch WATCH rl:empty rl:absent
    redis_command $fd {*}$call
    redis_command $watch MULTI
    redis_command $watch PING
    assert_eq [redis_command $watch EXEC] $result "WATCH after $call"
    assert_eq [redis_command $fd PEXPIRETIME rl:empty] $expires "preserve TTL after $call"
  }
  redis_command $fd DEL rl:empty rl:foreign rl:absent
  close $watch
  set info [redis_command $fd RL.INFO rl:guard NOW 10]
  assert_eq [dict get $info rules b remaining] 10 "full reset restores balance"
  assert_eq [dict get $info active_leases] 0 "full reset removes leases"
  assert_err {redis_command $fd RL.THROTTLE rl:huge 1 1000000000000 10000 COST 10000 NOW 0} "RLOVERFLOW*" \
    "unrepresentable GCRA charge rejected"
  assert_eq [redis_command $fd EXISTS rl:huge] 0 "failed GCRA charge creates no key"
  assert_err {redis_command $fd RL.LOADCHUNK rl:chunk 0 4097 part} "*invalid*" "interactive chunk limit"

  # Persist a fractional balance and a protected reservation through both reload paths.
  redis_command $fd RL.CREATE rl:carry RULE b TOKEN_BUCKET CAPACITY 3 REFILL 1 PERIOD 60000 \
      RULE w SLIDING_WINDOW LIMIT 10 PERIOD 1000
  redis_command $fd RL.ACQUIRE rl:carry NOW 0 COST b 1
  redis_command $fd RL.ACQUIRE rl:carry LEASE old TTL 100000 NOW 1500 COST w 10
  redis_command $fd RL.ACQUIRE rl:carry NOW 20000 COST b 1
  set carry_digest [redis_command $fd DEBUG DIGEST-VALUE rl:carry]

  # 1. RL.CREATE with all 4 rule types
  set ok [redis_command $fd RL.CREATE rl:acme \
    RULE rpm GCRA LIMIT 60 PERIOD 60000 BURST 5 \
    RULE tpm TOKEN_BUCKET CAPACITY 10000 REFILL 10000 PERIOD 60000 MAX_DEBT 3000 \
    RULE rpd SLIDING_WINDOW LIMIT 100 PERIOD 86400000 \
    RULE conc CONCURRENCY LIMIT 2 DEFAULT_TTL 10000]
  assert_eq $ok "OK" "RL.CREATE succeeds"

  assert_err {redis_command $fd RL.CREATE rl:acme RULE x GCRA LIMIT 1 PERIOD 1000} "*already exists*" \
    "RL.CREATE rejects duplicate key"

  # 2. Composite RL.ACQUIRE (RPM + TPM + RPD + Concurrency)
  set r1 [redis_command $fd RL.ACQUIRE rl:acme LEASE req1 TTL 5000 NOW 10000 COST rpm 1 tpm 4000 rpd 1 conc 1]
  assert_eq [kv_get $r1 allowed] 1 "Composite ACQUIRE #1 allowed"
  assert_eq [kv_get $r1 lease_id] "req1" "Composite ACQUIRE #1 returns lease_id"

  set r2 [redis_command $fd RL.ACQUIRE rl:acme LEASE req2 TTL 8000 NOW 10000 COST rpm 1 tpm 4000 rpd 1 conc 1]
  assert_eq [kv_get $r2 allowed] 1 "Composite ACQUIRE #2 allowed"

  # 3. All-or-nothing rollback when conc hits limit
  set r3 [redis_command $fd RL.ACQUIRE rl:acme LEASE req3 TTL 5000 NOW 10000 COST rpm 1 tpm 1000 rpd 1 conc 1]
  assert_eq [kv_get $r3 allowed] 0 "Composite ACQUIRE #3 rejected on concurrency"
  assert_eq [kv_get $r3 blocking_rule] "conc" "Blocking rule is conc"
  assert_eq [kv_get $r3 retry_after_ms] 5000 "retry_after_ms matches earliest lease expiry"

  # Verify RPM/TPM were NOT deducted by rejected req3 via RL.PEEK
  set pk [redis_command $fd RL.PEEK rl:acme NOW 10000]
  set pk_rules [kv_get $pk rules]
  assert_eq [kv_get [kv_get $pk_rules rpm] remaining] 3 "RPM not deducted on rollback"
  assert_eq [kv_get [kv_get $pk_rules tpm] remaining] 2000 "TPM not deducted on rollback"

  # 4. RL.SETTLE ACTUAL (refund unused tokens + release concurrency slot)
  set st1 [redis_command $fd RL.SETTLE rl:acme req1 NOW 10000 ACTUAL tpm 1500]
  assert_eq [kv_get $st1 settled] 1 "RL.SETTLE req1 succeeds"
  assert_eq [kv_get $st1 status] "settled" "RL.SETTLE status is settled"
  set adj1 [kv_get [kv_get $st1 adjustments] tpm]
  assert_eq [kv_get $adj1 delta] -2500 "RL.SETTLE refunded 2500 tokens"
  assert_eq [kv_get $adj1 remaining] 4500 "TPM remaining updated to 4500"

  # Idempotent second settle
  set st1_dup [redis_command $fd RL.SETTLE rl:acme req1 NOW 10000 ACTUAL tpm 1500]
  assert_eq [kv_get $st1_dup settled] 0 "Duplicate RL.SETTLE is idempotent no-op"
  assert_eq [kv_get $st1_dup status] "not_found" "Duplicate RL.SETTLE returns not_found"

  # 5. RL.SETTLE ADJUST with overage into debt
  set st2 [redis_command $fd RL.SETTLE rl:acme req2 NOW 10000 ADJUST tpm 6000]
  assert_eq [kv_get $st2 settled] 1 "RL.SETTLE ADJUST req2 succeeds"
  set adj2 [kv_get [kv_get $st2 adjustments] tpm]
  assert_eq [kv_get $adj2 debt] 1500 "RL.SETTLE directly reports TPM debt as 1500"
  set info [redis_command $fd RL.INFO rl:acme NOW 10000]
  assert_eq [kv_get $info active_leases] 0 "All leases released"
  assert_eq [kv_get [kv_get [kv_get $info rules] tpm] debt] 1500 "TPM debt recorded as 1500"

  # 6. RL.RENEW and RL.RELEASE REFUND_ALL (at t=31000, 21s later: -1500 + 3500 = 2000 tokens)
  set r4 [redis_command $fd RL.ACQUIRE rl:acme LEASE req4 TTL 5000 NOW 31000 COST rpm 1 tpm 2000 conc 1]
  assert_eq [kv_get $r4 allowed] 1 "ACQUIRE after refill allowed"
  set new_exp [redis_command $fd RL.RENEW rl:acme req4 TTL 20000 NOW 32000]
  assert_eq $new_exp 52000 "RL.RENEW extends lease expiry"
  set rel4 [redis_command $fd RL.RELEASE rl:acme req4 REFUND_ALL NOW 32000]
  assert_eq [kv_get $rel4 settled] 1 "RL.RELEASE REFUND_ALL succeeds"

  redis_command $fd RL.CREATE rl:refund RULE sw SLIDING_WINDOW LIMIT 10 PERIOD 1000 \
    RULE tb TOKEN_BUCKET CAPACITY 100 REFILL 100 PERIOD 60000 MAX_DEBT 10
  redis_command $fd RL.ACQUIRE rl:refund LEASE reserve TTL 5000 NOW 0 COST sw 8 tb 50
  set st [redis_command $fd RL.SETTLE rl:refund reserve NOW 0 ACTUAL tb 1000]
  assert_eq [kv_get [kv_get [kv_get $st adjustments] tb] delta] 60 "SETTLE returns capped debit"
  redis_command $fd RL.ACQUIRE rl:refund LEASE older TTL 5000 NOW 0 COST sw 2
  redis_command $fd RL.ACQUIRE rl:refund NOW 2000 COST sw 7
  set rel [redis_command $fd RL.RELEASE rl:refund older REFUND_ALL NOW 2000]
  set adj [kv_get [kv_get $rel adjustments] sw]
  assert_eq [kv_get $adj delta] 0 "RELEASE reports no refund for a retired window"
  assert_eq [kv_get $adj remaining] 3 "RELEASE preserves newer admissions"
  redis_command $fd DEL rl:refund

  # 7. RL.THROTTLE fast path
  set th1 [redis_command $fd RL.THROTTLE rl:fast 10 10000 3 COST 2 NOW 1000]
  assert_eq [lindex $th1 0] 1 "RL.THROTTLE #1 allowed"
  assert_eq [lindex $th1 2] 1 "RL.THROTTLE #1 remaining=1"
  set th2 [redis_command $fd RL.THROTTLE rl:fast 10 10000 3 COST 2 NOW 1000]
  assert_eq [lindex $th2 0] 0 "RL.THROTTLE #2 rejected"
  assert_eq [lindex $th2 3] 1000 "RL.THROTTLE #2 retry_after_ms=1000"

  # 8. RL.RULE.SET / RL.RULE.DEL / RL.RESET & review regression checks
  assert_eq [redis_command $fd RL.RULE.SET rl:acme extra GCRA LIMIT 10 PERIOD 1000] "OK" "RL.RULE.SET adds rule"
  assert_eq [redis_command $fd RL.RULE.DEL rl:acme extra] 1 "RL.RULE.DEL deletes rule"
  assert_eq [redis_command $fd RL.RULE.DEL rl:acme extra] 0 "RL.RULE.DEL missing returns 0"
  assert_err {redis_command $fd RL.RULE.SET rl:acme NOW GCRA LIMIT 10 PERIOD 1000} "*invalid*" \
    "Reserved keyword rule name rejected"
  assert_err {redis_command $fd RL.LOADCHUNK rl:bad 1 2 "abc"} "*out-of-order*" \
    "Out-of-order RL.LOADCHUNK rejected"
  assert_err {redis_command $fd RL.LOADCHUNK rl:bad 0 1 "corrupt"} "*corrupt*" \
    "Corrupt RL.LOADCHUNK rejected"
  assert_eq [redis_command $fd RL.CREATE rl:ttl_key TTL 60000 RULE rpm GCRA LIMIT 10 PERIOD 1000] "OK" \
    "RL.CREATE with TTL succeeds"
  set pttl [redis_command $fd PTTL rl:ttl_key]
  assert_eq [expr {$pttl > 0 && $pttl <= 60000}] 1 "RL.CREATE TTL sets key expiry"

  # 8b. RL.RULE.SET auto-create, RL.RULE.DEL on missing key, RL.RESET (single-rule & full)
  assert_eq [redis_command $fd RL.RULE.DEL rl:nonexistent foo] 0 "RL.RULE.DEL on missing key returns 0"
  assert_eq [redis_command $fd RL.RULE.SET rl:auto rpm GCRA LIMIT 10 PERIOD 1000 BURST 3] "OK" \
    "RL.RULE.SET auto-creates key"
  assert_eq [redis_command $fd RL.RULE.SET rl:auto conc CONCURRENCY LIMIT 2 DEFAULT_TTL 5000] "OK" \
    "RL.RULE.SET adds second rule"
  set ra1 [redis_command $fd RL.ACQUIRE rl:auto LEASE a1 TTL 5000 NOW 1000 COST rpm 3 conc 1]
  assert_eq [kv_get $ra1 allowed] 1 "Auto-created key ACQUIRE succeeds"
  assert_eq [redis_command $fd RL.RESET rl:auto RULE conc NOW 1000] "OK" "RL.RESET single rule succeeds"
  set ia1 [redis_command $fd RL.INFO rl:auto NOW 1000]
  assert_eq [kv_get [kv_get [kv_get $ia1 rules] conc] active_slots] 0 "Single-rule RESET cleared conc slots"
  assert_eq [kv_get [kv_get [kv_get $ia1 rules] rpm] remaining] 0 "Single-rule RESET kept rpm state"
  assert_eq [redis_command $fd RL.RESET rl:auto NOW 1000] "OK" "RL.RESET full key succeeds"
  set ia2 [redis_command $fd RL.INFO rl:auto NOW 1000]
  assert_eq [kv_get $ia2 active_leases] 0 "Full RESET cleared leases"
  assert_eq [kv_get [kv_get [kv_get $ia2 rules] rpm] remaining] 3 "Full RESET restored rpm burst"

  # 8c. RL.PEEK with COST & empty-rules key
  set pk_cost [redis_command $fd RL.PEEK rl:auto NOW 1000 COST rpm 2 conc 1]
  assert_eq [kv_get $pk_cost allowed] 1 "RL.PEEK with COST allowed without lease"
  set pk_rej [redis_command $fd RL.PEEK rl:auto NOW 1000 COST rpm 5]
  assert_eq [kv_get $pk_rej allowed] 0 "RL.PEEK with excessive COST rejected"
  redis_command $fd RL.RULE.DEL rl:auto rpm
  redis_command $fd RL.RULE.DEL rl:auto conc
  set pk_empty [redis_command $fd RL.PEEK rl:auto NOW 1000]
  assert_eq [kv_get $pk_empty allowed] 1 "RL.PEEK on 0-rule key succeeds"

  # 8d. RL.RELEASE without REFUND_ALL & expired-lease SETTLE/RELEASE & RL.THROTTLE rejected on missing key
  set ra2 [redis_command $fd RL.ACQUIRE rl:acme LEASE no_ref TTL 2000 NOW 40000 COST tpm 1000 conc 1]
  assert_eq [kv_get $ra2 allowed] 1 "ACQUIRE for non-refund release"
  set rel_no [redis_command $fd RL.RELEASE rl:acme no_ref NOW 40000]
  assert_eq [kv_get $rel_no settled] 1 "RL.RELEASE without REFUND_ALL succeeds"
  assert_eq [llength [kv_get $rel_no adjustments]] 0 "RL.RELEASE without REFUND_ALL has no quota refund"

  set ra3 [redis_command $fd RL.ACQUIRE rl:acme LEASE exp_l1 TTL 1000 NOW 40000 COST conc 1]
  assert_eq [kv_get $ra3 allowed] 1 "ACQUIRE short lease for expiry settle"
  set st_exp [redis_command $fd RL.SETTLE rl:acme exp_l1 NOW 42000]
  assert_eq [kv_get $st_exp settled] 0 "Expired RL.SETTLE returns settled=0"
  assert_eq [kv_get $st_exp status] "expired" "Expired RL.SETTLE returns status=expired"

  set th_rej [redis_command $fd RL.THROTTLE rl:never_created 10 1000 2 COST 5 NOW 1000]
  assert_eq [lindex $th_rej 0] 0 "RL.THROTTLE first-call rejection returns 0"
  assert_eq [redis_command $fd EXISTS rl:never_created] 0 "RL.THROTTLE first-call rejection does not create key"

  # 8e. Active lease on rl:acme kept for COPY isolation, RDB & AOF persistence checks
  set ra_keep [redis_command $fd RL.ACQUIRE rl:acme LEASE live_lease TTL 600000 NOW 42000 COST conc 1]
  assert_eq [kv_get $ra_keep allowed] 1 "Active lease created for persistence tests"

  # 9. COPY isolation + DEBUG DIGEST + WRONGTYPE
  assert_eq [redis_command $fd COPY rl:acme rl:acme_copy] 1 "COPY succeeds"
  set d1 [redis_command $fd DEBUG DIGEST-VALUE rl:acme]
  set d2 [redis_command $fd DEBUG DIGEST-VALUE rl:acme_copy]
  assert_eq $d1 $d2 "COPY preserves canonical DEBUG DIGEST"
  redis_command $fd RL.RELEASE rl:acme_copy live_lease NOW 42000
  assert_eq [redis_command $fd DEBUG DIGEST-VALUE rl:acme] $d1 "Mutating COPY does not affect original key"

  redis_command $fd SET plain_str hello
  assert_err {redis_command $fd RL.INFO plain_str} "*WRONGTYPE*" "WRONGTYPE on non-RL key"

  # Large IDs are separately owned by the lease table, record and expiry index.
  redis_command $fd RL.CREATE rl:mem RULE slots CONCURRENCY LIMIT 500
  regexp {used_memory:([0-9]+)} [redis_command $fd INFO memory] _ before
  set prefix [string repeat m 400]
  for {set i 0} {$i < 300} {incr i} {
    redis_command $fd RL.ACQUIRE rl:mem LEASE $prefix$i TTL 60000 NOW 0 COST slots 1
  }
  regexp {used_memory:([0-9]+)} [redis_command $fd INFO memory] _ after
  set charged [redis_command $fd MEMORY USAGE rl:mem]
  assert_eq [expr {$charged > 300 * 400 * 3}] 1 "MEMORY USAGE includes long lease IDs"
  assert_eq [expr {$after - $before > 300 * 400 * 2}] 1 "Redis accounts for persistent lease allocations"
  redis_command $fd DEL rl:mem
  # Some servers defer freeing large values.
  for {set i 0} {$i < 50} {incr i} {
    regexp {used_memory:([0-9]+)} [redis_command $fd INFO memory] _ freed
    if {$after - $freed > 300 * 400 * 2} break
    after 10
  }
  assert_eq [expr {$after - $freed > 300 * 400 * 2}] 1 "deleting limiter releases tracked allocations ($before -> $after -> $freed)"

  # 10. CONFIG GET/SET (all 3 params + range guard + enforcement) & INFO GeminiRateLimit
  set cfg [redis_command $fd CONFIG GET GeminiRateLimit.max-rules-per-key]
  assert_eq [lindex $cfg 1] 16 "Default max-rules-per-key is 16"
  assert_eq [redis_command $fd CONFIG SET GeminiRateLimit.max-rules-per-key 32] "OK" "CONFIG SET max-rules-per-key works"
  assert_eq [redis_command $fd CONFIG SET GeminiRateLimit.max-leases-per-key 2] "OK" "CONFIG SET max-leases-per-key works"
  assert_eq [redis_command $fd CONFIG SET GeminiRateLimit.default-lease-ttl-ms 15000] "OK" \
    "CONFIG SET default-lease-ttl-ms works"
  assert_err {redis_command $fd CONFIG SET GeminiRateLimit.max-rules-per-key 999999} "*ERR*" \
    "CONFIG SET out-of-range rejected"
  redis_command $fd RL.CREATE rl:cap RULE conc CONCURRENCY LIMIT 5 DEFAULT_TTL 10000
  redis_command $fd RL.ACQUIRE rl:cap LEASE c1 TTL 10000 NOW 1000 COST conc 1
  redis_command $fd RL.ACQUIRE rl:cap LEASE c2 TTL 10000 NOW 1000 COST conc 1
  assert_err {redis_command $fd RL.ACQUIRE rl:cap LEASE c3 TTL 10000 NOW 1000 COST conc 1} "RLMAXLEASES*" \
    "CONFIG max-leases-per-key enforced"
  redis_command $fd CONFIG SET GeminiRateLimit.max-leases-per-key 4096

  redis_command $fd DUMP rl:acme
  set info_mod [redis_command $fd INFO GeminiRateLimit]
  foreach field {rdb_saves: aof_rewrites:} {
    assert_eq [string first $field $info_mod] -1 "INFO omits misleading per-key save counter $field"
  }
  foreach field {acquires: allowed: rejected: throttles: settles: releases: renews: expired_leases: rdb_loads: loadchunks_executed:} {
    assert_eq [expr {[string first $field $info_mod] >= 0}] 1 "INFO GeminiRateLimit exposes $field"
  }

  # 10b. FLUSHDB & SWAPDB chunk staging lifecycle (in separate DBs 2 and 3)
  redis_command $fd SELECT 2
  assert_eq [redis_command $fd RL.LOADCHUNK rl:stage 0 2 "partial_chunk_0"] "OK" "RL.LOADCHUNK stage chunk 0 in DB 2"
  redis_command $fd FLUSHDB
  assert_err {redis_command $fd RL.LOADCHUNK rl:stage 1 2 "partial_chunk_1"} "*out-of-order*" \
    "FLUSHDB clears chunk staging in DB 2"
  assert_eq [redis_command $fd RL.LOADCHUNK rl:swap 0 2 "chunk_for_swap"] "OK" "Stage chunk 0 in DB 2 for SWAPDB"
  redis_command $fd SWAPDB 2 3
  assert_err {redis_command $fd RL.LOADCHUNK rl:swap 1 2 "tail"} "*out-of-order*" \
    "SWAPDB moved staging out of DB 2"
  redis_command $fd SELECT 3
  assert_err {redis_command $fd RL.LOADCHUNK rl:swap 1 2 "bad_tail"} "*corrupt*" \
    "SWAPDB moved staging into DB 3 (reaches DecodeLimiter)"
  redis_command $fd SELECT 0

  set client [redis_connect 127.0.0.1 $port]
  redis_command $client RL.LOADCHUNK rl:owned 0 2 head
  assert_err {redis_command $fd RL.LOADCHUNK rl:owned 1 2 tail} "*out-of-order*" "staging is client-local"
  assert_err {redis_command $client RL.LOADCHUNK rl:owned 1 2 tail} "*corrupt*" "other client cannot erase stage"
  for {set i 0} {$i < 16} {incr i} {
    redis_command $client RL.LOADCHUNK rl:staged$i 0 2 head
  }
  assert_err {redis_command $fd RL.LOADCHUNK rl:full 0 2 head} "*too many*" "staging key cap"
  close $client
  after 50
  assert_err {redis_command $fd RL.LOADCHUNK rl:full 0 1 bad} "*corrupt*" "disconnect releases staging"
  set flags [lindex [redis_command $fd COMMAND INFO RL.LOADCHUNK] 0 2]
  assert_eq [expr {[lsearch -exact $flags admin] >= 0}] 1 "LOADCHUNK has the admin flag"
  redis_command $fd ACL SETUSER rl_writer on nopass ~* +@write -@admin
  set writer [redis_connect 127.0.0.1 $port]
  redis_command $writer AUTH rl_writer unused
  assert_err {redis_command $writer RL.LOADCHUNK rl:key 0 1 test} "*NOPERM*" "non-admin ACL rejects LOADCHUNK"
  close $writer
  redis_command $fd ACL DELUSER rl_writer
  set saved [redis_command $fd DUMP rl:acme]
  redis_command $fd CONFIG SET GeminiRateLimit.max-rules-per-key 2
  assert_err {redis_command $fd RESTORE rl:too-many 0 $saved} "*ERR*" "client restore enforces rule limit"
  assert_eq [redis_command $fd EXISTS rl:too-many] 0 "failed restore leaves no key"
  redis_command $fd CONFIG SET GeminiRateLimit.max-rules-per-key 32
  set saved [redis_command $fd DUMP rl:cap]
  redis_command $fd CONFIG SET GeminiRateLimit.max-leases-per-key 1
  assert_err {redis_command $fd RESTORE rl:too-many 0 $saved} "*ERR*" "client restore enforces lease limit"
  redis_command $fd CONFIG SET GeminiRateLimit.max-leases-per-key 4096
  assert_eq [redis_command $fd RESTORE rl:restored 0 $saved] "OK" "restore under limit"
  redis_command $fd DEL rl:restored

  # 10c. Multi-chunk key (>64KB) for multi-chunk AOF rewrite + restart verification
  redis_command $fd RL.CREATE rl:big RULE conc CONCURRENCY LIMIT 2000 DEFAULT_TTL 600000
  for {set i 0} {$i < 1200} {incr i} {
    redis_command $fd RL.ACQUIRE rl:big LEASE "big_lease_payload_identifier_padding_$i" TTL 600000 NOW 50000 COST conc 1
  }
  set big_digest_before [redis_command $fd DEBUG DIGEST-VALUE rl:big]

  # 11. RESP3 verification (native booleans for allowed/settled)
  redis_command $fd HELLO 3
  set r3_resp [redis_command $fd RL.INFO rl:acme NOW 31000]
  assert_eq [kv_get $r3_resp rule_count] 4 "RESP3 RL.INFO works"
  redis_command $fd RL.CREATE rl:r3 RULE c CONCURRENCY LIMIT 1 DEFAULT_TTL 10000
  set r3_acq [redis_command $fd RL.ACQUIRE rl:r3 LEASE b1 TTL 10000 NOW 1000 COST c 1]
  assert_eq [kv_get $r3_acq allowed] "t" "RESP3 RL.ACQUIRE returns native boolean true (#t)"
  set r3_rej [redis_command $fd RL.ACQUIRE rl:r3 LEASE b2 TTL 10000 NOW 1000 COST c 1]
  assert_eq [kv_get $r3_rej allowed] "f" "RESP3 RL.ACQUIRE returns native boolean false (#f)"
  set r3_peek [redis_command $fd RL.PEEK rl:r3 NOW 1000 COST c 1]
  assert_eq [kv_get $r3_peek allowed] "f" "RESP3 RL.PEEK returns native boolean false (#f)"
  set r3_set [redis_command $fd RL.SETTLE rl:r3 b1 NOW 1000]
  assert_eq [kv_get $r3_set settled] "t" "RESP3 RL.SETTLE returns native boolean true (#t)"
  set r3_dup [redis_command $fd RL.SETTLE rl:r3 b1 NOW 1000]
  assert_eq [kv_get $r3_dup settled] "f" "RESP3 RL.SETTLE missing returns native boolean false (#f)"
  redis_command $fd DEL rl:r3

  # 12. RDB persistence (BGSAVE + restart)
  set period_digest [create_period_credit $fd rl:period]
  set digest_before [redis_command $fd DEBUG DIGEST-VALUE rl:acme]
  redis_command $fd SAVE
  close $fd
  stop_server $pid $port

  set pid [start_server $server_bin $mod_path $port $tmpdir {}]
  set fd [redis_connect 127.0.0.1 $port]
  assert_eq [redis_command $fd DEBUG DIGEST-VALUE rl:carry] $carry_digest "RDB preserves carry and lease"
  redis_command $fd COPY rl:carry rl:probe
  assert_err {redis_command $fd RL.RULE.SET rl:probe w SLIDING_WINDOW LIMIT 10 PERIOD 1500 NOW 1500} \
    "*outstanding*" "RDB protects old window"
  set rel [redis_command $fd RL.RELEASE rl:probe old REFUND_ALL NOW 1500]
  assert_eq [dict get $rel adjustments w delta] -10 "RDB refunds original reservation"
  redis_command $fd RL.ACQUIRE rl:probe NOW 40000 COST b 1
  assert_eq [dict get [redis_command $fd RL.ACQUIRE rl:probe NOW 60000 COST b 1] allowed] 1 "RDB exact refill"
  redis_command $fd DEL rl:probe
  check_period_credit $fd rl:period $period_digest RDB
  set digest_after_rdb [redis_command $fd DEBUG DIGEST-VALUE rl:acme]
  assert_eq $digest_after_rdb $digest_before "RDB reload preserves exact canonical DEBUG DIGEST"

  # 13. Command-based AOF rewrite and multi-chunk RL.LOADCHUNK replay
  source [file join [file dirname [info script]] .. .. .. .. ci assert_aof.tcl]
  redis_command $fd CONFIG SET aof-use-rdb-preamble no
  redis_command $fd CONFIG SET appendonly yes
  WaitForAof $fd 5000
  assert_aof_chunks $tmpdir RL.LOADCHUNK rl:big 2
  check_chunk_import $fd $port [limiter_payload $tmpdir rl:big] $big_digest_before
  # Exercise both auto-creating writes above the startup rule limit during replay.
  redis_command $fd CONFIG SET GeminiRateLimit.max-rules-per-key 32
  set rules {}
  for {set i 0} {$i < 17} {incr i} {
    lappend rules RULE rule$i GCRA LIMIT 10 PERIOD 1000
  }
  redis_command $fd RL.CREATE rl:quota {*}$rules
  redis_command $fd RL.RULE.SET rl:quota extra GCRA LIMIT 10 PERIOD 1000
  redis_command $fd RL.THROTTLE rl:quota 10 1000 2 COST 1 NOW 17
  redis_command $fd RL.RULE.SET rl:carry b TOKEN_BUCKET CAPACITY 3 REFILL 3 PERIOD 60000 NOW 30000
  set carry_digest [redis_command $fd DEBUG DIGEST-VALUE rl:carry]
  set incremental_digest [create_period_credit $fd rl:period_incr]
  set quota_digest [redis_command $fd DEBUG DIGEST-VALUE rl:quota]
  close $fd
  stop_server $pid $port

  set pid [start_server $server_bin $mod_path $port $tmpdir {--appendonly yes --aof-use-rdb-preamble no}]
  set fd [redis_connect 127.0.0.1 $port]
  assert_eq [redis_command $fd DEBUG DIGEST-VALUE rl:quota] $quota_digest "AOF replay preserves above-default rule count"
  assert_err {redis_command $fd RL.CREATE rl:local {*}$rules} "RLMAXRULES*" "Local clients still use the startup limit"
  assert_eq [redis_command $fd DEBUG DIGEST-VALUE rl:carry] $carry_digest "AOF preserves carry and lease"
  redis_command $fd COPY rl:carry rl:probe
  assert_err {redis_command $fd RL.RULE.SET rl:probe w SLIDING_WINDOW LIMIT 10 PERIOD 1500 NOW 1500} \
    "*outstanding*" "AOF protects old window"
  set rel [redis_command $fd RL.RELEASE rl:probe old REFUND_ALL NOW 1500]
  assert_eq [dict get $rel adjustments w delta] -10 "AOF refunds original reservation"
  redis_command $fd RL.ACQUIRE rl:probe NOW 40000 COST b 1
  assert_eq [dict get [redis_command $fd RL.ACQUIRE rl:probe NOW 60000 COST b 1] allowed] 1 "AOF exact refill"
  redis_command $fd DEL rl:probe
  check_period_credit $fd rl:period $period_digest "rewritten AOF"
  check_period_credit $fd rl:period_incr $incremental_digest "incremental AOF"
  set digest_after_aof [redis_command $fd DEBUG DIGEST-VALUE rl:acme]
  assert_eq $digest_after_aof $digest_before "AOF rewrite & replay preserves exact canonical DEBUG DIGEST"
  assert_eq [redis_command $fd DEBUG DIGEST-VALUE rl:import] $big_digest_before "AOF replays the re-chunked import"
  assert_eq [redis_command $fd GET rl:other] text "AOF preserves wrong-type destination"
  set big_digest_after_aof [redis_command $fd DEBUG DIGEST-VALUE rl:big]
  assert_eq $big_digest_after_aof $big_digest_before "Multi-chunk AOF rewrite & replay preserves >64KB active-lease key"

  close $fd
} err]} {
  puts "FATAL ERROR: $err"
  incr failed
}

stop_server $pid $port
file delete -force $tmpdir

puts "=== gemini_ratelimit TCL tests: $passed passed, $failed failed ==="
if {$failed > 0} { exit 1 }
exit 0
