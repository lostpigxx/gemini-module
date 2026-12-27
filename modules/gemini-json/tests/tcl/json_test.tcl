#!/usr/bin/env tclsh
#
# TCL integration tests for the gemini_json module.
# Self-contained: starts a redis-server, loads the module, runs tests, shuts down.
#
# Usage: tclsh json_test.tcl [path/to/gemini_json.so]

package require Tcl 8.5
source [file join [file dirname [info script]] .. .. .. .. ci restart.tcl]

# ============================================================
# Test framework
# ============================================================

set test_passed 0
set test_failed 0
set test_errors {}

proc test {name body expected} {
  global test_passed test_failed test_errors
  set result ""
  set err ""
  if {[catch {set result [uplevel 1 $body]} err]} {
    set result "ERROR: $err"
  }
  if {$result eq $expected} {
    incr test_passed
    puts "  PASS: $name"
  } else {
    incr test_failed
    set msg "$name\n    expected: $expected\n    got:      $result"
    lappend test_errors $msg
    puts "  FAIL: $name"
    puts "    expected: $expected"
    puts "    got:      $result"
  }
}

proc test_assert {name body} {
  global test_passed test_failed test_errors
  if {[catch {uplevel 1 $body} err]} {
    CleanupTestServers
    incr test_failed
    lappend test_errors "$name\n    $err"
    puts "  FAIL: $name"
    puts "    $err"
  } else {
    incr test_passed
    puts "  PASS: $name"
  }
}

proc test_error {name body pattern} {
  global test_passed test_failed test_errors
  set caught 0
  if {[catch {uplevel 1 $body} err]} {
    set caught 1
    if {[string match $pattern $err]} {
      incr test_passed
      puts "  PASS: $name"
      return
    } else {
      incr test_failed
      set msg "$name\n    expected error matching: $pattern\n    got error: $err"
      lappend test_errors $msg
      puts "  FAIL: $name"
      puts "    expected error matching: $pattern"
      puts "    got error: $err"
      return
    }
  }
  if {!$caught} {
    incr test_failed
    lappend test_errors "$name\n    expected error but command succeeded"
    puts "  FAIL: $name (expected error but succeeded)"
  }
}

# ============================================================
# Server lifecycle
# ============================================================

proc find_free_port {} {
  set sock [socket -server {} 0]
  set port [lindex [fconfigure $sock -sockname] 2]
  close $sock
  return $port
}

set test_dir "/tmp/json_tcl_test_[pid]"
file delete -force $test_dir
file mkdir $test_dir

proc start_redis {module_path port args} {
  global test_dir
  StartTestServer json $module_path $port $test_dir {*}$args
}

# ============================================================
# Resolve module path
# ============================================================

if {$argc > 0} {
  set module_path [file normalize [lindex $argv 0]]
} else {
  set script_dir [file dirname [file normalize [info script]]]
  set module_path [file normalize "$script_dir/../../../../build/gemini_json.so"]
}

if {![file exists $module_path]} {
  puts "ERROR: Module not found at $module_path"
  puts "Usage: tclsh json_test.tcl \[path/to/gemini_json.so\]"
  exit 1
}

puts "Module: $module_path"

# ============================================================
# Start server
# ============================================================

set port [find_free_port]
puts "Starting redis-server on port $port..."
set redis_fd [start_redis $module_path $port]
puts "Connected.\n"

# ============================================================
# Test cases
# ============================================================

test_assert "Numeric array reads preserve compact storage" {
  foreach scalar {7 7.5} {
    r JSON.SET compact $ [format {{"v":[%s%s]}} [string repeat "$scalar," 99999] $scalar]
    set before [list [r MEMORY USAGE compact] [r JSON.DEBUG MEMORY compact]]
    if {[r JSON.GET compact {$.v[0]}] ne [format {[%s]} $scalar]} {error "bad index view"}
    if {[r JSON.GET compact {$.v[?(@>8)]}] ne {[]}} {error "bad filter"}
    if {[string length [r JSON.GET compact {$.v[*]}]] < 200000} {error "bad wildcard"}
    r JSON.GET compact {$.v[1,2]} {$.v[1:20]}
    r JSON.MGET compact {$.v[0]}
    foreach cmd {TYPE ARRLEN STRLEN OBJLEN OBJKEYS RESP} {
      set expected (nil)
      if {$cmd eq "TYPE"} { set expected [expr {$scalar == 7 ? "integer" : "number"}] }
      if {$cmd eq "RESP"} { set expected $scalar }
      if {[r JSON.$cmd compact {$.v[1]}] ne [list $expected] ||
          [r JSON.$cmd compact {$.v[1,0,1]}] ne [lrepeat 3 $expected]} {
        error "$cmd lost a compact scalar or duplicate match"
      }
    }
    r JSON.DEBUG MEMORY compact {$.v[0]}
    if {$before ne [list [r MEMORY USAGE compact] [r JSON.DEBUG MEMORY compact]]} {
      error "numeric read changed resident memory"
    }
    r JSON.SET compact {$.v[1]} 42
    if {[r JSON.GET compact {$.v[1]}] ne {[42]}} {error "write did not persist"}
    r DEL compact
  }
}

test_assert "Filter and match limits reject partial writes" {
  r JSON.SET budget $ [format {[%s"x"]} [string repeat {"x",} 500000]]
  foreach cmd {{JSON.SET budget $[*] 1} {JSON.DEL budget $[*]} {JSON.GET budget $[*]} {JSON.TYPE budget $[*]}
               {JSON.MSET other $ 1 budget $[*] 1} {JSON.GET budget {$[?(count($[*]) == 0)]}}} {
    if {![catch {r {*}$cmd} err] || ![string match "*evaluation limit*" $err]} {error "$cmd -> $err"}
  }
  if {[r EXISTS other] || [r JSON.ARRLEN budget $] != 500001 || [r JSON.GET budget {$[0]}] ne {["x"]}} {
    error "partial mutation"
  }
  r DEL budget
}

test_assert "GET and MGET reject oversized aggregate replies" {
  r JSON.SET wide $ [format {[["%s"]]} [string repeat x 1024]]
  set part [join [lrepeat 200 0] ,]
  set path [format {$[%s][%s]} $part $part]
  set path2 [format {$[ %s][%s]} $part $part]
  foreach cmd [list [list JSON.GET wide $path $path2] [list JSON.MGET wide wide $path]] {
    if {![catch {r {*}$cmd} err] || ![string match "*byte limit*" $err]} {error "expected reply limit"}
  }
  r DEL wide
}

test_assert "Structured replies preflight repeated keys and values before writing" {
  set limit GeminiJSON.max-reply-bytes
  set original [lindex [r CONFIG GET $limit] 1]
  r JSON.SET limits $ {[{"long-key-name":"a long string"}]}
  set rc [catch {
    r CONFIG SET $limit 32
    foreach cmd {{JSON.RESP limits} {JSON.OBJKEYS limits {$[0,0]}} {JSON.GET limits $ $}
                 {JSON.MGET limits limits $}} {
      if {![catch {r {*}$cmd} err] || ![string match "*byte limit*" $err]} {error "expected limit for $cmd"}
      if {[r PING] ne "PONG"} {error "partial response"}
    }
    r CONFIG SET $limit 128mb
    if {[llength [r JSON.OBJKEYS limits {$[0,0]}]] != 2} {error "raise limit"}
    r JSON.RESP limits
  } msg]
  r CONFIG SET $limit $original
  r DEL limits
  if {$rc} {error $msg}
}

puts "=== JSON.SET / JSON.GET ==="

test_assert "JSON key specs and read-only ACL" {
  global port
  r JSON.SET perm:a $ 1
  r JSON.SET perm:b $ 2
  r ACL SETUSER json_reader reset on >readerpass +@all %R~perm:*
  set reader [TestServerClient $port]
  redis_command $reader AUTH json_reader readerpass
  set got [redis_command $reader JSON.MGET perm:a perm:b .]
  set denied [catch {redis_command $reader JSON.MSET perm:a $ 3 perm:b $ 4} err]
  close $reader
  r ACL DELUSER json_reader
  if {$got ne "1 2" || !$denied || ![string match "*NOPERM*" $err]} {error "unexpected JSON ACL result"}
  foreach {cmd access} {
    {JSON.MGET perm:a perm:b .} RO
    {JSON.MSET perm:a $ 3 perm:b $ 4} RW
  } {
    set keys [r COMMAND GETKEYSANDFLAGS {*}$cmd]
    if {[llength $keys] != 2 || [lindex $keys 1 0] ne "perm:b" ||
        [lsearch -exact [lindex $keys 1 1] $access] < 0} {error "invalid key specs: $keys"}
  }
  r DEL perm:a perm:b
}

test "JSON.SET root object" {
  r JSON.SET doc1 $ {{"name":"Alice","age":30}}
} {OK}

test "JSON.GET root" {
  r JSON.GET doc1 $
} {[{"name":"Alice","age":30}]}

test "JSON.GET nested key" {
  r JSON.GET doc1 $.name
} {["Alice"]}

test "JSON.GET legacy path" {
  r JSON.GET doc1 .name
} {"Alice"}

test "JSON.SET nested value" {
  r JSON.SET doc1 $.age 31
} {OK}

test "JSON.GET after nested set" {
  r JSON.GET doc1 $.age
} {[31]}

test "JSON.SET new key in object" {
  r JSON.SET doc1 $.email {{"addr":"alice@example.com"}}
} {OK}

test_assert "JSON.GET new key exists" {
  set result [r JSON.GET doc1 $.email]
  # Should contain addr
  if {[string first "addr" $result] < 0} {
    error "Expected email object, got: $result"
  }
}

test "JSON.SET with NX on existing path" {
  r JSON.SET doc1 $.name {"Bob"} NX
} {(nil)}

test "JSON.SET with NX on new path" {
  r JSON.SET doc1 $.nickname {"Ali"} NX
} {OK}

test "JSON.SET with XX on existing path" {
  r JSON.SET doc1 $.name {"Bob"} XX
} {OK}

test "JSON.SET with XX on missing path" {
  r JSON.SET doc1 $.missing {"val"} XX
} {(nil)}

test "JSON.SET with XX on missing key" {
  r JSON.SET nokey $ {"val"} XX
} {(nil)}

test_error "JSON.SET non-root on empty key" {
  r JSON.SET newkey $.a 1
} {ERR*root*}

test_assert "JSON.SET checks path, value and option before key type" {
  r SET set_wrong plain
  foreach {path value option expected} {
    {} ? bad {ERR empty path}
    $  ? bad {ERR unexpected character}
    .  1 bad {ERR syntax error}
    .  1 XX  WRONGTYPE*
  } {
    if {![catch {r JSON.SET set_wrong $path $value $option} err] || ![string match $expected $err]} {
      error "Expected $expected for $path $value $option, got $err"
    }
  }
  if {[r GET set_wrong] ne "plain"} { error "Failed SET replaced a string key" }
  r DEL set_wrong
}

test_assert "JSON.SET conditions distinguish missing keys, null leaves and root replacement" {
  foreach {root child new} {$ $.v $.new . .v .new} {
    r DEL set_cond
    if {[r JSON.SET set_cond $child 1 xx] ne "(nil)" ||
        ![catch {r JSON.SET set_cond $child 1 NX} err] || $err ne "ERR new objects must be created at the root"} {
      error "Missing key condition failed at $child"
    }
    if {[r JSON.SET set_cond $root {{"v":null}} nX] ne "OK"} { error "NX did not create the key" }
    r PEXPIRE set_cond 60000
    set expiry [r PEXPIRETIME set_cond]
    if {[r JSON.SET set_cond $root 0 NX] ne "(nil)" || [r JSON.SET set_cond $child 0 NX] ne "(nil)" ||
        [r JSON.SET set_cond $new 0 XX] ne "(nil)" || [r JSON.GET set_cond] ne {{"v":null}}} {
      error "Unmet conditions changed the document at $root"
    }
    if {[r JSON.SET set_cond $child 1 xX] ne "OK" || [r JSON.SET set_cond $new 2 NX] ne "OK" ||
        [r JSON.GET set_cond] ne {{"v":1,"new":2}} || [r PEXPIRETIME set_cond] != $expiry} {
      error "Child updates changed the expiry or missed a target at $child"
    }
    if {[r JSON.SET set_cond $root 3 XX] ne "OK" || [r JSON.GET set_cond] ne "3" || [r PTTL set_cond] != -1} {
      error "Root replacement did not clear the expiry at $root"
    }
  }
  r DEL set_cond
}

test_assert "JSON.SET treats a lazily expired document as missing" {
  r DEBUG SET-ACTIVE-EXPIRE 0
  set failed [catch {
    r JSON.SET set_expired $ {{"v":1}}
    r PEXPIRE set_expired 1
    after 5
    if {[r JSON.SET set_expired .v 2 XX] ne "(nil)" || [r JSON.SET set_expired $ 3 NX] ne "OK"} {
      error "SET matched a document past its deadline"
    }
  } err]
  r DEBUG SET-ACTIVE-EXPIRE 1
  r DEL set_expired
  if {$failed} { error $err }
}

puts "\n=== JSON.DEL ==="

test "JSON.DEL nested key" {
  r JSON.SET deldoc $ {{"a":1,"b":2,"c":3}}
  r JSON.DEL deldoc $.b
} {1}

test "JSON.GET after del" {
  r JSON.GET deldoc $
} {[{"a":1,"c":3}]}

test "JSON.DEL root" {
  r JSON.DEL deldoc
} {1}

test_assert "Key removed after root del" {
  set result [r EXISTS deldoc]
  if {$result != 0} { error "Key still exists" }
}

test "JSON.DEL on missing key returns 0" {
  r JSON.DEL nokey
} {0}

test "JSON.FORGET alias works" {
  r JSON.SET deldoc2 $ {{"a":1}}
  r JSON.FORGET deldoc2 $.a
} {1}

test_assert "Optional read paths preserve legacy, repeated JSONPath and empty replies" {
  r JSON.SET read_mixed $ {[[4,8],"abc",{"a":1,"b":2},null]}
  set arr [list "\x5b" 4 8]
  set obj [list "\x7b" a 1 b 2]
  # Command, root document, root reply, and expected replies in document order.
  set cases [list \
    [list TYPE null null {array string object null}] \
    [list ARRLEN {[]} 0 {2 (nil) (nil) (nil)}] \
    [list STRLEN {"\u00e9"} 2 {(nil) 3 (nil) (nil)}] \
    [list OBJLEN {{"a":1,"b":2}} 2 {(nil) (nil) 2 (nil)}] \
    [list OBJKEYS {{"a":1,"b":2}} {a b} {(nil) (nil) {a b} (nil)}] \
    [list RESP {[4,8]} $arr [list $arr abc $obj (nil)]]]
  foreach row $cases {
    lassign $row cmd doc root values
    r JSON.SET read_root $ $doc
    if {[r JSON.$cmd read_root] ne $root || [r JSON.$cmd read_root .] ne $root ||
        [r JSON.$cmd read_root $] ne [list $root]} {
      error "$cmd changed the default root or its reply shape"
    }
    set repeated [list [lindex $values 2] [lindex $values 0] [lindex $values 2]]
    if {[r JSON.$cmd read_mixed {.[*]}] ne [lindex $values 0] ||
        [r JSON.$cmd read_mixed {$[*]}] ne $values ||
        [r JSON.$cmd read_mixed {$[2,0,2]}] ne $repeated ||
        [r JSON.$cmd read_mixed .missing] ne "(nil)" || [r JSON.$cmd read_mixed {$.missing}] ne {}} {
      error "$cmd changed match order, multiplicity or nulls"
    }
  }
  r DEL read_root read_mixed
}

test_assert "Optional read paths check arity, then key, then explicit path" {
  r SET read_plain plain
  r JSON.SET read_valid $ 42
  foreach cmd {TYPE ARRLEN STRLEN OBJLEN OBJKEYS RESP} {
    if {![catch {r JSON.$cmd read_plain {} extra} err] || ![string match "ERR wrong number*" $err] ||
        [r JSON.$cmd read_absent {}] ne "(nil)" ||
        ![catch {r JSON.$cmd read_plain {}} err] || ![string match "WRONGTYPE*" $err] ||
        ![catch {r JSON.$cmd read_valid {}} err] || $err ne "ERR empty path"} {
      error "$cmd changed error precedence: $err"
    }
  }
  r DEL read_plain read_valid
}

puts "\n=== JSON.TYPE ==="

test "JSON.TYPE object" {
  r JSON.SET typedoc $ {{"str":"hello","num":42,"arr":[1],"bool":true,"nil":null}}
  r JSON.TYPE typedoc .
} {object}

test "JSON.TYPE string" {
  r JSON.TYPE typedoc .str
} {string}

test "JSON.TYPE integer" {
  r JSON.TYPE typedoc .num
} {integer}

test "JSON.TYPE array" {
  r JSON.TYPE typedoc .arr
} {array}

test "JSON.TYPE boolean" {
  r JSON.TYPE typedoc .bool
} {boolean}

test "JSON.TYPE null" {
  r JSON.TYPE typedoc .nil
} {null}

puts "\n=== JSON.ARRAPPEND ==="

test "JSON.ARRAPPEND to existing array" {
  r JSON.SET arrdoc $ {{"arr":[1,2]}}
  r JSON.ARRAPPEND arrdoc .arr 3
} {3}

test "JSON.GET after arrappend" {
  r JSON.GET arrdoc .arr
} {[1,2,3]}

test "JSON.ARRAPPEND multiple values" {
  r JSON.ARRAPPEND arrdoc .arr 4 5
} {5}

puts "\n=== JSON.ARRLEN ==="

