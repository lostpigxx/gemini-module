#include "sb_chain.h"
#include "gemini_alloc.h"

#include <algorithm>
#include <cstring>
#include <ranges>

// --- Lifecycle ---

ScalingBloomFilter::ScalingBloomFilter(uint64_t initialCapacity, double errorRate,
                                        BloomFlags flg, unsigned expansion)
    : flags_(flg),
      expansionFactor_(HasFlag(flg, BloomFlags::FixedSize) ? 0u : expansion) {
  double firstRate = HasFlag(flg, BloomFlags::FixedSize)
    ? errorRate
    : errorRate * kTighteningRatio;

  if (!AppendLayer(initialCapacity, firstRate)) {
    if (layers_) RMFree(layers_);
    layers_ = nullptr;
    numLayers_ = 0;
    layerCapacity_ = 0;
  }
}

ScalingBloomFilter::~ScalingBloomFilter() {
  for (size_t i = 0; i < numLayers_; i++) {
    layers_[i].~FilterLayer();
  }
  if (layers_) RMFree(layers_);
}

ScalingBloomFilter::ScalingBloomFilter(ScalingBloomFilter&& other) noexcept
    : layers_(other.layers_),
      totalItems_(other.totalItems_),
      numLayers_(other.numLayers_),
      layerCapacity_(other.layerCapacity_),
      flags_(other.flags_),
      expansionFactor_(other.expansionFactor_),
      chunksLoaded_(other.chunksLoaded_) {
  other.layers_ = nullptr;
  other.numLayers_ = 0;
  other.layerCapacity_ = 0;
}

ScalingBloomFilter& ScalingBloomFilter::operator=(ScalingBloomFilter&& other) noexcept {
  if (this != &other) {
    for (size_t i = 0; i < numLayers_; i++)
      layers_[i].~FilterLayer();
    if (layers_) RMFree(layers_);
    layers_ = other.layers_;
    totalItems_ = other.totalItems_;
    numLayers_ = other.numLayers_;
    layerCapacity_ = other.layerCapacity_;
    flags_ = other.flags_;
    expansionFactor_ = other.expansionFactor_;
    chunksLoaded_ = other.chunksLoaded_;
    other.layers_ = nullptr;
    other.numLayers_ = 0;
    other.layerCapacity_ = 0;
  }
  return *this;
}

// --- Internal helpers ---

bool ScalingBloomFilter::AppendLayer(uint64_t cap, double rate) {
  if (numLayers_ >= layerCapacity_) {
    size_t newCap = std::max(layerCapacity_ * 2, size_t{4});
    if (newCap > SIZE_MAX / sizeof(FilterLayer)) return false;
    auto* expanded = static_cast<FilterLayer*>(RMAlloc(newCap * sizeof(FilterLayer)));
    if (!expanded) return false;
    for (size_t i = 0; i < numLayers_; i++) {
      new (&expanded[i]) FilterLayer{std::move(layers_[i].bloom), layers_[i].itemCount};
      layers_[i].~FilterLayer();
    }
    if (layers_) RMFree(layers_);
    layers_ = expanded;
    layerCapacity_ = newCap;
  }

  auto maybeLayer = BloomLayer::Create(cap, rate, flags_);
  if (!maybeLayer) return false;

  uint64_t newDataSize = maybeLayer->GetDataSize();
  if (newDataSize > kMaxTotalDataSize || TotalDataSize() > kMaxTotalDataSize - newDataSize)
    return false;

  auto* slot = &layers_[numLayers_];
  new (slot) FilterLayer{std::move(*maybeLayer), 0};
  numLayers_++;
  return true;
}

HashPair ScalingBloomFilter::ComputeHash(std::span<const std::byte> data) const {
  return HasFlag(flags_, BloomFlags::Use64Bit)
    ? Hash64Policy::Compute(data)
    : Hash32Policy::Compute(data);
}

bool ScalingBloomFilter::IsDuplicate(const HashPair& hp) const {
  auto layers = Layers();
  for (auto it = layers.rbegin(); it != layers.rend(); ++it) {
    if (it->bloom.Test(hp)) return true;
  }
  return false;
}

bool ScalingBloomFilter::GrowIfNeeded() {
  auto& top = layers_[numLayers_ - 1];
  if (top.itemCount < top.bloom.GetCapacity()) return true;
  if (HasFlag(flags_, BloomFlags::FixedSize)) return false;

  uint64_t prevCap = top.bloom.GetCapacity();
  if (prevCap > UINT64_MAX / expansionFactor_) return false;
  uint64_t nextCap = prevCap * expansionFactor_;
  constexpr double kMinFpRate = 1e-15;
  double nextRate = top.bloom.GetFpRate() * kTighteningRatio;
  return (nextRate >= kMinFpRate) && AppendLayer(nextCap, nextRate);
}

// --- Public API ---

