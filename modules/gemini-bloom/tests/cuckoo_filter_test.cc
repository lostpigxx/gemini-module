#include <gtest/gtest.h>
#include "cuckoo_filter.h"
#include "murmur2.h"

#include <cstring>
#include <string>
#include <vector>

static std::span<const std::byte> ToSpan(const std::string& s) {
  return {reinterpret_cast<const std::byte*>(s.data()), s.size()};
}

// --- Fingerprint / candidate-bucket derivation ---

TEST(CfHashTest, FingerprintNeverZero) {
  for (int i = 0; i < 10000; i++) {
    auto item = "fp_" + std::to_string(i);
    const auto fp = static_cast<CfTag>(MurmurHash2(item.data(), static_cast<int>(item.size()), 0xd2f4e5c1u));
    EXPECT_EQ(CfFingerprint(ToSpan(item)), fp == 0 ? 1u : fp);
    EXPECT_EQ(CfHashItem(ToSpan(item)).fp, CfFingerprint(ToSpan(item)));
  }
}

TEST(CfHashTest, FingerprintDeterministic) {
  auto item = std::string("deterministic");
  EXPECT_EQ(CfFingerprint(ToSpan(item)), CfFingerprint(ToSpan(item)));
}

TEST(CfHashTest, AltIndexIsInvolutive) {
  constexpr uint64_t numBuckets = 1024;
  for (int i = 0; i < 10000; i++) {
    auto item = "alt_" + std::to_string(i);
    CfTag fp = CfFingerprint(ToSpan(item));
    uint64_t i1 = CfIndexOf(ToSpan(item), numBuckets);
    uint64_t i2 = CfAltIndex(i1, fp, numBuckets);
    EXPECT_EQ(CfAltIndex(i2, fp, numBuckets), i1)
      << "AltIndex must be involutive for item " << item;
    EXPECT_LT(i1, numBuckets);
    EXPECT_LT(i2, numBuckets);
  }
}

// --- Create ---

TEST(CuckooFilterTest, CreateRejectsNonPowerOfTwoBuckets) {
  EXPECT_FALSE(CuckooFilter::Create(100, 2, 20).has_value());
  EXPECT_TRUE(CuckooFilter::Create(128, 2, 20).has_value());
}

TEST(CuckooFilterTest, CreateRejectsInvalidParameters) {
  EXPECT_FALSE(CuckooFilter::Create(0, 2, 20).has_value());
  EXPECT_FALSE(CuckooFilter::Create(128, 0, 20).has_value());
  EXPECT_FALSE(CuckooFilter::Create(128, 2, 0).has_value());
  EXPECT_FALSE(CuckooFilter::Create(1ULL << 40, 2, 20).has_value());
  EXPECT_FALSE(CuckooFilter::Create(128, kCfMaxBucketSize + 1, 20).has_value());
  EXPECT_FALSE(CuckooFilter::Create(128, 2, kCfMaxIterations + 1).has_value());
}

TEST(CuckooFilterTest, CreateRAII) {
  auto filter = CuckooFilter::Create(128, 2, 20);
  ASSERT_TRUE(filter.has_value());
  EXPECT_EQ(filter->NumBuckets(), 128u);
  EXPECT_EQ(filter->BucketSize(), 2u);
  EXPECT_EQ(filter->MaxIterations(), 20u);
  EXPECT_EQ(filter->NumItems(), 0u);
  EXPECT_NE(filter->GetBucketArray(), nullptr);
  EXPECT_EQ(filter->GetDataSize(), 512u);
}

TEST(CuckooFilterTest, MoveSemantics) {
  auto filter = CuckooFilter::Create(128, 2, 20);
  ASSERT_TRUE(filter.has_value());

  CuckooFilter moved = std::move(*filter);
  EXPECT_NE(moved.GetBucketArray(), nullptr);
  EXPECT_EQ(filter->GetBucketArray(), nullptr);
}

// --- Insert / Contains ---

TEST(CuckooFilterTest, InsertAndContains) {
  auto filter = CuckooFilter::Create(128, 2, 20);
  ASSERT_TRUE(filter.has_value());

  auto item = std::string("hello");
  auto r1 = filter->Insert(ToSpan(item));
  ASSERT_TRUE(r1.has_value());
  EXPECT_TRUE(*r1);
  EXPECT_TRUE(filter->Contains(ToSpan(item)));
  EXPECT_EQ(filter->NumItems(), 1u);
}

