// Clang libFuzzer target for gemini-graph GMGR binary codec (RDB & G.LOADCHUNK).
// Build: cmake -B build-fuzz -DCMAKE_CXX_COMPILER=clang++ -DENABLE_FUZZER=ON -DENABLE_ASAN=ON -DENABLE_UBSAN=ON
//        cmake --build build-fuzz --target graph_codec_fuzzer

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

#include "gemini_alloc.h"
#include "graph_algo.h"
#include "graph_codec.h"
#include "graph_store.h"
#include "graph_traversal.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace gemini_graph;

  std::string_view input(reinterpret_cast<const char*>(data), size);

  Graph g;
  if (DecodeGraph(input, &g) != GraphErr::kOk) return 0;

  GraphStats st = g.GetStats();
  if (st.edge_count != st.active_edge_count + st.expired_edge_count) {
    std::abort();
  }

  std::string reencoded;
  EncodeGraph(g, &reencoded);

  Graph roundtrip;
  if (DecodeGraph(reencoded, &roundtrip) != GraphErr::kOk) std::abort();

  uint8_t d1[16];
  uint8_t d2[16];
  ComputeCanonicalDigest(g, d1);
  ComputeCanonicalDigest(roundtrip, d2);
  if (std::memcmp(d1, d2, sizeof(d1)) != 0) std::abort();

  Graph* cloned = g.Clone();
  if (!cloned) std::abort();
  uint8_t d3[16];
  ComputeCanonicalDigest(*cloned, d3);
  cloned->~Graph();
  RMFree(cloned);
  if (std::memcmp(d1, d3, sizeof(d1)) != 0) std::abort();

  // Exercise traversal and PPR on the first active node if any exist.
  if (st.node_count > 0) {
    const auto& nodes = g.Nodes();
    for (NodeId id = 0; id < nodes.size(); ++id) {
      if (!nodes[id].alive) continue;
      SubgraphQuery sq;
      sq.seeds = {id};
      sq.max_depth = 2;
      sq.max_nodes = 32;
      sq.max_edges = 64;
      sq.dir = Direction::kBoth;
      (void)ExtractSubgraph(g, sq);

      PprQuery pq;
      pq.seeds = {{id, 1.0}};
      pq.dir = Direction::kBoth;
      pq.iterations = 4;
      pq.top_k = 8;
      (void)ComputePPR(g, pq);
      break;
    }
  }
  return 0;
}
