#include "q_codec.h"

#include <algorithm>
#include <cstring>
#include <vector>

#include "gemini_binary.h"

namespace gemini_queue {

namespace {

inline constexpr char kMagic[4] = {'G', 'M', 'Q', 'U'};
// Fixed bytes per encoded JobRecord (GMQU v2):
// 6*u32(24) + u8+i32+3*u64(29) + 5*i64(40) + 2*u32+u8+2*i64(25) + 4*u64(32) + u32+3*u8+2*u32(15) = 165 bytes
inline constexpr size_t kMinEncodedJobBytes = 24 + 29 + 40 + 25 + 32 + 15;
inline constexpr size_t kMinEncodedDedupBytes = 4 + 8 + 8 + 1 + 4;

uint64_t SplitMix64(uint64_t x) {
  x += 0x9e3779b97f4a7c15ULL;
  x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
  x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
  return x ^ (x >> 31);
}

}  // namespace

void EncodeQueue(const QueueEngine& q, std::string* out) {
  out->clear();
  gemini::BinWriter w(out);
  w.WriteRaw(kMagic, 4);
  w.WriteU8(kQueueCodecVersion);
  w.WriteU8(q.IsPaused() ? 1 : 0);
  w.WriteU8(q.TickRrPhase());
  w.WriteU64(q.NextJobSeq());
  w.WriteU64(q.NextCreateSeq());
  w.WriteU64(q.NextReadySeq());
  w.WriteU64(q.NextLeaseId());
  w.WriteU64(q.NextDlqSeq());

  const QueueStats& st = q.Stats();
  w.WriteU64(st.enqueued);
  w.WriteU64(0);  // dedup_hits is node-local and excluded from RDB/Digest to keep dedup hits zero-replication
  w.WriteU64(st.dequeued);
  w.WriteU64(st.acked);
  w.WriteU64(st.nacked);
  w.WriteU64(st.dead_lettered);
  w.WriteU64(st.cancelled);
  w.WriteU64(st.replayed);
  w.WriteU64(st.expired_leases);
  w.WriteU64(st.delayed_promoted);
  w.WriteU64(st.dag_unblocked);
  w.WriteU64(st.dag_cascaded_dead);

  std::vector<const JobRecord*> jobs;
  jobs.reserve(q.TotalJobs());
  q.ForEachOccupiedJob([&](const JobRecord& j) { jobs.push_back(&j); });
  std::sort(jobs.begin(), jobs.end(), [](const JobRecord* a, const JobRecord* b) {
    return std::string_view(a->job_id.data(), a->job_id.size()) <
           std::string_view(b->job_id.data(), b->job_id.size());
  });

  std::vector<std::pair<std::string_view, const DedupRecord*>> dedups;
  q.ForEachDedup([&](const RmString& k, const DedupRecord& v) {
    dedups.emplace_back(std::string_view(k.data(), k.size()), &v);
  });
  std::sort(dedups.begin(), dedups.end(), [](const auto& a, const auto& b) { return a.first < b.first; });

  w.WriteU32(static_cast<uint32_t>(jobs.size()));
  w.WriteU32(static_cast<uint32_t>(dedups.size()));

  for (const JobRecord* j : jobs) {
    w.WriteBytes(j->job_id.View());
    w.WriteBytes(j->payload.View());
    w.WriteBytes(j->ResultView());
    w.WriteBytes(j->LastErrorView());
    w.WriteBytes(j->WorkerIdView());
    w.WriteBytes(j->DedupKeyView());

    w.WriteU8(static_cast<uint8_t>(j->state));
    w.WriteI32(j->priority);
    w.WriteU64(j->create_seq);
    w.WriteU64(j->ready_seq);
    w.WriteU64(j->DlqSeq());
    w.WriteI64(j->created_at_ms);
    w.WriteI64(j->visible_at_ms);
    w.WriteI64(j->delay_ms);
    w.WriteI64(j->CompletedAtMs());
    w.WriteI64(j->TerminalExpireAtMs());

    w.WriteU32(j->attempts);
    w.WriteU32(j->max_attempts);
    w.WriteU8(static_cast<uint8_t>(j->backoff_type));
    w.WriteI64(j->BackoffBaseMs());
    w.WriteI64(j->BackoffMaxMs());

    w.WriteU64(j->lease_id);
    w.WriteI64(j->lease_ttl_ms);
    w.WriteI64(j->active_ttl_ms);
    w.WriteI64(j->lease_expire_at_ms);

    w.WriteU32(j->PendingDeps());
    w.WriteU8(static_cast<uint8_t>(j->on_dep_fail));
    w.WriteU8(j->KeepCompleted() ? 1 : 0);
    w.WriteU8(j->HasLifecycleDedup() ? 1 : 0);

    // Preserve exact user-specified DEPENDS_ON order across RDB/AOF/COPY/PSYNC so Q.GET deps is invariant
    if (j->extra && !j->extra->deps.empty()) {
      w.WriteU32(static_cast<uint32_t>(j->extra->deps.size()));
      for (const auto& d : j->extra->deps) {
        w.WriteBytes(d.View());
      }
    } else {
      w.WriteU32(0);
    }

    if (j->extra && !j->extra->unresolved_deps.empty()) {
      std::vector<std::string_view> sorted_unresolved;
      sorted_unresolved.reserve(j->extra->unresolved_deps.size());
      for (const auto& d : j->extra->unresolved_deps) {
        sorted_unresolved.emplace_back(d.data(), d.size());
      }
      std::sort(sorted_unresolved.begin(), sorted_unresolved.end());
      w.WriteU32(static_cast<uint32_t>(sorted_unresolved.size()));
      for (std::string_view d : sorted_unresolved) {
        w.WriteBytes(d);
      }
    } else {
      w.WriteU32(0);
    }
  }

  for (const auto& kv : dedups) {
    w.WriteBytes(kv.first);
    w.WriteI64(kv.second->expire_at_ms);
    w.WriteU64(kv.second->job_create_seq);
    w.WriteU8(static_cast<uint8_t>(q.EffectiveDedupState(*kv.second)));
    w.WriteBytes(std::string_view(kv.second->job_id.data(), kv.second->job_id.size()));
  }
}

namespace {

// The wire format interleaves inline job fields with sparse metadata. Borrow
// the strings until we know whether this job needs a JobExtra allocation.
struct DecodedMetadata {
  std::string_view result_sv, last_error_sv, dedup_key_sv;
  uint64_t dlq_seq = 0;
  int64_t completed_at_ms = 0, terminal_expire_at_ms = 0;
  int64_t backoff_base_ms = 0, backoff_max_ms = kDefaultBackoffMaxMs;
  uint32_t pending_deps = 0;

