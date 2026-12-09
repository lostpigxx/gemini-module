#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "graph_store.h"
#include "graph_types.h"

namespace gemini_graph {

inline constexpr uint32_t kGraphCodecMagic = 0x52474D47u;  // "GMGR" little-endian
inline constexpr uint32_t kGraphCodecVersion = 1u;
inline constexpr size_t kDefaultAofChunkSize = 65536;

// Serialize an entire Graph into a compact binary stream (used by RDB & G.LOADCHUNK).
void EncodeGraph(const Graph& g, std::string* out);

// Deserialize a binary stream produced by EncodeGraph into a Graph.
GraphErr DecodeGraph(std::string_view data, Graph* out);

// Split encoded payload into chunks of at most max_chunk_bytes.
std::vector<std::string_view> SplitIntoChunks(std::string_view data, size_t max_chunk_bytes = kDefaultAofChunkSize);

// Representation-independent canonical 128-bit digest for Redis DEBUG DIGEST.
// Invariant to internal NodeId / EdgeId slot allocation order.
void ComputeCanonicalDigest(const Graph& g, uint8_t out_digest[16]);

}  // namespace gemini_graph
