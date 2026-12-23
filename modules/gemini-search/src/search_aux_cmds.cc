#include "cluster_coordinator.h"
#include "cluster_topology.h"
#include "search_internal.h"
#include "search_config.h"
#include "suggest_dict.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

constexpr int kSugDictEncVer = 1;
constexpr uint32_t kSugChunkMagic = 0x47534D47u;  // "GMSG"
constexpr size_t kSugAofChunkBytes = 65536;
constexpr size_t kMaxSugLoadEntries = 10000000;
constexpr size_t kMaxSugPayloadBytes = 16 * 1024 * 1024;
constexpr size_t kMaxSugStagingBytes = 256 * 1024 * 1024;

ValkeyModuleType* g_sug_dict_type = nullptr;
std::atomic<size_t> g_live_sug_dicts{0};

struct SugChunkStagingEntry {
  uint32_t total = 0;
  std::vector<std::string> chunks;
  size_t total_bytes = 0;
};

struct SugStagingState {
  std::map<std::pair<int, std::string>, SugChunkStagingEntry> entries;
  size_t total_bytes = 0;
};

SugStagingState& GetSugStaging() {
  static SugStagingState st;
  return st;
}

void AppendLe32(std::string& out, uint32_t v) {
  out.push_back(static_cast<char>(v & 0xffu));
  out.push_back(static_cast<char>((v >> 8) & 0xffu));
  out.push_back(static_cast<char>((v >> 16) & 0xffu));
  out.push_back(static_cast<char>((v >> 24) & 0xffu));
}

void AppendLe64(std::string& out, uint64_t v) {
  for (int i = 0; i < 8; ++i) {
    out.push_back(static_cast<char>((v >> (i * 8)) & 0xffu));
  }
}

bool ReadLe32(std::string_view in, size_t& pos, uint32_t& out) {
  if (pos + 4 > in.size()) return false;
  out = static_cast<uint32_t>(static_cast<unsigned char>(in[pos])) |
        (static_cast<uint32_t>(static_cast<unsigned char>(in[pos + 1])) << 8) |
        (static_cast<uint32_t>(static_cast<unsigned char>(in[pos + 2])) << 16) |
        (static_cast<uint32_t>(static_cast<unsigned char>(in[pos + 3])) << 24);
  pos += 4;
  return true;
}

bool ReadLe64(std::string_view in, size_t& pos, uint64_t& out) {
  if (pos + 8 > in.size()) return false;
  out = 0;
  for (int i = 0; i < 8; ++i) {
    out |= static_cast<uint64_t>(static_cast<unsigned char>(in[pos + i])) << (i * 8);
  }
  pos += 8;
  return true;
}

std::string EncodeSuggestDictBinary(const SuggestDict& dict) {
  auto entries = dict.DumpAll();
  std::sort(entries.begin(), entries.end(),
            [](const SuggestEntry& a, const SuggestEntry& b) { return a.str < b.str; });
  std::string buf;
  buf.reserve(12 + entries.size() * 32);
  AppendLe32(buf, kSugChunkMagic);
  AppendLe32(buf, static_cast<uint32_t>(kSugDictEncVer));
  AppendLe32(buf, static_cast<uint32_t>(entries.size()));
  for (const auto& e : entries) {
    AppendLe32(buf, static_cast<uint32_t>(e.str.size()));
    buf.append(e.str);
    uint64_t bits = 0;
    std::memcpy(&bits, &e.score, sizeof(bits));
    AppendLe64(buf, bits);
    AppendLe32(buf, static_cast<uint32_t>(e.payload.size()));
    buf.append(e.payload);
  }
  return buf;
}

SuggestDict* DecodeSuggestDictBinary(std::string_view data) {
  size_t pos = 0;
  uint32_t magic = 0, ver = 0, count = 0;
  if (!ReadLe32(data, pos, magic) || magic != kSugChunkMagic) return nullptr;
  if (!ReadLe32(data, pos, ver) || ver != static_cast<uint32_t>(kSugDictEncVer)) return nullptr;
  if (!ReadLe32(data, pos, count) || count > kMaxSugLoadEntries) return nullptr;

  auto* dict = new SuggestDict();
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t slen = 0, plen = 0;
    uint64_t score_bits = 0;
    if (!ReadLe32(data, pos, slen) || slen > SuggestDict::kMaxSuggestionBytes || pos + slen > data.size()) {
      delete dict;
      return nullptr;
    }
    std::string str(data.data() + pos, slen);
    pos += slen;
    if (!ReadLe64(data, pos, score_bits)) {
      delete dict;
      return nullptr;
    }
    double score = 0.0;
    std::memcpy(&score, &score_bits, sizeof(score));
    if (!std::isfinite(score)) {
      delete dict;
      return nullptr;
    }
    if (!ReadLe32(data, pos, plen) || plen > kMaxSugPayloadBytes || pos + plen > data.size()) {
      delete dict;
      return nullptr;
    }
    std::string payload(data.data() + pos, plen);
    pos += plen;
    dict->Add(str, score, false, payload);
  }
  if (pos != data.size()) {
    delete dict;
    return nullptr;
  }
  return dict;
}

void RdbSaveSuggestDict(ValkeyModuleIO* rdb, void* value) {
  const auto* dict = static_cast<const SuggestDict*>(value);
  auto entries = dict ? dict->DumpAll() : std::vector<SuggestEntry>{};
  std::sort(entries.begin(), entries.end(),
            [](const SuggestEntry& a, const SuggestEntry& b) { return a.str < b.str; });
  ValkeyModule_SaveUnsigned(rdb, entries.size());
  for (const auto& e : entries) {
    ValkeyModule_SaveStringBuffer(rdb, e.str.data(), e.str.size());
    ValkeyModule_SaveDouble(rdb, e.score);
    ValkeyModule_SaveStringBuffer(rdb, e.payload.data(), e.payload.size());
  }
}

void* RdbLoadSuggestDict(ValkeyModuleIO* rdb, int encver) {
  if (encver != kSugDictEncVer) return nullptr;
  uint64_t count = ValkeyModule_LoadUnsigned(rdb);
  if (ValkeyModule_IsIOError(rdb) || count > kMaxSugLoadEntries) return nullptr;
  auto* dict = new SuggestDict();
  for (uint64_t i = 0; i < count; ++i) {
    size_t slen = 0;
    char* sraw = ValkeyModule_LoadStringBuffer(rdb, &slen);
    if (!sraw || ValkeyModule_IsIOError(rdb) || slen > SuggestDict::kMaxSuggestionBytes) {
      if (sraw) ValkeyModule_Free(sraw);
      delete dict;
      return nullptr;
    }
    std::string str(sraw, slen);
    ValkeyModule_Free(sraw);

    double score = ValkeyModule_LoadDouble(rdb);
    if (ValkeyModule_IsIOError(rdb) || !std::isfinite(score)) {
      delete dict;
      return nullptr;
    }

    size_t plen = 0;
    char* praw = ValkeyModule_LoadStringBuffer(rdb, &plen);
    if (!praw || ValkeyModule_IsIOError(rdb) || plen > kMaxSugPayloadBytes) {
      if (praw) ValkeyModule_Free(praw);
      delete dict;
      return nullptr;
    }
    std::string payload(praw, plen);
    ValkeyModule_Free(praw);

    dict->Add(str, score, false, payload);
  }
  g_live_sug_dicts.fetch_add(1, std::memory_order_relaxed);
  return dict;
}

void AofRewriteSuggestDict(ValkeyModuleIO* aof, ValkeyModuleString* key, void* value) {
  const auto* dict = static_cast<const SuggestDict*>(value);
  if (!dict) return;
  std::string payload = EncodeSuggestDictBinary(*dict);
  const size_t total = std::max<size_t>(1, (payload.size() + kSugAofChunkBytes - 1) / kSugAofChunkBytes);
  for (size_t i = 0; i < total; ++i) {
    const size_t off = i * kSugAofChunkBytes;
    const size_t len = std::min(kSugAofChunkBytes, payload.size() - off);
    ValkeyModule_EmitAOF(aof, "FT._SUGLOAD", "sllb", key, static_cast<long long>(i),
                         static_cast<long long>(total), payload.data() + off, len);
  }
}