test "JSON.ARRLEN" {
  r JSON.ARRLEN arrdoc .arr
} {5}

test "JSON.ARRLEN on missing key" {
  r JSON.ARRLEN typedoc .str
} {(nil)}

puts "\n=== JSON.ARRINDEX ==="

test "JSON.ARRINDEX found" {
  r JSON.ARRINDEX arrdoc .arr 3
} {2}

test "JSON.ARRINDEX not found" {
  r JSON.ARRINDEX arrdoc .arr 99
} {-1}

test_assert "ARRINDEX and JSONPath filters agree on nested numeric and object equality" {
  foreach {left right equal} {
    {[]} {[]} 1
    {[1,0]} {[1.0,-0.0]} 1
    {[1.0,2.0]} {[1,2.0]} 1
    {[1,9007199254740993]} {[1.0,9007199254740992.0]} 0
    {[9223372036854775808]} {[9223372036854775808.0]} 1
    {[9223372036854775809]} {[9223372036854775808.0]} 0
    {[18446744073709551615]} {[18446744073709551616.0]} 0
    {[-1]} {[18446744073709551615]} 0
    {[2,true]} {[2,1]} 0
    {{"k":[1,null],"v":"s"}} {{"v":"s","k":[1.0,null]}} 1
    {{"k":[1,null]}} {{"k":[null,1]}} 0
  } {
    set index [expr {$equal ? 0 : -1}]
    set ids [expr {$equal ? {[1]} : {[]}}]
    foreach {a b} [list $left $right $right $left] {
      r JSON.SET deep_cmp $ [format {{"items":[%s],"rows":[{"id":1,"a":%s,"b":%s}]}} $a $a $b]
      set before [r JSON.DEBUG MEMORY deep_cmp]
      if {[r JSON.ARRINDEX deep_cmp .items $b] != $index ||
          [r JSON.ARRINDEX deep_cmp {$.items} $b] ne [list $index] ||
          [r JSON.GET deep_cmp {$.rows[?(@.a == @.b)].id}] ne $ids} {
        error "Comparison mismatch for $a vs $b (expected equal=$equal)"
      }
      if {[r JSON.DEBUG MEMORY deep_cmp] != $before} { error "Comparison boxed $a or $b" }
    }
  }
  r DEL deep_cmp
}

test "JSON.ARRINDEX with start" {
  r JSON.ARRINDEX arrdoc .arr 1 1
} {-1}

puts "\n=== JSON.ARRINSERT ==="

test "JSON.ARRINSERT at beginning" {
  r JSON.SET insdoc $ {{"arr":[2,3]}}
  r JSON.ARRINSERT insdoc .arr 0 1
} {3}

test "JSON.GET after arrinsert" {
  r JSON.GET insdoc .arr
} {[1,2,3]}

puts "\n=== JSON.ARRPOP ==="

test "JSON.ARRPOP last element" {
  r JSON.SET popdoc $ {{"arr":[1,2,3]}}
  r JSON.ARRPOP popdoc .arr
} {3}

test "JSON.ARRPOP first element" {
  r JSON.ARRPOP popdoc .arr 0
} {1}

test "JSON.ARRLEN after pops" {
  r JSON.ARRLEN popdoc .arr
} {1}

puts "\n=== JSON.ARRTRIM ==="

test "JSON.ARRTRIM" {
  r JSON.SET trimdoc $ {{"arr":[0,1,2,3,4]}}
  r JSON.ARRTRIM trimdoc .arr 1 3
} {3}

test "JSON.GET after trim" {
  r JSON.GET trimdoc .arr
} {[1,2,3]}

puts "\n=== JSON.STRAPPEND / JSON.STRLEN ==="

test "JSON.STRAPPEND" {
  r JSON.SET strdoc $ {{"msg":"hello"}}
  r JSON.STRAPPEND strdoc .msg {" world"}
} {11}

test "JSON.GET after strappend" {
  r JSON.GET strdoc .msg
} {"hello world"}

test "JSON.STRLEN" {
  r JSON.STRLEN strdoc .msg
} {11}

test_error "JSON.STRAPPEND omitted path on non-string root errors" {
  r JSON.STRAPPEND strdoc {"x"}
} {*not a string*}

test_error "JSON.STRAPPEND legacy missing path errors" {
  r JSON.STRAPPEND strdoc .missing {"x"}
} {*not a string*}

test_error "JSON.ARRPOP legacy non-array errors" {
  r JSON.ARRPOP strdoc .msg
} {*not an array*}

test_error "JSON.ARRTRIM legacy non-array errors" {
  r JSON.ARRTRIM strdoc .msg 0 1
} {*not an array*}

test_error "JSON.GET empty path errors" {
  r JSON.GET strdoc ""
} {*empty path*}

test_assert "Unsigned 64-bit integer preserves integer type and exact value" {
  r JSON.SET u64doc $ {{"v":9223372036854775808,"max":18446744073709551615}}
  set t1 [r JSON.TYPE u64doc $.v]
  set t2 [r JSON.TYPE u64doc $.max]
  set g1 [r JSON.GET u64doc $.v]
  set g2 [r JSON.GET u64doc $.max]
  r DEL u64doc
  if {$t1 ne "integer"} { error "Expected integer for 2^63, got $t1" }
  if {$t2 ne "integer"} { error "Expected integer for UINT64_MAX, got $t2" }
  if {$g1 ne {[9223372036854775808]}} { error "Unexpected value for 2^63: $g1" }
  if {$g2 ne {[18446744073709551615]}} { error "Unexpected value for UINT64_MAX: $g2" }
}

puts "\n=== JSON.NUMINCRBY ==="

test "JSON.NUMINCRBY integer" {
  r JSON.SET numdoc $ {{"count":10,"price":9.99}}
  r JSON.NUMINCRBY numdoc .count 5
} {15}

test "JSON.NUMINCRBY float" {
  r JSON.NUMINCRBY numdoc .price 0.01
} {10.0}

test "JSON.NUMINCRBY negative" {
  r JSON.NUMINCRBY numdoc .count -3
} {12}

puts "\n=== JSON.NUMMULTBY ==="

test "JSON.NUMMULTBY" {
  r JSON.NUMMULTBY numdoc .count 2
} {24}

puts "\n=== JSON.OBJKEYS / JSON.OBJLEN ==="

test "JSON.OBJLEN" {
  r JSON.SET objdoc $ {{"a":1,"b":2,"c":3}}
  r JSON.OBJLEN objdoc .
} {3}

test "JSON.OBJKEYS" {
  r JSON.OBJKEYS objdoc .
} {a b c}

puts "\n=== JSON.CLEAR ==="

test "JSON.CLEAR on array" {
  r JSON.SET cleardoc $ {{"arr":[1,2,3],"num":42}}
  r JSON.CLEAR cleardoc $.arr
} {1}

test "JSON.ARRLEN after clear" {
  r JSON.ARRLEN cleardoc .arr
} {0}

puts "\n=== JSON.TOGGLE ==="

test "JSON.TOGGLE true->false" {
  r JSON.SET togdoc $ {{"flag":true}}
  r JSON.TOGGLE togdoc .flag
} {false}

test "JSON.TOGGLE false->true" {
  r JSON.TOGGLE togdoc .flag
} {true}

puts "\n=== JSON.MGET ==="

test "JSON.MGET multiple keys" {
  r JSON.SET mget1 $ {{"val":1}}
  r JSON.SET mget2 $ {{"val":2}}
  r JSON.MGET mget1 mget2 .val
} {1 2}

puts "\n=== JSON.MSET ==="

test "JSON.MSET multiple keys" {
  r JSON.MSET mset1 $ {{"a":1}} mset2 $ {{"b":2}}
} {OK}

test_assert "JSON.MSET can replace an existing root repeatedly in one command" {
  r JSON.SET mset_repeat $ {{"old":1}}
  r JSON.MSET mset_repeat $ {{"x":1}} mset_repeat .x 2 mset_repeat $ {{"final":3}}
  if {[r JSON.GET mset_repeat .] ne {{"final":3}}} { error "unexpected root after repeated replacement" }
}

test_assert "JSON.MSET rejects an uncreatable path atomically and preserves child-update TTL" {
  r JSON.SET atomic_path $ {{"a":1}}
  r PEXPIRE atomic_path 60000
  set mres [r JSON.MSET atomic_path .a 2 atomic_path .missing.x 3]
  if {$mres ne "(nil)"} { error "expected (nil) for missing intermediate parent, got $mres" }
  if {[r JSON.GET atomic_path .a] != 1} { error "partial MSET" }
  r JSON.MSET atomic_path .a 2 atomic_path .b 4
  if {[r PTTL atomic_path] <= 0 || [r JSON.GET atomic_path .b] != 4} { error "missing TTL or value" }
}

test_assert "JSON.MSET interleaves staged roots and child edits without exposing a failed write" {
  set first "mset\x00a"
  set second "mset\x00b"
  set doc {{"rows":[{"v":1},{"v":2}]}}
  foreach key [list $first $second] {
    r JSON.SET $key $ $doc
    r PEXPIRE $key 60000
  }
  set expires [list [r PEXPIRETIME $first] [r PEXPIRETIME $second]]
  set edits [list $first {$.rows[1,0,1].v} {[1,2]} $second .rows null \
                  $second $ {{"child":[{},{}]}} $first {$.rows[1].v[0]} 3.5 \
                  $second {$.child[*].n} 4]
  set watch [redis_connect 127.0.0.1 $port]
  redis_command $watch WATCH $first $second
  r SET mset_wrong text
  foreach {path json} [list {$..} bad $ bad $ 1] {
    if {![catch {r JSON.SET mset_wrong $path $json} expected] ||
        ![catch {r JSON.MSET {*}$edits mset_wrong $path $json} actual] || $actual ne $expected} {
      error "error precedence mismatch for $path $json"
    }
  }
  redis_command $watch MULTI
  redis_command $watch PING
  set result [redis_command $watch EXEC]
  close $watch
  if {$result ne "PONG" || [r JSON.GET $first] ne $doc || [r JSON.GET $second] ne $doc ||
      [list [r PEXPIRETIME $first] [r PEXPIRETIME $second]] ne $expires} {
    error "failed MSET changed a watched key or its expiry"
  }
  if {[r JSON.MSET {*}$edits] ne "OK" ||
      [r JSON.GET $first] ne {{"rows":[{"v":[1,2]},{"v":[3.5,2]}]}} ||
      [r JSON.GET $second] ne {{"child":[{"n":4},{"n":4}]}}} {
    error "repeated key did not see the previous private document"
  }
  if {[r PEXPIRETIME $first] ne [lindex $expires 0] || [r PTTL $second] != -1} {
    error "only the document whose root was replaced should lose its TTL"
  }
  r DEL $first $second mset_wrong
}

test_assert "JSON.MSET shares one path budget across documents before pruning repeated matches" {
  set member [join [lrepeat 501 0] ,]
  set path [format {$[%s][%s]} $member $member]
  r JSON.SET mset_left $ {[[0]]}
  r JSON.SET mset_right $ {[[0]]}
  # Each path yields 251001 matches of one slot. Together they exceed the 500000 match limit.
  if {[r JSON.MSET mset_left $path 1] ne "OK" ||
      ![catch {r JSON.MSET mset_left $path 2 mset_right $path 3} err] ||
      $err ne "ERR JSONPath evaluation limit exceeded" ||
      [r JSON.GET mset_left] ne {[[1]]} || [r JSON.GET mset_right] ne {[[0]]}} {
    error "per-command match budget or rollback failed"
  }
  r DEL mset_left mset_right
}

test_assert "JSON.SET and JSON.MSET agree on missing leaves and MSET rolls back earlier writes" {
  set doc {{"rows":[{},{}]}}
  set deep "[string repeat {[} 126]1[string repeat {]} 126]"
  foreach prefix {{JSON.SET} {JSON.MSET set_first . 2}} {
    r JSON.SET set_first . 1
    r JSON.SET set_leaf $ $doc
    foreach {path value expected} [list .a.b 1 "(nil)" {$.rows[2]} 1 "ERR array index out of range" \
                                      {$.rows[*].a.b} 1 "ERR wrong static path" \
                                      {$.rows[*].v} $deep "ERR maximum nesting depth exceeded"] {
      set failed [catch {r {*}$prefix set_leaf $path $value} reply]
      if {$failed != [string match "ERR *" $expected] || $reply ne $expected ||
          [r JSON.GET set_first] ne "1" || [r JSON.GET set_leaf] ne $doc} {
        error "$prefix $path returned $reply or partially committed"
      }
    }
    if {[r {*}$prefix set_leaf {$.rows[*].v} 3] ne "OK" || [r JSON.GET set_leaf] ne {{"rows":[{"v":3},{"v":3}]}}} {
      error "$prefix did not insert into all object parents"
    }
  }
  r DEL set_first set_leaf
}

test_assert "JSONPath reply wrappers preserve depth-128 leaves and parser errors have ERR prefix" {
  set nested "[string repeat {[} 128]7[string repeat {]} 128]"
  r JSON.SET depth_reply $ $nested
  if {[r JSON.GET depth_reply $] ne "\[$nested\]"} { error "truncated deep leaf" }
  if {[string first $nested [r JSON.GET depth_reply $ {$.missing}]] == -1} { error "truncated multi-path reply" }
  foreach cmd {{JSON.GET depth_reply {a b}} {JSON.SET depth_reply {$..} 1} {JSON.GET depth_reply $ {$..}}} {
    if {![catch {r {*}$cmd} err] || ![string match "ERR *" $err]} { error "missing ERR prefix: $err" }
  }
}

test_assert "JSON.MSET values correct" {
  set v1 [r JSON.GET mset1 .a]
  set v2 [r JSON.GET mset2 .b]
  if {$v1 != 1} { error "mset1.a = $v1, expected 1" }
  if {$v2 != 2} { error "mset2.b = $v2, expected 2" }
}

puts "\n=== JSON.MERGE ==="

test "JSON.MERGE add new key" {
  r JSON.SET mergedoc $ {{"a":1}}
  r JSON.MERGE mergedoc $ {{"b":2}}
} {OK}

test_assert "JSON.MERGE result" {
  set result [r JSON.GET mergedoc .b]
  if {$result != 2} { error "Expected 2, got $result" }
}

test "JSON.MERGE delete with null" {
  r JSON.MERGE mergedoc $ {{"a":null}}
} {OK}

test "JSON.DEL after merge null" {
  r JSON.GET mergedoc $.a
} {[]}

puts "\n=== JSON.DEBUG ==="

test_assert "JSON.DEBUG MEMORY returns positive number" {
  r JSON.SET debugdoc $ {{"key":"value"}}
  set mem [r JSON.DEBUG MEMORY debugdoc]
  if {$mem <= 0} { error "Expected positive memory, got $mem" }
}

test "JSON.DEBUG HELP returns array" {
  set result [r JSON.DEBUG HELP]
  llength $result
} {4}

puts "\n=== JSON.RESP ==="

test_assert "JSON.RESP returns RESP representation" {
  r JSON.SET respdoc $ {{"key":"value"}}
  set result [r JSON.RESP respdoc .]
  set first [lindex $result 0]
  set lbrace "\{"
  if {$first ne $lbrace} {
    error "Expected first element to be left brace, got $first"
  }
}

puts "\n=== Wrong type errors ==="

test_error "JSON.GET on string key" {
  r SET str_key hello
  r JSON.GET str_key
} {WRONGTYPE*}

test_error "JSON.SET on string key" {
  r JSON.SET str_key $ {{"a":1}}
} {WRONGTYPE*}

puts "\n=== Edge cases ==="

test "JSON.SET empty object" {
  r JSON.SET empty_obj $ {{}}
} {OK}

test "JSON.SET empty array" {
  r JSON.SET empty_arr $ {[]}
} {OK}

test "JSON.SET null value" {
  r JSON.SET null_doc $ null
} {OK}

test "JSON.TYPE null doc" {
  r JSON.TYPE null_doc .
} {null}

test "JSON.SET deeply nested" {
  r JSON.SET deep $ {{"a":{"b":{"c":{"d":42}}}}}
} {OK}

test "JSON.GET deeply nested" {
  r JSON.GET deep .a.b.c.d
} {42}

test "JSON.SET with unicode" {
  r JSON.SET unicode $ {{"emoji":"Hello"}}
} {OK}

puts "\n=== JSONPath wildcard / recursive ==="

test_assert "JSONPath wildcard returns all array elements" {
  r JSON.SET wcdoc $ {{"arr":[1,2,3]}}
  set result [r JSON.GET wcdoc {$.arr[*]}]
  if {$result ne {[1,2,3]}} {
    error "Expected \[1,2,3\], got $result"
  }
}

test_assert "JSONPath recursive descent finds all prices" {
  r JSON.SET storedoc $ {{"store":{"book":[{"price":8.95},{"price":12.99}],"bicycle":{"price":19.95}}}}
  set result [r JSON.GET storedoc {$..price}]
  # Should be an array with 3 prices
  if {[string first "8.95" $result] < 0} {
    error "Expected 8.95 in result: $result"
  }
  if {[string first "12.99" $result] < 0} {
    error "Expected 12.99 in result: $result"
  }
  if {[string first "19.95" $result] < 0} {
    error "Expected 19.95 in result: $result"
  }
}

puts "\n=== JSONPath filter expressions ==="

test_assert "Filter existence check" {
  r JSON.SET filterdoc $ {{"items":[{"name":"a","stock":5},{"name":"b"},{"name":"c","stock":0}]}}
  set result [r JSON.GET filterdoc {$.items[?(@.stock)]}]
  if {[string first "a" $result] < 0} { error "Expected 'a' in result: $result" }
  if {[string first "c" $result] < 0} { error "Expected 'c' in result: $result" }
}

