#include "rl_codec.h"

#include <algorithm>
#include <cstring>

namespace gemini_ratelimit {

namespace {

constexpr char kMagic[4] = {'G', 'M', 'R', 'L'};

void AppendU8(std::string* out, uint8_t v) { out->push_back(static_cast<char>(v)); }

void AppendU16(std::string* out, uint16_t v) {
  for (int i = 0; i < 2; ++i) out->push_back(static_cast<char>((v >> (i * 8)) & 0xFF));
}

void AppendU32(std::string* out, uint32_t v) {
  for (int i = 0; i < 4; ++i) out->push_back(static_cast<char>((v >> (i * 8)) & 0xFF));
}

void AppendU64(std::string* out, uint64_t v) {
  for (int i = 0; i < 8; ++i) out->push_back(static_cast<char>((v >> (i * 8)) & 0xFF));
}

void AppendI64(std::string* out, int64_t v) { AppendU64(out, static_cast<uint64_t>(v)); }

void AppendStr(std::string* out, std::string_view s) {
  AppendU32(out, static_cast<uint32_t>(s.size()));
  out->append(s.data(), s.size());
}

struct Reader {
  const uint8_t* ptr = nullptr;
  size_t len = 0;
  size_t pos = 0;
  bool incomplete = false;

  bool Available(size_t n) {
    if (n > len - pos) incomplete = true;
    return !incomplete;
  }

  bool ReadU8(uint8_t* out) {
    if (!Available(1)) return false;
    *out = ptr[pos++];
    return true;
  }

  bool ReadU16(uint16_t* out) {
    if (!Available(2)) return false;
    uint16_t v = 0;
    for (int i = 0; i < 2; ++i) v |= static_cast<uint16_t>(ptr[pos++]) << (i * 8);
    *out = v;
    return true;
  }

  bool ReadU32(uint32_t* out) {
    if (!Available(4)) return false;
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) v |= static_cast<uint32_t>(ptr[pos++]) << (i * 8);
    *out = v;
    return true;
  }

  bool ReadU64(uint64_t* out) {
    if (!Available(8)) return false;
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= static_cast<uint64_t>(ptr[pos++]) << (i * 8);
    *out = v;
    return true;
  }

  bool ReadI64(int64_t* out) {
    uint64_t u = 0;
    if (!ReadU64(&u)) return false;
    *out = static_cast<int64_t>(u);
    return true;
  }

  bool ReadStr(RmString* out, size_t max_len = 1024 * 1024) {
    uint32_t n = 0;
    if (!ReadU32(&n)) return false;
    if (n > max_len || !Available(n)) return false;
    out->assign(reinterpret_cast<const char*>(ptr + pos), n);
    pos += n;
    return true;
  }
};

// Lightweight 128-bit FNV-1a + SplitMix64 mixing for representation-independent canonical digest.
struct Hash128 {
  uint64_t h1 = 0x6c62272e07bb0142ULL;
  uint64_t h2 = 0x9e3779b97f4a7c15ULL;

  static uint64_t Mix64(uint64_t x) {
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebULL;
    x ^= x >> 31;
    return x;
  }

  void UpdateBytes(const void* data, size_t n) {
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < n; ++i) {
      h1 = (h1 ^ p[i]) * 0x100000001b3ULL;
      h2 = (h2 ^ static_cast<uint64_t>(p[i] + 17)) * 0x100000001b3ULL;
    }
    h1 = Mix64(h1 ^ n);
    h2 = Mix64(h2 ^ (n * 0x9e3779b97f4a7c15ULL));
  }

  void UpdateU64(uint64_t v) {
    uint8_t le[8];
    for (int i = 0; i < 8; ++i) le[i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFF);
    UpdateBytes(le, sizeof(le));
  }
  void UpdateI64(int64_t v) { UpdateU64(static_cast<uint64_t>(v)); }
  void UpdateU8(uint8_t v) { UpdateBytes(&v, sizeof(v)); }
  void UpdateStr(std::string_view s) {
    UpdateU64(s.size());
    if (!s.empty()) UpdateBytes(s.data(), s.size());
  }

  void Finalize(uint8_t out[16]) const {
    uint64_t a = Mix64(h1 ^ (h2 >> 1));
    uint64_t b = Mix64(h2 ^ (h1 << 1));
    for (int i = 0; i < 8; ++i) out[i] = static_cast<uint8_t>((a >> (i * 8)) & 0xFF);
    for (int i = 0; i < 8; ++i) out[8 + i] = static_cast<uint8_t>((b >> (i * 8)) & 0xFF);
  }
};

// In GMRL v1 the two window counters were always zero for these algorithms.
// Keep their wire offsets and the digest unchanged for old (zero-credit) data.
bool UsesFractionalCredit(RuleType type) {
  return type == RuleType::kGcra || type == RuleType::kTokenBucket;
}