void FreeSuggestDict(void* value) {
  if (!value) return;
  g_live_sug_dicts.fetch_sub(1, std::memory_order_relaxed);
  delete static_cast<SuggestDict*>(value);
}

size_t MemUsageSuggestDict2(ValkeyModuleKeyOptCtx* /*ctx*/, const void* value, size_t /*sample_size*/) {
  const auto* dict = static_cast<const SuggestDict*>(value);
  if (!dict) return 0;
  size_t total = sizeof(SuggestDict) + dict->NodeCount() * 96;
  for (const auto& e : dict->DumpAll()) {
    total += e.str.size() + e.payload.size();
  }
  return total;
}

void* CopySuggestDict2(ValkeyModuleKeyOptCtx* /*ctx*/, const void* value) {
  const auto* src = static_cast<const SuggestDict*>(value);
  auto* dst = new SuggestDict();
  if (src) {
    for (const auto& e : src->DumpAll()) {
      dst->Add(e.str, e.score, false, e.payload);
    }
  }
  g_live_sug_dicts.fetch_add(1, std::memory_order_relaxed);
  return dst;
}

void DigestSuggestDict(ValkeyModuleDigest* md, void* value) {
  const auto* dict = static_cast<const SuggestDict*>(value);
  if (dict) {
    auto entries = dict->DumpAll();
    std::sort(entries.begin(), entries.end(),
              [](const SuggestEntry& a, const SuggestEntry& b) { return a.str < b.str; });
    for (const auto& e : entries) {
      ValkeyModule_DigestAddStringBuffer(md, e.str.data(), e.str.size());
      uint64_t bits = 0;
      std::memcpy(&bits, &e.score, sizeof(bits));
      ValkeyModule_DigestAddLongLong(md, static_cast<long long>(bits));
      ValkeyModule_DigestAddStringBuffer(md, e.payload.data(), e.payload.size());
    }
  }
  ValkeyModule_DigestEndSequence(md);
}

// Migrate any legacy AUX-stored SuggestDict entry lazily into a real DB key on first access.
void MaybeAdoptLegacyAuxSuggestDict(ValkeyModuleCtx* ctx, const std::string& dict_name,
                                    ValkeyModuleKey* key, SuggestDict*& dict_out) {
  if (dict_out || !ctx || !key || !g_sug_dict_type) return;
  std::unique_lock<std::shared_mutex> lk(GetSuggestDictsMutex());
  auto it = GetSuggestDicts().find(dict_name);
  if (it == GetSuggestDicts().end()) return;
  auto* migrated = new SuggestDict();
  for (const auto& e : it->second.DumpAll()) {
    migrated->Add(e.str, e.score, false, e.payload);
  }
  GetSuggestDicts().erase(it);
  g_live_sug_dicts.fetch_add(1, std::memory_order_relaxed);
  ValkeyModule_ModuleTypeSetValue(key, g_sug_dict_type, migrated);
  dict_out = migrated;
}

void ReplicateSugApplyAdd(ValkeyModuleCtx* ctx, const std::string& dict_name,
                          const std::string& str, double score, bool incr,
                          const std::string& payload) {
  if (!ctx) return;
  char score_buf[64];
  int sn = std::snprintf(score_buf, sizeof(score_buf), "%.17g", score);
  std::string score_s = (sn > 0) ? std::string(score_buf, static_cast<size_t>(sn)) : "0";
  const char* incr_s = incr ? "1" : "0";
  ValkeyModule_Replicate(ctx, "FT._SUGAPPLY", "bcbccb",
                         dict_name.data(), dict_name.size(),
                         "ADD",
                         str.data(), str.size(),
                         score_s.c_str(),
                         incr_s,
                         payload.data(), payload.size());
}

void ReplicateSugApplyDel(ValkeyModuleCtx* ctx, const std::string& dict_name,
                          const std::string& str) {
  if (!ctx) return;
  ValkeyModule_Replicate(ctx, "FT._SUGAPPLY", "bcb",
                         dict_name.data(), dict_name.size(),
                         "DEL",
                         str.data(), str.size());
}

}  // namespace

bool RegisterSuggestDataType(ValkeyModuleCtx* ctx) {
  ValkeyModuleTypeMethods tm = {};
  tm.version = VALKEYMODULE_TYPE_METHOD_VERSION;
  tm.rdb_load = RdbLoadSuggestDict;
  tm.rdb_save = RdbSaveSuggestDict;
  tm.aof_rewrite = AofRewriteSuggestDict;
  tm.free = FreeSuggestDict;
  tm.mem_usage2 = MemUsageSuggestDict2;
  tm.copy2 = CopySuggestDict2;
  tm.digest = DigestSuggestDict;
  g_sug_dict_type = ValkeyModule_CreateDataType(ctx, "GmSugDict", kSugDictEncVer, &tm);
  return g_sug_dict_type != nullptr;
}

size_t GetLiveSuggestDictCount() {
  return g_live_sug_dicts.load(std::memory_order_relaxed);
}

void ClearSuggestChunkStaging(int dbnum) {
  auto& st = GetSugStaging();
  if (dbnum < 0) {
    st.entries.clear();
    st.total_bytes = 0;
    return;
  }
  for (auto it = st.entries.begin(); it != st.entries.end();) {
    if (it->first.first == dbnum) {
      st.total_bytes -= std::min(st.total_bytes, it->second.total_bytes);
      it = st.entries.erase(it);
    } else {
      ++it;
    }
  }
}

void ClearSuggestChunkStagingForSlotRanges(const ValkeyModuleSlotRange* ranges, uint32_t count) {
  auto& st = GetSugStaging();
  if (st.entries.empty()) return;
  if (!ranges || count == 0) {
    st.entries.clear();
    st.total_bytes = 0;
    return;
  }
  for (auto it = st.entries.begin(); it != st.entries.end();) {
    int slot = ValkeyModule_ClusterKeySlotC(it->first.second.data(), it->first.second.size());
    bool match = false;
    for (uint32_t i = 0; i < count; ++i) {
      if (slot >= ranges[i].start && slot <= ranges[i].end) {
        match = true;
        break;
      }
    }
    if (match) {
      st.total_bytes -= std::min(st.total_bytes, it->second.total_bytes);
      it = st.entries.erase(it);
    } else {
      ++it;
    }
  }
}

int FtSugLoadCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 5) return ValkeyModule_WrongArity(ctx);
  int flags = ValkeyModule_GetContextFlags(ctx);
  const bool loading = (flags & VALKEYMODULE_CTX_FLAGS_LOADING) != 0;
  const bool replicated = (flags & VALKEYMODULE_CTX_FLAGS_REPLICATED) != 0;
  const bool slot_import = (flags & VALKEYMODULE_CTX_FLAGS_SLOT_IMPORT_CLIENT) != 0;
  if (!loading && !replicated && !slot_import) {
    return ValkeyModule_ReplyWithError(ctx, "ERR FT._SUGLOAD is only accepted while loading");
  }

  long long idx = 0, total = 0;
  if (ValkeyModule_StringToLongLong(argv[2], &idx) != VALKEYMODULE_OK ||
      ValkeyModule_StringToLongLong(argv[3], &total) != VALKEYMODULE_OK ||
      total <= 0 || total > 65536 || idx < 0 || idx >= total) {
    return ValkeyModule_ReplyWithError(ctx, "ERR invalid FT._SUGLOAD chunk index");
  }

  size_t plen = 0;
  const char* pdata = ValkeyModule_StringPtrLen(argv[4], &plen);
  std::string_view payload(pdata, plen);
  const std::string key_str(ArgView(argv[1]));
  const int db = ValkeyModule_GetSelectedDb(ctx);

  auto install_dict = [&](SuggestDict* dict) -> bool {
    auto* key = static_cast<ValkeyModuleKey*>(ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_WRITE));
    if (!key) {
      delete dict;
      return false;
    }
    if (dict->Len() == 0) {
      ValkeyModule_DeleteKey(key);
      ValkeyModule_CloseKey(key);
      delete dict;
      return true;
    }
    g_live_sug_dicts.fetch_add(1, std::memory_order_relaxed);
    ValkeyModule_ModuleTypeSetValue(key, g_sug_dict_type, dict);
    ValkeyModule_CloseKey(key);
    return true;
  };

  if (total == 1) {
    auto& st = GetSugStaging();
    auto sit = st.entries.find({db, key_str});
    if (sit != st.entries.end()) {
      st.total_bytes -= std::min(st.total_bytes, sit->second.total_bytes);
      st.entries.erase(sit);
    }
    SuggestDict* dict = DecodeSuggestDictBinary(payload);
    if (!dict || !install_dict(dict)) {
      return ValkeyModule_ReplyWithError(ctx, "ERR corrupt FT._SUGLOAD payload");
    }
    if (!loading) ValkeyModule_ReplicateVerbatim(ctx);
    return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
  }

  auto& st = GetSugStaging();
  const auto skey = std::make_pair(db, key_str);
  if (idx == 0) {
    auto it = st.entries.find(skey);
    if (it != st.entries.end()) {
      st.total_bytes -= std::min(st.total_bytes, it->second.total_bytes);
      st.entries.erase(it);
    }
    if (st.total_bytes + plen > kMaxSugStagingBytes) {
      return ValkeyModule_ReplyWithError(ctx, "ERR FT._SUGLOAD staging limit exceeded");
    }
    SugChunkStagingEntry e;
    e.total = static_cast<uint32_t>(total);
    e.chunks.emplace_back(payload.data(), payload.size());
    e.total_bytes = plen;
    st.total_bytes += plen;
    st.entries.emplace(skey, std::move(e));
    if (!loading && replicated && !slot_import) ValkeyModule_ReplicateVerbatim(ctx);
    return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
  }

  auto it = st.entries.find(skey);
  if (it == st.entries.end() || it->second.total != static_cast<uint32_t>(total) ||
      static_cast<long long>(it->second.chunks.size()) != idx) {
    return ValkeyModule_ReplyWithError(ctx, "ERR out-of-order FT._SUGLOAD chunk");
  }
  if (st.total_bytes + plen > kMaxSugStagingBytes) {
    return ValkeyModule_ReplyWithError(ctx, "ERR FT._SUGLOAD staging limit exceeded");
  }
  it->second.chunks.emplace_back(payload.data(), payload.size());
  it->second.total_bytes += plen;
  st.total_bytes += plen;

  if (idx + 1 < total) {
    if (!loading && replicated && !slot_import) ValkeyModule_ReplicateVerbatim(ctx);
    return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
  }

  std::string assembled;
  assembled.reserve(it->second.total_bytes);
  for (const auto& c : it->second.chunks) assembled.append(c);
  std::vector<std::string> chunks_copy = std::move(it->second.chunks);
  st.total_bytes -= std::min(st.total_bytes, it->second.total_bytes);
  st.entries.erase(it);

  SuggestDict* dict = DecodeSuggestDictBinary(assembled);
  if (!dict || !install_dict(dict)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR corrupt FT._SUGLOAD payload");
  }
  if (!loading) {
    if (replicated && !slot_import) {
      ValkeyModule_ReplicateVerbatim(ctx);
    } else {
      for (size_t i = 0; i < chunks_copy.size(); ++i) {
        ValkeyModule_Replicate(ctx, "FT._SUGLOAD", "sllb", argv[1], static_cast<long long>(i),
                               static_cast<long long>(chunks_copy.size()),
                               chunks_copy[i].data(), chunks_copy[i].size());
      }
    }
  }
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

int FtSugApplyCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 4) return ValkeyModule_WrongArity(ctx);
  int flags = ValkeyModule_GetContextFlags(ctx);
  const bool loading = (flags & VALKEYMODULE_CTX_FLAGS_LOADING) != 0;
  const bool replicated = (flags & VALKEYMODULE_CTX_FLAGS_REPLICATED) != 0;
  const bool slot_import = (flags & VALKEYMODULE_CTX_FLAGS_SLOT_IMPORT_CLIENT) != 0;
  if (!loading && !replicated && !slot_import) {
    return ValkeyModule_ReplyWithError(ctx, "ERR FT._SUGAPPLY is only accepted during replication");
  }

  std::string_view op = ArgView(argv[2]);
  auto* key = static_cast<ValkeyModuleKey*>(ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_WRITE));
  if (!key) return ValkeyModule_ReplyWithError(ctx, "ERR failed to open suggest key");
  int ktype = ValkeyModule_KeyType(key);
  SuggestDict* dict = nullptr;
  if (ktype != VALKEYMODULE_KEYTYPE_EMPTY) {
    if (ValkeyModule_ModuleTypeGetType(key) != g_sug_dict_type) {
      ValkeyModule_CloseKey(key);
      return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
    }
    dict = static_cast<SuggestDict*>(ValkeyModule_ModuleTypeGetValue(key));
  }

  if (MatchArg(op, "ADD")) {
    if (argc != 7) {
      ValkeyModule_CloseKey(key);
      return ValkeyModule_WrongArity(ctx);
    }
    std::string str = ArgStr(argv[3]);
    if (str.size() > SuggestDict::kMaxSuggestionBytes) {
      ValkeyModule_CloseKey(key);
      return ValkeyModule_ReplyWithError(ctx, "ERR suggestion exceeds maximum length");
    }
    std::string score_s = ArgStr(argv[4]);
    char* ep = nullptr;
    double score = std::strtod(score_s.c_str(), &ep);
    if (score_s.empty() || *ep != '\0' || !std::isfinite(score)) {
      ValkeyModule_CloseKey(key);
      return ValkeyModule_ReplyWithError(ctx, "ERR invalid score");
    }
    bool incr = (ArgView(argv[5]) == "1");
    std::string payload = ArgStr(argv[6]);
    if (payload.size() > kMaxSugPayloadBytes) {
      ValkeyModule_CloseKey(key);
      return ValkeyModule_ReplyWithError(ctx, "ERR suggestion payload exceeds maximum length");
    }
    if (dict) {
      bool is_new = true;
      if (!dict->CanAdd(str, score, incr, &is_new)) {
        ValkeyModule_CloseKey(key);
        return ValkeyModule_ReplyWithError(ctx, "ERR suggestion score overflow");
      }
      if (is_new && dict->Len() >= kMaxSugLoadEntries) {
        ValkeyModule_CloseKey(key);
        return ValkeyModule_ReplyWithError(ctx, "ERR suggestion dictionary entry limit exceeded");
      }
    } else {
      dict = new SuggestDict();
      g_live_sug_dicts.fetch_add(1, std::memory_order_relaxed);
      ValkeyModule_ModuleTypeSetValue(key, g_sug_dict_type, dict);
    }
    dict->Add(str, score, incr, payload);
    ValkeyModule_CloseKey(key);
    if (!loading) ValkeyModule_ReplicateVerbatim(ctx);
    return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
  }

  if (MatchArg(op, "DEL")) {
    if (argc != 4) {
      ValkeyModule_CloseKey(key);
      return ValkeyModule_WrongArity(ctx);
    }
    std::string str = ArgStr(argv[3]);
    if (dict) {
      dict->Del(str);
      if (dict->Len() == 0) {
        ValkeyModule_DeleteKey(key);
      }
    }
    ValkeyModule_CloseKey(key);
    if (!loading) ValkeyModule_ReplicateVerbatim(ctx);
    return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
  }

  ValkeyModule_CloseKey(key);
  return ValkeyModule_ReplyWithError(ctx, "ERR invalid FT._SUGAPPLY op");
}