test_assert "Filter equality" {
  r JSON.SET filterdoc2 $ {{"arr":[{"x":1},{"x":2},{"x":3}]}}
  set result [r JSON.GET filterdoc2 {$.arr[?(@.x == 2)]}]
  if {$result ne {[{"x":2}]}} { error "Expected \[{\"x\":2}\], got $result" }
}

test_assert "Filter greater than" {
  set result [r JSON.GET filterdoc2 {$.arr[?(@.x > 1)]}]
  if {[string first "\"x\":2" $result] < 0} { error "Missing x:2 in result: $result" }
  if {[string first "\"x\":3" $result] < 0} { error "Missing x:3 in result: $result" }
}

test_assert "Filter string comparison" {
  r JSON.SET storedoc2 $ {{"store":{"book":[{"category":"reference","price":8.95},{"category":"fiction","price":12.99}]}}}
  set result [r JSON.GET storedoc2 {$.store.book[?(@.category == 'fiction')]}]
  if {[string first "fiction" $result] < 0} { error "Expected fiction in: $result" }
  if {[string first "reference" $result] >= 0} { error "Unexpected reference in: $result" }
}

puts "\n=== JSONPath union syntax ==="

test_assert "Union index" {
  r JSON.SET uniondoc $ {[10,20,30,40,50]}
  set result [r JSON.GET uniondoc {$[0,2,4]}]
  if {$result ne {[10,30,50]}} { error "Expected \[10,30,50\], got $result" }
}

test_assert "Union key" {
  r JSON.SET uniondoc2 $ {{"a":1,"b":2,"c":3}}
  set result [r JSON.GET uniondoc2 {$['a','c']}]
  if {$result ne {[1,3]}} { error "Expected \[1,3\], got $result" }
}

test_assert "Union in chain" {
  r JSON.SET uniondoc3 $ {{"items":[{"name":"x"},{"name":"y"},{"name":"z"}]}}
  set result [r JSON.GET uniondoc3 {$.items[0,2].name}]
  if {$result ne {["x","z"]}} { error "Expected \[\"x\",\"z\"\], got $result" }
}

puts "\n=== RDB persistence ==="

test_assert "Data survives BGSAVE + restart" {
  r DEL persist_test
  r JSON.SET persist_test $ {{"name":"Alice","scores":[10,20,30]}}

  RestartFromRdb BGSAVE

  set name [r JSON.GET persist_test .name]
  set scores [r JSON.ARRLEN persist_test .scores]

  if {$name ne {"Alice"}} {
    error "Name mismatch after restart: $name"
  }
  if {$scores != 3} { error "Scores length=$scores after restart, expected 3" }
}

test_assert "JSON changes survive SHUTDOWN SAVE" {
  r JSON.SET shutdown_doc $ {{"value":42}}
  RestartFromRdb SAVE
  if {[r JSON.GET shutdown_doc .value] ne "42"} { error "Missing shutdown_doc after SHUTDOWN SAVE" }
  r DEL shutdown_doc
}

puts "\n=== Redis 7 ModuleType & Master-Replica PSYNC ==="

test_assert "MEMORY USAGE grows with document size" {
  r JSON.SET mem_small $ {{"a":1}}
  r JSON.SET mem_big $ {{"a":"[string repeat x 4096]","arr":[1,2,3,4,5,6,7,8,9,10]}}
  set m1 [r MEMORY USAGE mem_small]
  set m2 [r MEMORY USAGE mem_big]
  if {$m2 <= $m1} { error "Expected mem_big ($m2) > mem_small ($m1)" }
  r DEL mem_small mem_big
}

test_assert "COPY clones JSON key independently (Redis 7+)" {
  r JSON.SET copy_src $ {{"x":1,"arr":[10,20]}}
  r COPY copy_src copy_dst
  r JSON.NUMINCRBY copy_dst .x 99
  set v_src [r JSON.GET copy_src .x]
  set v_dst [r JSON.GET copy_dst .x]
  if {$v_src != 1 || $v_dst != 100} {
    error "COPY not independent: src=$v_src dst=$v_dst"
  }
  r DEL copy_src copy_dst
}

proc replication_progress {rep_fd start} {
  set primary [r INFO replication]
  set replica [redis_command $rep_fd INFO replication]
  if {![regexp {master_repl_offset:([0-9]+)} $primary _ target] ||
      ![regexp {slave_repl_offset:([0-9]+)} $replica _ applied] ||
      ![regexp {master_link_status:([a-z]+)} $replica _ link]} {
    error "Missing replication progress: primary=$primary replica=$replica"
  }
  return [dict create elapsed_ms [expr {[clock milliseconds] - $start}] link $link primary $target replica $applied]
}

test_assert "Master-Replica PSYNC full sync and live JSON replication" {
  global port module_path

  r JSON.SET rep_pre $ {{"name":"before","n":10,"tags":["a"]}}

  set rep_port [find_free_port]
  catch { r CONFIG SET repl-diskless-sync-delay 0 }
  set rep_fd [StartTestServer json_replica $module_path $rep_port $test_dir --replicaof 127.0.0.1 $port]

  set synced 0
  for {set i 0} {$i < 80} {incr i} {
    set info ""
    if {![catch {set info [redis_command $rep_fd INFO replication]}]} {
      if {[string match "*master_link_status:up*" $info] &&
          [string match "*master_sync_in_progress:0*" $info]} {
        set synced 1
        break
      }
    }
    after 100
  }
  if {!$synced} {
    ShutdownTestServer NOSAVE $rep_port
    error "Replica did not complete PSYNC within timeout"
  }

  set failed [catch {
    set pre_name [redis_command $rep_fd JSON.GET rep_pre .name]
    if {$pre_name ne {"before"}} { error "Full PSYNC mismatch: $pre_name" }

    # Link-up after diskless PSYNC can precede delivery of buffered writes.
    set start [clock milliseconds]
    r JSON.NUMINCRBY rep_pre .n 5
    r JSON.ARRAPPEND rep_pre .tags {"b"}
    r JSON.SET rep_live $ {{"ok":true}}
    set written [replication_progress $rep_fd $start]
    puts "  PSYNC after writes: $written"
    # WAIT must run on the same connection as the writes.
    set acked [r WAIT 1 5000]
    set progress [replication_progress $rep_fd $start]
    puts "  PSYNC before reads: acked=$acked $progress"
    if {$acked != 1 || [dict get $progress link] ne "up" ||
        [dict get $progress replica] < [dict get $written primary]} {
      error "Replica did not catch up: written=($written) acked=$acked progress=($progress)"
    }
    set live_n [redis_command $rep_fd JSON.GET rep_pre .n]
    set live_len [redis_command $rep_fd JSON.ARRLEN rep_pre .tags]
    set live_ok [redis_command $rep_fd JSON.GET rep_live .ok]
    if {$live_n != 15 || $live_len != 2 || $live_ok ne "true"} {
      error "Live replication mismatch: n=$live_n len=$live_len ok=$live_ok ($progress)"
    }

    # Issue #102 #1: unmet NX on compact int array must not cause primary/replica divergence
    r JSON.SET rep_cnt $ {[9007199254740992]}
    set ack1 [r WAIT 1 5000]
    if {$ack1 != 1} { error "WAIT after initial SET returned $ack1" }
    set mem_before [r JSON.DEBUG MEMORY rep_cnt]
    set nx_res [r JSON.SET rep_cnt {$[0]} 7 NX]
    if {$nx_res ne "(nil)"} { error "Expected (nil) for unmet NX, got $nx_res" }
    set mem_after [r JSON.DEBUG MEMORY rep_cnt]
    if {$mem_after != $mem_before} {
      error "Unmet NX altered memory layout: before=$mem_before after=$mem_after"
    }
    r JSON.ARRAPPEND rep_cnt $ 0.5
    r JSON.NUMINCRBY rep_cnt {$[0]} 1
    set ack2 [r WAIT 1 5000]
    if {$ack2 != 1} { error "WAIT after ARRAPPEND/NUMINCRBY returned $ack2" }
    set p_val [r JSON.GET rep_cnt]
    set r_val [redis_command $rep_fd JSON.GET rep_cnt]
    set p_types [r JSON.TYPE rep_cnt {$[*]}]
    set r_types [redis_command $rep_fd JSON.TYPE rep_cnt {$[*]}]
    if {$p_val ne {[9007199254740993,0.5]} || $r_val ne $p_val} {
      error "Primary/replica divergence: primary=$p_val replica=$r_val"
    }
    if {$p_types ne {integer number} || $r_types ne $p_types} {
      error "Primary/replica type divergence: primary=$p_types replica=$r_types"
    }
  } failure]

  ShutdownTestServer NOSAVE $rep_port
  r DEL rep_pre rep_live rep_cnt

  if {$failed} { error $failure }
}

puts "\n=== Phase 1: Safety, Boundaries & Correctness ==="

test_assert "JSON.DEL overlapping recursive path does not crash" {
  r JSON.SET ovdoc $ {{"a":{"b":{"c":1}},"d":[10,20,30]}}
  set n [r JSON.DEL ovdoc {$..*}]
  if {$n < 2} { error "Expected >= 2 deleted top-level items, got $n" }
  # RedisJSON v8.12.0: deleting all root object members deletes the key itself.
  if {[r EXISTS ovdoc] != 0} { error "Expected ovdoc to be deleted when root object becomes empty" }
  set res [r JSON.GET ovdoc $]
  if {$res ne "(nil)"} { error "Expected (nil), got $res" }
}

test_assert "JSON.DEL across multiple arrays deletes correct indices" {
  r JSON.SET multiarr $ {{"a":[0,1,2,3],"b":[10,11,12,13]}}
  set n [r JSON.DEL multiarr {$..[0,2]}]
  if {$n != 4} { error "Expected 4 deleted, got $n" }
  set a [r JSON.GET multiarr .a]
  set b [r JSON.GET multiarr .b]
  if {$a ne {[1,3]} || $b ne {[11,13]}} { error "Unexpected arrays: a=$a b=$b" }
  r DEL multiarr
}

test_assert "Empty string object key set, get, and del" {
  r JSON.SET emptyk $ {{"":1,"a":2}}
  set v [r JSON.GET emptyk {$[""]}]
  if {$v ne {[1]}} { error "Expected \[1\], got $v" }
  r JSON.SET emptyk {$[""]} 99
  set v2 [r JSON.GET emptyk {$[""]}]
  if {$v2 ne {[99]}} { error "Expected \[99\], got $v2" }
  set d [r JSON.DEL emptyk {$[""]}]
  if {$d != 1} { error "Expected 1 deleted, got $d" }
  set v3 [r JSON.GET emptyk {$[""]}]
  if {$v3 ne {[]}} { error "Expected \[\], got $v3" }
  r DEL emptyk
}

test_assert "JSON.MSET atomic rollback on error" {
  r SET mset_str "not_json"
  r DEL mset_atomic_ok
  set caught 0
  if {[catch {r JSON.MSET mset_atomic_ok $ {{"x":1}} mset_str $ {{"y":2}}} err]} {
    set caught 1
  }
  if {!$caught} { error "Expected WRONGTYPE error" }
  if {[r EXISTS mset_atomic_ok] != 0} {
    error "JSON.MSET was not atomic: mset_atomic_ok was created!"
  }
  r DEL mset_str
}

test "JSON.ARRTRIM negative out-of-range stop empties array" {
  r JSON.SET trimneg $ {[1,2,3,4,5]}
  r JSON.ARRTRIM trimneg . -100 -50
} {0}

test "JSON.NUMMULTBY preserves integer type" {
  r JSON.SET multint $ {{"n":7}}
  r JSON.NUMMULTBY multint .n 6
  r JSON.TYPE multint .n
} {integer}

test_error "JSON.NUMINCRBY rejects overflow to Inf" {
  r JSON.SET infdoc $ {{"n":1e308}}
  r JSON.NUMINCRBY infdoc .n 1e308
} {ERR*finite*}

test_error "JSON.NUMMULTBY rejects overflow to Inf" {
  r JSON.NUMMULTBY infdoc .n 10
} {ERR*finite*}

test_error "JSON.SET rejects nesting depth > 128" {
  set deep "[string repeat {[} 130]1[string repeat {]} 130]"
  r JSON.SET toodeep $ $deep
} {ERR*depth*}

puts "\n=== Phase 2: Compact DOM, Hash Delete & Memory Shrink ==="

test_assert "MEMORY USAGE drops significantly after JSON.CLEAR on large array" {
  set items {}
  for {set i 0} {$i < 500} {incr i} { lappend items $i }
  r JSON.SET shrink_arr $ "\[[join $items ,]\]"
  set mem_before [r MEMORY USAGE shrink_arr]
  r JSON.CLEAR shrink_arr $
  set mem_after [r MEMORY USAGE shrink_arr]
  if {$mem_after * 4 >= $mem_before} {
    error "Expected memory to drop >= 4x: before=$mem_before after=$mem_after"
  }
  r DEL shrink_arr
}

test_assert "Large object insert, lookup, delete, and UNLINK" {
  set pairs {}
  for {set i 0} {$i < 200} {incr i} {
    lappend pairs "\"k$i\":\"val_$i\""
  }
  r JSON.SET bigobj $ "\{[join $pairs ,]\}"
  if {[r JSON.OBJLEN bigobj .] != 200} { error "Expected 200 keys" }
  for {set i 0} {$i < 150} {incr i} {
    r JSON.DEL bigobj "$.k$i"
  }
  if {[r JSON.OBJLEN bigobj .] != 50} { error "Expected 50 keys remaining" }
  set v [r JSON.GET bigobj .k199]
  if {$v ne {"val_199"}} { error "Expected \"val_199\", got $v" }
  r UNLINK bigobj
}

puts "\n=== Phase 3: RFC 8259, Zero-Copy GET & Formatting ==="

test "JSON.GET multi-path zero-copy serialization" {
  r JSON.SET mpdoc $ {{"a":1,"b":[2,3],"c":"hi"}}
  r JSON.GET mpdoc $.a $.c
} {{"$.a":[1],"$.c":["hi"]}}

test "JSON.GET independent SPACE formatting" {
  r JSON.GET mpdoc SPACE { } .
} {{"a": 1,"b": [2,3],"c": "hi"}}

test "JSON.GET NOESCAPE option accepted" {
  r JSON.GET mpdoc NOESCAPE $.c
} {["hi"]}

test_error "JSON.SET rejects unescaped control character in string" {
  r JSON.SET badctl $ "\"hello\nworld\""
} {ERR*control*}

puts "\n=== Phase 4: Rich JSONPath Filters, Punctuation Keys & Slices ==="

test "JSONPath compound filter && and ||" {
  r JSON.SET p4doc $ {{"limit":15,"items":[{"name":"Alpha","cat":"a","price":10},{"name":"Beta","cat":"a","price":20},{"name":"Gamma","cat":"b","price":5}]}}
  r JSON.GET p4doc {$.items[?(@.cat == 'a' && @.price > $.limit)].name}
} {["Beta"]}

test "JSONPath filter negation !" {
  r JSON.GET p4doc {$.items[?(!(@.cat == 'a'))].name}
} {["Gamma"]}

test "JSONPath wildcard existence and rejected comparison writes" {
  r JSON.SET wc $ {[{"a":1},{"":5},{},[null],[]]}
  if {![catch {r JSON.DEL wc {$[?(@.* == 5)]}}]} {error "wildcard comparison accepted"}
  if {[r JSON.DEL wc {$[?(@[*])]}] != 3} {error "wrong wildcard deletion count"}
  r JSON.GET wc
} {[{},[]]}

test "JSONPath filter regex =~ case-insensitive" {
  r JSON.GET p4doc {$.items[?(@.name =~ /^alp/i)].name}
} {["Alpha"]}

test "JSONPath filter on scalar array @" {
  r JSON.SET p4arr $ {[1,5,10,15,20]}
  r JSON.GET p4arr {$[?(@ >= 10 && @ < 20)]}
} {[10,15]}

test "JSONPath quoted keys with comma and colon" {
  r JSON.SET p4punct $ {{"a,b":1,"c:d":2}}
  r JSON.GET p4punct {$["a,b"]} {$["c:d"]}
} {{"$[\"a,b\"]":[1],"$[\"c:d\"]":[2]}}

test "JSONPath slice step 0 returns empty array" {
  r JSON.GET p4arr {$[0:5:0]}
} {[]}

test "JSONPath mixed union with spaces" {
  r JSON.GET p4arr {$[ 0 , 2:4 , -1 ]}
} {[1,10,15,20]}

puts "\n=== Phase 5: Large Doc, StringAppend, JSON.DEBUG & AOF/RDB E2E ==="

test_assert "JSON.STRAPPEND SSO to heap growth" {
  r JSON.SET sappend $ {{"s":"a"}}
  for {set i 0} {$i < 20} {incr i} {
    r JSON.STRAPPEND sappend .s {"0123456789"}
  }
  set len [r JSON.STRLEN sappend .s]
  if {$len != 201} { error "Expected len 201, got $len" }
  r DEL sappend
}

test "JSON.DEBUG DEPTH returns nesting depth" {
  r JSON.SET dbgdoc $ {{"a":{"b":[1,2,3]},"c":4}}
  r JSON.DEBUG DEPTH dbgdoc .
} {3}

test "JSON.DEBUG FIELDS returns total field/element count" {
  r JSON.DEBUG FIELDS dbgdoc .
} {6}

