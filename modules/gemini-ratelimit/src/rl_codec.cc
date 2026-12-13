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

  bool ReadU8(uint8_t* out) {
    if (pos + 1 > len) return false;
    *out = ptr[pos++];
    return true;
  }

  bool ReadU16(uint16_t* out) {
    if (pos + 2 > len) return false;
    uint16_t v = 0;
    for (int i = 0; i < 2; ++i) v |= static_cast<uint16_t>(ptr[pos++]) << (i * 8);
    *out = v;
    return true;
  }

  bool ReadU32(uint32_t* out) {
    if (pos + 4 > len) return false;
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) v |= static_cast<uint32_t>(ptr[pos++]) << (i * 8);
    *out = v;
    return true;
  }

  bool ReadU64(uint64_t* out) {
    if (pos + 8 > len) return false;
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
    if (n > max_len || pos + n > len) return false;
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

}  // namespace

void EncodeLimiter(const QuotaLimiter& limiter, std::string* out) {
  out->clear();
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
    AppendI64(out, r->state.tat_us);
    // GCRA has no token balance. Older encoders wrote zero to this slot,
    // and older readers use the conservative rounded-up tat_us.
    AppendI64(out, r->config.type == RuleType::kGcra ? r->state.tat_credit : r->state.tokens_scaled);
    AppendI64(out, r->state.last_refill_ms);
    AppendI64(out, r->state.window_start_ms);
    AppendI64(out, r->state.prev_count);
    AppendI64(out, r->state.curr_count);
    AppendI64(out, r->state.active_slots);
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
  }
}

RlErr DecodeLimiter(std::string_view data, QuotaLimiter* out, const LimiterLimits* limits) {
  if (!out || data.size() < 6) return RlErr::kCorruptData;
  if (std::memcmp(data.data(), kMagic, 4) != 0) return RlErr::kCorruptData;

  Reader rd{reinterpret_cast<const uint8_t*>(data.data()), data.size(), 4};
  uint16_t ver = 0;
  if (!rd.ReadU16(&ver)) return RlErr::kCorruptData;
  if (ver != kRlCodecVersion) return RlErr::kUnsupportedVersion;

  uint64_t next_seq = 1;
  if (!rd.ReadU64(&next_seq)) return RlErr::kCorruptData;

  uint32_t num_rules = 0;
  if (!rd.ReadU32(&num_rules)) return RlErr::kCorruptData;
  constexpr size_t kMinRuleBytes = 4 + 1 + 1 + 6 * 8 + 1 + 7 * 8;
  if (num_rules > 10000 || num_rules > (rd.len - rd.pos) / kMinRuleBytes) return RlErr::kCorruptData;

  if (limits && num_rules > limits->max_rules) return RlErr::kTooManyRules;
  std::vector<Rule> rules;
  rules.reserve(num_rules);
  for (uint32_t i = 0; i < num_rules; ++i) {
    Rule r;
    uint8_t type_raw = 0;
    uint8_t init_raw = 0;
    if (!rd.ReadStr(&r.config.name, 256) || !rd.ReadU8(&type_raw) || type_raw > 3) {
      return RlErr::kCorruptData;
    }
    r.config.type = static_cast<RuleType>(type_raw);
    if (!rd.ReadI64(&r.config.limit) || !rd.ReadI64(&r.config.period_ms) || !rd.ReadI64(&r.config.burst) ||
        !rd.ReadI64(&r.config.refill_rate) || !rd.ReadI64(&r.config.max_debt) ||
        !rd.ReadI64(&r.config.default_ttl_ms)) {
      return RlErr::kCorruptData;
    }
    if (!rd.ReadU8(&init_raw) || init_raw > 1 || !rd.ReadI64(&r.state.tat_us) || !rd.ReadI64(&r.state.tokens_scaled) ||
        !rd.ReadI64(&r.state.last_refill_ms) || !rd.ReadI64(&r.state.window_start_ms) ||
        !rd.ReadI64(&r.state.prev_count) || !rd.ReadI64(&r.state.curr_count) || !rd.ReadI64(&r.state.active_slots)) {
      return RlErr::kCorruptData;
    }
    if (r.config.type == RuleType::kGcra) {
      r.state.tat_credit = r.state.tokens_scaled;
      r.state.tokens_scaled = 0;
      if (r.state.tat_credit < 0 || r.state.tat_credit >= r.config.limit) return RlErr::kCorruptData;
    }
    r.state.initialized = (init_raw != 0);
    rules.push_back(std::move(r));
  }

  uint32_t num_leases = 0;
  if (!rd.ReadU32(&num_leases)) return RlErr::kCorruptData;
  constexpr size_t kMinLeaseBytes = 4 + 1 + 3 * 8 + 4;
  if (num_leases > 1000000 || num_leases > (rd.len - rd.pos) / kMinLeaseBytes) return RlErr::kCorruptData;

  if (limits && num_leases > limits->max_leases) return RlErr::kTooManyLeases;
  std::vector<LeaseRecord> leases;
  leases.reserve(num_leases);
  for (uint32_t i = 0; i < num_leases; ++i) {
    LeaseRecord rec;
    uint32_t num_entries = 0;
    if (!rd.ReadStr(&rec.lease_id, kMaxLeaseIdLen) || !rd.ReadI64(&rec.acquired_ms) || !rd.ReadI64(&rec.expire_ms) ||
        !rd.ReadU64(&rec.seq) || !rd.ReadU32(&num_entries)) {
      return RlErr::kCorruptData;
    }
    constexpr size_t kMinEntryBytes = 4 + 1 + 8 + 1;
    if (num_entries > num_rules || num_entries > (rd.len - rd.pos) / kMinEntryBytes) {
      return RlErr::kCorruptData;
    }
    rec.entries.reserve(num_entries);
    for (uint32_t j = 0; j < num_entries; ++j) {
      LeaseRuleEntry e;
      uint8_t conc_raw = 0;
      if (!rd.ReadStr(&e.rule_name, 256) || !rd.ReadI64(&e.reserved_cost) || !rd.ReadU8(&conc_raw) || conc_raw > 1) {
        return RlErr::kCorruptData;
      }
      e.is_concurrency = (conc_raw != 0);
      rec.entries.push_back(std::move(e));
    }
    leases.push_back(std::move(rec));
  }

  if (rd.pos != rd.len) return RlErr::kCorruptData;
  return out->RestoreState(std::move(rules), std::move(leases), next_seq);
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
    h.UpdateI64(r->state.tat_us);
    h.UpdateI64(r->config.type == RuleType::kGcra ? r->state.tat_credit : r->state.tokens_scaled);
    h.UpdateI64(r->state.last_refill_ms);
    h.UpdateI64(r->state.window_start_ms);
    h.UpdateI64(r->state.prev_count);
    h.UpdateI64(r->state.curr_count);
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
