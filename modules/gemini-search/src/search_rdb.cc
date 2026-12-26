#include "search_rdb.h"
#include "cluster_codec.h"
#include "hnsw_index.h"
#include "search_commands.h"
#include "search_internal.h"
#include "search_config.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

constexpr uint64_t kMaxRdbFields = 4096;
constexpr uint64_t kMaxRdbDocs = 100000000;
constexpr uint64_t kMaxRdbDocFields = 65536;
constexpr uint64_t kMaxRdbAuxEntries = 10000000;

bool HasIoError(ValkeyModuleIO* rdb) {
  return ValkeyModule_IsIOError && ValkeyModule_IsIOError(rdb) != 0;
}

bool SafeLoadUnsigned(ValkeyModuleIO* rdb, uint64_t& out) {
  out = ValkeyModule_LoadUnsigned(rdb);
  return !HasIoError(rdb);
}

bool SafeLoadDouble(ValkeyModuleIO* rdb, double& out) {
  out = ValkeyModule_LoadDouble(rdb);
  return !HasIoError(rdb);
}

bool SafeLoadString(ValkeyModuleIO* rdb, std::string& out) {
  size_t len = 0;
  char* buf = ValkeyModule_LoadStringBuffer(rdb, &len);
  if (HasIoError(rdb) || !buf) {
    if (buf) ValkeyModule_Free(buf);
    return false;
  }
  out.assign(buf, len);
  ValkeyModule_Free(buf);
  return true;
}

// Graphs already contain trained HNSW codebooks, except in cluster
// member-only mode. Frozen FP32 samples are independent of graph contents.
void SavePqProgress(ValkeyModuleIO* rdb, const IndexEntry& entry, bool members_only) {
  std::vector<std::pair<const std::string*, const VectorIndexBase*>> fields;
  for (const auto& f : entry.spec.fields) {
    if (f.type != FieldType::kVector || f.vector_params.quantization != VectorQuantization::kPq) continue;
    const auto* index = entry.vector_indices.Get(f.name);
    if (!index) continue;
    const bool standalone_book = members_only || f.vector_params.algorithm == VectorAlgorithm::kFlat;
    if (!index->PqFrozenSamples().empty() ||
        (standalone_book && index->PqTrainingState() == gemini_search::PqState::kTrained)) {
      fields.emplace_back(&f.name, index);
    }
  }
  ValkeyModule_SaveUnsigned(rdb, fields.size());
  for (auto [name, index] : fields) {
    ValkeyModule_SaveStringBuffer(rdb, name->data(), name->size());
    auto samples = index->PqFrozenSamples();
    ValkeyModule_SaveUnsigned(rdb, samples.empty() ? 0 : 1);
    if (samples.empty()) {
      const auto book = index->SerializePqCodebook();
      ValkeyModule_SaveStringBuffer(rdb, book.data(), book.size());
    } else {
      ValkeyModule_SaveStringBuffer(rdb, reinterpret_cast<const char*>(samples.data()), samples.size_bytes());
    }
  }
}

bool LoadPqProgress(ValkeyModuleIO* rdb, IndexEntry& entry, bool members_only) {
  uint64_t count = 0;
  if (!SafeLoadUnsigned(rdb, count) || count > kMaxRdbFields) return false;
  std::unordered_set<std::string> seen;
  for (uint64_t i = 0; i < count; ++i) {
    std::string name, blob;
    uint64_t frozen = 0;
    if (!SafeLoadString(rdb, name) || !seen.insert(name).second || !SafeLoadUnsigned(rdb, frozen) || frozen > 1 ||
        !SafeLoadString(rdb, blob))
      return false;
    const auto* field = entry.spec.FindField(name);
    if (!field || field->type != FieldType::kVector || field->vector_params.quantization != VectorQuantization::kPq) {
      return false;
    }
    auto& index = entry.vector_indices.GetOrCreate(name, field->vector_params);
    if (frozen) {
      if (!index.RestorePqSamples(blob.data(), blob.size())) return false;
    } else {
      if (!members_only && field->vector_params.algorithm == VectorAlgorithm::kHnsw) return false;
      if (!index.InstallPqCodebook(blob.data(), blob.size())) return false;
    }
  }
  return true;
}