test_assert "JSON.DEBUG MEMORY JSONPath returns array" {
  set res [r JSON.DEBUG MEMORY dbgdoc {$}]
  if {[llength $res] != 1 || [lindex $res 0] <= 0} {
    error "Expected 1-element positive array, got $res"
  }
  r DEL dbgdoc
}

test_assert "Large document (~300KB) SET/GET/Filter/BGSAVE/BGREWRITEAOF" {
  set recs {}
  for {set i 0} {$i < 2000} {incr i} {
    lappend recs "\{\"id\":$i,\"name\":\"rec_$i\",\"price\":[expr {($i % 100) + 0.5}],\"active\":true\}"
  }
  set big_json "\{\"records\":\[[join $recs ,]\]\}"
  r JSON.SET largedoc $ $big_json
  if {[r JSON.ARRLEN largedoc .records] != 2000} {
    error "Expected 2000 records"
  }
  set hit [r JSON.GET largedoc {$.records[1999].name}]
  if {$hit ne {["rec_1999"]}} { error "Unexpected rec_1999: $hit" }
  set depth [r JSON.DEBUG DEPTH largedoc .]
  if {$depth != 3} { error "Expected depth 3, got $depth" }

  set filtered [r JSON.GET largedoc {$.records[?(@.id >= 1998)].id}]
  if {$filtered ne {[1998,1999]}} { error "Unexpected filtered: $filtered" }
  SaveSnapshot

  # The first rewrite uses the default preamble. Exercise AofRewriteJson
  # explicitly in the second rewrite, then reload the entire command stream.
  set before [r JSON.GET largedoc .]
  RestartFromRewrittenAof .aof
  if {[r JSON.GET largedoc .] ne $before} { error "Large JSON changed during AOF replay" }
  r DEL largedoc
}

puts "\n=== Phase 6: Precompiled Regex, MERGE Leaf Create & KeySpecs ==="

test_assert "JSON.MERGE creates missing leaf key when parent exists" {
  r JSON.SET mleaf $ {{"user":{"name":"Alice"}}}
  r JSON.MERGE mleaf $.user.profile {{"role":"admin"}}
  set role [r JSON.GET mleaf .user.profile.role]
  if {$role ne {"admin"}} { error "Expected \"admin\", got $role" }
  # Merging null onto a missing leaf key is a no-op
  r JSON.MERGE mleaf $.user.nonexistent null
  r DEL mleaf
}

test_assert "COMMAND INFO KeySpecs for JSON.MGET and JSON.MSET" {
  set mget_info [lindex [r COMMAND INFO JSON.MGET] 0]
  set mset_info [lindex [r COMMAND INFO JSON.MSET] 0]
  # Redis COMMAND INFO fields: [name arity flags firstkey lastkey step ...]
  if {[lindex $mget_info 3] != 1 || [lindex $mget_info 4] != -2 || [lindex $mget_info 5] != 1} {
    error "Unexpected JSON.MGET keyspec: $mget_info"
  }
  if {[lindex $mset_info 3] != 1 || [lindex $mset_info 4] != -1 || [lindex $mset_info 5] != 3} {
    error "Unexpected JSON.MSET keyspec: $mset_info"
  }
}

puts "\n=== Phase 8: RFC 9535 JSONPath Functions ==="

test "JSONPath length() on array and string" {
  r JSON.SET fn_doc $ {{"items":[{"name":"hi","tags":["a","b","c"]},{"name":"hello redis","tags":["x"]},{"name":"redis","tags":[]}]}}
  r JSON.GET fn_doc {$.items[?(length(@.tags) >= 2)].name}
} {["hi"]}

test "JSONPath count() with wildcard" {
  r JSON.GET fn_doc {$.items[?(count(@.tags[*]) == 1)].name}
} {["hello redis"]}

test "JSONPath match() vs search()" {
  set m [r JSON.GET fn_doc {$.items[?(match(@.name, 'redis'))].name}]
  set s [r JSON.GET fn_doc {$.items[?(search(@.name, 'redis'))].name}]
  r DEL fn_doc
  list $m $s
} {{["redis"]} {["hello redis","redis"]}}

puts "\n=== Code Review Hardening & Extended Edge Cases ==="

test_assert "JSON.CLEAR overlapping recursive path does not crash" {
  r JSON.SET clr_ov $ {{"a":[1,2,{"b":[3,4]}],"c":{"d":5}}}
  set n [r JSON.CLEAR clr_ov {$..*}]
  if {$n < 2} { error "Expected >= 2 cleared, got $n" }
  set res [r JSON.GET clr_ov $]
  if {$res ne {[{"a":[],"c":{}}]}} { error "Unexpected after clear: $res" }
  r DEL clr_ov
}

test_assert "JSON.ARRTRIM and JSON.ARRPOP on nested arrays recursive path" {
  r JSON.SET nest_arr $ {[[1,2,3],[4,5,6]]}
  r JSON.ARRPOP nest_arr {$..*}
  set after_pop [r JSON.GET nest_arr $]
  if {$after_pop ne {[[[1,2],[4,5]]]}} { error "Unexpected after recursive pop: $after_pop" }
  r JSON.SET nest_arr $ {[[1,2,3],[4,5,6]]}
  r JSON.ARRTRIM nest_arr {$..*} 1 0
  set after_trim [r JSON.GET nest_arr $]
  if {$after_trim ne {[[[],[]]]}} { error "Unexpected after recursive trim: $after_trim" }
  r DEL nest_arr
}

test_assert "JSON.TOGGLE on duplicate union path does not crash" {
  r JSON.SET dup_tog $ {{"flag":true}}
  set res [r JSON.TOGGLE dup_tog {$['flag','flag']}]
  if {$res ne {0 0}} { error "Expected {0 0}, got $res" }
  r DEL dup_tog
}

test_assert "JSON.MERGE strips null keys on new root and new leaf (RFC 7396)" {
  r DEL rfc_root
  r JSON.MERGE rfc_root $ {{"a":1,"b":null,"nested":{"x":2,"y":null}}}
  set r1 [r JSON.GET rfc_root $]
  if {$r1 ne {[{"a":1,"nested":{"x":2}}]}} { error "Null not stripped on new root: $r1" }
  r JSON.MERGE rfc_root $.new_leaf {{"k":10,"drop":null}}
  set r2 [r JSON.GET rfc_root $.new_leaf]
  if {$r2 ne {[{"k":10}]}} { error "Null not stripped on new leaf: $r2" }
  r DEL rfc_root
}

test_error "JSON.SET rejects combined depth > 128" {
  set lb [format %c 123]
  set rb [format %c 125]
  set base "[string repeat "${lb}\"a\":" 80]1[string repeat $rb 80]"
  set graft "[string repeat {[} 60]1[string repeat {]} 60]"
  r JSON.SET depth_guard $ $base
  set p "\$[string repeat {.a} 80]"
  r JSON.SET depth_guard $p $graft
} {ERR*depth*}

test_assert "JSON.MSET rejects excessive combined depth before committing repeated keys" {
  set doc "[string repeat {[} 80]1[string repeat {]} 80]"
  set path "\$[string repeat {[0]} 80]"
  set graft "[string repeat {[} 49]2[string repeat {]} 49]"
  r JSON.SET mset_guard $ $doc
  r JSON.SET mset_other $ 7
  foreach cmd [list [list JSON.MSET mset_other $ 8 mset_guard $path $graft] \
                    [list JSON.MSET mset_other $ $doc mset_other $path $graft]] {
    if {![catch {r {*}$cmd} err] || ![string match "ERR *depth*" $err]} { error "depth not rejected: $err" }
  }
  r DEBUG RELOAD
  if {[r JSON.GET mset_other .] ne "7" || [r JSON.GET mset_guard .] ne $doc} { error "partial MSET" }
  r JSON.MSET mset_guard $path "[string repeat {[} 48]2[string repeat {]} 48]"
  r DEBUG RELOAD
  if {[string first 2 [r JSON.GET mset_guard .]] < 0} { error "legal boundary did not survive reload" }
}

test "JSONPath grouped OR without outer parens and bare filter" {
  r JSON.SET grp_flt $ {[{"a":1,"b":0},{"a":0,"b":2},{"a":0,"b":0}]}
  set r1 [r JSON.GET grp_flt {$[?(@.a == 1) || (@.b == 2)]}]
  set r2 [r JSON.GET grp_flt {$[?@.a == 1]}]
  r DEL grp_flt
  list $r1 $r2
} {{[{"a":1,"b":0},{"a":0,"b":2}]} {[{"a":1,"b":0}]}}

test_assert "JSON.MGET mixed existing, missing, and wrong-type keys" {
  r JSON.SET mg_ok $ {{"v":42}}
  r SET mg_str "plain"
  r DEL mg_missing
  set res [r JSON.MGET mg_ok mg_missing mg_str $.v]
  r DEL mg_ok mg_str
  if {$res ne [list {[42]} (nil) (nil)]} { error "Unexpected MGET mixed: $res" }
}

test_assert "JSON.ARRINSERT negative index and multiple values in JSONPath mode" {
  r JSON.SET ains $ {{"a":[1,4],"b":[10,40]}}
  set res [r JSON.ARRINSERT ains {$.*} -1 2 3]
  set ga [r JSON.GET ains .a]
  set gb [r JSON.GET ains .b]
  r DEL ains
  if {$res ne {4 4} || $ga ne {[1,2,3,4]} || $gb ne {[10,2,3,40]}} {
    error "Unexpected ARRINSERT: res=$res a=$ga b=$gb"
  }
}

puts "\n=== Extreme Scenarios & Stress Tests ==="

test_error "JSONPath rejects > 128 segments" {
  r JSON.SET seg_doc $ {{"a":1}}
  set long_p "\$[string repeat {.a} 140]"
  r JSON.GET seg_doc $long_p
} {*too many segments*}

test_error "JSONPath rejects deeply nested filter parens" {
  set lp [string repeat "(" 45]
  set rp [string repeat ")" 45]
  set deep_f "\$\[?${lp}@.a==1${rp}\]"
  r JSON.GET seg_doc $deep_f
} {*deeply*}

test_error "JSON.ARRINSERT rejects combined depth > 128" {
  set base "[string repeat {[} 80]1[string repeat {]} 80]"
  set graft "[string repeat {[} 60]1[string repeat {]} 60]"
  r JSON.SET arr_depth $ $base
  set p "\$[string repeat {[0]} 79]"
  r JSON.ARRINSERT arr_depth $p 0 $graft
} {ERR*depth*}

test_assert "500-op mixed mutation churn maintains memory stability" {
  r JSON.SET churn $ {{"cnt":0,"arr":[1,2,3],"s":"init","flag":true,"obj":{}}}
  for {set i 0} {$i < 100} {incr i} {
    r JSON.NUMINCRBY churn .cnt 1
    r JSON.ARRAPPEND churn .arr $i
    r JSON.ARRTRIM churn .arr -10 -1
    r JSON.SET churn "$.obj.k[expr {$i % 20}]" $i
    r JSON.TOGGLE churn .flag
  }
  if {[r JSON.GET churn .cnt] != 100} { error "Expected cnt=100" }
  if {[r JSON.ARRLEN churn .arr] != 10} { error "Expected arr len=10" }
  if {[r JSON.OBJLEN churn .obj] != 20} { error "Expected obj len=20" }
  r DEL churn seg_doc arr_depth
}

test_assert "1.5MB document SET/GET/Filter/BGSAVE + restart recovery" {
  set recs {}
  for {set i 0} {$i < 10000} {incr i} {
    lappend recs "\{\"id\":$i,\"title\":\"item_$i\",\"score\":[expr {($i % 500) + 0.5}],\"tags\":\[\"a\",\"b\"\]\}"
  }
  set big "\{\"records\":\[[join $recs ,]\]\}"
  r JSON.SET megadoc $ $big
  if {[r JSON.ARRLEN megadoc .records] != 10000} { error "Expected 10000 records" }
  set filtered [r JSON.GET megadoc {$.records[?(@.id >= 9995 && length(@.tags) == 2)].id}]
  if {$filtered ne {[9995,9996,9997,9998,9999]}} { error "Unexpected filtered: $filtered" }
  set before [r JSON.GET megadoc .]
  RestartFromRdb BGSAVE
  if {[r JSON.GET megadoc .] ne $before} { error "Large JSON changed during RDB replay" }
  r DEL megadoc
}

puts "\n=== Coverage Hardening: JSON.RESP & Command Edge Branches ==="

test_assert "JSON.RESP covers all JSON types (null/bool/int/uint64/double/string/typed arrays/object)" {
  r DEL resp_all
  r JSON.SET resp_all $ {{"n":null,"bt":true,"bf":false,"i":-42,"u":18446744073709551615,"f":3.5,"s":"hi","ia":[1,2,3],"da":[1.5,2.5],"ma":[1,"a",true,null],"o":{"k":"v"}}}
  set r_root [r JSON.RESP resp_all]
  if {[lindex $r_root 0] ne "\x7b"} { error "expected object marker, got: $r_root" }
  set r_path [r JSON.RESP resp_all {$.ia}]
  if {[llength $r_path] != 1} { error "expected 1 element for JSONPath $.ia, got: $r_path" }
  set r_da [r JSON.RESP resp_all .da]
  if {[lindex $r_da 0] ne "\x5b"} { error "expected array marker, got: $r_da" }
  set r_ma [r JSON.RESP resp_all .ma]
  if {[lindex $r_ma 0] ne "\x5b"} { error "expected array marker, got: $r_ma" }
  set r_u [r JSON.RESP resp_all .u]
  if {$r_u ne "18446744073709551615"} { error "expected uint64 string, got: $r_u" }
  set r_bt [r JSON.RESP resp_all .bt]
  set r_bf [r JSON.RESP resp_all .bf]
  if {$r_bt ne "true" || $r_bf ne "false"} { error "expected true/false, got $r_bt / $r_bf" }
  set r_miss [r JSON.RESP resp_nonexistent]
  if {$r_miss ne "(nil)"} { error "expected nil for missing key, got: $r_miss" }
  r DEL resp_all
}

test_error "JSON.RESP wrong arity" {
  r JSON.RESP
} {ERR*wrong*}

test_error "JSON.RESP on non-JSON key returns WRONGTYPE" {
  r SET resp_str "plain"
  r JSON.RESP resp_str
} {WRONGTYPE*}

test_assert "JSON.ARRAPPEND / ARRINDEX / NUMINCRBY / NUMMULTBY / STRAPPEND edge branches" {
  r DEL edge_doc
  r JSON.SET edge_doc $ {{"a":[1,2,3],"d":[1.5,2.5],"m":["x",true,null,10],"n":10,"f":2.5,"s":"abc","notarr":123,"notnum":"str"}}

  # ARRAPPEND onto int-packed array with mixed type (triggers promotion), double-packed array, and non-array path
  set l1 [r JSON.ARRAPPEND edge_doc {$.a} 4 {"str"}]
  if {$l1 ne "5"} { error "expected len 5, got $l1" }
  set l2 [r JSON.ARRAPPEND edge_doc {$.d} 3.5]
  if {$l2 ne "3"} { error "expected len 3, got $l2" }
  set l3 [r JSON.ARRAPPEND edge_doc {$.notarr} 1]
  if {$l3 ne "(nil)"} { error "expected nil for non-array JSONPath append, got $l3" }

  # ARRINDEX with negative start/stop, out-of-range, non-array, and typed arrays
  set i1 [r JSON.ARRINDEX edge_doc {$.d} 2.5 -2 -1]
  if {$i1 ne "1"} { error "expected index 1, got $i1" }
  set i2 [r JSON.ARRINDEX edge_doc {$.d} 99.0 0 100]
  if {$i2 ne "-1"} { error "expected -1, got $i2" }
  set i3 [r JSON.ARRINDEX edge_doc {$.m} null 0 4]
  if {$i3 ne "2"} { error "expected index 2, got $i3" }
  set i4 [r JSON.ARRINDEX edge_doc {$.notarr} 1]
  if {$i4 ne "(nil)"} { error "expected nil for non-array JSONPath arrindex, got $i4" }

  # NUMINCRBY / NUMMULTBY on int, float, non-number (JSONPath returns null), and legacy path error
  set ni1 [r JSON.NUMINCRBY edge_doc {$.n} 2.5]
  if {$ni1 ne {[12.5]}} { error "expected \[12.5\], got $ni1" }
  set ni2 [r JSON.NUMINCRBY edge_doc {$.notnum} 1]
  if {$ni2 ne {[null]}} { error "expected \[null\], got $ni2" }
  set nm1 [r JSON.NUMMULTBY edge_doc {$.f} 4]
  if {$nm1 ne {[10]} && $nm1 ne {[10.0]}} { error "expected \[10\] or \[10.0\], got $nm1" }
  set nm2 [r JSON.NUMMULTBY edge_doc {$.notnum} 2]
  if {$nm2 ne {[null]}} { error "expected \[null\], got $nm2" }

  # STRAPPEND on JSONPath non-string returns null, on string returns new length
  set sa1 [r JSON.STRAPPEND edge_doc {$.s} {"def"}]
  if {$sa1 ne "6"} { error "expected 6, got $sa1" }
  set sa2 [r JSON.STRAPPEND edge_doc {$.n} {"x"}]
  if {$sa2 ne "(nil)"} { error "expected nil, got $sa2" }

  r DEL edge_doc resp_str
}

test_error "JSON.NUMINCRBY rejects NaN/Inf and overflow" {
  r JSON.SET num_err $ {{"v":1e308}}
  r JSON.NUMINCRBY num_err .v 1e308
} {ERR*}

test_error "JSON.NUMMULTBY rejects overflow" {
  r JSON.SET num_err2 $ {{"v":1e308}}
  r JSON.NUMMULTBY num_err2 .v 10
} {ERR*}