std::optional<bool> ScalingBloomFilter::Put(std::span<const std::byte> data) {
  auto hp = ComputeHash(data);

  // Check older layers first (if any).
  for (size_t i = numLayers_ - 1; i-- > 0;) {
    if (layers_[i].bloom.Test(hp)) return false;
  }

  // Fast path: when top layer has remaining capacity, Insert directly in one
  // pass (Insert returns false if all k bits were already set).
  auto& top = layers_[numLayers_ - 1];
  if (top.itemCount < top.bloom.GetCapacity()) {
    if (!top.bloom.Insert(hp)) return false;
    top.itemCount++;
    totalItems_++;
    return true;
  }

  // Top layer is full: verify not already in top layer before expanding.
  if (top.bloom.Test(hp)) return false;
  if (!GrowIfNeeded()) return std::nullopt;

  auto& target = layers_[numLayers_ - 1];
  target.bloom.Insert(hp);
  target.itemCount++;
  totalItems_++;
  return true;
}

bool ScalingBloomFilter::Contains(std::span<const std::byte> data) const {
  return IsDuplicate(ComputeHash(data));
}

void ScalingBloomFilter::ContainsBatch(std::span<const std::span<const std::byte>> items,
                                       std::span<uint8_t> outExists) const {
  constexpr size_t kChunk = 8;
  size_t n = items.size();
  const auto& topBloom = layers_[numLayers_ - 1].bloom;

  for (size_t base = 0; base < n; base += kChunk) {
    size_t count = std::min(kChunk, n - base);
    HashPair hps[kChunk];
    for (size_t j = 0; j < count; j++) {
      hps[j] = ComputeHash(items[base + j]);
      topBloom.PrefetchFirst(hps[j]);
    }
    for (size_t j = 0; j < count; j++) {
      outExists[base + j] = IsDuplicate(hps[j]) ? 1 : 0;
    }
  }
}

uint64_t ScalingBloomFilter::TotalCapacity() const {
  auto layerSpan = Layers();
  return std::transform_reduce(layerSpan.begin(), layerSpan.end(),
    uint64_t{0}, std::plus<>{},
    [](const FilterLayer& l) { return l.bloom.GetCapacity(); });
}

uint64_t ScalingBloomFilter::TotalDataSize() const {
  auto layerSpan = Layers();
  return std::transform_reduce(layerSpan.begin(), layerSpan.end(),
    uint64_t{0}, std::plus<>{},
    [](const FilterLayer& l) { return l.bloom.GetDataSize(); });
}

size_t ScalingBloomFilter::BytesUsed() const {
  size_t base = sizeof(ScalingBloomFilter) + layerCapacity_ * sizeof(FilterLayer);
  auto layerSpan = Layers();
  return std::transform_reduce(layerSpan.begin(), layerSpan.end(),
    base, std::plus<>{},
    [](const FilterLayer& l) { return static_cast<size_t>(l.bloom.GetDataSize()); });
}

// --- Shell construction for deserialization ---

ScalingBloomFilter* ScalingBloomFilter::FromRdbShell(RdbShell shell) {
  auto* filter = static_cast<ScalingBloomFilter*>(RMAlloc(sizeof(ScalingBloomFilter)));
  if (!filter) return nullptr;

  new (filter) ScalingBloomFilter(EmptyShellTag{});
  filter->layers_ = static_cast<FilterLayer*>(RMCalloc(shell.numLayers, sizeof(FilterLayer)));
  if (!filter->layers_) {
    filter->~ScalingBloomFilter();
    RMFree(filter);
    return nullptr;
  }
  filter->totalItems_ = shell.totalItems;
  filter->numLayers_ = 0;
  filter->layerCapacity_ = shell.numLayers;
  filter->flags_ = shell.flags;
  filter->expansionFactor_ = shell.expansionFactor;
  return filter;
}

void ScalingBloomFilter::SetLayer(size_t index, FilterLayer&& layer) {
  if (index < layerCapacity_) {
    new (&layers_[index]) FilterLayer{std::move(layer.bloom), layer.itemCount};
    if (index >= numLayers_) numLayers_ = index + 1;
  }
}

ScalingBloomFilter* ScalingBloomFilter::Clone() const {
  auto* clone = FromRdbShell({totalItems_, numLayers_, flags_, expansionFactor_});
  if (!clone) return nullptr;
  clone->chunksLoaded_ = chunksLoaded_;

  for (size_t i = 0; i < numLayers_; i++) {
    auto clonedLayer = layers_[i].bloom.Clone();
    if (!clonedLayer) {
      clone->~ScalingBloomFilter();
      RMFree(clone);
      return nullptr;
    }
    clone->SetLayer(i, {std::move(*clonedLayer), layers_[i].itemCount});
  }
  return clone;
}

// WriteTo, ReadFrom, SerializeHeader, DeserializeHeader live in bloom_rdb.cc
// to keep Redis Module API dependencies out of test builds.