TEST(CuckooFilterTest, ContainsFalseForAbsentItem) {
  auto filter = CuckooFilter::Create(128, 2, 20);
  ASSERT_TRUE(filter.has_value());
  filter->Insert(ToSpan(std::string("present")));
  EXPECT_FALSE(filter->Contains(ToSpan(std::string("absent"))));
}

TEST(CuckooFilterTest, NoFalseNegatives) {
  auto filter = CuckooFilter::Create(1024, 4, 500);
  ASSERT_TRUE(filter.has_value());

  std::vector<std::string> items;
  for (int i = 0; i < 2000; i++) {
    auto item = "item_" + std::to_string(i);
    auto result = filter->Insert(ToSpan(item));
    if (!result.has_value()) break;
    items.push_back(item);
  }
  EXPECT_GT(items.size(), 0u);

  for (const auto& item : items) {
    EXPECT_TRUE(filter->Contains(ToSpan(item))) << "False negative for " << item;
  }
}

TEST(CuckooFilterTest, FullFilterReturnsNullopt) {
  auto filter = CuckooFilter::Create(4, 1, 10);
  ASSERT_TRUE(filter.has_value());

  int inserted = 0;
  bool sawFull = false;
  for (int i = 0; i < 100; i++) {
    auto item = "full_" + std::to_string(i);
    auto result = filter->Insert(ToSpan(item));
    if (!result.has_value()) {
      sawFull = true;
      break;
    }
    inserted++;
  }
  EXPECT_TRUE(sawFull) << "Expected filter to eventually report full";
  EXPECT_LE(inserted, 4 * 1);
}

// --- Delete ---

TEST(CuckooFilterTest, DeleteThenContainsIsFalse) {
  auto filter = CuckooFilter::Create(128, 2, 20);
  ASSERT_TRUE(filter.has_value());

  auto item = std::string("deleteme");
  ASSERT_TRUE(filter->Insert(ToSpan(item)).has_value());
  EXPECT_TRUE(filter->Contains(ToSpan(item)));

  EXPECT_TRUE(filter->Delete(ToSpan(item)));
  EXPECT_FALSE(filter->Contains(ToSpan(item)));
  EXPECT_EQ(filter->NumItems(), 0u);
}

TEST(CuckooFilterTest, DeleteAbsentItemReturnsFalse) {
  auto filter = CuckooFilter::Create(128, 2, 20);
  ASSERT_TRUE(filter.has_value());
  EXPECT_FALSE(filter->Delete(ToSpan(std::string("never_inserted"))));
}

TEST(CuckooFilterTest, DeleteOneOfDuplicatesKeepsOthers) {
  auto filter = CuckooFilter::Create(128, 4, 20);
  ASSERT_TRUE(filter.has_value());

  auto item = std::string("dup");
  ASSERT_TRUE(filter->Insert(ToSpan(item)).has_value());
  ASSERT_TRUE(filter->Insert(ToSpan(item)).has_value());
  EXPECT_EQ(filter->Count(ToSpan(item)), 2u);

  EXPECT_TRUE(filter->Delete(ToSpan(item)));
  EXPECT_EQ(filter->Count(ToSpan(item)), 1u);
  EXPECT_TRUE(filter->Contains(ToSpan(item)));
}

// --- Count ---

TEST(CuckooFilterTest, CountReflectsInsertions) {
  auto filter = CuckooFilter::Create(128, 4, 20);
  ASSERT_TRUE(filter.has_value());

  auto item = std::string("counted");
  EXPECT_EQ(filter->Count(ToSpan(item)), 0u);
  filter->Insert(ToSpan(item));
  EXPECT_EQ(filter->Count(ToSpan(item)), 1u);
  filter->Insert(ToSpan(item));
  EXPECT_EQ(filter->Count(ToSpan(item)), 2u);
}

// --- RecountItems ---

