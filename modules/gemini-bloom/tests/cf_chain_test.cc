#include <gtest/gtest.h>
#include "cf_chain.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <new>
#include <string>
#include <utility>
#include <vector>

static std::span<const std::byte> ToSpan(const std::string& s) {
  return {reinterpret_cast<const std::byte*>(s.data()), s.size()};
}

TEST(CuckooChainTest, ConstructAndDestruct) {
  auto* mem = static_cast<CuckooChain*>(malloc(sizeof(CuckooChain)));
  new (mem) CuckooChain(1024, 2, 20, 2, 32);
  EXPECT_TRUE(mem->IsValid());
  EXPECT_EQ(mem->NumLayers(), 1u);
  EXPECT_EQ(mem->TotalItems(), 0u);
  EXPECT_EQ(mem->BucketSize(), 2u);
  EXPECT_EQ(mem->Expansion(), 2u);
  EXPECT_EQ(mem->MaxIterations(), 20u);
  EXPECT_EQ(mem->MaxExpansions(), 32u);
  EXPECT_GT(mem->TotalBuckets(), 0u);
  mem->~CuckooChain();
  free(mem);
}

TEST(CuckooChainTest, AddAndContains) {
  auto* mem = static_cast<CuckooChain*>(malloc(sizeof(CuckooChain)));
  new (mem) CuckooChain(1024, 2, 20, 2, 32);

  auto r1 = mem->Add(ToSpan(std::string("hello")));
  ASSERT_TRUE(r1.has_value());
  EXPECT_TRUE(*r1);
  EXPECT_TRUE(mem->Contains(ToSpan(std::string("hello"))));
  EXPECT_EQ(mem->TotalItems(), 1u);

  mem->~CuckooChain();
  free(mem);
}

TEST(CuckooChainTest, NoFalseNegatives) {
  auto* mem = static_cast<CuckooChain*>(malloc(sizeof(CuckooChain)));
  new (mem) CuckooChain(5000, 4, 500, 2, 32);

  std::vector<std::string> items;
  for (int i = 0; i < 5000; i++) items.push_back("item_" + std::to_string(i));
  for (const auto& item : items) mem->Add(ToSpan(item));
  for (const auto& item : items) {
    EXPECT_TRUE(mem->Contains(ToSpan(item))) << "False negative for " << item;
  }

  mem->~CuckooChain();
  free(mem);
}

TEST(CuckooChainTest, AutoExpansion) {
  auto* mem = static_cast<CuckooChain*>(malloc(sizeof(CuckooChain)));
  new (mem) CuckooChain(64, 2, 20, 2, 32);

  for (int i = 0; i < 500; i++) {
    auto item = "expand_" + std::to_string(i);
    mem->Add(ToSpan(item));
  }
  EXPECT_GT(mem->NumLayers(), 1u);

  for (int i = 0; i < 500; i++) {
    auto item = "expand_" + std::to_string(i);
    EXPECT_TRUE(mem->Contains(ToSpan(item)));
  }

  mem->~CuckooChain();
  free(mem);
}

TEST(CuckooChainTest, ExpansionZeroRejectsOverflow) {
  auto* mem = static_cast<CuckooChain*>(malloc(sizeof(CuckooChain)));
  new (mem) CuckooChain(16, 1, 10, 0, 32);

  bool sawFull = false;
  for (int i = 0; i < 200; i++) {
    auto item = "fixed_" + std::to_string(i);
    auto result = mem->Add(ToSpan(item));
    if (!result.has_value()) {
      sawFull = true;
      break;
    }
  }
  EXPECT_TRUE(sawFull);
  EXPECT_EQ(mem->NumLayers(), 1u);

  mem->~CuckooChain();
  free(mem);
}