test_error "JSON.ARRINDEX rejects invalid start index" {
  r JSON.SET arr_err $ {[1,2,3]}
  r JSON.ARRINDEX arr_err $ 1 notanint
} {ERR*}

test_error "JSON.ARRAPPEND rejects invalid JSON value" {
  r JSON.ARRAPPEND arr_err $ {not_valid_json}
} {ERR*}

r DEL num_err num_err2 arr_err

puts "\n=== Phase 81: CompactObj / InlineArray Recursive Mutation Safety ==="

test_assert "JSON.DEL recursive path on nested CompactObj (no UAF on unpack)" {
  r JSON.SET uaf_obj $ {{"x":1,"b":{"x":2,"c":{"x":3}}}}
  set n [r JSON.DEL uaf_obj {$..x}]
  if {$n != 3} { error "expected 3 deletions, got $n" }
  set res [r JSON.GET uaf_obj $]
  if {$res ne {[{"b":{"c":{}}}]}} { error "unexpected result: $res" }
  r DEL uaf_obj
}

test_assert "JSON.DEL recursive path on nested InlineArray (no UAF on unpack)" {
  r JSON.SET uaf_arr $ {[1,[2,3],[4,[5,6]]]}
  set n [r JSON.DEL uaf_arr {$..[0]}]
  if {$n != 4} { error "expected 4 deletions, got $n" }
  set res [r JSON.GET uaf_arr $]
  if {$res ne {[[[3],[[6]]]]}} { error "unexpected result: $res" }
  r DEL uaf_arr
}

test_assert "JSON.ARRAPPEND and ARRINSERT recursive path on nested InlineArray (no UAF)" {
  r JSON.SET uaf_nest $ {[[[1]]]}
  set app [r JSON.ARRAPPEND uaf_nest {$..*} 2]
  if {[llength $app] != 3} { error "expected 3 replies, got $app" }
  r JSON.SET uaf_nest2 $ {[[[1]]]}
  set ins [r JSON.ARRINSERT uaf_nest2 {$..*} 0 99]
  if {[llength $ins] != 3} { error "expected 3 replies, got $ins" }
  r DEL uaf_nest uaf_nest2
}

test_assert "JSON.SET TryCreateAtLeafKey recursive path on nested CompactObj (no UAF)" {
  r JSON.SET uaf_leaf $ {{"a":{"b":{"c":1}}}}
  r JSON.SET uaf_leaf {$..*.new_key} 42
  set res [r JSON.GET uaf_leaf {$..new_key}]
  if {$res ne {[42,42]}} { error "expected [42,42], got $res" }
  r DEL uaf_leaf
}

# ============================================================
test_assert "Restart native to COMPAT to native with a mixed snapshot" {
  r JSON.SET native $ {{"n":1}}
  r PEXPIRE native 90000
  foreach mode {yes no yes} {
    r SAVE
    ShutdownTestServer NOSAVE
    set redis_fd [start_redis $module_path $port --geminijson.compat-mode $mode]
    if {[r TYPE native] ne "GmJsonDo-" || [r PTTL native] <= 0} {error "native type or TTL lost"}
    if {![r EXISTS compat]} {
      if {[r JSON.GET native] ne {{"n":1}}} {error "bad native import"}
      r JSON.MSET native $.n 2 compat $ {{"n":3}}
    } elseif {[r JSON.GET compat] ne {{"n":3}} || [r JSON.GET native] ne {{"n":2}}} {
      error "bad mixed snapshot"
    }
    if {[r TYPE compat] ne "ReJSON-RL"} {error "compat type lost"}
  }
}

# ============================================================
puts "\n=== Issue #102 Batch A: Numeric Representation & Precision ==="

test_assert "Issue #102 #2: Mixed array element types survive COPY, MSET, RDB (native & COMPAT), and pure AOF rewrite" {
  # Previous test ended in COMPAT mode; create a COMPAT-encoded key first and assert its TYPE.
  r JSON.SET mixobj_compat $ {{"a":[9007199254740992,2],"b":0}}
  r JSON.SET mixobj_compat {$.a[1]} 0.5
  if {[r TYPE mixobj_compat] ne "ReJSON-RL"} {
    error "Expected ReJSON-RL encoding for mixobj_compat, got [r TYPE mixobj_compat]"
  }
  if {[r JSON.GET mixobj_compat {$.a}] ne {[[9007199254740992,0.5]]}} {
    error "Unexpected initial mixed array: [r JSON.GET mixobj_compat {$.a}]"
  }
  r COPY mixobj_compat mixcopy
  if {[r JSON.GET mixcopy] ne {{"a":[9007199254740992,0.5],"b":0}}} {
    error "COPY altered element types: [r JSON.GET mixcopy]"
  }
  if {[r JSON.TYPE mixcopy {$.a[*]}] ne {integer number}} {
    error "COPY altered JSON.TYPE: [r JSON.TYPE mixcopy {$.a[*]}]"
  }
  r JSON.MSET mixobj_compat {$.b} 1
  if {[r JSON.GET mixobj_compat] ne {{"a":[9007199254740992,0.5],"b":1}}} {
    error "Unrelated MSET altered element types: [r JSON.GET mixobj_compat]"
  }
  if {[r JSON.TYPE mixobj_compat {$.a[*]}] ne {integer number}} {
    error "Unrelated MSET altered JSON.TYPE: [r JSON.TYPE mixobj_compat {$.a[*]}]"
  }

  # Restart in native mode, create a native GmJsonDo- key, and round-trip BOTH encodings through RDB
  r SAVE
  ShutdownTestServer NOSAVE
  set redis_fd [start_redis $module_path $port]
  r JSON.SET mixobj_native $ {{"a":[9007199254740992,2],"b":0}}
  r JSON.SET mixobj_native {$.a[1]} 0.5
  if {[r TYPE mixobj_native] ne "GmJsonDo-"} {
    error "Expected GmJsonDo- encoding for mixobj_native, got [r TYPE mixobj_native]"
  }
  if {[r TYPE mixobj_compat] ne "ReJSON-RL"} {
    error "Expected ReJSON-RL encoding preserved for mixobj_compat, got [r TYPE mixobj_compat]"
  }

  foreach mode {no yes} {
    r SAVE
    ShutdownTestServer NOSAVE
    set redis_fd [start_redis $module_path $port --geminijson.compat-mode $mode]
    if {[r TYPE mixobj_native] ne "GmJsonDo-" || [r TYPE mixobj_compat] ne "ReJSON-RL"} {
      error "Encoding changed across RDB ($mode): native=[r TYPE mixobj_native] compat=[r TYPE mixobj_compat]"
    }
    foreach k {mixobj_native mixobj_compat} {
      if {[r JSON.GET $k {$.a}] ne {[[9007199254740992,0.5]]}} {
        error "RDB ($mode) altered $k: [r JSON.GET $k {$.a}]"
      }
      if {[r JSON.TYPE $k {$.a[*]}] ne {integer number}} {
        error "RDB ($mode) altered types on $k: [r JSON.TYPE $k {$.a[*]}]"
      }
    }
  }

  # Verify post-restore arithmetic preserves exact integer increment on both encodings
  foreach k {mixobj_native mixobj_compat} {
    set inc [r JSON.NUMINCRBY $k {$.a[0]} 1]
    if {$inc ne {[9007199254740993]}} {
      error "Post-restore NUMINCRBY on $k lost precision: $inc"
    }
  }

  # Pure command AOF rewrite + incremental AOF restart on isolated instance
  set aof_port [find_free_port]
  set aof_dir "$test_dir/gemini_json_aof_test_$aof_port"
  file mkdir $aof_dir
  set aof_fd [StartTestServer json_aof $module_path $aof_port $aof_dir --save "" \
    --appendonly yes --appendfsync always --aof-use-rdb-preamble no]
  # Incremental AOF with unmet NX + ARRAPPEND + NUMINCRBY (#1)
  redis_command $aof_fd JSON.SET aof_cnt $ {[9007199254740992]}
  redis_command $aof_fd JSON.SET aof_cnt {$[0]} 7 NX
  redis_command $aof_fd JSON.ARRAPPEND aof_cnt $ 0.5
  redis_command $aof_fd JSON.NUMINCRBY aof_cnt {$[0]} 1
  # Mixed array for pure-command AOF rewrite (#2)
  redis_command $aof_fd JSON.SET aof_mix $ {[9007199254740992,2]}
  redis_command $aof_fd JSON.SET aof_mix {$[1]} 0.5
  # Restart without rewrite first (incremental AOF replay)
  set aof_fd [RestartTestServer $aof_port]
  set got_cnt [redis_command $aof_fd JSON.GET aof_cnt]
  if {$got_cnt ne {[9007199254740993,0.5]}} {
    error "Incremental AOF replay mismatch: $got_cnt"
  }
  set got_mix [redis_command $aof_fd JSON.GET aof_mix]
  if {$got_mix ne {[9007199254740992,0.5]}} {
    error "Incremental AOF mix mismatch: $got_mix"
  }
  # Now BGREWRITEAOF with aof-use-rdb-preamble no, verify rewrite actually completed, and restart
  RewriteAof $aof_fd 6000
  set base [ActiveAofBase $aof_dir]
  if {[file extension $base] ne ".aof"} { error "Expected a command-based AOF, got $base" }
  set aof_fd [RestartTestServer $aof_port]
  set rw_mix [redis_command $aof_fd JSON.GET aof_mix]
  set rw_types [redis_command $aof_fd JSON.TYPE aof_mix {$[*]}]
  set rw_inc [redis_command $aof_fd JSON.NUMINCRBY aof_mix {$[0]} 1]
  if {$rw_mix ne {[9007199254740992,0.5]} || $rw_types ne {integer number} || $rw_inc ne {[9007199254740993]}} {
    error "Pure AOF rewrite mismatch: val=$rw_mix types=$rw_types inc=$rw_inc"
  }
  ShutdownTestServer NOSAVE $aof_port
  file delete -force $aof_dir
  r DEL mixobj_compat mixobj_native mixcopy
}

test_assert "Issue #102 #3: JSONPath uint64 filter and JSON.DEL do not delete adjacent IDs" {
  r JSON.SET ids $ {[9223372036854775808,9223372036854775809,18446744073709551614,18446744073709551615]}
  set f1 [r JSON.GET ids {$[?(@ == 9223372036854775809)]}]
  if {$f1 ne {[9223372036854775809]}} { error "Expected only 2^63+1, got $f1" }
  set d1 [r JSON.DEL ids {$[?(@ == 9223372036854775809)]}]
  if {$d1 != 1} { error "Expected 1 deleted, got $d1" }
  set d2 [r JSON.DEL ids {$[?(@ == 18446744073709551615)]}]
  if {$d2 != 1} { error "Expected 1 deleted for UINT64_MAX, got $d2" }
  set rem [r JSON.GET ids]
  if {$rem ne {[9223372036854775808,18446744073709551614]}} {
    error "Unexpected remaining IDs: $rem"
  }
  r DEL ids
}

test_assert "Issue #102 #4: Unsigned integer NUMINCRBY and NUMMULTBY preserve exact values and types" {
  r JSON.SET u1 $ 9223372036854775809
  set r1 [r JSON.NUMINCRBY u1 $ 0]
  if {$r1 ne {[9223372036854775809]} || [r JSON.TYPE u1 $] ne {integer}} {
    error "NUMINCRBY +0 broke uint64: reply=$r1 type=[r JSON.TYPE u1 $]"
  }
  set r2 [r JSON.NUMINCRBY u1 $ -2]
  if {$r2 ne {[9223372036854775807]} || [r JSON.TYPE u1 $] ne {integer}} {
    error "NUMINCRBY across INT64_MAX downward failed: reply=$r2 type=[r JSON.TYPE u1 $]"
  }
  set r3 [r JSON.NUMINCRBY u1 $ 2]
  if {$r3 ne {[9223372036854775809]} || [r JSON.TYPE u1 $] ne {integer}} {
    error "NUMINCRBY across INT64_MAX upward failed: reply=$r3 type=[r JSON.TYPE u1 $]"
  }

  r JSON.SET u2 $ 18446744073709551615
  set m1 [r JSON.NUMMULTBY u2 $ 1]
  if {$m1 ne {[18446744073709551615]} || [r JSON.TYPE u2 $] ne {integer}} {
    error "NUMMULTBY *1 broke UINT64_MAX: reply=$m1 type=[r JSON.TYPE u2 $]"
  }
  set m2 [r JSON.NUMMULTBY u2 $ 0]
  if {$m2 ne {[0]} || [r JSON.TYPE u2 $] ne {integer}} {
    error "NUMMULTBY *0 failed: reply=$m2 type=[r JSON.TYPE u2 $]"
  }

  # Multi-target with mixed signed/unsigned
  r JSON.SET u3 $ {[9223372036854775807,9223372036854775809]}
  set mt [r JSON.NUMINCRBY u3 {$[*]} 1]
  if {$mt ne {[9223372036854775808,9223372036854775810]}} {
    error "Multi-target NUMINCRBY failed: $mt"
  }
  if {[r JSON.TYPE u3 {$[*]}] ne {integer integer}} {
    error "Multi-target NUMINCRBY types: [r JSON.TYPE u3 {$[*]}]"
  }
  r DEL u1 u2 u3
}

test_assert "Issue #102 #9: JSON.ARRINDEX exact integer comparison matches on compact and boxed double arrays" {
  r JSON.SET arridx_d $ {[9007199254740992.0]}
  set c_miss [r JSON.ARRINDEX arridx_d $ 9007199254740993]
  set c_hit [r JSON.ARRINDEX arridx_d $ 9007199254740992]
  if {$c_miss ne {-1} || $c_hit ne {0}} {
    error "Compact double array ARRINDEX mismatch: miss=$c_miss hit=$c_hit"
  }
  # Force boxed representation by setting index 0 to the same double value
  r JSON.SET arridx_d {$[0]} 9007199254740992.0
  set b_miss [r JSON.ARRINDEX arridx_d $ 9007199254740993]
  set b_hit [r JSON.ARRINDEX arridx_d $ 9007199254740992]
  if {$b_miss ne $c_miss || $b_hit ne $c_hit} {
    error "Boxed vs compact ARRINDEX mismatch: compact=($c_miss,$c_hit) boxed=($b_miss,$b_hit)"
  }
  # Unsigned integer > 2^63 against double array
  r JSON.SET arridx_u $ {[9223372036854775808.0]}
  set u_miss [r JSON.ARRINDEX arridx_u $ 9223372036854775809]
  set u_hit [r JSON.ARRINDEX arridx_u $ 9223372036854775808]
  if {$u_miss ne {-1} || $u_hit ne {0}} {
    error "Unsigned ARRINDEX on compact double array failed: miss=$u_miss hit=$u_hit"
  }
  r DEL arridx_d arridx_u
}

# ============================================================
puts "\n=== Issue #102 Batch B: TTL, Regex NUL, MERGE Null, WATCH ==="

test_assert "Issue #102 #5: Root scalar NUMINCRBY, NUMMULTBY, and TOGGLE preserve absolute expiration" {
  foreach path_syntax {{$} {.}} {
    r JSON.SET ttl_n $ 3
    r PEXPIRE ttl_n 60000
    set exp0 [r PEXPIRETIME ttl_n]
    if {$exp0 <= 0} { error "Expected positive PEXPIRETIME, got $exp0" }
    r JSON.NUMINCRBY ttl_n $path_syntax 1
    set exp1 [r PEXPIRETIME ttl_n]
    if {$exp1 != $exp0} { error "NUMINCRBY ($path_syntax) changed PEXPIRETIME: $exp0 -> $exp1" }
    r JSON.NUMMULTBY ttl_n $path_syntax 5
    set exp2 [r PEXPIRETIME ttl_n]
    if {$exp2 != $exp0} { error "NUMMULTBY ($path_syntax) changed PEXPIRETIME: $exp0 -> $exp2" }
    if {[r JSON.GET ttl_n] ne "20"} { error "Unexpected root scalar value: [r JSON.GET ttl_n]" }

    r JSON.SET ttl_b $ true
    r PEXPIRE ttl_b 60000
    set bexp0 [r PEXPIRETIME ttl_b]
    r JSON.TOGGLE ttl_b $path_syntax
    set bexp1 [r PEXPIRETIME ttl_b]
    if {$bexp1 != $bexp0} { error "TOGGLE ($path_syntax) changed PEXPIRETIME: $bexp0 -> $bexp1" }
    if {[r JSON.GET ttl_b] ne "false"} { error "Unexpected toggled root bool: [r JSON.GET ttl_b]" }
  }
  # Subpath sanity check
  r JSON.SET ttl_sub $ {{"n":3,"b":true}}
  r PEXPIRE ttl_sub 60000
  set sexp0 [r PEXPIRETIME ttl_sub]
  r JSON.NUMINCRBY ttl_sub {$.n} 2
  r JSON.NUMMULTBY ttl_sub {$.n} 3
  r JSON.TOGGLE ttl_sub {$.b}
  set sexp1 [r PEXPIRETIME ttl_sub]
  if {$sexp1 != $sexp0} { error "Subpath ops changed PEXPIRETIME: $sexp0 -> $sexp1" }
  r DEL ttl_n ttl_b ttl_sub
}

