#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "crdt_object.h"
#include "crdt_types.h"

namespace gemini_crdt {

inline constexpr uint8_t kCodecVersion = 2;

enum class EncKind : uint8_t {
  kState = 0,    // RDB and CRDT.LOADCHUNK
  kDelta = 1,    // CRDT.DELTA / CRDT.MERGE
  kContext = 2,  // CRDT.CONTEXT, CRDT.DELTA CONTEXT, CRDT.GC FLOOR, CRDT.MERGE reply
};

inline constexpr uint8_t kFlagFull = 0x01;

// Canonical encodings (design section 6). The same object always encodes to the same bytes.
void EncodeState(const CrdtObject& obj, std::string* out);
void EncodeDelta(const Delta& delta, std::string* out);
void EncodeContext(const WriterTable& tables, const CausalContext& ctx, std::string* out, uint64_t write_gen = 0,
                   uint64_t folded_gen = 0);

// Decoders validate every rule of design section 6.4 and leave `out` unspecified on error.
CrdtErr DecodeState(std::string_view data, CrdtObject* out);
CrdtErr DecodeDelta(std::string_view data, Delta* out);
CrdtErr DecodeContext(std::string_view data, ContextMsg* out);

// 128-bit FNV-1a + SplitMix64 digest (same mixing as the other modules).
void Digest128(std::string_view data, uint8_t out[16]);
// Digest of the STATE encoding: covers every persisted field, including the binding.
void StateDigest(const CrdtObject& obj, uint8_t out[16]);
// Convergence digest (CRDT.INFO state_digest): type, context, dot store, counter slots and offsets.
std::string ConvergenceDigestHex(const CrdtState& st);
// Key-name binding: first 8 bytes of the digest over varint(db) || key.
uint64_t KeyBinding(int64_t db, std::string_view key);

std::vector<std::string> SplitIntoChunks(std::string_view payload, size_t chunk_size);

// Varint helpers (exposed for tests).
void AppendVarint(std::string* out, uint64_t v);

}  // namespace gemini_crdt