bool ApplyLocalSuggestCommand(ValkeyModuleCtx* ctx,
                              const std::string& cmd_name,
                              const std::vector<std::string>& args,
                              bool& out_mutated,
                              gemini_search::RpcSuggestResponse& resp) {
  out_mutated = false;
  resp = gemini_search::RpcSuggestResponse{};
  if (!ctx || !g_sug_dict_type) {
    resp.error_msg = "ERR suggest subsystem unavailable";
    return false;
  }
  const bool loading = (ValkeyModule_GetContextFlags(ctx) & VALKEYMODULE_CTX_FLAGS_LOADING) != 0;

  if (MatchArg(cmd_name, "FT.SUGADD")) {
    if (args.size() < 3) {
      resp.error_msg = "ERR wrong number of arguments for 'FT.SUGADD' command";
      return false;
    }
    if (args[1].size() > SuggestDict::kMaxSuggestionBytes) {
      resp.error_msg = "ERR suggestion exceeds maximum length";
      return false;
    }
    char* ep = nullptr;
    double score = std::strtod(args[2].c_str(), &ep);
    if (args[2].empty() || *ep != '\0' || !std::isfinite(score)) {
      resp.error_msg = "ERR invalid score";
      return false;
    }
    bool incr = false;
    std::string payload;
    for (size_t i = 3; i < args.size(); i++) {
      if (MatchArg(args[i], "INCR")) {
        incr = true;
      } else if (MatchArg(args[i], "PAYLOAD") && i + 1 < args.size()) {
        i++;
        payload = args[i];
      }
    }
    if (payload.size() > kMaxSugPayloadBytes) {
      resp.error_msg = "ERR suggestion payload exceeds maximum length";
      return false;
    }
    ValkeyModuleString* kstr = ValkeyModule_CreateString(ctx, args[0].data(), args[0].size());
    auto* key = static_cast<ValkeyModuleKey*>(ValkeyModule_OpenKey(ctx, kstr, VALKEYMODULE_WRITE));
    ValkeyModule_FreeString(ctx, kstr);
    if (!key) {
      resp.error_msg = "ERR failed to open suggest key";
      return false;
    }
    int ktype = ValkeyModule_KeyType(key);
    SuggestDict* dict = nullptr;
    if (ktype != VALKEYMODULE_KEYTYPE_EMPTY) {
      if (ValkeyModule_ModuleTypeGetType(key) != g_sug_dict_type) {
        ValkeyModule_CloseKey(key);
        resp.error_msg = VALKEYMODULE_ERRORMSG_WRONGTYPE;
        return false;
      }
      dict = static_cast<SuggestDict*>(ValkeyModule_ModuleTypeGetValue(key));
    } else {
      MaybeAdoptLegacyAuxSuggestDict(ctx, args[0], key, dict);
    }
    if (dict) {
      bool is_new = true;
      if (!dict->CanAdd(args[1], score, incr, &is_new)) {
        ValkeyModule_CloseKey(key);
        resp.error_msg = "ERR suggestion score overflow";
        return false;
      }
      if (is_new && dict->Len() >= kMaxSugLoadEntries) {
        ValkeyModule_CloseKey(key);
        resp.error_msg = "ERR suggestion dictionary entry limit exceeded";
        return false;
      }
    } else {
      dict = new SuggestDict();
      g_live_sug_dicts.fetch_add(1, std::memory_order_relaxed);
      ValkeyModule_ModuleTypeSetValue(key, g_sug_dict_type, dict);
    }
    dict->Add(args[1], score, incr, payload);
    size_t new_len = dict->Len();
    ValkeyModule_CloseKey(key);
    out_mutated = true;
    if (!loading) {
      ReplicateSugApplyAdd(ctx, args[0], args[1], score, incr, payload);
    }
    resp.ok = true;
    resp.int_reply = static_cast<int64_t>(new_len);
    return true;
  }

  if (MatchArg(cmd_name, "FT.SUGDEL")) {
    if (args.size() != 2) {
      resp.error_msg = "ERR wrong number of arguments for 'FT.SUGDEL' command";
      return false;
    }
    ValkeyModuleString* kstr = ValkeyModule_CreateString(ctx, args[0].data(), args[0].size());
    auto* key = static_cast<ValkeyModuleKey*>(ValkeyModule_OpenKey(ctx, kstr, VALKEYMODULE_WRITE));
    ValkeyModule_FreeString(ctx, kstr);
    if (!key) {
      resp.error_msg = "ERR failed to open suggest key";
      return false;
    }
    int ktype = ValkeyModule_KeyType(key);
    SuggestDict* dict = nullptr;
    if (ktype != VALKEYMODULE_KEYTYPE_EMPTY) {
      if (ValkeyModule_ModuleTypeGetType(key) != g_sug_dict_type) {
        ValkeyModule_CloseKey(key);
        resp.error_msg = VALKEYMODULE_ERRORMSG_WRONGTYPE;
        return false;
      }
      dict = static_cast<SuggestDict*>(ValkeyModule_ModuleTypeGetValue(key));
    } else {
      MaybeAdoptLegacyAuxSuggestDict(ctx, args[0], key, dict);
    }
    bool removed = false;
    if (dict) {
      removed = dict->Del(args[1]);
      if (dict->Len() == 0) {
        ValkeyModule_DeleteKey(key);
      }
    }
    ValkeyModule_CloseKey(key);
    out_mutated = removed;
    if (removed && !loading) {
      ReplicateSugApplyDel(ctx, args[0], args[1]);
    }
    resp.ok = true;
    resp.int_reply = removed ? 1 : 0;
    return true;
  }

  if (MatchArg(cmd_name, "FT.SUGLEN")) {
    if (args.size() != 1) {
      resp.error_msg = "ERR wrong number of arguments for 'FT.SUGLEN' command";
      return false;
    }
    ValkeyModuleString* kstr = ValkeyModule_CreateString(ctx, args[0].data(), args[0].size());
    auto* key = static_cast<ValkeyModuleKey*>(ValkeyModule_OpenKey(ctx, kstr, VALKEYMODULE_READ));
    ValkeyModule_FreeString(ctx, kstr);
    size_t len = 0;
    if (key) {
      int ktype = ValkeyModule_KeyType(key);
      if (ktype != VALKEYMODULE_KEYTYPE_EMPTY) {
        if (ValkeyModule_ModuleTypeGetType(key) != g_sug_dict_type) {
          ValkeyModule_CloseKey(key);
          resp.error_msg = VALKEYMODULE_ERRORMSG_WRONGTYPE;
          return false;
        }
        auto* dict = static_cast<const SuggestDict*>(ValkeyModule_ModuleTypeGetValue(key));
        if (dict) len = dict->Len();
      } else {
        std::shared_lock<std::shared_mutex> lk(GetSuggestDictsMutex());
        auto it = GetSuggestDicts().find(args[0]);
        if (it != GetSuggestDicts().end()) len = it->second.Len();
      }
      ValkeyModule_CloseKey(key);
    }
    resp.ok = true;
    resp.int_reply = static_cast<int64_t>(len);
    return true;
  }

  if (MatchArg(cmd_name, "FT.SUGGET")) {
    if (args.size() < 2) {
      resp.error_msg = "ERR wrong number of arguments for 'FT.SUGGET' command";
      return false;
    }
    bool fuzzy = false;
    size_t max_results = 5;
    for (size_t i = 2; i < args.size(); i++) {
      if (MatchArg(args[i], "FUZZY")) {
        fuzzy = true;
      } else if (MatchArg(args[i], "MAX") && i + 1 < args.size()) {
        i++;
        char* ep = nullptr;
        long v = std::strtol(args[i].c_str(), &ep, 10);
        if (*ep == '\0' && v > 0) max_results = static_cast<size_t>(v);
      }
    }
    ValkeyModuleString* kstr = ValkeyModule_CreateString(ctx, args[0].data(), args[0].size());
    auto* key = static_cast<ValkeyModuleKey*>(ValkeyModule_OpenKey(ctx, kstr, VALKEYMODULE_READ));
    ValkeyModule_FreeString(ctx, kstr);
    resp.ok = true;
    if (key) {
      int ktype = ValkeyModule_KeyType(key);
      if (ktype != VALKEYMODULE_KEYTYPE_EMPTY) {
        if (ValkeyModule_ModuleTypeGetType(key) != g_sug_dict_type) {
          ValkeyModule_CloseKey(key);
          resp.ok = false;
          resp.error_msg = VALKEYMODULE_ERRORMSG_WRONGTYPE;
          return false;
        }
        auto* dict = static_cast<const SuggestDict*>(ValkeyModule_ModuleTypeGetValue(key));
        if (dict) {
          auto results = dict->Get(args[1], fuzzy, max_results);
          resp.entries.reserve(results.size());
          for (auto& e : results) {
            resp.entries.push_back({std::move(e.str), e.score, std::move(e.payload)});
          }
        }
      } else {
        std::shared_lock<std::shared_mutex> lk(GetSuggestDictsMutex());
        auto it = GetSuggestDicts().find(args[0]);
        if (it != GetSuggestDicts().end()) {
          auto results = it->second.Get(args[1], fuzzy, max_results);
          resp.entries.reserve(results.size());
          for (auto& e : results) {
            resp.entries.push_back({std::move(e.str), e.score, std::move(e.payload)});
          }
        }
      }
      ValkeyModule_CloseKey(key);
    }
    return true;
  }

  resp.error_msg = "ERR unsupported suggest command: " + cmd_name;
  return false;
}