  bool Empty() const {
    return result_sv.empty() && last_error_sv.empty() && dedup_key_sv.empty() && dlq_seq == 0 && completed_at_ms == 0 &&
           terminal_expire_at_ms == 0 && backoff_base_ms == 0 && backoff_max_ms == kDefaultBackoffMaxMs &&
           pending_deps == 0;
  }

  void Apply(JobRecord& j) const {
    if (Empty()) return;
    JobExtra* ex = j.EnsureExtra();
    if (!result_sv.empty()) ex->result.assign(result_sv);
    if (!last_error_sv.empty()) ex->last_error.assign(last_error_sv);
    if (!dedup_key_sv.empty()) ex->dedup_key.assign(dedup_key_sv);
    ex->dlq_seq = dlq_seq;
    ex->completed_at_ms = completed_at_ms;
    ex->terminal_expire_at_ms = terminal_expire_at_ms;
    ex->backoff_base_ms = backoff_base_ms;
    ex->backoff_max_ms = backoff_max_ms;
    ex->pending_deps = pending_deps;
  }
};

bool ReadDependencies(gemini::BinReader& r, JobRecord& j) {
  uint32_t dep_cnt = 0;
  if (!r.ReadU32(&dep_cnt)) return false;
  if (static_cast<size_t>(dep_cnt) > r.Remaining() / 4) return false;
  if (dep_cnt > 0) {
    JobExtra* ex = j.EnsureExtra();
    ex->deps.reserve(dep_cnt);
    for (uint32_t d = 0; d < dep_cnt; ++d) {
      RmString dep_id;
      if (!r.ReadLengthPrefixed(&dep_id)) return false;
      ex->deps.push_back(std::move(dep_id));
    }
  }

  uint32_t unres_cnt = 0;
  if (!r.ReadU32(&unres_cnt)) return false;
  if (static_cast<size_t>(unres_cnt) > r.Remaining() / 4) return false;
  if (unres_cnt > 0) {
    JobExtra* ex = j.EnsureExtra();
    ex->unresolved_deps.reserve(unres_cnt);
    for (uint32_t d = 0; d < unres_cnt; ++d) {
      RmString dep_id;
      if (!r.ReadLengthPrefixed(&dep_id)) return false;
      if (!ex->unresolved_deps.insert(std::move(dep_id)).second) return false;
    }
  }
  return true;
}

bool ReadJobIdentity(gemini::BinReader& r, JobRecord& j, DecodedMetadata& meta) {
  std::string_view job_id_sv, payload_sv, worker_id_sv;
  if (!r.ReadBytes(&job_id_sv) || !r.ReadBytes(&payload_sv) || !r.ReadBytes(&meta.result_sv) ||
      !r.ReadBytes(&meta.last_error_sv) || !r.ReadBytes(&worker_id_sv) || !r.ReadBytes(&meta.dedup_key_sv)) {
    return false;
  }
  j.job_id.assign(job_id_sv);
  j.payload.assign(payload_sv);
  j.worker_id.assign(worker_id_sv);
  return true;
}

bool ReadJobTiming(gemini::BinReader& r, JobRecord& j, DecodedMetadata& meta) {
  return r.ReadU64(&meta.dlq_seq) && r.ReadI64(&j.created_at_ms) && r.ReadI64(&j.visible_at_ms) &&
         r.ReadI64(&j.delay_ms) && r.ReadI64(&meta.completed_at_ms) && r.ReadI64(&meta.terminal_expire_at_ms);
}

bool ReadRetryPolicy(gemini::BinReader& r, JobRecord& j, DecodedMetadata& meta) {
  uint8_t bt = 0;
  if (!r.ReadU32(&j.attempts) || !r.ReadU32(&j.max_attempts) || j.max_attempts == 0 || !r.ReadU8(&bt) ||
      bt > static_cast<uint8_t>(BackoffType::kExp) || !r.ReadI64(&meta.backoff_base_ms) ||
      !r.ReadI64(&meta.backoff_max_ms) || meta.backoff_base_ms < 0 || meta.backoff_max_ms < 0)
    return false;
  j.backoff_type = static_cast<BackoffType>(bt);
  return true;
}

// Jobs and retained dedup entries use the same persisted state range.
bool ReadJobState(gemini::BinReader& r, JobState& state) {
  uint8_t raw = 0;
  if (!r.ReadU8(&raw) || raw > static_cast<uint8_t>(JobState::kCancelled)) return false;
  state = static_cast<JobState>(raw);
  return true;
}

bool ReadJob(gemini::BinReader& r, JobRecord& j) {
  DecodedMetadata meta;
  uint8_t odf_u8 = 0, kc_u8 = 0, ld_u8 = 0;
  if (!ReadJobIdentity(r, j, meta) || !ReadJobState(r, j.state) || !r.ReadI32(&j.priority) ||
      !r.ReadU64(&j.create_seq) || !r.ReadU64(&j.ready_seq) || !ReadJobTiming(r, j, meta) ||
      !ReadRetryPolicy(r, j, meta) || !r.ReadU64(&j.lease_id) || !r.ReadI64(&j.lease_ttl_ms) ||
      !r.ReadI64(&j.active_ttl_ms) || j.active_ttl_ms < 0 || !r.ReadI64(&j.lease_expire_at_ms) ||
      !r.ReadU32(&meta.pending_deps) || !r.ReadU8(&odf_u8) || !r.ReadU8(&kc_u8) || !r.ReadU8(&ld_u8)) {
    return false;
  }
  if (odf_u8 > static_cast<uint8_t>(OnDepFail::kIgnore)) return false;
  j.on_dep_fail = static_cast<OnDepFail>(odf_u8);
  j.SetKeepCompleted(kc_u8 != 0);
  j.SetHasLifecycleDedup(ld_u8 != 0);
  meta.Apply(j);
  return ReadDependencies(r, j);
}

bool ReadDedup(gemini::BinReader& r, QueueEngine& queue) {
  RmString key, job_id;
  int64_t expiry = 0;
  uint64_t create_seq = 0;
  JobState state;
  if (!r.ReadLengthPrefixed(&key) || key.empty() || !r.ReadI64(&expiry) || expiry < 0 || !r.ReadU64(&create_seq) ||
      !ReadJobState(r, state) || !r.ReadLengthPrefixed(&job_id) || job_id.empty()) {
    return false;
  }
  queue.LoadDecodedDedup(std::move(key), expiry, create_seq, state, std::move(job_id));
  return true;
}

bool ReadQueueStats(gemini::BinReader& r, QueueStats& st) {
  return r.ReadU64(&st.enqueued) && r.ReadU64(&st.dedup_hits) && r.ReadU64(&st.dequeued) && r.ReadU64(&st.acked) &&
         r.ReadU64(&st.nacked) && r.ReadU64(&st.dead_lettered) && r.ReadU64(&st.cancelled) && r.ReadU64(&st.replayed) &&
         r.ReadU64(&st.expired_leases) && r.ReadU64(&st.delayed_promoted) && r.ReadU64(&st.dag_unblocked) &&
         r.ReadU64(&st.dag_cascaded_dead);
}

// Reset only after both record counts fit the remaining input. The caller
// discards the partially populated queue on any subsequent record error.
QErr ReadQueueHeader(gemini::BinReader& r, QueueEngine& queue, uint32_t& job_count, uint32_t& dedup_count) {
  if (!r.MatchMagic(kMagic, 4)) return QErr::kCorruptStream;

  uint8_t ver = 0;
  uint8_t paused_u8 = 0;
  uint8_t tick_rr_phase = 0;
  if (!r.ReadU8(&ver)) return QErr::kCorruptStream;
  if (ver != kQueueCodecVersion) return QErr::kUnsupportedVersion;
  if (!r.ReadU8(&paused_u8) || !r.ReadU8(&tick_rr_phase) || tick_rr_phase >= 3) return QErr::kCorruptStream;

  uint64_t next_job_seq = 0, next_create_seq = 0, next_ready_seq = 0, next_lease_id = 0, next_dlq_seq = 0;
  QueueStats st;
  if (!r.ReadU64(&next_job_seq) || !r.ReadU64(&next_create_seq) || !r.ReadU64(&next_ready_seq) ||
      !r.ReadU64(&next_lease_id) || !r.ReadU64(&next_dlq_seq) || !ReadQueueStats(r, st) || !r.ReadU32(&job_count) ||
      !r.ReadU32(&dedup_count)) {
    return QErr::kCorruptStream;
  }

  if (job_count > r.Remaining() / kMinEncodedJobBytes) return QErr::kCorruptStream;
  const size_t dedup_budget = r.Remaining() - job_count * kMinEncodedJobBytes;
  if (dedup_count > dedup_budget / kMinEncodedDedupBytes) return QErr::kCorruptStream;

  queue.ResetForDecode(paused_u8 != 0, tick_rr_phase, next_job_seq, next_create_seq, next_ready_seq, next_lease_id,
                       next_dlq_seq, st);
  return QErr::kOk;
}

}  // namespace

QErr DecodeQueue(std::string_view data, QueueEngine* out) {
  if (!out || data.size() < 6) return QErr::kCorruptStream;
  gemini::BinReader r(data);
  uint32_t job_count = 0, dedup_count = 0;
  const QErr header = ReadQueueHeader(r, *out, job_count, dedup_count);
  if (header != QErr::kOk) return header;

  for (uint32_t i = 0; i < job_count; ++i) {
    JobRecord j;
    if (!ReadJob(r, j)) return QErr::kCorruptStream;
    QErr err = out->LoadDecodedJob(std::move(j));
    if (err != QErr::kOk) return err;
  }

  for (uint32_t i = 0; i < dedup_count; ++i) {
    if (!ReadDedup(r, *out)) return QErr::kCorruptStream;
  }

  if (!r.AtEnd()) return QErr::kCorruptStream;
  return out->FinalizeDecode();
}

std::vector<std::string_view> SplitIntoChunks(std::string_view data, size_t chunk_size) {
  return gemini::SplitIntoChunkViews(data, chunk_size ? chunk_size : kDefaultAofChunkSize);
}

void ComputeCanonicalDigest(const QueueEngine& q, uint8_t out[16]) {
  std::string canonical;
  EncodeQueue(q, &canonical);

  uint64_t h1 = 0xcbf29ce484222325ULL;
  uint64_t h2 = 0x84222325cbf29ce4ULL;
  for (unsigned char c : canonical) {
    h1 ^= static_cast<uint64_t>(c);
    h1 *= 0x100000001b3ULL;
    h2 ^= static_cast<uint64_t>(c) + 0x9e3779b9ULL + (h2 << 6) + (h2 >> 2);
  }
  h1 = SplitMix64(h1 ^ canonical.size());
  h2 = SplitMix64(h2 ^ (canonical.size() * 0x9e3779b97f4a7c15ULL));

  for (int i = 0; i < 8; ++i) {
    out[i] = static_cast<uint8_t>((h1 >> (i * 8)) & 0xFF);
    out[8 + i] = static_cast<uint8_t>((h2 >> (i * 8)) & 0xFF);
  }
}

}  // namespace gemini_queue
