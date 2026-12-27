#include "rl_codec.h"

#include <algorithm>
#include <cstring>

#include "gemini_binary.h"

namespace gemini_ratelimit {

namespace {

constexpr char kMagic[4] = {'G', 'M', 'R', 'L'};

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
    limiter.ForEachLease([&](const LeaseRecord& rec) {
      size += kLeaseBytes + rec.lease_id.size();
      for (const auto& entry : rec.entries) size += kEntryBytes + entry.rule_name.size();
    });
    total = (size + kDefaultAofChunkSize - 1) / kDefaultAofChunkSize;
  }
  auto flush = [&] {
    if (emit && out->size() >= kDefaultAofChunkSize) {
      emit(index++, total, std::string_view(*out).substr(0, kDefaultAofChunkSize));
      out->erase(0, kDefaultAofChunkSize);
    }
  };
  gemini::BinWriter w(out);
  w.WriteRaw(kMagic, 4);
  w.WriteU16(kRlCodecVersion);
  w.WriteU64(limiter.NextLeaseSeq());

  // Rules (sorted by name for deterministic output)
  std::vector<const Rule*> sorted_rules;
  sorted_rules.reserve(limiter.Rules().size());
  for (const auto& r : limiter.Rules()) sorted_rules.push_back(&r);
  std::sort(sorted_rules.begin(), sorted_rules.end(),
            [](const Rule* a, const Rule* b) { return a->config.name < b->config.name; });

  w.WriteU32(static_cast<uint32_t>(sorted_rules.size()));
  for (const Rule* r : sorted_rules) {
    w.WriteBytes(r->config.name);
    w.WriteU8(static_cast<uint8_t>(r->config.type));
    w.WriteI64(r->config.limit);
    w.WriteI64(r->config.period_ms);
    w.WriteI64(r->config.burst);
    w.WriteI64(r->config.refill_rate);
    w.WriteI64(r->config.max_debt);
    w.WriteI64(r->config.default_ttl_ms);

    w.WriteU8(r->state.initialized ? 1 : 0);
    // In v1 the TAT slot of a token bucket was always zero.
    w.WriteI64(r->config.type == RuleType::kTokenBucket ? r->state.refill_remainder : r->state.tat_us);
    // GCRA uses the token balance slot for the fractional credit against tat_us.
    w.WriteI64(r->config.type == RuleType::kGcra ? r->state.tat_credit : r->state.tokens_scaled);
    w.WriteI64(r->state.last_refill_ms);
    w.WriteI64(r->state.window_start_ms);
    const bool fractional = UsesFractionalCredit(r->config.type);
    w.WriteI64(fractional ? r->state.fractional_credit.numerator : r->state.prev_count);
    w.WriteI64(fractional ? r->state.fractional_credit.denominator : r->state.curr_count);
    w.WriteI64(r->state.active_slots);
    flush();
  }

  // Leases (sorted by lease_id for deterministic output)
  std::vector<const LeaseRecord*> sorted_leases;
  sorted_leases.reserve(limiter.ActiveLeaseCount());
  limiter.ForEachLease([&](const LeaseRecord& rec) { sorted_leases.push_back(&rec); });
  std::sort(sorted_leases.begin(), sorted_leases.end(),
            [](const LeaseRecord* a, const LeaseRecord* b) { return a->lease_id < b->lease_id; });

  w.WriteU32(static_cast<uint32_t>(sorted_leases.size()));
  for (const LeaseRecord* rec : sorted_leases) {
    w.WriteBytes(rec->lease_id);
    w.WriteI64(rec->acquired_ms);
    w.WriteI64(rec->expire_ms);
    w.WriteU64(rec->seq);
    w.WriteU32(static_cast<uint32_t>(rec->entries.size()));
    for (const auto& e : rec->entries) {
      w.WriteBytes(e.rule_name);
      w.WriteI64(e.reserved_cost);
      w.WriteU8(e.is_concurrency ? 1 : 0);
    }
    flush();
  }
  if (emit && !out->empty()) emit(index, total, *out);
}

// Only commit a count once all four bytes have arrived. Check format limits
// before the optional client policy, including when both would reject it.
RlErr ReadCount(gemini::BinReader& rd, uint32_t& count, uint32_t wire_max, uint32_t client_max, RlErr excess) {
  if (!rd.ReadU32(&count)) return RlErr::kOk;
  if (count > wire_max) return RlErr::kCorruptData;
  return count > client_max ? excess : RlErr::kOk;
}

// An incomplete header is retried from its first byte. Never interpret a short
// magic or version as a malformed record.
RlErr ReadHeader(gemini::BinReader& rd, uint64_t& next_seq, uint32_t& rules, const LimiterLimits* limits) {
  if (!rd.MatchMagic(kMagic, sizeof(kMagic))) return rd.Incomplete() ? RlErr::kOk : RlErr::kCorruptData;
  uint16_t version = 0;
  if (!rd.ReadU16(&version)) return RlErr::kOk;
  if (version != kRlCodecVersion) return RlErr::kUnsupportedVersion;
  if (!rd.ReadU64(&next_seq)) return RlErr::kOk;
  return ReadCount(rd, rules, kMaxRulesPerKey, limits ? limits->max_rules : kMaxRulesPerKey, RlErr::kTooManyRules);
}