test_assert "Issue #102 #6: Regex filter handles embedded U+0000 without mis-selecting write targets" {
  r JSON.SET re_nul $ {["a","a\u0000b","b"]}
  set m [r JSON.GET re_nul {$[?(match(@,"a"))]}]
  if {$m ne {["a"]}} { error "match(@,\"a\") mis-selected: $m" }
  set s [r JSON.GET re_nul {$[?(search(@,"b"))]}]
  if {$s ne {["a\u0000b","b"]}} { error "search(@,\"b\") missed embedded NUL: $s" }
  set op [r JSON.GET re_nul {$[?(@ =~ /a$/)]}]
  if {$op ne {["a"]}} { error "=~ /a$/ mis-selected: $op" }
  set deln [r JSON.DEL re_nul {$[?(match(@,"a"))]}]
  if {$deln != 1} { error "Expected 1 deleted, got $deln" }
  set rem [r JSON.GET re_nul]
  if {$rem ne {["a\u0000b","b"]}} { error "Unexpected remaining elements after DEL: $rem" }
  r DEL re_nul
}

test_assert "Issue #102 #7: JSON.MERGE strips nested nulls on new sub-objects while preserving array nulls" {
  r JSON.SET m7 $ {{}}
  r JSON.MERGE m7 $ {{"new":{"drop":null,"nested":{"gone":null,"keep":2},"arr":[1,null,{"k":null}],"v":1}}}
  set got [r JSON.GET m7]
  set expect {{"new":{"nested":{"keep":2},"arr":[1,null,{"k":null}],"v":1}}}
  if {$got ne $expect} { error "Expected $expect, got $got" }

  # Multi-target: one has sub-object, one does not; shared patch must not be mutated
  r JSON.SET m7m $ {{"t1":{"sub":{"old":1,"drop":9}},"t2":{}}}
  r JSON.MERGE m7m {$.*} {{"sub":{"drop":null,"v":2}}}
  set gotm [r JSON.GET m7m]
  set expectm {{"t1":{"sub":{"old":1,"v":2}},"t2":{"sub":{"v":2}}}}
  if {$gotm ne $expectm} { error "Multi-target MERGE mismatch: got $gotm" }
  r DEL m7 m7m
}

test_assert "Issue #102 #10: No-op write commands do not invalidate WATCH, real mutations do" {
  r JSON.SET watched $ {{"a":1}}
  set wfd [TestServerClient $port]
  set err_caught [catch {
    # Unmet NX must not invalidate WATCH
    redis_command $wfd WATCH watched
    set nxr [r JSON.SET watched {$.a} 2 NX]
    if {$nxr ne "(nil)"} { error "Expected (nil) for unmet NX, got $nxr" }
    redis_command $wfd MULTI
    redis_command $wfd JSON.GET watched
    set exec1 [redis_command $wfd EXEC]
    if {$exec1 ne {{{"a":1}}}} { error "Unmet NX invalidated WATCH: exec=$exec1" }

    # Unmatched DEL must not invalidate WATCH
    redis_command $wfd WATCH watched
    set del0 [r JSON.DEL watched {$.missing}]
    if {$del0 != 0} { error "Expected 0 for unmatched DEL, got $del0" }
    redis_command $wfd MULTI
    redis_command $wfd JSON.GET watched
    set exec2 [redis_command $wfd EXEC]
    if {$exec2 ne {{{"a":1}}}} { error "Unmatched DEL invalidated WATCH: exec=$exec2" }

    # Unmatched NUMINCRBY / TOGGLE must not invalidate WATCH
    redis_command $wfd WATCH watched
    r JSON.NUMINCRBY watched {$.missing} 1
    r JSON.TOGGLE watched {$.a}
    redis_command $wfd MULTI
    redis_command $wfd JSON.GET watched
    set exec3 [redis_command $wfd EXEC]
    if {$exec3 ne {{{"a":1}}}} { error "No-op NUMINCRBY/TOGGLE invalidated WATCH: exec=$exec3" }

    # Real JSON.SET MUST invalidate WATCH
    redis_command $wfd WATCH watched
    r JSON.SET watched {$.a} 2
    redis_command $wfd MULTI
    redis_command $wfd JSON.GET watched
    set exec4 [redis_command $wfd EXEC]
    if {$exec4 ne "(nil)"} { error "Real JSON.SET failed to invalidate WATCH: exec=$exec4" }

    # Real JSON.MSET MUST invalidate WATCH
    redis_command $wfd WATCH watched
    r JSON.MSET watched {$.a} 3
    redis_command $wfd MULTI
    redis_command $wfd JSON.GET watched
    set exec5 [redis_command $wfd EXEC]
    if {$exec5 ne "(nil)"} { error "Real JSON.MSET failed to invalidate WATCH: exec=$exec5" }

    # Real JSON.DEL MUST invalidate WATCH
    redis_command $wfd WATCH watched
    r JSON.DEL watched {$.a}
    redis_command $wfd MULTI
    redis_command $wfd JSON.GET watched
    set exec6 [redis_command $wfd EXEC]
    if {$exec6 ne "(nil)"} { error "Real JSON.DEL failed to invalidate WATCH: exec=$exec6" }
  } err_msg]
  catch {close $wfd}
  r DEL watched
  if {$err_caught} { error $err_msg }
}

# ============================================================
puts "\n=== Issue #102 Batch C: Lazyfree, RFC 9535, Legacy Multi-Path, Depth 128 ==="

test_assert "Issue #102 #11: UNLINK of large JSON document actually triggers background lazyfree" {
  set items {}
  for {set i 0} {$i < 2000} {incr i} {
    lappend items "{\"id\":$i,\"v\":\"item_$i\"}"
  }
  r JSON.SET big_lf $ "\[[join $items ,]\]"
  set info_before [r INFO memory]
  set lf_before 0
  if {[regexp {lazyfreed_objects:(\d+)} $info_before -> cnt]} {
    set lf_before $cnt
  }
  r UNLINK big_lf
  set lf_after $lf_before
  for {set w 0} {$w < 30} {incr w} {
    set info_after [r INFO memory]
    if {[regexp {lazyfreed_objects:(\d+)} $info_after -> cnt]} {
      set lf_after $cnt
    }
    if {$lf_after > $lf_before} break
    after 50
  }
  if {$lf_after <= $lf_before} {
    error "Expected lazyfreed_objects to grow after UNLINK of 2000-object doc: before=$lf_before after=$lf_after"
  }
}

test_assert "Issue #102 #13: RFC 9535 missing-value and non-numeric <=/>= comparisons" {
  r JSON.SET rfc_cmp $ {[{},{"a":1},{"a":null},{"a":4}]}
  set c_ne [r JSON.GET rfc_cmp {$[?(@.a != 1)]}]
  if {$c_ne ne {[{},{"a":null},{"a":4}]}} {
    error "Expected missing included for != 1, got $c_ne"
  }
  set c_eq [r JSON.GET rfc_cmp {$[?(@.a == @.b)]}]
  if {$c_eq ne {[{}]}} {
    error "Expected Nothing == Nothing to match {}, got $c_eq"
  }
  r JSON.SET rfc_prim $ {[true,false,null,[1],{"k":2}]}
  set c_le [r JSON.GET rfc_prim {$[?(@ <= @)]}]
  set c_ge [r JSON.GET rfc_prim {$[?(@ >= @)]}]
  if {$c_le ne {[true,false,null,[1],{"k":2}]} || $c_ge ne $c_le} {
    error "Expected reflexive <= and >= on bool/null/containers, got le=$c_le ge=$c_ge"
  }
  r DEL rfc_cmp rfc_prim
}

test_assert "Issue #102 #14: Multiple recursive descent preserves read multiplicity and deduplicates writes" {
  r JSON.SET rec_dup $ {{"a":{"a":{"b":1},"b":2}}}
  set r_get [r JSON.GET rec_dup {$..a..b}]
  if {$r_get ne {[2,1,1]}} { error "Expected [2,1,1] for $..a..b, got $r_get" }
  set r_inc [r JSON.NUMINCRBY rec_dup {$..a..b} 10]
  if {$r_inc ne {[12,11,11]}} { error "Expected [12,11,11] reply, got $r_inc" }
  set after_inc [r JSON.GET rec_dup]
  if {$after_inc ne {{"a":{"a":{"b":11},"b":12}}}} {
    error "Each target should increment once, got $after_inc"
  }

  r JSON.SET dup_str $ {["ab"]}
  r JSON.STRAPPEND dup_str {$[0,0]} {"x"}
  if {[r JSON.GET dup_str] ne {["abx"]}} {
    error "Duplicate target STRAPPEND should mutate once: [r JSON.GET dup_str]"
  }
  r JSON.SET dup_arr $ {{"a":{"a":{"b":[1]}}}}
  r JSON.ARRAPPEND dup_arr {$..a..b} 2
  if {[r JSON.GET dup_arr {$.a.a.b}] ne {[[1,2]]}} {
    error "Duplicate target ARRAPPEND should mutate once: [r JSON.GET dup_arr]"
  }
  r DEL rec_dup dup_str dup_arr
}

test_assert "Issue #102 #15: All-legacy multi-path JSON.GET omits array wrappers while mixed keeps arrays and byte limit" {
  r JSON.SET mp15 $ {{"a":1,"b":2,"s":"hello world"}}
  set leg [r JSON.GET mp15 .a .b]
  if {$leg ne {{".a":1,".b":2}}} {
    error "Expected {\".a\":1,\".b\":2}, got $leg"
  }
  set mix [r JSON.GET mp15 {$.a} .b]
  if {$mix ne {{"$.a":[1],".b":[2]}}} {
    error "Expected {\"$.a\":[1],\".b\":[2]} for mixed paths, got $mix"
  }
  set jp [r JSON.GET mp15 {$.a} {$.b}]
  if {$jp ne {{"$.a":[1],"$.b":[2]}}} {
    error "Expected {\"$.a\":[1],\"$.b\":[2]} for JSONPath, got $jp"
  }
  if {![catch {r JSON.GET mp15 .a .missing} err] || ![string match "ERR*" $err]} {
    error "Expected error for missing legacy multi-path, got $err"
  }
  # Reply byte limit enforced for all-legacy multi-path GET
  r CONFIG SET GeminiJSON.max-reply-bytes 10
  set lim_err ""
  set caught [catch {r JSON.GET mp15 .a .s} lim_err]
  r CONFIG SET GeminiJSON.max-reply-bytes 67108864
  if {!$caught || ![string match "ERR*limit*" $lim_err]} {
    error "Expected reply byte limit error on all-legacy multi-path GET, got $lim_err"
  }
  r DEL mp15
}

test_assert "Issue #102 #16: Depth-128 array leaf is addressable via 128 index segments, 129 rejected" {
  foreach d {127 128} {
    set doc "[string repeat {[} $d]1[string repeat {]} $d]"
    set p "\$[string repeat {[0]} $d]"
    r JSON.SET d128 $ $doc
    if {[r JSON.DEBUG DEPTH d128 .] != $d} {
      error "Expected depth $d, got [r JSON.DEBUG DEPTH d128 .]"
    }
    set leaf [r JSON.GET d128 $p]
    if {$leaf ne {[1]}} {
      error "Failed to address depth-$d leaf: got $leaf"
    }
  }
  set p129 "\$[string repeat {[0]} 129]"
  if {![catch {r JSON.GET d128 $p129} err] || ![string match "*too many segments*" $err]} {
    error "Expected too many segments error for 129 selectors, got $err"
  }
  r DEL d128
}

# ============================================================
puts "\n=== Issue #102 Comment Design Decisions (Duplicate Writes, RedisJSON v8.12.0 Array Bounds, Atomic ARRINSERT) ==="

test_assert "Issue #102 Decision 1: Reads preserve duplicate matches, writes mutate each location once" {
  r JSON.SET d1_num $ {[5]}
  if {[r JSON.GET d1_num {$[0,0]}] ne {[5,5]}} { error "GET $[0,0] did not preserve duplicates" }
  r JSON.NUMINCRBY d1_num {$[0,0]} 1
  if {[r JSON.GET d1_num] ne {[6]}} { error "NUMINCRBY $[0,0] mutated more than once: [r JSON.GET d1_num]" }

  r JSON.SET d1_two $ {[5,5]}
  r JSON.NUMINCRBY d1_two {$[0,1]} 1
  if {[r JSON.GET d1_two] ne {[6,6]}} { error "Distinct equal elements should both mutate: [r JSON.GET d1_two]" }

  r JSON.SET d1_str $ {["ab"]}
  r JSON.STRAPPEND d1_str {$[0,0]} {"x"}
  if {[r JSON.GET d1_str] ne {["abx"]}} { error "STRAPPEND $[0,0] mutated more than once: [r JSON.GET d1_str]" }

  r JSON.SET d1_bool $ {[true]}
  r JSON.TOGGLE d1_bool {$[0,0]}
  if {[r JSON.GET d1_bool] ne {[false]}} { error "TOGGLE $[0,0] mutated more than once: [r JSON.GET d1_bool]" }

  r JSON.SET d1_pop $ {[[1,2]]}
  r JSON.ARRPOP d1_pop {$[0,0]}
  if {[r JSON.GET d1_pop] ne {[[1]]}} { error "ARRPOP duplicate target popped more than once: [r JSON.GET d1_pop]" }

  r JSON.SET d1_trim $ {[[1,2,3,4]]}
  r JSON.ARRTRIM d1_trim {$[0,0]} 1 2
  if {[r JSON.GET d1_trim] ne {[[2,3]]}} { error "ARRTRIM duplicate target trimmed more than once: [r JSON.GET d1_trim]" }

  r JSON.SET d1_ins $ {[[1,2]]}
  r JSON.ARRINSERT d1_ins {$[0,0]} 0 9
  if {[r JSON.GET d1_ins] ne {[[9,1,2]]}} { error "ARRINSERT duplicate target inserted more than once: [r JSON.GET d1_ins]" }

  r DEL d1_num d1_two d1_str d1_bool d1_pop d1_trim d1_ins
}

test_assert "Issue #102 Decision 2: Array bounds match Redis 8.12.2 / RedisJSON v8.12.0 baseline" {
  # ARRINDEX: stop=0 (omitted or explicit) searches to end of array
  r JSON.SET d2_arr $ {[1,2,3]}
  if {[r JSON.ARRINDEX d2_arr $ 3] ne {2}} { error "omitted stop failed" }
  if {[r JSON.ARRINDEX d2_arr $ 3 0] ne {2}} { error "start=0 omitted stop failed" }
  if {[r JSON.ARRINDEX d2_arr $ 3 0 0] ne {2}} { error "explicit 0 0 failed" }
  if {[r JSON.ARRINDEX d2_arr $ 1 0 0] ne {0}} { error "explicit 0 0 first elem failed" }
  if {[r JSON.ARRINDEX d2_arr $ 3 1 0] ne {2}} { error "start=1 stop=0 failed" }
  if {[r JSON.ARRINDEX d2_arr $ 1 1 0] ne {-1}} { error "start=1 stop=0 miss failed" }
  if {[r JSON.ARRINDEX d2_arr $ 3 -1 0] ne {2}} { error "start=-1 stop=0 failed" }
  if {[r JSON.ARRINDEX d2_arr $ 1 -10 0] ne {0}} { error "start=-10 stop=0 failed" }
  if {[r JSON.ARRINDEX d2_arr $ 2 0 -1] ne {1}} { error "start=0 stop=-1 failed" }
  if {[r JSON.ARRINDEX d2_arr $ 3 0 -1] ne {-1}} { error "start=0 stop=-1 exclusive failed" }
  if {[r JSON.ARRINDEX d2_arr $ 1 0 -3] ne {-1}} { error "start=0 stop=-len failed" }
  if {[r JSON.ARRINDEX d2_arr . 3 0 0] != 2} { error "legacy explicit 0 0 failed" }
  if {[r JSON.ARRINDEX d2_arr . 3 1 0] != 2} { error "legacy start=1 stop=0 failed" }

  # JSON.SET array out-of-range and negative index clamping (RedisJSON v8.12.0)
  r JSON.SET d2_set $ {[1,2]}
  if {![catch {r JSON.SET d2_set {$[5]} 9} err] || $err ne "ERR array index out of range"} {
    error "Expected ERR array index out of range for \$[5], got $err"
  }
  if {![catch {r JSON.SET d2_set {.[5]} 9} err] || $err ne "ERR array index out of range"} {
    error "Expected ERR array index out of range for .[5], got $err"
  }
  if {![catch {r JSON.SET d2_set {$[5]} 9 NX} err] || $err ne "ERR array index out of range"} {
    error "Expected ERR array index out of range for \$[5] NX, got $err"
  }
  if {[r JSON.SET d2_set {$[5]} 9 XX] ne "(nil)"} {
    error "Expected (nil) for \$[5] XX"
  }
  if {[r JSON.SET d2_set {$[-5]} 9] ne "OK" || [r JSON.GET d2_set] ne {[9,2]}} {
    error "Expected negative index clamp to [9,2], got [r JSON.GET d2_set]"
  }
  if {[r JSON.SET d2_set {$[-5]} 8 NX] ne "(nil)"} {
    error "Expected (nil) for \$[-5] NX on non-empty array"
  }
  if {[r JSON.SET d2_set {$[-5]} 8 XX] ne "OK" || [r JSON.GET d2_set] ne {[8,2]}} {
    error "Expected OK for \$[-5] XX on non-empty array"
  }

  r JSON.SET d2_empty $ {[]}
  if {![catch {r JSON.SET d2_empty {$[0]} 9} err] || $err ne "ERR array index out of range"} {
    error "Expected ERR array index out of range on empty array \$[0], got $err"
  }
  if {![catch {r JSON.SET d2_empty {$[-5]} 9} err] || $err ne "ERR array index out of range"} {
    error "Expected ERR array index out of range on empty array \$[-5], got $err"
  }

  r JSON.SET d2_wild $ {{"a":[1,2],"b":[1,2]}}
  if {![catch {r JSON.SET d2_wild {$.*[5]} 9} err] || $err ne "ERR wrong static path"} {
    error "Expected ERR wrong static path for unmatched non-static index path, got $err"
  }
  if {![catch {r JSON.MSET d2_set {$[5]} 9} err] || $err ne "ERR array index out of range"} {
    error "Expected ERR array index out of range for JSON.MSET \$[5], got $err"
  }
  r DEL d2_arr d2_set d2_empty d2_wild
}