// FT.SUGADD <dict> <string> <score> [INCR] [PAYLOAD <payload>]
int FtSugAddCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv,
                           int argc) {
  if (argc < 4) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  std::string dict_name(ArgView(argv[1]));
  if (ArgView(argv[2]).size() > SuggestDict::kMaxSuggestionBytes) {
    return ValkeyModule_ReplyWithError(ctx, "ERR suggestion exceeds maximum length");
  }
  std::string score_str(ArgView(argv[3]));
  char* ep = nullptr;
  double score_check = std::strtod(score_str.c_str(), &ep);
  if (score_str.empty() || *ep != '\0' || !std::isfinite(score_check)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR invalid score");
  }
  for (int i = 4; i < argc; i++) {
    if (MatchArg(ArgView(argv[i]), "PAYLOAD") && i + 1 < argc) {
      i++;
      if (ArgView(argv[i]).size() > kMaxSugPayloadBytes) {
        return ValkeyModule_ReplyWithError(ctx, "ERR suggestion payload exceeds maximum length");
      }
    }
  }

  std::vector<std::string> args;
  args.reserve(static_cast<size_t>(argc - 1));
  for (int i = 1; i < argc; i++) args.emplace_back(ArgView(argv[i]));

  int ctx_flags = ValkeyModule_GetContextFlags(ctx);
  bool is_replay_or_loading = (ctx_flags & (VALKEYMODULE_CTX_FLAGS_REPLICATED |
                                            VALKEYMODULE_CTX_FLAGS_LOADING |
                                            VALKEYMODULE_CTX_FLAGS_SLOT_IMPORT_CLIENT)) != 0;
  if (!is_replay_or_loading && gemini_search::ClusterManager::Instance().IsClusterScatterEnabled()) {
    gemini_search::ClusterSuggestPlan splan;
    splan.cmd_name = "FT.SUGADD";
    splan.args = std::move(args);
    splan.dict_name = dict_name;
    splan.is_write = true;
    return gemini_search::ExecuteClusterSuggest(ctx, std::move(splan));
  }

  bool mutated = false;
  gemini_search::RpcSuggestResponse resp;
  if (!ApplyLocalSuggestCommand(ctx, "FT.SUGADD", args, mutated, resp)) {
    return ValkeyModule_ReplyWithError(ctx, resp.error_msg.c_str());
  }
  return ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(resp.int_reply));
}

// FT.SUGGET <dict> <prefix> [FUZZY] [WITHSCORES] [WITHPAYLOADS] [MAX <n>]
int FtSugGetCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv,
                           int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  std::string dict_name(ArgView(argv[1]));
  bool withscores = false;
  bool withpayloads = false;
  for (int i = 3; i < argc; i++) {
    if (MatchArg(ArgView(argv[i]), "WITHSCORES")) withscores = true;
    else if (MatchArg(ArgView(argv[i]), "WITHPAYLOADS")) withpayloads = true;
  }

  std::vector<std::string> args;
  args.reserve(static_cast<size_t>(argc - 1));
  for (int i = 1; i < argc; i++) args.emplace_back(ArgView(argv[i]));

  if (gemini_search::ClusterManager::Instance().IsClusterScatterEnabled()) {
    gemini_search::ClusterSuggestPlan splan;
    splan.cmd_name = "FT.SUGGET";
    splan.args = std::move(args);
    splan.dict_name = dict_name;
    splan.is_write = false;
    splan.sugget_withscores = withscores;
    splan.sugget_withpayloads = withpayloads;
    return gemini_search::ExecuteClusterSuggest(ctx, std::move(splan));
  }

  bool mutated = false;
  gemini_search::RpcSuggestResponse resp;
  if (!ApplyLocalSuggestCommand(ctx, "FT.SUGGET", args, mutated, resp)) {
    return ValkeyModule_ReplyWithError(ctx, resp.error_msg.c_str());
  }

  long multiplier = 1 + (withscores ? 1 : 0) + (withpayloads ? 1 : 0);
  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(resp.entries.size()) * multiplier);
  for (const auto& entry : resp.entries) {
    ValkeyModule_ReplyWithCString(ctx, entry.str.c_str());
    if (withscores) ValkeyModule_ReplyWithCString(ctx, std::to_string(entry.score).c_str());
    if (withpayloads) ValkeyModule_ReplyWithCString(ctx, entry.payload.c_str());
  }
  return VALKEYMODULE_OK;
}

// FT.SUGDEL <dict> <string>
int FtSugDelCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv,
                           int argc) {
  if (argc != 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  std::string dict_name(ArgView(argv[1]));
  std::vector<std::string> args = {dict_name, ArgStr(argv[2])};

  int ctx_flags = ValkeyModule_GetContextFlags(ctx);
  bool is_replay_or_loading = (ctx_flags & (VALKEYMODULE_CTX_FLAGS_REPLICATED |
                                            VALKEYMODULE_CTX_FLAGS_LOADING |
                                            VALKEYMODULE_CTX_FLAGS_SLOT_IMPORT_CLIENT)) != 0;
  if (!is_replay_or_loading && gemini_search::ClusterManager::Instance().IsClusterScatterEnabled()) {
    gemini_search::ClusterSuggestPlan splan;
    splan.cmd_name = "FT.SUGDEL";
    splan.args = std::move(args);
    splan.dict_name = dict_name;
    splan.is_write = true;
    return gemini_search::ExecuteClusterSuggest(ctx, std::move(splan));
  }

  bool mutated = false;
  gemini_search::RpcSuggestResponse resp;
  if (!ApplyLocalSuggestCommand(ctx, "FT.SUGDEL", args, mutated, resp)) {
    return ValkeyModule_ReplyWithError(ctx, resp.error_msg.c_str());
  }
  return ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(resp.int_reply));
}