TEST(CuckooChainTest, MaxExpansionsReachedReturnsNullopt) {
  auto* mem = static_cast<CuckooChain*>(malloc(sizeof(CuckooChain)));
  new (mem) CuckooChain(4, 1, 10, 2, 2);

  bool sawFull = false;
  for (int i = 0; i < 1000; i++) {
    auto item = "maxexp_" + std::to_string(i);
    auto result = mem->Add(ToSpan(item));
    if (!result.has_value()) {
      sawFull = true;
      break;
    }
  }
  EXPECT_TRUE(sawFull);
  EXPECT_LE(mem->NumLayers(), 2u);

  mem->~CuckooChain();
  free(mem);
}

TEST(CuckooChainTest, DeleteSingleOccurrence) {
  auto* mem = static_cast<CuckooChain*>(malloc(sizeof(CuckooChain)));
  new (mem) CuckooChain(1024, 2, 20, 2, 32);

  auto item = std::string("deleteme");
  ASSERT_TRUE(mem->Add(ToSpan(item)).has_value());
  EXPECT_TRUE(mem->Contains(ToSpan(item)));

  EXPECT_TRUE(mem->Delete(ToSpan(item)));
  EXPECT_FALSE(mem->Contains(ToSpan(item)));
  EXPECT_EQ(mem->TotalDeleted(), 1u);

  EXPECT_FALSE(mem->Delete(ToSpan(item)));

  mem->~CuckooChain();
  free(mem);
}

TEST(CuckooChainTest, CountSumsAcrossLayers) {
  auto* mem = static_cast<CuckooChain*>(malloc(sizeof(CuckooChain)));
  new (mem) CuckooChain(64, 2, 20, 1, 32);

  auto item = std::string("counted");
  for (int i = 0; i < 3; i++) {
    ASSERT_TRUE(mem->Add(ToSpan(item)).has_value());
  }
  EXPECT_EQ(mem->Count(ToSpan(item)), 3u);

  mem->~CuckooChain();
  free(mem);
}

TEST(CuckooChainTest, MoveAssignmentTransfersOwnership) {
  auto* leftMem = static_cast<CuckooChain*>(malloc(sizeof(CuckooChain)));
  auto* rightMem = static_cast<CuckooChain*>(malloc(sizeof(CuckooChain)));
  new (leftMem) CuckooChain(16, 2, 20, 2, 32);
  new (rightMem) CuckooChain(32, 4, 20, 4, 32);

  rightMem->Add(ToSpan(std::string("moved")));
  *leftMem = std::move(*rightMem);

  EXPECT_TRUE(leftMem->Contains(ToSpan(std::string("moved"))));
  EXPECT_EQ(leftMem->BucketSize(), 4u);
  EXPECT_EQ(leftMem->Expansion(), 4u);
  EXPECT_EQ(leftMem->TotalItems(), 1u);
  EXPECT_FALSE(rightMem->IsValid());

  leftMem->~CuckooChain();
  rightMem->~CuckooChain();
  free(leftMem);
  free(rightMem);
}