bool LoadHnswFields(ValkeyModuleIO* rdb, IndexEntry& entry, std::unordered_set<std::string>& skip_vector_fields,
                    uint64_t& out_hnsw_count) {
  out_hnsw_count = 0;
  if (!SafeLoadUnsigned(rdb, out_hnsw_count) || out_hnsw_count > kMaxRdbFields) {
    return false;
  }
  for (uint64_t h = 0; h < out_hnsw_count; h++) {
    std::string fname, gblob;
    if (!SafeLoadString(rdb, fname) || !SafeLoadString(rdb, gblob)) return false;
    if (!skip_vector_fields.insert(fname).second) return false;
    const auto* fspec = entry.spec.FindField(fname);
    if (!fspec || fspec->type != FieldType::kVector || fspec->vector_params.algorithm != VectorAlgorithm::kHnsw) {
      return false;
    }
    auto& vidx = entry.vector_indices.GetOrCreate(fname, fspec->vector_params);
    auto* hnsw = dynamic_cast<HnswIndex*>(&vidx);
    if (!hnsw || !hnsw->DeserializeGraph(gblob.data(), gblob.size())) return false;
  }
  return true;
}

}  // namespace

void AuxSaveSearch(ValkeyModuleIO* rdb, int when) {
  if (when != VALKEYMODULE_AUX_AFTER_RDB) return;
  const bool in_child = IsInForkedChild();

  const bool cluster_mode = IsClusterRdbMode();
  ValkeyModule_SaveUnsigned(rdb, kSearchAuxEncVer);

  // 1. Aliases (sorted by alias name)
  {
    std::shared_lock<std::shared_mutex> lk(GetAliasesMutex(), std::defer_lock);
    if (!in_child) lk.lock();
    const auto& aliases = GetAliases();
    std::vector<std::string> alias_keys;
    alias_keys.reserve(aliases.size());
    for (const auto& [k, v] : aliases) alias_keys.push_back(k);
    std::sort(alias_keys.begin(), alias_keys.end());
    ValkeyModule_SaveUnsigned(rdb, alias_keys.size());
    for (const auto& k : alias_keys) {
      const auto& v = aliases.at(k);
      ValkeyModule_SaveStringBuffer(rdb, k.c_str(), k.size());
      ValkeyModule_SaveStringBuffer(rdb, v.c_str(), v.size());
    }
  }

  // 2. Term dictionaries (sorted by dict name)
  {
    std::shared_lock<std::shared_mutex> lk(GetTermDictsMutex(), std::defer_lock);
    if (!in_child) lk.lock();
    const auto& term_dicts = GetTermDicts();
    std::vector<std::string> term_names;
    term_names.reserve(term_dicts.size());
    for (const auto& [k, v] : term_dicts) term_names.push_back(k);
    std::sort(term_names.begin(), term_names.end());
    ValkeyModule_SaveUnsigned(rdb, term_names.size());
    for (const auto& dname : term_names) {
      ValkeyModule_SaveStringBuffer(rdb, dname.c_str(), dname.size());
      auto terms = term_dicts.at(dname).Dump();
      ValkeyModule_SaveUnsigned(rdb, terms.size());
      for (const auto& t : terms) {
        ValkeyModule_SaveStringBuffer(rdb, t.c_str(), t.size());
      }
    }
  }

  // 4. Module config (sorted by key)
  {
    std::shared_lock<std::shared_mutex> lk(GetConfigMutex(), std::defer_lock);
    if (!in_child) lk.lock();
    const auto& cfg = GetConfig();
    std::vector<std::string> cfg_keys;
    cfg_keys.reserve(cfg.size());
    for (const auto& [k, v] : cfg) cfg_keys.push_back(k);
    std::sort(cfg_keys.begin(), cfg_keys.end());
    ValkeyModule_SaveUnsigned(rdb, cfg_keys.size());
    for (const auto& k : cfg_keys) {
      const auto& v = cfg.at(k);
      ValkeyModule_SaveStringBuffer(rdb, k.c_str(), k.size());
      ValkeyModule_SaveStringBuffer(rdb, v.c_str(), v.size());
    }
  }

  // 5. Index definitions, synonyms, HNSW graphs and recovery data.
  // Ordinary cluster indexes rebuild from shard keys. Skip-scan indexes
  // persist their exact membership. Standalone snapshots embed documents.
  ValkeyModule_SaveUnsigned(rdb, cluster_mode ? GetPersistedSchemaEpoch() : 0);

  std::shared_lock<std::shared_mutex> tbl_lk(GetIndicesMutex(), std::defer_lock);
  if (!in_child) tbl_lk.lock();
  const auto& indices = GetIndices();
  std::vector<std::string> idx_names;
  idx_names.reserve(indices.size());
  for (const auto& [name, ptr] : indices) {
    if (ptr) idx_names.push_back(name);
  }
  std::sort(idx_names.begin(), idx_names.end());
  ValkeyModule_SaveUnsigned(rdb, idx_names.size());

  for (const auto& name : idx_names) {
    const auto& entry = *indices.at(name);
    std::shared_lock<std::shared_mutex> idx_lk(entry.Mutex(), std::defer_lock);
    if (!in_child) idx_lk.lock();
    gemini_search::SchemaIndexSnapshot snap;
    snap.spec = entry.spec;
    snap.synonyms = entry.synonyms.Dump();
    std::string spec_blob;
    gemini_search::EncodeSchemaIndexSnapshot(snap, spec_blob);
    ValkeyModule_SaveStringBuffer(rdb, spec_blob.data(), spec_blob.size());

    std::vector<std::pair<std::string, const HnswIndex*>> hnsw_fields;
    for (const auto& f : entry.spec.fields) {
      if (cluster_mode && entry.spec.skip_initial_scan) break;
      if (f.type == FieldType::kVector &&
          f.vector_params.algorithm == VectorAlgorithm::kHnsw) {
        if (const auto* vidx = entry.vector_indices.Get(f.name)) {
          if (const auto* hnsw = dynamic_cast<const HnswIndex*>(vidx)) {
            hnsw_fields.emplace_back(f.name, hnsw);
          }
        }
      }
    }
    ValkeyModule_SaveUnsigned(rdb, hnsw_fields.size());
    for (const auto& [fname, hnsw] : hnsw_fields) {
      ValkeyModule_SaveStringBuffer(rdb, fname.c_str(), fname.size());
      std::string blob = hnsw->SerializeGraph();
      ValkeyModule_SaveStringBuffer(rdb, blob.data(), blob.size());
    }

    // 0 = ordinary cluster scan, 1 = inline documents, 2 = member IDs only.
    const int doc_mode = cluster_mode ? (entry.spec.skip_initial_scan ? 2 : 0) : 1;
    ValkeyModule_SaveUnsigned(rdb, doc_mode);
    SavePqProgress(rdb, entry, doc_mode == 2);
    if (doc_mode == 0) continue;
    {
      // Inline documents may be stale or absent while JSON.GET is deferred.
      // Cluster SKIPINITIALSCAN also needs every already-indexed member.
      std::vector<std::string> ids;
      if (cluster_mode) ids = entry.doc_store.AllIds();
      ids.insert(ids.end(), entry.pending_members.begin(), entry.pending_members.end());
      std::sort(ids.begin(), ids.end());
      ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
      ValkeyModule_SaveUnsigned(rdb, ids.size());
      for (const auto& id : ids) ValkeyModule_SaveStringBuffer(rdb, id.data(), id.size());
    }
    if (!cluster_mode) {
      ValkeyModule_SaveUnsigned(rdb, entry.bg_indexing ? 1 : 0);
      auto all_ids = entry.doc_store.AllIds();
      std::sort(all_ids.begin(), all_ids.end());
      ValkeyModule_SaveUnsigned(rdb, all_ids.size());
      for (const auto& doc_id : all_ids) {
        ValkeyModule_SaveStringBuffer(rdb, doc_id.c_str(), doc_id.size());
        const auto* doc = entry.doc_store.Get(doc_id);
        if (doc) {
          ValkeyModule_SaveUnsigned(rdb, doc->fields.size());
          for (const auto& [k, v] : doc->fields) {
            ValkeyModule_SaveStringBuffer(rdb, k.c_str(), k.size());
            ValkeyModule_SaveStringBuffer(rdb, v.c_str(), v.size());
          }
          ValkeyModule_SaveUnsigned(rdb, doc->has_payload ? 1 : 0);
          if (doc->has_payload) {
            ValkeyModule_SaveStringBuffer(rdb, doc->payload.data(), doc->payload.size());
          }
        } else {
          ValkeyModule_SaveUnsigned(rdb, 0);
          ValkeyModule_SaveUnsigned(rdb, 0);
        }
      }
    }
  }

  // 6. Durable ASM SKIPINITIALSCAN pending jobs & export snapshots
  {
    std::unique_lock<std::mutex> slk(GetAsmSkipSyncMutex(), std::defer_lock);
    if (!in_child) slk.lock();

    const auto& pjobs = GetPersistedPendingSkipJobs();
    ValkeyModule_SaveUnsigned(rdb, pjobs.size());
    for (const auto& [jname, job] : pjobs) {
      ValkeyModule_SaveStringBuffer(rdb, job.job_name.data(), job.job_name.size());
      ValkeyModule_SaveUnsigned(rdb, job.slot_ranges.size());
      for (const auto& [lo, hi] : job.slot_ranges) {
        ValkeyModule_SaveUnsigned(rdb, lo);
        ValkeyModule_SaveUnsigned(rdb, hi);
      }
      ValkeyModule_SaveUnsigned(rdb, job.upstreams.size());
      for (const auto& u : job.upstreams) {
        ValkeyModule_SaveStringBuffer(rdb, u.job_name.data(), u.job_name.size());
        ValkeyModule_SaveStringBuffer(rdb, u.source_node_id.data(), u.source_node_id.size());
        ValkeyModule_SaveUnsigned(rdb, u.slot_ranges.size());
        for (const auto& [lo, hi] : u.slot_ranges) {
          ValkeyModule_SaveUnsigned(rdb, lo);
          ValkeyModule_SaveUnsigned(rdb, hi);
        }
      }
      ValkeyModule_SaveUnsigned(rdb, job.target_indices.size());
      for (const auto& ti : job.target_indices) {
        ValkeyModule_SaveStringBuffer(rdb, ti.name.data(), ti.name.size());
        ValkeyModule_SaveUnsigned(rdb, ti.instance_id);
      }
      ValkeyModule_SaveUnsigned(rdb, job.deferred_keys.size());
      for (const auto& dk : job.deferred_keys) {
        ValkeyModule_SaveStringBuffer(rdb, dk.data(), dk.size());
      }
      ValkeyModule_SaveUnsigned(rdb, job.pre_collected_members.size());
      for (const auto& e : job.pre_collected_members) {
        ValkeyModule_SaveStringBuffer(rdb, e.index_name.data(), e.index_name.size());
        ValkeyModule_SaveUnsigned(rdb, e.instance_id);
        ValkeyModule_SaveStringBuffer(rdb, e.doc_id.data(), e.doc_id.size());
      }
      ValkeyModule_SaveUnsigned(rdb, job.source_unknown ? 1 : 0);
    }

    const auto& snaps = GetPersistedExportSkipSnapshots();
    ValkeyModule_SaveUnsigned(rdb, snaps.size());
    for (const auto& [jname, snap] : snaps) {
      ValkeyModule_SaveStringBuffer(rdb, jname.data(), jname.size());
      ValkeyModule_SaveUnsigned(rdb, static_cast<uint64_t>(snap.created_ms));
      ValkeyModule_SaveUnsigned(rdb, snap.slot_ranges.size());
      for (const auto& [lo, hi] : snap.slot_ranges) {
        ValkeyModule_SaveUnsigned(rdb, lo);
        ValkeyModule_SaveUnsigned(rdb, hi);
      }
      ValkeyModule_SaveUnsigned(rdb, snap.upstreams.size());
      for (const auto& u : snap.upstreams) {
        ValkeyModule_SaveStringBuffer(rdb, u.job_name.data(), u.job_name.size());
        ValkeyModule_SaveStringBuffer(rdb, u.source_node_id.data(), u.source_node_id.size());
        ValkeyModule_SaveUnsigned(rdb, u.slot_ranges.size());
        for (const auto& [lo, hi] : u.slot_ranges) {
          ValkeyModule_SaveUnsigned(rdb, lo);
          ValkeyModule_SaveUnsigned(rdb, hi);
        }
      }
      ValkeyModule_SaveUnsigned(rdb, snap.entries.size());
      for (const auto& e : snap.entries) {
        ValkeyModule_SaveStringBuffer(rdb, e.index_name.data(), e.index_name.size());
        ValkeyModule_SaveUnsigned(rdb, e.instance_id);
        ValkeyModule_SaveStringBuffer(rdb, e.doc_id.data(), e.doc_id.size());
      }
    }
  }
}