test_assert "Issue #102 Decision 3: Multi-target JSON.ARRINSERT is atomic all-or-nothing" {
  # Out-of-bounds on one target fails entire command without mutating any array
  foreach doc [list {{"a":[1,2,3],"b":[1]}} {{"b":[1],"a":[1,2,3]}}] {
    r JSON.SET d3_ins $ $doc
    for {set attempt 0} {$attempt < 2} {incr attempt} {
      if {![catch {r JSON.ARRINSERT d3_ins {$.*} 2 99} err] || ![string match "*index out of range*" $err]} {
        error "Expected ERR index out of range on attempt $attempt, got $err"
      }
      if {[r JSON.GET d3_ins] ne $doc} {
        error "Partial mutation occurred on failed ARRINSERT: expected $doc, got [r JSON.GET d3_ins]"
      }
    }
    # Negative out-of-bounds on one target also fails atomically
    if {![catch {r JSON.ARRINSERT d3_ins {$.*} -3 99} err] || ![string match "*index out of range*" $err]} {
      error "Expected ERR index out of range for -3, got $err"
    }
    if {[r JSON.GET d3_ins] ne $doc} {
      error "Partial mutation on negative out-of-range ARRINSERT: [r JSON.GET d3_ins]"
    }
  }

  # When all target indices are valid, every target array receives one insertion
  r JSON.SET d3_ok $ {{"a":[1,2,3],"b":[1,2],"c":"ignore"}}
  set res [r JSON.ARRINSERT d3_ok {$.*} 2 99]
  if {$res ne [list 4 3 (nil)]} {
    error "Unexpected multi-target ARRINSERT reply: $res"
  }
  if {[r JSON.GET d3_ok] ne {{"a":[1,2,99,3],"b":[1,2,99],"c":"ignore"}}} {
    error "Unexpected multi-target ARRINSERT doc: [r JSON.GET d3_ok]"
  }
  r DEL d3_ins d3_ok
}

# ============================================================
puts "\n=== Issue #102 Round 2 Review Fixes ==="

test_assert "Round 2 P1 #2: I-Regexp match()/search() treat $/^ literally and exclude CR/LF from '.'" {
  r JSON.SET r2_re $ {["book","$5","USD","^top"]}
  if {[r JSON.GET r2_re {$[?(search(@,"$"))]}] ne {["$5"]}} {
    error "search(@,\"$\") did not treat $ literally: [r JSON.GET r2_re {$[?(search(@,"$"))]}]"
  }
  if {[r JSON.DEL r2_re {$[?(search(@,"$"))]}] != 1} {
    error "DEL with search(@,\"$\") deleted wrong count"
  }
  if {[r JSON.GET r2_re] ne {["book","USD","^top"]}} {
    error "Unexpected remaining docs after search(@,\"$\") DEL: [r JSON.GET r2_re]"
  }
  if {[r JSON.GET r2_re {$[?(search(@,"^"))]}] ne {["^top"]}} {
    error "search(@,\"^\") did not treat ^ literally"
  }
  r JSON.SET r2_dots $ {["axb","a\u0000b","a\nb","a\rb"]}
  set mdot [r JSON.GET r2_dots {$[?(match(@,"a.b"))]}]
  if {$mdot ne {["axb","a\u0000b"]}} {
    error "I-Regexp '.' must exclude CR/LF while matching U+0000: got $mdot"
  }
  r DEL r2_re r2_dots
}

test_assert "Round 2 P1 #3: JSON.MERGE patches nested recursive object targets deepest-first" {
  r JSON.SET r2_m1 $ {{"a":{"a":{"id":2},"id":1}}}
  r JSON.MERGE r2_m1 {$..a} {{"id":null}}
  if {[r JSON.GET r2_m1] ne {{"a":{"a":{}}}}} {
    error "Nested MERGE skipped inner object: [r JSON.GET r2_m1]"
  }
  r JSON.MERGE r2_m1 {$..a} {{"ok":true}}
  if {[r JSON.GET r2_m1] ne {{"a":{"a":{"ok":true},"ok":true}}}} {
    error "Nested MERGE failed to add field to both levels: [r JSON.GET r2_m1]"
  }

  # Multi-recursive duplicate match ($..*..a hits outer once and inner twice)
  r JSON.SET r2_m2 $ {{"one":{"a":{"a":{"id":2},"id":1}}}}
  r JSON.MERGE r2_m2 {$..*..a} {{"ok":true}}
  if {[r JSON.GET r2_m2] ne {{"one":{"a":{"a":{"id":2,"ok":true},"id":1,"ok":true}}}}} {
    error "Multi-recursive MERGE mismatch: [r JSON.GET r2_m2]"
  }

  # Ancestor patch deleting/replacing child subtree wins deterministically after deeper patch
  r JSON.SET r2_m3 $ {{"a":{"a":{"id":2},"id":1}}}
  r JSON.MERGE r2_m3 {$..a} {{"a":null}}
  if {[r JSON.GET r2_m3] ne {{"a":{"id":1}}}} {
    error "Ancestor delete in nested MERGE failed: [r JSON.GET r2_m3]"
  }
  r JSON.SET r2_m4 $ {{"a":{"a":{"id":2},"id":1}}}
  r JSON.MERGE r2_m4 {$..a} {{"a":99}}
  if {[r JSON.GET r2_m4] ne {{"a":{"a":99,"id":1}}}} {
    error "Ancestor replace in nested MERGE failed: [r JSON.GET r2_m4]"
  }
  r DEL r2_m1 r2_m2 r2_m3 r2_m4
}

test_assert "Round 2 P2 #5: JSON.ARRINDEX clamps start >= len on non-empty arrays" {
  r JSON.SET r2_ai $ {[1,2,3]}
  if {[r JSON.ARRINDEX r2_ai $ 3 3 0] ne {2}} { error "start==len stop==0 failed" }
  if {[r JSON.ARRINDEX r2_ai $ 3 3] ne {2}} { error "start==len omitted stop failed" }
  if {[r JSON.ARRINDEX r2_ai $ 3 99 0] ne {2}} { error "start>len stop==0 failed" }
  if {[r JSON.ARRINDEX r2_ai . 3 3 0] != 2} { error "legacy start==len stop==0 failed" }
  if {[r JSON.ARRINDEX r2_ai $ 3 3 2] ne {-1}} { error "start==len stop<start should miss" }
  if {[r JSON.ARRINDEX r2_ai $ 3 3 -1] ne {-1}} { error "start==len stop==-1 should miss" }
  r JSON.SET r2_ai1 $ {[7]}
  if {[r JSON.ARRINDEX r2_ai1 $ 7 1 0] ne {0}} { error "single-elem start==len failed" }
  if {[r JSON.ARRINDEX r2_ai1 $ 7 5 1] ne {0}} { error "single-elem start>len stop==1 failed" }
  r JSON.SET r2_ai0 $ {[]}
  if {[r JSON.ARRINDEX r2_ai0 $ 7 0 0] ne {-1}} { error "empty array should miss" }
  if {[r JSON.ARRINDEX r2_ai0 $ 7 1 0] ne {-1}} { error "empty array start>0 should miss" }
  r DEL r2_ai r2_ai1 r2_ai0
}

test_assert "Round 2 P2 #6: Unified JSON.SET and JSON.MSET static/non-static path classification and rollback" {
  r JSON.SET r2_s1 $ {[[1],[2,3]]}
  if {![catch {r JSON.SET r2_s1 {$[*][1]} 9 NX} err] || $err ne "ERR wrong static path"} {
    error "Expected ERR wrong static path for non-static NX, got $err"
  }
  if {[r JSON.SET r2_s1 {$[*][1]} 9 XX] ne "OK" || [r JSON.GET r2_s1] ne {[[1],[2,9]]}} {
    error "Expected XX to update matched element, got [r JSON.GET r2_s1]"
  }
  r JSON.SET r2_s2 $ {[1,2]}
  if {![catch {r JSON.SET r2_s2 {$[5,6]} 9} err] || $err ne "ERR wrong static path"} {
    error "Expected ERR wrong static path for SET $[5,6], got $err"
  }
  if {[r JSON.SET r2_s2 {$[5,6]} 9 XX] ne "(nil)"} {
    error "Expected (nil) for SET $[5,6] XX"
  }
  if {![catch {r JSON.MSET r2_other $ 1 r2_s2 {$[5,6]} 9} err] || $err ne "ERR wrong static path"} {
    error "Expected ERR wrong static path for MSET $[5,6], got $err"
  }
  if {[r EXISTS r2_other] != 0} { error "MSET did not roll back r2_other on wrong static path" }

  r JSON.SET r2_s3 $ {[{"a":1}]}
  set m_nil [r JSON.MSET r2_other $ 1 r2_s3 {$[5].a} 9]
  if {$m_nil ne "(nil)"} { error "Expected (nil) for MSET $[5].a, got $m_nil" }
  if {[r EXISTS r2_other] != 0 || [r JSON.GET r2_s3] ne {[{"a":1}]}} {
    error "MSET did not roll back atomically on missing intermediate node"
  }
  r DEL r2_s1 r2_s2 r2_s3 r2_other
}

test_assert "Round 2 P2 #7: No-op ARRTRIM and MERGE do not invalidate WATCH" {
  r JSON.SET r2_warr $ {[1,2]}
  r JSON.SET r2_wobj $ {{"v":1}}
  set wfd [TestServerClient $port]
  set err_caught [catch {
    # No-op ARRTRIM keeping entire array
    redis_command $wfd WATCH r2_warr
    set tl [r JSON.ARRTRIM r2_warr $ 0 -1]
    if {$tl ne {2}} { error "Unexpected ARRTRIM reply: $tl" }
    redis_command $wfd MULTI
    redis_command $wfd JSON.GET r2_warr
    if {[redis_command $wfd EXEC] ne {{[1,2]}}} { error "No-op ARRTRIM invalidated WATCH" }

    # No-op MERGE deleting missing key
    redis_command $wfd WATCH r2_wobj
    r JSON.MERGE r2_wobj $ {{"missing":null}}
    redis_command $wfd MULTI
    redis_command $wfd JSON.GET r2_wobj
    if {[redis_command $wfd EXEC] ne {{{"v":1}}}} { error "No-op MERGE missing:null invalidated WATCH" }

    # No-op MERGE with empty patch {}
    redis_command $wfd WATCH r2_wobj
    r JSON.MERGE r2_wobj $ {{}}
    redis_command $wfd MULTI
    redis_command $wfd JSON.GET r2_wobj
    if {[redis_command $wfd EXEC] ne {{{"v":1}}}} { error "No-op MERGE {} invalidated WATCH" }

    # Real ARRTRIM MUST invalidate WATCH
    redis_command $wfd WATCH r2_warr
    r JSON.ARRTRIM r2_warr $ 0 0
    redis_command $wfd MULTI
    redis_command $wfd JSON.GET r2_warr
    if {[redis_command $wfd EXEC] ne "(nil)"} { error "Real ARRTRIM failed to invalidate WATCH" }

    # Real MERGE MUST invalidate WATCH
    redis_command $wfd WATCH r2_wobj
    r JSON.MERGE r2_wobj $ {{"v":2}}
    redis_command $wfd MULTI
    redis_command $wfd JSON.GET r2_wobj
    if {[redis_command $wfd EXEC] ne "(nil)"} { error "Real MERGE failed to invalidate WATCH" }
  } err_msg]
  catch {close $wfd}
  r DEL r2_warr r2_wobj
  if {$err_caught} { error $err_msg }
}

test_assert "Round 2 Compat: Multi-path JSON.GET deduplicates repeated path keys" {
  r JSON.SET r2_mp $ {{"a":1,"b":2}}
  if {[r JSON.GET r2_mp .a .a] ne {{".a":1}}} {
    error "Legacy multi-path GET emitted duplicate keys: [r JSON.GET r2_mp .a .a]"
  }
  if {[r JSON.GET r2_mp .a .b .a] ne {{".a":1,".b":2}}} {
    error "Legacy multi-path GET order/dedup failed: [r JSON.GET r2_mp .a .b .a]"
  }
  if {[r JSON.GET r2_mp {$.a} {$.a}] ne {{"$.a":[1]}}} {
    error "JSONPath multi-path GET emitted duplicate keys: [r JSON.GET r2_mp {$.a} {$.a}]"
  }
  r DEL r2_mp
}

test_assert "Round 3 P2 #2: Same-value JSON.MERGE does not invalidate WATCH but type changes do" {
  r JSON.SET r3_m1 $ {{"v":1,"a":[1,2],"f":0.0,"o":[{"x":1,"y":2}]}}
  r PEXPIRE r3_m1 60000
  set ttl_before [r PEXPIRETIME r3_m1]
  set wfd [TestServerClient $port]
  set err_caught [catch {
    # Same integer value
    redis_command $wfd WATCH r3_m1
    r JSON.MERGE r3_m1 $ {{"v":1}}
    redis_command $wfd MULTI
    redis_command $wfd JSON.GET r3_m1 {$.v}
    if {[redis_command $wfd EXEC] ne {{[1]}}} { error "Same-value int MERGE invalidated WATCH" }

    # Same compact int array
    redis_command $wfd WATCH r3_m1
    r JSON.MERGE r3_m1 $ {{"a":[1,2]}}
    redis_command $wfd MULTI
    redis_command $wfd JSON.GET r3_m1 {$.a}
    if {[redis_command $wfd EXEC] ne {{[[1,2]]}}} { error "Same-value array MERGE invalidated WATCH" }

    # Same nested array-of-objects
    redis_command $wfd WATCH r3_m1
    r JSON.MERGE r3_m1 $ {{"o":[{"x":1,"y":2}]}}
    redis_command $wfd MULTI
    redis_command $wfd JSON.GET r3_m1 {$.v}
    if {[redis_command $wfd EXEC] ne {{[1]}}} { error "Same-value nested array-of-objects MERGE invalidated WATCH" }

    if {[r PEXPIRETIME r3_m1] != $ttl_before} { error "No-op MERGE altered TTL" }

    # Integer 1 -> Float 1.0 MUST replace and invalidate WATCH
    redis_command $wfd WATCH r3_m1
    r JSON.MERGE r3_m1 $ {{"v":1.0}}
    redis_command $wfd MULTI
    redis_command $wfd JSON.GET r3_m1 {$.v}
    if {[redis_command $wfd EXEC] ne "(nil)"} { error "1 -> 1.0 MERGE failed to invalidate WATCH" }
    if {[r JSON.TYPE r3_m1 {$.v}] ne {number}} { error "Expected number after 1 -> 1.0 MERGE, got [r JSON.TYPE r3_m1 {$.v}]" }

    # Compact int array [1,2] -> mixed [1.0,2] MUST replace and invalidate WATCH
    redis_command $wfd WATCH r3_m1
    r JSON.MERGE r3_m1 $ {{"a":[1.0,2]}}
    redis_command $wfd MULTI
    redis_command $wfd JSON.GET r3_m1 {$.a}
    if {[redis_command $wfd EXEC] ne "(nil)"} { error "[1,2] -> [1.0,2] MERGE failed to invalidate WATCH" }

    # 0.0 -> -0.0 MUST replace and invalidate WATCH
    redis_command $wfd WATCH r3_m1
    r JSON.MERGE r3_m1 $ {{"f":-0.0}}
    redis_command $wfd MULTI
    redis_command $wfd JSON.GET r3_m1 {$.f}
    if {[redis_command $wfd EXEC] ne "(nil)"} { error "0.0 -> -0.0 MERGE failed to invalidate WATCH" }

    # Same root scalar MERGE preserves WATCH and TTL
    r JSON.SET r3_mroot $ 42
    r PEXPIRE r3_mroot 60000
    set root_ttl [r PEXPIRETIME r3_mroot]
    redis_command $wfd WATCH r3_mroot
    r JSON.MERGE r3_mroot $ 42
    redis_command $wfd MULTI
    redis_command $wfd JSON.GET r3_mroot
    if {[redis_command $wfd EXEC] ne {42}} { error "Same-value root scalar MERGE invalidated WATCH" }
    if {[r PEXPIRETIME r3_mroot] != $root_ttl} { error "No-op root scalar MERGE altered TTL" }
  } err_msg]
  catch {close $wfd}
  r DEL r3_m1 r3_mroot
  if {$err_caught} { error $err_msg }
}

test_assert "JSON.MERGE preserves WATCH, TTL and storage only for strictly equal arrays" {
  set wfd [TestServerClient $port]
  set failed [catch {
    foreach {doc changed} {
      {[1,-1]} {[1,18446744073709551615]}
      {[1,2]} {[1.0,2.0]}
      {[3.5,-0.0]} {[3.5,0.0]}
      {[{"a":true,"b":null}]} {[{"b":null,"a":true}]}
      {[]} {[null]}
    } {
      foreach path {. $} {
        r JSON.SET merge_exact $ $doc
        r PEXPIRE merge_exact 60000
        set expiry [r PEXPIRETIME merge_exact]
        set size [r JSON.DEBUG MEMORY merge_exact]
        foreach patch [list $doc $changed] {
          redis_command $wfd WATCH merge_exact
          if {[r JSON.MERGE merge_exact $path $patch] ne "OK" || [r JSON.GET merge_exact] ne $patch} {
            error "Unexpected MERGE result for $doc and $patch via $path"
          }
          redis_command $wfd MULTI
          redis_command $wfd JSON.GET merge_exact
          set reply [redis_command $wfd EXEC]
          if {$patch eq $doc} {
            if {$reply ne [list $doc] || [r PEXPIRETIME merge_exact] != $expiry ||
                [r JSON.DEBUG MEMORY merge_exact] != $size} {
              error "Equal MERGE changed WATCH, TTL or storage for $doc via $path"
            }
          } elseif {$reply ne "(nil)"} {
            error "Changed MERGE did not invalidate WATCH for $doc and $patch via $path"
          }
        }
      }
    }
  } msg]
  catch {close $wfd}
  r DEL merge_exact
  if {$failed} { error $msg }
}