// Bug regression: SetLayer must use placement new on calloc'd memory.
// FromRdbShell allocates the layers array with calloc (zero-filled), then
// SetLayer assigns into those slots one at a time. Without placement new,
// this is UB — mirrors ScalingBloomTest.FromRdbShellSetLayer.
TEST(CuckooChainTest, FromRdbShellSetLayer) {
  auto* orig = static_cast<CuckooChain*>(malloc(sizeof(CuckooChain)));
  new (orig) CuckooChain(64, 2, 20, 2, 32);

  std::vector<std::string> items;
  for (int i = 0; i < 300; i++) {
    auto item = "shell_" + std::to_string(i);
    if (orig->Add(ToSpan(item)).has_value()) items.push_back(item);
  }
  ASSERT_GT(orig->NumLayers(), 1u);

  CuckooChain::RdbShell shell{
    orig->TotalItems(), orig->TotalDeleted(), static_cast<uint32_t>(orig->NumLayers()),
    orig->BucketSize(), orig->MaxIterations(), orig->Expansion(), orig->MaxExpansions(),
  };
  auto* rebuilt = CuckooChain::FromRdbShell(shell);
  ASSERT_NE(rebuilt, nullptr);

  for (size_t i = 0; i < orig->NumLayers(); i++) {
    auto& src = orig->Layers()[i];
    auto layer = CuckooFilter::Create(src.cuckoo.NumBuckets(), src.cuckoo.BucketSize(),
                                       src.cuckoo.MaxIterations());
    ASSERT_TRUE(layer.has_value());
    std::memcpy(layer->GetBucketArray(), src.cuckoo.GetBucketArray(), src.cuckoo.GetDataSize());
    layer->RecountItems();
    rebuilt->SetLayer(i, CfFilterLayer{std::move(*layer)});
  }

  for (const auto& item : items) {
    EXPECT_TRUE(rebuilt->Contains(ToSpan(item)))
      << "False negative after FromRdbShell+SetLayer: " << item;
  }

  orig->~CuckooChain();
  free(orig);
  rebuilt->~CuckooChain();
  free(rebuilt);
}

// Bug regression: AppendLayer must safely move CfFilterLayer objects during
// array growth instead of relying on realloc for a non-trivial type —
// mirrors ScalingBloomTest.AppendLayerSafeRelocation.
TEST(CuckooChainTest, AppendLayerSafeRelocation) {
  auto* mem = static_cast<CuckooChain*>(malloc(sizeof(CuckooChain)));
  new (mem) CuckooChain(16, 2, 20, 2, 1024);

  std::vector<std::string> items;
  for (int i = 0; i < 2000; i++) {
    auto item = "reloc_" + std::to_string(i);
    auto result = mem->Add(ToSpan(item));
    if (!result.has_value()) break;
    items.push_back(std::move(item));
  }
  EXPECT_GT(mem->NumLayers(), 4u);

  for (const auto& item : items) {
    EXPECT_TRUE(mem->Contains(ToSpan(item))) << "False negative after layer relocation: " << item;
  }

  mem->~CuckooChain();
  free(mem);
}

TEST(CuckooChainTest, LoadingStateLifecycle) {
  auto* mem = static_cast<CuckooChain*>(malloc(sizeof(CuckooChain)));
  new (mem) CuckooChain(64, 2, 20, 2, 32);

  EXPECT_FALSE(mem->IsLoading());
  mem->SetLoading();
  EXPECT_TRUE(mem->IsLoading());
  EXPECT_EQ(mem->ChunksLoaded(), 0u);
  mem->IncrementChunksLoaded();
  mem->IncrementChunksLoaded();
  EXPECT_EQ(mem->ChunksLoaded(), 2u);
  mem->ClearLoading();
  EXPECT_FALSE(mem->IsLoading());
  EXPECT_EQ(mem->ChunksLoaded(), 0u);

  mem->~CuckooChain();
  free(mem);
}

TEST(CuckooChainTest, BytesUsedAccumulates) {
  auto* mem = static_cast<CuckooChain*>(malloc(sizeof(CuckooChain)));
  new (mem) CuckooChain(64, 2, 20, 2, 32);

  uint64_t initial = mem->BytesUsed();
  EXPECT_GT(initial, sizeof(CuckooChain));

  for (int i = 0; i < 500; i++) {
    auto item = "grow_" + std::to_string(i);
    mem->Add(ToSpan(item));
  }
  EXPECT_GT(mem->NumLayers(), 1u);
  EXPECT_GT(mem->BytesUsed(), initial);

  mem->~CuckooChain();
  free(mem);
}

// --- CuckooChain::Clone ---