// FT.SUGLEN <dict>
int FtSugLenCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv,
                           int argc) {
  if (argc != 2) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  std::string dict_name(ArgView(argv[1]));
  std::vector<std::string> args = {dict_name};

  if (gemini_search::ClusterManager::Instance().IsClusterScatterEnabled()) {
    gemini_search::ClusterSuggestPlan splan;
    splan.cmd_name = "FT.SUGLEN";
    splan.args = std::move(args);
    splan.dict_name = dict_name;
    splan.is_write = false;
    return gemini_search::ExecuteClusterSuggest(ctx, std::move(splan));
  }

  bool mutated = false;
  gemini_search::RpcSuggestResponse resp;
  if (!ApplyLocalSuggestCommand(ctx, "FT.SUGLEN", args, mutated, resp)) {
    return ValkeyModule_ReplyWithError(ctx, resp.error_msg.c_str());
  }
  return ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(resp.int_reply));
}

bool ApplyLocalDictAdd(const std::vector<std::string>& args, int64_t& out_added,
                       std::string& err_out) {
  if (args.size() < 2) {
    err_out = "ERR wrong number of arguments for 'FT.DICTADD' command";
    return false;
  }
  const std::string& dict_name = args[0];
  std::vector<std::string> terms(args.begin() + 1, args.end());
  std::unique_lock<std::shared_mutex> lk(GetTermDictsMutex());
  out_added = static_cast<int64_t>(GetTermDicts()[dict_name].Add(terms));
  return true;
}

bool ApplyLocalDictDel(const std::vector<std::string>& args, int64_t& out_removed,
                       std::string& err_out) {
  if (args.size() < 2) {
    err_out = "ERR wrong number of arguments for 'FT.DICTDEL' command";
    return false;
  }
  const std::string& dict_name = args[0];
  std::unique_lock<std::shared_mutex> lk(GetTermDictsMutex());
  auto it = GetTermDicts().find(dict_name);
  if (it == GetTermDicts().end()) {
    out_removed = 0;
    return true;
  }
  std::vector<std::string> terms(args.begin() + 1, args.end());
  out_removed = static_cast<int64_t>(it->second.Del(terms));
  return true;
}

bool ApplyLocalSynUpdate(const std::vector<std::string>& args, std::string& err_out) {
  if (args.size() < 3) {
    err_out = "ERR wrong number of arguments for 'FT.SYNUPDATE' command";
    return false;
  }
  std::string idx_str = ResolveAlias(args[0]);
  std::shared_lock<std::shared_mutex> lk(GetIndicesMutex());
  auto it = GetIndices().find(idx_str);
  if (it == GetIndices().end()) {
    err_out = "ERR index not found";
    return false;
  }
  std::unique_lock<std::shared_mutex> idx_lk(it->second->Mutex());
  // Synonyms expand at query time, so no initial scan is required.
  const size_t first = MatchArg(args[2], "SKIPINITIALSCAN") ? 3 : 2;
  if (first == args.size()) {
    err_out = "ERR FT.SYNUPDATE requires at least one term";
    return false;
  }
  std::vector<std::string> terms(args.begin() + first, args.end());
  it->second->synonyms.Update(args[1], terms);
  return true;
}

// FT.DICTADD <dict> <term> [term ...]
int FtDictAddCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv,
                            int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  std::vector<std::string> args;
  args.reserve(static_cast<size_t>(argc - 1));
  for (int i = 1; i < argc; i++) args.emplace_back(ArgView(argv[i]));

  int ctx_flags = ValkeyModule_GetContextFlags(ctx);
  bool is_replica_or_replay = (ctx_flags & (VALKEYMODULE_CTX_FLAGS_REPLICATED |
                                            VALKEYMODULE_CTX_FLAGS_REPLICA |
                                            VALKEYMODULE_CTX_FLAGS_LOADING |
                                            VALKEYMODULE_CTX_FLAGS_SLOT_IMPORT_CLIENT)) != 0;
  if (!is_replica_or_replay && gemini_search::ClusterManager::Instance().IsClusterScatterEnabled()) {
    return gemini_search::ExecuteClusterDdl(
        ctx, gemini_search::RpcOpCode::kRpcDdlDict, "FT.DICTADD", args, /*reply_integer=*/true);
  }

  int64_t added = 0;
  std::string err;
  if (!ApplyLocalDictAdd(args, added, err)) {
    return ValkeyModule_ReplyWithError(ctx, err.c_str());
  }
  if (added > 0) {
    ValkeyModule_ReplicateVerbatim(ctx);
    if (gemini_search::ClusterManager::Instance().IsClusterMode() && !is_replica_or_replay) {
      PersistAndReplicateSchemaEpoch(
          ctx, gemini_search::ClusterManager::Instance().AdvanceSchemaEpoch());
    }
  }
  return ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(added));
}

// FT.DICTDEL <dict> <term> [term ...]
int FtDictDelCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv,
                            int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  std::vector<std::string> args;
  args.reserve(static_cast<size_t>(argc - 1));
  for (int i = 1; i < argc; i++) args.emplace_back(ArgView(argv[i]));

  int ctx_flags = ValkeyModule_GetContextFlags(ctx);
  bool is_replica_or_replay = (ctx_flags & (VALKEYMODULE_CTX_FLAGS_REPLICATED |
                                            VALKEYMODULE_CTX_FLAGS_REPLICA |
                                            VALKEYMODULE_CTX_FLAGS_LOADING |
                                            VALKEYMODULE_CTX_FLAGS_SLOT_IMPORT_CLIENT)) != 0;
  if (!is_replica_or_replay && gemini_search::ClusterManager::Instance().IsClusterScatterEnabled()) {
    return gemini_search::ExecuteClusterDdl(
        ctx, gemini_search::RpcOpCode::kRpcDdlDict, "FT.DICTDEL", args, /*reply_integer=*/true);
  }

  int64_t removed = 0;
  std::string err;
  if (!ApplyLocalDictDel(args, removed, err)) {
    return ValkeyModule_ReplyWithError(ctx, err.c_str());
  }
  if (removed > 0) {
    ValkeyModule_ReplicateVerbatim(ctx);
    if (gemini_search::ClusterManager::Instance().IsClusterMode() && !is_replica_or_replay) {
      PersistAndReplicateSchemaEpoch(
          ctx, gemini_search::ClusterManager::Instance().AdvanceSchemaEpoch());
    }
  }
  return ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(removed));
}

// FT.DICTDUMP <dict>
int FtDictDumpCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv,
                             int argc) {
  if (argc != 2) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  std::string dict_name(ArgView(argv[1]));
  std::vector<std::string> terms;
  {
    std::shared_lock<std::shared_mutex> dlk(GetTermDictsMutex());
    auto it = GetTermDicts().find(dict_name);
    if (it == GetTermDicts().end()) {
      ValkeyModule_ReplyWithArray(ctx, 0);
      return VALKEYMODULE_OK;
    }
    terms = it->second.Dump();
  }
  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(terms.size()));
  for (auto& t : terms) ValkeyModule_ReplyWithCString(ctx, t.c_str());
  return VALKEYMODULE_OK;
}