void EncodeRecords(const QuotaLimiter& limiter, std::string* out, const ChunkSink& emit) {
  out->clear();
  size_t index = 0, total = 0;
  if (emit) {
    uint64_t size = kHeaderBytes;
    for (const auto& rule : limiter.Rules()) size += kRuleBytes + rule.config.name.size();
    for (const auto& [id, rec] : limiter.Leases()) {
      size += kLeaseBytes + id.size();
      for (const auto& entry : rec.entries) size += kEntryBytes + entry.rule_name.size();
    }
    total = (size + kDefaultAofChunkSize - 1) / kDefaultAofChunkSize;
  }
  auto flush = [&] {
    if (emit && out->size() >= kDefaultAofChunkSize) {
      emit(index++, total, std::string_view(*out).substr(0, kDefaultAofChunkSize));
      out->erase(0, kDefaultAofChunkSize);
    }
  };
  out->append(kMagic, 4);
  AppendU16(out, kRlCodecVersion);
  AppendU64(out, limiter.NextLeaseSeq());

  // Rules (sorted by name for deterministic output)
  std::vector<const Rule*> sorted_rules;
  sorted_rules.reserve(limiter.Rules().size());
  for (const auto& r : limiter.Rules()) sorted_rules.push_back(&r);
  std::sort(sorted_rules.begin(), sorted_rules.end(),
            [](const Rule* a, const Rule* b) { return a->config.name < b->config.name; });

  AppendU32(out, static_cast<uint32_t>(sorted_rules.size()));
  for (const Rule* r : sorted_rules) {
    AppendStr(out, r->config.name);
    AppendU8(out, static_cast<uint8_t>(r->config.type));
    AppendI64(out, r->config.limit);
    AppendI64(out, r->config.period_ms);
    AppendI64(out, r->config.burst);
    AppendI64(out, r->config.refill_rate);
    AppendI64(out, r->config.max_debt);
    AppendI64(out, r->config.default_ttl_ms);

    AppendU8(out, r->state.initialized ? 1 : 0);
    // In v1 the TAT slot of a token bucket was always zero.
    AppendI64(out, r->config.type == RuleType::kTokenBucket ? r->state.refill_remainder : r->state.tat_us);
    // GCRA uses the token balance slot for the fractional credit against tat_us.
    AppendI64(out, r->config.type == RuleType::kGcra ? r->state.tat_credit : r->state.tokens_scaled);
    AppendI64(out, r->state.last_refill_ms);
    AppendI64(out, r->state.window_start_ms);
    const bool fractional = UsesFractionalCredit(r->config.type);
    AppendI64(out, fractional ? r->state.fractional_credit.numerator : r->state.prev_count);
    AppendI64(out, fractional ? r->state.fractional_credit.denominator : r->state.curr_count);
    AppendI64(out, r->state.active_slots);
    flush();
  }

  // Leases (sorted by lease_id for deterministic output)
  std::vector<const LeaseRecord*> sorted_leases;
  sorted_leases.reserve(limiter.Leases().size());
  for (const auto& [id, rec] : limiter.Leases()) sorted_leases.push_back(&rec);
  std::sort(sorted_leases.begin(), sorted_leases.end(),
            [](const LeaseRecord* a, const LeaseRecord* b) { return a->lease_id < b->lease_id; });

  AppendU32(out, static_cast<uint32_t>(sorted_leases.size()));
  for (const LeaseRecord* rec : sorted_leases) {
    AppendStr(out, rec->lease_id);
    AppendI64(out, rec->acquired_ms);
    AppendI64(out, rec->expire_ms);
    AppendU64(out, rec->seq);
    AppendU32(out, static_cast<uint32_t>(rec->entries.size()));
    for (const auto& e : rec->entries) {
      AppendStr(out, e.rule_name);
      AppendI64(out, e.reserved_cost);
      AppendU8(out, e.is_concurrency ? 1 : 0);
    }
    flush();
  }
  if (emit && !out->empty()) emit(index, total, *out);
}