int AuxLoadSearch(ValkeyModuleIO* rdb, int encver, int when) {
  if (when != VALKEYMODULE_AUX_AFTER_RDB) return VALKEYMODULE_OK;
  ScopedPqLoadingSuppress pq_suppress;

  uint64_t aux_ver = 0;
  if (encver != kSearchEncVer || !SafeLoadUnsigned(rdb, aux_ver) || aux_ver != kSearchAuxEncVer) {
    return VALKEYMODULE_ERR;
  }

  // Load into temporary containers so partial failures do not corrupt global state.
  std::unordered_map<std::string, std::string> loaded_aliases;
  uint64_t alias_count = 0;
  if (!SafeLoadUnsigned(rdb, alias_count) || alias_count > kMaxRdbAuxEntries) {
    return VALKEYMODULE_ERR;
  }
  for (uint64_t i = 0; i < alias_count; i++) {
    std::string k, v;
    if (!SafeLoadString(rdb, k) || !SafeLoadString(rdb, v)) return VALKEYMODULE_ERR;
    loaded_aliases[std::move(k)] = std::move(v);
  }

  std::unordered_map<std::string, TermDict> loaded_terms;
  uint64_t term_dict_count = 0;
  if (!SafeLoadUnsigned(rdb, term_dict_count) || term_dict_count > kMaxRdbAuxEntries) {
    return VALKEYMODULE_ERR;
  }
  for (uint64_t i = 0; i < term_dict_count; i++) {
    std::string dname;
    uint64_t tcount = 0;
    if (!SafeLoadString(rdb, dname) || !SafeLoadUnsigned(rdb, tcount) ||
        tcount > kMaxRdbAuxEntries) {
      return VALKEYMODULE_ERR;
    }
    std::vector<std::string> terms;
    terms.reserve(static_cast<size_t>(tcount));
    for (uint64_t j = 0; j < tcount; j++) {
      std::string t;
      if (!SafeLoadString(rdb, t)) return VALKEYMODULE_ERR;
      terms.push_back(std::move(t));
    }
    loaded_terms[dname].Add(terms);
  }

  std::unordered_map<std::string, std::string> loaded_cfg;
  uint64_t cfg_count = 0;
  if (!SafeLoadUnsigned(rdb, cfg_count) || cfg_count > kMaxRdbAuxEntries) {
    return VALKEYMODULE_ERR;
  }
  for (uint64_t i = 0; i < cfg_count; i++) {
    std::string k, v;
    if (!SafeLoadString(rdb, k) || !SafeLoadString(rdb, v)) return VALKEYMODULE_ERR;
    if (!SearchNumericValueInRange(k, v)) {
      if (ValkeyModule_LogIOError) {
        ValkeyModule_LogIOError(rdb, "warning", "Ignoring out-of-range Search numeric configuration");
      }
      continue;
    }
    loaded_cfg[std::move(k)] = std::move(v);
  }

  uint64_t loaded_schema_epoch = 0;
  struct LoadedAuxIndex {
    std::shared_ptr<IndexEntry> entry;
    bool needs_keyspace_recovery = false;
  };
  std::vector<LoadedAuxIndex> loaded_aux_indices;
  uint64_t aux_idx_count = 0;
  if (!SafeLoadUnsigned(rdb, loaded_schema_epoch) ||
      !SafeLoadUnsigned(rdb, aux_idx_count) || aux_idx_count > kMaxRdbAuxEntries) {
    return VALKEYMODULE_ERR;
  }
  loaded_aux_indices.reserve(static_cast<size_t>(aux_idx_count));
  std::unordered_set<std::string> names;
  for (uint64_t i = 0; i < aux_idx_count; i++) {
    std::string spec_blob;
    if (!SafeLoadString(rdb, spec_blob)) return VALKEYMODULE_ERR;
    gemini_search::SchemaIndexSnapshot snap;
    if (!gemini_search::DecodeSchemaIndexSnapshot(spec_blob, snap) || !names.insert(snap.spec.name).second) {
      return VALKEYMODULE_ERR;
    }

    auto entry = std::make_shared<IndexEntry>();
    entry->generation = NextIndexGeneration();
    entry->spec = std::move(snap.spec);
    entry->RefreshQuerySchema();
    entry->SetLastAccessMs(NowMs());
    for (const auto& [gid, terms] : snap.synonyms) {
      entry->synonyms.Update(gid, terms);
    }

    std::unordered_set<std::string> skip_vector_fields;
    uint64_t hnsw_count = 0;
    if (!LoadHnswFields(rdb, *entry, skip_vector_fields, hnsw_count)) {
      return VALKEYMODULE_ERR;
    }

    uint64_t doc_mode = 0;
    if (!SafeLoadUnsigned(rdb, doc_mode) || doc_mode > 2 ||
        (doc_mode == 0 && entry->spec.skip_initial_scan) ||
        (doc_mode == 2 && (!entry->spec.skip_initial_scan || hnsw_count))) {
      return VALKEYMODULE_ERR;
    }
    if (!LoadPqProgress(rdb, *entry, doc_mode == 2)) return VALKEYMODULE_ERR;
    if (doc_mode != 0) {
      uint64_t count = 0;
      if (!SafeLoadUnsigned(rdb, count) || count > kMaxRdbDocs ||
          (doc_mode == 1 && count && entry->spec.source_type != IndexSourceType::kJson)) {
        return VALKEYMODULE_ERR;
      }
      for (uint64_t d = 0; d < count; ++d) {
        std::string id;
        if (!SafeLoadString(rdb, id) || !entry->spec.MatchesPrefix(id) ||
            !entry->pending_members.insert(std::move(id)).second) return VALKEYMODULE_ERR;
      }
    }
    if (doc_mode == 1) {
      uint64_t incomplete = 0;
      if (!SafeLoadUnsigned(rdb, incomplete) || incomplete > 1) return VALKEYMODULE_ERR;
      entry->bg_indexing = incomplete != 0;
      if (entry->bg_indexing) entry->percent_indexed = 0.0;
      // Keep the snapshot isolated until the complete AUX stream validates.
      // Even a missing dictionary must not fall back to a previous global one.
      std::unordered_set<std::string> snapshot_dict;
      if (!entry->spec.custom_dict.empty()) {
        auto dict = loaded_terms.find(entry->spec.custom_dict);
        if (dict != loaded_terms.end()) snapshot_dict = dict->second.Terms();
      }
      uint64_t doc_count = 0;
      if (!SafeLoadUnsigned(rdb, doc_count) || doc_count > kMaxRdbDocs) {
        return VALKEYMODULE_ERR;
      }
      const auto* skip_ptr =
          skip_vector_fields.empty() ? nullptr : &skip_vector_fields;
      for (uint64_t d = 0; d < doc_count; d++) {
        std::string doc_id;
        uint64_t nfields = 0;
        if (!SafeLoadString(rdb, doc_id) || !SafeLoadUnsigned(rdb, nfields) ||
            nfields > kMaxRdbDocFields) {
          return VALKEYMODULE_ERR;
        }
        std::unordered_map<std::string, std::string> doc_fields;
        doc_fields.reserve(static_cast<size_t>(nfields));
        for (uint64_t j = 0; j < nfields; j++) {
          std::string k, v;
          if (!SafeLoadString(rdb, k) || !SafeLoadString(rdb, v)) {
            return VALKEYMODULE_ERR;
          }
          doc_fields[std::move(k)] = std::move(v);
        }
        uint64_t has_pl = 0;
        if (!SafeLoadUnsigned(rdb, has_pl) || has_pl > 1) {
          return VALKEYMODULE_ERR;
        }
        std::string pl;
        if (has_pl == 1) {
          if (!SafeLoadString(rdb, pl)) return VALKEYMODULE_ERR;
        }
        entry->doc_store.Add(doc_id, doc_fields);
        if (has_pl == 1) {
          entry->doc_store.SetPayload(doc_id, std::move(pl));
        }
        AddDocToIndicesInternal(*entry, doc_id, doc_fields, skip_ptr, &snapshot_dict);
      }
    }
    loaded_aux_indices.push_back(LoadedAuxIndex{std::move(entry), doc_mode != 1});
  }

  // 6. Durable ASM SKIPINITIALSCAN pending jobs & export snapshots
  std::unordered_map<std::string, PersistedPendingSkipJob> loaded_pending_skip_jobs;
  std::unordered_map<std::string, PersistedExportSkipSnapshot> loaded_export_skip_snaps;
  {
    auto LoadSlotRanges = [&](std::vector<std::pair<uint16_t, uint16_t>>& out_ranges) -> bool {
      uint64_t rcount = 0;
      if (!SafeLoadUnsigned(rdb, rcount) || rcount > 16384) return false;
      out_ranges.reserve(static_cast<size_t>(rcount));
      for (uint64_t r = 0; r < rcount; ++r) {
        uint64_t lo = 0, hi = 0;
        if (!SafeLoadUnsigned(rdb, lo) || !SafeLoadUnsigned(rdb, hi) || lo > hi || hi >= 16384) {
          return false;
        }
        out_ranges.emplace_back(static_cast<uint16_t>(lo), static_cast<uint16_t>(hi));
      }
      out_ranges = NormalizeSlotRanges(std::move(out_ranges));
      return true;
    };
    auto LoadUpstreams = [&](std::vector<gemini_search::RpcSkipSyncUpstream>& out_upstreams) -> bool {
      uint64_t ucount = 0;
      if (!SafeLoadUnsigned(rdb, ucount) || ucount > kMaxRdbAuxEntries) return false;
      out_upstreams.reserve(static_cast<size_t>(ucount));
      for (uint64_t u = 0; u < ucount; ++u) {
        gemini_search::RpcSkipSyncUpstream ref;
        if (!SafeLoadString(rdb, ref.job_name) || !SafeLoadString(rdb, ref.source_node_id) ||
            !LoadSlotRanges(ref.slot_ranges)) {
          return false;
        }
        out_upstreams.push_back(std::move(ref));
      }
      return true;
    };

    uint64_t pjob_count = 0;
    if (!SafeLoadUnsigned(rdb, pjob_count) || pjob_count > kMaxRdbAuxEntries) {
      return VALKEYMODULE_ERR;
    }
    for (uint64_t i = 0; i < pjob_count; ++i) {
      PersistedPendingSkipJob job;
      if (!SafeLoadString(rdb, job.job_name) || !LoadSlotRanges(job.slot_ranges) ||
          !LoadUpstreams(job.upstreams)) {
        return VALKEYMODULE_ERR;
      }
      uint64_t icount = 0;
      if (!SafeLoadUnsigned(rdb, icount) || icount > kMaxRdbAuxEntries) return VALKEYMODULE_ERR;
      job.target_indices.reserve(static_cast<size_t>(icount));
      for (uint64_t k = 0; k < icount; ++k) {
        SkipIndexRef ti;
        if (!SafeLoadString(rdb, ti.name) || !SafeLoadUnsigned(rdb, ti.instance_id)) {
          return VALKEYMODULE_ERR;
        }
        job.target_indices.push_back(std::move(ti));
      }
      uint64_t dcount = 0;
      if (!SafeLoadUnsigned(rdb, dcount) || dcount > kMaxRdbDocs) return VALKEYMODULE_ERR;
      for (uint64_t k = 0; k < dcount; ++k) {
        std::string dk;
        if (!SafeLoadString(rdb, dk)) return VALKEYMODULE_ERR;
        job.deferred_keys.insert(std::move(dk));
      }
      uint64_t mcount = 0;
      if (!SafeLoadUnsigned(rdb, mcount) || mcount > kMaxRdbDocs) return VALKEYMODULE_ERR;
      job.pre_collected_members.reserve(static_cast<size_t>(mcount));
      for (uint64_t m = 0; m < mcount; ++m) {
        SkipMemberEntry e;
        if (!SafeLoadString(rdb, e.index_name) || !SafeLoadUnsigned(rdb, e.instance_id) ||
            !SafeLoadString(rdb, e.doc_id)) {
          return VALKEYMODULE_ERR;
        }
        job.pre_collected_members.push_back(std::move(e));
      }
      std::sort(job.pre_collected_members.begin(), job.pre_collected_members.end());
      job.pre_collected_members.erase(
          std::unique(job.pre_collected_members.begin(), job.pre_collected_members.end()),
          job.pre_collected_members.end());
      uint64_t src_unk = 0;
      if (!SafeLoadUnsigned(rdb, src_unk) || src_unk > 1) return VALKEYMODULE_ERR;
      job.source_unknown = (src_unk != 0);
      std::string jkey = job.job_name;
      loaded_pending_skip_jobs[std::move(jkey)] = std::move(job);
    }

    uint64_t snap_count = 0;
    if (!SafeLoadUnsigned(rdb, snap_count) || snap_count > kMaxRdbAuxEntries) {
      return VALKEYMODULE_ERR;
    }
    for (uint64_t i = 0; i < snap_count; ++i) {
      std::string jname;
      uint64_t created = 0;
      PersistedExportSkipSnapshot snap;
      if (!SafeLoadString(rdb, jname) || !SafeLoadUnsigned(rdb, created) ||
          !LoadSlotRanges(snap.slot_ranges) || !LoadUpstreams(snap.upstreams)) {
        return VALKEYMODULE_ERR;
      }
      snap.created_ms = static_cast<int64_t>(created);
      uint64_t ecount = 0;
      if (!SafeLoadUnsigned(rdb, ecount) || ecount > kMaxRdbDocs) return VALKEYMODULE_ERR;
      snap.entries.reserve(static_cast<size_t>(ecount));
      for (uint64_t e = 0; e < ecount; ++e) {
        SkipMemberEntry item;
        if (!SafeLoadString(rdb, item.index_name) || !SafeLoadUnsigned(rdb, item.instance_id) ||
            !SafeLoadString(rdb, item.doc_id)) {
          return VALKEYMODULE_ERR;
        }
        snap.entries.push_back(std::move(item));
      }
      std::sort(snap.entries.begin(), snap.entries.end());
      snap.entries.erase(std::unique(snap.entries.begin(), snap.entries.end()), snap.entries.end());
      loaded_export_skip_snaps[std::move(jname)] = std::move(snap);
    }
  }

  {
    std::unique_lock<std::shared_mutex> lk(GetTermDictsMutex());
    GetTermDicts() = std::move(loaded_terms);
  }
  {
    std::unique_lock<std::shared_mutex> lk(GetConfigMutex());
    for (auto& [k, v] : loaded_cfg) {
      GetConfig()[k] = std::move(v);
    }
    SyncCachedConfigLocked();
  }

  SetPersistedSchemaEpoch(loaded_schema_epoch);
  {
    // Even an empty snapshot replaces all indices on full sync or reload.
    std::unique_lock<std::shared_mutex> tbl_lk(GetIndicesMutex());
    GetIndices().clear();
    auto& pending = GetPendingClusterRecoveries();
    pending.clear();
    for (auto& item : loaded_aux_indices) {
      std::string name = item.entry->spec.name;
      GetIndices()[name] = std::move(item.entry);
      if (item.needs_keyspace_recovery) {
        pending.push_back(std::move(name));
      }
    }
  }

  // An alias must not shadow an index from the same snapshot.
  {
    std::shared_lock<std::shared_mutex> lk(GetIndicesMutex());
    std::unique_lock<std::shared_mutex> alk(GetAliasesMutex());
    for (auto it = loaded_aliases.begin(); it != loaded_aliases.end();) {
      if (GetIndices().count(it->first)) {
        if (ValkeyModule_LogIOError) {
          ValkeyModule_LogIOError(rdb, "warning", "Ignoring Search alias that conflicts with an index");
        }
        it = loaded_aliases.erase(it);
      } else {
        ++it;
      }
    }
    GetAliases() = std::move(loaded_aliases);
  }
  {
    std::lock_guard<std::mutex> slk(GetAsmSkipSyncMutex());
    GetPersistedPendingSkipJobs() = std::move(loaded_pending_skip_jobs);
    GetPersistedExportSkipSnapshots() = std::move(loaded_export_skip_snaps);
    RecomputeAsmSkipSyncIncompleteSlotsLocked();
  }
  return VALKEYMODULE_OK;
}
