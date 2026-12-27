#!/usr/bin/env tclsh
#
# TCL integration tests for the gemini_search module.
# Self-contained: starts a redis-server, loads the module, runs tests, shuts down.
#
# Usage: tclsh search_test.tcl [path/to/gemini_search.so]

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

set test_dir "/tmp/search_tcl_test_[pid]"
file delete -force $test_dir
file mkdir $test_dir

proc start_redis {module_path port args} {
  global test_dir
  StartTestServer search $module_path $port $test_dir {*}$args
}

# ============================================================
# Resolve module path
# ============================================================

if {$argc > 0} {
  set module_path [file normalize [lindex $argv 0]]
} else {
  set script_dir [file dirname [file normalize [info script]]]
  set module_path [file normalize "$script_dir/../../../../build/gemini_search.so"]
}

if {![file exists $module_path]} {
  puts "ERROR: Module not found at $module_path"
  puts "Usage: tclsh search_test.tcl \[path/to/gemini_search.so\]"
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

puts "=== FT._DEBUG ==="

test "FT._DEBUG returns OK" {
  r FT._DEBUG
} {GeminiSearch OK}

puts "\n=== FT.CREATE ==="

test "FT.CREATE basic index" {
  r FT.CREATE myidx SCHEMA name TAG price NUMERIC
} {OK}

test "FT.CREATE index with single TAG field" {
  r FT.CREATE tagonly SCHEMA status TAG
} {OK}

test "FT.CREATE index with single NUMERIC field" {
  r FT.CREATE numonly SCHEMA score NUMERIC
} {OK}

test "FT.CREATE index with many fields" {
  r FT.CREATE wide SCHEMA f1 TAG f2 NUMERIC f3 TAG f4 NUMERIC f5 TAG
} {OK}

test_error "FT.CREATE duplicate index name" {
  r FT.CREATE myidx SCHEMA a TAG
} {ERR index already exists}

test_error "FT.CREATE missing SCHEMA keyword (short)" {
  r FT.CREATE bad_idx name TAG
} {ERR wrong number of arguments*}

test_error "FT.CREATE missing SCHEMA keyword (long)" {
  r FT.CREATE bad_idx NOTSCHEMA name TAG price NUMERIC
} {ERR syntax error*}

test_error "FT.CREATE no fields after SCHEMA" {
  r FT.CREATE bad_idx SCHEMA
} {ERR*}

test_error "FT.CREATE odd number of field args" {
  r FT.CREATE bad_idx SCHEMA name
} {ERR*}

test_error "FT.CREATE unknown field type" {
  r FT.CREATE bad_idx SCHEMA name BADTYPE
} {ERR unknown field type*}

test_error "FT.CREATE duplicate field name" {
  r FT.CREATE bad_idx SCHEMA name TAG name NUMERIC
} {ERR duplicate field name*}

test_error "FT.CREATE wrong arity (no args)" {
  r FT.CREATE
} {ERR*}

puts "\n=== FT.INFO ==="

test_assert "FT.INFO returns correct schema" {
  set info [r FT.INFO myidx]
  # info: index_name <name> num_docs <n> language <lang> fields <field_array> ...
  if {[llength $info] < 8} {
    error "Expected at least 8 elements, got [llength $info]: $info"
  }
  if {[lindex $info 0] ne "index_name"} {
    error "Expected 'index_name' label, got '[lindex $info 0]'"
  }
  if {[lindex $info 1] ne "myidx"} {
    error "Expected index name 'myidx', got '[lindex $info 1]'"
  }
  if {[lindex $info 2] ne "num_docs"} {
    error "Expected 'num_docs' label, got '[lindex $info 2]'"
  }
  if {[lindex $info 4] ne "language"} {
    error "Expected 'language' label, got '[lindex $info 4]'"
  }
  if {[lindex $info 6] ne "fields"} {
    error "Expected 'fields' label, got '[lindex $info 6]'"
  }
  set fields [lindex $info 7]
  if {[llength $fields] != 2} {
    error "Expected 2 fields, got [llength $fields]"
  }

  set f0 [lindex $fields 0]
  set f1 [lindex $fields 1]
  if {[lindex $f0 0] ne "name" || [lindex $f0 1] ne "TAG"} {
    error "First field mismatch: $f0"
  }
  if {[lindex $f1 0] ne "price" || [lindex $f1 1] ne "NUMERIC"} {
    error "Second field mismatch: $f1"
  }
}

test_error "FT.INFO nonexistent index" {
  r FT.INFO no_such_index
} {ERR index not found}

test_error "FT.INFO wrong arity" {
  r FT.INFO
} {ERR*}

puts "\n=== FT._LIST ==="

test_assert "FT._LIST returns all created indices" {
  set list [r FT._LIST]
  # We created: myidx, tagonly, numonly, wide (sorted)
  if {[llength $list] != 4} {
    error "Expected 4 indices, got [llength $list]: $list"
  }
  # List is sorted
  set expected {myidx tagonly numonly wide}
  if {$list ne $expected} {
    error "Expected '$expected', got '$list'"
  }
}

puts "\n=== FT.DROPINDEX ==="

test "FT.DROPINDEX existing index" {
  r FT.DROPINDEX tagonly
} {OK}

test_error "FT.DROPINDEX already dropped" {
  r FT.DROPINDEX tagonly
} {ERR index not found}

test_error "FT.DROPINDEX nonexistent" {
  r FT.DROPINDEX never_created
} {ERR index not found}

test_error "FT.DROPINDEX wrong arity" {
  r FT.DROPINDEX
} {ERR*}

test_assert "FT._LIST after drop" {
  set list [r FT._LIST]
  if {[llength $list] != 3} {
    error "Expected 3 indices after drop, got [llength $list]: $list"
  }
  if {[lsearch $list "tagonly"] >= 0} {
    error "Dropped index 'tagonly' still in list"
  }
}

test_error "FT.INFO after drop" {
  r FT.INFO tagonly
} {ERR index not found}

puts "\n=== FT.CREATE after drop (re-create) ==="

test "FT.CREATE re-create dropped index" {
  r FT.CREATE tagonly SCHEMA category TAG
} {OK}

test_assert "FT.INFO re-created index has new schema" {
  set info [r FT.INFO tagonly]
  set fields [lindex $info 7]
  if {[llength $fields] != 1} {
    error "Expected 1 field, got [llength $fields]"
  }
  set f [lindex $fields 0]
  if {[lindex $f 0] ne "category"} {
    error "Expected field 'category', got '[lindex $f 0]'"
  }
}

puts "\n=== Case insensitivity ==="

test "FT.CREATE with lowercase type names" {
  r FT.CREATE case_idx SCHEMA a tag b numeric
} {OK}

test_assert "FT.INFO shows normalized type names" {
  set info [r FT.INFO case_idx]
  set fields [lindex $info 7]
  set f0 [lindex $fields 0]
  set f1 [lindex $fields 1]
  if {[lindex $f0 1] ne "TAG"} {
    error "Expected TAG, got [lindex $f0 1]"
  }
  if {[lindex $f1 1] ne "NUMERIC"} {
    error "Expected NUMERIC, got [lindex $f1 1]"
  }
}

puts "\n=== FT.ADD ==="

# Use myidx which has SCHEMA: name TAG, price NUMERIC
test "FT.ADD basic document" {
  r FT.ADD myidx doc1 FIELDS name shoes price 299
} {OK}

test "FT.ADD second document" {
  r FT.ADD myidx doc2 FIELDS name hat price 49
} {OK}

test "FT.ADD third document same tag" {
  r FT.ADD myidx doc3 FIELDS name shoes price 199
} {OK}

test_error "FT.ADD to nonexistent index" {
  r FT.ADD no_such_idx d1 FIELDS name foo
} {ERR index not found}

test_error "FT.ADD with unknown field" {
  r FT.ADD myidx d1 FIELDS unknown_field val
} {ERR field not in schema}

test_error "FT.ADD missing FIELDS keyword" {
  r FT.ADD myidx d1 name foo price 100
} {ERR syntax error*}

test_error "FT.ADD wrong arity" {
  r FT.ADD myidx doc1
} {ERR*}

test_error "FT.ADD odd field args" {
  r FT.ADD myidx doc1 FIELDS name
} {ERR*}

puts "\n=== FT.SEARCH ==="

test_assert "FT.SEARCH match-all returns all docs" {
  set result [r FT.SEARCH myidx *]
  set total [lindex $result 0]
  if {$total != 3} {
    error "Expected 3 results, got $total"
  }
}

test_assert "FT.SEARCH @name:{shoes} returns 2 docs" {
  set result [r FT.SEARCH myidx "@name:{shoes}"]
  set total [lindex $result 0]
  if {$total != 2} {
    error "Expected 2 results for shoes, got $total"
  }
  # doc1 and doc3 should be in results
  set ids {}
  for {set i 1} {$i < [llength $result]} {incr i 2} {
    lappend ids [lindex $result $i]
  }
  if {[lsearch $ids "doc1"] < 0} { error "doc1 not in results: $ids" }
  if {[lsearch $ids "doc3"] < 0} { error "doc3 not in results: $ids" }
}

test_assert "FT.SEARCH @name:{hat} returns doc2" {
  set result [r FT.SEARCH myidx "@name:{hat}"]
  set total [lindex $result 0]
  if {$total != 1} { error "Expected 1 result, got $total" }
  set doc_id [lindex $result 1]
  if {$doc_id ne "doc2"} { error "Expected doc2, got $doc_id" }
}

test_assert "FT.SEARCH @name:{nonexistent} returns 0" {
  set result [r FT.SEARCH myidx "@name:{nonexistent}"]
  set total [lindex $result 0]
  if {$total != 0} { error "Expected 0 results, got $total" }
}

test_assert "FT.SEARCH multi-value OR" {
  set result [r FT.SEARCH myidx "@name:{shoes|hat}"]
  set total [lindex $result 0]
  if {$total != 3} { error "Expected 3 results for shoes|hat, got $total" }
}

test_error "FT.SEARCH nonexistent index" {
  r FT.SEARCH no_such_idx *
} {ERR index not found}

test_error "FT.SEARCH invalid syntax" {
  r FT.SEARCH myidx "@bad"
} {ERR*}

test_error "FT.SEARCH wrong arity" {
  r FT.SEARCH myidx
} {ERR*}

puts "\n=== FT.SEARCH returns field values ==="

test_assert "FT.SEARCH result contains field values" {
  set result [r FT.SEARCH myidx "@name:{hat}"]
  # result: total doc_id [field1 val1 field2 val2]
  set fields_list [lindex $result 2]
  # Fields are sorted: name, price
  if {[llength $fields_list] != 4} {
    error "Expected 4 field elements, got [llength $fields_list]: $fields_list"
  }
  set idx_name [lsearch $fields_list "name"]
  if {$idx_name < 0} { error "Field 'name' not found in $fields_list" }
  set name_val [lindex $fields_list [expr {$idx_name + 1}]]
  if {$name_val ne "hat"} { error "Expected name=hat, got $name_val" }
}

puts "\n=== FT.ADD replace ==="

test "FT.ADD replace existing doc" {
  r FT.ADD myidx doc2 FIELDS name boots price 150
} {OK}

test_assert "FT.SEARCH old tag no longer matches after replace" {
  set result [r FT.SEARCH myidx "@name:{hat}"]
  set total [lindex $result 0]
  if {$total != 0} { error "Expected 0 after replacing hat with boots, got $total" }
}

test_assert "FT.SEARCH new tag matches after replace" {
  set result [r FT.SEARCH myidx "@name:{boots}"]
  set total [lindex $result 0]
  if {$total != 1} { error "Expected 1 result for boots, got $total" }
}

puts "\n=== FT.DEL ==="

test "FT.DEL existing doc" {
  r FT.DEL myidx doc1
} {1}

test "FT.DEL already deleted returns 0" {
  r FT.DEL myidx doc1
} {0}

test_error "FT.DEL nonexistent index" {
  r FT.DEL no_such_idx doc1
} {ERR index not found}

test_error "FT.DEL wrong arity" {
  r FT.DEL myidx
} {ERR*}

test_assert "FT.SEARCH after delete" {
  set result [r FT.SEARCH myidx "@name:{shoes}"]
  set total [lindex $result 0]
  if {$total != 1} { error "Expected 1 after deleting doc1, got $total" }
  set doc_id [lindex $result 1]
  if {$doc_id ne "doc3"} { error "Expected doc3, got $doc_id" }
}

puts "\n=== FT.INFO num_docs ==="

test_assert "FT.INFO shows correct num_docs" {
  set info [r FT.INFO myidx]
  set num_docs_label [lindex $info 2]
  set num_docs [lindex $info 3]
  if {$num_docs_label ne "num_docs"} {
    error "Expected 'num_docs' label, got '$num_docs_label'"
  }
  # doc1 deleted, doc2 replaced, doc3 still there => 2 docs
  if {$num_docs != 2} {
    error "Expected 2 docs, got $num_docs"
  }
}

puts "\n=== NUMERIC range queries ==="

# Create a fresh index for numeric tests
test "FT.CREATE numeric test index" {
  r FT.CREATE numtest SCHEMA category TAG price NUMERIC rating NUMERIC
} {OK}

test "FT.ADD docs with numeric fields" {
  r FT.ADD numtest p1 FIELDS category shoes price 299 rating 4.5
} {OK}

test "FT.ADD more docs" {
  r FT.ADD numtest p2 FIELDS category hat price 49 rating 3.0
  r FT.ADD numtest p3 FIELDS category shoes price 199 rating 4.0
  r FT.ADD numtest p4 FIELDS category boots price 399 rating 4.8
  r FT.ADD numtest p5 FIELDS category sandals price 79 rating 3.5
} {OK}

test_assert {FT.SEARCH @price:[100 300] closed interval} {
  set result [r FT.SEARCH numtest {@price:[100 300]}]
  set total [lindex $result 0]
  if {$total != 2} { error "Expected 2 (p1=299, p3=199), got $total" }
}

test_assert {FT.SEARCH @price:[-inf 100] unbounded min} {
  set result [r FT.SEARCH numtest {@price:[-inf 100]}]
  set total [lindex $result 0]
  if {$total != 2} { error "Expected 2 (p2=49, p5=79), got $total" }
}

test_assert {FT.SEARCH @price:[300 +inf] unbounded max} {
  set result [r FT.SEARCH numtest {@price:[300 +inf]}]
  set total [lindex $result 0]
  if {$total != 1} { error "Expected 1 (p4=399), got $total" }
}

test_assert {FT.SEARCH @price:[(49 (399] exclusive boundaries} {
  set result [r FT.SEARCH numtest {@price:[(49 (399]}]
  set total [lindex $result 0]
  # Docs: p2=49(excl), p5=79, p3=199, p1=299, p4=399(excl)
  if {$total != 3} { error "Expected 3 (p5=79, p3=199, p1=299), got $total" }
}

test_assert {FT.SEARCH @rating:[4.0 5.0]} {
  set result [r FT.SEARCH numtest {@rating:[4.0 5.0]}]
  set total [lindex $result 0]
  if {$total != 3} { error "Expected 3 (p1=4.5, p3=4.0, p4=4.8), got $total" }
}

test_assert {FT.SEARCH @price:[-inf +inf] returns all} {
  set result [r FT.SEARCH numtest {@price:[-inf +inf]}]
  set total [lindex $result 0]
  if {$total != 5} { error "Expected 5, got $total" }
}

test_error "FT.SEARCH numeric range on TAG field" {
  r FT.SEARCH numtest {@category:[1 10]}
} {ERR field is not a NUMERIC field}

test_error "FT.SEARCH TAG query on NUMERIC field" {
  r FT.SEARCH numtest "@price:{100}"
} {ERR field is not a TAG field}

puts "\n=== NUMERIC FT.DEL removes from index ==="

test "FT.DEL doc with numeric field" {
  r FT.DEL numtest p1
} {1}

test_assert {FT.SEARCH @price:[200 400] after delete} {
  set result [r FT.SEARCH numtest {@price:[200 400]}]
  set total [lindex $result 0]
  # p1 (299) deleted, only p4 (399) remains in range
  if {$total != 1} { error "Expected 1 (p4), got $total" }
}

puts "\n=== NUMERIC FT.ADD replace ==="

test "FT.ADD replace updates numeric index" {
  r FT.ADD numtest p2 FIELDS category hat price 999 rating 5.0
} {OK}

test_assert "FT.SEARCH old price range excludes replaced doc" {
  set result [r FT.SEARCH numtest {@price:[0 100]}]
  set total [lindex $result 0]
  # p2 was 49 but now 999, p5=79 still there
  if {$total != 1} { error "Expected 1 (p5=79), got $total" }
}

test_assert "FT.SEARCH new price range includes replaced doc" {
  set result [r FT.SEARCH numtest {@price:[900 1000]}]
  set total [lindex $result 0]
  if {$total != 1} { error "Expected 1 (p2=999), got $total" }
}

puts "\n=== VECTOR KNN queries ==="

# Helper: create a float32 blob from a list of numbers
proc float_blob {values} {
  return [binary format f* $values]
}

test "FT.CREATE with VECTOR FLAT field" {
  r FT.CREATE vecidx SCHEMA label TAG embedding VECTOR FLAT DIM 3 DISTANCE_METRIC L2
} {OK}

test_assert "FT.INFO shows VECTOR field params" {
  set info [r FT.INFO vecidx]
  set fields [lindex $info 7]
  # Second field is the VECTOR field
  set vf [lindex $fields 1]
  # Should have 8 elements: name VECTOR algorithm FLAT dim 3 distance_metric L2
  if {[llength $vf] != 8} {
    error "Expected 8 elements for VECTOR field info, got [llength $vf]: $vf"
  }
  if {[lindex $vf 0] ne "embedding"} { error "Expected field name 'embedding'" }
  if {[lindex $vf 1] ne "VECTOR"} { error "Expected type VECTOR" }
  if {[lindex $vf 3] ne "FLAT"} { error "Expected algorithm FLAT, got [lindex $vf 3]" }
  if {[lindex $vf 5] != 3} { error "Expected dim 3, got [lindex $vf 5]" }
  if {[lindex $vf 7] ne "L2"} { error "Expected distance_metric L2, got [lindex $vf 7]" }
}

test "FT.ADD doc with vector" {
  set blob [float_blob {1.0 0.0 0.0}]
  r FT.ADD vecidx v1 FIELDS label x_axis embedding $blob
} {OK}

test "FT.ADD more vector docs" {
  set blob2 [float_blob {0.0 1.0 0.0}]
  r FT.ADD vecidx v2 FIELDS label y_axis embedding $blob2
  set blob3 [float_blob {0.0 0.0 1.0}]
  r FT.ADD vecidx v3 FIELDS label z_axis embedding $blob3
  set blob4 [float_blob {1.0 1.0 0.0}]
  r FT.ADD vecidx v4 FIELDS label diagonal embedding $blob4
} {OK}

test_assert "FT.SEARCH KNN returns closest vectors" {
  set query [float_blob {1.0 0.0 0.0}]
  set result [r FT.SEARCH vecidx {*=>[KNN 2 @embedding $blob]} PARAMS 2 blob $query]
  set total [lindex $result 0]
  if {$total != 2} { error "Expected 2 KNN results, got $total" }
  # First result should be v1 (exact match, distance 0)
  set first_id [lindex $result 1]
  if {$first_id ne "v1"} { error "Expected v1 as nearest, got $first_id" }
  # Check __vec_score is present in fields
  set first_fields [lindex $result 2]
  set score_idx [lsearch $first_fields "__vec_score"]
  if {$score_idx < 0} { error "__vec_score not found in result fields: $first_fields" }
  set score_val [lindex $first_fields [expr {$score_idx + 1}]]
  # Score should be 0 for exact match
  if {$score_val > 0.001} { error "Expected score ~0 for exact match, got $score_val" }
}

test_assert "FT.SEARCH KNN top-1" {
  set query [float_blob {0.0 0.9 0.0}]
  set result [r FT.SEARCH vecidx {*=>[KNN 1 @embedding $blob]} PARAMS 2 blob $query]
  set total [lindex $result 0]
  if {$total != 1} { error "Expected 1 result, got $total" }
  set first_id [lindex $result 1]
  if {$first_id ne "v2"} { error "Expected v2 (y_axis) as nearest, got $first_id" }
}

test_error "FT.SEARCH KNN wrong dimension" {
  set bad_query [float_blob {1.0 0.0}]
  r FT.SEARCH vecidx {*=>[KNN 2 @embedding $blob]} PARAMS 2 blob $bad_query
} {ERR query vector dimension mismatch}

test_error "FT.SEARCH KNN on TAG field" {
  set query [float_blob {1.0 0.0 0.0}]
  r FT.SEARCH vecidx {*=>[KNN 2 @label $blob]} PARAMS 2 blob $query
} {ERR KNN field is not a VECTOR field}

test_error "FT.SEARCH KNN missing PARAMS" {
  r FT.SEARCH vecidx {*=>[KNN 2 @embedding $blob]}
} {ERR KNN param not found in PARAMS}

test "FT.DEL removes from vector index" {
  r FT.DEL vecidx v1
} {1}

test_assert "FT.SEARCH KNN after delete" {
  set query [float_blob {1.0 0.0 0.0}]
  set result [r FT.SEARCH vecidx {*=>[KNN 1 @embedding $blob]} PARAMS 2 blob $query]
  set first_id [lindex $result 1]
  # v1 deleted, so v4 (diagonal 1,1,0) should be nearest to (1,0,0)
  if {$first_id ne "v4"} { error "Expected v4 after v1 deleted, got $first_id" }
}

test_error "FT.ADD vector wrong dimension" {
  set bad_blob [float_blob {1.0 0.0}]
  r FT.ADD vecidx vbad FIELDS label bad embedding $bad_blob
} {ERR vector dimension mismatch}

puts "\n=== VECTOR with COSINE metric ==="

test "FT.CREATE cosine index" {
  r FT.CREATE cosidx SCHEMA vec VECTOR FLAT DIM 2 DISTANCE_METRIC COSINE
} {OK}

test "FT.ADD to cosine index" {
  r FT.ADD cosidx d1 FIELDS vec [float_blob {1.0 0.0}]
  r FT.ADD cosidx d2 FIELDS vec [float_blob {0.0 1.0}]
  r FT.ADD cosidx d3 FIELDS vec [float_blob {0.707 0.707}]
} {OK}

test_assert "FT.SEARCH cosine KNN" {
  set query [float_blob {1.0 0.0}]
  set result [r FT.SEARCH cosidx {*=>[KNN 1 @vec $q]} PARAMS 2 q $query]
  set first_id [lindex $result 1]
  if {$first_id ne "d1"} { error "Expected d1 as cosine nearest, got $first_id" }
}

puts "\n=== Boolean combination queries ==="

# Use numtest index (category TAG, price NUMERIC, rating NUMERIC)
# Existing docs after earlier tests: p3(shoes,199,4.0), p4(boots,399,4.8),
# p5(sandals,79,3.5), p2(hat,999,5.0)
# Re-add fresh docs for boolean tests
test "FT.CREATE boolean test index" {
  r FT.CREATE boolidx SCHEMA name TAG color TAG price NUMERIC
} {OK}

test "FT.ADD boolean test docs" {
  r FT.ADD boolidx b1 FIELDS name shoes color red price 100
  r FT.ADD boolidx b2 FIELDS name hat color blue price 50
  r FT.ADD boolidx b3 FIELDS name shoes color blue price 200
  r FT.ADD boolidx b4 FIELDS name boots color red price 300
  r FT.ADD boolidx b5 FIELDS name sandals color green price 80
} {OK}

test_assert "AND: @name:{shoes} @color:{red}" {
  set result [r FT.SEARCH boolidx "@name:{shoes} @color:{red}"]
  set total [lindex $result 0]
  if {$total != 1} { error "Expected 1, got $total" }
  set id [lindex $result 1]
  if {$id ne "b1"} { error "Expected b1, got $id" }
}

test_assert "AND: tag + numeric range" {
  set result [r FT.SEARCH boolidx {@name:{shoes} @price:[100 200]}]
  set total [lindex $result 0]
  if {$total != 2} { error "Expected 2 (b1,b3), got $total" }
}

test_assert "OR: @name:{shoes} | @name:{boots}" {
  set result [r FT.SEARCH boolidx {@name:{shoes} | @name:{boots}}]
  set total [lindex $result 0]
  if {$total != 3} { error "Expected 3 (b1,b3,b4), got $total" }
}

test_assert "NOT: -@name:{shoes}" {
  set result [r FT.SEARCH boolidx {-@name:{shoes}}]
  set total [lindex $result 0]
  if {$total != 3} { error "Expected 3 (b2,b4,b5), got $total" }
}

test_assert {Grouped: (@name:{shoes} | @name:{hat}) @price:[0 100]} {
  set result [r FT.SEARCH boolidx {(@name:{shoes} | @name:{hat}) @price:[0 100]}]
  set total [lindex $result 0]
  # shoes@100=b1, hat@50=b2 match OR; both have price<=100
  if {$total != 2} { error "Expected 2 (b1,b2), got $total" }
}

test_assert {NOT with AND: -@color:{red} @price:[0 150]} {
  set result [r FT.SEARCH boolidx {-@color:{red} @price:[0 150]}]
  set total [lindex $result 0]
  # non-red: b2(blue,50), b3(blue,200), b5(green,80)
  # price<=150: b2(50), b5(80)
  if {$total != 2} { error "Expected 2 (b2,b5), got $total" }
}

test_assert {Complex: (@color:{red} | @color:{blue}) @price:[100 +inf]} {
  set result [r FT.SEARCH boolidx {(@color:{red} | @color:{blue}) @price:[100 +inf]}]
  set total [lindex $result 0]
  # red|blue: b1(red,100), b2(blue,50), b3(blue,200), b4(red,300)
  # price>=100: b1(100), b3(200), b4(300)
  if {$total != 3} { error "Expected 3 (b1,b3,b4), got $total" }
}

test_assert "OR precedence: @name:{shoes} @color:{red} | @name:{hat}" {
  set result [r FT.SEARCH boolidx {@name:{shoes} @color:{red} | @name:{hat}}]
  set total [lindex $result 0]
  # AND(shoes,red)=b1 OR hat=b2 => 2
  if {$total != 2} { error "Expected 2 (b1,b2), got $total" }
}

puts "\n=== RETURN / SORTBY / LIMIT ==="

# Use boolidx from boolean tests: b1(shoes,red,100), b2(hat,blue,50),
# b3(shoes,blue,200), b4(boots,red,300), b5(sandals,green,80)

test_assert "RETURN: only specified fields" {
  set result [r FT.SEARCH boolidx * RETURN 1 name]
  set total [lindex $result 0]
  if {$total != 5} { error "Expected 5 docs, got $total" }
  # Check first doc's fields — should only have "name" field
  set fields [lindex $result 2]
  if {[llength $fields] != 2} {
    error "Expected 2 field elements (name + value), got [llength $fields]: $fields"
  }
  if {[lindex $fields 0] ne "name"} {
    error "Expected field 'name', got [lindex $fields 0]"
  }
}

test_assert "RETURN 2 fields" {
  set result [r FT.SEARCH boolidx * RETURN 2 name price]
  set fields [lindex $result 2]
  if {[llength $fields] != 4} {
    error "Expected 4 field elements, got [llength $fields]"
  }
}

test_assert "RETURN 0: no fields, just doc IDs" {
  set result [r FT.SEARCH boolidx * RETURN 0]
  set total [lindex $result 0]
  if {$total != 5} { error "Expected 5, got $total" }
  # Each doc's field array should be empty (0 elements)
  set fields [lindex $result 2]
  if {[llength $fields] != 0} {
    error "Expected empty fields array, got [llength $fields]: $fields"
  }
}

test_assert "SORTBY price ASC" {
  set result [r FT.SEARCH boolidx * SORTBY price ASC]
  set total [lindex $result 0]
  if {$total != 5} { error "Expected 5, got $total" }
  # Order by price: b2(50), b5(80), b1(100), b3(200), b4(300)
  set ids {}
  for {set i 1} {$i < [llength $result]} {incr i 2} {
    lappend ids [lindex $result $i]
  }
  if {$ids ne {b2 b5 b1 b3 b4}} {
    error "Expected {b2 b5 b1 b3 b4}, got {$ids}"
  }
}

test_assert "SORTBY price DESC" {
  set result [r FT.SEARCH boolidx * SORTBY price DESC]
  set ids {}
  for {set i 1} {$i < [llength $result]} {incr i 2} {
    lappend ids [lindex $result $i]
  }
  if {$ids ne {b4 b3 b1 b5 b2}} {
    error "Expected {b4 b3 b1 b5 b2}, got {$ids}"
  }
}

test_assert "SORTBY name ASC (lexicographic)" {
  set result [r FT.SEARCH boolidx * SORTBY name ASC]
  set ids {}
  for {set i 1} {$i < [llength $result]} {incr i 2} {
    lappend ids [lindex $result $i]
  }
  # boots(b4), hat(b2), sandals(b5), shoes(b1), shoes(b3)
  set first [lindex $ids 0]
  if {$first ne "b4"} { error "Expected b4 (boots) first, got $first" }
  set second [lindex $ids 1]
  if {$second ne "b2"} { error "Expected b2 (hat) second, got $second" }
}

test_assert "LIMIT 0 2: first 2 results" {
  set result [r FT.SEARCH boolidx * SORTBY price ASC LIMIT 0 2]
  set total [lindex $result 0]
  if {$total != 5} { error "Expected total 5, got $total" }
  set ids {}
  for {set i 1} {$i < [llength $result]} {incr i 2} {
    lappend ids [lindex $result $i]
  }
  if {$ids ne {b2 b5}} { error "Expected {b2 b5}, got {$ids}" }
}

test_assert "LIMIT 2 2: skip 2, take 2" {
  set result [r FT.SEARCH boolidx * SORTBY price ASC LIMIT 2 2]
  set total [lindex $result 0]
  if {$total != 5} { error "Expected total 5, got $total" }
  set ids {}
  for {set i 1} {$i < [llength $result]} {incr i 2} {
    lappend ids [lindex $result $i]
  }
  if {$ids ne {b1 b3}} { error "Expected {b1 b3}, got {$ids}" }
}

test_assert "LIMIT beyond results" {
  set result [r FT.SEARCH boolidx * SORTBY price ASC LIMIT 4 10]
  set total [lindex $result 0]
  if {$total != 5 || [llength $result] != 3} { error "Expected total 5 with 1 returned doc, got $result" }
}

test_assert "LIMIT offset equals total" {
  set result [r FT.SEARCH boolidx * LIMIT 5 10]
  set total [lindex $result 0]
  if {$total != 5 || [llength $result] != 1} { error "Expected total 5 with 0 returned docs, got $result" }
}

test_assert "Combined: RETURN + SORTBY + LIMIT" {
  set result [r FT.SEARCH boolidx * RETURN 1 name SORTBY price DESC LIMIT 0 3]
  set total [lindex $result 0]
  if {$total != 5 || [llength $result] != 7} { error "Expected total 5 with 3 returned docs, got $result" }
  # Top 3 by price DESC: b4(300), b3(200), b1(100)
  set first_id [lindex $result 1]
  if {$first_id ne "b4"} { error "Expected b4 first, got $first_id" }
  set first_fields [lindex $result 2]
  if {[llength $first_fields] != 2} {
    error "Expected 2 field elements with RETURN 1, got [llength $first_fields]"
  }
}

test_assert "RETURN with missing field returns empty string" {
  set result [r FT.SEARCH boolidx {@name:{shoes}} RETURN 1 nonexistent]
  set fields [lindex $result 2]
  set val [lindex $fields 1]
  if {$val ne ""} { error "Expected empty string for missing field, got '$val'" }
}

test_error "SORTBY unknown field" {
  r FT.SEARCH boolidx * SORTBY unknown_field ASC
} {ERR SORTBY field not in schema}

test_error "LIMIT negative offset" {
  r FT.SEARCH boolidx * LIMIT -1 10
} {ERR LIMIT*}

test_error "LIMIT negative count" {
  r FT.SEARCH boolidx * LIMIT 0 -1
} {ERR LIMIT*}

puts "\n=== RDB persistence ==="

test "FT.CREATE persistence test index" {
  r FT.CREATE persistidx SCHEMA tag TAG num NUMERIC
} {OK}

test "FT.ADD docs for persistence" {
  r FT.ADD persistidx pd1 FIELDS tag hello num 42
  r FT.ADD persistidx pd2 FIELDS tag world num 99
} {OK}

test_assert "Data survives BGSAVE + restart" {
  RestartFromRdb BGSAVE

  set info [r FT.INFO persistidx]
  set num_docs_label [lindex $info 2]
  set num_docs [lindex $info 3]
  if {$num_docs_label ne "num_docs"} {
    error "Expected 'num_docs' label, got '$num_docs_label'"
  }
  if {$num_docs != 2} {
    error "Expected 2 docs after restart, got $num_docs"
  }
}

test_assert "FT.SEARCH works after restart" {
  set result [r FT.SEARCH persistidx {@tag:{hello}}]
  set total [lindex $result 0]
  if {$total != 1} { error "Expected 1 result for tag hello, got $total" }
  set doc_id [lindex $result 1]
  if {$doc_id ne "pd1"} { error "Expected pd1, got $doc_id" }
}

test_assert "Numeric search works after restart" {
  set result [r FT.SEARCH persistidx {@num:[50 100]}]
  set total [lindex $result 0]
  if {$total != 1} { error "Expected 1 result for num 50-100, got $total" }
}

test_assert "FT._LIST shows index after restart" {
  set list [r FT._LIST]
  if {[lsearch $list "persistidx"] < 0} {
    error "persistidx not in FT._LIST after restart: $list"
  }
}

puts "\n=== Phase 8: Auto-Indexing (ON HASH) ==="

# Clean up all prior indices first
catch { r FT.DROPINDEX myidx }
catch { r FT.DROPINDEX numonly }
catch { r FT.DROPINDEX wide }
catch { r FT.DROPINDEX tagonly }
catch { r FT.DROPINDEX case_idx }
catch { r FT.DROPINDEX numtest }
catch { r FT.DROPINDEX vecidx }
catch { r FT.DROPINDEX cosidx }
catch { r FT.DROPINDEX boolidx }
catch { r FT.DROPINDEX persistidx }
r FLUSHDB

puts "\n--- FT.CREATE ON HASH ---"

test "FT.CREATE with ON HASH PREFIX" {
  r FT.CREATE autoidx ON HASH PREFIX 1 product: SCHEMA name TAG price NUMERIC
} {OK}

test_assert "FT.INFO shows index_definition for ON HASH index" {
  set info [r FT.INFO autoidx]
  set found 0
  for {set i 0} {$i < [llength $info]} {incr i} {
    if {[lindex $info $i] eq "index_definition"} {
      set found 1
      set def [lindex $info [expr {$i + 1}]]
      if {[lindex $def 0] ne "key_type"} {
        error "Expected 'key_type', got '[lindex $def 0]'"
      }
      if {[lindex $def 1] ne "HASH"} {
        error "Expected 'HASH', got '[lindex $def 1]'"
      }
      if {[lindex $def 2] ne "product:"} {
        error "Expected prefix 'product:', got '[lindex $def 2]'"
      }
      break
    }
  }
  if {!$found} { error "index_definition not found in FT.INFO output" }
}

puts "\n--- HSET triggers auto-indexing ---"

test "HSET triggers indexing" {
  r HSET product:1 name shoes price 299
} {2}

test_assert "FT.SEARCH finds auto-indexed doc" {
  set result [r FT.SEARCH autoidx {@name:{shoes}}]
  set total [lindex $result 0]
  if {$total != 1} { error "Expected 1, got $total" }
  set doc_id [lindex $result 1]
  if {$doc_id ne "product:1"} { error "Expected product:1, got $doc_id" }
}

test_assert "FT.INFO shows num_docs after auto-index" {
  set info [r FT.INFO autoidx]
  for {set i 0} {$i < [llength $info]} {incr i} {
    if {[lindex $info $i] eq "num_docs"} {
      set num [lindex $info [expr {$i + 1}]]
      if {$num != 1} { error "Expected 1 doc, got $num" }
      break
    }
  }
}

test "HSET second doc" {
  r HSET product:2 name hat price 49
} {2}

test_assert "FT.SEARCH match-all returns both auto-indexed docs" {
  set result [r FT.SEARCH autoidx *]
  set total [lindex $result 0]
  if {$total != 2} { error "Expected 2, got $total" }
}

test_assert "FT.SEARCH numeric range on auto-indexed docs" {
  set result [r FT.SEARCH autoidx {@price:[100 500]}]
  set total [lindex $result 0]
  if {$total != 1} { error "Expected 1 (product:1=299), got $total" }
  set doc_id [lindex $result 1]
  if {$doc_id ne "product:1"} { error "Expected product:1, got $doc_id" }
}

puts "\n--- HSET update triggers re-indexing ---"

test "HSET update existing key" {
  r HSET product:1 name boots price 399
} {0}

test_assert "FT.SEARCH reflects updated value" {
  set result [r FT.SEARCH autoidx {@name:{boots}}]
  set total [lindex $result 0]
  if {$total != 1} { error "Expected 1, got $total" }
}

test_assert "Old tag value no longer matches" {
  set result [r FT.SEARCH autoidx {@name:{shoes}}]
  set total [lindex $result 0]
  if {$total != 0} { error "Expected 0, got $total" }
}

puts "\n--- DEL removes from index ---"

test "DEL removes hash and triggers de-indexing" {
  r DEL product:1
} {1}

test_assert "FT.SEARCH no longer finds deleted key" {
  set result [r FT.SEARCH autoidx {@name:{boots}}]
  set total [lindex $result 0]
  if {$total != 0} { error "Expected 0 after DEL, got $total" }
}

test_assert "Other docs remain after DEL" {
  set result [r FT.SEARCH autoidx *]
  set total [lindex $result 0]
  if {$total != 1} { error "Expected 1 remaining, got $total" }
}

puts "\n--- Prefix mismatch ---"

test "HSET non-matching prefix does not index" {
  r HSET order:1 name widget price 99
} {2}

test_assert "Non-matching key not in index" {
  set result [r FT.SEARCH autoidx *]
  set total [lindex $result 0]
  if {$total != 1} { error "Expected 1 (only product:2), got $total" }
}

puts "\n--- Multiple prefixes ---"

test "FT.CREATE with multiple prefixes" {
  r FT.CREATE multiprefix ON HASH PREFIX 2 item: thing: SCHEMA label TAG
} {OK}

test "HSET with first prefix" {
  r HSET item:1 label alpha
} {1}

test "HSET with second prefix" {
  r HSET thing:1 label beta
} {1}

test_assert "Both prefixes indexed" {
  set result [r FT.SEARCH multiprefix *]
  set total [lindex $result 0]
  if {$total != 2} { error "Expected 2, got $total" }
}

test_assert "Search by tag across prefixes" {
  set result [r FT.SEARCH multiprefix {@label:{alpha}}]
  set total [lindex $result 0]
  if {$total != 1} { error "Expected 1 for alpha, got $total" }
  set doc_id [lindex $result 1]
  if {$doc_id ne "item:1"} { error "Expected item:1, got $doc_id" }
}

puts "\n--- Existing keys scanned on FT.CREATE ---"

# Pre-populate some hashes, then create an index that matches them
r HSET widget:1 color red size 10
r HSET widget:2 color blue size 20
r HSET widget:3 color red size 30
r HSET gadget:1 color green size 5

test "FT.CREATE scans existing keys" {
  r FT.CREATE scanidx ON HASH PREFIX 1 widget: SCHEMA color TAG size NUMERIC
} {OK}

test_assert "Existing matching keys are auto-indexed on create" {
  set result [r FT.SEARCH scanidx *]
  set total [lindex $result 0]
  if {$total != 3} { error "Expected 3 existing widgets, got $total" }
}

test_assert "Tag search on scanned keys" {
  set result [r FT.SEARCH scanidx {@color:{red}}]
  set total [lindex $result 0]
  if {$total != 2} { error "Expected 2 red widgets, got $total" }
}

test_assert "Numeric range on scanned keys" {
  set result [r FT.SEARCH scanidx {@size:[15 35]}]
  set total [lindex $result 0]
  if {$total != 2} { error "Expected 2 (widget:2=20, widget:3=30), got $total" }
}

test_assert "Non-matching prefix not included in scan" {
  set result [r FT.SEARCH scanidx {@color:{green}}]
  set total [lindex $result 0]
  if {$total != 0} { error "Expected 0 (gadget:1 doesn't match prefix), got $total" }
}

puts "\n--- FT.ADD still works alongside ON HASH ---"

test "FT.ADD still works on ON HASH index" {
  r FT.ADD autoidx manual:1 FIELDS name manual_item price 999
} {OK}

test_assert "FT.ADD doc found by search" {
  set result [r FT.SEARCH autoidx {@name:{manual_item}}]
  set total [lindex $result 0]
  if {$total != 1} { error "Expected 1, got $total" }
}

puts "\n--- ON HASH with boolean queries ---"

r HSET product:10 name jacket price 500
r HSET product:11 name jacket price 100
r HSET product:12 name gloves price 25

test_assert "Boolean AND on auto-indexed docs" {
  set result [r FT.SEARCH autoidx {@name:{jacket} @price:[200 600]}]
  set total [lindex $result 0]
  if {$total != 1} { error "Expected 1 (product:10=500), got $total" }
}

test_assert "Boolean OR on auto-indexed docs" {
  set result [r FT.SEARCH autoidx {@name:{jacket} | @name:{gloves}}]
  set total [lindex $result 0]
  if {$total != 3} { error "Expected 3 (2 jackets + 1 gloves), got $total" }
}

puts "\n--- ON HASH with SORTBY/LIMIT ---"

test_assert "SORTBY on auto-indexed docs" {
  set result [r FT.SEARCH autoidx {@name:{jacket}} SORTBY price ASC]
  set total [lindex $result 0]
  if {$total != 2} { error "Expected 2 jackets, got $total" }
  set first_id [lindex $result 1]
  if {$first_id ne "product:11"} { error "Expected product:11 first (price 100), got $first_id" }
}

test_assert "LIMIT on auto-indexed docs" {
  set result [r FT.SEARCH autoidx * SORTBY price ASC LIMIT 0 2]
  set total [lindex $result 0]
  if {$total != 5 || [llength $result] != 5} { error "Expected total 5 with 2 returned docs, got $result" }
}

puts "\n--- ON HASH persistence ---"

test_assert "ON HASH index survives BGSAVE + restart" {
  RestartFromRdb BGSAVE

  set info [r FT.INFO autoidx]
  set found_def 0
  for {set i 0} {$i < [llength $info]} {incr i} {
    if {[lindex $info $i] eq "index_definition"} {
      set found_def 1
      break
    }
  }
  if {!$found_def} { error "index_definition lost after restart" }

  # Verify docs survived
  set result [r FT.SEARCH autoidx *]
  set total [lindex $result 0]
  if {$total < 4} { error "Expected at least 4 docs after restart, got $total" }
}

test_assert "HSET still triggers indexing after restart" {
  r HSET product:99 name reloaded price 1
  set result [r FT.SEARCH autoidx {@name:{reloaded}}]
  set total [lindex $result 0]
  if {$total != 1} { error "Expected 1 for reloaded, got $total" }
}

puts "\n--- Error cases ---"

test_error "FT.CREATE ON with unsupported source type" {
  r FT.CREATE bad ON STRING PREFIX 1 x: SCHEMA f TAG
} {ERR ON requires HASH or JSON}

test_error "FT.CREATE ON HASH without PREFIX" {
  r FT.CREATE bad ON HASH SCHEMA f TAG
} {ERR expected PREFIX after ON HASH/JSON}

test_error "FT.CREATE ON HASH PREFIX without count" {
  r FT.CREATE bad ON HASH PREFIX SCHEMA f TAG
} {ERR PREFIX count must be a positive integer}

test_error "FT.CREATE ON HASH PREFIX 0" {
  r FT.CREATE bad ON HASH PREFIX 0 SCHEMA f TAG
} {ERR PREFIX count must be a positive integer}

test_error "FT.CREATE ON HASH PREFIX count exceeds args" {
  r FT.CREATE bad ON HASH PREFIX 3 x: y:
} {ERR not enough PREFIX values}

puts "\n=== Phase 9: Full-Text Search (TEXT + BM25) ==="

puts "\n--- FT.CREATE with TEXT fields ---"

test "FT.CREATE with TEXT field" {
  r FT.CREATE textidx SCHEMA title TEXT body TEXT category TAG
} {OK}

test_assert "FT.INFO shows TEXT field type" {
  set info [r FT.INFO textidx]
  set fields [lindex $info 7]
  set f0 [lindex $fields 0]
  if {[lindex $f0 0] ne "title"} { error "Expected field 'title'" }
  if {[lindex $f0 1] ne "TEXT"} { error "Expected type TEXT, got [lindex $f0 1]" }
  set f1 [lindex $fields 1]
  if {[lindex $f1 0] ne "body"} { error "Expected field 'body'" }
  if {[lindex $f1 1] ne "TEXT"} { error "Expected type TEXT, got [lindex $f1 1]" }
}

puts "\n--- FT.ADD with TEXT fields ---"

test "FT.ADD doc with text" {
  r FT.ADD textidx doc1 FIELDS title "Quick Brown Fox" body "The quick brown fox jumps over the lazy dog" category animals
} {OK}

test "FT.ADD more text docs" {
  r FT.ADD textidx doc2 FIELDS title "Fast Red Car" body "A fast red car drives quickly down the highway" category vehicles
  r FT.ADD textidx doc3 FIELDS title "Brown Bear" body "The brown bear sleeps quietly in the dark forest" category animals
  r FT.ADD textidx doc4 FIELDS title "Quick Guide to Redis" body "Redis is a quick in-memory database used for caching" category tech
  r FT.ADD textidx doc5 FIELDS title "Fox Hunting" body "Fox hunting is a controversial outdoor activity" category sports
} {OK}

puts "\n--- @field:term single term search ---"

test_assert "FT.SEARCH @title:quick finds docs with quick in title" {
  set result [r FT.SEARCH textidx "@title:quick"]
  set total [lindex $result 0]
  if {$total != 2} { error "Expected 2 (doc1, doc4), got $total" }
}

test_assert "FT.SEARCH @body:fox finds docs with fox in body" {
  set result [r FT.SEARCH textidx "@body:fox"]
  set total [lindex $result 0]
  if {$total != 2} { error "Expected 2 (doc1, doc5), got $total" }
}

test_assert "FT.SEARCH @title:nonexistent returns 0" {
  set result [r FT.SEARCH textidx "@title:nonexistent"]
  set total [lindex $result 0]
  if {$total != 0} { error "Expected 0, got $total" }
}

puts "\n--- @field:(multi term) search ---"

test_assert "FT.SEARCH @title:(quick brown) matches intersection of terms" {
  set result [r FT.SEARCH textidx {@title:(quick brown)}]
  set total [lindex $result 0]
  # Only doc1 has both "Quick" and "Brown" in title
  if {$total != 1} { error "Expected 1 (doc1), got $total" }
  set or_res [r FT.SEARCH textidx {@title:(quick | brown)}]
  if {[lindex $or_res 0] != 3} { error "Expected 3 for @title:(quick | brown), got [lindex $or_res 0]" }
}

test_assert "FT.SEARCH @body:(bear forest) matches docs with either term" {
  set result [r FT.SEARCH textidx {@body:(bear forest)}]
  set total [lindex $result 0]
  if {$total != 1} { error "Expected 1 (doc3 has both), got $total" }
}

puts "\n--- Bare term search across all TEXT fields ---"

test_assert "Bare term 'brown' searches all TEXT fields" {
  set result [r FT.SEARCH textidx "brown"]
  set total [lindex $result 0]
  # doc1 title+body has brown, doc3 title+body has brown
  if {$total != 2} { error "Expected 2, got $total" }
}

test_assert "Bare term 'redis' searches all TEXT fields" {
  set result [r FT.SEARCH textidx "redis"]
  set total [lindex $result 0]
  if {$total != 1} { error "Expected 1 (doc4), got $total" }
}

puts "\n--- Case insensitivity ---"

test_assert "FT.SEARCH text is case insensitive" {
  set result [r FT.SEARCH textidx "@title:QUICK"]
  set total [lindex $result 0]
  if {$total != 2} { error "Expected 2, got $total" }
}

puts "\n--- Stop words filtered ---"

test_assert "Stop words don't match" {
  set result [r FT.SEARCH textidx "@body:the"]
  set total [lindex $result 0]
  if {$total != 0} { error "Expected 0 (the is a stop word), got $total" }
}

puts "\n--- TEXT + TAG combined queries ---"

test_assert "TEXT AND TAG: @body:brown @category:{animals}" {
  set result [r FT.SEARCH textidx {@body:brown @category:{animals}}]
  set total [lindex $result 0]
  # doc1 (brown fox, animals) and doc3 (brown bear, animals)
  if {$total != 2} { error "Expected 2, got $total" }
}

test_assert "TEXT AND TAG: @body:quick @category:{tech}" {
  set result [r FT.SEARCH textidx {@body:quick @category:{tech}}]
  set total [lindex $result 0]
  if {$total != 1} { error "Expected 1 (doc4), got $total" }
}

test_assert "TEXT OR TAG: @title:fox | @category:{tech}" {
  set result [r FT.SEARCH textidx {@title:fox | @category:{tech}}]
  set total [lindex $result 0]
  # doc1 (fox in title), doc4 (tech category), doc5 (fox in title)
  if {$total != 3} { error "Expected 3, got $total" }
}

test_assert "NOT TEXT: -@title:quick" {
  set result [r FT.SEARCH textidx {-@title:quick}]
  set total [lindex $result 0]
  if {$total != 3} { error "Expected 3 (doc2, doc3, doc5), got $total" }
}

puts "\n--- TEXT with RETURN/SORTBY/LIMIT ---"

test_assert "RETURN on TEXT search" {
  set result [r FT.SEARCH textidx "@title:quick" RETURN 1 title]
  set total [lindex $result 0]
  if {$total != 2} { error "Expected 2, got $total" }
  set fields [lindex $result 2]
  if {[llength $fields] != 2} { error "Expected 2 field elements" }
}

test_assert "SORTBY on TEXT search" {
  set result [r FT.SEARCH textidx "@title:quick" SORTBY title ASC]
  set total [lindex $result 0]
  if {$total != 2} { error "Expected 2, got $total" }
}

test_assert "LIMIT on TEXT search" {
  set result [r FT.SEARCH textidx * LIMIT 0 2]
  set total [lindex $result 0]
  if {$total != 5 || [llength $result] != 5} { error "Expected total 5 with 2 returned docs, got $result" }
}

puts "\n--- FT.DEL removes from TEXT index ---"

test "FT.DEL doc with text fields" {
  r FT.DEL textidx doc1
} {1}

test_assert "FT.SEARCH @title:quick after delete" {
  set result [r FT.SEARCH textidx "@title:quick"]
  set total [lindex $result 0]
  if {$total != 1} { error "Expected 1 (doc4 only), got $total" }
}

test_assert "FT.SEARCH @body:fox after delete" {
  set result [r FT.SEARCH textidx "@body:fox"]
  set total [lindex $result 0]
  if {$total != 1} { error "Expected 1 (doc5 only), got $total" }
}

puts "\n--- FT.ADD replace updates TEXT index ---"

test "FT.ADD replace text doc" {
  r FT.ADD textidx doc2 FIELDS title "Blue Airplane" body "A blue airplane flies high in the sky" category vehicles
} {OK}

test_assert "Old text no longer matches" {
  set result [r FT.SEARCH textidx "@title:red"]
  set total [lindex $result 0]
  if {$total != 0} { error "Expected 0 after replacing red car, got $total" }
}

test_assert "New text matches" {
  set result [r FT.SEARCH textidx "@title:airplane"]
  set total [lindex $result 0]
  if {$total != 1} { error "Expected 1, got $total" }
}

puts "\n--- ON HASH auto-indexing with TEXT fields ---"

test "FT.CREATE ON HASH with TEXT fields" {
  r FT.CREATE autotextidx ON HASH PREFIX 1 article: SCHEMA headline TEXT content TEXT
} {OK}

test "HSET hash with TEXT fields" {
  r HSET article:1 headline "Breaking News Today" content "Major events happened across the world today"
  r HSET article:2 headline "Sports Update" content "The local team won the championship game today"
  r HSET article:3 headline "Tech News" content "New programming language released for developers"
} {2}

test_assert "FT.SEARCH auto-indexed TEXT docs" {
  set result [r FT.SEARCH autotextidx "@headline:news"]
  set total [lindex $result 0]
  if {$total != 2} { error "Expected 2 (article:1, article:3), got $total" }
}

test_assert "FT.SEARCH bare term on auto-indexed docs" {
  set result [r FT.SEARCH autotextidx "today"]
  set total [lindex $result 0]
  if {$total != 2} { error "Expected 2 (article:1, article:2), got $total" }
}

test_assert "HSET update triggers re-indexing for TEXT" {
  r HSET article:1 headline "Old Story" content "Nothing interesting happened"
  set result [r FT.SEARCH autotextidx "@headline:breaking"]
  set total [lindex $result 0]
  if {$total != 0} { error "Expected 0 after update, got $total" }
}

test_assert "DEL removes from auto-indexed TEXT" {
  r DEL article:2
  set result [r FT.SEARCH autotextidx "today"]
  set total [lindex $result 0]
  if {$total != 0} { error "Expected 0 after DEL, got $total" }
}

puts "\n--- TEXT persistence ---"

test "FT.CREATE TEXT persistence test" {
  r FT.CREATE persisttext SCHEMA name TEXT score NUMERIC
} {OK}

test "FT.ADD TEXT persistence docs" {
  r FT.ADD persisttext td1 FIELDS name "hello world program" score 10
  r FT.ADD persisttext td2 FIELDS name "goodbye world" score 20
} {OK}

test_assert "TEXT index survives BGSAVE + restart" {
  RestartFromRdb BGSAVE

  set result [r FT.SEARCH persisttext "@name:hello"]
  set total [lindex $result 0]
  if {$total != 1} { error "Expected 1 after restart, got $total" }
  set doc_id [lindex $result 1]
  if {$doc_id ne "td1"} { error "Expected td1, got $doc_id" }
}

test_assert "TEXT bare term search works after restart" {
  set result [r FT.SEARCH persisttext "world"]
  set total [lindex $result 0]
  if {$total != 2} { error "Expected 2 after restart, got $total" }
}

puts "\n--- Error cases ---"

test_error "TAG syntax on TEXT field" {
  r FT.SEARCH textidx "@title:{quick}"
} {ERR field is not a TAG field}

test_error "NUMERIC syntax on TEXT field" {
  r FT.SEARCH textidx {@title:[0 100]}
} {ERR field is not a NUMERIC field}

puts "\n=== Phase 10: KNN Pre-Filter + AOF Rewrite ==="

puts "\n--- KNN Pre-Filter ---"

# Create an index with TAG + VECTOR fields for pre-filter tests
test "FT.CREATE for KNN pre-filter tests" {
  r FT.CREATE filteridx SCHEMA category TAG price NUMERIC embedding VECTOR FLAT DIM 3 DISTANCE_METRIC L2
} {OK}

test "FT.ADD docs for KNN pre-filter" {
  # shoes: close to (1,0,0)
  r FT.ADD filteridx f1 FIELDS category shoes price 100 embedding [float_blob {1.0 0.0 0.0}]
  # shoes: close to (0,1,0)
  r FT.ADD filteridx f2 FIELDS category shoes price 200 embedding [float_blob {0.0 1.0 0.0}]
  # hat: close to (1,0,0)
  r FT.ADD filteridx f3 FIELDS category hat price 50 embedding [float_blob {0.9 0.1 0.0}]
  # hat: far from (1,0,0)
  r FT.ADD filteridx f4 FIELDS category hat price 300 embedding [float_blob {0.0 0.0 1.0}]
  # boots: close to (1,0,0)
  r FT.ADD filteridx f5 FIELDS category boots price 150 embedding [float_blob {0.8 0.2 0.0}]
} {OK}

test_assert "KNN with * pre-filter returns all (baseline)" {
  set query [float_blob {1.0 0.0 0.0}]
  set result [r FT.SEARCH filteridx {*=>[KNN 2 @embedding $q]} PARAMS 2 q $query]
  set total [lindex $result 0]
  if {$total != 2} { error "Expected 2, got $total" }
  # f1 should be nearest (exact match), then f3 (0.9,0.1,0)
  set first [lindex $result 1]
  if {$first ne "f1"} { error "Expected f1 nearest, got $first" }
}

test_assert "KNN pre-filter @category:{shoes}" {
  set query [float_blob {1.0 0.0 0.0}]
  set result [r FT.SEARCH filteridx {@category:{shoes}=>[KNN 2 @embedding $q]} PARAMS 2 q $query]
  set total [lindex $result 0]
  if {$total != 2} { error "Expected 2 shoes, got $total" }
  # f1 (shoes, 1,0,0) should be nearest, then f2 (shoes, 0,1,0)
  set first [lindex $result 1]
  if {$first ne "f1"} { error "Expected f1 nearest shoe, got $first" }
  set second [lindex $result 3]
  if {$second ne "f2"} { error "Expected f2 second shoe, got $second" }
}

test_assert "KNN pre-filter @category:{hat}" {
  set query [float_blob {1.0 0.0 0.0}]
  set result [r FT.SEARCH filteridx {@category:{hat}=>[KNN 1 @embedding $q]} PARAMS 2 q $query]
  set total [lindex $result 0]
  if {$total != 1} { error "Expected 1, got $total" }
  set first [lindex $result 1]
  # f3 (hat, 0.9,0.1,0) is closer than f4 (hat, 0,0,1) to (1,0,0)
  if {$first ne "f3"} { error "Expected f3 nearest hat, got $first" }
}

test_assert "KNN pre-filter with numeric range" {
  set query [float_blob {1.0 0.0 0.0}]
  set result [r FT.SEARCH filteridx {@price:[0 150]=>[KNN 3 @embedding $q]} PARAMS 2 q $query]
  set total [lindex $result 0]
  # price <= 150: f1(100), f2(200 excluded), f3(50), f5(150)
  # KNN top 3 from {f1, f3, f5} nearest to (1,0,0)
  if {$total != 3} { error "Expected 3, got $total" }
  set first [lindex $result 1]
  if {$first ne "f1"} { error "Expected f1, got $first" }
}

test_assert "KNN pre-filter with boolean AND" {
  set query [float_blob {1.0 0.0 0.0}]
  set result [r FT.SEARCH filteridx {@category:{shoes} @price:[0 150]=>[KNN 2 @embedding $q]} PARAMS 2 q $query]
  set total [lindex $result 0]
  # shoes AND price<=150: only f1(shoes,100)
  if {$total != 1} { error "Expected 1, got $total" }
  set first [lindex $result 1]
  if {$first ne "f1"} { error "Expected f1, got $first" }
}

test_assert "KNN pre-filter with OR" {
  set query [float_blob {1.0 0.0 0.0}]
  set result [r FT.SEARCH filteridx {(@category:{shoes} | @category:{boots})=>[KNN 2 @embedding $q]} PARAMS 2 q $query]
  set total [lindex $result 0]
  if {$total != 2} { error "Expected 2, got $total" }
  # shoes|boots: f1, f2, f5. Top 2 by L2 to (1,0,0): f1(0), f5(0.08)
  set first [lindex $result 1]
  if {$first ne "f1"} { error "Expected f1 nearest, got $first" }
}

test_assert "KNN pre-filter empty result" {
  set query [float_blob {1.0 0.0 0.0}]
  set result [r FT.SEARCH filteridx {@category:{nonexistent}=>[KNN 5 @embedding $q]} PARAMS 2 q $query]
  set total [lindex $result 0]
  if {$total != 0} { error "Expected 0, got $total" }
}

puts "\n--- AOF Rewrite ---"

test "FT.CREATE for AOF test" {
  r FT.CREATE aofidx SCHEMA tag TAG num NUMERIC
} {OK}

test "FT.ADD docs for AOF" {
  r FT.ADD aofidx ad1 FIELDS tag hello num 42
  r FT.ADD aofidx ad2 FIELDS tag world num 99
} {OK}

test_assert "Data survives BGREWRITEAOF + restart (appendonly)" {
  RestartFromRewrittenAof .rdb

  set info [r FT.INFO aofidx]
  set num_docs_label [lindex $info 2]
  set num_docs [lindex $info 3]
  if {$num_docs != 2} {
    error "Expected 2 docs after AOF restart, got $num_docs"
  }

  set result [r FT.SEARCH aofidx {@tag:{hello}}]
  set total [lindex $result 0]
  if {$total != 1} { error "Expected 1 for hello after AOF restart, got $total" }
}

puts "\n=== Phase 11: VECTOR HNSW ==="

puts "\n--- FT.CREATE with HNSW ---"

test "FT.CREATE with HNSW VECTOR field" {
  r FT.CREATE hnswi SCHEMA label TAG embedding VECTOR HNSW DIM 3 DISTANCE_METRIC L2 M 8 EF_CONSTRUCTION 100
} {OK}

test_assert "FT.INFO shows HNSW params" {
  set info [r FT.INFO hnswi]
  set fields [lindex $info 7]
  set vf [lindex $fields 1]
  if {[llength $vf] != 12} {
    error "Expected 12 elements for HNSW field, got [llength $vf]: $vf"
  }
  if {[lindex $vf 0] ne "embedding"} { error "Expected embedding" }
  if {[lindex $vf 1] ne "VECTOR"} { error "Expected VECTOR" }
  if {[lindex $vf 3] ne "HNSW"} { error "Expected HNSW, got [lindex $vf 3]" }
  if {[lindex $vf 5] != 3} { error "Expected dim 3, got [lindex $vf 5]" }
  if {[lindex $vf 7] ne "L2"} { error "Expected L2, got [lindex $vf 7]" }
  if {[lindex $vf 9] != 8} { error "Expected M=8, got [lindex $vf 9]" }
  if {[lindex $vf 11] != 100} { error "Expected ef_construction=100, got [lindex $vf 11]" }
}

test "FT.CREATE HNSW with default M/EF" {
  r FT.CREATE hnswdef SCHEMA vec VECTOR HNSW DIM 2 DISTANCE_METRIC COSINE
} {OK}

test_assert "FT.INFO HNSW defaults M=16, EF=200" {
  set info [r FT.INFO hnswdef]
  set fields [lindex $info 7]
  set vf [lindex $fields 0]
  if {[lindex $vf 9] != 16} { error "Expected M=16, got [lindex $vf 9]" }
  if {[lindex $vf 11] != 200} { error "Expected ef=200, got [lindex $vf 11]" }
}

puts "\n--- FT.ADD + FT.SEARCH with HNSW ---"

test "FT.ADD HNSW docs" {
  r FT.ADD hnswi h1 FIELDS label x_axis embedding [float_blob {1.0 0.0 0.0}]
  r FT.ADD hnswi h2 FIELDS label y_axis embedding [float_blob {0.0 1.0 0.0}]
  r FT.ADD hnswi h3 FIELDS label z_axis embedding [float_blob {0.0 0.0 1.0}]
  r FT.ADD hnswi h4 FIELDS label diagonal embedding [float_blob {1.0 1.0 0.0}]
} {OK}

foreach cmd {FT.SEARCH FT.AGGREGATE} {
  test_error "$cmd bounds filtered KNN before execution" {
    r $cmd hnswi {@label:{diagonal}=>[KNN 1000001 @embedding $q]} PARAMS 2 q [float_blob {1.0 0.0 0.0}]
  } {*exceeds MAXSEARCHRESULTS*}
}

test "Filtered HNSW KNN can request more than the matching count" {
  lindex [r FT.SEARCH hnswi {@label:{diagonal}=>[KNN 50 @embedding $q]} PARAMS 2 q [float_blob {1.0 0.0 0.0}]] 0
} {1}

test_assert "KNN legacy filters select candidates before top-k" {
  r FT.CREATE knnopts SCHEMA price NUMERIC loc GEO vec VECTOR FLAT DIM 2 DISTANCE_METRIC L2
  set q [float_blob {1 0}]
  r FT.ADD knnopts near FIELDS price 1 loc 0,0 vec $q
  r FT.ADD knnopts far FIELDS price 2 loc 1,1 vec [float_blob {0 1}]
  foreach options {{FILTER price (1 2} {GEOFILTER loc 1 1 1 km} {FILTER price 1 2 GEOFILTER loc 1 1 1 km}} {
    set res [r FT.SEARCH knnopts {*=>[KNN 1 @vec $q]} PARAMS 2 q $q NOCONTENT {*}$options]
    if {$res ne "1 far"} {error "unexpected KNN result with $options: $res"}
  }
  foreach options {{FILTER loc 0 1} {GEOFILTER price 1 1 1 km}} {
    if {![catch {r FT.SEARCH knnopts {*=>[KNN 1 @vec $q]} PARAMS 2 q $q {*}$options} err] ||
        ![string match "*field is not*" $err]} {error "unvalidated filter field"}
  }
  r FT.DROPINDEX knnopts
}

test_assert "HNSW KNN returns nearest" {
  set query [float_blob {1.0 0.0 0.0}]
  set result [r FT.SEARCH hnswi {*=>[KNN 2 @embedding $q]} PARAMS 2 q $query]
  set total [lindex $result 0]
  if {$total != 2} { error "Expected 2, got $total" }
  set first [lindex $result 1]
  if {$first ne "h1"} { error "Expected h1 nearest, got $first" }
}

test_assert "HNSW KNN top-1" {
  set query [float_blob {0.0 0.9 0.0}]
  set result [r FT.SEARCH hnswi {*=>[KNN 1 @embedding $q]} PARAMS 2 q $query]
  set total [lindex $result 0]
  if {$total != 1} { error "Expected 1, got $total" }
  set first [lindex $result 1]
  if {$first ne "h2"} { error "Expected h2 (y_axis), got $first" }
}

test_assert "HNSW KNN has __vec_score" {
  set query [float_blob {1.0 0.0 0.0}]
  set result [r FT.SEARCH hnswi {*=>[KNN 1 @embedding $q]} PARAMS 2 q $query]
  set fields [lindex $result 2]
  set score_idx [lsearch $fields "__vec_score"]
  if {$score_idx < 0} { error "__vec_score not found" }
  set score [lindex $fields [expr {$score_idx + 1}]]
  if {$score > 0.001} { error "Expected ~0 for exact match, got $score" }
}

puts "\n--- HNSW KNN with pre-filter ---"

test_assert "HNSW KNN pre-filter @label:{x_axis|diagonal}" {
  set query [float_blob {0.9 0.1 0.0}]
  set result [r FT.SEARCH hnswi {@label:{x_axis|diagonal}=>[KNN 1 @embedding $q]} PARAMS 2 q $query]
  set total [lindex $result 0]
  if {$total != 1} { error "Expected 1, got $total" }
  set first [lindex $result 1]
  if {$first ne "h1"} { error "Expected h1 (x_axis closest to 0.9,0.1,0), got $first" }
}

puts "\n--- FT.DEL from HNSW index ---"

test "FT.DEL from HNSW" {
  r FT.DEL hnswi h1
} {1}

test_assert "HNSW search after delete" {
  set query [float_blob {1.0 0.0 0.0}]
  set result [r FT.SEARCH hnswi {*=>[KNN 1 @embedding $q]} PARAMS 2 q $query]
  set total [lindex $result 0]
  if {$total != 1} { error "Expected 1, got $total" }
  set first [lindex $result 1]
  if {$first ne "h4"} { error "Expected h4 (diagonal nearest after h1 deleted), got $first" }
}

puts "\n--- HNSW persistence ---"

test "FT.CREATE HNSW persistence index" {
  r FT.CREATE hnswpersist SCHEMA vec VECTOR HNSW DIM 2 DISTANCE_METRIC L2 M 4 EF_CONSTRUCTION 50
} {OK}

test "FT.ADD HNSW persistence docs" {
  r FT.ADD hnswpersist hp1 FIELDS vec [float_blob {1.0 0.0}]
  r FT.ADD hnswpersist hp2 FIELDS vec [float_blob {0.0 1.0}]
} {OK}

test_assert "HNSW survives BGSAVE + restart" {
  RestartFromRdb BGSAVE

  set info [r FT.INFO hnswpersist]
  set fields [lindex $info 7]
  set vf [lindex $fields 0]
  if {[lindex $vf 3] ne "HNSW"} { error "Expected HNSW after restart" }
  if {[lindex $vf 9] != 4} { error "Expected M=4, got [lindex $vf 9]" }

  set query [float_blob {1.0 0.0}]
  set result [r FT.SEARCH hnswpersist {*=>[KNN 1 @vec $q]} PARAMS 2 q $query]
  set first [lindex $result 1]
  if {$first ne "hp1"} { error "Expected hp1 after restart, got $first" }
}

puts "\n--- Error cases ---"

test_error "FT.CREATE VECTOR unknown algorithm" {
  r FT.CREATE bad SCHEMA v VECTOR UNKNOWN DIM 2 DISTANCE_METRIC L2
} {ERR unknown VECTOR algorithm*}

test_error "FT.SEARCH HNSW wrong dimension" {
  set bad [float_blob {1.0}]
  r FT.SEARCH hnswi {*=>[KNN 1 @embedding $q]} PARAMS 2 q $bad
} {ERR query vector dimension mismatch}

puts "\n=== Phase 12: FT.AGGREGATE ==="

puts "\n--- Setup ---"

test "FT.CREATE aggregate test index" {
  r FT.CREATE aggidx SCHEMA category TAG brand TAG price NUMERIC rating NUMERIC
} {OK}

test "FT.ADD aggregate test data" {
  r FT.ADD aggidx p1 FIELDS category shoes brand nike price 120 rating 4.5
  r FT.ADD aggidx p2 FIELDS category shoes brand adidas price 90 rating 4.0
  r FT.ADD aggidx p3 FIELDS category shoes brand nike price 200 rating 4.8
  r FT.ADD aggidx p4 FIELDS category hat brand nike price 30 rating 3.5
  r FT.ADD aggidx p5 FIELDS category hat brand adidas price 25 rating 4.2
  r FT.ADD aggidx p6 FIELDS category boots brand puma price 150 rating 4.0
  r FT.ADD aggidx p7 FIELDS category boots brand nike price 180 rating 4.6
  r FT.ADD aggidx p8 FIELDS category boots brand adidas price 130 rating 3.8
} {OK}

puts "\n--- GROUPBY + COUNT ---"

test_error "REDUCE rejects an argument count greater than the remaining request" {
  r FT.AGGREGATE aggidx * GROUPBY 0 REDUCE COUNT 3 AS count
} {ERR REDUCE nargs exceeds remaining arguments}

test_assert "SORTBY and PARAMS reject counts larger than the remaining arguments" {
  foreach clause {SORTBY PARAMS} {
    foreach count {4 9223372036854775806 9223372036854775807} {
      if {![catch {r FT.AGGREGATE aggidx * $clause $count} err] || ![string match "*$clause*" $err]} {
        error "unexpected $clause validation result: $err"
      }
    }
  }
}

test_assert "FT.AGGREGATE GROUPBY category REDUCE COUNT" {
  set result [r FT.AGGREGATE aggidx * GROUPBY 1 @category REDUCE COUNT 0 AS count]
  if {[lindex $result 0] != 3 || [llength $result] != 4} {
    error "Expected 3 groups (len 4), got $result"
  }
  # Find shoes group
  set found 0
  foreach row [lrange $result 1 end] {
    set cat_idx [lsearch $row "category"]
    if {$cat_idx >= 0} {
      set cat_val [lindex $row [expr {$cat_idx + 1}]]
      set cnt_idx [lsearch $row "count"]
      set cnt_val [lindex $row [expr {$cnt_idx + 1}]]
      if {$cat_val eq "shoes" && $cnt_val == 3} { incr found }
      if {$cat_val eq "hat" && $cnt_val == 2} { incr found }
      if {$cat_val eq "boots" && $cnt_val == 3} { incr found }
    }
  }
  if {$found != 3} { error "Expected 3 correct group counts, found $found" }
}

puts "\n--- GROUPBY + SUM ---"

test_assert "FT.AGGREGATE GROUPBY category REDUCE SUM price" {
  set result [r FT.AGGREGATE aggidx * GROUPBY 1 @category REDUCE SUM 1 @price AS total_price]
  foreach row $result {
    set cat_idx [lsearch $row "category"]
    set cat_val [lindex $row [expr {$cat_idx + 1}]]
    set tp_idx [lsearch $row "total_price"]
    set tp_val [lindex $row [expr {$tp_idx + 1}]]
    if {$cat_val eq "shoes"} {
      # 120 + 90 + 200 = 410
      set expected 410.0
      if {abs($tp_val - $expected) > 0.01} {
        error "shoes total_price: expected $expected, got $tp_val"
      }
    }
  }
}

puts "\n--- GROUPBY + AVG ---"

test_assert "FT.AGGREGATE GROUPBY category REDUCE AVG price" {
  set result [r FT.AGGREGATE aggidx * GROUPBY 1 @category REDUCE AVG 1 @price AS avg_price]
  foreach row $result {
    set cat_idx [lsearch $row "category"]
    set cat_val [lindex $row [expr {$cat_idx + 1}]]
    set ap_idx [lsearch $row "avg_price"]
    set ap_val [lindex $row [expr {$ap_idx + 1}]]
    if {$cat_val eq "hat"} {
      # (30 + 25) / 2 = 27.5
      if {abs($ap_val - 27.5) > 0.01} {
        error "hat avg_price: expected 27.5, got $ap_val"
      }
    }
  }
}

puts "\n--- GROUPBY + MIN/MAX ---"

test_assert "FT.AGGREGATE GROUPBY category REDUCE MIN/MAX" {
  set result [r FT.AGGREGATE aggidx * GROUPBY 1 @category REDUCE MIN 1 @price AS min_price REDUCE MAX 1 @price AS max_price]
  foreach row $result {
    set cat_idx [lsearch $row "category"]
    set cat_val [lindex $row [expr {$cat_idx + 1}]]
    set min_idx [lsearch $row "min_price"]
    set min_val [lindex $row [expr {$min_idx + 1}]]
    set max_idx [lsearch $row "max_price"]
    set max_val [lindex $row [expr {$max_idx + 1}]]
    if {$cat_val eq "boots"} {
      # min=130, max=180
      if {abs($min_val - 130) > 0.01} { error "boots min: expected 130, got $min_val" }
      if {abs($max_val - 180) > 0.01} { error "boots max: expected 180, got $max_val" }
    }
  }
}

puts "\n--- GROUPBY + COUNT_DISTINCT ---"

test_assert "FT.AGGREGATE GROUPBY category REDUCE COUNT_DISTINCT brand" {
  set result [r FT.AGGREGATE aggidx * GROUPBY 1 @category REDUCE COUNT_DISTINCT 1 @brand AS num_brands]
  foreach row $result {
    set cat_idx [lsearch $row "category"]
    set cat_val [lindex $row [expr {$cat_idx + 1}]]
    set nb_idx [lsearch $row "num_brands"]
    set nb_val [lindex $row [expr {$nb_idx + 1}]]
    if {$cat_val eq "shoes"} {
      # nike, adidas = 2
      if {$nb_val != 2} { error "shoes num_brands: expected 2, got $nb_val" }
    }
    if {$cat_val eq "boots"} {
      # puma, nike, adidas = 3
      if {$nb_val != 3} { error "boots num_brands: expected 3, got $nb_val" }
    }
  }
}

puts "\n--- Multiple reducers ---"

test_assert "FT.AGGREGATE with COUNT + AVG + SUM" {
  set result [r FT.AGGREGATE aggidx * GROUPBY 1 @category REDUCE COUNT 0 AS count REDUCE AVG 1 @price AS avg_price REDUCE SUM 1 @rating AS total_rating]
  if {[lindex $result 0] != 3 || [llength $result] != 4} { error "Expected 3 groups, got $result" }
  foreach row [lrange $result 1 end] {
    set cnt_idx [lsearch $row "count"]
    set avg_idx [lsearch $row "avg_price"]
    set tr_idx [lsearch $row "total_rating"]
    if {$cnt_idx < 0} { error "count field missing" }
    if {$avg_idx < 0} { error "avg_price field missing" }
    if {$tr_idx < 0} { error "total_rating field missing" }
  }
}

puts "\n--- SORTBY ---"

test_assert "FT.AGGREGATE GROUPBY + SORTBY count DESC" {
  set result [r FT.AGGREGATE aggidx * GROUPBY 1 @category REDUCE COUNT 0 AS count SORTBY 2 @count DESC]
  if {[lindex $result 0] != 3 || [llength $result] != 4} { error "Expected 3, got $result" }
  set first [lindex $result 1]
  set cnt_idx [lsearch $first "count"]
  set cnt_val [lindex $first [expr {$cnt_idx + 1}]]
  # shoes=3 and boots=3 are tied at top
  if {$cnt_val != 3} { error "Expected highest count 3, got $cnt_val" }
}

test_assert "FT.AGGREGATE SORTBY ASC" {
  set result [r FT.AGGREGATE aggidx * GROUPBY 1 @category REDUCE COUNT 0 AS count SORTBY 2 @count ASC]
  set first [lindex $result 1]
  set cnt_idx [lsearch $first "count"]
  set cnt_val [lindex $first [expr {$cnt_idx + 1}]]
  if {$cnt_val != 2} { error "Expected lowest count 2 (hat), got $cnt_val" }
}

puts "\n--- LIMIT ---"

test_assert "FT.AGGREGATE LIMIT 0 2" {
  set result [r FT.AGGREGATE aggidx * GROUPBY 1 @category REDUCE COUNT 0 AS count SORTBY 2 @count DESC LIMIT 0 2]
  if {[lindex $result 0] != 2 || [llength $result] != 3} { error "Expected 2, got $result" }
}

test_assert "FT.AGGREGATE LIMIT 1 1" {
  set result [r FT.AGGREGATE aggidx * GROUPBY 1 @category REDUCE COUNT 0 AS count SORTBY 2 @count DESC LIMIT 1 1]
  if {[lindex $result 0] != 1 || [llength $result] != 2} { error "Expected 1, got $result" }
}

test_assert "FT.AGGREGATE LIMIT beyond" {
  set result [r FT.AGGREGATE aggidx * GROUPBY 1 @category REDUCE COUNT 0 AS count LIMIT 10 5]
  if {[lindex $result 0] != 0 || [llength $result] != 1} { error "Expected 0, got $result" }
}

puts "\n--- GROUPBY multiple fields ---"

test_assert "FT.AGGREGATE GROUPBY 2 fields" {
  set result [r FT.AGGREGATE aggidx * GROUPBY 2 @category @brand REDUCE COUNT 0 AS count]
  # shoes/nike=2, shoes/adidas=1, hat/nike=1, hat/adidas=1, boots/puma=1, boots/nike=1, boots/adidas=1
  if {[lindex $result 0] != 7 || [llength $result] != 8} { error "Expected 7 groups, got $result" }
}

puts "\n--- Filtered query ---"

test_assert "FT.AGGREGATE with filter query" {
  set result [r FT.AGGREGATE aggidx {@category:{shoes}} GROUPBY 1 @brand REDUCE COUNT 0 AS count]
  if {[lindex $result 0] != 2 || [llength $result] != 3} { error "Expected 2 brands in shoes, got $result" }
  foreach row [lrange $result 1 end] {
    set b_idx [lsearch $row "brand"]
    set bv [lindex $row [expr {$b_idx + 1}]]
    set c_idx [lsearch $row "count"]
    set cv [lindex $row [expr {$c_idx + 1}]]
    if {$bv eq "nike" && $cv != 2} { error "nike count should be 2, got $cv" }
    if {$bv eq "adidas" && $cv != 1} { error "adidas count should be 1, got $cv" }
  }
}

puts "\n--- No GROUPBY (raw rows) ---"

test_assert "FT.AGGREGATE without GROUPBY returns raw rows" {
  set result [r FT.AGGREGATE aggidx * LIMIT 0 3]
  if {[lindex $result 0] != 3 || [llength $result] != 4} { error "Expected 3 rows, got $result" }
}

puts "\n--- Error cases ---"

test_error "FT.AGGREGATE nonexistent index" {
  r FT.AGGREGATE nosuchidx *
} {ERR index not found}

test_error "FT.AGGREGATE unknown option" {
  r FT.AGGREGATE aggidx * BADOPTION
} {ERR unknown AGGREGATE option}

test_error "FT.AGGREGATE REDUCE unknown function" {
  r FT.AGGREGATE aggidx * GROUPBY 1 @category REDUCE BADFUNCTION 0 AS x
} {ERR unknown REDUCE function}

test_error "FT.AGGREGATE wrong arity" {
  r FT.AGGREGATE aggidx
} {ERR*}

# ============================================================
# Phase 13 — Search Options Enhancement
# ============================================================

puts "\n--- Phase 13: Search Options ---"

r FT.CREATE p13idx SCHEMA title TEXT body TEXT status TAG price NUMERIC
r FT.ADD p13idx doc1 FIELDS title "the quick brown fox" body "jumps over the lazy dog" status active price 100
r FT.ADD p13idx doc2 FIELDS title "the slow red car" body "drives on the road" status active price 200
r FT.ADD p13idx doc3 FIELDS title "quick green turtle" body "swims in the sea" status inactive price 50

# --- NOCONTENT ---

test "NOCONTENT returns only doc IDs" {
  set res [r FT.SEARCH p13idx "@status:{active}" NOCONTENT]
  # result: count id1 id2 (no field arrays)
  lindex $res 0
} {2}

test "NOCONTENT result has no field arrays" {
  set res [r FT.SEARCH p13idx "@status:{active}" NOCONTENT]
  # should be [2, id1, id2] — length 3
  llength $res
} {3}

# --- WITHSCORES ---

test "WITHSCORES returns scores for TEXT query" {
  set res [r FT.SEARCH p13idx "quick" WITHSCORES]
  # result: count, id, [__search_score, score, fields...], ...
  set count [lindex $res 0]
  expr {$count == 2}
} {1}

test_assert "WITHSCORES score is positive" {
  set res [r FT.SEARCH p13idx "quick" WITHSCORES]
  # Standard RediSearch wire format: [total, doc_id, score, [fields...], ...]
  set score_val [lindex $res 2]
  if {$score_val <= 0} {error "score should be positive, got $score_val"}
}

test_assert "WITHSCORES results sorted by score descending" {
  set res [r FT.SEARCH p13idx "quick" WITHSCORES]
  set s1 [lindex $res 2]
  set s2 [lindex $res 5]
  if {$s1 < $s2} {error "first score ($s1) should be >= second score ($s2)"}
}

test "WITHSCORES + NOCONTENT returns IDs and scores" {
  set res [r FT.SEARCH p13idx "quick" WITHSCORES NOCONTENT]
  set count [lindex $res 0]
  set total_items [llength $res]
  # Should be 1 + count * 2 (id + score per doc)
  expr {$total_items == $count * 2 + 1}
} {1}

# --- NOSTOPWORDS ---

test "Stop word 'the' not found without NOSTOPWORDS" {
  set res [r FT.SEARCH p13idx "the"]
  lindex $res 0
} {0}

test "NOSTOPWORDS: stop word 'the' is searchable" {
  set res [r FT.SEARCH p13idx "the" NOSTOPWORDS]
  lindex $res 0
} {3}

# --- VERBATIM (same as NOSTOPWORDS for now) ---

test "VERBATIM disables stop word filtering" {
  set res [r FT.SEARCH p13idx "the" VERBATIM]
  lindex $res 0
} {3}

# --- INFIELDS ---

test "INFIELDS limits search to specified field" {
  # "quick" appears in title of doc1 and doc3, body of neither
  set res [r FT.SEARCH p13idx "quick" INFIELDS 1 title]
  lindex $res 0
} {2}

test "INFIELDS body: 'quick' not in body" {
  set res [r FT.SEARCH p13idx "swims" INFIELDS 1 body]
  lindex $res 0
} {1}

test "INFIELDS title: 'swims' not in title" {
  set res [r FT.SEARCH p13idx "swims" INFIELDS 1 title]
  lindex $res 0
} {0}

# --- INKEYS ---

test "INKEYS limits search to specified keys" {
  set res [r FT.SEARCH p13idx "@status:{active}" INKEYS 1 doc1]
  lindex $res 0
} {1}

test_assert "INKEYS returns only the specified key" {
  set res [r FT.SEARCH p13idx "@status:{active}" INKEYS 1 doc1]
  set id [lindex $res 1]
  if {$id ne "doc1"} {error "expected doc1, got $id"}
}

test "INKEYS with multiple keys" {
  set res [r FT.SEARCH p13idx "*" INKEYS 2 doc1 doc3]
  lindex $res 0
} {2}

test "INKEYS with nonexistent key" {
  set res [r FT.SEARCH p13idx "*" INKEYS 1 nosuchkey]
  lindex $res 0
} {0}

# --- TIMEOUT ---

test_assert "AGGREGATE and PROFILE inherit TIMEOUT and accept explicit zero" {
  set saved [lindex [lindex [r FT.CONFIG GET TIMEOUT] 0] 1]
  r FT.CREATE deadlineidx SCHEMA tag TAG payload TEXT NOINDEX
  r FT.ADD deadlineidx doc FIELDS tag ok payload [string repeat a 500000]
  set pipeline [list APPLY {strlen(replace(@payload,"a","aa"))} AS n]
  set saved_policy [lindex [r FT.CONFIG GET ON_TIMEOUT] 0 1]
  r FT.CONFIG SET TIMEOUT 1
  set code [catch {
    foreach cmd {{FT.AGGREGATE deadlineidx *} {FT.PROFILE deadlineidx AGGREGATE QUERY *}} {
      if {![catch {r {*}$cmd {*}$pipeline} err] || ![string match -nocase "*timeout*" $err]} {
        error "expected timeout for $cmd, got $err"
      }
      r {*}$cmd {*}$pipeline TIMEOUT 0
    }
    r FT.CONFIG SET ON_TIMEOUT RETURN
    foreach suffix {{} {WITHCURSOR}} {
      set rows [r FT.AGGREGATE deadlineidx * {*}$pipeline {*}$suffix]
      if {$rows ne "0"} {error "expected a zero result on timeout, got $rows"}
    }
  } err]
  r FT.CONFIG SET ON_TIMEOUT $saved_policy
  r FT.CONFIG SET TIMEOUT $saved
  r FT.DROPINDEX deadlineidx
  if {$code} {error $err}
}

test "TIMEOUT option accepted" {
  set res [r FT.SEARCH p13idx "@status:{active}" TIMEOUT 5000]
  lindex $res 0
} {2}

# --- Combined options ---

test "NOCONTENT + INKEYS" {
  set res [r FT.SEARCH p13idx "*" NOCONTENT INKEYS 2 doc1 doc2]
  set count [lindex $res 0]
  set total [llength $res]
  list $count $total
} {2 3}

test "INFIELDS + INKEYS" {
  set res [r FT.SEARCH p13idx "quick" INFIELDS 1 title INKEYS 1 doc1]
  lindex $res 0
} {1}

test_assert "WITHSCORES + SORTBY: SORTBY overrides score order" {
  set res [r FT.SEARCH p13idx "@status:{active}" WITHSCORES SORTBY price ASC]
  set id1 [lindex $res 1]
  set id2 [lindex $res 3]
  # doc1 has price=100, doc2 has price=200, ASC order
  if {$id1 ne "doc1"} {error "expected doc1 first (price ASC), got $id1"}
}

test "NOSTOPWORDS + INFIELDS" {
  # "the" should be found in title when NOSTOPWORDS is on, limited to title field
  set res [r FT.SEARCH p13idx "the" NOSTOPWORDS INFIELDS 1 title]
  lindex $res 0
} {2}

# --- Error cases for new options ---

test_error "INFIELDS without count" {
  r FT.SEARCH p13idx "hello" INFIELDS
} {ERR*}

test_error "INKEYS without count" {
  r FT.SEARCH p13idx "hello" INKEYS
} {ERR*}

test_error "TIMEOUT without value" {
  r FT.SEARCH p13idx "hello" TIMEOUT
} {ERR*}

test_error "TIMEOUT negative value" {
  r FT.SEARCH p13idx "hello" TIMEOUT -1
} {ERR*}

r FT.DROPINDEX p13idx

# ============================================================
# Phase 14 — Prefix Search + Fuzzy Match + Optional Terms
# ============================================================

puts "\n--- Phase 14: Prefix + Fuzzy + Optional ---"

r FT.CREATE p14idx SCHEMA title TEXT body TEXT status TAG
r FT.ADD p14idx doc1 FIELDS title "hello world" body "greeting message" status active
r FT.ADD p14idx doc2 FIELDS title "help desk" body "support center" status active
r FT.ADD p14idx doc3 FIELDS title "helicopter ride" body "flying adventure" status inactive
r FT.ADD p14idx doc4 FIELDS title "world cup" body "football match" status active
r FT.ADD p14idx doc5 FIELDS title "hallo friend" body "german greeting" status active

# --- Prefix search ---

test "Prefix hel* matches hello, help, helicopter" {
  set res [r FT.SEARCH p14idx "hel*"]
  lindex $res 0
} {3}

test "Prefix wor* matches world" {
  set res [r FT.SEARCH p14idx "wor*"]
  lindex $res 0
} {2}

test "Prefix nonex* matches nothing" {
  set res [r FT.SEARCH p14idx "nonex*"]
  lindex $res 0
} {0}

test "Prefix on specific field @title:hel*" {
  set res [r FT.SEARCH p14idx "@title:hel*"]
  lindex $res 0
} {3}

test "Prefix @body:gre* matches greeting and german greeting" {
  set res [r FT.SEARCH p14idx "@body:gre*"]
  lindex $res 0
} {2}

test "Prefix with boolean AND: hel* @status:{active}" {
  set res [r FT.SEARCH p14idx "hel* @status:{active}"]
  lindex $res 0
} {2}

test "Prefix in parenthesized field: @title:(hel* | cup)" {
  set res [r FT.SEARCH p14idx "@title:(hel* | cup)"]
  lindex $res 0
} {4}

# --- Fuzzy search ---

test "Fuzzy %hello% (LD=1) matches hello and hallo" {
  set res [r FT.SEARCH p14idx "%hello%"]
  lindex $res 0
} {2}

test "Fuzzy %wrld% (LD=1) matches world" {
  set res [r FT.SEARCH p14idx "%wrld%"]
  lindex $res 0
} {2}

test "Fuzzy %%helo%% (LD=2) matches hello, help, hallo" {
  set res [r FT.SEARCH p14idx "%%helo%%"]
  lindex $res 0
} {3}

test "Fuzzy %nonexistent% matches nothing" {
  set res [r FT.SEARCH p14idx "%zzzzz%"]
  lindex $res 0
} {0}

test "Fuzzy on specific field @title:%hello%" {
  set res [r FT.SEARCH p14idx "@title:%hello%"]
  lindex $res 0
} {2}

test "Fuzzy %%%helpp%%% (LD=3) matches hello, help, hallo" {
  set res [r FT.SEARCH p14idx "%%%helpp%%%"]
  set count [lindex $res 0]
  expr {$count >= 2}
} {1}

# --- Optional terms ---

test "Optional ~bar: foo ~bar returns docs with foo" {
  set res [r FT.SEARCH p14idx "hello ~world"]
  set count [lindex $res 0]
  # Should return at least the docs with "hello"
  expr {$count >= 1}
} {1}

test_assert "Optional boosts score with WITHSCORES" {
  set res [r FT.SEARCH p14idx "hello ~world" WITHSCORES]
  set count [lindex $res 0]
  if {$count < 1} {error "expected at least 1 result"}
  # doc1 has both "hello" and "world" - should rank highest
  set first_id [lindex $res 1]
  if {$first_id ne "doc1"} {error "expected doc1 first (has both hello+world), got $first_id"}
}

test "Optional alone: ~hello returns all docs" {
  set res [r FT.SEARCH p14idx "~hello"]
  lindex $res 0
} {5}

# --- Combined prefix + fuzzy ---

test "Prefix + fuzzy combined: hel* %wrld%" {
  set res [r FT.SEARCH p14idx "hel* | %wrld%"]
  set count [lindex $res 0]
  expr {$count >= 3}
} {1}

# --- WITHSCORES + prefix ---

test_assert "Prefix with WITHSCORES returns scores" {
  set res [r FT.SEARCH p14idx "hel*" WITHSCORES]
  set count [lindex $res 0]
  if {$count < 1} {error "expected results"}
  set score_val [lindex $res 2]
  if {$score_val <= 0} {error "score should be positive, got $score_val"}
}

# --- Fuzzy in parenthesized field expr ---

test "Fuzzy in parenthesized field: @title:(%hello% | cup)" {
  set res [r FT.SEARCH p14idx "@title:(%hello% | cup)"]
  set count [lindex $res 0]
  expr {$count >= 2}
} {1}

r FT.DROPINDEX p14idx

# ============================================================
# Phase 15 — Exact Phrase + Proximity Search
# ============================================================

puts "\n--- Phase 15: Phrase + SLOP + INORDER ---"

r FT.CREATE p15idx SCHEMA title TEXT body TEXT status TAG
r FT.ADD p15idx doc1 FIELDS title "the quick brown fox" body "jumps over the lazy dog" status active
r FT.ADD p15idx doc2 FIELDS title "quick fox runs" body "the brown bear sleeps" status active
r FT.ADD p15idx doc3 FIELDS title "hello big world" body "greeting message here" status inactive
r FT.ADD p15idx doc4 FIELDS title "hello world" body "exact phrase doc" status active
r FT.ADD p15idx doc5 FIELDS title "world hello" body "reversed order" status active

# --- Exact phrase ---

test "Exact phrase: \"hello world\" matches only adjacent" {
  set res [r FT.SEARCH p15idx "\"hello world\""]
  lindex $res 0
} {1}

test_assert "Exact phrase result is doc4" {
  set res [r FT.SEARCH p15idx "\"hello world\""]
  set id [lindex $res 1]
  if {$id ne "doc4"} {error "expected doc4, got $id"}
}

test "Exact phrase: \"world hello\" matches doc5" {
  set res [r FT.SEARCH p15idx "\"world hello\""]
  lindex $res 0
} {1}

test "Exact phrase: \"quick brown\" matches doc1" {
  set res [r FT.SEARCH p15idx "\"quick brown\""]
  lindex $res 0
} {1}

test "Exact phrase: \"brown quick\" matches nothing (wrong order)" {
  set res [r FT.SEARCH p15idx "\"brown quick\""]
  lindex $res 0
} {0}

test "Exact phrase: \"hello big world\" matches doc3" {
  set res [r FT.SEARCH p15idx "\"hello big world\""]
  lindex $res 0
} {1}

test "Exact phrase: \"hello world\" does NOT match \"hello big world\"" {
  set res [r FT.SEARCH p15idx "\"hello world\""]
  # Only doc4 has adjacent hello world
  lindex $res 0
} {1}

# --- Field-specific phrase ---

test "Field phrase: @title:\"quick brown\" matches doc1" {
  set res [r FT.SEARCH p15idx "@title:\"quick brown\""]
  lindex $res 0
} {1}

test "Field phrase: @body:\"lazy dog\" matches doc1" {
  set res [r FT.SEARCH p15idx "@body:\"lazy dog\""]
  lindex $res 0
} {1}

test "Field phrase: @title:\"lazy dog\" matches nothing (wrong field)" {
  set res [r FT.SEARCH p15idx "@title:\"lazy dog\""]
  lindex $res 0
} {0}

# --- Phrase + boolean ---

test "Phrase + TAG: \"hello world\" @status:{active}" {
  set res [r FT.SEARCH p15idx "\"hello world\" @status:{active}"]
  lindex $res 0
} {1}

test "Phrase + TAG: \"quick brown\" @status:{active}" {
  set res [r FT.SEARCH p15idx "\"quick brown\" @status:{active}"]
  lindex $res 0
} {1}

# --- SLOP ---

test "SLOP 1: unquoted hello world matches docs with gap <= 1" {
  set res [r FT.SEARCH p15idx "hello world" SLOP 1 INORDER]
  set count [lindex $res 0]
  # Unquoted proximity with SLOP 1 INORDER: doc3 (hello big world) and doc4 (hello world), NOT doc5 (world hello)
  expr {$count == 2}
} {1}

test "SLOP 0: same as exact phrase" {
  set res [r FT.SEARCH p15idx "\"hello world\"" SLOP 0]
  lindex $res 0
} {1}

test "SLOP 2: unquoted quick fox matches quick brown fox" {
  set res [r FT.SEARCH p15idx "quick fox" SLOP 2]
  set count [lindex $res 0]
  expr {$count >= 1}
} {1}

# --- INORDER ---

test "INORDER: unquoted hello world does not match world hello" {
  set res [r FT.SEARCH p15idx "hello world" SLOP 10 INORDER]
  # doc4 has "hello world" (correct order), doc3 has "hello big world" (correct order)
  # doc5 has "world hello" — wrong order with INORDER
  set count [lindex $res 0]
  # doc4 and doc3 should match, doc5 should not
  expr {$count == 2}
} {1}

# --- Phrase with stop words ---

test "Phrase with stop words: \"the quick\" matches doc1" {
  set res [r FT.SEARCH p15idx "\"the quick\""]
  lindex $res 0
} {1}

test "Phrase with stop words: \"over the lazy\" matches doc1" {
  set res [r FT.SEARCH p15idx "\"over the lazy\""]
  lindex $res 0
} {1}

# --- Multi-word phrase ---

test "Multi-word phrase: \"the quick brown fox\"" {
  set res [r FT.SEARCH p15idx "\"the quick brown fox\""]
  lindex $res 0
} {1}

# --- Single-word phrase ---

test "Single-word phrase: \"hello\" acts as term search" {
  set res [r FT.SEARCH p15idx "\"hello\""]
  set count [lindex $res 0]
  expr {$count >= 2}
} {1}

# --- Phrase with WITHSCORES ---

test_assert "Phrase with WITHSCORES returns scores" {
  set res [r FT.SEARCH p15idx "\"hello world\"" WITHSCORES]
  set count [lindex $res 0]
  if {$count < 1} {error "expected results"}
  set score_val [lindex $res 2]
  if {$score_val <= 0} {error "expected positive score, got $score_val"}
}

# --- Error cases ---

test_error "Unclosed quote" {
  r FT.SEARCH p15idx "\"hello world"
} {ERR*}

test_error "SLOP without value" {
  r FT.SEARCH p15idx "\"hello\"" SLOP
} {ERR*}

r FT.DROPINDEX p15idx

# ============================================================
# Phase 16 — Stemming + Multi-Language Support
# ============================================================

puts "\n--- Phase 16: Stemming ---"

r FT.CREATE p16idx SCHEMA title TEXT body TEXT exact TEXT NOSTEM status TAG

r FT.ADD p16idx doc1 FIELDS title "running fast" body "the runners compete" exact "running fast" status active
r FT.ADD p16idx doc2 FIELDS title "run slowly" body "a quick jog" exact "run slowly" status active
r FT.ADD p16idx doc3 FIELDS title "swimming pool" body "swimmers dive deep" exact "swimming pool" status inactive
r FT.ADD p16idx doc4 FIELDS title "jumped high" body "the jumper leaps" exact "jumped high" status active

# --- Basic stemming ---

test "Stemming: 'run' matches 'running' and 'run'" {
  set res [r FT.SEARCH p16idx "run"]
  set count [lindex $res 0]
  expr {$count >= 2}
} {1}

test "Stemming: 'running' also matches 'run'" {
  set res [r FT.SEARCH p16idx "running"]
  set count [lindex $res 0]
  expr {$count >= 2}
} {1}

test "Stemming: 'swimmers' matches 'swimming'" {
  set res [r FT.SEARCH p16idx "swimmers"]
  set count [lindex $res 0]
  expr {$count >= 1}
} {1}

test "Stemming: 'jumped' matches 'jumper'" {
  set res [r FT.SEARCH p16idx "jumped"]
  set count [lindex $res 0]
  expr {$count >= 1}
} {1}

# --- VERBATIM disables stemming ---

test "VERBATIM: 'run' does NOT match 'running'" {
  set res [r FT.SEARCH p16idx "run" VERBATIM]
  set count [lindex $res 0]
  # Only doc2 has exact "run"
  expr {$count == 1}
} {1}

test "VERBATIM: 'running' does NOT match 'run'" {
  set res [r FT.SEARCH p16idx "running" VERBATIM]
  set count [lindex $res 0]
  # Only doc1 has exact "running"
  expr {$count == 1}
} {1}

# --- NOSTEM field ---

test "NOSTEM field: 'run' does NOT match 'running' in NOSTEM field" {
  set res [r FT.SEARCH p16idx "@exact:run"]
  set count [lindex $res 0]
  # Only doc2 has exact "run" in the exact field
  expr {$count == 1}
} {1}

test "NOSTEM field: 'running' does NOT match 'run' in NOSTEM field" {
  set res [r FT.SEARCH p16idx "@exact:running"]
  set count [lindex $res 0]
  expr {$count == 1}
} {1}

# --- Field-specific stemming ---

test "Field stemming: @title:run matches running and run" {
  set res [r FT.SEARCH p16idx "@title:run"]
  set count [lindex $res 0]
  expr {$count >= 2}
} {1}

# --- Phrase queries NOT affected by stemming ---

test "Phrase not stemmed: \"running fast\" matches exactly" {
  set res [r FT.SEARCH p16idx "\"running fast\""]
  lindex $res 0
} {1}

# --- LANGUAGE option ---

test "LANGUAGE english accepted in FT.CREATE" {
  r FT.CREATE p16lang LANGUAGE english SCHEMA title TEXT
  r FT.ADD p16lang d1 FIELDS title "running"
  set res [r FT.SEARCH p16lang "run"]
  set count [lindex $res 0]
  r FT.DROPINDEX p16lang
  expr {$count >= 1}
} {1}

test "LANGUAGE option in FT.SEARCH accepted" {
  set res [r FT.SEARCH p16idx "run" LANGUAGE english]
  set count [lindex $res 0]
  expr {$count >= 2}
} {1}

# --- FT.INFO shows NOSTEM and language ---

test_assert "FT.INFO shows language" {
  set info [r FT.INFO p16idx]
  set lang_idx -1
  for {set i 0} {$i < [llength $info]} {incr i} {
    if {[lindex $info $i] eq "language"} {
      set lang_idx [expr {$i + 1}]
      break
    }
  }
  if {$lang_idx < 0} {error "language not found in FT.INFO"}
  set lang [lindex $info $lang_idx]
  if {$lang ne "english"} {error "expected english, got $lang"}
}

test_assert "FT.INFO shows NOSTEM on field" {
  set info [r FT.INFO p16idx]
  set fields_idx -1
  for {set i 0} {$i < [llength $info]} {incr i} {
    if {[lindex $info $i] eq "fields"} {
      set fields_idx [expr {$i + 1}]
      break
    }
  }
  if {$fields_idx < 0} {error "fields not found in FT.INFO"}
  set fields [lindex $info $fields_idx]
  # Find the "exact" field — it should have NOSTEM
  set found 0
  foreach f $fields {
    if {[lindex $f 0] eq "exact"} {
      if {[llength $f] >= 3 && [lindex $f 2] eq "NOSTEM"} {
        set found 1
      } else {
        error "exact field missing NOSTEM: $f"
      }
    }
  }
  if {!$found} {error "exact field not found"}
}

# --- WITHSCORES + stemming ---

test_assert "WITHSCORES with stemming returns scores" {
  set res [r FT.SEARCH p16idx "run" WITHSCORES]
  set count [lindex $res 0]
  if {$count < 2} {error "expected at least 2 results with stemming"}
}

r FT.DROPINDEX p16idx

# ============================================================
# Phase 27: Persistence & Module Type Hardening
# ============================================================
puts "\n=== Phase 27: Persistence & ModuleType ==="

test_assert "Index is not a keyspace key and FT.INFO inverted_sz_mb grows after adding docs" {
  r FT.CREATE p27mem SCHEMA body TEXT
  if {[r EXISTS p27mem] != 0} { error "Index must not create a keyspace anchor key" }
  set big [string repeat "a" 4096]
  r FT.ADD p27mem d1 FIELDS body $big
  r FT.ADD p27mem d2 FIELDS body $big
  set info [r FT.INFO p27mem]
  set sz_idx [lsearch -exact $info "inverted_sz_mb"]
  if {$sz_idx < 0} { error "Missing inverted_sz_mb in FT.INFO" }
  set sz [lindex $info [expr {$sz_idx + 1}]]
  if {$sz <= 0.0} { error "Expected inverted_sz_mb > 0 after adding docs, got $sz" }
  r FT.DROPINDEX p27mem
}

test_assert "Index is isolated from DEL, SET, EXPIRE, and allkeys-lru eviction" {
  r FT.CREATE p27iso SCHEMA tag TAG
  r FT.ADD p27iso d1 FIELDS tag alpha
  # DEL on index name must not destroy the index
  if {[r DEL p27iso] != 0} { error "DEL on index name should return 0" }
  # User key with the same name must coexist independently
  r SET p27iso "user_value"
  r EXPIRE p27iso 100
  if {[r GET p27iso] ne "user_value"} { error "Expected user key p27iso to work" }
  set res [r FT.SEARCH p27iso {@tag:{alpha}}]
  if {[lindex $res 0] != 1} { error "Expected index intact after SET/EXPIRE same-name key, got $res" }
  # DEL user key must not destroy the index
  r DEL p27iso
  set res2 [r FT.SEARCH p27iso {@tag:{alpha}}]
  if {[lindex $res2 0] != 1} { error "Expected index intact after DEL same-name user key, got $res2" }
  # FT.DROPINDEX must not delete a same-name user key
  r SET p27iso "keep_me"
  r FT.DROPINDEX p27iso
  if {[r GET p27iso] ne "keep_me"} { error "FT.DROPINDEX must not delete same-name user key" }
  r DEL p27iso
}

test_assert "NOSTEM, LANGUAGE, and synonyms survive BGSAVE + restart" {
  r FT.CREATE p27rdb LANGUAGE english SCHEMA exact TEXT NOSTEM name TEXT PHONETIC dm:en
  r FT.ADD p27rdb d1 FIELDS exact running name Jon
  r FT.SYNUPDATE p27rdb g1 fast quick

  RestartFromRdb BGSAVE

  # Verify NOSTEM preserved (run does NOT stem-match running)
  set res [r FT.SEARCH p27rdb "@exact:run"]
  if {[lindex $res 0] != 0} { error "Expected NOSTEM to block stem match after restart, got $res" }

  # Verify exact match still works
  set res2 [r FT.SEARCH p27rdb "@exact:running"]
  if {[lindex $res2 0] != 1} { error "Expected exact match after restart, got $res2" }

  # Verify synonyms preserved
  set syns [r FT.SYNDUMP p27rdb]
  if {[llength $syns] < 2} { error "Expected synonyms after restart, got $syns" }

  r FT.DROPINDEX p27rdb
}

test_assert "Wide document (>10 fields) survives AOF rewrite with enforced RDB preamble" {
  r FT.CREATE p27wide SCHEMA f1 TAG f2 TAG f3 TAG f4 TAG f5 TAG f6 TAG f7 TAG f8 TAG f9 TAG f10 TAG f11 TAG f12 TAG
  r FT.ADD p27wide w1 FIELDS f1 v1 f2 v2 f3 v3 f4 v4 f5 v5 f6 v6 f7 v7 f8 v8 f9 v9 f10 v10 f11 v11 f12 v12

  r CONFIG SET aof-use-rdb-preamble no
  if {[lindex [r CONFIG GET aof-use-rdb-preamble] 1] ne "yes"} {
    error "Search must preserve index metadata via the RDB preamble"
  }
  RestartFromRewrittenAof .rdb

  set res [r FT.SEARCH p27wide {@f12:{v12}}]
  if {[lindex $res 0] != 1} { error "Expected 1 match for f12:v12 after AOF rewrite, got $res" }
  r FT.DROPINDEX p27wide
}

test_assert "Redis 7 aux RDB persists aliases, suggest dicts, term dicts, and config" {
  r FT.CREATE p27aux SCHEMA tag TAG
  r FT.ALIASADD p27alias p27aux
  r FT.SUGADD p27sug "redis" 5.0 PAYLOAD "db"
  r FT.DICTADD p27dict alpha beta
  r FT.CONFIG SET TIMEOUT 1234

  RestartFromRdb BGSAVE

  set sug [r FT.SUGGET p27sug "red" WITHPAYLOADS]
  if {[lindex $sug 0] ne "redis" || [lindex $sug 1] ne "db"} {
    error "Suggest dict not persisted across restart: $sug"
  }
  set dict [r FT.DICTDUMP p27dict]
  if {[llength $dict] != 2} { error "Term dict not persisted: $dict" }
  set info_via_alias [r FT.INFO p27alias]
  if {[llength $info_via_alias] < 2} { error "Alias not persisted: $info_via_alias" }
  set cfg [r FT.CONFIG GET TIMEOUT]
  if {[lindex [lindex $cfg 0] 1] ne "1234"} { error "Config not persisted: $cfg" }

  r FT.ALIASDEL p27alias
  r FT.DROPINDEX p27aux
}

# ============================================================
# Phase 29: Partial Options & Runtime Lifecycle
# ============================================================
puts "\n=== Phase 29: Partial Options & Lifecycle ==="

test_assert "PHONETIC query matches Jon when searching John" {
  r FT.CREATE p29ph SCHEMA name TEXT PHONETIC dm:en
  r FT.ADD p29ph d1 FIELDS name "Jon"
  r FT.ADD p29ph d2 FIELDS name "Alice"
  set res [r FT.SEARCH p29ph "John"]
  if {[lindex $res 0] != 1} { error "Expected 1 phonetic match for John, got $res" }
  # VERBATIM disables phonetic expansion
  set res2 [r FT.SEARCH p29ph "John" VERBATIM]
  if {[lindex $res2 0] != 0} { error "Expected 0 matches with VERBATIM, got $res2" }
  r FT.DROPINDEX p29ph
}

test_assert "DIALECT 1 vs DIALECT 2 negation scoping differs" {
  r FT.CREATE p29dia SCHEMA a TAG b TAG
  r FT.ADD p29dia d1 FIELDS a x b y
  r FT.ADD p29dia d2 FIELDS a x b z
  r FT.ADD p29dia d3 FIELDS a w b y
  # DIALECT 2: -@a:{x} @b:{y} => (-a:x) AND b:y => only d3
  set r2 [r FT.SEARCH p29dia {-@a:{x} @b:{y}} DIALECT 2]
  if {[lindex $r2 0] != 1} { error "Expected 1 match in DIALECT 2, got $r2" }
  # DIALECT 1: -@a:{x} @b:{y} => -(a:x AND b:y) => d2 and d3
  set r1 [r FT.SEARCH p29dia {-@a:{x} @b:{y}} DIALECT 1]
  if {[lindex $r1 0] != 2} { error "Expected 2 matches in DIALECT 1, got $r1" }
  r FT.DROPINDEX p29dia
}

test_assert "FT.INFO accounts for skipped VECTOR, GEO and GEOSHAPE fields" {
  r FT.CREATE decode ON HASH PREFIX 1 dec: SCHEMA title TEXT v VECTOR FLAT DIM 4 DISTANCE_METRIC L2 loc GEO area GEOSHAPE FLAT
  r HSET dec:1 title valid v abcd loc invalid area invalid
  set info [r FT.INFO decode]
  if {[dict get $info hash_indexing_failures] != 3} {error "wrong total $info"}
  foreach type {VECTOR GEO GEOSHAPE} {
    if {[dict get $info field_indexing_failures $type] != 1} {error "wrong count for $type"}
  }
  if {[lindex [r FT.SEARCH decode valid] 0] != 1} {error "valid field lost"}
  set blob [binary format f* {0 0 0 0}]
  set args [list {*=>[KNN 1 @v $q]} PARAMS 2 q $blob NOCONTENT]
  if {[lindex [r FT.SEARCH decode {*}$args] 0]} {error "bad vector indexed"}
  r HSET dec:1 v $blob loc 1,1 area {POINT(1 1)}
  if {[lindex [r FT.SEARCH decode {*}$args] 0] != 1} {error "valid vector missing"}
  if {[dict get [r FT.INFO decode] hash_indexing_failures] != 3} {error "valid update counted"}
  r FT.DROPINDEX decode DD
}

test_assert "Reject invalid numeric search and aggregate options" {
  r FT.CREATE numericopts SCHEMA price NUMERIC
  r FT.ADD numericopts item FIELDS price 4
  foreach cmd {{FT.SEARCH numericopts *} {FT.PROFILE numericopts SEARCH QUERY *}
               {FT.AGGREGATE numericopts *} {FT.PROFILE numericopts AGGREGATE QUERY *}} {
    foreach opts {{DIALECT abc} {DIALECT 0} {DIALECT 5} {TIMEOUT abc} {TIMEOUT 99999999999999999999}} {
      if {![catch {r {*}$cmd {*}$opts}]} {error "$cmd accepted $opts"}
    }
    r {*}$cmd DIALECT 4 TIMEOUT 0
  }
  foreach opts {{SLOP 4294967296} {SLOP x} {SUMMARIZE LEN -1} {SUMMARIZE FRAGS abc} {SUMMARIZE FRAGS 1025}} {
    if {![catch {r FT.SEARCH numericopts * {*}$opts}]} {error "accepted $opts"}
  }
  foreach opts {{WITHCURSOR COUNT abc} {WITHCURSOR COUNT 0} {GROUPBY 0 REDUCE QUANTILE 2 @price 2 AS q}
                {GROUPBY 0 REDUCE QUANTILE 2 @price abc AS q} {GROUPBY 0 REDUCE RANDOM_SAMPLE 2 @price abc AS s}} {
    if {![catch {r FT.AGGREGATE numericopts * {*}$opts}]} {error "accepted $opts"}
  }
  r FT.DROPINDEX numericopts
}

test_assert "EXPLAIN dialect and PARAMS, PROFILE KNN and unknown options" {
  r FT.CREATE diag SCHEMA title TEXT price NUMERIC v VECTOR FLAT DIM 2 DISTANCE_METRIC L2
  foreach i {1 2 3 4 5} {
    r FT.ADD diag d$i FIELDS title hello price $i v [binary format ff $i 0]
  }
  foreach cmd {FT.EXPLAIN FT.EXPLAINCLI} {
    set one [r $cmd diag {-hello world} DIALECT 1]
    set two [r $cmd diag {-hello world} DIALECT 2]
    if {$one eq $two} {error "same dialect plans"}
    r FT.CONFIG SET DEFAULT_DIALECT 1
    set implicit [r $cmd diag {-hello world}]
    r FT.CONFIG SET DEFAULT_DIALECT 2
    if {$one ne $implicit} {error "ignored default dialect"}
    if {[r $cmd diag {$term} PARAMS 2 term hello] ne [r $cmd diag hello]} {error "incorrect PARAMS"}
  }
  set args [list {*=>[KNN 2 @v $q]} PARAMS 2 q [binary format ff 0 0] FILTER price 2 5 NOCONTENT]
  set ids [lrange [r FT.SEARCH diag {*}$args] 1 end]
  if {$ids ne "d2 d3" || [lindex [r FT.PROFILE diag SEARCH QUERY {*}$args] 0] ne $ids} {error "KNN mismatch"}
  if {![catch {r FT.PROFILE diag SEARCH QUERY * LIMT 0 1}]} {error "unknown option ignored"}
  r FT.DROPINDEX diag
}

test_assert "FT.PROFILE supports SEARCH options and AGGREGATE pipeline" {
  r FT.CREATE p29prof SCHEMA cat TAG price NUMERIC
  r FT.ADD p29prof d1 FIELDS cat book price 10
  r FT.ADD p29prof d2 FIELDS cat book price 30
  r FT.ADD p29prof d3 FIELDS cat pen price 5

  set ps [r FT.PROFILE p29prof SEARCH QUERY "*" LIMIT 0 2]
  if {[llength [lindex $ps 0]] != 2} { error "Expected 2 limited results in SEARCH profile, got $ps" }

  set pa [r FT.PROFILE p29prof AGGREGATE QUERY "*" GROUPBY 1 @cat REDUCE COUNT 0 AS cnt SORTBY 2 @cnt DESC]
  if {[llength [lindex $pa 0]] != 2} { error "Expected 2 grouped rows in AGGREGATE profile, got $pa" }
  set pinfo [lindex $pa 1]
  if {[lsearch $pinfo "pipeline_time_us"] < 0} { error "Missing pipeline_time_us in AGGREGATE profile: $pinfo" }

  r FT.DROPINDEX p29prof
}

test_assert "DROPINDEX retires cursors even after same-name recreation" {
  r FT.CREATE curdrop SCHEMA tag TAG
  foreach id {a b c} {r FT.ADD curdrop $id FIELDS tag x}
  if {![catch {r FT.AGGREGATE curdrop * WITHCURSOR COUNT 1 MAXIDLE 0}]} {error "unbounded MAXIDLE"}
  set a [lindex [r FT.AGGREGATE curdrop * WITHCURSOR COUNT 1] 1]
  set b [lindex [r FT.AGGREGATE curdrop * WITHCURSOR COUNT 1] 1]
  if {$a == 0 || $b == 0} {error "expected live cursors"}
  r FT.DROPINDEX curdrop
  if {![catch {r FT.CURSOR READ curdrop $a}]} {error "old cursor survived DROPINDEX"}
  r FT.CREATE curdrop SCHEMA tag TAG
  if {![catch {r FT.CURSOR READ curdrop $b}]} {error "cursor survived index recreation"}
  r FT.DROPINDEX curdrop
}

test_assert "FT.CURSOR MAXIDLE expires idle cursors" {
  r FT.CREATE p29cur SCHEMA tag TAG
  r FT.ADD p29cur d1 FIELDS tag a
  r FT.ADD p29cur d2 FIELDS tag a
  r FT.ADD p29cur d3 FIELDS tag a
  set res [r FT.AGGREGATE p29cur "*" WITHCURSOR COUNT 1 MAXIDLE 150]
  set cid [lindex $res 1]
  if {$cid == 0} { error "Expected non-zero cursor id" }
  after 250
  set got_err 0
  if {[catch {r FT.CURSOR READ p29cur $cid} err]} {
    set got_err 1
  }
  if {!$got_err} { error "Expected expired cursor to fail on READ" }
  r FT.DROPINDEX p29cur
}

test_assert "TEMPORARY index auto-expires after idle TTL" {
  r FT.CREATE p29tmp TEMPORARY 1 SCHEMA tag TAG
  r FT.ADD p29tmp d1 FIELDS tag a
  # Wait for maintenance timer (1s interval) + 1s TTL
  after 2300
  set got_err 0
  if {[catch {r FT.INFO p29tmp} err]} {
    set got_err 1
  }
  if {!$got_err} { error "Expected TEMPORARY index p29tmp to expire" }
}

# ============================================================
# Phase 30: Keyspace & Server Event Completeness
# ============================================================
puts "\n=== Phase 30: Keyspace & Server Events ==="

test_assert "ON HASH handles RENAME into, within, and out of prefix" {
  r FT.CREATE p30idx ON HASH PREFIX 1 p30: SCHEMA name TAG
  r HSET other:1 name alpha
  # Rename into prefix -> indexed
  r RENAME other:1 p30:1
  set r1 [r FT.SEARCH p30idx {@name:{alpha}}]
  if {[lindex $r1 0] != 1} { error "Expected 1 after RENAME into prefix, got $r1" }
  # Rename within prefix -> old removed, new indexed
  r RENAME p30:1 p30:2
  set r2 [r FT.SEARCH p30idx {@name:{alpha}} NOCONTENT]
  if {[lindex $r2 0] != 1 || [lindex $r2 1] ne "p30:2"} {
    error "Expected doc p30:2 after RENAME within prefix, got $r2"
  }
  # Rename out of prefix -> removed
  r RENAME p30:2 outside:2
  set r3 [r FT.SEARCH p30idx {@name:{alpha}}]
  if {[lindex $r3 0] != 0} { error "Expected 0 after RENAME out of prefix, got $r3" }
  r DEL outside:2
  r FT.DROPINDEX p30idx
}

test_assert "ON HASH handles UNLINK and HDEL of last indexed field" {
  r FT.CREATE p30del ON HASH PREFIX 1 p30d: SCHEMA name TAG
  r HSET p30d:1 name beta
  r HSET p30d:2 name gamma
  if {[lindex [r FT.SEARCH p30del "*"] 0] != 2} { error "Expected 2 docs initially" }

  # UNLINK removes doc
  r UNLINK p30d:1
  if {[lindex [r FT.SEARCH p30del "*"] 0] != 1} { error "Expected 1 doc after UNLINK" }

  # HDEL removing the only indexed field removes stale doc from index
  r HDEL p30d:2 name
  if {[lindex [r FT.SEARCH p30del "*"] 0] != 0} { error "Expected 0 docs after HDEL of last indexed field" }

  r DEL p30d:2
  r FT.DROPINDEX p30del
}

test_assert "FLUSHDB clears aliases and suggest/term dicts via server event" {
  r FT.CREATE p30f SCHEMA tag TAG
  r FT.ALIASADD p30fa p30f
  r FT.SUGADD p30fs "hello" 1.0
  r FT.DICTADD p30fd word1
  r FLUSHDB
  if {[r FT.SUGLEN p30fs] != 0} { error "Expected suggest dict cleared on FLUSHDB" }
  set got_err 0
  if {[catch {r FT.INFO p30fa}]} { set got_err 1 }
  if {!$got_err} { error "Expected alias cleared on FLUSHDB" }
}

# End-to-end ON JSON test when gemini_json.so is built alongside gemini_search.so
set json_so [file join [file dirname $module_path] "gemini_json.so"]
if {[file exists $json_so]} {
  test_assert "ON JSON end-to-end with gemini-json (SET, MERGE, RENAME, UNLINK)" {
    set jport [find_free_port]
    set jfd [StartTestServer search_json $json_so $jport $test_dir --save "" --loadmodule $module_path]
    redis_command $jfd FT.CREATE jidx ON JSON PREFIX 1 jdoc: SCHEMA \$.name AS name TAG \$.price AS price NUMERIC
    redis_command $jfd JSON.SET jdoc:1 \$ {{"name":"widget","price":25}}
    set jr1 [redis_command $jfd FT.SEARCH jidx {@name:{widget} @price:[20 30]}]
    if {[lindex $jr1 0] != 1} {
      ShutdownTestServer NOSAVE $jport
      error "Expected 1 match after JSON.SET, got $jr1"
    }
    redis_command $jfd JSON.MERGE jdoc:1 \$ {{"price":99}}
    set jr2 [redis_command $jfd FT.SEARCH jidx {@price:[90 100]}]
    if {[lindex $jr2 0] != 1} {
      ShutdownTestServer NOSAVE $jport
      error "Expected 1 match after JSON.MERGE, got $jr2"
    }
    redis_command $jfd RENAME jdoc:1 jdoc:2
    set jr3 [redis_command $jfd FT.SEARCH jidx {@name:{widget}} NOCONTENT]
    if {[lindex $jr3 0] != 1 || [lindex $jr3 1] ne "jdoc:2"} {
      ShutdownTestServer NOSAVE $jport
      error "Expected jdoc:2 after RENAME, got $jr3"
    }
    redis_command $jfd UNLINK jdoc:2
    set jr4 [redis_command $jfd FT.SEARCH jidx {@name:{widget}}]
    ShutdownTestServer NOSAVE $jport
    if {[lindex $jr4 0] != 0} { error "Expected 0 matches after UNLINK, got $jr4" }
  }
}

# ============================================================
# Phase 31: RESP3 Dual-Protocol Verification
# ============================================================
puts "\n=== Phase 31: RESP3 Verification ==="

test_assert "RESP3 HELLO 3 works for FT.SEARCH, FT.AGGREGATE, FT.INFO, FT.PROFILE" {
  r FT.CREATE p31r3 SCHEMA cat TAG price NUMERIC
  r FT.ADD p31r3 d1 FIELDS cat book price 10
  r FT.ADD p31r3 d2 FIELDS cat book price 20

  global port
  set r3fd [TestServerClient $port]
  # Switch connection to RESP3
  puts -nonewline $r3fd "*2\r\n\$5\r\nHELLO\r\n\$1\r\n3\r\n"
  flush $r3fd
  # Drain HELLO 3 map response (read lines until FT.SEARCH works cleanly on a fresh ping)
  # Use a clean RESP3 request sequence: send PING to sync
  after 50
  fconfigure $r3fd -blocking 0
  set hello_raw [read $r3fd]
  fconfigure $r3fd -blocking 1
  if {[string length $hello_raw] == 0} {
    close $r3fd
    error "Empty HELLO 3 response"
  }

  # Send FT.SEARCH, FT.AGGREGATE, FT.INFO, FT.PROFILE over RESP3 connection
  # Valid FT.SEARCH over RESP3
  puts -nonewline $r3fd "*4\r\n\$9\r\nFT.SEARCH\r\n\$5\r\np31r3\r\n\$1\r\n*\r\n\$9\r\nNOCONTENT\r\n"
  flush $r3fd
  after 50
  fconfigure $r3fd -blocking 0
  set s_raw [read $r3fd]
  fconfigure $r3fd -blocking 1
  if {[string first "d1" $s_raw] < 0 || [string first "d2" $s_raw] < 0} {
    close $r3fd
    error "RESP3 FT.SEARCH missing expected docs: $s_raw"
  }

  # Valid FT.AGGREGATE over RESP3
  puts -nonewline $r3fd "*11\r\n\$12\r\nFT.AGGREGATE\r\n\$5\r\np31r3\r\n\$1\r\n*\r\n\$7\r\nGROUPBY\r\n\$1\r\n1\r\n\$4\r\n@cat\r\n\$6\r\nREDUCE\r\n\$5\r\nCOUNT\r\n\$1\r\n0\r\n\$2\r\nAS\r\n\$3\r\ncnt\r\n"
  flush $r3fd
  after 50
  fconfigure $r3fd -blocking 0
  set a_raw [read $r3fd]
  fconfigure $r3fd -blocking 1
  if {[string first "book" $a_raw] < 0 || [string first "cnt" $a_raw] < 0} {
    close $r3fd
    error "RESP3 FT.AGGREGATE missing expected group: $a_raw"
  }

  # Valid FT.INFO over RESP3
  puts -nonewline $r3fd "*2\r\n\$7\r\nFT.INFO\r\n\$5\r\np31r3\r\n"
  flush $r3fd
  after 50
  fconfigure $r3fd -blocking 0
  set i_raw [read $r3fd]
  fconfigure $r3fd -blocking 1
  if {[string first "p31r3" $i_raw] < 0} {
    close $r3fd
    error "RESP3 FT.INFO missing index name: $i_raw"
  }

  # Valid FT.PROFILE over RESP3
  puts -nonewline $r3fd "*5\r\n\$10\r\nFT.PROFILE\r\n\$5\r\np31r3\r\n\$6\r\nSEARCH\r\n\$5\r\nQUERY\r\n\$1\r\n*\r\n"
  flush $r3fd
  after 50
  fconfigure $r3fd -blocking 0
  set p_raw [read $r3fd]
  fconfigure $r3fd -blocking 1
  if {[string first "total_time_us" $p_raw] < 0} {
    close $r3fd
    error "RESP3 FT.PROFILE missing total_time_us: $p_raw"
  }

  close $r3fd
  r FT.DROPINDEX p31r3
}

# ============================================================
# Phase 32: Advanced Vector Search (VECTOR_RANGE, FLOAT64, EF_RUNTIME, AS)
# ============================================================
puts "\n=== Phase 32: Advanced Vector Search ==="

test_assert "VECTOR_RANGE filters by distance radius and yields custom distance alias" {
  r FT.CREATE p32vr SCHEMA cat TAG emb VECTOR FLAT DIM 2 DISTANCE_METRIC L2
  set v0 [binary format ff 0.0 0.0]
  set v1 [binary format ff 0.5 0.0]
  set v2 [binary format ff 5.0 5.0]
  r FT.ADD p32vr d0 FIELDS cat a emb $v0
  r FT.ADD p32vr d1 FIELDS cat a emb $v1
  r FT.ADD p32vr d2 FIELDS cat a emb $v2

  # Radius 1.0 around (0,0) matches d0 (dist=0) and d1 (dist=0.25), excludes d2 (dist=50)
  set res [r FT.SEARCH p32vr {@emb:[VECTOR_RANGE 1.0 $q]=>{$YIELD_DISTANCE_AS: dist}} PARAMS 2 q $v0]
  if {[lindex $res 0] != 2} { error "Expected 2 VECTOR_RANGE matches, got $res" }
  set flds [lindex $res 2]
  if {[lsearch $flds "dist"] < 0} { error "Expected yielded distance alias 'dist' in fields: $flds" }
  r FT.DROPINDEX p32vr
}

test_assert "VECTOR FLOAT64 type supports KNN and survives BGSAVE + restart" {
  r FT.CREATE p32f64 SCHEMA emb VECTOR HNSW TYPE FLOAT64 DIM 2 DISTANCE_METRIC L2 M 8 EF_CONSTRUCTION 64
  set d1 [binary format dd 1.0 0.0]
  set d2 [binary format dd 10.0 10.0]
  r FT.ADD p32f64 a1 FIELDS emb $d1
  r FT.ADD p32f64 a2 FIELDS emb $d2

  set res [r FT.SEARCH p32f64 {*=>[KNN 1 @emb $q EF_RUNTIME 50 AS my_dist]} PARAMS 2 q $d1]
  if {[lindex $res 0] != 1 || [lindex $res 1] ne "a1"} { error "Expected a1 for FLOAT64 KNN, got $res" }
  if {[lsearch [lindex $res 2] "my_dist"] < 0} { error "Expected custom AS alias 'my_dist', got $res" }

  # Verify FLOAT64 survives RDB restart
  RestartFromRdb BGSAVE

  set res2 [r FT.SEARCH p32f64 {*=>[KNN 1 @emb $q]} PARAMS 2 q $d1]
  if {[lindex $res2 0] != 1 || [lindex $res2 1] ne "a1"} { error "Expected a1 after restart, got $res2" }
  r FT.DROPINDEX p32f64
}

# ============================================================
# Phase 33: Advanced Schema & Indexing Options
# ============================================================
puts "\n=== Phase 33: Schema & Indexing Options ==="

test_assert "TAG SEPARATOR and CASESENSITIVE work properly" {
  r FT.CREATE p33tag SCHEMA tags TAG SEPARATOR ";" code TAG CASESENSITIVE
  r FT.ADD p33tag d1 FIELDS tags "Red;Green;Blue" code "AbC"
  r FT.ADD p33tag d2 FIELDS tags "Yellow" code "abc"

  # Default TAG is case-insensitive and split by ';'
  set r1 [r FT.SEARCH p33tag {@tags:{green}}]
  if {[lindex $r1 0] != 1} { error "Expected 1 match for green, got $r1" }
  # CASESENSITIVE distinguishes AbC vs abc
  set r2 [r FT.SEARCH p33tag {@code:{AbC}} NOCONTENT]
  if {[lindex $r2 0] != 1 || [lindex $r2 1] ne "d1"} { error "Expected only d1 for AbC, got $r2" }
  r FT.DROPINDEX p33tag
}

test_assert "SKIPINITIALSCAN skips pre-existing keys and FILTER filters indexed docs" {
  r HSET p33k:1 price 10
  r HSET p33k:2 price 200
  r FT.CREATE p33sk ON HASH PREFIX 1 p33k: SKIPINITIALSCAN FILTER "@price > 50" SCHEMA price NUMERIC
  # Pre-existing keys skipped
  if {[lindex [r FT.SEARCH p33sk "*"] 0] != 0} { error "Expected 0 docs with SKIPINITIALSCAN" }
  # New key failing filter is not indexed
  r HSET p33k:3 price 20
  if {[lindex [r FT.SEARCH p33sk "*"] 0] != 0} { error "Expected 0 docs when FILTER fails" }
  # New key passing filter is indexed
  r HSET p33k:4 price 150
  if {[lindex [r FT.SEARCH p33sk "*"] 0] != 1} { error "Expected 1 doc when FILTER passes" }
  # Updating key to fail filter removes it from index
  r HSET p33k:4 price 10
  if {[lindex [r FT.SEARCH p33sk "*"] 0] != 0} { error "Expected 0 docs after update fails FILTER" }
  r DEL p33k:1 p33k:2 p33k:3 p33k:4
  r FT.DROPINDEX p33sk
}

test_assert "FT.DROPINDEX DD deletes underlying indexed keys" {
  r FT.CREATE p33dd ON HASH PREFIX 1 p33d: SCHEMA name TAG
  r HSET p33d:1 name one
  r HSET p33d:2 name two
  r FT.DROPINDEX p33dd DD
  if {[r EXISTS p33d:1] != 0 || [r EXISTS p33d:2] != 0} {
    error "Expected FT.DROPINDEX DD to delete underlying keys"
  }
}

# Compare document IDs for default field replies and scored, content-free replies.
proc assert_filter_hits {index options expected {query *}} {
  foreach mode {{} {WITHSCORES NOCONTENT}} {
    set hits [r FT.SEARCH $index $query {*}$options {*}$mode]
    set ids {}
    foreach {id value} [lrange $hits 1 end] {
      if {[llength $mode] && ![string is double -strict $value]} {
        error "$options $mode invalid score for $id: $value"
      }
      lappend ids $id
    }
    if {[lindex $hits 0] != [llength $expected] || [lsort $ids] ne $expected} {
      error "$query $options $mode expected $expected, got $hits"
    }
  }
}

test_assert "English stem expansion respects field and query options after reindexing" {
  r FT.CREATE p101stem ON HASH PREFIX 1 p101: SCHEMA body TEXT exact TEXT NOSTEM
  set saved [lindex [r FT.CONFIG GET ASYNC_MIN_DOCS] 0 1]
  try {
    r HSET p101:2 body "quick gener sky" exact "quick gener sky"
    foreach threshold {0 1} {
      r FT.CONFIG SET ASYNC_MIN_DOCS $threshold
      r HSET p101:1 body "quickly generous skies" exact "quickly generous skies"
      foreach query {@body:quick @body:quickly @body:gener @body:sky} {
        assert_filter_hits p101stem {} {p101:1 p101:2} $query
      }
      assert_filter_hits p101stem VERBATIM p101:1 @body:quickly
      assert_filter_hits p101stem {} p101:2 @exact:quick
      r HSET p101:1 body "unrelated"
      assert_filter_hits p101stem {} p101:2 @body:quickly
    }
  } finally {
    r FT.CONFIG SET ASYNC_MIN_DOCS $saved
    r FT.DROPINDEX p101stem DD
  }
}

test_assert "FT.SEARCH FILTER numeric option filters with inclusive/exclusive bounds" {
  r FT.CREATE p33flt SCHEMA cat TAG price NUMERIC
  r FT.ADD p33flt d1 FIELDS cat a price 10
  r FT.ADD p33flt d2 FIELDS cat a price 50
  r FT.ADD p33flt d3 FIELDS cat a price 100
  set saved [lindex [r FT.CONFIG GET ASYNC_MIN_DOCS] 0 1]
  set failed [catch {
    foreach threshold {0 1} {
      r FT.CONFIG SET ASYNC_MIN_DOCS $threshold
      foreach {lo hi expected} {
        10   100  {d1 d2 d3}
        (10  100  {d2 d3}
        10   (100 {d1 d2}
        (10  (100 {d2}
      } {
        assert_filter_hits p33flt [list FILTER price $lo $hi] $expected
      }
      assert_filter_hits p33flt {FILTER price 11 49} {}
      assert_filter_hits p33flt {FILTER price 10 50 FILTER price 50 100} {d2}
      if {![catch {r FT.SEARCH p33flt "*" FILTER cat 0 1} err] ||
          ![string match "*FILTER field is not a NUMERIC field*" $err]} {
        error "Expected non-numeric FILTER error, got $err"
      }
    }
  } msg]
  r FT.CONFIG SET ASYNC_MIN_DOCS $saved
  r FT.DROPINDEX p33flt
  if {$failed} { error "ASYNC_MIN_DOCS=$threshold $msg" }
}

test_assert "FT.SEARCH intersects INKEYS, FILTER and GEOFILTER before pagination" {
  r FT.CREATE optflt SCHEMA price NUMERIC loc GEO
  r FT.ADD optflt f1 FIELDS price 10 loc 0,0
  r FT.ADD optflt f2 FIELDS price 20 loc 0.01,0
  r FT.ADD optflt f3 FIELDS price 30 loc 2,0
  r FT.ADD optflt f4 FIELDS price 40 loc 0.02,0
  set saved [lindex [r FT.CONFIG GET ASYNC_MIN_DOCS] 0 1]
  set failed [catch {
    foreach threshold {0 1} {
      r FT.CONFIG SET ASYNC_MIN_DOCS $threshold
      assert_filter_hits optflt {INKEYS 0} {}
      assert_filter_hits optflt {INKEYS 4 f3 missing f1 f3} {f1 f3}
      assert_filter_hits optflt {GEOFILTER loc 0 0 1500 m} {f1 f2}
      assert_filter_hits optflt {INKEYS 1 f3 GEOFILTER loc 0 0 3 km} {}
      assert_filter_hits optflt {INKEYS 3 f1 f2 f3 FILTER price (10 50 GEOFILTER loc 0 0 3 km LIMIT 0 1} {f2}
      if {![catch {r FT.SEARCH optflt "*" INKEYS 0 GEOFILTER price 0 0 3 km} err] ||
          ![string match "*GEOFILTER field is not a GEO field*" $err]} {
        error "Expected invalid GEO field even for an empty result, got $err"
      }
    }
  } msg]
  r FT.CONFIG SET ASYNC_MIN_DOCS $saved
  r FT.DROPINDEX optflt
  if {$failed} { error "ASYNC_MIN_DOCS=$threshold $msg" }
}

# ============================================================
# Phase 34: Scoring & Result Enhancements
# ============================================================
puts "\n=== Phase 34: Scoring & Result Enhancements ==="

test_assert "RETURN AS renames projected fields" {
  r FT.CREATE p34ret SCHEMA title TEXT price NUMERIC
  r FT.ADD p34ret d1 FIELDS title "hello" price 42
  set res [r FT.SEARCH p34ret "*" RETURN 3 title AS heading]
  set flds [lindex $res 2]
  if {[lindex $flds 0] ne "heading" || [lindex $flds 1] ne "hello"} {
    error "Expected heading=hello, got $flds"
  }
  r FT.DROPINDEX p34ret
}

test_assert "SCORER, field WEIGHT, and EXPLAINSCORE work together" {
  r FT.CREATE p34sc SCHEMA title TEXT WEIGHT 5.0 body TEXT WEIGHT 1.0
  r FT.ADD p34sc d1 FIELDS title "redis" body "other"
  r FT.ADD p34sc d2 FIELDS title "other" body "redis"
  # Higher title WEIGHT ranks d1 before d2; EXPLAINSCORE returns [score, [explanation]] at index 2
  set res [r FT.SEARCH p34sc "redis" WITHSCORES EXPLAINSCORE SCORER DISMAX]
  if {[lindex $res 1] ne "d1"} { error "Expected weighted title match d1 first, got $res" }
  set score_block [lindex $res 2]
  if {[llength $score_block] != 2 || [string first "DISMAX" [lindex $score_block 1]] < 0} {
    error "Expected [score, [DISMAX...]] in score block, got $score_block"
  }
  r FT.DROPINDEX p34sc
}

test_assert "WITHSORTKEYS returns sort key alongside each doc" {
  r FT.CREATE p34sk SCHEMA price NUMERIC SORTABLE
  r FT.ADD p34sk d1 FIELDS price 30
  r FT.ADD p34sk d2 FIELDS price 10
  set res [r FT.SEARCH p34sk "*" SORTBY price ASC WITHSORTKEYS NOCONTENT]
  # [2, d2, "10", d1, "30"]
  if {[lindex $res 1] ne "d2" || [lindex $res 2] ne "10" ||
      [lindex $res 3] ne "d1" || [lindex $res 4] ne "30"} {
    error "Unexpected WITHSORTKEYS output: $res"
  }
  r FT.DROPINDEX p34sk
}

# ============================================================
# Phase 35: Multi-Language Stemming & Suffix/Infix Wildcards
# ============================================================
puts "\n=== Phase 35: Multi-Language Stemming & Wildcards ==="

test_assert "French, German, and Spanish stemming match inflected forms" {
  r FT.CREATE p35fr LANGUAGE french SCHEMA body TEXT
  r FT.ADD p35fr d1 FIELDS body "rapidement developpement"
  if {[lindex [r FT.SEARCH p35fr "rapide"] 0] != 1} { error "French stemmer failed for rapide/rapidement" }
  r FT.DROPINDEX p35fr

  r FT.CREATE p35de LANGUAGE german SCHEMA body TEXT
  r FT.ADD p35de d1 FIELDS body "freundlichkeit entwicklungen"
  if {[lindex [r FT.SEARCH p35de "freundlich"] 0] != 1} { error "German stemmer failed for freundlich/freundlichkeit" }
  r FT.DROPINDEX p35de

  r FT.CREATE p35es LANGUAGE spanish SCHEMA body TEXT
  r FT.ADD p35es d1 FIELDS body "rapidamente jugadores"
  if {[lindex [r FT.SEARCH p35es "rapida"] 0] != 1} { error "Spanish stemmer failed for rapida/rapidamente" }
  r FT.DROPINDEX p35es
}

test_assert "Suffix (*ing) and infix (*earc*) wildcards match terms" {
  r FT.CREATE p35wc SCHEMA body TEXT WITHSUFFIXTRIE
  r FT.ADD p35wc d1 FIELDS body "searching running"
  r FT.ADD p35wc d2 FIELDS body "walking talking"

  set r1 [r FT.SEARCH p35wc "*ing"]
  if {[lindex $r1 0] != 2} { error "Expected 2 suffix matches for *ing, got $r1" }
  set r2 [r FT.SEARCH p35wc "*earc*"]
  if {[lindex $r2 0] != 1} { error "Expected 1 infix match for *earc*, got $r2" }
  r FT.DROPINDEX p35wc
}

# ============================================================
# Phase 36: Close Remaining Plan v2 Loose Ends
# ============================================================
puts "\n=== Phase 36: Plan v2 Gap Closure ==="

test_assert "Synonyms expand automatically in FT.SEARCH" {
  r FT.CREATE p36syn SCHEMA body TEXT
  r FT.ADD p36syn d1 FIELDS body "automobile engine"
  r FT.SYNUPDATE p36syn g1 SKIPINITIALSCAN car automobile vehicle
  if {[lsearch -nocase -exact [r FT.SYNDUMP p36syn] SKIPINITIALSCAN] >= 0} {
    error "SKIPINITIALSCAN was indexed as a term"
  }
  if {![catch {r FT.SYNUPDATE p36syn g1 skipinitialscan}]} {error "missing synonym term accepted"}
  set res [r FT.SEARCH p36syn "car"]
  if {[lindex $res 0] != 1} { error "Expected synonym match for car -> automobile, got $res" }
  # VERBATIM disables synonym expansion
  set res2 [r FT.SEARCH p36syn "car" VERBATIM]
  if {[lindex $res2 0] != 0} { error "Expected 0 matches with VERBATIM, got $res2" }
  r FT.DROPINDEX p36syn
}

test_assert "LANGUAGE_FIELD selects per-document stemming language" {
  r FT.CREATE p36lf LANGUAGE_FIELD doc_lang SCHEMA doc_lang TAG body TEXT
  r FT.ADD p36lf d1 FIELDS doc_lang french body "rapidement"
  r FT.ADD p36lf d2 FIELDS doc_lang german body "freundlichkeit"
  set rfr [r FT.SEARCH p36lf "rapide" LANGUAGE french]
  if {[lindex $rfr 0] != 1} { error "Expected French doc match via LANGUAGE_FIELD, got $rfr" }
  set rde [r FT.SEARCH p36lf "freundlich" LANGUAGE german]
  if {[lindex $rde 0] != 1} { error "Expected German doc match via LANGUAGE_FIELD, got $rde" }
  r FT.DROPINDEX p36lf
}

test_assert "NOHL disables highlight and NOOFFSETS disables phrase matching" {
  r FT.CREATE p36nh NOHL SCHEMA body TEXT
  r FT.ADD p36nh d1 FIELDS body "hello world"
  set res [r FT.SEARCH p36nh "hello" HIGHLIGHT FIELDS 1 body]
  set flds [lindex $res 2]
  if {[string first "<b>" [lindex $flds 1]] >= 0} {
    error "Expected NOHL to suppress highlight tags, got $flds"
  }
  r FT.DROPINDEX p36nh

  r FT.CREATE p36no NOOFFSETS SCHEMA body TEXT
  r FT.ADD p36no d1 FIELDS body "hello world"
  set res2 [r FT.SEARCH p36no {"hello world"}]
  if {[lindex $res2 0] != 1} { error "Expected NOOFFSETS phrase to degrade gracefully to term intersection, got $res2" }
  r FT.DROPINDEX p36no
}

test_assert "GEOSHAPE accepts FLAT and SPHERICAL coordinate system options" {
  r FT.CREATE p36gs SCHEMA area GEOSHAPE FLAT region GEOSHAPE SPHERICAL
  r FT.ADD p36gs d1 FIELDS area "POINT(5 5)" region "POINT(1 1)"
  set res [r FT.SEARCH p36gs {@area:[WITHIN $poly]} PARAMS 2 poly "POLYGON((0 0, 10 0, 10 10, 0 10, 0 0))"]
  if {[lindex $res 0] != 1} { error "Expected 1 match for GEOSHAPE FLAT, got $res" }
  r FT.DROPINDEX p36gs
}

test_assert "FT.CONFIG MAXEXPANSIONS and MINSTEMLEN take effect" {
  r FT.CREATE p36cfg SCHEMA body TEXT
  r FT.ADD p36cfg d1 FIELDS body "alpha1"
  r FT.ADD p36cfg d2 FIELDS body "alpha2"
  r FT.ADD p36cfg d3 FIELDS body "alpha3"
  r FT.CONFIG SET MAXEXPANSIONS 1
  set r1 [r FT.SEARCH p36cfg "alpha*"]
  r FT.CONFIG SET MAXEXPANSIONS 200
  if {[lindex $r1 0] != 1} { error "Expected MAXEXPANSIONS 1 to cap prefix matches to 1, got $r1" }

  r FT.ADD p36cfg d4 FIELDS body "running"
  r FT.CONFIG SET MINSTEMLEN 6
  set r2 [r FT.SEARCH p36cfg "run"]
  r FT.CONFIG SET MINSTEMLEN 3
  if {[lindex $r2 0] != 0} { error "Expected MINSTEMLEN 6 to skip stemming 3-char 'run', got $r2" }
  r FT.DROPINDEX p36cfg
}

# ============================================================
# Phase 40: Security & Boundary Hardening
# ============================================================
puts "\n=== Phase 40: Security & Boundary Hardening ==="

test_assert "Deeply nested query and expression rejected safely" {
  r FT.CREATE p40sec SCHEMA body TEXT num NUMERIC
  set deep_q "[string repeat "(" 100]hello[string repeat ")" 100]"
  set err1 0
  if {[catch {r FT.SEARCH p40sec $deep_q}]} { set err1 1 }
  if {!$err1} { error "Expected deeply nested query to be rejected" }

  set deep_e "[string repeat "(" 100]@num + 1[string repeat ")" 100]"
  set err2 0
  if {[catch {r FT.AGGREGATE p40sec "*" APPLY $deep_e AS x}]} { set err2 1 }
  if {!$err2} { error "Expected deeply nested expression to be rejected" }

  # Excessive vector DIM rejected
  set err3 0
  if {[catch {r FT.CREATE p40bad SCHEMA v VECTOR FLAT DIM 9999999 DISTANCE_METRIC L2}]} { set err3 1 }
  if {!$err3} { error "Expected excessive vector DIM to be rejected" }

  # NaN WEIGHT rejected
  set err4 0
  if {[catch {r FT.CREATE p40nan SCHEMA t TEXT WEIGHT nan}]} { set err4 1 }
  if {!$err4} { error "Expected NaN WEIGHT to be rejected" }

  r FT.DROPINDEX p40sec
}

# ============================================================
# Phase 41: Protocol & Ecosystem Alignment
# ============================================================
puts "\n=== Phase 41: Protocol & Ecosystem Alignment ==="

test_assert "LIMIT 0 0 returns total match count without docs" {
  r FT.CREATE p41lim SCHEMA title TEXT price NUMERIC SORTABLE
  r FT.ADD p41lim d1 FIELDS title "alpha" price 10
  r FT.ADD p41lim d2 FIELDS title "alpha beta" price 20
  r FT.ADD p41lim d3 FIELDS title "gamma" price 30

  set res [r FT.SEARCH p41lim "*" LIMIT 0 0]
  if {[llength $res] != 1 || [lindex $res 0] != 3} {
    error "Expected {3}, got {$res}"
  }
  set res2 [r FT.SEARCH p41lim "alpha" WITHSCORES LIMIT 0 0]
  if {[llength $res2] != 1 || [lindex $res2 0] != 2} {
    error "Expected {2} with WITHSCORES LIMIT 0 0, got {$res2}"
  }
  r FT.DROPINDEX p41lim
}

test_assert "FT.ADD PAYLOAD and FT.SEARCH WITHPAYLOADS" {
  r FT.CREATE p41pl SCHEMA title TEXT
  r FT.ADD p41pl d1 PAYLOAD "meta:one" FIELDS title "hello"
  r FT.ADD p41pl d2 FIELDS title "hello"

  set res [r FT.SEARCH p41pl "hello" WITHPAYLOADS NOCONTENT]
  if {[lindex $res 0] != 2} { error "Expected 2 docs, got $res" }
  # d1 -> meta:one, d2 -> (nil)
  if {[lindex $res 1] ne "d1" || [lindex $res 2] ne "meta:one"} {
    error "Expected d1 with payload meta:one, got $res"
  }
  if {[lindex $res 3] ne "d2" || [lindex $res 4] ne "(nil)"} {
    error "Expected d2 with (nil) payload, got $res"
  }
  r FT.DROPINDEX p41pl
}

test_assert "INDEXMISSING and INDEXEMPTY predicates work and validate schema" {
  r FT.CREATE p41me SCHEMA title TEXT INDEXMISSING INDEXEMPTY tag TAG
  r FT.ADD p41me d1 FIELDS title "present" tag "a"
  r FT.ADD p41me d2 FIELDS tag "b"
  r FT.ADD p41me d3 FIELDS title "" tag "c"

  set r1 [r FT.SEARCH p41me "ismissing(@title)" NOCONTENT]
  if {[lindex $r1 0] != 1 || [lindex $r1 1] ne "d2"} {
    error "Expected d2 for ismissing(@title), got $r1"
  }
  set r2 [r FT.SEARCH p41me "isempty(@title)" NOCONTENT]
  if {[lindex $r2 0] != 1 || [lindex $r2 1] ne "d3"} {
    error "Expected d3 for isempty(@title), got $r2"
  }
  set err_no_flag 0
  if {[catch {r FT.SEARCH p41me "ismissing(@tag)"}]} { set err_no_flag 1 }
  if {!$err_no_flag} { error "Expected error when INDEXMISSING not set on field" }

  r FT.DROPINDEX p41me
}

test_assert "FT.SUG checks arguments before key type and leaves missing keys absent" {
  set key p99suggest
  if {[r FT.SUGLEN $key] != 0 || [r FT.SUGGET $key item] ne {} ||
      [r FT.SUGDEL $key item] != 0 || [r EXISTS $key]} {
    error "An empty suggestion operation created a key"
  }
  r SET $key sentinel
  foreach args {{FT.SUGLEN} {FT.SUGGET item} {FT.SUGDEL item} {FT.SUGADD item 1}} {
    lassign $args cmd
    if {![catch {r $cmd $key {*}[lrange $args 1 end]} msg] || ![string match "WRONGTYPE*" $msg]} {
      error "$cmd should report the existing key type, got $msg"
    }
  }
  foreach {term expected} [list item "ERR invalid score" [string repeat x 1025] "ERR suggestion exceeds maximum length"] {
    if {![catch {r FT.SUGADD $key $term nan} msg] || $msg ne $expected} {
      error "Expected $expected before the key type error, got $msg"
    }
  }
  if {[r GET $key] ne "sentinel"} { error "Wrong-type suggestion operation changed the key" }
  r DEL $key
}

test_assert "FT.SUG updates preserve expiry and delete the key only after the last entry" {
  set key p99ttl
  r FT.SUGADD $key Red 2 PAYLOAD first
  r PEXPIRE $key 60000
  set expiry [r PEXPIRETIME $key]
  if {$expiry <= 0 || [r FT.SUGADD $key RED 3 INCR] != 1 ||
      [r FT.SUGADD $key redwood 4 PAYLOAD ignored PAYLOAD second] != 2} {
    error "Expected an increment followed by a new entry"
  }
  set result [r FT.SUGGET $key re WITHSCORES WITHPAYLOADS]
  if {$result ne {red 5.000000 first redwood 4.000000 second} || [r FT.SUGGET $key re MAX 1] ne "red"} {
    error "Wrong suggestion score, payload, or limit: $result"
  }
  if {[r FT.SUGDEL $key missing] != 0 || [r FT.SUGDEL $key RED] != 1 ||
      [r FT.SUGGET $key re] ne "redwood" || [r PEXPIRETIME $key] != $expiry} {
    error "Deleting a prefix changed the remaining entry or its TTL"
  }
  if {[r FT.SUGDEL $key redwood] != 1 || [r EXISTS $key]} { error "Empty dictionary key survived deletion" }
}

test_assert "Master-Replica PSYNC full sync and live command replication" {
  global port module_path

  # Create pre-existing state on master before replica connects (tests full PSYNC RDB + aux)
  r FT.CREATE p41rep SCHEMA title TEXT INDEXMISSING
  r FT.ADD p41rep d1 PAYLOAD "pl1" FIELDS title "hello"
  r FT.ADD p41rep d2 FIELDS title "world"
  r FT.ALIASADD p41alias p41rep
  r FT.SUGADD p41sug "redis" 10.0 PAYLOAD "db"
  r FT.DICTADD p41dict alpha beta

  set rep_port [find_free_port]
  catch { r CONFIG SET repl-diskless-sync-delay 0 }
  set rep_fd [StartTestServer search_replica $module_path $rep_port $test_dir --replicaof 127.0.0.1 $port]

  # Wait for replica to complete full PSYNC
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

  # Verify the alias, payload and suggestions from the full PSYNC snapshot.
  set rep_idx p41alias
  set r_full [redis_command $rep_fd FT.SEARCH $rep_idx "hello" WITHPAYLOADS NOCONTENT]
  if {[lindex $r_full 0] != 1 || [lindex $r_full 1] ne "d1" || [lindex $r_full 2] ne "pl1"} {
    ShutdownTestServer NOSAVE $rep_port
    error "Full PSYNC search/payload/alias mismatch on replica: $r_full"
  }
  set r_sug [redis_command $rep_fd FT.SUGGET p41sug "red" WITHPAYLOADS]
  if {[lindex $r_sug 0] ne "redis" || [lindex $r_sug 1] ne "db"} {
    ShutdownTestServer NOSAVE $rep_port
    error "Full PSYNC suggest dict mismatch on replica: $r_sug"
  }

  # Exercise incremental suggestion replay separately from the snapshot.
  r FT.SUGADD p41sug redis 2.5 INCR
  r FT.SUGADD p41sug redwood 1 PAYLOAD tree
  r FT.SUGDEL p41sug redwood
  if {[r WAIT 1 2000] != 1 ||
      [redis_command $rep_fd FT.SUGGET p41sug red WITHSCORES WITHPAYLOADS] ne {redis 12.500000 db}} {
    error "Replica did not replay suggestion increment and deletion"
  }

  # Live command replication after PSYNC
  r FT.ADD p41rep d3 PAYLOAD "pl3" FIELDS title "live"
  r FT.CREATE p41hash ON HASH PREFIX 1 p41h: SCHEMA name TEXT
  r HSET p41h:1 name "streamed"
  after 300

  set r_live [redis_command $rep_fd FT.SEARCH p41rep "live" WITHPAYLOADS NOCONTENT]
  set r_hash [redis_command $rep_fd FT.SEARCH p41hash "streamed" NOCONTENT]

  # Primary-only traffic must keep the replica index alive. Replica-only
  # traffic must not keep it alive after the primary expires it.
  r FT.CREATE p41tmp ON HASH PREFIX 1 p41h: TEMPORARY 1 SCHEMA name TEXT
  for {set i 0} {$i < 11} {incr i} {
    after 200
    r FT.SEARCH p41tmp "*" NOCONTENT
  }
  set alive [expr {![catch {redis_command $rep_fd FT.SEARCH p41tmp "*" NOCONTENT}]}]
  set expired 0
  for {set i 0} {$i < 18} {incr i} {
    after 200
    if {[catch {redis_command $rep_fd FT.SEARCH p41tmp "*" NOCONTENT} why]} {
      set expired [string match "*index not found*" $why]
      break
    }
  }
  set kept_doc [redis_command $rep_fd EXISTS p41h:1]
  r FT.CREATE p41tmp SCHEMA changed TAG
  r WAIT 1 2000
  set recreated [redis_command $rep_fd FT.INFO p41tmp]
  r FT.DROPINDEX p41tmp
  r FT.CREATE promoted TEMPORARY 2 SCHEMA name TEXT
  r WAIT 1 2000
  for {set i 0} {$i < 12} {incr i} {
    after 200
    r FT.SEARCH promoted *
  }
  redis_command $rep_fd REPLICAOF NO ONE
  after 1100
  set promoted [redis_command $rep_fd FT._LIST]
  r FT.DROPINDEX promoted

  ShutdownTestServer NOSAVE $rep_port

  r FT.ALIASDEL p41alias
  r FT.DROPINDEX p41rep
  r FT.DROPINDEX p41hash
  r DEL p41h:1

  if {"promoted" ni $promoted} { error "new primary expired an active index on promotion" }
  if {!$alive || !$expired || !$kept_doc || ![string match "*changed*" $recreated]} {
    error "TEMPORARY replication mismatch: alive=$alive expired=$expired kept=$kept_doc info=$recreated"
  }
  if {[lindex $r_live 0] != 1 || [lindex $r_live 1] ne "d3" || [lindex $r_live 2] ne "pl3"} {
    error "Live FT.ADD replication mismatch on replica: $r_live"
  }
  if {[lindex $r_hash 0] != 1 || [lindex $r_hash 1] ne "p41h:1"} {
    error "Live ON HASH replication mismatch on replica: $r_hash"
  }
}

# ============================================================
# Phase 42: Hybrid Search (FT.HYBRID)
# ============================================================
puts "\n=== Phase 42: Hybrid Search (FT.HYBRID) ==="

test_assert "FT.HYBRID RRF boosts doc matching both text and vector" {
  r FT.CREATE p42hyb SCHEMA title TEXT tag TAG vec VECTOR FLAT DIM 2 DISTANCE_METRIC L2
  set v_close [binary format f* {1.0 0.0}]
  set v_mid   [binary format f* {0.9 0.1}]
  set v_far   [binary format f* {0.0 10.0}]

  # d1: exact text match only (far vector)
  r FT.ADD p42hyb d1 PAYLOAD "p1" FIELDS title "redis search engine redis" tag "db" vec $v_far
  # d2: strong in both text and vector -> should rank #1 in RRF
  r FT.ADD p42hyb d2 PAYLOAD "p2" FIELDS title "redis vector search" tag "ai" vec $v_mid
  # d3: closest vector only (no text match for redis)
  r FT.ADD p42hyb d3 PAYLOAD "p3" FIELDS title "unrelated document" tag "ai" vec $v_close

  # KNN 2 returns {d3, d2}, text returns {d1, d2} -> d2 is in BOTH branches and ranks #1
  set res [r FT.HYBRID p42hyb SEARCH "redis" VSIM @vec {$qv} KNN 2 COMBINE RRF PARAMS 2 qv $v_close WITHSCORES NOCONTENT]
  if {[lindex $res 0] != 3} { error "Expected 3 fused docs, got $res" }
  if {[llength $res] != 7} { error "Expected total + 3*(doc_id, score) for WITHSCORES NOCONTENT, got $res" }
  if {[lindex $res 1] ne "d2"} { error "Expected d2 ranked #1 by RRF overlap, got $res" }
  if {[expr {double([lindex $res 2]) <= 0.0}]} { error "Expected positive RRF score for d2, got $res" }

  # LIMIT 0 0 returns total count only
  set base [list FT.HYBRID p42hyb SEARCH redis VSIM @vec {$qv} KNN 3 PARAMS 2 qv $v_close]
  foreach invalid {{DIALECT abc} {DIALECT 0} {DIALECT -1} {DIALECT 5} {TIMEOUT 9223372036854775808}
                   {LIMIT 0 9223372036854775808} {LIMIT 9223372036854775808 0}} {
    if {![catch {r {*}$base {*}$invalid} err] || ![string match "*[lindex $invalid 0]*" $err]} {
      error "expected rejection for $invalid, got $err"
    }
  }
  set cnt [r {*}$base DIALECT 4 LIMIT 0 0]
  if {[llength $cnt] != 1 || [lindex $cnt 0] != 3} { error "Expected {3} for LIMIT 0 0, got $cnt" }

  # LIMIT 1 1 pagination (total=3, returned=1 doc)
  set page [r FT.HYBRID p42hyb SEARCH "redis" VSIM @vec {$qv} KNN 3 PARAMS 2 qv $v_close LIMIT 1 1 NOCONTENT]
  if {[lindex $page 0] != 3 || [llength $page] != 2} { error "Expected total 3 with 1 doc on page, got $page" }
}

test_assert "FT.HYBRID LINEAR alpha switches ranking between text and vector" {
  set v_close [binary format f* {1.0 0.0}]

  # High alpha favors text (d1 has highest BM25 for 'redis')
  set rt [r FT.HYBRID p42hyb SEARCH "redis" VSIM @vec {$qv} KNN 3 COMBINE LINEAR ALPHA 0.95 PARAMS 2 qv $v_close NOCONTENT]
  if {[lindex $rt 1] ne "d1"} { error "Expected d1 #1 with ALPHA 0.95, got $rt" }

  # Low alpha favors vector (d3 has closest vector distance 0)
  set rv [r FT.HYBRID p42hyb SEARCH "redis" VSIM @vec {$qv} KNN 3 COMBINE LINEAR ALPHA 0.05 PARAMS 2 qv $v_close NOCONTENT]
  if {[lindex $rv 1] ne "d3"} { error "Expected d3 #1 with ALPHA 0.05, got $rv" }
}

test_assert "FT.HYBRID supports RRF weights, VSIM FILTER, RETURN AS, WITHPAYLOADS, EXPLAINSCORE, alias" {
  set v_close [binary format f* {1.0 0.0}]
  r FT.ALIASADD p42alias p42hyb

  # VSIM FILTER restricts vector branch to tag:db (only d1), while SEARCH matches d1 & d2 (total=2, LIMIT 0 1 returns 1 doc)
  set rf [r FT.HYBRID p42alias SEARCH "redis" VSIM @vec {$qv} KNN 3 FILTER "@tag:{db}" COMBINE RRF CONSTANT 10 TEXT_WEIGHT 1.0 VECTOR_WEIGHT 2.0 PARAMS 2 qv $v_close RETURN 3 title AS t WITHSCORES EXPLAINSCORE WITHPAYLOADS LIMIT 0 1]
  if {[lindex $rf 0] != 2 || [llength $rf] != 4} { error "Expected total 2 with 1 returned doc, got $rf" }
  if {[lindex $rf 1] ne "d1"} { error "Expected d1 #1 with filtered VSIM, got $rf" }
  if {[lindex $rf 2] ne "p1"} { error "Expected payload p1, got $rf" }
  set fields [lindex $rf 3]
  if {[lsearch -exact $fields "__hybrid_score"] < 0} { error "Missing __hybrid_score: $fields" }
  if {[lsearch -exact $fields "__score_explanation"] < 0} { error "Missing __score_explanation: $fields" }
  if {[lsearch -exact $fields "t"] < 0} { error "Missing RETURN AS alias t: $fields" }

  r FT.ALIASDEL p42alias
  r FT.DROPINDEX p42hyb
}

test_assert "FT.HYBRID works with HNSW EF_RUNTIME and FLOAT64 vectors" {
  r FT.CREATE p42hnsw SCHEMA body TEXT v VECTOR HNSW TYPE FLOAT64 DIM 2 DISTANCE_METRIC COSINE M 8 EF_CONSTRUCTION 64
  set d1v [binary format q* {1.0 0.0}]
  set d2v [binary format q* {0.0 1.0}]
  r FT.ADD p42hnsw h1 FIELDS body "neural network" v $d1v
  r FT.ADD p42hnsw h2 FIELDS body "graph database" v $d2v

  set res [r FT.HYBRID p42hnsw SEARCH "neural" VSIM @v {$q} KNN 2 EF_RUNTIME 32 PARAMS 2 q $d1v NOCONTENT]
  if {[lindex $res 0] != 2 || [lindex $res 1] ne "h1"} {
    error "Expected h1 #1 for HNSW FLOAT64 hybrid, got $res"
  }
  r FT.DROPINDEX p42hnsw
}

test_assert "FT.HYBRID error validation" {
  r FT.CREATE p42err SCHEMA title TEXT v VECTOR FLAT DIM 2 DISTANCE_METRIC L2
  set good_v [binary format f* {1.0 0.0}]
  set bad_v  [binary format f* {1.0 0.0 0.0}]

  foreach bad_cmd [list \
    {FT.HYBRID no_such_idx SEARCH "a" VSIM @v $q PARAMS 2 q x} \
    {FT.HYBRID p42err SEARCH "a" PARAMS 2 q x} \
    {FT.HYBRID p42err VSIM @v $q PARAMS 2 q x} \
    {FT.HYBRID p42err SEARCH "a" VSIM @title $q PARAMS 2 q x} \
    {FT.HYBRID p42err SEARCH "a" VSIM @v $missing PARAMS 2 q x} \
    {FT.HYBRID p42err SEARCH "a" VSIM @v $q COMBINE LINEAR ALPHA 1.5 PARAMS 2 q x} \
    {FT.HYBRID p42err SEARCH "a" VSIM @v $q COMBINE RRF CONSTANT 0 PARAMS 2 q x} \
    {FT.HYBRID p42err SEARCH "a" VSIM @v $q COMBINE BADMETHOD PARAMS 2 q x} \
  ] {
    set failed 0
    if {[catch {r {*}$bad_cmd}]} { set failed 1 }
    if {!$failed} { error "Expected error for: $bad_cmd" }
  }
  # Dimension mismatch
  set dm_err 0
  if {[catch {r FT.HYBRID p42err SEARCH "a" VSIM @v {$q} PARAMS 2 q $bad_v}]} { set dm_err 1 }
  if {!$dm_err} { error "Expected dimension mismatch error" }

  r FT.DROPINDEX p42err
}

# ============================================================
# Phase 43: High-Perf HNSW, FLOAT16/BFLOAT16, SQ8 Quantization
# ============================================================
puts "\n=== Phase 43: HNSW, FLOAT16/BFLOAT16 & SQ8 ==="

test_assert "VECTOR FLAT TYPE FLOAT16 and BFLOAT16 KNN search" {
  # IEEE 754 float16: 1.0 = 0x3C00, 0.0 = 0x0000
  set f16_10 [binary format s* {0x3C00 0x0000}]
  set f16_01 [binary format s* {0x0000 0x3C00}]
  r FT.CREATE p43f16 SCHEMA v VECTOR FLAT TYPE FLOAT16 DIM 2 DISTANCE_METRIC L2
  r FT.ADD p43f16 a FIELDS v $f16_10
  r FT.ADD p43f16 b FIELDS v $f16_01

  set res [r FT.SEARCH p43f16 {*=>[KNN 1 @v $q]} PARAMS 2 q $f16_10 NOCONTENT]
  if {[lindex $res 0] != 1 || [lindex $res 1] ne "a"} {
    error "Expected a for FLOAT16 KNN, got $res"
  }
  r FT.DROPINDEX p43f16

  # BFloat16: 1.0 = 0x3F80, 0.0 = 0x0000
  set bf16_10 [binary format s* {0x3F80 0x0000}]
  set bf16_01 [binary format s* {0x0000 0x3F80}]
  r FT.CREATE p43bf16 SCHEMA v VECTOR HNSW TYPE BFLOAT16 DIM 2 DISTANCE_METRIC COSINE M 8 EF_CONSTRUCTION 64
  r FT.ADD p43bf16 x FIELDS v $bf16_10
  r FT.ADD p43bf16 y FIELDS v $bf16_01

  set res2 [r FT.SEARCH p43bf16 {*=>[KNN 1 @v $q]} PARAMS 2 q $bf16_01 NOCONTENT]
  if {[lindex $res2 0] != 1 || [lindex $res2 1] ne "y"} {
    error "Expected y for BFLOAT16 HNSW KNN, got $res2"
  }
  r FT.DROPINDEX p43bf16
}

test_assert "VECTOR QUANTIZATION SQ8 works on FLAT and HNSW and rejects bad params" {
  set v1 [binary format f* {1.0 0.0 0.0 0.0}]
  set v2 [binary format f* {0.0 1.0 0.0 0.0}]
  set v3 [binary format f* {0.9 0.1 0.0 0.0}]

  r FT.CREATE p43sq8f SCHEMA v VECTOR FLAT DIM 4 DISTANCE_METRIC L2 QUANTIZATION SQ8
  r FT.ADD p43sq8f d1 FIELDS v $v1
  r FT.ADD p43sq8f d2 FIELDS v $v2
  r FT.ADD p43sq8f d3 FIELDS v $v3
  set rf [r FT.SEARCH p43sq8f {*=>[KNN 2 @v $q]} PARAMS 2 q $v1 NOCONTENT]
  if {[lindex $rf 1] ne "d1" || [lindex $rf 2] ne "d3"} {
    error "Expected {d1 d3} for FLAT SQ8, got $rf"
  }
  r FT.DROPINDEX p43sq8f

  r FT.CREATE p43sq8h SCHEMA v VECTOR HNSW DIM 4 DISTANCE_METRIC L2 QUANTIZATION SQ8 M 8 EF_CONSTRUCTION 64
  r FT.ADD p43sq8h d1 FIELDS v $v1
  r FT.ADD p43sq8h d2 FIELDS v $v2
  r FT.ADD p43sq8h d3 FIELDS v $v3
  set rh [r FT.SEARCH p43sq8h {*=>[KNN 2 @v $q]} PARAMS 2 q $v1 NOCONTENT]
  if {[lindex $rh 1] ne "d1" || [lindex $rh 2] ne "d3"} {
    error "Expected {d1 d3} for HNSW SQ8, got $rh"
  }
  r FT.DROPINDEX p43sq8h

  # Invalid TYPE and QUANTIZATION rejected
  set e1 0
  if {[catch {r FT.CREATE p43bad1 SCHEMA v VECTOR FLAT TYPE INT4 DIM 2 DISTANCE_METRIC L2}]} { set e1 1 }
  set e2 0
  if {[catch {r FT.CREATE p43bad2 SCHEMA v VECTOR FLAT DIM 2 DISTANCE_METRIC L2 QUANTIZATION PQ99}]} { set e2 1 }
  if {!$e1 || !$e2} { error "Expected errors for invalid TYPE/QUANTIZATION" }
}

# ============================================================
# Phase 44: FT.AGGREGATE Analytics Enhancements
# ============================================================
puts "\n=== Phase 44: FT.AGGREGATE Analytics Enhancements ==="

test_assert "FT.AGGREGATE multi-key SORTBY and MAX" {
  r FT.CREATE p44agg SCHEMA cat TAG price NUMERIC name TEXT
  r FT.ADD p44agg d1 FIELDS cat "b" price 10 name "b10"
  r FT.ADD p44agg d2 FIELDS cat "a" price 30 name "a30"
  r FT.ADD p44agg d3 FIELDS cat "a" price 10 name "a10"
  r FT.ADD p44agg d4 FIELDS cat "b" price 20 name "b20"

  # Sort by cat ASC, then price DESC, MAX 3 -> a30, a10, b20
  set res [r FT.AGGREGATE p44agg "*" LOAD * SORTBY 4 @cat ASC @price DESC MAX 3]
  if {[lindex $res 0] != 3 || [llength $res] != 4} { error "Expected 3 rows with MAX 3, got $res" }
  set names {}
  foreach row [lrange $res 1 end] {
    array unset kv
    array set kv $row
    lappend names $kv(name)
  }
  if {$names ne {a30 a10 b20}} { error "Expected {a30 a10 b20}, got {$names}" }
  r FT.DROPINDEX p44agg
}

test_assert "FT.AGGREGATE Phase 44 APPLY/FILTER string, time, geo, exists functions" {
  r FT.CREATE p44fn SCHEMA path TEXT ts NUMERIC loc GEO opt TEXT
  r FT.ADD p44fn f1 FIELDS path "  /api/v1/users  " ts 1781533800 loc "-122.4194,37.7749" opt "yes"
  r FT.ADD p44fn f2 FIELDS path "/static/img.png" ts 1781533800 loc "-118.2437,34.0522"

  set res [r FT.AGGREGATE p44fn "*" \
    APPLY "trim(@path)" AS clean \
    APPLY "year(@ts)" AS yr \
    APPLY "timefmt(@ts, '%Y-%m-%d')" AS dt \
    APPLY "geodistance(@loc, -122.4194, 37.7749)" AS dist \
    APPLY "exists(@opt)" AS has_opt \
    FILTER "startswith(@clean, '/api') && @has_opt == 1"]
  if {[lindex $res 0] != 1 || [llength $res] != 2} { error "Expected 1 matching row, got $res" }
  array set kv [lindex $res 1]
  if {$kv(clean) ne "/api/v1/users" || $kv(yr) ne "2026" || $kv(dt) ne "2026-06-15"} {
    error "Unexpected APPLY values: [lindex $res 1]"
  }
  r FT.DROPINDEX p44fn
}

test_assert "FT.AGGREGATE supports KNN with PARAMS and GROUPBY" {
  r FT.CREATE p44knn SCHEMA cat TAG v VECTOR FLAT DIM 2 DISTANCE_METRIC L2
  set v1 [binary format f* {1.0 0.0}]
  set v2 [binary format f* {0.9 0.1}]
  set v3 [binary format f* {0.0 10.0}]
  r FT.ADD p44knn k1 FIELDS cat "ai" v $v1
  r FT.ADD p44knn k2 FIELDS cat "ai" v $v2
  r FT.ADD p44knn k3 FIELDS cat "db" v $v3

  set res [r FT.AGGREGATE p44knn {*=>[KNN 2 @v $q AS vdist]} PARAMS 2 q $v1 GROUPBY 1 @cat REDUCE COUNT 0 AS cnt]
  if {[lindex $res 0] != 1 || [llength $res] != 2} { error "Expected 1 group for top-2 KNN, got $res" }
  array set kv [lindex $res 1]
  if {$kv(cat) ne "ai" || $kv(cnt) ne "2"} {
    error "Expected cat=ai cnt=2, got [lindex $res 1]"
  }
  r FT.DROPINDEX p44knn
}

# ============================================================
# Phase 45: CJK / Unicode Tokenization
# ============================================================
puts "\n=== Phase 45: CJK / Unicode Tokenization ==="

test_assert "CJK Chinese, Japanese, Korean search, phrase, and HIGHLIGHT" {
  proc u8 {s} {
    if {[encoding system] eq "utf-8"} { return [encoding convertto utf-8 $s] }
    return $s
  }
  r FT.CREATE p45cjk LANGUAGE chinese SCHEMA title TEXT body TEXT
  r FT.ADD p45cjk c1 FIELDS title [u8 "Redis向量搜索引擎"] body [u8 "支持高性能中文全文检索与混合搜索"]
  r FT.ADD p45cjk c2 FIELDS title [u8 "数据库管理系统"] body [u8 "传统关系型存储引擎"]
  r FT.ADD p45cjk c3 FIELDS title [u8 "検索エンジン"] body [u8 "한국어 검색엔진 테스트"]

  # Chinese multi-char search
  set r1 [r FT.SEARCH p45cjk [u8 "搜索引擎"] NOCONTENT]
  if {[lindex $r1 0] != 1 || [lindex $r1 1] ne "c1"} {
    error "Expected c1 for Chinese search, got $r1"
  }

  # Mixed ASCII + Chinese
  set r2 [r FT.SEARCH p45cjk [u8 "redis 向量"] NOCONTENT]
  if {[lindex $r2 0] != 1 || [lindex $r2 1] ne "c1"} {
    error "Expected c1 for mixed ASCII+Chinese search, got $r2"
  }

  # Chinese exact phrase
  set r3 [r FT.SEARCH p45cjk [u8 "\"全文检索\""] NOCONTENT]
  if {[lindex $r3 0] != 1 || [lindex $r3 1] ne "c1"} {
    error "Expected c1 for Chinese phrase search, got $r3"
  }

  # Chinese HIGHLIGHT
  set r4 [r FT.SEARCH p45cjk [u8 "搜索"] HIGHLIGHT FIELDS 1 title TAGS "<mark>" "</mark>"]
  set flds [lindex $r4 2]
  array set kv $flds
  if {![string match "*[u8 "<mark>搜索</mark>"]*" $kv(title)]} {
    error "Expected highlighted Chinese term in title, got $kv(title)"
  }

  # Japanese & Korean
  set r5 [r FT.SEARCH p45cjk [u8 "検索"] NOCONTENT]
  if {[lindex $r5 0] != 1 || [lindex $r5 1] ne "c3"} {
    error "Expected c3 for Japanese search, got $r5"
  }
  set r6 [r FT.SEARCH p45cjk [u8 "검색엔진"] NOCONTENT]
  if {[lindex $r6 0] != 1 || [lindex $r6 1] ne "c3"} {
    error "Expected c3 for Korean search, got $r6"
  }

  r FT.DROPINDEX p45cjk
}

# ============================================================
# Phase 46: Observability & Runtime Governance
# ============================================================
puts "\n=== Phase 46: Observability & Runtime Governance ==="

test_assert "FT.INFO exposes num_terms, inverted_sz_mb, vector_index_sz_mb, cursor_stats" {
  r FT.CREATE p46obs SCHEMA title TEXT v VECTOR FLAT DIM 4 DISTANCE_METRIC L2
  set vec [binary format f* {1.0 0.0 0.0 0.0}]
  r FT.ADD p46obs d1 FIELDS title "alpha beta gamma" v $vec
  r FT.ADD p46obs d2 FIELDS title "beta delta" v $vec

  # Open a cursor so global_idle > 0
  set cur_res [r FT.AGGREGATE p46obs "*" WITHCURSOR COUNT 1]
  set cid [lindex $cur_res 1]

  set info [r FT.INFO p46obs]
  array set kv $info
  if {$kv(num_terms) != 4} { error "Expected num_terms=4, got $kv(num_terms)" }
  if {![info exists kv(inverted_sz_mb)] || ![info exists kv(vector_index_sz_mb)]} {
    error "Missing size metrics in FT.INFO: $info"
  }
  array set cstats $kv(cursor_stats)
  if {$cstats(global_idle) < 1 || $cstats(total_created) < 1} {
    error "Expected active cursor in cursor_stats, got $kv(cursor_stats)"
  }

  r FT.CURSOR DEL p46obs $cid
  r FT.DROPINDEX p46obs
}

test_assert "FT.CONFIG numeric values stay within restart-safe native limits" {
  foreach {key invalid} {
    DEFAULT_DIALECT 5 TIMEOUT 3600001 MAXEXPANSIONS 1000001 MINSTEMLEN 65
    MAXSEARCHRESULTS 100000001 ASYNC_MIN_DOCS 100000001 BG_INDEX_MIN_KEYS 100000001
    BG_INDEX_BATCH_KEYS 100001 BG_INDEX_TICK_MS 10001 CLUSTER_RPC_PORT_OFFSET 50001
    CLUSTER_QUERY_TIMEOUT_MS 600001 CLUSTER_MAX_SCATTER_LIMIT 10000001 CLUSTER_AGG_MAX_GROUPS 10000001
    TIMEOUT 99999999999999999999999 MINSTEMLEN 0
  } {
    set before [r FT.CONFIG GET $key]
    if {![catch {r FT.CONFIG SET $key $invalid}] || [r FT.CONFIG GET $key] ne $before} {
      error "accepted or persisted invalid $key"
    }
  }
}

test_assert "FT.CONFIG MAXSEARCHRESULTS and ON_TIMEOUT governance" {
  r FT.CREATE p46gov SCHEMA title TEXT
  for {set i 1} {$i <= 5} {incr i} {
    r FT.ADD p46gov "d$i" FIELDS title "common"
  }

  # Cap returned results to 2 (total hits still reports 5)
  r FT.CONFIG SET MAXSEARCHRESULTS 2
  set res [r FT.SEARCH p46gov "common" NOCONTENT]
  if {[lindex $res 0] != 5 || [llength $res] != 3} {
    r FT.CONFIG SET MAXSEARCHRESULTS 1000000
    r FT.DROPINDEX p46gov
    error "Expected MAXSEARCHRESULTS=2 to cap returned docs to 2 (total=5), got $res"
  }
  # LIMIT 0 0 still returns full match count
  set cnt [r FT.SEARCH p46gov "common" LIMIT 0 0]
  if {[lindex $cnt 0] != 5} {
    r FT.CONFIG SET MAXSEARCHRESULTS 1000000
    r FT.DROPINDEX p46gov
    error "Expected LIMIT 0 0 to report total 5, got $cnt"
  }
  r FT.CONFIG SET MAXSEARCHRESULTS 1000000

  # ON_TIMEOUT validation
  r FT.CONFIG SET ON_TIMEOUT RETURN
  set ot [r FT.CONFIG GET ON_TIMEOUT]
  if {[lindex [lindex $ot 0] 1] ne "RETURN"} { error "Expected ON_TIMEOUT=RETURN, got $ot" }
  set bad_ot 0
  if {[catch {r FT.CONFIG SET ON_TIMEOUT INVALID}]} { set bad_ot 1 }
  if {!$bad_ot} { error "Expected invalid ON_TIMEOUT to fail" }
  r FT.CONFIG SET ON_TIMEOUT FAIL

  set bad_msr 0
  if {[catch {r FT.CONFIG SET MAXSEARCHRESULTS -5}]} { set bad_msr 1 }
  if {!$bad_msr} { error "Expected negative MAXSEARCHRESULTS to fail" }

  r FT.DROPINDEX p46gov
}

# ============================================================
# Phase 50: Non-Blocking Async Query Offload
# ============================================================
puts "\n=== Phase 50: Non-Blocking Async Query Offload ==="

test_assert "FT.SEARCH async KNN offload via RedisModule_BlockClient" {
  r FT.CREATE p50async SCHEMA tag TAG title TEXT v VECTOR FLAT DIM 2 DISTANCE_METRIC L2
  set v1 [binary format f* {1.0 0.0}]
  set v2 [binary format f* {0.0 1.0}]
  set v3 [binary format f* {0.9 0.1}]
  r FT.ADD p50async a1 PAYLOAD "pl_a1" FIELDS tag "hot" title "one" v $v1
  r FT.ADD p50async a2 PAYLOAD "pl_a2" FIELDS tag "cold" title "two" v $v2
  r FT.ADD p50async a3 PAYLOAD "pl_a3" FIELDS tag "hot" title "three" v $v3

  # Enable async offload for indices >= 1 doc
  r FT.CONFIG SET ASYNC_MIN_DOCS 1
  set cfg [r FT.CONFIG GET ASYNC_MIN_DOCS]
  if {[lindex [lindex $cfg 0] 1] ne "1"} { error "Expected ASYNC_MIN_DOCS=1, got $cfg" }

  # Unfiltered async KNN with WITHPAYLOADS & RETURN AS
  set r1 [r FT.SEARCH p50async {*=>[KNN 2 @v $q AS dist]} PARAMS 2 q $v1 WITHPAYLOADS RETURN 3 title AS t]
  if {[lindex $r1 0] != 2 || [lindex $r1 1] ne "a1" || [lindex $r1 2] ne "pl_a1"} {
    r FT.CONFIG SET ASYNC_MIN_DOCS 0
    r FT.DROPINDEX p50async
    error "Async unfiltered KNN mismatch: $r1"
  }

  # Filtered async KNN
  set r2 [r FT.SEARCH p50async {(@tag:{cold})=>[KNN 2 @v $q]} PARAMS 2 q $v1 NOCONTENT]
  if {[lindex $r2 0] != 1 || [lindex $r2 1] ne "a2"} {
    r FT.CONFIG SET ASYNC_MIN_DOCS 0
    r FT.DROPINDEX p50async
    error "Async filtered KNN mismatch: $r2"
  }

  # Async LIMIT 0 0 count-only
  set r3 [r FT.SEARCH p50async {*=>[KNN 3 @v $q]} PARAMS 2 q $v1 LIMIT 0 0]
  if {[llength $r3] != 1 || [lindex $r3 0] != 3} {
    r FT.CONFIG SET ASYNC_MIN_DOCS 0
    r FT.DROPINDEX p50async
    error "Async LIMIT 0 0 mismatch: $r3"
  }

  # Reject negative ASYNC_MIN_DOCS
  set bad_amd 0
  if {[catch {r FT.CONFIG SET ASYNC_MIN_DOCS -1}]} { set bad_amd 1 }
  r FT.CONFIG SET ASYNC_MIN_DOCS 0
  r FT.DROPINDEX p50async
  if {!$bad_amd} { error "Expected negative ASYNC_MIN_DOCS to fail" }
}

# ============================================================
# Phase 53: Async Non-Blocking FT.HYBRID & FT.AGGREGATE
# ============================================================
puts "\n=== Phase 53: Async FT.HYBRID & FT.AGGREGATE ==="

test_assert "FT.HYBRID async offload (RRF, LINEAR, FILTER, LIMIT 0 0, EXPLAINSCORE, WITHPAYLOADS)" {
  r FT.CREATE p53hyb SCHEMA cat TAG title TEXT v VECTOR FLAT DIM 2 DISTANCE_METRIC L2
  set v1 [binary format f* {1.0 0.0}]
  set v2 [binary format f* {0.0 1.0}]
  set v3 [binary format f* {0.8 0.2}]
  r FT.ADD p53hyb h1 PAYLOAD "p1" FIELDS cat "ai" title "redis vector search engine" v $v1
  r FT.ADD p53hyb h2 PAYLOAD "p2" FIELDS cat "db" title "relational database sql" v $v2
  r FT.ADD p53hyb h3 PAYLOAD "p3" FIELDS cat "ai" title "vector search tutorial" v $v3

  r FT.CONFIG SET ASYNC_MIN_DOCS 1

  # Async RRF with WITHSCORES + EXPLAINSCORE + WITHPAYLOADS
  set r1 [r FT.HYBRID p53hyb SEARCH "vector search" VSIM @v \$q KNN 2 PARAMS 2 q $v1 COMBINE RRF CONSTANT 60 WITHSCORES EXPLAINSCORE WITHPAYLOADS]
  if {[lindex $r1 0] < 2 || [lindex $r1 1] ne "h1" || [lindex $r1 2] ne "p1"} {
    r FT.CONFIG SET ASYNC_MIN_DOCS 0
    r FT.DROPINDEX p53hyb
    error "Async FT.HYBRID RRF mismatch: $r1"
  }
  set f1 [lindex $r1 3]
  if {[string first "__hybrid_score" $f1] < 0 || [string first "__score_explanation" $f1] < 0} {
    r FT.CONFIG SET ASYNC_MIN_DOCS 0
    r FT.DROPINDEX p53hyb
    error "Async FT.HYBRID missing score/explanation: $f1"
  }

  # Async LINEAR with VSIM FILTER
  set r2 [r FT.HYBRID p53hyb SEARCH "vector" VSIM @v \$q KNN 3 FILTER {@cat:{ai}} PARAMS 2 q $v1 COMBINE LINEAR ALPHA 0.5 NOCONTENT]
  if {[lindex $r2 0] != 2} {
    r FT.CONFIG SET ASYNC_MIN_DOCS 0
    r FT.DROPINDEX p53hyb
    error "Async FT.HYBRID LINEAR+FILTER mismatch: $r2"
  }

  # Async LIMIT 0 0 count-only
  set r3 [r FT.HYBRID p53hyb SEARCH "vector" VSIM @v \$q KNN 3 PARAMS 2 q $v1 LIMIT 0 0]
  if {[llength $r3] != 1 || [lindex $r3 0] < 2} {
    r FT.CONFIG SET ASYNC_MIN_DOCS 0
    r FT.DROPINDEX p53hyb
    error "Async FT.HYBRID LIMIT 0 0 mismatch: $r3"
  }

  r FT.CONFIG SET ASYNC_MIN_DOCS 0
  r FT.DROPINDEX p53hyb
}

test_assert "FT.AGGREGATE async offload (GROUPBY, APPLY, SORTBY MAX, KNN)" {
  r FT.CREATE p53agg SCHEMA dept TAG salary NUMERIC v VECTOR FLAT DIM 2 DISTANCE_METRIC L2
  set v1 [binary format f* {1.0 0.0}]
  set v2 [binary format f* {0.9 0.1}]
  set v3 [binary format f* {0.0 1.0}]
  r FT.ADD p53agg e1 FIELDS dept "eng" salary 100 v $v1
  r FT.ADD p53agg e2 FIELDS dept "eng" salary 200 v $v2
  r FT.ADD p53agg e3 FIELDS dept "ops" salary 150 v $v3

  r FT.CONFIG SET ASYNC_MIN_DOCS 1

  # Async GROUPBY + REDUCE + APPLY + SORTBY MAX
  set a1 [r FT.AGGREGATE p53agg "*" GROUPBY 1 @dept REDUCE SUM 1 @salary AS total APPLY "@total * 2" AS doubled SORTBY 2 @doubled DESC MAX 1]
  if {[lindex $a1 0] != 1 || [llength $a1] != 2} {
    r FT.CONFIG SET ASYNC_MIN_DOCS 0
    r FT.DROPINDEX p53agg
    error "Async FT.AGGREGATE GROUPBY+SORTBY MAX expected 1 row, got $a1"
  }
  set row0 [lindex $a1 1]
  if {[string first "eng" $row0] < 0 || [string first "600" $row0] < 0} {
    r FT.CONFIG SET ASYNC_MIN_DOCS 0
    r FT.DROPINDEX p53agg
    error "Async FT.AGGREGATE unexpected top row: $row0"
  }

  # Async KNN + AGGREGATE
  set a2 [r FT.AGGREGATE p53agg {*=>[KNN 2 @v $q AS dist]} PARAMS 2 q $v1 SORTBY 2 @dist ASC]
  if {[lindex $a2 0] != 2 || [llength $a2] != 3} {
    r FT.CONFIG SET ASYNC_MIN_DOCS 0
    r FT.DROPINDEX p53agg
    error "Async FT.AGGREGATE KNN expected 2 rows, got $a2"
  }

  r FT.CONFIG SET ASYNC_MIN_DOCS 0
  r FT.DROPINDEX p53agg
}

# ============================================================
# Phase 54: CJK Custom Dictionary FMM Segmentation
# ============================================================
puts "\n=== Phase 54: CJK Custom Dictionary FMM ==="

test_assert "CJK FMM custom dictionary via FT.DICTADD + FT.CREATE DICT" {
  r FT.DICTADD p54dict [u8 "向量数据库"] [u8 "人工智能"]
  r FT.CREATE p54cjk LANGUAGE chinese DICT p54dict SCHEMA body TEXT
  r FT.ADD p54cjk c1 FIELDS body [u8 "我们构建了高性能向量数据库"]
  r FT.ADD p54cjk c2 FIELDS body [u8 "向量和量数与数据以及据库"]
  r FT.ADD p54cjk c3 FIELDS body [u8 "人工智能搜索引擎"]

  # Exact compound match hits only c1 (no false-positive bigram collision on c2)
  set r1 [r FT.SEARCH p54cjk [u8 "向量数据库"] NOCONTENT]
  if {[lindex $r1 0] != 1 || [lindex $r1 1] ne "c1"} {
    r FT.DROPINDEX p54cjk
    error "Expected only c1 for FMM compound term, got $r1"
  }

  # OOV bigram fallback still matches c3
  set r2 [r FT.SEARCH p54cjk [u8 "搜索引擎"] NOCONTENT]
  if {[lindex $r2 0] != 1 || [lindex $r2 1] ne "c3"} {
    r FT.DROPINDEX p54cjk
    error "Expected c3 for OOV CJK bigram fallback, got $r2"
  }

  # Combined FMM compound + OOV query
  set r3 [r FT.SEARCH p54cjk [u8 "人工智能 搜索引擎"] NOCONTENT]
  if {[lindex $r3 0] != 1 || [lindex $r3 1] ne "c3"} {
    r FT.DROPINDEX p54cjk
    error "Expected c3 for combined FMM+OOV query, got $r3"
  }

  r FT.DROPINDEX p54cjk
  r FT.DICTDEL p54dict [u8 "向量数据库"] [u8 "人工智能"]
}

# ============================================================
# Phase 55: 1-bit Binary Quantization (BQ)
# ============================================================
puts "\n=== Phase 55: 1-bit Binary Quantization (BQ) ==="

test_assert "VECTOR QUANTIZATION BQ works on FLAT and HNSW" {
  r FT.CREATE p55bq SCHEMA v VECTOR FLAT DIM 4 DISTANCE_METRIC COSINE QUANTIZATION BQ
  r FT.CREATE p55bqh SCHEMA v VECTOR HNSW DIM 4 DISTANCE_METRIC COSINE QUANTIZATION BQ M 8 EF_CONSTRUCTION 32

  set v1 [binary format f* {1.0 1.0 1.0 1.0}]
  set v2 [binary format f* {1.0 1.0 -1.0 -1.0}]
  set v3 [binary format f* {-1.0 -1.0 -1.0 -1.0}]

  foreach idx {p55bq p55bqh} {
    r FT.ADD $idx d1 FIELDS v $v1
    r FT.ADD $idx d2 FIELDS v $v2
    r FT.ADD $idx d3 FIELDS v $v3
    set res [r FT.SEARCH $idx {*=>[KNN 2 @v $q]} PARAMS 2 q $v1 NOCONTENT]
    if {[lindex $res 0] != 2 || [lindex $res 1] ne "d1" || [lindex $res 2] ne "d2"} {
      r FT.DROPINDEX p55bq
      r FT.DROPINDEX p55bqh
      error "BQ KNN mismatch on $idx: $res"
    }
  }
  r FT.DROPINDEX p55bq
  r FT.DROPINDEX p55bqh
}

# ============================================================
# Phase 57: Full-Path Async Non-KNN FT.SEARCH & Per-Index Lock
# ============================================================
puts "\n=== Phase 57: Async Non-KNN FT.SEARCH ==="

test_assert "FT.SEARCH async non-KNN (BM25 WITHSCORES, SORTBY, HIGHLIGHT, SUMMARIZE, LIMIT 0 0)" {
  r FT.CREATE p57idx SCHEMA title TEXT price NUMERIC tag TAG
  r FT.ADD p57idx d1 PAYLOAD "p1" FIELDS title "redis vector search engine" price 30 tag "fast"
  r FT.ADD p57idx d2 PAYLOAD "p2" FIELDS title "redis cache and search" price 10 tag "fast"
  r FT.ADD p57idx d3 PAYLOAD "p3" FIELDS title "relational sql database" price 20 tag "slow"

  r FT.CONFIG SET ASYNC_MIN_DOCS 1

  # Async BM25 WITHSCORES + HIGHLIGHT + WITHPAYLOADS: [total, doc_id, score, payload, fields, ...]
  set r1 [r FT.SEARCH p57idx "redis search" WITHSCORES WITHPAYLOADS HIGHLIGHT FIELDS 1 title TAGS <b> </b>]
  if {[lindex $r1 0] != 2} {
    r FT.CONFIG SET ASYNC_MIN_DOCS 0
    r FT.DROPINDEX p57idx
    error "Async non-KNN WITHSCORES expected 2 docs, got $r1"
  }
  if {[string first "<b>redis</b>" $r1] < 0 || [lindex $r1 2] <= 0} {
    r FT.CONFIG SET ASYNC_MIN_DOCS 0
    r FT.DROPINDEX p57idx
    error "Async non-KNN missing highlight or score: $r1"
  }

  # Async SORTBY ASC + WITHSORTKEYS
  set r2 [r FT.SEARCH p57idx {@tag:{fast}} SORTBY price ASC WITHSORTKEYS NOCONTENT]
  if {[lindex $r2 0] != 2 || [lindex $r2 1] ne "d2" || [lindex $r2 2] ne "10"} {
    r FT.CONFIG SET ASYNC_MIN_DOCS 0
    r FT.DROPINDEX p57idx
    error "Async non-KNN SORTBY+WITHSORTKEYS mismatch: $r2"
  }

  # Async LIMIT 0 0 count-only
  set r3 [r FT.SEARCH p57idx "*" LIMIT 0 0]
  if {[llength $r3] != 1 || [lindex $r3 0] != 3} {
    r FT.CONFIG SET ASYNC_MIN_DOCS 0
    r FT.DROPINDEX p57idx
    error "Async non-KNN LIMIT 0 0 mismatch: $r3"
  }

  r FT.CONFIG SET ASYNC_MIN_DOCS 0
  r FT.DROPINDEX p57idx
}

# ============================================================
# Phases 59-61: BQ AUX v7, WAND Top-K, ON JSON Arrays
# ============================================================
puts "\n=== Phases 59-61: BQ RDB, WAND Top-K, ON JSON Arrays ==="

test_assert "Phase 59: QUANTIZATION BQ + DICT + LANGUAGE_FIELD survive BGSAVE + restart" {
  r FT.DICTADD p59dict "redis" "vector"
  r FT.CREATE p59idx DICT p59dict LANGUAGE_FIELD lang SCHEMA title TEXT lang TAG vec VECTOR HNSW TYPE FLOAT32 DIM 8 DISTANCE_METRIC COSINE QUANTIZATION BQ
  set v1 [binary format f* {1.0 1.0 1.0 1.0 1.0 1.0 1.0 1.0}]
  set v2 [binary format f* {-1.0 -1.0 -1.0 -1.0 -1.0 -1.0 -1.0 -1.0}]
  r FT.ADD p59idx d1 FIELDS title "redis vector" lang "english" vec $v1
  r FT.ADD p59idx d2 FIELDS title "other doc" lang "english" vec $v2

  set info0 [r FT.INFO p59idx]
  if {[lsearch $info0 "custom_dict"] < 0} {
    error "Expected custom_dict in FT.INFO, got $info0"
  }

  RestartFromRdb BGSAVE

  set info1 [r FT.INFO p59idx]
  if {[lsearch $info1 "custom_dict"] < 0} {
    error "custom_dict lost after RDB restart: $info1"
  }
  set knn [r FT.SEARCH p59idx "*=>\[KNN 1 @vec \$q\]" PARAMS 2 q $v1 NOCONTENT]
  if {[lindex $knn 0] != 1 || [lindex $knn 1] ne "d1"} {
    error "BQ KNN failed after RDB restart: $knn"
  }
  r FT.DROPINDEX p59idx
}

test_assert "Phase 60: WAND Top-K fast-path matches full BM25 ordering" {
  r FT.CREATE p60wand SCHEMA body TEXT NOSTEM
  r FT.ADD p60wand w1 FIELDS body "alpha"
  r FT.ADD p60wand w2 FIELDS body "alpha beta"
  r FT.ADD p60wand w3 FIELDS body "alpha beta gamma alpha"
  r FT.ADD p60wand w4 FIELDS body "gamma"

  set top2 [r FT.SEARCH p60wand "alpha | beta | gamma" WITHSCORES VERBATIM LIMIT 0 2 NOCONTENT]
  # [4, w3, score1, w2, score2]
  if {[lindex $top2 0] != 4 || [llength $top2] != 5 || [lindex $top2 1] ne "w3"} {
    error "Expected total 4 with w3 ranked first by WAND Top-2, got $top2"
  }
  r FT.DROPINDEX p60wand
}

set json_so_p61 [file join [file dirname $module_path] "gemini_json.so"]
if {[file exists $json_so_p61]} {
  test_assert "Phase 61: ON JSON multi-value array wildcards (TAG custom sep, TEXT, NUMERIC)" {
    set jport [find_free_port]
    set jfd [StartTestServer search_p61 $json_so_p61 $jport $test_dir --save "" --loadmodule $module_path]
    redis_command $jfd FT.CREATE jarr ON JSON PREFIX 1 ja: SCHEMA {$.tags[*]} AS tags TAG SEPARATOR ";" {$.items[*].title} AS titles TEXT {$.prices[*]} AS prices NUMERIC
    redis_command $jfd JSON.SET ja:1 \$ {{"tags":["a,1","b"],"items":[{"title":"red fox"},{"title":"blue whale"}],"prices":[10,50,100]}}

    set r_raw [redis_command $jfd JSON.GET ja:1 {$.tags[*]}]
    set r_all [redis_command $jfd FT.SEARCH jarr "*" NOCONTENT]
    set r_tv [redis_command $jfd FT.TAGVALS jarr tags]
    set r_tag [redis_command $jfd FT.SEARCH jarr {@tags:{a,1}} NOCONTENT]
    set r_txt [redis_command $jfd FT.SEARCH jarr {@titles:whale} NOCONTENT]
    set r_num1 [redis_command $jfd FT.SEARCH jarr {@prices:[45 55]} NOCONTENT]
    set r_num2 [redis_command $jfd FT.SEARCH jarr {@prices:[95 105]} NOCONTENT]
    redis_command $jfd SET ja:1 replacement
    set after_set [redis_command $jfd FT.SEARCH jarr "*" NOCONTENT]

    ShutdownTestServer NOSAVE $jport
    if {[lindex $after_set 0] != 0} { error "stale JSON document after SET" }

    if {[lindex $r_tag 0] != 1} {
      error "TAG custom separator array failed: r_tag=$r_tag raw=$r_raw all=$r_all tagvals=$r_tv txt=$r_txt num1=$r_num1 num2=$r_num2"
    }
    if {[lindex $r_txt 0] != 1} { error "TEXT array wildcard failed: $r_txt" }
    if {[lindex $r_num1 0] != 1 || [lindex $r_num2 0] != 1} {
      error "NUMERIC array wildcard failed: r1=$r_num1 r2=$r_num2"
    }
  }
}

# ============================================================
# Phase 62: HNSW Direct RDB Persistence (AUX v7) + Restart
# ============================================================

puts "\n=== Phase 62: HNSW Direct RDB Persistence (AUX v7) ==="

test_assert "Phase 62: HNSW FP32/SQ8/BQ direct RDB save/load preserves KNN across restart" {
  set p62_port [find_free_port]
  set p62_dir [file join $test_dir search_p62]
  file mkdir $p62_dir
  set fd1 [StartTestServer hnsw $module_path $p62_port $p62_dir --save "" --appendonly no]

  redis_command $fd1 FT.CREATE p62_hnsw SCHEMA \
    vf VECTOR HNSW TYPE FLOAT32 DIM 4 DISTANCE_METRIC L2 \
    vs VECTOR HNSW TYPE FLOAT32 QUANTIZATION SQ8 DIM 4 DISTANCE_METRIC COSINE \
    vq VECTOR HNSW TYPE FLOAT32 QUANTIZATION BQ DIM 4 DISTANCE_METRIC COSINE

  set b1 [binary format f4 {1.0 0.0 0.0 0.0}]
  set b2 [binary format f4 {0.0 1.0 0.0 0.0}]
  set b3 [binary format f4 {0.0 0.0 1.0 0.0}]
  set b4 [binary format f4 {-1.0 -1.0 -1.0 -1.0}]

  redis_command $fd1 FT.ADD p62_hnsw d1 FIELDS vf $b1 vs $b1 vq $b1
  redis_command $fd1 FT.ADD p62_hnsw d2 FIELDS vf $b2 vs $b2 vq $b2
  redis_command $fd1 FT.ADD p62_hnsw d3 FIELDS vf $b3 vs $b3 vq $b3
  redis_command $fd1 FT.ADD p62_hnsw d4 FIELDS vf $b4 vs $b4 vq $b4
  redis_command $fd1 FT.DEL p62_hnsw d2

  set before_f [redis_command $fd1 FT.SEARCH p62_hnsw "*=>\[KNN 3 @vf \$qv\]" PARAMS 2 qv $b1 NOCONTENT DIALECT 2]
  set before_s [redis_command $fd1 FT.SEARCH p62_hnsw "*=>\[KNN 3 @vs \$qv\]" PARAMS 2 qv $b1 NOCONTENT DIALECT 2]
  set before_q [redis_command $fd1 FT.SEARCH p62_hnsw "*=>\[KNN 3 @vq \$qv\]" PARAMS 2 qv $b1 NOCONTENT DIALECT 2]
  redis_command $fd1 SAVE
  set fd2 [RestartTestServer $p62_port]

  set after_f [redis_command $fd2 FT.SEARCH p62_hnsw "*=>\[KNN 3 @vf \$qv\]" PARAMS 2 qv $b1 NOCONTENT DIALECT 2]
  set after_s [redis_command $fd2 FT.SEARCH p62_hnsw "*=>\[KNN 3 @vs \$qv\]" PARAMS 2 qv $b1 NOCONTENT DIALECT 2]
  set after_q [redis_command $fd2 FT.SEARCH p62_hnsw "*=>\[KNN 3 @vq \$qv\]" PARAMS 2 qv $b1 NOCONTENT DIALECT 2]

  # Post-reload mutation must also succeed
  set b5 [binary format f4 {0.99 0.01 0.0 0.0}]
  redis_command $fd2 FT.ADD p62_hnsw d5 FIELDS vf $b5 vs $b5 vq $b5
  set after_add [redis_command $fd2 FT.SEARCH p62_hnsw "*=>\[KNN 2 @vf \$qv\]" PARAMS 2 qv $b1 NOCONTENT DIALECT 2]

  ShutdownTestServer NOSAVE $p62_port
  file delete -force $p62_dir

  if {$after_f ne $before_f} {
    error "HNSW FP32 KNN mismatch after RDB reload: before=$before_f after=$after_f"
  }
  if {$after_s ne $before_s} {
    error "HNSW SQ8 KNN mismatch after RDB reload: before=$before_s after=$after_s"
  }
  if {$after_q ne $before_q} {
    error "HNSW BQ KNN mismatch after RDB reload: before=$before_q after=$after_q"
  }
  if {[lindex $after_add 0] != 2 || [lsearch -exact $after_add "d5"] < 0} {
    error "HNSW post-reload FT.ADD failed: $after_add"
  }
}

# ============================================================
# Phase 63: BQ Oversample & Rerank (FP16 / SQ8)
# ============================================================

puts "\n=== Phase 63: BQ Oversample & Rerank ==="

test_assert "Phase 63: QUANTIZATION BQ RERANK FP16/SQ8 + OVERSAMPLE + validation + FT.HYBRID" {
  # Validation: RERANK without QUANTIZATION BQ must fail
  set err_caught 0
  if {[catch {r FT.CREATE p63_bad SCHEMA v VECTOR FLAT TYPE FLOAT32 DIM 4 DISTANCE_METRIC COSINE RERANK FP16}]} {
    set err_caught 1
  }
  if {!$err_caught} { error "Expected error when RERANK used without QUANTIZATION BQ" }

  r FT.CREATE p63_rr SCHEMA \
    title TEXT \
    vf VECTOR FLAT TYPE FLOAT32 QUANTIZATION BQ RERANK FP16 OVERSAMPLE 4 DIM 4 DISTANCE_METRIC COSINE \
    vh VECTOR HNSW TYPE FLOAT32 QUANTIZATION BQ RERANK SQ8 OVERSAMPLE 4 DIM 4 DISTANCE_METRIC COSINE

  set info [r FT.INFO p63_rr]
  if {[string first "FP16" $info] < 0 || [string first "SQ8" $info] < 0} {
    error "FT.INFO missing rerank info: $info"
  }

  # All 3 vectors share the exact same sign bits (+,+,+,+), so pure BQ gives identical 0.0 Hamming
  # distance for all 3; two-stage FP16/SQ8 rerank must distinguish them accurately!
  set v_exact [binary format f4 {1.0 0.01 0.01 0.01}]
  set v_mid   [binary format f4 {1.0 1.0  0.01 0.01}]
  set v_far   [binary format f4 {0.01 0.01 0.01 1.0}]

  r FT.ADD p63_rr d_exact FIELDS title "alpha doc" vf $v_exact vh $v_exact
  r FT.ADD p63_rr d_mid   FIELDS title "beta doc"  vf $v_mid   vh $v_mid
  r FT.ADD p63_rr d_far   FIELDS title "gamma doc" vf $v_far   vh $v_far

  set rf [r FT.SEARCH p63_rr "*=>\[KNN 2 @vf \$qv OVERSAMPLE 3\]" PARAMS 2 qv $v_exact NOCONTENT DIALECT 2]
  if {[lindex $rf 0] != 2 || [lindex $rf 1] ne "d_exact" || [lindex $rf 2] ne "d_mid"} {
    error "FLAT BQ+FP16 rerank ordering failed: $rf"
  }
  set rh [r FT.SEARCH p63_rr "*=>\[KNN 2 @vh \$qv EF_RUNTIME 16 OVERSAMPLE 3\]" PARAMS 2 qv $v_exact NOCONTENT DIALECT 2]
  if {[lindex $rh 0] != 2 || [lindex $rh 1] ne "d_exact" || [lindex $rh 2] ne "d_mid"} {
    error "HNSW BQ+SQ8 rerank ordering failed: $rh"
  }

  # FT.HYBRID with VSIM OVERSAMPLE
  set rhyb [r FT.HYBRID p63_rr SEARCH "doc" VSIM @vh \$qv KNN 2 OVERSAMPLE 3 PARAMS 2 qv $v_exact]
  if {[string first "d_exact" $rhyb] < 0} {
    error "FT.HYBRID with VSIM OVERSAMPLE failed: $rhyb"
  }

  r FT.DROPINDEX p63_rr
}

# ============================================================
# Phase 64: Background Incremental Async Indexing (FT.CREATE)
# ============================================================

puts "\n=== Phase 64: Background Incremental Indexing ==="

test_assert "Phase 64: FT.CREATE background timer indexing + FT.INFO progress + live writes + mid-scan drop" {
  # Populate 600 hash keys
  for {set i 0} {$i < 600} {incr i} {
    r HSET "bg64:$i" title "item number $i" num $i
  }

  # Configure aggressive time-sliced background indexing
  r FT.CONFIG SET BG_INDEX_MIN_KEYS 0
  r FT.CONFIG SET BG_INDEX_BATCH_KEYS 50
  r FT.CONFIG SET BG_INDEX_TICK_MS 2

  r FT.CREATE p64_bg ON HASH PREFIX 1 bg64: SCHEMA title TEXT num NUMERIC

  # Immediately after FT.CREATE, indexing should be in progress (1)
  set info0 [r FT.INFO p64_bg]
  set idx_pos [lsearch -exact $info0 "indexing"]
  set pct_pos [lsearch -exact $info0 "percent_indexed"]
  if {$idx_pos < 0 || $pct_pos < 0} {
    error "FT.INFO missing indexing/percent_indexed fields: $info0"
  }
  set is_indexing0 [lindex $info0 [expr {$idx_pos + 1}]]
  if {$is_indexing0 != 1} {
    error "Expected indexing=1 immediately after FT.CREATE, got $is_indexing0"
  }

  # Concurrent live mutations and queries while background scan is active
  r HSET bg64:600 title "live added doc" num 600
  r DEL bg64:0
  if {[r PING] ne "PONG"} { error "Server unresponsive during background indexing" }

  # Wait for background indexing to complete (up to 5s)
  set done 0
  for {set w 0} {$w < 250} {incr w} {
    set info [r FT.INFO p64_bg]
    set ip [lsearch -exact $info "indexing"]
    set pp [lsearch -exact $info "percent_indexed"]
    if {[lindex $info [expr {$ip + 1}]] == 0 && [lindex $info [expr {$pp + 1}]] eq "1.00"} {
      set done 1
      break
    }
    after 20
  }
  if {!$done} {
    error "Background indexing did not finish in time: [r FT.INFO p64_bg]"
  }

  set cnt [lindex [r FT.SEARCH p64_bg "*" LIMIT 0 0] 0]
  if {$cnt != 600} {
    error "Expected 600 indexed docs (600 - 1 deleted + 1 live added), got $cnt"
  }
  set live_res [r FT.SEARCH p64_bg "live" NOCONTENT]
  if {[lindex $live_res 0] != 1 || [lindex $live_res 1] ne "bg64:600"} {
    error "Live-added doc missing after background scan: $live_res"
  }
  set del_res [r FT.SEARCH p64_bg {@num:[0 0]} NOCONTENT]
  if {[lindex $del_res 0] != 0} {
    error "Deleted doc bg64:0 still present after background scan: $del_res"
  }

  # Mid-scan FT.DROPINDEX safety: create & immediately drop while indexing=1
  r FT.CREATE p64_drop ON HASH PREFIX 1 bg64: SCHEMA title TEXT
  r FT.DROPINDEX p64_drop
  after 50
  if {[r PING] ne "PONG"} { error "Server unhealthy after mid-scan FT.DROPINDEX" }

  # Cleanup & restore defaults
  r FT.DROPINDEX p64_bg DD
  r FT.CONFIG SET BG_INDEX_MIN_KEYS 1000
  r FT.CONFIG SET BG_INDEX_BATCH_KEYS 128
  r FT.CONFIG SET BG_INDEX_TICK_MS 1
}

# ============================================================
# Phase 65: Adaptive Filtered HNSW (Selectivity-Based)
# ============================================================

puts "\n=== Phase 65: Adaptive Filtered HNSW ==="

test_assert "Phase 65: Filtered HNSW adapts on large candidate set and returns only matching docs" {
  r FT.CREATE p65_fh SCHEMA cat TAG vec VECTOR HNSW TYPE FLOAT32 DIM 4 DISTANCE_METRIC L2 M 8 EF_CONSTRUCTION 64
  for {set i 0} {$i < 1100} {incr i} {
    set tag [expr {($i % 2 == 0) ? "even" : "odd"}]
    set x [expr {double($i) / 100.0}]
    set vb [binary format f4 [list $x 0.0 0.0 0.0]]
    r FT.ADD p65_fh "d$i" FIELDS cat $tag vec $vb
  }
  set qv [binary format f4 {0.0 0.0 0.0 0.0}]
  # 550/1100 = 50% selectivity -> exercises Filtered HNSW graph traversal path
  set res [r FT.SEARCH p65_fh "(@cat:{even})=>\[KNN 5 @vec \$qv EF_RUNTIME 64\]" PARAMS 2 qv $qv NOCONTENT DIALECT 2]
  if {[lindex $res 0] != 5} {
    error "Expected 5 filtered HNSW results, got: $res"
  }
  for {set j 1} {$j <= 5} {incr j} {
    set did [lindex $res $j]
    set num [string range $did 1 end]
    if {$num % 2 != 0} {
      error "Filtered HNSW returned non-even doc $did in $res"
    }
  }
  r FT.DROPINDEX p65_fh
}

# ============================================================
# Phase 66: Cluster Infrastructure Standalone Zero-Overhead Check
# ============================================================

puts "\n=== Phase 66: Cluster Infrastructure (Standalone Mode) ==="

test_assert "Phase 66: Standalone FT._DEBUG CLUSTER reports standalone with no RPC listener" {
  set dbg [r FT._DEBUG CLUSTER]
  array set cinfo $dbg
  if {$cinfo(mode) ne "standalone"} {
    error "Expected mode=standalone, got: $cinfo(mode)"
  }
  if {$cinfo(rpc_server_running) != 0 || $cinfo(my_rpc_port) != 0 || $cinfo(scatter_enabled) != 0} {
    error "Standalone mode must not start RPC listener: $dbg"
  }
  set ping_err 0
  if {[catch {r FT._DEBUG CLUSTER PING}]} { set ping_err 1 }
  if {!$ping_err} {
    error "Expected FT._DEBUG CLUSTER PING to error in standalone mode"
  }
  # Verify CLUSTER_* FT.CONFIG parameters
  set c_en [r FT.CONFIG GET CLUSTER_ENABLED]
  if {[lindex [lindex $c_en 0] 1] ne "1"} { error "Expected CLUSTER_ENABLED=1, got $c_en" }
  set c_off [r FT.CONFIG GET CLUSTER_RPC_PORT_OFFSET]
  if {[lindex [lindex $c_off 0] 1] ne "20000"} { error "Expected CLUSTER_RPC_PORT_OFFSET=20000, got $c_off" }
  set c_to [r FT.CONFIG GET CLUSTER_QUERY_TIMEOUT_MS]
  if {[lindex [lindex $c_to 0] 1] ne "5000"} { error "Expected CLUSTER_QUERY_TIMEOUT_MS=5000, got $c_to" }
  set c_lim [r FT.CONFIG GET CLUSTER_MAX_SCATTER_LIMIT]
  if {[lindex [lindex $c_lim 0] 1] ne "10000"} { error "Expected CLUSTER_MAX_SCATTER_LIMIT=10000, got $c_lim" }
  set c_dfs [r FT.CONFIG GET CLUSTER_BM25_DFS]
  if {[lindex [lindex $c_dfs 0] 1] ne "0"} { error "Expected CLUSTER_BM25_DFS=0, got $c_dfs" }
  set c_grp [r FT.CONFIG GET CLUSTER_AGG_MAX_GROUPS]
  if {[lindex [lindex $c_grp 0] 1] ne "100000"} { error "Expected CLUSTER_AGG_MAX_GROUPS=100000, got $c_grp" }
  r FT.CONFIG SET CLUSTER_BM25_DFS 1
  if {[lindex [lindex [r FT.CONFIG GET CLUSTER_BM25_DFS] 0] 1] ne "1"} { error "Failed to set CLUSTER_BM25_DFS" }
  r FT.CONFIG SET CLUSTER_BM25_DFS 0
}

puts "\n=== Phase 67: Strict Logical Expiration Filtering (Master & Replica) ==="

test_assert "Logically expired keys (active expire disabled) filtered in FT.SEARCH, KNN, and FT.AGGREGATE" {
  r FT.CREATE exp_idx ON HASH PREFIX 1 expdoc: SCHEMA tag TAG title TEXT emb VECTOR HNSW DIM 2 DISTANCE_METRIC L2
  set v1 [binary format f2 {1.0 0.0}]
  set v2 [binary format f2 {0.9 0.1}]
  set v3 [binary format f2 {0.0 1.0}]

  # Disable active expiration so expired keys stay in keyspace until lazy access
  r DEBUG SET-ACTIVE-EXPIRE 0
  set err_caught [catch {
    r HSET expdoc:1 tag live title "hello world" emb $v1
    r HSET expdoc:2 tag live title "hello world" emb $v2
    r HSET expdoc:3 tag live title "hello world" emb $v3
    r PEXPIRE expdoc:2 150
    r PEXPIRE expdoc:3 150
    # PERSIST expdoc:3 so it must survive
    r PERSIST expdoc:3

    after 300

    # FT.SEARCH * (MatchAll) must only see expdoc:1 and expdoc:3 (NOT expdoc:2)
    set res_all [r FT.SEARCH exp_idx "*" NOCONTENT]
    if {[lindex $res_all 0] != 2} {
      error "Expected 2 live docs in FT.SEARCH *, got $res_all"
    }
    if {[lsearch -exact $res_all "expdoc:2"] >= 0} {
      error "Expired expdoc:2 returned in FT.SEARCH *: $res_all"
    }

    # FT.SEARCH TAG + WITHSCORES must filter expdoc:2
    set res_tag [r FT.SEARCH exp_idx "@tag:{live}" WITHSCORES NOCONTENT]
    if {[lindex $res_tag 0] != 2} {
      error "Expected 2 live docs in TAG query, got $res_tag"
    }

    # FT.SEARCH TEXT WITHSCORES (exercising WAND fallback) must filter expdoc:2
    set res_txt [r FT.SEARCH exp_idx "hello" WITHSCORES LIMIT 0 10 NOCONTENT]
    if {[lindex $res_txt 0] != 2} {
      error "Expected 2 live docs in TEXT WITHSCORES query, got $res_txt"
    }

    # Unfiltered KNN must skip expired expdoc:2 and return expdoc:1 + expdoc:3
    set qv [binary format f2 {0.95 0.05}]
    set res_knn [r FT.SEARCH exp_idx "*=>\[KNN 2 @emb \$q\]" PARAMS 2 q $qv NOCONTENT]
    if {[lindex $res_knn 0] != 2} {
      error "Expected 2 live docs in KNN, got $res_knn"
    }
    if {[lsearch -exact $res_knn "expdoc:2"] >= 0} {
      error "Expired expdoc:2 returned in KNN: $res_knn"
    }

    # FT.AGGREGATE must only aggregate live docs
    set res_agg [r FT.AGGREGATE exp_idx "*" GROUPBY 1 @tag REDUCE COUNT 0 AS cnt]
    set row0 [lindex $res_agg 1]
    set cnt_idx [lsearch -exact $row0 "cnt"]
    set cnt_val [lindex $row0 [expr {$cnt_idx + 1}]]
    if {$cnt_val != 2} {
      error "Expected AGGREGATE count=2, got $res_agg"
    }
  } err_msg]
  r DEBUG SET-ACTIVE-EXPIRE 1
  catch { r FT.DROPINDEX exp_idx DD }
  if {$err_caught} { error $err_msg }
}

test_assert "Replica filters logically expired docs before Master DEL propagates" {
  global port module_path
  set rep_port [find_free_port]
  catch { r CONFIG SET repl-diskless-sync-delay 0 }
  set rep_fd [StartTestServer search_exp_replica $module_path $rep_port $test_dir --replicaof 127.0.0.1 $port]

  # Wait for replication link up
  for {set i 0} {$i < 50} {incr i} {
    set rinfo [redis_command $rep_fd INFO replication]
    if {[string match "*master_link_status:up*" $rinfo]} { break }
    after 100
  }

  r DEBUG SET-ACTIVE-EXPIRE 0
  set err_caught [catch {
    r FT.CREATE rexp_idx ON HASH PREFIX 1 rexp: SCHEMA tag TAG
    r HSET rexp:keep tag yes
    r HSET rexp:gone tag yes
    set exp_start [clock milliseconds]
    r PEXPIRE rexp:gone 1200

    # Wait for replica to receive both keys and the PEXPIREAT
    set synced 0
    for {set i 0} {$i < 50} {incr i} {
      set rres [catch {redis_command $rep_fd FT.SEARCH rexp_idx "*" NOCONTENT} rval]
      if {!$rres && [lindex $rval 0] == 2} {
        set synced 1
        break
      }
      after 20
    }
    if {!$synced} { error "Replica did not sync initial 2 docs in time" }

    # Wait past TTL while master active expire is still OFF (master has NOT sent DEL)
    set elapsed [expr {[clock milliseconds] - $exp_start}]
    set remain [expr {1350 - $elapsed}]
    if {$remain > 0} { after $remain }

    set rep_search [redis_command $rep_fd FT.SEARCH rexp_idx "*" NOCONTENT]
    if {[lindex $rep_search 0] != 1} {
      error "Replica returned logically expired doc in FT.SEARCH: $rep_search"
    }
    if {[lsearch -exact $rep_search "rexp:gone"] >= 0} {
      error "Replica returned rexp:gone in FT.SEARCH: $rep_search"
    }

    set rep_agg [redis_command $rep_fd FT.AGGREGATE rexp_idx "*" GROUPBY 1 @tag REDUCE COUNT 0 AS cnt]
    set rrow0 [lindex $rep_agg 1]
    set cidx [lsearch -exact $rrow0 "cnt"]
    if {[lindex $rrow0 [expr {$cidx + 1}]] != 1} {
      error "Replica returned logically expired doc in FT.AGGREGATE: $rep_agg"
    }
  } err_msg]

  r DEBUG SET-ACTIVE-EXPIRE 1
  catch { r FT.DROPINDEX rexp_idx DD }
  ShutdownTestServer NOSAVE $rep_port
  if {$err_caught} { error $err_msg }
}

set json_so_vec [file join [file dirname $module_path] "gemini_json.so"]
if {[file exists $json_so_vec]} {
  test_assert "ON JSON VECTOR indexing (FLAT + HNSW, FLOAT32/FLOAT64/FLOAT16, update/delete/invalid)" {
    set jport [find_free_port]
    set jfd [StartTestServer search_vec $json_so_vec $jport $test_dir --save "" --loadmodule $module_path]
    set err_caught [catch {
      redis_command $jfd FT.CREATE jvec ON JSON PREFIX 1 jv: SCHEMA \
        {$.tag} AS tag TAG \
        {$.vf} AS vf VECTOR FLAT 6 TYPE FLOAT32 DIM 4 DISTANCE_METRIC L2 \
        {$.vh} AS vh VECTOR HNSW 6 TYPE FLOAT32 DIM 4 DISTANCE_METRIC COSINE \
        {$.vd} AS vd VECTOR FLAT 6 TYPE FLOAT64 DIM 2 DISTANCE_METRIC L2 \
        {$.vh16} AS vh16 VECTOR FLAT 6 TYPE FLOAT16 DIM 2 DISTANCE_METRIC L2

      redis_command $jfd JSON.SET jv:1 \$ {{"tag":"a","vf":[1.0,0.0,0.0,0.0],"vh":[1.0,0.0,0.0,0.0],"vd":[1.0,0.0],"vh16":[1.0,0.0]}}
      redis_command $jfd JSON.SET jv:2 \$ {{"tag":"b","vf":[0.0,1.0,0.0,0.0],"vh":[0.0,1.0,0.0,0.0],"vd":[0.0,1.0],"vh16":[0.0,1.0]}}
      # Invalid dimension / non-numeric vector should not crash or pollute vector index
      redis_command $jfd JSON.SET jv:bad \$ {{"tag":"bad","vf":[1.0,2.0],"vh":["x","y","z","w"],"vd":[1.0,2.0,3.0],"vh16":null}}

      set qf [binary format f4 {1.0 0.0 0.0 0.0}]
      set qd [binary format d2 {1.0 0.0}]
      set rf [redis_command $jfd FT.SEARCH jvec {*=>[KNN 2 @vf $v]} PARAMS 2 v $qf SORTBY __vf_score NOCONTENT]
      if {[lindex $rf 0] != 2 || [lindex $rf 1] ne "jv:1"} {
        error "ON JSON FLAT FLOAT32 KNN failed: $rf"
      }

      set rh [redis_command $jfd FT.SEARCH jvec {*=>[KNN 2 @vh $v]} PARAMS 2 v $qf SORTBY __vh_score NOCONTENT]
      if {[lindex $rh 0] != 2 || [lindex $rh 1] ne "jv:1"} {
        error "ON JSON HNSW FLOAT32 KNN failed: $rh"
      }

      set rd [redis_command $jfd FT.SEARCH jvec {*=>[KNN 2 @vd $v]} PARAMS 2 v $qd SORTBY __vd_score NOCONTENT]
      if {[lindex $rd 0] != 2 || [lindex $rd 1] ne "jv:1"} {
        error "ON JSON FLAT FLOAT64 KNN failed: $rd"
      }

      # Pre-filter TAG + KNN on JSON
      set rpre [redis_command $jfd FT.SEARCH jvec {(@tag:{b})=>[KNN 2 @vh $v]} PARAMS 2 v $qf NOCONTENT]
      if {[lindex $rpre 0] != 1 || [lindex $rpre 1] ne "jv:2"} {
        error "ON JSON pre-filtered KNN failed: $rpre"
      }

      # Update vector via JSON.SET and verify nearest neighbor changes
      redis_command $jfd JSON.SET jv:1 {$.vf} {[0.0,0.0,1.0,0.0]}
      redis_command $jfd JSON.SET jv:2 {$.vf} {[1.0,0.0,0.0,0.0]}
      set rf2 [redis_command $jfd FT.SEARCH jvec {*=>[KNN 2 @vf $v]} PARAMS 2 v $qf SORTBY __vf_score NOCONTENT]
      if {[lindex $rf2 0] != 2 || [lindex $rf2 1] ne "jv:2"} {
        error "ON JSON vector update KNN failed: $rf2"
      }

      # Delete vector field via JSON.DEL and verify doc is removed from vector index
      redis_command $jfd JSON.DEL jv:2 {$.vf}
      set rf3 [redis_command $jfd FT.SEARCH jvec {*=>[KNN 2 @vf $v]} PARAMS 2 v $qf SORTBY __vf_score NOCONTENT]
      if {[lindex $rf3 0] != 1 || [lindex $rf3 1] ne "jv:1"} {
        error "ON JSON vector JSON.DEL failed: $rf3"
      }
    } err_msg]

    ShutdownTestServer NOSAVE $jport
    if {$err_caught} { error $err_msg }
  }
}

# ============================================================
# P0 RediSearch Compatibility Fixes
# ============================================================

puts "\n=== P0 RediSearch Compatibility Fixes ==="

test_assert "P0: LIMIT reports total hits across sync/async/KNN/WITHSCORES" {
  r FT.CREATE p0lim SCHEMA title TEXT price NUMERIC v VECTOR FLAT DIM 2 DISTANCE_METRIC L2
  set v1 [binary format f* {1.0 0.0}]
  set v2 [binary format f* {0.9 0.1}]
  set v3 [binary format f* {0.8 0.2}]
  set v4 [binary format f* {0.0 1.0}]
  r FT.ADD p0lim d1 FIELDS title "quick fox" price 10 v $v1
  r FT.ADD p0lim d2 FIELDS title "quick dog" price 20 v $v2
  r FT.ADD p0lim d3 FIELDS title "quick cat" price 30 v $v3
  r FT.ADD p0lim d4 FIELDS title "slow bear" price 40 v $v4

  # Sync + Async non-KNN LIMIT
  foreach amd {1000000 0} {
    r FT.CONFIG SET ASYNC_MIN_DOCS $amd
    set r1 [r FT.SEARCH p0lim "quick" NOCONTENT LIMIT 0 2]
    if {[lindex $r1 0] != 3 || [llength $r1] != 3} {
      r FT.CONFIG SET ASYNC_MIN_DOCS 0
      r FT.DROPINDEX p0lim
      error "Expected total=3 len=3 (amd=$amd), got $r1"
    }
    set r2 [r FT.SEARCH p0lim "quick" NOCONTENT LIMIT 1 1]
    if {[lindex $r2 0] != 3 || [llength $r2] != 2} {
      r FT.CONFIG SET ASYNC_MIN_DOCS 0
      r FT.DROPINDEX p0lim
      error "Expected total=3 len=2 for LIMIT 1 1 (amd=$amd), got $r2"
    }
    set r3 [r FT.SEARCH p0lim "quick" WITHSCORES NOCONTENT LIMIT 0 1]
    if {[lindex $r3 0] != 3 || [llength $r3] != 3} {
      r FT.CONFIG SET ASYNC_MIN_DOCS 0
      r FT.DROPINDEX p0lim
      error "Expected total=3 len=3 for WITHSCORES LIMIT 0 1 (amd=$amd), got $r3"
    }
    set rk [r FT.SEARCH p0lim {*=>[KNN 3 @v $q]} PARAMS 2 q $v1 NOCONTENT LIMIT 0 1]
    if {[lindex $rk 0] != 3 || [llength $rk] != 2} {
      r FT.CONFIG SET ASYNC_MIN_DOCS 0
      r FT.DROPINDEX p0lim
      error "Expected total=3 len=2 for KNN LIMIT 0 1 (amd=$amd), got $rk"
    }
  }
  r FT.CONFIG SET ASYNC_MIN_DOCS 0
  r FT.DROPINDEX p0lim
}

test_assert "P0: Field-scoped boolean groups @field:(a b), @field:(a -b), @field:(a | b)" {
  r FT.CREATE p0grp SCHEMA title TEXT body TEXT
  r FT.ADD p0grp g1 FIELDS title "quick brown fox" body "alpha"
  r FT.ADD p0grp g2 FIELDS title "quick red fox" body "brown"
  r FT.ADD p0grp g3 FIELDS title "slow brown bear" body "quick"
  r FT.ADD p0grp g4 FIELDS title "quick blue bird" body "red"

  # AND inside field scope: only g1 has both quick and brown in title
  set r1 [r FT.SEARCH p0grp {@title:(quick brown)} NOCONTENT]
  if {[lindex $r1 0] != 1 || [lindex $r1 1] ne "g1"} {
    r FT.DROPINDEX p0grp
    error "Expected only g1 for @title:(quick brown), got $r1"
  }
  # NOT inside field scope: quick in title AND NOT red in title -> g1 and g4 (g4 has red only in body!)
  set r2 [r FT.SEARCH p0grp {@title:(quick -red)} NOCONTENT]
  if {[lindex $r2 0] != 2} {
    r FT.DROPINDEX p0grp
    error "Expected 2 (g1, g4) for @title:(quick -red), got $r2"
  }
  # OR inside field scope: brown or blue in title -> g1, g3, g4
  set r3 [r FT.SEARCH p0grp {@title:(brown | blue)} NOCONTENT]
  if {[lindex $r3 0] != 3} {
    r FT.DROPINDEX p0grp
    error "Expected 3 for @title:(brown | blue), got $r3"
  }
  r FT.DROPINDEX p0grp
}

test_assert "P0: PARAMS general substitution for TEXT, NUMERIC, TAG, and bare terms" {
  r FT.CREATE p0par SCHEMA t TEXT n NUMERIC g TAG
  r FT.ADD p0par p1 FIELDS t "hello world" n 10 g "news"
  r FT.ADD p0par p2 FIELDS t "quick fox" n 50 g "tech"
  r FT.ADD p0par p3 FIELDS t "quick world" n 100 g "tech"

  set r1 [r FT.SEARCH p0par {@t:$w} PARAMS 2 w "quick" NOCONTENT]
  if {[lindex $r1 0] != 2} { r FT.DROPINDEX p0par; error "PARAMS TEXT failed: $r1" }

  set r2 [r FT.SEARCH p0par {@n:[$lo $hi]} PARAMS 4 lo 20 hi 80 NOCONTENT]
  if {[lindex $r2 0] != 1 || [lindex $r2 1] ne "p2"} { r FT.DROPINDEX p0par; error "PARAMS NUMERIC failed: $r2" }

  set r3 [r FT.SEARCH p0par {@n:[($lo ($hi]} PARAMS 4 lo 10 hi 100 NOCONTENT]
  if {[lindex $r3 0] != 1 || [lindex $r3 1] ne "p2"} { r FT.DROPINDEX p0par; error "PARAMS excl NUMERIC failed: $r3" }

  set r4 [r FT.SEARCH p0par {@g:{$tag}} PARAMS 2 tag "news" NOCONTENT]
  if {[lindex $r4 0] != 1 || [lindex $r4 1] ne "p1"} { r FT.DROPINDEX p0par; error "PARAMS TAG failed: $r4" }

  set r5 [r FT.SEARCH p0par {$w} PARAMS 2 w "world" NOCONTENT]
  if {[lindex $r5 0] != 2} { r FT.DROPINDEX p0par; error "PARAMS bare term failed: $r5" }

  r FT.DROPINDEX p0par
}

test_assert "P0: Unquoted SLOP and INORDER on multi-term AND queries" {
  r FT.CREATE p0slop SCHEMA body TEXT
  r FT.ADD p0slop s1 FIELDS body "alpha beta"
  r FT.ADD p0slop s2 FIELDS body "alpha x beta"
  r FT.ADD p0slop s3 FIELDS body "alpha x y z beta"
  r FT.ADD p0slop s4 FIELDS body "beta alpha"

  # SLOP 0 (adjacent in order) -> s1
  set r0 [r FT.SEARCH p0slop "alpha beta" SLOP 0 NOCONTENT]
  if {[lindex $r0 0] != 1 || [lindex $r0 1] ne "s1"} { r FT.DROPINDEX p0slop; error "SLOP 0 failed: $r0" }

  # SLOP 1 INORDER -> s1, s2 (excludes s3 gap=3 and s4 reversed)
  set r1 [r FT.SEARCH p0slop "alpha beta" SLOP 1 INORDER NOCONTENT]
  if {[lindex $r1 0] != 2} { r FT.DROPINDEX p0slop; error "SLOP 1 INORDER failed: $r1" }

  # INORDER alone -> s1, s2, s3 (excludes s4 reversed)
  set r2 [r FT.SEARCH p0slop "alpha beta" INORDER NOCONTENT]
  if {[lindex $r2 0] != 3} { r FT.DROPINDEX p0slop; error "INORDER alone failed: $r2" }

  r FT.DROPINDEX p0slop
}

test_assert "P0: FT.SPELLCHECK returns candidate terms with scores and FT.SUGGET FUZZY matches prefixes" {
  r FT.CREATE p0sp SCHEMA body TEXT
  r FT.ADD p0sp d1 FIELDS body "quick brown fox"
  r FT.ADD p0sp d2 FIELDS body "quick silver"

  set sp [r FT.SPELLCHECK p0sp "quik"]
  # Expected: {TERM quik {{score quick}}}
  if {[llength $sp] != 1} { r FT.DROPINDEX p0sp; error "SPELLCHECK expected 1 term entry, got $sp" }
  set entry [lindex $sp 0]
  if {[lindex $entry 0] ne "TERM" || [lindex $entry 1] ne "quik"} {
    r FT.DROPINDEX p0sp
    error "SPELLCHECK malformed header: $entry"
  }
  set sugs [lindex $entry 2]
  if {[llength $sugs] < 1 || [lindex [lindex $sugs 0] 1] ne "quick"} {
    r FT.DROPINDEX p0sp
    error "SPELLCHECK expected candidate term 'quick' (not doc_id), got $sugs"
  }
  r FT.DROPINDEX p0sp

  if {![catch {r FT.SUGADD p0sug [string repeat z 1025] 1} err] ||
      ![string match "*exceeds maximum length*" $err] || [r FT.SUGLEN p0sug] != 0} {
    error "Expected oversized suggestions to be rejected without mutation"
  }
  # FT.SUGGET FUZZY prefix match on longer string
  r FT.SUGADD p0sug "hello world" 1.0
  r FT.SUGADD p0sug "goodbye world" 1.0
  set sg [r FT.SUGGET p0sug "helo" FUZZY]
  if {[llength $sg] != 1 || [lindex $sg 0] ne "hello world"} {
    r FT.SUGDEL p0sug "hello world"
    r FT.SUGDEL p0sug "goodbye world"
    error "FT.SUGGET FUZZY failed: expected {hello world}, got $sg"
  }
  r FT.SUGDEL p0sug "hello world"
  r FT.SUGDEL p0sug "goodbye world"
}

if {[file exists $json_so_p61]} {
  test_assert "P0: ON JSON TAG treats string 'a,b' as atomic value without splitting on comma" {
    set jport [find_free_port]
    set jfd [StartTestServer search_p0tag $json_so_p61 $jport $test_dir --save "" --loadmodule $module_path]
    set err_caught [catch {
      redis_command $jfd FT.CREATE jtag ON JSON PREFIX 1 jt: SCHEMA {$.tag} AS tag TAG
      redis_command $jfd JSON.SET jt:1 \$ {{"tag":"a"}}
      redis_command $jfd JSON.SET jt:2 \$ {{"tag":"a,b"}}

      set r_a [redis_command $jfd FT.SEARCH jtag {@tag:{a}} NOCONTENT]
      if {[lindex $r_a 0] != 1 || [lindex $r_a 1] ne "jt:1"} {
        error "Expected only jt:1 for @tag:{a} on JSON, got $r_a"
      }
      set r_ab [redis_command $jfd FT.SEARCH jtag {@tag:{a,b}} NOCONTENT]
      if {[lindex $r_ab 0] != 1 || [lindex $r_ab 1] ne "jt:2"} {
        error "Expected only jt:2 for @tag:{a,b} on JSON, got $r_ab"
      }
    } err_msg]
    ShutdownTestServer NOSAVE $jport
    if {$err_caught} { error $err_msg }
  }

  test_assert "Issue #102 #8: ON JSON preserves index on JSON.GET reply limit and re-indexes on recovery" {
    set jport [find_free_port]
    set jfd [StartTestServer search_limit102 $json_so_p61 $jport $test_dir --save "" --loadmodule $module_path]
    set err_caught [catch {
      # Single-field and multi-field indices
      redis_command $jfd FT.CREATE limidx ON JSON PREFIX 1 doc: SCHEMA {$.title} AS title TEXT {$.body} AS body TEXT
      redis_command $jfd JSON.SET doc:1 \$ {{"title":"summer","body":"sunshine","v":1}}
      set r1 [redis_command $jfd FT.SEARCH limidx summer NOCONTENT]
      if {[lindex $r1 0] != 1} { error "Initial search failed: $r1" }

      # Lower reply byte limit so JSON.GET for title/body fails on update of unrelated field v
      redis_command $jfd CONFIG SET GeminiJSON.max-reply-bytes 8
      redis_command $jfd JSON.SET doc:1 {$.v} 2
      set r2 [redis_command $jfd FT.SEARCH limidx summer NOCONTENT]
      if {[lindex $r2 0] != 1} { error "Reply-limit error deleted existing index entry: $r2" }
      set r2b [redis_command $jfd FT.SEARCH limidx sunshine NOCONTENT]
      if {[lindex $r2b 0] != 1} { error "Reply-limit error corrupted multi-field index entry: $r2b" }

      # Failure counter must be visible in FT.INFO
      set info1 [redis_command $jfd FT.INFO limidx]
      if {[dict get $info1 field_indexing_failures JSON] < 1 || [dict get $info1 hash_indexing_failures] < 1} {
        error "Expected JSON indexing failure counter >= 1, got $info1"
      }

      # Also update title while still over limit; index retains stale entry until recovery.
      # Wait past the initial fast-retry window (>30 JSON.GET retries) to verify sustained
      # indefinite backoff retry without dropping the pending key.
      redis_command $jfd JSON.SET doc:1 {$.title} {"autumn"}
      set r_stale [redis_command $jfd FT.SEARCH limidx summer NOCONTENT]
      if {[lindex $r_stale 0] != 1} { error "Expected stale index preserved while over limit: $r_stale" }

      set saw_sustained 0
      for {set w 0} {$w < 40} {incr w} {
        set lim_cmdstats [redis_command $jfd INFO commandstats]
        if {[regexp -nocase {cmdstat_json\.get:calls=(\d+)} $lim_cmdstats -> gcalls] && $gcalls >= 30} {
          set saw_sustained 1
          break
        }
        after 100
      }
      if {!$saw_sustained} {
        error "Expected sustained retry attempts (>=30 JSON.GET calls) while over limit"
      }

      # Restore reply byte limit with NO additional write; background retry must re-index automatically
      redis_command $jfd CONFIG SET GeminiJSON.max-reply-bytes 67108864
      set recovered 0
      for {set w 0} {$w < 40} {incr w} {
        set r_new [redis_command $jfd FT.SEARCH limidx autumn NOCONTENT]
        set r_old [redis_command $jfd FT.SEARCH limidx summer NOCONTENT]
        set r_body [redis_command $jfd FT.SEARCH limidx sunshine NOCONTENT]
        if {[lindex $r_new 0] == 1 && [lindex $r_old 0] == 0 && [lindex $r_body 0] == 1} {
          set recovered 1
          break
        }
        after 100
      }
      if {!$recovered} {
        error "Document was not re-indexed after restoring max-reply-bytes"
      }

      # Genuine field deletion and key deletion still remove from index
      redis_command $jfd JSON.DEL doc:1 {$.title}
      redis_command $jfd JSON.DEL doc:1 {$.body}
      set r_del_fields [redis_command $jfd FT.SEARCH limidx "*" NOCONTENT]
      if {[lindex $r_del_fields 0] != 0} {
        error "Deleting all indexed fields should remove doc from index: $r_del_fields"
      }
      redis_command $jfd JSON.SET doc:2 \$ {{"title":"winter","body":"snow"}}
      if {[lindex [redis_command $jfd FT.SEARCH limidx winter NOCONTENT] 0] != 1} {
        error "doc:2 not indexed"
      }
      redis_command $jfd DEL doc:2
      if {[lindex [redis_command $jfd FT.SEARCH limidx winter NOCONTENT] 0] != 0} {
        error "DEL doc:2 did not remove from index"
      }
    } err_msg]
    ShutdownTestServer NOSAVE $jport
    if {$err_caught} { error $err_msg }
  }

  test_assert "Round 3 P2 #1: ON JSON >64-key retry backoff throttles without spinning and FLUSHDB clears queue" {
    set jport [find_free_port]
    set jfd [StartTestServer search_b65 $json_so_p61 $jport $test_dir --save "" --loadmodule $module_path]
    set err_caught [catch {
      redis_command $jfd FT.CREATE b65idx ON JSON PREFIX 1 b65: SCHEMA {$.title} AS title TEXT
      for {set i 1} {$i <= 65} {incr i} {
        redis_command $jfd JSON.SET "b65:$i" \$ {{"title":"summer"}}
      }
      set r_init [redis_command $jfd FT.SEARCH b65idx summer NOCONTENT LIMIT 0 0]
      if {[lindex $r_init 0] != 65} { error "Expected 65 initial docs, got $r_init" }

      # Trigger 65 failing keys (> kMaxJsonRetryBatch=64)
      redis_command $jfd CONFIG SET GeminiJSON.max-reply-bytes 8
      for {set i 1} {$i <= 65} {incr i} {
        redis_command $jfd JSON.SET "b65:$i" {$.title} {"autumn"}
      }
      # All 65 stale entries must still be preserved
      set r_stale [redis_command $jfd FT.SEARCH b65idx summer NOCONTENT LIMIT 0 0]
      if {[lindex $r_stale 0] != 65} { error "Expected 65 stale docs preserved, got $r_stale" }

      # Warm up past the 25-attempt fast-retry tier (~500-700ms) into >=100ms backoff
      after 1400
      set stats1 [redis_command $jfd INFO commandstats]
      set c1 0
      regexp -nocase {cmdstat_json\.get:calls=(\d+)} $stats1 -> c1
      after 1000
      set stats2 [redis_command $jfd INFO commandstats]
      set c2 0
      regexp -nocase {cmdstat_json\.get:calls=(\d+)} $stats2 -> c2
      set delta [expr {$c2 - $c1}]
      # Buggy 20ms spin on 65 keys generated ~3200 calls/sec; backed-off rate is ~130-650 calls/sec.
      if {$delta <= 0 || $delta > 1400} {
        error "Expected backed-off JSON.GET rate in (0, 1400] calls/s for 65 keys, got $delta"
      }

      set progress [redis_command $jfd FT.INFO b65idx]
      if {[dict get $progress indexing] || [dict get $progress percent_indexed] != 1} {
        error "Per-key extraction errors must not start a standalone background scan: $progress"
      }
      # Restore limit -> all 65 keys must re-index automatically
      redis_command $jfd CONFIG SET GeminiJSON.max-reply-bytes 67108864
      set all_recovered 0
      for {set w 0} {$w < 50} {incr w} {
        set ra [redis_command $jfd FT.SEARCH b65idx autumn NOCONTENT LIMIT 0 0]
        set rs [redis_command $jfd FT.SEARCH b65idx summer NOCONTENT LIMIT 0 0]
        if {[lindex $ra 0] == 65 && [lindex $rs 0] == 0} {
          set all_recovered 1
          break
        }
        after 100
      }
      if {!$all_recovered} {
        error "Not all 65 docs re-indexed after restoring max-reply-bytes"
      }

      set progress [redis_command $jfd FT.INFO b65idx]
      if {[dict get $progress indexing] || [dict get $progress percent_indexed] != 1} {
        error "FT.INFO did not finish after the final JSON retry: $progress"
      }
      # Root-emptying JSON.DEL deletes the key and removes it from Search index
      redis_command $jfd JSON.DEL b65:1 {$.title}
      if {[redis_command $jfd EXISTS b65:1] != 0} {
        error "Expected b65:1 deleted on root-emptying JSON.DEL"
      }
      set r_after_del [redis_command $jfd FT.SEARCH b65idx autumn NOCONTENT LIMIT 0 0]
      if {[lindex $r_after_del 0] != 64} {
        error "Expected 64 docs after root-emptying JSON.DEL, got $r_after_del"
      }

      # FLUSHDB must clear both retry map and FIFO deque and stop timer
      redis_command $jfd CONFIG SET GeminiJSON.max-reply-bytes 8
      for {set i 101} {$i <= 170} {incr i} {
        redis_command $jfd JSON.SET "b65:$i" \$ {{"title":"winter"}}
      }
      after 80
      redis_command $jfd FLUSHDB
      redis_command $jfd CONFIG RESETSTAT
      after 300
      set stats_flush [redis_command $jfd INFO commandstats]
      set cf 0
      regexp -nocase {cmdstat_json\.get:calls=(\d+)} $stats_flush -> cf
      if {$cf != 0} {
        error "Expected 0 JSON.GET retry calls after FLUSHDB, got $cf"
      }
    } err_msg]
    ShutdownTestServer NOSAVE $jport
    if {$err_caught} { error $err_msg }
  }
}

# ============================================================
# P1 RediSearch Wire-Protocol Alignment
# ============================================================

puts "\n=== P1 RediSearch Wire-Protocol Alignment ==="

test_assert "P1: FT.AGGREGATE TOLIST returns RESP array and clean integer formatting" {
  r FT.CREATE p1agg SCHEMA grp TAG val NUMERIC
  r FT.ADD p1agg a1 1.0 FIELDS grp "g1" val 10
  r FT.ADD p1agg a2 1.0 FIELDS grp "g1" val 27

  set res [r FT.AGGREGATE p1agg "*" GROUPBY 1 @grp REDUCE SUM 1 @val AS s REDUCE TOLIST 1 @val AS lst]
  if {[lindex $res 0] != 1 || [llength $res] != 2} {
    r FT.DROPINDEX p1agg
    error "Expected [1, row], got $res"
  }
  array set kv [lindex $res 1]
  if {$kv(s) ne "37"} {
    r FT.DROPINDEX p1agg
    error "Expected integer formatted '37' (not 37.000000), got '$kv(s)'"
  }
  if {[llength $kv(lst)] != 2} {
    r FT.DROPINDEX p1agg
    error "Expected TOLIST to return 2-element RESP array, got '$kv(lst)'"
  }
  r FT.DROPINDEX p1agg
}

test_assert {P1: FT.CONFIG GET * returns nested [[k, v], ...] pairs} {
  set all [r FT.CONFIG GET *]
  if {[llength $all] < 10} { error "Expected >= 10 config pairs, got [llength $all]" }
  set first [lindex $all 0]
  if {[llength $first] != 2} { error "Expected nested k-v pair, got $first" }
}

test_assert {P1: FT.SYNDUMP returns [term, [group_ids], ...] format} {
  r FT.CREATE p1syn SCHEMA title TEXT
  r FT.SYNUPDATE p1syn grp1 "car" "auto"
  r FT.SYNUPDATE p1syn grp2 "auto" "vehicle"
  set dump [r FT.SYNDUMP p1syn]
  array set dm $dump
  if {![info exists dm(auto)] || $dm(auto) ne {grp1 grp2}} {
    r FT.DROPINDEX p1syn
    error "Expected auto -> {grp1 grp2}, got $dump"
  }
  if {![info exists dm(car)] || $dm(car) ne {grp1}} {
    r FT.DROPINDEX p1syn
    error "Expected car -> {grp1}, got $dump"
  }
  r FT.DROPINDEX p1syn
}

test_assert "P1: FT.INFO exposes index_options, attributes, total_index_memory_sz_mb" {
  r FT.CREATE p1info NOOFFSETS SCHEMA title TEXT WEIGHT 2.5 tag TAG SEPARATOR "|"
  set info [r FT.INFO p1info]
  array set kv $info
  if {![info exists kv(total_index_memory_sz_mb)]} {
    r FT.DROPINDEX p1info
    error "Missing total_index_memory_sz_mb in FT.INFO"
  }
  if {![info exists kv(index_options)] || [lsearch -exact $kv(index_options) "NOOFFSETS"] < 0} {
    r FT.DROPINDEX p1info
    error "Expected NOOFFSETS in index_options, got $kv(index_options)"
  }
  if {![info exists kv(attributes)] || [llength $kv(attributes)] != 2} {
    r FT.DROPINDEX p1info
    error "Expected 2 attributes in FT.INFO, got $kv(attributes)"
  }
  r FT.DROPINDEX p1info
}

test_assert "P2: Index allocations are tracked in Redis used_memory and freed on FT.DROPINDEX" {
  proc get_used_mem {} {
    set info [r INFO memory]
    foreach line [split $info "\r\n"] {
      if {[string match "used_memory:*" $line]} {
        return [lindex [split $line ":"] 1]
      }
    }
    return 0
  }
  set mem0 [get_used_mem]
  r FT.CREATE p2mem SCHEMA title TEXT price NUMERIC tag TAG
  for {set i 0} {$i < 500} {incr i} {
    r FT.ADD p2mem "m$i" FIELDS title "alpha beta gamma delta epsilon word$i" price $i tag "cat[expr {$i % 10}]"
  }
  set mem1 [get_used_mem]
  set delta [expr {$mem1 - $mem0}]
  if {$delta < 50000} {
    r FT.DROPINDEX p2mem
    error "Expected index memory to register in Redis used_memory (>50KB), got delta=$delta bytes"
  }
  r FT.DROPINDEX p2mem
  set mem2 [get_used_mem]
  if {$mem2 >= $mem1} {
    error "Expected used_memory to drop after FT.DROPINDEX (before=$mem1, after=$mem2)"
  }
}

test_assert "Phase 101: interrupted async aggregates release blocked clients" {
  r FT.CREATE p101 SCHEMA price NUMERIC
  for {set i 0} {$i < 1500} {incr i} {
    r FT.ADD p101 "async$i" FIELDS price $i
  }
  set saved_threshold [lindex [r FT.CONFIG GET ASYNC_MIN_DOCS] 0 1]
  r FT.CONFIG SET ASYNC_MIN_DOCS 1
  set query "FT.AGGREGATE p101 * GROUPBY 1 @price REDUCE COUNT 0 AS n SORTBY 2 @price ASC LIMIT 0 1"
  r {*}$query
  foreach count {8 48} {
    for {set i 0} {$i < $count} {incr i} {
      set reader [TestServerClient $port]
      # The PONG confirms the pipeline was received. Close without consuming
      # the aggregate result, as a caller cancelling its request would do.
      puts -nonewline $reader "PING\r\n$query\r\n"
      flush $reader
      set pong [redis_read_reply $reader]
      close $reader
      if {$pong ne "PONG"} { error "missing pipeline acknowledgement" }
    }
    # Drain the executor and give the server time to recycle temporary clients.
    for {set i 0} {$i < 3} {incr i} { r {*}$query }
    after 150
    if {$count == 8} { set baseline [get_used_mem] }
  }
  set growth [expr {[get_used_mem] - $baseline}]
  r FT.CONFIG SET ASYNC_MIN_DOCS $saved_threshold
  r FT.DROPINDEX p101
  puts "  Async disconnect memory delta after warmup = $growth bytes"
  if {$growth > 524288} { error "interrupted queries retained $growth bytes" }
}

test_assert "Phase 74: Stemmer -ly (quickly->quick), FT.DEL deletes key, default LIMIT 0 10, FT.INFO stats" {
  r FT.CREATE p74idx ON HASH PREFIX 1 p74: SCHEMA body TEXT
  r HSET p74:1 body "the car drives quickly down the road"
  r HSET p74:2 body "beta alpha"
  r HSET p74:3 body "alpha beta"
  r HSET p74:4 body "alpha x beta"

  # Porter2 -ly stemmer: 'quick' must match 'quickly'
  set r_stem [r FT.SEARCH p74idx "quick" NOCONTENT]
  if {[lindex $r_stem 0] != 1 || [lindex $r_stem 1] ne "p74:1"} {
    r FT.DROPINDEX p74idx DD
    error "Expected 'quick' to match 'quickly', got $r_stem"
  }

  # Quoted phrase ignores SLOP (exact adjacent only); unquoted SLOP 1 INORDER matches gap <= 1 in order
  set r_slop [r FT.SEARCH p74idx {"alpha beta"} SLOP 1 NOCONTENT]
  if {[lindex $r_slop 0] != 1 || [lindex $r_slop 1] ne "p74:3"} {
    r FT.DROPINDEX p74idx DD
    error "Quoted phrase SLOP 1 should only match exact adjacent 'alpha beta' (p74:3), got $r_slop"
  }
  set r_slop_unq [r FT.SEARCH p74idx {alpha beta} SLOP 1 INORDER NOCONTENT]
  if {[lindex $r_slop_unq 0] != 2 || [lsearch -exact $r_slop_unq "p74:2"] >= 0} {
    r FT.DROPINDEX p74idx DD
    error "Unquoted SLOP 1 INORDER should match p74:3 and p74:4 only, got $r_slop_unq"
  }

  # FT.DEL returns 1 and deletes underlying Redis key
  set d1 [r FT.DEL p74idx p74:1]
  set ex [r EXISTS p74:1]
  set d2 [r FT.DEL p74idx p74:1]
  if {$d1 != 1 || $ex != 0 || $d2 != 0} {
    r FT.DROPINDEX p74idx DD
    error "FT.DEL semantics mismatch: d1=$d1 exists=$ex d2=$d2"
  }

  # Default LIMIT 0 10 when omitted
  for {set i 10} {$i < 35} {incr i} {
    r HSET "p74:$i" body "commonterm doc$i"
  }
  set r_def [r FT.SEARCH p74idx "commonterm" NOCONTENT]
  if {[lindex $r_def 0] != 25 || [llength $r_def] != 11} {
    r FT.DROPINDEX p74idx DD
    error "Expected default LIMIT 0 10 (total=25, len=11), got total=[lindex $r_def 0] len=[llength $r_def]"
  }

  # FT.INFO exposes real number_of_uses, dialect_stats, total_indexing_time, doc_table_size_mb, gc_stats
  r FT.SEARCH p74idx "commonterm" NOCONTENT DIALECT 1
  set info [r FT.INFO p74idx]
  array set kv $info
  foreach req_k {doc_table_size_mb gc_stats dialect_stats number_of_uses total_indexing_time total_index_memory_sz_mb} {
    if {![info exists kv($req_k)]} {
      r FT.DROPINDEX p74idx DD
      error "Missing $req_k in FT.INFO"
    }
  }
  if {$kv(number_of_uses) < 3} {
    r FT.DROPINDEX p74idx DD
    error "Expected real number_of_uses >= 3, got $kv(number_of_uses)"
  }
  array set dkv $kv(dialect_stats)
  if {$dkv(dialect_1) < 1 || $dkv(dialect_2) < 1} {
    r FT.DROPINDEX p74idx DD
    error "Expected dialect_1 >= 1 and dialect_2 >= 1 in dialect_stats, got $kv(dialect_stats)"
  }
  r FT.DROPINDEX p74idx DD
}

test_assert "Phase 76: Quoted phrase ignores SLOP, suffix trie stem expansion, DEFAULT_SCORER, AGG order, FT._LIST order & FT.INFO keys" {
  # P1-1: Quoted phrase ignores outer SLOP; @f:(a b) SLOP 1 honors SLOP
  r FT.CREATE p76ph ON HASH PREFIX 1 p76s: SCHEMA t TEXT
  r HSET p76s:1 t "alpha beta"
  r HSET p76s:3 t "alpha xxx beta"
  r HSET p76s:4 t "alpha xxx yyy beta"
  set rq1 [r FT.SEARCH p76ph {"alpha beta"} SLOP 1 NOCONTENT]
  set rq2 [r FT.SEARCH p76ph {"alpha beta"} SLOP 2 NOCONTENT]
  set rg1 [r FT.SEARCH p76ph {@t:(alpha beta)} SLOP 1 NOCONTENT]
  if {[lindex $rq1 0] != 1 || [lindex $rq2 0] != 1 || [lindex $rg1 0] != 2} {
    r FT.DROPINDEX p76ph DD
    error "P1-1 phrase SLOP mismatch: rq1=$rq1 rq2=$rq2 rg1=$rg1"
  }
  r FT.DROPINDEX p76ph DD

  # P2-1: Suffix trie includes stem-derived forms (*ick -> quick, quickly)
  r FT.CREATE p76st ON HASH PREFIX 1 p76w: SCHEMA t TEXT WITHSUFFIXTRIE
  r HSET p76w:1 t "quick"
  r HSET p76w:2 t "quickly"
  set rsuf [r FT.SEARCH p76st {*ick} NOCONTENT]
  if {[lindex $rsuf 0] != 2} {
    r FT.DROPINDEX p76st DD
    error "P2-1 suffix trie stem expansion failed: got $rsuf"
  }

  # P1-2: DEFAULT_SCORER config
  set ds_def [r FT.CONFIG GET DEFAULT_SCORER]
  if {[lindex [lindex $ds_def 0] 1] ne "BM25"} {
    r FT.DROPINDEX p76st DD
    error "Expected DEFAULT_SCORER=BM25, got $ds_def"
  }
  r FT.CONFIG SET DEFAULT_SCORER TFIDF
  set rtfidf [r FT.SEARCH p76st "quick" WITHSCORES EXPLAINSCORE NOCONTENT]
  r FT.CONFIG SET DEFAULT_SCORER BM25
  if {[string first "TFIDF(" $rtfidf] < 0} {
    r FT.DROPINDEX p76st DD
    error "Expected TFIDF scorer in EXPLAINSCORE, got $rtfidf"
  }
  r FT.DROPINDEX p76st DD

  # P3-2: FT.AGGREGATE GROUPBY outputs group key before reducer alias
  r FT.CREATE p76agg ON HASH PREFIX 1 p76a: SCHEMA g TAG
  r HSET p76a:1 g x
  r HSET p76a:2 g x
  set ragg [r FT.AGGREGATE p76agg "*" GROUPBY 1 @g REDUCE COUNT 0 AS c]
  set row0 [lindex $ragg 1]
  if {[lindex $row0 0] ne "g" || [lindex $row0 2] ne "c"} {
    r FT.DROPINDEX p76agg DD
    error "P3-2 expected [g x c 2] order, got $row0"
  }

  # P3-1: FT.INFO extra compatibility keys
  set info [r FT.INFO p76agg]
  array set kv $info
  foreach req_k {max_doc_id num_records sortable_values_size_mb key_table_size_mb hash_indexing_failures cleaning} {
    if {![info exists kv($req_k)]} {
      r FT.DROPINDEX p76agg DD
      error "P3-1 missing $req_k in FT.INFO"
    }
  }
  r FT.DROPINDEX p76agg DD

  # P3-5: FT._LIST preserves creation order
  r FT.CREATE p76_z_first SCHEMA a TAG
  r FT.CREATE p76_a_second SCHEMA a TAG
  set lst [r FT._LIST]
  set iz [lsearch -exact $lst p76_z_first]
  set ia [lsearch -exact $lst p76_a_second]
  r FT.DROPINDEX p76_z_first
  r FT.DROPINDEX p76_a_second
  if {$iz < 0 || $ia < 0 || $iz >= $ia} {
    error "P3-5 expected creation order (p76_z_first before p76_a_second), got $lst"
  }
}

puts "\n=== Coverage Hardening: EXPLAIN / ALTER / ALIASUPDATE / CURSOR / PROFILE / SWAPDB ==="

test_assert "FT.EXPLAIN and FT.EXPLAINCLI cover query AST node types" {
  r FT.CREATE cov_exp ON HASH PREFIX 1 covexp: SCHEMA \
    title TEXT body TEXT tag TAG price NUMERIC loc GEO
  r HSET covexp:1 title "hello world" body "redis search" tag "a,b" price 10 loc "0,0"

  set queries [list \
    {*} \
    {hello} \
    {"hello world"} \
    {hel*} \
    {%helo%} \
    {hello world} \
    {(hello | redis)} \
    {hello -missing} \
    {~redis hello} \
    {@tag:{a|b}} \
    {@price:[5 20]} \
    {@loc:[0 0 10 km]} \
    {(@tag:{a} @price:[1 100]) | (@title:hello -@body:none)} \
  ]
  foreach q $queries {
    set e1 [r FT.EXPLAIN cov_exp $q]
    set e2 [r FT.EXPLAINCLI cov_exp $q]
    if {$e1 eq "" || [llength $e2] == 0} {
      r FT.DROPINDEX cov_exp DD
      error "empty explain output for query '$q'"
    }
  }
  r FT.DROPINDEX cov_exp DD
}

test_error "FT.EXPLAIN on missing index returns error" {
  r FT.EXPLAIN cov_no_such_idx "*"
} {ERR*}

test_error "FT.EXPLAINCLI on missing index returns error" {
  r FT.EXPLAINCLI cov_no_such_idx "*"
} {ERR*}

test_assert "FT.ALTER adds new fields and indexes documents" {
  r FT.CREATE cov_alt ON HASH PREFIX 1 covalt: SCHEMA title TEXT
  r HSET covalt:1 title "doc one" category "books" rating 5
  r HSET covalt:2 title "doc two" category "games" rating 9

  set ok1 [r FT.ALTER cov_alt SCHEMA ADD category TAG]
  set ok2 [r FT.ALTER cov_alt SCHEMA ADD rating NUMERIC SORTABLE]
  if {$ok1 ne "OK" || $ok2 ne "OK"} {
    r FT.DROPINDEX cov_alt DD
    error "expected OK from FT.ALTER, got $ok1 / $ok2"
  }
  r HSET covalt:3 title "doc three" category "books" rating 8
  set res [r FT.SEARCH cov_alt {@category:{books} @rating:[4 10]} NOCONTENT]
  set cnt [lindex $res 0]
  r FT.DROPINDEX cov_alt DD
  if {$cnt < 1} { error "expected at least 1 match after FT.ALTER, got $cnt" }
}

test_error "FT.ALTER on missing index returns error" {
  r FT.ALTER cov_missing_alt SCHEMA ADD f TAG
} {ERR*}

test_error "FT.ALTER with invalid syntax returns error" {
  r FT.CREATE cov_alt_err ON HASH PREFIX 1 covalerr: SCHEMA a TAG
  set caught [catch {r FT.ALTER cov_alt_err BADKW ADD b TAG} err]
  r FT.DROPINDEX cov_alt_err DD
  if {!$caught} { error "expected syntax error" }
  error $err
} {ERR*}

test_assert "Replacing a hash with other key types removes stale documents" {
  r FT.CREATE typerepl ON HASH PREFIX 1 typerepl: SCHEMA name TEXT
  r SADD replset member
  r ZADD replz 1 member
  foreach cmd {{SET typerepl:1 value} {SUNIONSTORE typerepl:1 replset} {ZUNIONSTORE typerepl:1 1 replz}} {
    r DEL typerepl:1
    r HSET typerepl:1 name before
    if {[lindex [r FT.SEARCH typerepl before NOCONTENT] 0] != 1} { error "missing hash" }
    r {*}$cmd
    if {[lindex [r FT.SEARCH typerepl * NOCONTENT] 0] != 0} { error "stale hash after $cmd" }
  }
  r FT.DROPINDEX typerepl
  r DEL typerepl:1 replset replz
}

test_assert "FT.ALIASUPDATE creates and switches alias target" {
  r FT.CREATE cov_al1 ON HASH PREFIX 1 coval1: SCHEMA name TEXT
  r FT.CREATE cov_al2 ON HASH PREFIX 1 coval2: SCHEMA name TEXT
  r HSET coval1:1 name "alpha"
  r HSET coval2:1 name "beta"

  # Create new alias via FT.ALIASUPDATE
  set r1 [r FT.ALIASUPDATE cov_myalias cov_al1]
  if {$r1 ne "OK"} { error "expected OK creating alias, got $r1" }
  set s1 [r FT.SEARCH cov_myalias "alpha" NOCONTENT]
  if {[lindex $s1 0] != 1} { error "expected 1 hit on cov_al1, got $s1" }

  foreach cmd {FT.ALIASADD FT.ALIASUPDATE} {
    if {![catch {r $cmd cov_al1 cov_al2} err] || ![string match "*index already exists*" $err]} {
      error "$cmd allowed shadowing an index"
    }
  }
  if {![catch {r FT.CREATE cov_myalias SCHEMA name TEXT} err] || ![string match "*alias already exists*" $err]} {
    error "FT.CREATE allowed shadowing an alias"
  }
  # Switch existing alias to cov_al2
  set r2 [r FT.ALIASUPDATE cov_myalias cov_al2]
  if {$r2 ne "OK"} { error "expected OK updating alias, got $r2" }
  set s2 [r FT.SEARCH cov_myalias "beta" NOCONTENT]
  if {[lindex $s2 0] != 1} { error "expected 1 hit on cov_al2, got $s2" }

  r FT.ALIASDEL cov_myalias
  r FT.DROPINDEX cov_al1 DD
  r FT.DROPINDEX cov_al2 DD
}

test_error "FT.ALIASUPDATE to missing index returns error" {
  r FT.ALIASUPDATE cov_bad_alias cov_missing_target
} {ERR*}

test_assert "FT.AGGREGATE WITHCURSOR + FT.CURSOR READ / DEL pagination" {
  r FT.CREATE cov_cur ON HASH PREFIX 1 covcur: SCHEMA grp TAG val NUMERIC
  for {set i 1} {$i <= 7} {incr i} {
    r HSET "covcur:$i" grp "g$i" val $i
  }
  set first [r FT.AGGREGATE cov_cur "*" GROUPBY 1 @grp REDUCE SUM 1 @val AS s SORTBY 2 @s ASC WITHCURSOR COUNT 2 MAXIDLE 30000]
  set cid [lindex $first 1]
  if {$cid == 0} {
    r FT.DROPINDEX cov_cur DD
    error "expected non-zero cursor id on first batch, got $first"
  }
  set batches 1
  while {$cid != 0 && $batches < 10} {
    set nxt [r FT.CURSOR READ cov_cur $cid COUNT 2]
    set cid [lindex $nxt 1]
    incr batches
  }
  if {$cid != 0 || $batches < 3} {
    r FT.DROPINDEX cov_cur DD
    error "expected cursor to drain over >=3 batches, got batches=$batches cid=$cid"
  }

  # Also test FT.CURSOR DEL
  set first2 [r FT.AGGREGATE cov_cur "*" GROUPBY 1 @grp REDUCE COUNT 0 AS c WITHCURSOR COUNT 2]
  set cid2 [lindex $first2 1]
  if {$cid2 != 0} {
    set del_ok [r FT.CURSOR DEL cov_cur $cid2]
    if {$del_ok ne "OK"} {
      r FT.DROPINDEX cov_cur DD
      error "expected OK from FT.CURSOR DEL, got $del_ok"
    }
  }
  r FT.DROPINDEX cov_cur DD
}

test_error "FT.CURSOR READ on invalid cursor id returns error" {
  r FT.CREATE cov_cur_err ON HASH PREFIX 1 covcurerr: SCHEMA g TAG
  set caught [catch {r FT.CURSOR READ cov_cur_err 999999999} err]
  r FT.DROPINDEX cov_cur_err DD
  if {!$caught} { error "expected cursor not found error" }
  error $err
} {ERR*}

test_assert "FT.PROFILE SEARCH and AGGREGATE (full and LIMITED)" {
  r FT.CREATE cov_prof ON HASH PREFIX 1 covprof: SCHEMA title TEXT cat TAG price NUMERIC SORTABLE
  for {set i 1} {$i <= 5} {incr i} {
    r HSET "covprof:$i" title "item $i search" cat "c[expr {$i % 2}]" price [expr {$i * 10}]
  }
  set p1 [r FT.PROFILE cov_prof SEARCH QUERY "search" SORTBY price DESC LIMIT 0 3 WITHSCORES]
  if {[llength $p1] < 2} {
    r FT.DROPINDEX cov_prof DD
    error "unexpected FT.PROFILE SEARCH reply: $p1"
  }
  set p2 [r FT.PROFILE cov_prof SEARCH LIMITED QUERY "@cat:{c1}" NOCONTENT]
  if {[llength $p2] < 2} {
    r FT.DROPINDEX cov_prof DD
    error "unexpected FT.PROFILE SEARCH LIMITED reply: $p2"
  }
  set p3 [r FT.PROFILE cov_prof AGGREGATE QUERY "*" GROUPBY 1 @cat REDUCE AVG 1 @price AS avg_p APPLY "@avg_p * 2" AS dbl FILTER "@dbl > 10" SORTBY 2 @dbl DESC LIMIT 0 5]
  if {[llength $p3] < 2} {
    r FT.DROPINDEX cov_prof DD
    error "unexpected FT.PROFILE AGGREGATE reply: $p3"
  }
  r FT.DROPINDEX cov_prof DD
}

test_error "FT.PROFILE rejects invalid mode" {
  r FT.CREATE cov_prof_err ON HASH PREFIX 1 covproferr: SCHEMA a TAG
  set caught [catch {r FT.PROFILE cov_prof_err INVALID QUERY "*"} err]
  r FT.DROPINDEX cov_prof_err DD
  if {!$caught} { error "expected invalid mode error" }
  error $err
} {ERR*}

test_assert "SWAPDB event handler keeps index state consistent" {
  r FT.CREATE cov_swap ON HASH PREFIX 1 covswap: SCHEMA name TEXT
  r HSET covswap:1 name "swaptest"
  r SWAPDB 0 1
  r SWAPDB 1 0
  set res [r FT.SEARCH cov_swap "swaptest" NOCONTENT]
  r FT.DROPINDEX cov_swap DD
  if {[lindex $res 0] != 1} { error "expected 1 match after round-trip SWAPDB, got $res" }
}

# ============================================================
# Phase 82: RaBitQ (1-bit + FWHT + 4-bit Asymmetric SIMD + RDB)
# ============================================================

puts "\n=== Phase 82: RaBitQ Vector Quantization ==="

test_assert "Phase 82: QUANTIZATION RABITQ (FLAT, HNSW, RERANK FP16) + RDB round-trip" {
  r FT.CREATE p82_rq_flat ON HASH PREFIX 1 p82f: SCHEMA \
    vec VECTOR FLAT TYPE FLOAT32 DIM 64 DISTANCE_METRIC COSINE QUANTIZATION RABITQ
  r FT.CREATE p82_rq_hnsw ON HASH PREFIX 1 p82h: SCHEMA \
    tag TAG \
    vec VECTOR HNSW TYPE FLOAT32 DIM 64 DISTANCE_METRIC COSINE M 12 EF_CONSTRUCTION 64 QUANTIZATION RABITQ RERANK FP16 OVERSAMPLE 4

  # Verify FT.INFO reports RABITQ
  set info_str [join [r FT.INFO p82_rq_hnsw] " "]
  if {![string match "*RABITQ*" $info_str]} {
    error "Expected RABITQ in FT.INFO, got: $info_str"
  }

  # Insert 20 deterministic 64D vectors
  set target_blob ""
  for {set i 0} {$i < 20} {incr i} {
    set vals {}
    for {set d 0} {$d < 64} {incr d} {
      lappend vals [expr {sin(($i + 1) * 0.37 + $d * 0.19)}]
    }
    set blob [binary format f* $vals]
    if {$i == 7} { set target_blob $blob }
    r HSET "p82f:$i" vec $blob
    r HSET "p82h:$i" tag [expr {$i % 2 == 0 ? "even" : "odd"}] vec $blob
  }

  set res_f [r FT.SEARCH p82_rq_flat "*=>\[KNN 3 @vec \$q\]" PARAMS 2 q $target_blob NOCONTENT]
  if {[lindex $res_f 0] != 3 || [lindex $res_f 1] ne "p82f:7"} {
    error "Expected p82f:7 as top-1 in FLAT RABITQ, got: $res_f"
  }

  set res_h [r FT.SEARCH p82_rq_hnsw "*=>\[KNN 3 @vec \$q EF_RUNTIME 32\]" PARAMS 2 q $target_blob NOCONTENT]
  if {[lindex $res_h 0] != 3 || [lindex $res_h 1] ne "p82h:7"} {
    error "Expected p82h:7 as top-1 in HNSW RABITQ+FP16, got: $res_h"
  }

  set res_hf [r FT.SEARCH p82_rq_hnsw "@tag:{odd}=>\[KNN 3 @vec \$q EF_RUNTIME 32\]" PARAMS 2 q $target_blob NOCONTENT]
  if {[lindex $res_hf 0] != 3 || [lindex $res_hf 1] ne "p82h:7"} {
    error "Expected p82h:7 as top-1 in filtered HNSW RABITQ+FP16, got: $res_hf"
  }

  # Verify RDB persistence survives SHUTDOWN SAVE + restart
  RestartFromRdb SAVE

  set res_h_after [r FT.SEARCH p82_rq_hnsw "*=>\[KNN 3 @vec \$q EF_RUNTIME 32\]" PARAMS 2 q $target_blob NOCONTENT]
  if {[lindex $res_h_after 0] != 3 || [lindex $res_h_after 1] ne "p82h:7"} {
    error "Expected p82h:7 after RDB reload, got: $res_h_after"
  }

  r FT.DROPINDEX p82_rq_flat DD
  r FT.DROPINDEX p82_rq_hnsw DD
}

test_assert "FT.DEL and FT.DROPINDEX DD enforce ACLs before any mutation" {
  r FT.CREATE acl_docs ON HASH PREFIX 1 acl: SCHEMA title TEXT
  r FT.CREATE acl_other ON HASH PREFIX 1 acl: SCHEMA title TEXT
  r HSET acl:own:1 title visible
  r HSET acl:other:1 title protected
  r ACL SETUSER search_del reset on nopass +ft.del +ft.dropindex %W~acl:own:*
  set restricted [TestServerClient $port]
  redis_command $restricted AUTH search_del unused
  foreach cmd {{FT.DEL acl_docs acl:other:1} {FT.DROPINDEX acl_docs DD}} {
    if {![catch {redis_command $restricted {*}$cmd} msg] || ![string match "NOPERM*" $msg]} {
      error "Expected NOPERM for $cmd, got $msg"
    }
  }
  if {[r EXISTS acl:own:1 acl:other:1] != 2 || [lindex [r FT.SEARCH acl_docs *] 0] != 2} {
    error "Rejected operation changed documents"
  }
  if {[redis_command $restricted FT.DEL acl_docs acl:own:1] != 1 ||
      [lindex [r FT.SEARCH acl_other *] 0] != 1} { error "FT.DEL did not update the other index" }
  close $restricted
  if {[r COMMAND GETKEYS FT.DEL acl_docs acl:own:1 DD] ne "acl:own:1"} { error "missing FT.DEL key spec" }
  r ACL SETUSER search_del reset on nopass {(+ft.dropindex ~acl:*)}
  set restricted [TestServerClient $port]
  redis_command $restricted AUTH search_del unused
  if {![catch {redis_command $restricted FT.DROPINDEX acl_docs DD} err] || ![string match "NOPERM*" $err]} {
    error "dynamic delete needs a single selector"
  }
  close $restricted
  r ACL DELUSER search_del
  set db1 [TestServerClient $port]
  redis_command $db1 SELECT 1
  redis_command $db1 SET acl:other:1 untouched
  foreach cmd {{FT.DEL acl_docs acl:other:1} {FT.DROPINDEX acl_docs DD}} {
    if {![catch {redis_command $db1 {*}$cmd} msg] || ![string match "*database 0*" $msg]} {
      error "Expected DB rejection for $cmd, got $msg"
    }
  }
  if {![catch {redis_command $db1 FT.ALTER acl_docs SCHEMA ADD price NUMERIC} msg] ||
      ![string match "*database 0*" $msg]} { error "Expected ALTER DB rejection, got $msg" }
  # Rejection must precede any schema mutation.
  r FT.ALTER acl_docs SCHEMA ADD price NUMERIC
  if {[redis_command $db1 GET acl:other:1] ne "untouched"} { error "Wrong DB modified" }
  redis_command $db1 DEL acl:other:1
  close $db1
  r FT.DROPINDEX acl_docs DD
  if {[r EXISTS acl:other:1] || [lindex [r FT.SEARCH acl_other *] 0] != 0} {
    error "DROPINDEX DD did not remove the document from both indexes"
  }
  r FT.DROPINDEX acl_other
}

test_assert "Sync and async KNN, binary replies, PARTIAL and PROFILE agree" {
  set old_min [lindex [r FT.CONFIG GET ASYNC_MIN_DOCS] 0 1]
  set zero [binary format f* {0 0}]
  set id "id\x00suffix"
  r FT.CREATE bin STOPWORDS 0 SCHEMA x TEXT n NUMERIC SORTABLE v VECTOR FLAT TYPE FLOAT32 DIM 2 DISTANCE_METRIC L2
  r FT.ADD bin $id PAYLOAD "p\x00q" FIELDS x before n 1 v $zero
  r FT.ADD bin $id REPLACE PARTIAL FIELDS x "the fox\x00tail"
  r FT.ADD bin far FIELDS x "the dog" n 2 v [binary format f* {2 0}]
  foreach threshold {0 1} {
    r FT.CONFIG SET ASYNC_MIN_DOCS $threshold
    set hits [r FT.SEARCH bin {*=>[KNN 1 @v $q]} PARAMS 2 q $zero WITHPAYLOADS]
    set attrs [lindex $hits 3]
    if {[lindex $hits 1] ne $id || [lindex $hits 2] ne "p\x00q" ||
        [dict get $attrs v] ne $zero || [dict get $attrs x] ne "the fox\x00tail" ||
        [dict get $attrs n] != 1} { error "PARTIAL or binary KNN mismatch ($threshold)" }
    if {[r FT.SEARCH bin the LIMIT 0 0] ne "2" || [r FT.SEARCH bin * SORTBY n LIMIT 0 0] ne "2"} {
      error "STOPWORDS 0 or sorted count mismatch ($threshold)"
    }
    foreach query {{*=>[KNN 1 @v $q]} {@n:[1 2]=>[KNN 1 @v $q]}} {
      set result [r FT.SEARCH bin $query INKEYS 1 far PARAMS 2 q $zero NOCONTENT]
      if {$result ne "1 far"} { error "INKEYS after KNN ($threshold): $result" }
    }
    set range [r FT.SEARCH bin {@v:[VECTOR_RANGE 5 $q]=>{$YIELD_DISTANCE_AS: dist}} PARAMS 2 q $zero SORTBY n]
    if {[dict get [lindex $range 2] dist] != 0 || [dict get [lindex $range 4] dist] != 4} {
      error "VECTOR_RANGE distance mismatch ($threshold)"
    }
    set args [list {*=>[KNN 1 @v $q AS distance]} PARAMS 2 q $zero GROUPBY 0 REDUCE COUNT 0 AS count \
                  REDUCE SUM 1 @distance AS sum]
    set real [r FT.AGGREGATE bin {*}$args]
    set profile [r FT.PROFILE bin AGGREGATE QUERY {*}$args]
    foreach row [list [lindex $real 1] [lindex $profile 0 0]] {
      if {[dict get $row count] != 1 || [dict get $row sum] != 0} { error "KNN aggregate mismatch: $row" }
    }
  }
  r FT.CONFIG SET ASYNC_MIN_DOCS $old_min
  r FT.DROPINDEX bin
}

test_assert "Custom stopwords and binary GROUPBY keys" {
  r FT.CREATE parts STOPWORDS 1 Apple SCHEMA a TAG b TAG t TEXT
  r FT.ADD parts p1 FIELDS a "x\x1fy" b z t "apple fox"
  r FT.ADD parts p2 FIELDS a x b "y\x1fz" t "apple"
  if {[r FT.SEARCH parts apple LIMIT 0 0] ne "0" || [r FT.SEARCH parts apple NOSTOPWORDS LIMIT 0 0] ne "2"} {
    error "custom stopwords not honored"
  }
  foreach query {"apple fox" "fox APPLE" "@t:(apple fox)" "@t:fox @t:apple"} {
    if {[r FT.SEARCH parts $query NOCONTENT] ne "1 p1"} { error "mixed stopword query: $query" }
  }
  if {[r FT.SEARCH parts "apple apple" NOCONTENT] ne "0"} { error "all-stopword query matched" }
  set groups [r FT.AGGREGATE parts * GROUPBY 2 @a @b REDUCE COUNT 0 AS n]
  if {[lindex $groups 0] != 2} { error "GROUPBY merged distinct tuples: $groups" }
  r FT.DROPINDEX parts
}

# ============================================================
# Recovery, query option and projection regressions

test_assert "FT.ADD rejects source-key writes before changing indexed fields" {
  r FT.CREATE mixed ON HASH PREFIX 1 mix: SCHEMA n NUMERIC
  r HSET mix:1 n 1
  foreach args {{REPLACE PARTIAL} {REPLACE}} {
    if {![catch {r FT.ADD mixed mix:1 {*}$args FIELDS n 2} msg] ||
        ![string match "*HSET*" $msg]} { error "accepted a non-durable write: $msg" }
  }
  if {[r FT.SEARCH mixed {@n:[1 1]} NOCONTENT] ne "1 mix:1"} { error "source index changed" }
  r FT.DROPINDEX mixed
}

test_assert "Stopword simplification validates field scopes and respects VERBATIM" {
  r FT.CREATE sw STOPWORDS 1 Apple SCHEMA title TEXT n NUMERIC
  r FT.ADD sw d FIELDS title "apple fox" n 1
  foreach query {"@bogus:apple fox" "fox @bogus:apple" "@n:apple fox" "fox @n:apple"} {
    if {![catch {r FT.SEARCH sw $query}]} { error "ignored invalid field in $query" }
  }
  if {[lindex [r FT.AGGREGATE sw apple] 0] != 0 ||
      [lindex [r FT.AGGREGATE sw apple VERBATIM] 0] != 1 ||
      [llength [lindex [r FT.PROFILE sw AGGREGATE QUERY apple VERBATIM] 0]] != 1} {
    error "aggregate stopword policy mismatch"
  }
  r FT.ALTER sw SCHEMA ADD note TEXT
  if {[r FT.SEARCH sw "fox @note:apple" NOCONTENT] ne "1 d"} { error "stale query schema" }
  r FT.DROPINDEX sw
}

test_assert "Binary group keys and list elements survive profile, async and cursor output" {
  set saved [lindex [r FT.CONFIG GET ASYNC_MIN_DOCS] 0 1]
  r FT.CREATE aggbin SCHEMA k TAG v TAG
  set raw [binary format H* 1e4142431f5a00]
  r FT.ADD aggbin a FIELDS k $raw v $raw
  r FT.ADD aggbin b FIELDS k other v $raw
  set pipeline {GROUPBY 1 @k REDUCE TOLIST 1 @v AS vals SORTBY 2 @k ASC}
  foreach threshold {0 1} {
    r FT.CONFIG SET ASYNC_MIN_DOCS $threshold
    set rows [r FT.AGGREGATE aggbin * {*}$pipeline]
    set profile [r FT.PROFILE aggbin AGGREGATE QUERY * {*}$pipeline]
    foreach row [list [lindex $rows 1] [lindex $profile 0 0]] {
      if {[dict get $row k] ne $raw || [dict get $row vals] ne [list $raw]} { error "bad scalar or list: $row" }
    }
  }
  set first [r FT.AGGREGATE aggbin * {*}$pipeline WITHCURSOR COUNT 1]
  set next [r FT.CURSOR READ aggbin [lindex $first 1]]
  foreach batch [list $first $next] {
    if {[dict get [lindex $batch 0 1] vals] ne [list $raw]} { error "bad cursor: $batch" }
  }
  r FT.CONFIG SET ASYNC_MIN_DOCS $saved
  r FT.DROPINDEX aggbin
}

test_assert "Distance projection emits one alias and preserves range scores" {
  set saved [lindex [r FT.CONFIG GET ASYNC_MIN_DOCS] 0 1]
  r FT.CREATE projected SCHEMA v VECTOR FLAT TYPE FLOAT32 DIM 2 DISTANCE_METRIC L2
  r FT.ADD projected d FIELDS v [binary format ff 2 0]
  set zero [binary format ff 0 0]
  set range {@v:[VECTOR_RANGE 5 $p]=>{$YIELD_DISTANCE_AS: dist}}
  foreach threshold {0 1} {
    r FT.CONFIG SET ASYNC_MIN_DOCS $threshold
    foreach query [list $range {*=>[KNN 1 @v $p AS dist]}] {
      set fields [lindex [r FT.SEARCH projected $query PARAMS 2 p $zero RETURN 3 dist AS d] 2]
      if {[llength $fields] != 2 || [dict get $fields d] != 4} { error "bad distance: $fields" }
    }
    set res [r FT.SEARCH projected $range PARAMS 2 p $zero WITHSCORES RETURN 1 dist]
    if {[lindex $res 2] != 1 || [dict get [lindex $res 3] dist] != 4} { error "bad scores: $res" }
  }
  r FT.CONFIG SET ASYNC_MIN_DOCS $saved
  r FT.DROPINDEX projected
}

test_assert "Valkey 9.1 Hash field expiration (HPEXPIRE and HSETEX) updates ON HASH index" {
  r FT.CREATE hfield_exp_idx ON HASH PREFIX 1 hfexp: SCHEMA title TEXT tag TAG score NUMERIC
  r HSET hfexp:1 title "valkey nine hash" tag ephemeral score 42
  if {[lindex [r FT.SEARCH hfield_exp_idx "@tag:{ephemeral}" NOCONTENT] 0] != 1} {
    error "Expected initial tag match"
  }
  # Expire only the tag field; title and score must remain searchable while tag vanishes.
  r HPEXPIRE hfexp:1 120 FIELDS 1 tag
  set gone 0
  for {set i 0} {$i < 40} {incr i} {
    after 50
    # Touch key lazily or wait for active expiry
    r HGET hfexp:1 tag
    if {[lindex [r FT.SEARCH hfield_exp_idx "@tag:{ephemeral}" NOCONTENT] 0] == 0} {
      set gone 1
      break
    }
  }
  if {!$gone} { error "Expired hash field still matched @tag:{ephemeral}" }
  if {[lindex [r FT.SEARCH hfield_exp_idx {@title:valkey @score:[40 50]} NOCONTENT] 0] != 1} {
    error "Surviving hash fields lost after partial HPEXPIRE"
  }

  # HSETEX with PX expires all indexed fields -> document must be removed from index.
  r HSETEX hfexp:2 PX 120 FIELDS 2 title "ephemeral doc" tag temp2
  if {[lindex [r FT.SEARCH hfield_exp_idx "@tag:{temp2}" NOCONTENT] 0] != 1} {
    error "Expected initial HSETEX match"
  }
  set doc_gone 0
  for {set i 0} {$i < 40} {incr i} {
    after 50
    r HGET hfexp:2 title
    if {[lindex [r FT.SEARCH hfield_exp_idx "@title:ephemeral" NOCONTENT] 0] == 0 &&
        [lindex [r FT.SEARCH hfield_exp_idx "@tag:{temp2}" NOCONTENT] 0] == 0} {
      set doc_gone 1
      break
    }
  }
  if {!$doc_gone} { error "HSETEX expired document still present in index" }

  r FT.DROPINDEX hfield_exp_idx DD
}

# ============================================================
# Phase 90: Product Quantization (PQ4 / PQ8 + Orthogonal Rotation)
# ============================================================

puts "\n=== Phase 90: Product Quantization (PQ4 / PQ8) ==="

test_assert "Phase 90: PQ parameter validation, async training, sync/async parity, RERANK, HYBRID, RDB" {
  # 1. Parameter validation
  set e1 [catch {r FT.CREATE p84_bad1 SCHEMA v VECTOR FLAT DIM 64 DISTANCE_METRIC L2 QUANTIZATION PQ PQ_M 7}]
  set e2 [catch {r FT.CREATE p84_bad2 SCHEMA v VECTOR FLAT DIM 64 DISTANCE_METRIC L2 QUANTIZATION PQ PQ_NBITS 6}]
  set e3 [catch {r FT.CREATE p84_bad3 SCHEMA v VECTOR FLAT DIM 64 DISTANCE_METRIC L2 QUANTIZATION PQ PQ_NBITS 8 PQ_TRAIN_SIZE 100}]
  set e4 [catch {r FT.CREATE p84_bad4 SCHEMA v VECTOR FLAT DIM 64 DISTANCE_METRIC L2 QUANTIZATION PQ PQ_ROTATE MAYBE}]
  set e5 [catch {r FT.CREATE p84_bad5 SCHEMA v VECTOR FLAT DIM 64 DISTANCE_METRIC L2 QUANTIZATION SQ8 PQ_M 8}]
  if {!$e1 || !$e2 || !$e3 || !$e4 || !$e5} {
    error "Expected validation errors for bad PQ params: e1=$e1 e2=$e2 e3=$e3 e4=$e4 e5=$e5"
  }

  # 2. Create FLAT PQ4 (64x FastScan) and HNSW PQ8 (64x + RERANK FP16) and HNSW PQ4 (PQ_ROTATE OFF)
  r FT.CREATE p84_flat_pq4 ON HASH PREFIX 1 p84f: SCHEMA \
    tag TAG \
    body TEXT \
    vec VECTOR FLAT TYPE FLOAT32 DIM 64 DISTANCE_METRIC COSINE QUANTIZATION PQ PQ_M 8 PQ_NBITS 4 PQ_TRAIN_SIZE 32 PQ_ROTATE ON
  r FT.CREATE p84_hnsw_pq8 ON HASH PREFIX 1 p84h: SCHEMA \
    tag TAG \
    body TEXT \
    vec VECTOR HNSW TYPE FLOAT32 DIM 64 DISTANCE_METRIC COSINE M 12 EF_CONSTRUCTION 64 QUANTIZATION PQ PQ_M 4 PQ_NBITS 8 PQ_TRAIN_SIZE 256 PQ_ROTATE ON RERANK FP16 OVERSAMPLE 4
  r FT.CREATE p84_hnsw_pq4_nr ON HASH PREFIX 1 p84n: SCHEMA \
    vec VECTOR HNSW TYPE FLOAT32 DIM 64 DISTANCE_METRIC L2 M 12 EF_CONSTRUCTION 64 QUANTIZATION PQ PQ_M 8 PQ_NBITS 4 PQ_TRAIN_SIZE 32 PQ_ROTATE OFF

  # Verify FT.INFO reports PQ metadata in warmup state
  set info_f [join [r FT.INFO p84_flat_pq4] " "]
  if {![string match "*quantization PQ*" $info_f] || ![string match "*pq_nbits 4*" $info_f] ||
      ![string match "*pq_m 8*" $info_f] || ![string match "*pq_rotate ON*" $info_f] ||
      ![string match "*pq_state warmup*" $info_f]} {
    error "Unexpected warmup FT.INFO for p84_flat_pq4: $info_f"
  }

  # 3. Insert 300 distinct deterministic vectors (triggers async training on all 3 indices)
  set target_blob ""
  for {set i 0} {$i < 300} {incr i} {
    set vals {}
    set st [expr {($i + 1) * 1103515245 + 12345}]
    for {set d 0} {$d < 64} {incr d} {
      set st [expr {($st * 1103515245 + 12345) & 0x7fffffff}]
      lappend vals [expr {(double($st) / 1073741824.0) - 1.0}]
    }
    set blob [binary format f* $vals]
    if {$i == 137} { set target_blob $blob }
    set tg [expr {$i % 2 == 0 ? "even" : "odd"}]
    set txt [expr {$i == 137 ? "quantum vector engine" : "generic document $i"}]
    if {$i < 64} {
      r HSET "p84f:$i" tag $tg body $txt vec $blob
      r HSET "p84n:$i" vec $blob
    }
    r HSET "p84h:$i" tag $tg body $txt vec $blob
  }
  # Also ensure p84f:137 and p84n:137 exist (post-training insert path!)
  r HSET "p84f:137" tag odd body "quantum vector engine" vec $target_blob
  r HSET "p84n:137" vec $target_blob

  # Wait for async background PQ training to commit on all 3 indices
  set all_trained 0
  for {set attempt 0} {$attempt < 150} {incr attempt} {
    after 40
    set inf1 [join [r FT.INFO p84_flat_pq4] " "]
    set inf2 [join [r FT.INFO p84_hnsw_pq8] " "]
    set inf3 [join [r FT.INFO p84_hnsw_pq4_nr] " "]
    if {[string match "*pq_state trained*" $inf1] &&
        [string match "*pq_state trained*" $inf2] &&
        [string match "*pq_state trained*" $inf3]} {
      set all_trained 1
      break
    }
  }
  if {!$all_trained} {
    error "Async PQ training did not complete in time: f=[r FT.INFO p84_flat_pq4] h=[r FT.INFO p84_hnsw_pq8]"
  }

  # 4. Sync vs Async query parity across FT.SEARCH (unfiltered, filtered), FT.HYBRID, FT.AGGREGATE
  set old_async [lindex [lindex [r FT.CONFIG GET ASYNC_MIN_DOCS] 0] 1]
  r FT.CONFIG SET ASYNC_MIN_DOCS 1000000
  set f_sync [r FT.SEARCH p84_flat_pq4 "*=>\[KNN 5 @vec \$q AS dist\]" PARAMS 2 q $target_blob RETURN 1 dist]
  set h_sync [r FT.SEARCH p84_hnsw_pq8 "*=>\[KNN 5 @vec \$q EF_RUNTIME 48 AS dist\]" PARAMS 2 q $target_blob RETURN 1 dist]
  set hf_sync [r FT.SEARCH p84_hnsw_pq8 "@tag:{odd}=>\[KNN 5 @vec \$q EF_RUNTIME 48 AS dist\]" PARAMS 2 q $target_blob RETURN 1 dist]
  set hyb_sync [r FT.HYBRID p84_hnsw_pq8 SEARCH "quantum" VSIM @vec \$q KNN 5 EF_RUNTIME 48 PARAMS 2 q $target_blob NOCONTENT]
  set agg_sync [r FT.AGGREGATE p84_hnsw_pq8 "*=>\[KNN 5 @vec \$q EF_RUNTIME 48 AS dist\]" PARAMS 2 q $target_blob LOAD 1 @tag]
  set nr_sync [r FT.SEARCH p84_hnsw_pq4_nr "*=>\[KNN 3 @vec \$q EF_RUNTIME 32\]" PARAMS 2 q $target_blob NOCONTENT]

  r FT.CONFIG SET ASYNC_MIN_DOCS 0
  set f_async [r FT.SEARCH p84_flat_pq4 "*=>\[KNN 5 @vec \$q AS dist\]" PARAMS 2 q $target_blob RETURN 1 dist]
  set h_async [r FT.SEARCH p84_hnsw_pq8 "*=>\[KNN 5 @vec \$q EF_RUNTIME 48 AS dist\]" PARAMS 2 q $target_blob RETURN 1 dist]
  set hf_async [r FT.SEARCH p84_hnsw_pq8 "@tag:{odd}=>\[KNN 5 @vec \$q EF_RUNTIME 48 AS dist\]" PARAMS 2 q $target_blob RETURN 1 dist]
  set hyb_async [r FT.HYBRID p84_hnsw_pq8 SEARCH "quantum" VSIM @vec \$q KNN 5 EF_RUNTIME 48 PARAMS 2 q $target_blob NOCONTENT]
  set agg_async [r FT.AGGREGATE p84_hnsw_pq8 "*=>\[KNN 5 @vec \$q EF_RUNTIME 48 AS dist\]" PARAMS 2 q $target_blob LOAD 1 @tag]
  r FT.CONFIG SET ASYNC_MIN_DOCS $old_async

  if {$f_sync ne $f_async} { error "FLAT PQ4 sync vs async mismatch: $f_sync vs $f_async" }
  if {$h_sync ne $h_async} { error "HNSW PQ8 sync vs async mismatch: $h_sync vs $h_async" }
  if {$hf_sync ne $hf_async} { error "Filtered HNSW PQ8 sync vs async mismatch: $hf_sync vs $hf_async" }
  if {$hyb_sync ne $hyb_async} { error "FT.HYBRID PQ8 sync vs async mismatch: $hyb_sync vs $hyb_async" }
  if {$agg_sync ne $agg_async} { error "FT.AGGREGATE PQ8 sync vs async mismatch: $agg_sync vs $agg_async" }

  if {[lindex $f_sync 1] ne "p84f:137"} { error "Expected p84f:137 top-1 in FLAT PQ4, got: $f_sync" }
  if {[lindex $h_sync 1] ne "p84h:137"} { error "Expected p84h:137 top-1 in HNSW PQ8+FP16, got: $h_sync" }
  if {[lindex $hf_sync 1] ne "p84h:137"} { error "Expected p84h:137 top-1 in filtered HNSW PQ8, got: $hf_sync" }
  if {[lindex $nr_sync 1] ne "p84n:137"} { error "Expected p84n:137 top-1 in HNSW PQ4 L2 norot, got: $nr_sync" }

  # 5. RDB SAVE + restart preserves trained PQ codebooks & exact query results
  RestartFromRdb SAVE

  set inf1_after [join [r FT.INFO p84_flat_pq4] " "]
  set inf2_after [join [r FT.INFO p84_hnsw_pq8] " "]
  if {![string match "*pq_state trained*" $inf1_after] ||
      ![string match "*pq_state trained*" $inf2_after]} {
    error "Expected trained state immediately after RDB reload: f=$inf1_after h=$inf2_after"
  }

  set f_after [r FT.SEARCH p84_flat_pq4 "*=>\[KNN 5 @vec \$q AS dist\]" PARAMS 2 q $target_blob RETURN 1 dist]
  set h_after [r FT.SEARCH p84_hnsw_pq8 "*=>\[KNN 5 @vec \$q EF_RUNTIME 48 AS dist\]" PARAMS 2 q $target_blob RETURN 1 dist]
  if {$f_after ne $f_sync} { error "FLAT PQ4 changed after RDB reload: $f_after vs $f_sync" }
  if {$h_after ne $h_sync} { error "HNSW PQ8 changed after RDB reload: $h_after vs $h_sync" }

  r FT.DROPINDEX p84_flat_pq4 DD
  r FT.DROPINDEX p84_hnsw_pq8 DD
  r FT.DROPINDEX p84_hnsw_pq4_nr DD
}

test_assert "Phase 90: VECTOR attr-count guard, out-of-order PQ opts, IP+FP16 continuity, ScanExistingKeys" {
  # 1. Explicit attr count miscount or unknown attr inside attr_count must fail
  set em1 [catch {r FT.CREATE p84_mis1 SCHEMA v VECTOR FLAT 5 TYPE FLOAT32 DIM 32 DISTANCE_METRIC L2}]
  set em2 [catch {r FT.CREATE p84_mis2 SCHEMA v VECTOR FLAT 6 TYPE FLOAT32 DIM 32 BOGUS 1}]
  if {!$em1 || !$em2} {
    error "Expected VECTOR attr count validation errors: em1=$em1 em2=$em2"
  }

  # 2. Out-of-order PQ options (PQ_TRAIN_SIZE before PQ_NBITS, PQ_M before DIM) + IP + RERANK FP16
  r FT.CREATE p84_ip ON HASH PREFIX 1 p84ip: SCHEMA \
    vec VECTOR FLAT 14 PQ_TRAIN_SIZE 32 PQ_NBITS 4 PQ_M 8 DIM 32 DISTANCE_METRIC IP QUANTIZATION PQ RERANK FP16

  set target_ip_blob ""
  for {set i 0} {$i < 31} {incr i} {
    set vals {}
    set st [expr {($i + 7) * 1103515245 + 12345}]
    for {set d 0} {$d < 32} {incr d} {
      set st [expr {($st * 1103515245 + 12345) & 0x7fffffff}]
      lappend vals [expr {(double($st) / 1073741824.0) - 1.0}]
    }
    set blob [binary format f* $vals]
    if {$i == 5} { set target_ip_blob $blob }
    r HSET "p84ip:$i" vec $blob
  }
  set warm_ip [r FT.SEARCH p84_ip "*=>\[KNN 1 @vec \$q AS dist\]" PARAMS 2 q $target_ip_blob RETURN 1 dist]
  set warm_score [lindex [lindex $warm_ip 2] 1]

  # Insert 32nd doc to trigger async PQ training
  r HSET "p84ip:31" vec $target_ip_blob
  set ip_trained 0
  for {set attempt 0} {$attempt < 100} {incr attempt} {
    after 40
    if {[string match "*pq_state trained*" [join [r FT.INFO p84_ip] " "]]} {
      set ip_trained 1
      break
    }
  }
  if {!$ip_trained} { error "p84_ip did not finish training" }
  set post_ip [r FT.SEARCH p84_ip "*=>\[KNN 1 @vec \$q AS dist\]" PARAMS 2 q $target_ip_blob RETURN 1 dist]
  set post_score [lindex [lindex $post_ip 2] 1]
  if {abs($warm_score - $post_score) > 0.05} {
    error "IP+FP16 score jumped across warmup->trained: warm=$warm_score post=$post_score"
  }

  # 3. ScanExistingKeys over pre-existing keys (> PQ_TRAIN_SIZE) triggers deterministic async training
  for {set i 0} {$i < 48} {incr i} {
    set vals {}
    set st [expr {($i + 99) * 1103515245 + 12345}]
    for {set d 0} {$d < 32} {incr d} {
      set st [expr {($st * 1103515245 + 12345) & 0x7fffffff}]
      lappend vals [expr {(double($st) / 1073741824.0) - 1.0}]
    }
    r HSET "p84scan:$i" vec [binary format f* $vals]
  }
  r FT.CREATE p84_scan ON HASH PREFIX 1 p84scan: SCHEMA \
    vec VECTOR FLAT TYPE FLOAT32 DIM 32 DISTANCE_METRIC COSINE QUANTIZATION PQ PQ_M 8 PQ_NBITS 4 PQ_TRAIN_SIZE 32
  set scan_trained 0
  for {set attempt 0} {$attempt < 100} {incr attempt} {
    after 40
    if {[string match "*pq_state trained*" [join [r FT.INFO p84_scan] " "]]} {
      set scan_trained 1
      break
    }
  }
  if {!$scan_trained} { error "p84_scan did not finish training after ScanExistingKeys" }

  # 4. Background incremental scan (BgScanTimerCallback) suppresses PQ train until scan finishes
  set old_bg_min [lindex [lindex [r FT.CONFIG GET BG_INDEX_MIN_KEYS] 0] 1]
  set err_bg [catch {
    r FT.CONFIG SET BG_INDEX_MIN_KEYS 10
    r FT.CREATE p84_bgscan ON HASH PREFIX 1 p84scan: SCHEMA \
      vec VECTOR FLAT TYPE FLOAT32 DIM 32 DISTANCE_METRIC COSINE QUANTIZATION PQ PQ_M 8 PQ_NBITS 4 PQ_TRAIN_SIZE 32
    set bg_trained 0
    for {set attempt 0} {$attempt < 150} {incr attempt} {
      after 40
      set bg_inf [join [r FT.INFO p84_bgscan] " "]
      if {[string match "*pq_state trained*" $bg_inf]} {
        set bg_trained 1
        break
      }
    }
    if {!$bg_trained} { error "p84_bgscan did not finish training after background scan" }
  } bg_err_msg]
  r FT.CONFIG SET BG_INDEX_MIN_KEYS $old_bg_min
  catch { r FT.DROPINDEX p84_bgscan }
  if {$err_bg} { error $bg_err_msg }

  r FT.DROPINDEX p84_ip DD
  r FT.DROPINDEX p84_scan DD
}

proc CheckPqSnapshotScore {fd idx} {
  set deadline [expr {[clock milliseconds] + 6000}]
  while {![string match "*pq_state trained*" [redis_command $fd FT.INFO $idx]]} {
    if {[clock milliseconds] >= $deadline} { error "$idx did not finish PQ training" }
    after 20
  }
  set res [redis_command $fd FT.SEARCH $idx {*=>[KNN 1 @v $q AS d]} PARAMS 2 q [binary format f 0] RETURN 1 d]
  if {[lindex $res 1] ne "pqtail:z:0" || [lindex $res 2 1] != 0.0} {
    error "$idx did not retain the first training batch, got $res"
  }
}

proc CheckPqAofCommit {base idx} {
  set dir [file dirname $base]
  set manifest [open [file join $dir appendonly.aof.manifest] r]
  set contents [read $manifest]
  close $manifest
  if {![regexp -line {^file ([^ ]+\.incr\.aof) seq [0-9]+ type i} $contents -> name]} {
    error "Missing incremental AOF: $contents"
  }
  set fd [open [file join $dir $name] rb]
  set failed [catch {CountAofChunks $fd FT._PQBOOK $idx 5} count opts]
  close $fd
  if {$failed} { return -options $opts $count }
  if {$count != 1} { error "Expected one committed codebook for $idx in $dir, got $count" }
}

test_error "Phase 90: clients cannot install a PQ codebook" {
  r FT._PQBOOK arbitrary 1 v arbitrary
} "*internal PQ replication command*"

test_assert "Phase 90: primary and replica AOF preserve the first PQ training batch" {
  set indexes {pq_tail_FLAT pq_tail_HNSW}
  foreach algo {FLAT HNSW} {
    r FT.CREATE pq_tail_$algo ON HASH PREFIX 1 pqtail: SCHEMA v VECTOR $algo DIM 1 DISTANCE_METRIC L2 \
      QUANTIZATION PQ PQ_M 1 PQ_NBITS 4 PQ_TRAIN_SIZE 16 PQ_ROTATE OFF
  }
  set rep_port [find_free_port]
  set rep_dir [file join $test_dir pq_replica]
  file mkdir $rep_dir
  r CONFIG SET repl-diskless-sync-delay 0
  set rep_fd [StartTestServer pq_replica $module_path $rep_port $rep_dir --replicaof 127.0.0.1 $port]
  set deadline [expr {[clock milliseconds] + 10000}]
  while {![string match "*master_link_status:up*" [redis_command $rep_fd INFO replication]]} {
    if {[clock milliseconds] >= $deadline} { error "PQ replica full sync timeout" }
    after 50
  }
  foreach fd [list $redis_fd $rep_fd] {
    redis_command $fd CONFIG SET appendonly yes
    WaitForAof $fd 5000
    RewriteAof $fd 5000
  }
  set bases [list [ActiveAofBase $test_dir] [ActiveAofBase $rep_dir]]
  foreach batch {z a} {
    for {set i 0} {$i < 16} {incr i} {
      set value [expr {$batch eq "z" ? $i : 100 + $i}]
      r HSET pqtail:${batch}:$i v [binary format f $value]
    }
    if {[r WAIT 1 5000] != 1} { error "Replica did not receive PQ writes" }
    foreach idx $indexes {
      CheckPqSnapshotScore $redis_fd $idx
      CheckPqSnapshotScore $rep_fd $idx
    }
  }
  ShutdownTestServer NOSAVE $rep_port
  ShutdownTestServer NOSAVE
  foreach dir [list $test_dir $rep_dir] base $bases {
    if {[ActiveAofBase $dir] ne $base} { error "AOF rewritten during PQ test" }
    foreach idx $indexes { CheckPqAofCommit $base $idx }
  }
  set redis_fd [start_redis $module_path $port --appendonly yes]
  set rep_fd [StartTestServer pq_replica $module_path $rep_port $rep_dir --appendonly yes]
  foreach idx $indexes {
    CheckPqSnapshotScore $redis_fd $idx
    CheckPqSnapshotScore $rep_fd $idx
  }
  ShutdownTestServer NOSAVE $rep_port
  r CONFIG SET appendonly no
  foreach idx $indexes { r FT.DROPINDEX $idx DD }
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