TEST(CuckooChainTest, CloneProducesIndependentFilter) {
  auto* mem = static_cast<CuckooChain*>(malloc(sizeof(CuckooChain)));
  new (mem) CuckooChain(64, 2, 20, 2, 32);

  std::vector<std::string> items;
  for (int i = 0; i < 500; i++) {
    auto item = "clone_" + std::to_string(i);
    if (mem->Add(ToSpan(item)).has_value()) items.push_back(item);
  }
  ASSERT_GT(mem->NumLayers(), 1u);

  auto* clone = mem->Clone();
  ASSERT_NE(clone, nullptr);
  EXPECT_EQ(clone->NumLayers(), mem->NumLayers());
  EXPECT_EQ(clone->TotalItems(), mem->TotalItems());
  EXPECT_EQ(clone->Expansion(), mem->Expansion());
  EXPECT_EQ(clone->BucketSize(), mem->BucketSize());

  for (const auto& item : items) {
    EXPECT_TRUE(clone->Contains(ToSpan(item))) << "False negative in clone for " << item;
  }

  auto extra = std::string("after_clone");
  mem->Add(ToSpan(extra));
  EXPECT_TRUE(mem->Contains(ToSpan(extra)));
  EXPECT_FALSE(clone->Contains(ToSpan(extra)));
  EXPECT_NE(clone->TotalItems(), mem->TotalItems());

  mem->~CuckooChain();
  free(mem);
  clone->~CuckooChain();
  free(clone);
}

TEST(CuckooChainTest, CloneOfEmptyFilter) {
  auto* mem = static_cast<CuckooChain*>(malloc(sizeof(CuckooChain)));
  new (mem) CuckooChain(1024, 2, 20, 2, 32);

  auto* clone = mem->Clone();
  ASSERT_NE(clone, nullptr);
  EXPECT_EQ(clone->TotalItems(), 0u);
  EXPECT_EQ(clone->NumLayers(), 1u);

  mem->~CuckooChain();
  free(mem);
  clone->~CuckooChain();
  free(clone);
}

TEST(CuckooChainTest, NonPowerOfTwoExpansionSucceeds) {
  // expansion=3 previously produced non-power-of-two nextBuckets and failed.
  CuckooChain chain(64, 2, 20, 3, 8);
  ASSERT_TRUE(chain.IsValid());
  for (int i = 0; i < 300; i++) {
    std::string item = "exp3_" + std::to_string(i);
    ASSERT_TRUE(chain.Add(ToSpan(item)).has_value());
  }
  EXPECT_GT(chain.NumLayers(), 1u);
  for (int i = 0; i < 300; i++) {
    std::string item = "exp3_" + std::to_string(i);
    EXPECT_TRUE(chain.Contains(ToSpan(item)));
  }
}

TEST(CuckooChainTest, RejectsLayerExceedingMemoryCap) {
  auto tooBig = CuckooFilter::Create(1ULL << 25, 32, 20);  // 2 GiB > 1 GiB
  EXPECT_FALSE(tooBig.has_value());
}

TEST(CuckooChainTest, RejectsInvalidMaxExpansions) {
  CuckooChain zeroMax(4, 1, 10, 1, 0);
  EXPECT_FALSE(zeroMax.IsValid());

  CuckooChain overMax(4, 1, 10, 1, kCfMaxLayers + 1);
  EXPECT_FALSE(overMax.IsValid());
}

TEST(CuckooChainTest, ExpandsToMaxLayersAndRejectsNextWithoutMutation) {
  CuckooChain chain(1, 1, 20, 1, kCfMaxLayers);
  ASSERT_TRUE(chain.IsValid());
  auto item = std::string("same");
  for (uint32_t i = 0; i < kCfMaxLayers; i++) {
    ASSERT_TRUE(chain.Add(ToSpan(item)).has_value()) << "failed at layer " << i;
  }
  EXPECT_EQ(chain.NumLayers(), kCfMaxLayers);
  EXPECT_EQ(chain.TotalItems(), kCfMaxLayers);

  // Next insert exceeds kCfMaxLayers and must leave chain state unmodified.
  EXPECT_FALSE(chain.Add(ToSpan(item)).has_value());
  EXPECT_EQ(chain.NumLayers(), kCfMaxLayers);
  EXPECT_EQ(chain.TotalItems(), kCfMaxLayers);
  EXPECT_EQ(chain.Count(ToSpan(item)), kCfMaxLayers);
}