// FT.SYNUPDATE <index> <group_id> [SKIPINITIALSCAN] <term> [term ...]
int FtSynUpdateCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv,
                               int argc) {
  if (argc < 4 || (argc == 4 && MatchArg(ArgView(argv[3]), "SKIPINITIALSCAN"))) {
    return ValkeyModule_WrongArity(ctx);
  }
  ValkeyModule_AutoMemory(ctx);

  std::vector<std::string> args;
  args.reserve(static_cast<size_t>(argc - 1));
  for (int i = 1; i < argc; i++) args.emplace_back(ArgView(argv[i]));

  std::string idx_str = ResolveAlias(args[0]);
  {
    std::shared_lock<std::shared_mutex> lk(GetIndicesMutex());
    if (GetIndices().find(idx_str) == GetIndices().end()) {
      return ValkeyModule_ReplyWithError(ctx, "ERR index not found");
    }
  }

  int ctx_flags = ValkeyModule_GetContextFlags(ctx);
  bool is_replica_or_replay = (ctx_flags & (VALKEYMODULE_CTX_FLAGS_REPLICATED |
                                            VALKEYMODULE_CTX_FLAGS_REPLICA |
                                            VALKEYMODULE_CTX_FLAGS_LOADING |
                                            VALKEYMODULE_CTX_FLAGS_SLOT_IMPORT_CLIENT)) != 0;
  if (!is_replica_or_replay && gemini_search::ClusterManager::Instance().IsClusterScatterEnabled()) {
    return gemini_search::ExecuteClusterDdl(
        ctx, gemini_search::RpcOpCode::kRpcDdlSyn, "FT.SYNUPDATE", args, /*reply_integer=*/false);
  }

  std::string err;
  if (!ApplyLocalSynUpdate(args, err)) {
    return ValkeyModule_ReplyWithError(ctx, err.c_str());
  }
  ValkeyModule_ReplicateVerbatim(ctx);
  if (gemini_search::ClusterManager::Instance().IsClusterMode() && !is_replica_or_replay) {
    PersistAndReplicateSchemaEpoch(
        ctx, gemini_search::ClusterManager::Instance().AdvanceSchemaEpoch());
  }
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

// FT.SYNDUMP <index>
int FtSynDumpCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv,
                            int argc) {
  if (argc != 2) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto entry_ptr = GetIndexEntryShared(std::string(ArgView(argv[1])));
  if (!entry_ptr) return ValkeyModule_ReplyWithError(ctx, "ERR index not found");

  std::vector<std::pair<std::string, std::vector<std::string>>> groups;
  {
    std::shared_lock<std::shared_mutex> idx_lk(entry_ptr->Mutex());
    groups = entry_ptr->synonyms.Dump();
  }
  // Standard RediSearch FT.SYNDUMP format: [term, [group_id, ...], ...]
  std::map<std::string, std::vector<std::string>> term_groups;
  for (const auto& [gid, terms] : groups) {
    for (const auto& t : terms) {
      term_groups[t].push_back(gid);
    }
  }
  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(term_groups.size()) * 2);
  for (auto& [term, gids] : term_groups) {
    std::sort(gids.begin(), gids.end());
    gids.erase(std::unique(gids.begin(), gids.end()), gids.end());
    ValkeyModule_ReplyWithStringBuffer(ctx, term.data(), term.size());
    ValkeyModule_ReplyWithArray(ctx, static_cast<long>(gids.size()));
    for (const auto& gid : gids) {
      ValkeyModule_ReplyWithStringBuffer(ctx, gid.data(), gid.size());
    }
  }
  return VALKEYMODULE_OK;
}

gemini_search::RpcSpellCheckResponse ExecuteLocalSpellCheck(
    const gemini_search::RpcSpellCheckRequest& req) {
  gemini_search::RpcSpellCheckResponse resp;
  auto entry_ptr = GetIndexEntryShared(req.index_name);
  if (!entry_ptr) {
    resp.ok = false;
    resp.error_msg = "ERR index not found";
    return resp;
  }

  const auto& entry = *entry_ptr;
  std::shared_lock<std::shared_mutex> idx_lk(entry.Mutex());

  auto terms = TextIndex::Tokenize(req.query_str);
  std::unordered_set<std::string> known_local;
  for (const auto& f : entry.spec.fields) {
    if (f.type != FieldType::kText) continue;
    const auto* tidx = entry.text_indices.Get(f.name);
    if (!tidx) continue;
    for (const auto& term : terms) {
      if (!tidx->Lookup(term).empty()) known_local.insert(term);
    }
  }

  std::unordered_set<std::string> excluded;
  if (!req.exclude_dicts.empty()) {
    std::shared_lock<std::shared_mutex> dlk(GetTermDictsMutex());
    for (const auto& dname : req.exclude_dicts) {
      auto dit = GetTermDicts().find(dname);
      if (dit != GetTermDicts().end()) {
        for (auto& dt : dit->second.Dump()) {
          excluded.insert(std::move(dt));
        }
      }
    }
  }

  resp.ok = true;
  resp.known_terms.assign(known_local.begin(), known_local.end());
  std::sort(resp.known_terms.begin(), resp.known_terms.end());

  std::unordered_set<std::string> processed_terms;
  for (const auto& term : terms) {
    if (known_local.count(term) || excluded.count(term)) continue;
    if (!processed_terms.insert(term).second) continue;

    std::unordered_map<std::string, double> suggestion_scores;
    double denom = static_cast<double>(std::max<size_t>(1, entry.doc_store.Size()));
    for (const auto& f : entry.spec.fields) {
      if (f.type != FieldType::kText) continue;
      const auto* tidx = entry.text_indices.Get(f.name);
      if (!tidx) continue;
      auto fuzzy_terms = tidx->FuzzyTermsWithDf(term, req.max_dist);
      for (const auto& [cand, df] : fuzzy_terms) {
        suggestion_scores[cand] += static_cast<double>(df) / denom;
      }
    }

    gemini_search::RpcSpellCheckTermSugs ts;
    ts.term = term;
    ts.suggestions.reserve(suggestion_scores.size());
    for (auto& [sug, sc] : suggestion_scores) {
      if (!excluded.count(sug)) ts.suggestions.emplace_back(sug, sc);
    }
    resp.term_suggestions.push_back(std::move(ts));
  }
  return resp;
}