TEST(CuckooFilterTest, RecountItemsMatchesNonEmptySlots) {
  auto filter = CuckooFilter::Create(128, 2, 20);
  ASSERT_TRUE(filter.has_value());

  for (int i = 0; i < 50; i++) {
    filter->Insert(ToSpan("recount_" + std::to_string(i)));
  }
  uint64_t before = filter->NumItems();

  // Simulate a raw memcpy-based restore that bypasses Insert() bookkeeping.
  filter->RecountItems();
  EXPECT_EQ(filter->NumItems(), before);
}

// --- Clone ---

TEST(CuckooFilterTest, CloneDeepCopiesBucketArray) {
  auto filter = CuckooFilter::Create(128, 2, 20);
  ASSERT_TRUE(filter.has_value());

  std::vector<std::string> items;
  for (int i = 0; i < 50; i++) {
    auto item = "clone_" + std::to_string(i);
    if (filter->Insert(ToSpan(item)).has_value()) items.push_back(item);
  }

  auto clone = filter->Clone();
  ASSERT_TRUE(clone.has_value());

  EXPECT_NE(clone->GetBucketArray(), filter->GetBucketArray());
  EXPECT_EQ(clone->GetDataSize(), filter->GetDataSize());
  EXPECT_EQ(std::memcmp(clone->GetBucketArray(), filter->GetBucketArray(),
                        filter->GetDataSize()), 0);
  EXPECT_EQ(clone->NumItems(), filter->NumItems());

  for (const auto& item : items) {
    EXPECT_TRUE(clone->Contains(ToSpan(item)));
  }
}

TEST(CuckooFilterTest, CloneIsIndependentOfOriginal) {
  auto filter = CuckooFilter::Create(128, 2, 20);
  ASSERT_TRUE(filter.has_value());

  auto clone = filter->Clone();
  ASSERT_TRUE(clone.has_value());

  auto item = std::string("after_clone");
  filter->Insert(ToSpan(item));

  EXPECT_TRUE(filter->Contains(ToSpan(item)));
  EXPECT_FALSE(clone->Contains(ToSpan(item)));
}

TEST(CuckooFilterTest, AltIndexUsesBothBytesInLittleEndianOrder) {
  for (uint32_t fp = 1; fp <= UINT16_MAX; ++fp) {
    const uint8_t bytes[] = {static_cast<uint8_t>(fp), static_cast<uint8_t>(fp >> 8)};
    const uint32_t h = MurmurHash2(bytes, 2, 0x9747b28cu);
    const uint64_t expected = 42ULL ^ (h & (kCfMaxBuckets - 1));
    ASSERT_EQ(CfAltIndex(42, static_cast<CfTag>(fp), kCfMaxBuckets), expected) << "fp=" << fp;
  }
}

TEST(CuckooFilterTest, SwarBucketSizesInsertCountDeleteRecount) {
  const uint32_t sizes[] = {1, 2, 3, 4, 7, 8, 15, 16, 32, 64, 255};
  for (uint32_t bs : sizes) {
    auto filter = CuckooFilter::Create(32, bs, 100);
    ASSERT_TRUE(filter.has_value()) << "bucketSize=" << bs;
    uint32_t n = std::min<uint32_t>(bs * 8, 128);
    for (uint32_t i = 0; i < n; i++) {
      std::string s = "swar_" + std::to_string(bs) + "_" + std::to_string(i);
      ASSERT_TRUE(filter->Insert(ToSpan(s)).has_value());
    }
    uint64_t beforeRecount = filter->NumItems();
    filter->RecountItems();
    EXPECT_EQ(filter->NumItems(), beforeRecount) << "bucketSize=" << bs;
    for (uint32_t i = 0; i < n; i++) {
      std::string s = "swar_" + std::to_string(bs) + "_" + std::to_string(i);
      EXPECT_TRUE(filter->Contains(ToSpan(s)));
      EXPECT_GE(filter->Count(ToSpan(s)), 1u);
    }
    for (uint32_t i = 0; i < n / 2; i++) {
      std::string s = "swar_" + std::to_string(bs) + "_" + std::to_string(i);
      EXPECT_TRUE(filter->Delete(ToSpan(s)));
    }
    uint64_t afterDel = filter->NumItems();
    filter->RecountItems();
    EXPECT_EQ(filter->NumItems(), afterDel) << "bucketSize=" << bs;
  }
}