// 16-bit equivalent of Q1 B2: 57 and 141 share a fingerprint, but their two-bucket paths are disjoint.
TEST(CuckooChainTest, LegalDeletePreservesCrossLayerCollision) {
  const std::string items[] = {"57", "141"};
  ASSERT_EQ(CfFingerprint(ToSpan(items[0])), CfFingerprint(ToSpan(items[1])));
  for (int first : {0, 1}) {
    for (int victim : {0, 1}) {
      for (uint32_t bucketSize : {1u, 2u}) {
        SCOPED_TRACE(::testing::Message() << first << '/' << victim << '/' << bucketSize);
        CuckooChain chain(bucketSize, bucketSize, 20, 2, 32);
        ASSERT_TRUE(chain.Add(ToSpan(items[first])).has_value());
        ASSERT_TRUE(chain.Add(ToSpan(items[1 - first])).has_value());
        ASSERT_EQ(chain.NumLayers(), bucketSize == 1 ? 2u : 1u);
        ASSERT_TRUE(chain.Delete(ToSpan(items[victim])));
        EXPECT_TRUE(chain.Contains(ToSpan(items[1 - victim])));
        EXPECT_EQ(chain.Count(ToSpan(items[1 - victim])), 1u);
        EXPECT_EQ(chain.TotalItems(), 2u);
        EXPECT_EQ(chain.TotalDeleted(), 1u);
        EXPECT_TRUE(chain.HasConsistentItemCount());
      }
    }
  }
}

TEST(CuckooChainTest, EveryLegalOrderPreservesDuplicateMultiplicity) {
  // Exercise equal and increasing layer sizes, including rounded expansion.
  // Replay every insertion/deletion order for three copies of each value.
  const std::string items[] = {"57", "141"};
  for (uint32_t expansion : {1u, 2u, 3u}) {
    std::string inserts = "000111";
    do {
      std::string deletes = "000111";
      do {
        SCOPED_TRACE(::testing::Message() << expansion << '/' << inserts << '/' << deletes);
        CuckooChain chain(1, 1, 20, expansion, 6);
        uint64_t live[2] = {};
        for (char id : inserts) {
          ASSERT_TRUE(chain.Add(ToSpan(items[id - '0'])).has_value());
          ++live[id - '0'];
        }
        ASSERT_GE(chain.NumLayers(), 3u);
        for (char id : deletes) {
          ASSERT_TRUE(chain.Delete(ToSpan(items[id - '0'])));
          --live[id - '0'];
          ASSERT_TRUE(chain.HasConsistentItemCount());
          ASSERT_EQ(chain.TotalItems(), inserts.size());
          ASSERT_EQ(chain.TotalDeleted(), inserts.size() - live[0] - live[1]);
          for (int i : {0, 1}) {
            if (live[i]) {
              ASSERT_TRUE(chain.Contains(ToSpan(items[i])));
            }
            ASSERT_GE(chain.Count(ToSpan(items[i])), live[i]);
          }
        }
        for (const auto& item : items) ASSERT_EQ(chain.Count(ToSpan(item)), 0u);
      } while (std::next_permutation(deletes.begin(), deletes.end()));
    } while (std::next_permutation(inserts.begin(), inserts.end()));
  }
}