// FT.SPELLCHECK <index> <query> [DISTANCE <d>] [TERMS INCLUDE|EXCLUDE <dict>]
int FtSpellCheckCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv,
                               int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  std::string idx_str = ResolveAlias(std::string(ArgView(argv[1])));
  auto entry_ptr = GetIndexEntryShared(idx_str);
  if (!entry_ptr) return ValkeyModule_ReplyWithError(ctx, "ERR index not found");
  auto& entry = *entry_ptr;

  std::string query_str(ArgView(argv[2]));
  int max_dist = 1;
  std::vector<std::string> include_dicts;
  std::vector<std::string> exclude_dicts;

  for (int i = 3; i < argc; i++) {
    if (MatchArg(ArgView(argv[i]), "DISTANCE") && i + 1 < argc) {
      i++;
      char* ep = nullptr;
      max_dist = static_cast<int>(std::strtol(std::string(ArgView(argv[i])).c_str(), &ep, 10));
    } else if (MatchArg(ArgView(argv[i]), "TERMS") && i + 2 < argc) {
      i++;
      bool is_include = MatchArg(ArgView(argv[i]), "INCLUDE");
      i++;
      std::string dict_name(ArgView(argv[i]));
      if (is_include) include_dicts.push_back(dict_name);
      else exclude_dicts.push_back(dict_name);
    }
  }

  if (gemini_search::ClusterManager::Instance().IsClusterScatterEnabled()) {
    gemini_search::RpcSpellCheckRequest req;
    req.index_name = idx_str;
    req.query_str = std::move(query_str);
    req.max_dist = max_dist;
    req.include_dicts = std::move(include_dicts);
    req.exclude_dicts = std::move(exclude_dicts);
    return gemini_search::ExecuteClusterSpellCheck(ctx, std::move(req));
  }

  // Tokenize query
  auto terms = TextIndex::Tokenize(query_str);

  std::shared_lock<std::shared_mutex> idx_lk(entry.Mutex());

  // Collect known terms from index
  std::unordered_set<std::string> index_terms;
  for (auto& f : entry.spec.fields) {
    if (f.type != FieldType::kText) continue;
    const auto* tidx = entry.text_indices.Get(f.name);
    if (!tidx) continue;
    for (auto& term : terms) {
      auto docs = tidx->Lookup(term);
      if (!docs.empty()) index_terms.insert(term);
    }
  }

  // Snapshot include & exclude dictionary terms under shared_lock
  std::vector<std::string> include_terms;
  std::unordered_set<std::string> excluded;
  {
    std::shared_lock<std::shared_mutex> dlk(GetTermDictsMutex());
    for (const auto& dname : include_dicts) {
      auto dit = GetTermDicts().find(dname);
      if (dit != GetTermDicts().end()) {
        for (const auto& term : terms) {
          if (dit->second.Contains(term)) index_terms.insert(term);
        }
        for (auto& dt : dit->second.Dump()) {
          include_terms.push_back(std::move(dt));
        }
      }
    }
    for (const auto& dname : exclude_dicts) {
      auto dit = GetTermDicts().find(dname);
      if (dit != GetTermDicts().end()) {
        for (auto& dt : dit->second.Dump()) {
          excluded.insert(std::move(dt));
        }
      }
    }
  }

  // For each misspelled term, find suggestions from index & include dicts, excluding exclude_dicts
  struct SpellSuggestion {
    std::string term;
    std::vector<std::pair<double, std::string>> suggestions;
  };
  std::vector<SpellSuggestion> results;

  for (auto& term : terms) {
    if (index_terms.count(term) || excluded.count(term)) continue;

    SpellSuggestion ss;
    ss.term = term;

    std::unordered_map<std::string, double> suggestion_scores;
    double denom = static_cast<double>(std::max<size_t>(1, entry.doc_store.Size()));
    for (auto& f : entry.spec.fields) {
      if (f.type != FieldType::kText) continue;
      const auto* tidx = entry.text_indices.Get(f.name);
      if (!tidx) continue;
      auto fuzzy_terms = tidx->FuzzyTermsWithDf(term, max_dist);
      for (const auto& [cand, df] : fuzzy_terms) {
        suggestion_scores[cand] += static_cast<double>(df) / denom;
      }
    }

    for (const auto& dt : include_terms) {
      if (excluded.count(dt)) continue;
      int dist = TextIndex::LevenshteinDistance(term, dt);
      if (dist <= max_dist && dist > 0) {
        suggestion_scores[dt] += 1.0 / static_cast<double>(dist);
      }
    }

    for (auto& [sug, score] : suggestion_scores) {
      if (!excluded.count(sug))
        ss.suggestions.emplace_back(score, sug);
    }
    std::sort(ss.suggestions.begin(), ss.suggestions.end(),
              [](const auto& a, const auto& b) {
                if (a.first != b.first) return a.first > b.first;
                return a.second < b.second;
              });

    results.push_back(std::move(ss));
  }

  auto FormatSpellScore = [](double v) -> std::string {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.6g", v);
    return std::string(buf);
  };

  // Reply: array of [TERM, term, [[score, suggestion], ...]]
  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(results.size()));
  for (auto& ss : results) {
    ValkeyModule_ReplyWithArray(ctx, 3);
    ValkeyModule_ReplyWithSimpleString(ctx, "TERM");
    ValkeyModule_ReplyWithCString(ctx, ss.term.c_str());
    ValkeyModule_ReplyWithArray(ctx, static_cast<long>(ss.suggestions.size()));
    for (auto& [score, sug] : ss.suggestions) {
      ValkeyModule_ReplyWithArray(ctx, 2);
      auto score_str = FormatSpellScore(score);
      ValkeyModule_ReplyWithStringBuffer(ctx, score_str.data(), score_str.size());
      ValkeyModule_ReplyWithStringBuffer(ctx, sug.data(), sug.size());
    }
  }
  return VALKEYMODULE_OK;
}

// FT.CONFIG GET|SET <param> [value]
int FtConfigCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv,
                           int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto sub = ArgView(argv[1]);
  std::string param(ArgView(argv[2]));
  for (auto& c : param) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));

  if (MatchArg(sub, "GET")) {
    std::shared_lock<std::shared_mutex> lk(GetConfigMutex());
    if (param == "*") {
      ValkeyModule_ReplyWithArray(ctx, static_cast<long>(GetConfig().size()));
      for (auto& [k, v] : GetConfig()) {
        ValkeyModule_ReplyWithArray(ctx, 2);
        ValkeyModule_ReplyWithCString(ctx, k.c_str());
        ValkeyModule_ReplyWithCString(ctx, v.c_str());
      }
      return VALKEYMODULE_OK;
    }
    auto it = GetConfig().find(param);
    if (it == GetConfig().end()) {
      return ValkeyModule_ReplyWithError(ctx, "ERR unknown config parameter");
    }
    ValkeyModule_ReplyWithArray(ctx, 1);
    ValkeyModule_ReplyWithArray(ctx, 2);
    ValkeyModule_ReplyWithCString(ctx, it->first.c_str());
    ValkeyModule_ReplyWithCString(ctx, it->second.c_str());
    return VALKEYMODULE_OK;
  }

  if (MatchArg(sub, "SET")) {
    if (argc < 4) return ValkeyModule_WrongArity(ctx);
    int cflags = ValkeyModule_GetContextFlags(ctx);
    if ((cflags & VALKEYMODULE_CTX_FLAGS_REPLICA) &&
        (cflags & VALKEYMODULE_CTX_FLAGS_READONLY)) {
      return ValkeyModule_ReplyWithError(
          ctx, "READONLY You can't write against a read only replica.");
    }
    std::string val(ArgView(argv[3]));
    {
      std::shared_lock<std::shared_mutex> lk(GetConfigMutex());
      if (GetConfig().find(param) == GetConfig().end()) {
        return ValkeyModule_ReplyWithError(ctx, "ERR unknown config parameter");
      }
    }
    if (param == "DEFAULT_SCORER") {
      std::string up = val;
      for (auto& c : up) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
      if (up == "BM25STD") up = "BM25";
      if (up != "BM25" && up != "TFIDF" && up != "TFIDF.DOCNORM" &&
          up != "DISMAX" && up != "DOCSCORE") {
        return ValkeyModule_ReplyWithError(
            ctx, "ERR DEFAULT_SCORER must be BM25, TFIDF, TFIDF.DOCNORM, DISMAX, or DOCSCORE");
      }
      val = up;
    } else if (param == "ON_TIMEOUT") {
      if (MatchArg(val, "FAIL")) val = "FAIL";
      else if (MatchArg(val, "RETURN")) val = "RETURN";
      else return ValkeyModule_ReplyWithError(ctx, "ERR ON_TIMEOUT must be FAIL or RETURN");
    } else if (!SearchNumericValueInRange(param, val)) {
      return ValkeyModule_ReplyWithError(ctx, "ERR numeric config parameter out of range");
    } else if (param == "CLUSTER_ENABLED" || param == "CLUSTER_BM25_DFS") {
      if (val == "1" || MatchArg(val, "TRUE") || MatchArg(val, "YES")) {
        val = "1";
      } else if (val == "0" || MatchArg(val, "FALSE") || MatchArg(val, "NO")) {
        val = "0";
      } else {
        return ValkeyModule_ReplyWithError(ctx, "ERR parameter must be 0 or 1");
      }
      if (param == "CLUSTER_ENABLED") {
        gemini_search::ClusterManager::Instance().SetClusterEnabled(val == "1");
      }
    }
    {
      std::unique_lock<std::shared_mutex> lk(GetConfigMutex());
      GetConfig()[param] = std::move(val);
    }
    return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
  }

  return ValkeyModule_ReplyWithError(ctx, "ERR FT.CONFIG requires GET or SET");
}


// FT._DEBUG [CLUSTER [PING [timeout_ms]]]
int FtDebugCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc >= 2 && MatchArg(ArgView(argv[1]), "CLUSTER")) {
    return gemini_search::HandleDebugClusterCommand(ctx, argv, argc);
  }
  return ValkeyModule_ReplyWithSimpleString(ctx, "GeminiSearch OK");
}