TEST(CfHashTest, AlternateBucketProjectsToEverySmallerResolution) {
  for (unsigned fp = 1; fp <= UINT16_MAX; ++fp) {
    const uint64_t primary = 0x1acdda53;
    const auto alternate = CfAltIndex(primary, static_cast<CfTag>(fp), kCfMaxBuckets);
    for (uint64_t n = 1; n <= kCfMaxBuckets; n *= 2) {
      const uint64_t mask = n - 1;
      EXPECT_EQ(CfAltIndex(primary & mask, static_cast<CfTag>(fp), n), alternate & mask);
      EXPECT_EQ(CfAltIndex(alternate & mask, static_cast<CfTag>(fp), n), primary & mask);
    }
  }
}

TEST(CuckooFilterTest, LittleEndianSlotsKeepBothBytesAndCountWholeSlots) {
  auto filter = CuckooFilter::Create(1, 7, 20);
  ASSERT_TRUE(filter.has_value());
  const CfTag fingerprints[] = {0x0100, 0x0001, 0x0101, 0xffff, 0x0080, 0x8000, 0x0100};
  for (CfTag fp : fingerprints) {
    ASSERT_TRUE(filter->Insert(CfItemHash{fp, 0}).has_value());
  }
  const uint8_t expected[] = {0, 1, 1, 0, 1, 1, 255, 255, 128, 0, 0, 128, 0, 1};
  EXPECT_EQ(filter->GetDataSize(), sizeof(expected));
  EXPECT_EQ(std::memcmp(filter->GetBucketArray(), expected, sizeof(expected)), 0);
  filter->RecountItems();
  EXPECT_EQ(filter->NumItems(), 7u);
  EXPECT_EQ(filter->Count(CfItemHash{0x0100, 0}), 2u);
  EXPECT_EQ(filter->Count(CfItemHash{0x0001, 0}), 1u);
  EXPECT_FALSE(filter->Contains(CfItemHash{0x8001, 0}));
  EXPECT_TRUE(filter->Delete(CfItemHash{0x0101, 0}));
  filter->RecountItems();
  EXPECT_EQ(filter->NumItems(), 6u);
  EXPECT_FALSE(filter->Contains(CfItemHash{0x0101, 0}));
  EXPECT_TRUE(filter->Contains(CfItemHash{0x0001, 0}));
}

TEST(CuckooFilterTest, SuccessfulKickAndFailedHeapRollbackKeepHighBytes) {
  // The first resident can move to the other bucket. An incoming item
  // whose alternate is itself forces that move, then a third insert fails.
  auto filter = CuckooFilter::Create(2, 1, 100);
  ASSERT_TRUE(filter.has_value());
  CfTag movable = 0x8100;
  CfTag fixed = 0x7300;
  while (!CfAltIndex(0, movable, 2)) ++movable;
  while (CfAltIndex(0, fixed, 2)) ++fixed;
  ASSERT_TRUE(filter->Insert(CfItemHash{movable, 0}).has_value());
  ASSERT_TRUE(filter->Insert(CfItemHash{fixed, 0}).has_value());
  ASSERT_TRUE(filter->Contains(CfItemHash{movable, 0}));
  const auto saved = filter->Clone();
  ASSERT_TRUE(saved.has_value());
  EXPECT_FALSE(filter->Insert(CfItemHash{0x1234, 0}).has_value());
  EXPECT_EQ(std::memcmp(filter->GetBucketArray(), saved->GetBucketArray(), filter->GetDataSize()), 0);
  EXPECT_EQ(filter->Count(CfItemHash{movable, 0}), 1u);
  EXPECT_EQ(filter->Count(CfItemHash{fixed, 0}), 1u);
}

TEST(CuckooFilterTest, EnforcesByteLimitsBeforeAllocating) {
  EXPECT_EQ(CfLayerDataSize(1ULL << 29, 1), 1ULL << 30);
  EXPECT_EQ(CfLayerDataSize(1ULL << 28, 2), 1ULL << 30);
  EXPECT_EQ(CfLayerDataSize(1ULL << 28, 3), 0u);
  EXPECT_EQ(CfLayerDataSize(1ULL << 30, 1), 0u);
  EXPECT_EQ(CfLayerDataSize(UINT64_MAX, 255), 0u);
}