TEST(CuckooChainTest, RejectedCollisionContributesNoOccurrence) {
  CuckooChain chain(1, 1, 20, 2, 2);
  ASSERT_TRUE(chain.Add(ToSpan("57")).has_value());
  ASSERT_TRUE(chain.Add(ToSpan("141")).has_value());
  ASSERT_FALSE(chain.Add(ToSpan("141")).has_value());
  ASSERT_EQ(chain.TotalItems(), 2u);
  ASSERT_TRUE(chain.Delete(ToSpan("141")));
  EXPECT_TRUE(chain.Contains(ToSpan("57")));
  EXPECT_EQ(chain.Count(ToSpan("57")), 1u);
  ASSERT_TRUE(chain.Add(ToSpan("141")).has_value());
  ASSERT_TRUE(chain.Delete(ToSpan("57")));
  EXPECT_EQ(chain.Count(ToSpan("141")), 1u);
  EXPECT_EQ(chain.TotalItems(), 3u);
  EXPECT_EQ(chain.TotalDeleted(), 2u);
  EXPECT_TRUE(chain.HasConsistentItemCount());
}

// These pairs gave byte-identical v1 snapshots despite differing multiplicities.
TEST(CuckooChainTest, DistinguishesOneFromFiveForBothV1CollisionPairs) {
  auto check = [](int target, std::initializer_list<int> sequence, uint64_t expected) {
    CuckooChain chain(16384, 4, 20, 2, 32);
    const std::string prefix = "p:20261230:";
    for (int id : sequence) ASSERT_TRUE(chain.Add(ToSpan(prefix + std::to_string(id))).has_value());
    const std::string item = prefix + std::to_string(target);
    EXPECT_EQ(chain.Count(ToSpan(item)), expected) << target;
    ASSERT_TRUE(chain.Delete(ToSpan(item)));
    EXPECT_EQ(chain.Count(ToSpan(item)), expected - 1) << target;
  };
  check(490, {490, 815, 815, 815, 815}, 1);
  check(490, {490, 490, 490, 490, 490}, 5);
  check(9824, {490, 815, 490, 815, 8874, 8874, 8874, 9824}, 1);
  check(9824, {8874, 8874, 8874, 9824, 9824, 9824, 9824, 9824}, 5);
}

TEST(CuckooChainTest, AdditionalSeedsMeetQ1GrowPositiveBudget) {
  // Independent multiset: each p:seed:i is inserted once, and i < 1024 twice.
  // Include all 100 follow-up seeds, six of which exceeded the v1 budget.
  std::array<size_t, 4> maxima{};
  for (int seed = 20261232; seed <= 20261331; ++seed) {
    SCOPED_TRACE(seed);
    CuckooChain chain(16384, 4, 20, 2, 32);
    std::vector<std::string> items;
    const std::string prefix = "p:" + std::to_string(seed) + ":";
    for (int i = 0; i < 19456; ++i) items.push_back(prefix + std::to_string(i));
    for (size_t i = 0; i < 20480; ++i) {
      const auto id = i < 8192 ? i : (i < 9216 ? i - 8192 : i - 1024);
      ASSERT_TRUE(chain.Add(ToSpan(items[id])).has_value());
    }
    ASSERT_EQ(chain.NumLayers(), 2u);
    ASSERT_EQ(chain.TotalItems(), 20480u);
    size_t aboveOne = 0;
    uint64_t maxError = 0;
    for (size_t i = 0; i < items.size(); ++i) {
      const uint64_t exact = i < 1024 ? 2 : 1;
      const auto item = ToSpan(items[i]);
      ASSERT_TRUE(chain.Contains(item)) << items[i];
      const uint64_t count = chain.Count(item);
      ASSERT_GE(count, exact) << items[i];
      ASSERT_LE(count - exact, 3u) << items[i];
      maxError = std::max(maxError, count - exact);
      if (count - exact > 1) ++aboveOne;
    }
    ASSERT_LE(100 * aboveOne, items.size());
    ++maxima[maxError];
  }
  for (size_t i = 0; i < maxima.size(); ++i) {
    RecordProperty("seedsWithMaxError" + std::to_string(i), static_cast<int>(maxima[i]));
  }
}