bool ReadRule(Reader& rd, Rule& r) {
  uint8_t type = 0, init = 0;
  if (!rd.ReadStr(&r.config.name, kMaxRuleNameLen) || !rd.ReadU8(&type) || type > 3 ||
      !rd.ReadI64(&r.config.limit) || !rd.ReadI64(&r.config.period_ms) || !rd.ReadI64(&r.config.burst) ||
      !rd.ReadI64(&r.config.refill_rate) || !rd.ReadI64(&r.config.max_debt) ||
      !rd.ReadI64(&r.config.default_ttl_ms) || !rd.ReadU8(&init) || init > 1 ||
      !rd.ReadI64(&r.state.tat_us) || !rd.ReadI64(&r.state.tokens_scaled) ||
      !rd.ReadI64(&r.state.last_refill_ms) || !rd.ReadI64(&r.state.window_start_ms) ||
      !rd.ReadI64(&r.state.prev_count) || !rd.ReadI64(&r.state.curr_count) || !rd.ReadI64(&r.state.active_slots)) {
    return false;
  }
  r.config.type = static_cast<RuleType>(type);
  r.state.initialized = init != 0;
  if (UsesFractionalCredit(r.config.type)) {
    r.state.fractional_credit = {r.state.prev_count, r.state.curr_count};
    r.state.prev_count = r.state.curr_count = 0;
  }
  if (r.config.type == RuleType::kGcra) {
    r.state.tat_credit = r.state.tokens_scaled;
    r.state.tokens_scaled = 0;
    if (r.state.tat_credit < 0 || r.state.tat_credit >= r.config.limit) return false;
  } else if (r.config.type == RuleType::kTokenBucket) {
    r.state.refill_remainder = r.state.tat_us;
    r.state.tat_us = 0;
    if (r.state.refill_remainder < 0 || r.state.refill_remainder >= r.config.period_ms) return false;
  }
  return QuotaLimiter::ValidateRuleConfig(r.config) == RlErr::kOk;
}

bool ReadLease(Reader& rd, LeaseRecord& rec, uint32_t num_rules) {
  uint32_t entries = 0;
  if (!rd.ReadStr(&rec.lease_id, kMaxLeaseIdLen) || !rd.ReadI64(&rec.acquired_ms) || !rd.ReadI64(&rec.expire_ms) ||
      !rd.ReadU64(&rec.seq) || !rd.ReadU32(&entries) || entries > num_rules) return false;
  rec.entries.reserve(entries);
  for (uint32_t j = 0; j < entries; ++j) {
    LeaseRuleEntry e;
    uint8_t conc = 0;
    if (!rd.ReadStr(&e.rule_name, kMaxRuleNameLen) || !rd.ReadI64(&e.reserved_cost) ||
        !rd.ReadU8(&conc) || conc > 1) return false;
    e.is_concurrency = conc != 0;
    rec.entries.push_back(std::move(e));
  }
  return true;
}

}  // namespace

void EncodeLimiter(const QuotaLimiter& limiter, std::string* out) {
  EncodeRecords(limiter, out, {});
}

void EncodeLimiterChunks(const QuotaLimiter& limiter, const ChunkSink& emit) {
  std::string buffer;
  EncodeRecords(limiter, &buffer, emit);
}

RlErr LimiterDecoder::Feed(std::string_view data, const LimiterLimits* limits) {
  while (!data.empty()) {
    const auto n = std::min(data.size(), kDefaultAofChunkSize);
    pending_.append(data.data(), n);
    data.remove_prefix(n);
    Reader rd{reinterpret_cast<const uint8_t*>(pending_.data()), pending_.size()};
    size_t consumed = 0;
    while (rd.pos < rd.len && !rd.incomplete) {
      switch (phase_) {
        case Phase::kHeader: {
          uint16_t version = 0;
          if (!rd.Available(4)) break;
          if (std::memcmp(rd.ptr, kMagic, 4) != 0) return RlErr::kCorruptData;
          rd.pos += 4;
          if (!rd.ReadU16(&version)) break;
          if (version != kRlCodecVersion) return RlErr::kUnsupportedVersion;
          if (!rd.ReadU64(&next_seq_) || !rd.ReadU32(&num_rules_)) break;
          if (num_rules_ > kMaxRulesPerKey) return RlErr::kCorruptData;
          if (limits && num_rules_ > limits->max_rules) return RlErr::kTooManyRules;
          phase_ = num_rules_ ? Phase::kRules : Phase::kLeaseCount;
          break;
        }
        case Phase::kRules: {
          Rule rule;
          if (!ReadRule(rd, rule)) {
            if (rd.incomplete) break;
            return RlErr::kCorruptData;
          }
          rules_.push_back(std::move(rule));
          if (rules_.size() == num_rules_) phase_ = Phase::kLeaseCount;
          break;
        }
        case Phase::kLeaseCount:
          if (!rd.ReadU32(&num_leases_)) break;
          if (num_leases_ > kMaxLeasesPerKey) return RlErr::kCorruptData;
          if (limits && num_leases_ > limits->max_leases) return RlErr::kTooManyLeases;
          phase_ = num_leases_ ? Phase::kLeases : Phase::kDone;
          break;
        case Phase::kLeases: {
          LeaseRecord lease;
          if (!ReadLease(rd, lease, num_rules_)) {
            if (rd.incomplete) break;
            return RlErr::kCorruptData;
          }
          // Grow only as records arrive. A short header cannot reserve a million leases.
          leases_.push_back(std::move(lease));
          if (leases_.size() == num_leases_) phase_ = Phase::kDone;
          break;
        }
        case Phase::kDone:
          return RlErr::kCorruptData;
      }
      if (!rd.incomplete) consumed = rd.pos;
    }
    pending_.erase(0, consumed);
    if (pending_.size() > kMaxLeaseBytes) return RlErr::kCorruptData;
  }
  return RlErr::kOk;
}

