#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "bitmap_simd.h"

namespace gemini_bitmap {

constexpr uint32_t kArrayMaxSize = 4096;
constexpr uint32_t kContainerMaxCard = 65536;
constexpr uint16_t kRunMaxBeforeNormalize = 2048;

enum class ContainerType : uint8_t {
  kArray = 0,
  kBitset = 1,
  kRun = 2,
};

// Closed interval [start, start + length] within [0, 65535].
struct Run16 {
  uint16_t start;
  uint16_t length;

  uint32_t End() const { return static_cast<uint32_t>(start) + static_cast<uint32_t>(length); }
  uint32_t Card() const { return static_cast<uint32_t>(length) + 1; }
};

struct ArrayContainer {
  uint16_t* data;
  uint16_t size;
  uint16_t capacity;
};

struct BitsetContainer {
  uint64_t words[kBitsetWords];
};
static_assert(sizeof(BitsetContainer) == kBitsetWords * sizeof(uint64_t),
              "BitsetContainer must stay exact 8 KiB for jemalloc size class parity");

struct RunContainer {
  Run16* runs;
  uint16_t n_runs;
  uint16_t capacity;
  uint32_t card;
};

// Owning handle to a single 16-bit Roaring container.
// Empty state is represented by ptr == nullptr.
// `bitset_card` lives in the 4-byte alignment gap after `type` so BitsetContainer
// remains an exact 8192-byte allocation while Container stays 16 bytes.
struct Container {
  ContainerType type = ContainerType::kArray;
  uint32_t bitset_card = 0;
  void* ptr = nullptr;

  Container() = default;
  Container(ContainerType t, void* p, uint32_t bcard = 0) : type(t), bitset_card(bcard), ptr(p) {}
  ~Container() { Destroy(); }

  Container(const Container&) = delete;
  Container& operator=(const Container&) = delete;

  Container(Container&& other) noexcept : type(other.type), bitset_card(other.bitset_card), ptr(other.ptr) {
    other.bitset_card = 0;
    other.ptr = nullptr;
  }
  Container& operator=(Container&& other) noexcept {
    if (this != &other) {
      Destroy();
      type = other.type;
      bitset_card = other.bitset_card;
      ptr = other.ptr;
      other.bitset_card = 0;
      other.ptr = nullptr;
    }
    return *this;
  }

  bool Empty() const { return ptr == nullptr; }
  void Destroy();
  Container Clone() const;

  // Release an owned BitsetContainer* for caller-managed buffer recycling.
  BitsetContainer* ReleaseBitset() {
    if (type != ContainerType::kBitset || !ptr) return nullptr;
    auto* bc = static_cast<BitsetContainer*>(ptr);
    ptr = nullptr;
    bitset_card = 0;
    return bc;
  }

  // Factory helpers
  static Container MakeSingle(uint16_t x);
  static Container MakeRange(uint16_t start, uint16_t end);
  static Container MakeArrayFromSorted(const uint16_t* vals, uint32_t count);
  static Container MakeBitsetFromWords(const uint64_t* words, uint32_t card);
  static Container MakeRunFromRuns(const Run16* runs, uint16_t n_runs, uint32_t card);

  // Accessors
  ArrayContainer* AsArray() const { return static_cast<ArrayContainer*>(ptr); }
  BitsetContainer* AsBitset() const { return static_cast<BitsetContainer*>(ptr); }
  RunContainer* AsRun() const { return static_cast<RunContainer*>(ptr); }

  // Point & range mutations (caller removes container from parent if Cardinality() == 0)
  bool Add(uint16_t x);
  bool Remove(uint16_t x);
  bool Flip(uint16_t x);  // Returns new bit value (true if now 1)
  uint32_t AddRange(uint16_t start, uint16_t end);
  uint32_t RemoveRange(uint16_t start, uint16_t end);
  int64_t FlipRange(uint16_t start, uint16_t end);  // Returns new_card - old_card

  // Queries
  bool Contains(uint16_t x) const;
  uint32_t Cardinality() const;
  uint32_t RangeCardinality(uint16_t start, uint16_t end) const;
  uint16_t Min() const;
  uint16_t Max() const;
  uint32_t Rank(uint16_t x) const;
  uint16_t Select(uint32_t rank) const;
  bool Next(uint16_t x, uint16_t* out) const;
  bool Prev(uint16_t x, uint16_t* out) const;

  // Extract set bits in [start, end] (ascending or descending) with skip/limit.
  // Decrements *skip for skipped elements, appends up to limit elements to *out (with base added).
  void CollectRange(uint16_t start, uint16_t end, uint64_t base, bool rev,
                    uint64_t* skip, uint64_t limit, std::vector<uint64_t>* out) const;

  // Optimize representation (Array <-> Bitset <-> Run) & shrink capacity.
  // Returns true if representation or allocated capacity changed.
  bool Optimize();
  // Enforce canonical container invariants after decoding (e.g. Run <= 2048 runs, Bitset > 4096 card).
  void Normalize();
  size_t MemoryUsage() const;

  // Conversions
  void ConvertToBitset();
  void ConvertToArray();
  void ConvertToRun();
};
static_assert(sizeof(Container) == 16, "Container must stay 16 bytes with inline bitset_card");

// Binary container set operations (returning new Container, may be Empty()).
Container ContainerAnd(const Container& a, const Container& b);
Container ContainerAndReuse(const Container& a, const Container& b, BitsetContainer** reusable_bc);
Container ContainerOr(const Container& a, const Container& b);
Container ContainerXor(const Container& a, const Container& b);
Container ContainerAndNot(const Container& a, const Container& b);
void FreeRecycledBitset(BitsetContainer* bc);

// Zero-materialization analytics.
uint32_t ContainerAndCard(const Container& a, const Container& b);
uint32_t ContainerOrCard(const Container& a, const Container& b);
uint32_t ContainerXorCard(const Container& a, const Container& b);
uint32_t ContainerAndNotCard(const Container& a, const Container& b);
bool ContainerIntersects(const Container& a, const Container& b);
bool ContainerIsSubset(const Container& a, const Container& b);

// Helper: extract all elements of container into a sorted uint16_t buffer (must hold Cardinality()).
void ContainerToSortedArray(const Container& c, uint16_t* out);

// Helpers: combine a container into or query against a 1024-word bitset workspace.
void ContainerOrIntoBitset(const Container& c, uint64_t* words);
void ContainerXorIntoBitset(const Container& c, uint64_t* words);
void ContainerAndIntoBitset(const Container& c, uint64_t* words);
void ContainerAndNotIntoBitset(const Container& c, uint64_t* words);
uint32_t ContainerAndBitsetCard(const Container& c, const uint64_t* words);

}  // namespace gemini_bitmap