test_assert "Round 3 Compat: JSON.DEL/FORGET emptying root array/object deletes key (RedisJSON v8.12.0)" {
  set wfd [TestServerClient $port]
  set err_caught [catch {
    # Root array emptied via $[0] -> key deleted, NX succeeds, WATCH invalidated
    r JSON.SET r3_da1 $ {[1]}
    r PEXPIRE r3_da1 60000
    redis_command $wfd WATCH r3_da1
    if {[r JSON.DEL r3_da1 {$[0]}] != 1} { error "Expected DEL $[0] == 1" }
    if {[r EXISTS r3_da1] != 0 || [r PTTL r3_da1] != -2} { error "Expected r3_da1 deleted" }
    redis_command $wfd MULTI
    redis_command $wfd EXISTS r3_da1
    if {[redis_command $wfd EXEC] ne "(nil)"} { error "Root-emptying DEL did not invalidate WATCH" }
    if {[r JSON.SET r3_da1 $ {[4]} NX] ne "OK"} { error "Expected NX to succeed after root-emptying DEL" }

    # Root array emptied via $[*]
    r JSON.SET r3_da2 $ {[1,2,3]}
    if {[r JSON.DEL r3_da2 {$[*]}] != 3} { error "Expected DEL $[*] == 3" }
    if {[r EXISTS r3_da2] != 0} { error "Expected r3_da2 deleted after $[*]" }

    # Root object emptied via $.a and $.*
    r JSON.SET r3_do1 $ {{"a":1}}
    if {[r JSON.DEL r3_do1 {$.a}] != 1 || [r EXISTS r3_do1] != 0} {
      error "Expected r3_do1 deleted after $.a"
    }
    if {[r JSON.SET r3_do1 $ {{"b":2}} NX] ne "OK"} {
      error "Expected NX to succeed after root object emptied"
    }
    r JSON.SET r3_do2 $ {{"a":1,"b":2}}
    if {[r JSON.DEL r3_do2 {$.*}] != 2 || [r EXISTS r3_do2] != 0} {
      error "Expected r3_do2 deleted after $.*"
    }

    # JSON.FORGET shares identical root-emptying behavior
    r JSON.SET r3_f1 $ {[1]}
    if {[r JSON.FORGET r3_f1 {$[0]}] != 1 || [r EXISTS r3_f1] != 0} {
      error "Expected JSON.FORGET $[0] to delete key"
    }
    r JSON.SET r3_f2 $ {{"a":1}}
    if {[r JSON.FORGET r3_f2 {$.a}] != 1 || [r EXISTS r3_f2] != 0} {
      error "Expected JSON.FORGET $.a to delete key"
    }

    # Nested container emptied does NOT delete key and preserves TTL
    r JSON.SET r3_dn $ {{"a":[1],"b":{"c":2}}}
    r PEXPIRE r3_dn 60000
    set dn_ttl [r PEXPIRETIME r3_dn]
    if {[r JSON.DEL r3_dn {$.a[0]}] != 1 || [r EXISTS r3_dn] != 1} {
      error "Nested array DEL should not delete key"
    }
    if {[r JSON.DEL r3_dn {$.b.c}] != 1 || [r EXISTS r3_dn] != 1} {
      error "Nested object DEL should not delete key"
    }
    if {[r JSON.GET r3_dn] ne {{"a":[],"b":{}}}} {
      error "Unexpected nested state: [r JSON.GET r3_dn]"
    }
    if {[r PEXPIRETIME r3_dn] != $dn_ttl} { error "Nested DEL altered TTL" }

    # Already-empty root [] / {} with 0 deletions keeps key, TTL, and WATCH
    r JSON.SET r3_ea $ {[]}
    r JSON.SET r3_eo $ {{}}
    r PEXPIRE r3_ea 60000
    r PEXPIRE r3_eo 60000
    set ea_ttl [r PEXPIRETIME r3_ea]
    set eo_ttl [r PEXPIRETIME r3_eo]
    redis_command $wfd WATCH r3_ea r3_eo
    if {[r JSON.DEL r3_ea {$[*]}] != 0 || [r EXISTS r3_ea] != 1} {
      error "DEL $[*] on empty [] should return 0 and keep key"
    }
    if {[r JSON.DEL r3_eo {$.a}] != 0 || [r EXISTS r3_eo] != 1} {
      error "DEL $.a on empty {} should return 0 and keep key"
    }
    redis_command $wfd MULTI
    redis_command $wfd JSON.GET r3_ea
    if {[redis_command $wfd EXEC] ne {{[]}}} { error "0-deletion DEL on empty root invalidated WATCH" }
    if {[r PEXPIRETIME r3_ea] != $ea_ttl || [r PEXPIRETIME r3_eo] != $eo_ttl} {
      error "0-deletion DEL altered TTL"
    }
  } err_msg]
  catch {close $wfd}
  r DEL r3_da1 r3_da2 r3_do1 r3_do2 r3_f1 r3_f2 r3_dn r3_ea r3_eo
  if {$err_caught} { error $err_msg }
}

test_assert "Recursive reads repeat matches while writes prune descendants and deduplicate locations" {
  set doc {{"a":{"a":{"x":{"x":1}}}}}
  set path {$..a..x}
  r JSON.SET prune $ $doc
  set got [r JSON.GET prune $path]
  if {$got ne {[{"x":1},1,{"x":1},1]}} { error "Unexpected recursive matches: $got" }

  set cleared [r JSON.CLEAR prune $path]
  if {$cleared != 1 || [r JSON.GET prune] ne {{"a":{"a":{"x":{}}}}}} {
    error "Expected one cleared object, got $cleared with [r JSON.GET prune]"
  }
  foreach cmd {JSON.SET JSON.MSET JSON.MERGE} {
    r JSON.SET prune $ $doc
    r $cmd prune $path {[2]}
    set got [r JSON.GET prune]
    if {$got ne {{"a":{"a":{"x":[2]}}}}} { error "$cmd replacement mismatch: $got" }
  }
  r JSON.SET prune $ $doc
  set deleted [r JSON.DEL prune $path]
  if {$deleted != 1 || [r JSON.DEL prune $path] != 0 || [r JSON.GET prune] ne {{"a":{"a":{}}}}} {
    error "Unexpected recursive deletion count $deleted or remaining document: [r JSON.GET prune]"
  }
  r DEL prune
}

test_assert "JSON.MERGE checks depth only for surviving object patch targets" {
  # A depth-127 patch fits at the first x, but not at the nested x.
  set leaf "[string repeat {[} 126]1[string repeat {]} 126]"
  set patch [format {{"new":%s}} $leaf]
  r JSON.SET prune $ {{"x":[{"x":1}]}}
  r JSON.MERGE prune {$..x} $patch
  if {[r JSON.GET prune .x] ne $patch} { error "Expected the patch to replace the whole array" }

  set doc {{"x":{"child":{"x":1}}}}
  r JSON.SET prune $ $doc
  if {![catch {r JSON.MERGE prune {$..x} $patch} err] || ![string match "ERR *depth*" $err]} {
    error "Expected a depth error for the retained nested target, got $err"
  }
  if {[r JSON.GET prune] ne $doc} { error "Depth rejection changed the document" }
  r DEL prune
}

test_assert "Array commands preserve duplicate replies, non-array slots and empty matches" {
  set doc {[[1,2],7,[],[3]]}
  set path {$[3,0,1,2,0]}
  foreach {command args expected after} {
    JSON.ARRAPPEND {8 9}   {3 4 (nil) 2 4}         {[[1,2,8,9],7,[8,9],[3,8,9]]}
    JSON.ARRINSERT {0 8 9} {3 4 (nil) 2 4}         {[[8,9,1,2],7,[8,9],[8,9,3]]}
    JSON.ARRINDEX  {2 0 0} {-1 1 (nil) -1 1}       {[[1,2],7,[],[3]]}
    JSON.ARRPOP    {-1}    {3 2 (nil) (nil) 2}     {[[1],7,[],[]]}
    JSON.ARRTRIM   {1 -1}  {0 1 (nil) 0 1}         {[[2],7,[],[]]}
  } {
    r JSON.SET arr_targets $ $doc
    set reply [r $command arr_targets $path {*}$args]
    set got [r JSON.GET arr_targets]
    if {$reply ne $expected || $got ne $after} { error "$command returned $reply with document $got" }
    if {[r $command arr_targets {$.missing} {*}$args] ne {} || [r JSON.GET arr_targets] ne $after} {
      error "$command changed the document or returned a result for an unmatched path"
    }
  }
  r DEL arr_targets
}

test_assert "Recursive array writes run deepest first and reply in path order" {
  foreach {command args expected after} {
    JSON.ARRAPPEND {9}   {3 4 (nil) (nil) (nil) (nil)} {[[[1,2,3,9],4,9]]}
    JSON.ARRINSERT {0 9} {3 4 (nil) (nil) (nil) (nil)} {[[9,[9,1,2,3],4]]}
    JSON.ARRPOP    {0}   {{[2,3]} 1 (nil) (nil) (nil) (nil)} {[[4]]}
    JSON.ARRTRIM   {1 2} {1 2 (nil) (nil) (nil) (nil)} {[[4]]}
  } {
    r JSON.SET arr_nested $ {[[[1,2,3],4]]}
    set reply [r $command arr_nested {$..*} {*}$args]
    set got [r JSON.GET arr_nested]
    if {$reply ne $expected || $got ne $after} { error "$command returned $reply with document $got" }
  }
  r DEL arr_nested
}

test_assert "Array growth validates all values and all targets before writing" {
  set doc {{"a":[],"nested":{"a":[1]}}}
  set large "[string repeat {[} 126]0[string repeat {]} 126]"
  foreach {command prefix} {JSON.ARRAPPEND {} JSON.ARRINSERT 0} {
    r JSON.SET arr_depth_check $ $doc
    foreach {value pattern} [list $large "ERR *depth*" invalid "ERR *"] {
      if {![catch {r $command arr_depth_check {$..a} {*}$prefix 7 $value} err] || ![string match $pattern $err]} {
        error "$command expected $pattern, got $err"
      }
      if {[r JSON.GET arr_depth_check] ne $doc} { error "$command partially updated a target" }
    }
    if {[r $command arr_depth_check .a {*}$prefix $large] != 1 ||
        [r JSON.DEBUG DEPTH arr_depth_check .] != 128} {
      error "$command rejected a legal legacy write at depth 128"
    }
  }
  r DEL arr_depth_check
}

test_assert "ARRINDEX compares floating needles exactly on compact and mixed integer arrays" {
  set numbers {-9223372036854775808,0,1,9007199254740993,9223372036854775807}
  r JSON.SET arr_exact $ [format {{"ints":[%s],"mixed":[%s,null]}} $numbers $numbers]
  set before [r JSON.DEBUG MEMORY arr_exact]
  foreach {needle expected} {
    -9223372036854775808.0 0
    -0.0 1
    1.0 2
    1.5 -1
    9007199254740992.0 -1
    9223372036854775808.0 -1
    9223372036854775808 -1
  } {
    set legacy [r JSON.ARRINDEX arr_exact .ints $needle]
    set both [r JSON.ARRINDEX arr_exact {$.*} $needle]
    if {$legacy != $expected || $both ne [list $expected $expected]} {
      error "Unexpected ARRINDEX results for $needle: legacy=$legacy both=$both"
    }
  }
  if {[r JSON.DEBUG MEMORY arr_exact] != $before} { error "ARRINDEX changed compact storage" }
  r DEL arr_exact
}

test_assert "Numeric writes retain ordered replies for repeated and non-numeric matches" {
  foreach {command expected after} {
    JSON.NUMINCRBY {[5,4,null,4]} {[4,"s",5]}
    JSON.NUMMULTBY {[6,4,null,4]} {[4,"s",6]}
  } {
    r JSON.SET num_targets $ {[2,"s",3]}
    set reply [r $command num_targets {$[2,0,1,0]} 2]
    set got [r JSON.GET num_targets]
    if {$reply ne $expected || $got ne $after} { error "$command returned $reply with document $got" }
    if {[r $command num_targets {$.missing} 2] ne {[]} || [r $command num_targets {$[1]} 2] ne {[null]}} {
      error "$command omitted a non-number or returned a result for a missing path"
    }
    if {![catch {r $command num_targets .missing 2} err] || $err ne "ERR path does not exist or is not a number"} {
      error "$command returned an unexpected legacy path result: $err"
    }
    if {![catch {r $command num_targets .missing null} err] || $err ne "ERR value must be a number"} {
      error "$command validated the target before the operand: $err"
    }
    if {[r JSON.GET num_targets] ne $after} { error "$command changed an unmatched document" }
  }
  r DEL num_targets
}

test_assert "Numeric writes preflight overflow before editing a compact array or notifying WATCH" {
  set wfd [TestServerClient $port]
  set failed [catch {
    foreach {command operand} {JSON.NUMINCRBY 1e308 JSON.NUMMULTBY 10} {
      r JSON.SET num_overflow $ {[1.5,1e308,2.5]}
      set doc [r JSON.GET num_overflow]
      set mem [r JSON.DEBUG MEMORY num_overflow]
      redis_command $wfd WATCH num_overflow
      if {![catch {r $command num_overflow {$[0,2,0,1]} $operand} err] ||
          $err ne "ERR result is not a finite number"} {
        error "$command missed a late overflow: $err"
      }
      redis_command $wfd MULTI
      redis_command $wfd JSON.GET num_overflow
      if {[redis_command $wfd EXEC] ne [list $doc] || [r JSON.DEBUG MEMORY num_overflow] != $mem} {
        error "$command changed the value, compact storage or WATCH on overflow"
      }
    }
  } msg]
  catch {close $wfd}
  r DEL num_overflow
  if {$failed} { error $msg }
}

test_assert "Numeric writes agree on signed, unsigned and floating results across path modes" {
  foreach {command value operand expected type} {
    JSON.NUMINCRBY 9223372036854775807 1 9223372036854775808 integer
    JSON.NUMMULTBY -9223372036854775808 -1 9223372036854775808 integer
    JSON.NUMINCRBY 18446744073709551615 -9223372036854775808 9223372036854775807 integer
    JSON.NUMMULTBY 9223372036854775808 -1 -9223372036854775808 integer
    JSON.NUMINCRBY 2 0.5 2.5 number
    JSON.NUMMULTBY 5 0.5 2.5 number
  } {
    r JSON.SET num_scalar $ $value
    r JSON.SET num_vector $ [format {[%s,%s]} $value $value]
    set single [r $command num_scalar . $operand]
    set both [r $command num_vector {$[*]} $operand]
    set pair [format {[%s,%s]} $expected $expected]
    if {$single ne $expected || [r JSON.GET num_scalar] ne $expected || [r JSON.TYPE num_scalar .] ne $type ||
        $both ne $pair || [r JSON.GET num_vector] ne $pair || [r JSON.TYPE num_vector {$[*]}] ne [list $type $type]} {
      error "$command $value $operand returned $single and $both"
    }
  }
  r DEL num_scalar num_vector
}

test_assert "Numeric writes update all compact arrays once per slot" {
  foreach {command expected after} {
    JSON.NUMINCRBY {[6,5,6,8.5,7.5,8.5]} {[[5,6],[7.5,8.5,5.5]]}
    JSON.NUMMULTBY {[9,6,9,16.5,13.5,16.5]} {[[6,9],[13.5,16.5,5.5]]}
  } {
    r JSON.SET num_arrays $ {[[2,3],[4.5,5.5,5.5]]}
    set reply [r $command num_arrays {$[*][1,0,1]} 3]
    set got [r JSON.GET num_arrays]
    if {$reply ne $expected || $got ne $after} { error "$command returned $reply with document $got" }
  }
  r DEL num_arrays
}

test_assert "Numeric updates preserve distinct slots across many repeated array targets" {
  set doc [format {[%s]} [join [lrepeat 12 {[3,3]}] ,]]
  set expected [format {[%s]} [join [lrepeat 36 6] ,]]
  foreach {command operand} {JSON.NUMINCRBY 3 JSON.NUMMULTBY 2} {
    r JSON.SET num_many $ $doc
    set reply [r $command num_many {$[*][0,1,0]} $operand]
    set got [r JSON.GET num_many]
    if {$reply ne $expected || $got ne [string map {3 6} $doc]} {
      error "$command returned $reply with document $got"
    }
  }
  r DEL num_many
}

# Cleanup & Summary
# ============================================================

puts "\n=========================================="
puts "Results: $test_passed passed, $test_failed failed"
puts "==========================================\n"

if {$test_failed > 0} {
  puts "Failed tests:"
  foreach err $test_errors {
    puts "  - $err"
  }
  puts ""
}

ShutdownTestServer NOSAVE
if {$test_failed} {
  puts stderr "Server logs retained in $test_dir"
} else {
  file delete -force $test_dir
}

exit [expr {$test_failed != 0}]