RlErr LimiterDecoder::Finish(QuotaLimiter* out) {
  if (!out || phase_ != Phase::kDone || !pending_.empty()) return RlErr::kCorruptData;
  return out->RestoreState(std::move(rules_), std::move(leases_), next_seq_);
}

RlErr DecodeLimiter(std::string_view data, QuotaLimiter* out, const LimiterLimits* limits) {
  LimiterDecoder decoder;
  const auto result = decoder.Feed(data, limits);
  return result == RlErr::kOk ? decoder.Finish(out) : result;
}

std::vector<std::string> SplitIntoChunks(std::string_view payload, size_t chunk_size) {
  std::vector<std::string> chunks;
  if (chunk_size == 0) chunk_size = kDefaultAofChunkSize;
  if (payload.empty()) {
    chunks.emplace_back();
    return chunks;
  }
  for (size_t off = 0; off < payload.size(); off += chunk_size) {
    size_t n = std::min(chunk_size, payload.size() - off);
    chunks.emplace_back(payload.substr(off, n));
  }
  return chunks;
}

void ComputeCanonicalDigest(const QuotaLimiter& limiter, uint8_t out_digest[16]) {
  Hash128 h;
  h.UpdateStr("GMRL-DIGEST-V1");

  std::vector<const Rule*> sorted_rules;
  sorted_rules.reserve(limiter.Rules().size());
  for (const auto& r : limiter.Rules()) sorted_rules.push_back(&r);
  std::sort(sorted_rules.begin(), sorted_rules.end(),
            [](const Rule* a, const Rule* b) { return a->config.name < b->config.name; });

  h.UpdateU64(sorted_rules.size());
  for (const Rule* r : sorted_rules) {
    h.UpdateStr(r->config.name);
    h.UpdateU8(static_cast<uint8_t>(r->config.type));
    h.UpdateI64(r->config.limit);
    h.UpdateI64(r->config.period_ms);
    h.UpdateI64(r->config.burst);
    h.UpdateI64(r->config.refill_rate);
    h.UpdateI64(r->config.max_debt);
    h.UpdateI64(r->config.default_ttl_ms);
    h.UpdateU8(r->state.initialized ? 1 : 0);
    h.UpdateI64(r->config.type == RuleType::kTokenBucket ? r->state.refill_remainder : r->state.tat_us);
    h.UpdateI64(r->config.type == RuleType::kGcra ? r->state.tat_credit : r->state.tokens_scaled);
    h.UpdateI64(r->state.last_refill_ms);
    h.UpdateI64(r->state.window_start_ms);
    const bool fractional = UsesFractionalCredit(r->config.type);
    h.UpdateI64(fractional ? r->state.fractional_credit.numerator : r->state.prev_count);
    h.UpdateI64(fractional ? r->state.fractional_credit.denominator : r->state.curr_count);
    h.UpdateI64(r->state.active_slots);
  }

  std::vector<const LeaseRecord*> sorted_leases;
  sorted_leases.reserve(limiter.Leases().size());
  for (const auto& [id, rec] : limiter.Leases()) sorted_leases.push_back(&rec);
  std::sort(sorted_leases.begin(), sorted_leases.end(),
            [](const LeaseRecord* a, const LeaseRecord* b) { return a->lease_id < b->lease_id; });

  h.UpdateU64(sorted_leases.size());
  for (const LeaseRecord* rec : sorted_leases) {
    h.UpdateStr(rec->lease_id);
    h.UpdateI64(rec->acquired_ms);
    h.UpdateI64(rec->expire_ms);
    std::vector<const LeaseRuleEntry*> entries;
    entries.reserve(rec->entries.size());
    for (const auto& e : rec->entries) entries.push_back(&e);
    std::sort(entries.begin(), entries.end(),
              [](const LeaseRuleEntry* a, const LeaseRuleEntry* b) { return a->rule_name < b->rule_name; });
    h.UpdateU64(entries.size());
    for (const LeaseRuleEntry* e : entries) {
      h.UpdateStr(e->rule_name);
      h.UpdateI64(e->reserved_cost);
      h.UpdateU8(e->is_concurrency ? 1 : 0);
    }
  }

  h.Finalize(out_digest);
}

}  // namespace gemini_ratelimit