bool ReadRuleConfig(gemini::BinReader& rd, RuleConfig& config) {
  uint8_t type = 0;
  if (!rd.ReadU8(&type) || type > 3) return false;
  if (!rd.Require(6 * sizeof(int64_t))) return false;
  config.type = static_cast<RuleType>(type);
  return rd.ReadI64(&config.limit) && rd.ReadI64(&config.period_ms) && rd.ReadI64(&config.burst) &&
         rd.ReadI64(&config.refill_rate) && rd.ReadI64(&config.max_debt) && rd.ReadI64(&config.default_ttl_ms);
}

// v1 reuses window and balance fields. Decode the complete wire record
// before interpreting those slots or validating the configuration.
bool ReadRuleState(gemini::BinReader& rd, RuleState& state) {
  uint8_t init = 0;
  if (!rd.ReadU8(&init) || init > 1) return false;
  if (!rd.Require(7 * sizeof(int64_t))) return false;
  state.initialized = init != 0;
  return rd.ReadI64(&state.tat_us) && rd.ReadI64(&state.tokens_scaled) && rd.ReadI64(&state.last_refill_ms) &&
         rd.ReadI64(&state.window_start_ms) && rd.ReadI64(&state.prev_count) && rd.ReadI64(&state.curr_count) &&
         rd.ReadI64(&state.active_slots);
}

bool ReadRule(gemini::BinReader& rd, Rule& r) {
  // A split rule may be retried many times. Copy its name only once the
  // entire record is present, before the input buffer can be reused.
  std::string_view name;
  if (!rd.ReadBytes(&name, kMaxRuleNameLen) || !ReadRuleConfig(rd, r.config) || !ReadRuleState(rd, r.state)) {
    return false;
  }
  r.config.name.assign(name);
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

bool ReadLease(gemini::BinReader& rd, LeaseRecord& rec, uint32_t num_rules) {
  uint32_t entries = 0;
  if (!rd.ReadLengthPrefixed(&rec.lease_id, kMaxLeaseIdLen) || !rd.ReadI64(&rec.acquired_ms) ||
      !rd.ReadI64(&rec.expire_ms) || !rd.ReadU64(&rec.seq) || !rd.ReadU32(&entries) || entries > num_rules) {
    return false;
  }
  rec.entries.reserve_exact(entries);
  for (uint32_t j = 0; j < entries; ++j) {
    LeaseRuleEntry e;
    uint8_t conc = 0;
    if (!rd.ReadLengthPrefixed(&e.rule_name, kMaxRuleNameLen) || !rd.ReadI64(&e.reserved_cost) ||
        !rd.ReadU8(&conc) || conc > 1) {
      return false;
    }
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

// Only completed records advance the input. On an error the caller retains
// the whole failing chunk, so Finish cannot publish a valid prefix.
RlErr LimiterDecoder::ConsumeRecords(std::string_view& bytes, const LimiterLimits* limits) {
  gemini::BinReader rd(bytes.data(), bytes.size());
  size_t consumed = 0;
  while (!rd.AtEnd() && !rd.Incomplete()) {
    switch (phase_) {
      case Phase::kHeader: {
        const auto result = ReadHeader(rd, next_seq_, num_rules_, limits);
        if (result != RlErr::kOk) return result;
        if (rd.Incomplete()) break;
        phase_ = num_rules_ ? Phase::kRules : Phase::kLeaseCount;
        break;
      }
      case Phase::kRules: {
        Rule rule;
        if (!ReadRule(rd, rule)) {
          if (rd.Incomplete()) break;
          return RlErr::kCorruptData;
        }
        rules_.push_back(std::move(rule));
        if (rules_.size() == num_rules_) phase_ = Phase::kLeaseCount;
        break;
      }
      case Phase::kLeaseCount: {
        const auto result = ReadCount(rd, num_leases_, kMaxLeasesPerKey, limits ? limits->max_leases : kMaxLeasesPerKey,
                                      RlErr::kTooManyLeases);
        if (result != RlErr::kOk) return result;
        if (rd.Incomplete()) break;
        phase_ = num_leases_ ? Phase::kLeases : Phase::kDone;
        break;
      }
      case Phase::kLeases: {
        LeaseRecord lease;
        if (!ReadLease(rd, lease, num_rules_)) {
          if (rd.Incomplete()) break;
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
    if (!rd.Incomplete()) consumed = rd.Pos();
  }
  bytes.remove_prefix(consumed);
  return RlErr::kOk;
}

RlErr LimiterDecoder::Feed(std::string_view data, const LimiterLimits* limits) {
  while (!data.empty()) {
    auto chunk = data.substr(0, kDefaultAofChunkSize);
    data.remove_prefix(chunk.size());

    // Read directly from the caller when possible. Only a split record
    // needs an owned buffer spanning consecutive chunks.
    const bool continued = !pending_.empty();
    if (continued) {
      pending_.append(chunk);
      chunk = pending_.View();
    }
    const auto result = ConsumeRecords(chunk, limits);
    if (continued) {
      pending_.erase(0, pending_.size() - chunk.size());
    } else if (!chunk.empty()) {
      pending_.assign(chunk);
    }
    if (result != RlErr::kOk) return result;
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
  return gemini::SplitIntoChunks(payload, chunk_size ? chunk_size : kDefaultAofChunkSize);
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
  sorted_leases.reserve(limiter.ActiveLeaseCount());
  limiter.ForEachLease([&](const LeaseRecord& rec) { sorted_leases.push_back(&rec); });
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
