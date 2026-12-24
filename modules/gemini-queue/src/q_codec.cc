#include "q_codec.h"

#include <algorithm>
#include <cstring>
#include <vector>

#include "gemini_binary.h"

namespace gemini_queue {

namespace {

inline constexpr char kMagic[4] = {'G', 'M', 'Q', 'U'};
// v1 fixed bytes per encoded JobRecord (v2 also stores the active lease duration):
// 6*u32(24) + u8+i32+3*u64(29) + 5*i64(40) + 2*u32+u8+2*i64(25) + 3*u64(24) + u32+3*u8+2*u32(15) = 157 bytes
inline constexpr size_t kMinEncodedJobBytes = 24 + 29 + 40 + 25 + 24 + 15;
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
    w.WriteBytes(std::string_view(j->job_id.data(), j->job_id.size()));
    w.WriteBytes(std::string_view(j->payload.data(), j->payload.size()));
    w.WriteBytes(std::string_view(j->result.data(), j->result.size()));
    w.WriteBytes(std::string_view(j->last_error.data(), j->last_error.size()));
    w.WriteBytes(std::string_view(j->worker_id.data(), j->worker_id.size()));
    w.WriteBytes(std::string_view(j->dedup_key.data(), j->dedup_key.size()));

    w.WriteU8(static_cast<uint8_t>(j->state));
    w.WriteI32(j->priority);
    w.WriteU64(j->create_seq);
    w.WriteU64(j->ready_seq);
    w.WriteU64(j->dlq_seq);
    w.WriteI64(j->created_at_ms);
    w.WriteI64(j->visible_at_ms);
    w.WriteI64(j->delay_ms);
    w.WriteI64(j->completed_at_ms);
    w.WriteI64(j->terminal_expire_at_ms);

    w.WriteU32(j->attempts);
    w.WriteU32(j->max_attempts);
    w.WriteU8(static_cast<uint8_t>(j->backoff_type));
    w.WriteI64(j->backoff_base_ms);
    w.WriteI64(j->backoff_max_ms);

    w.WriteU64(j->lease_id);
    w.WriteI64(j->lease_ttl_ms);
    w.WriteI64(j->active_ttl_ms);
    w.WriteI64(j->lease_expire_at_ms);

    w.WriteU32(j->pending_deps);
    w.WriteU8(static_cast<uint8_t>(j->on_dep_fail));
    w.WriteU8(j->keep_completed ? 1 : 0);
    w.WriteU8(j->has_lifecycle_dedup ? 1 : 0);

    // Preserve exact user-specified DEPENDS_ON order across RDB/AOF/COPY/PSYNC so Q.GET deps is invariant
    w.WriteU32(static_cast<uint32_t>(j->deps.size()));
    for (const auto& d : j->deps) {
      w.WriteBytes(std::string_view(d.data(), d.size()));
    }

    std::vector<std::string_view> sorted_unresolved;
    sorted_unresolved.reserve(j->unresolved_deps.size());
    for (const auto& d : j->unresolved_deps) {
      sorted_unresolved.emplace_back(d.data(), d.size());
    }
    std::sort(sorted_unresolved.begin(), sorted_unresolved.end());
    w.WriteU32(static_cast<uint32_t>(sorted_unresolved.size()));
    for (std::string_view d : sorted_unresolved) {
      w.WriteBytes(d);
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

QErr DecodeQueue(std::string_view data, QueueEngine* out) {
  if (!out || data.size() < 6) return QErr::kCorruptStream;
  gemini::BinReader r(data);
  if (!r.MatchMagic(kMagic, 4)) return QErr::kCorruptStream;

  uint8_t ver = 0;
  uint8_t paused_u8 = 0;
  uint8_t tick_rr_phase = 0;
  if (!r.ReadU8(&ver)) return QErr::kCorruptStream;
  if (ver != 1 && ver != kQueueCodecVersion) return QErr::kUnsupportedVersion;
  if (!r.ReadU8(&paused_u8) || !r.ReadU8(&tick_rr_phase) || tick_rr_phase >= 3) return QErr::kCorruptStream;

  uint64_t next_job_seq = 0, next_create_seq = 0, next_ready_seq = 0, next_lease_id = 0, next_dlq_seq = 0;
  QueueStats st;
  if (!r.ReadU64(&next_job_seq) || !r.ReadU64(&next_create_seq) || !r.ReadU64(&next_ready_seq) ||
      !r.ReadU64(&next_lease_id) || !r.ReadU64(&next_dlq_seq) || !r.ReadU64(&st.enqueued) ||
      !r.ReadU64(&st.dedup_hits) || !r.ReadU64(&st.dequeued) || !r.ReadU64(&st.acked) || !r.ReadU64(&st.nacked) ||
      !r.ReadU64(&st.dead_lettered) || !r.ReadU64(&st.cancelled) || !r.ReadU64(&st.replayed) ||
      !r.ReadU64(&st.expired_leases) || !r.ReadU64(&st.delayed_promoted) || !r.ReadU64(&st.dag_unblocked) ||
      !r.ReadU64(&st.dag_cascaded_dead)) {
    return QErr::kCorruptStream;
  }

  uint32_t job_count = 0, dedup_count = 0;
  if (!r.ReadU32(&job_count) || !r.ReadU32(&dedup_count)) return QErr::kCorruptStream;

  // Guard against forged huge counts causing OOM/CPU DoS before allocating anything
  size_t remaining = r.Remaining();
  size_t min_job = kMinEncodedJobBytes + (ver >= 2 ? 8 : 0);
  if (static_cast<size_t>(job_count) > remaining / min_job) return QErr::kCorruptStream;
  if (static_cast<size_t>(dedup_count) > remaining / kMinEncodedDedupBytes) return QErr::kCorruptStream;
  if (static_cast<size_t>(job_count) * min_job + static_cast<size_t>(dedup_count) * kMinEncodedDedupBytes >
      remaining) {
    return QErr::kCorruptStream;
  }

  out->ResetForDecode(paused_u8 != 0, tick_rr_phase, next_job_seq, next_create_seq, next_ready_seq, next_lease_id,
                      next_dlq_seq, st);

  for (uint32_t i = 0; i < job_count; ++i) {
    JobRecord j;
    uint8_t st_u8 = 0, bt_u8 = 0, odf_u8 = 0, kc_u8 = 0, ld_u8 = 0;
    if (!r.ReadLengthPrefixed(&j.job_id) || !r.ReadLengthPrefixed(&j.payload) || !r.ReadLengthPrefixed(&j.result) ||
        !r.ReadLengthPrefixed(&j.last_error) || !r.ReadLengthPrefixed(&j.worker_id) ||
        !r.ReadLengthPrefixed(&j.dedup_key) || !r.ReadU8(&st_u8) || !r.ReadI32(&j.priority) ||
        !r.ReadU64(&j.create_seq) || !r.ReadU64(&j.ready_seq) || !r.ReadU64(&j.dlq_seq) ||
        !r.ReadI64(&j.created_at_ms) || !r.ReadI64(&j.visible_at_ms) || !r.ReadI64(&j.delay_ms) ||
        !r.ReadI64(&j.completed_at_ms) || !r.ReadI64(&j.terminal_expire_at_ms) || !r.ReadU32(&j.attempts) ||
        !r.ReadU32(&j.max_attempts) || !r.ReadU8(&bt_u8) || !r.ReadI64(&j.backoff_base_ms) ||
        !r.ReadI64(&j.backoff_max_ms) || !r.ReadU64(&j.lease_id) || !r.ReadI64(&j.lease_ttl_ms) ||
        (ver >= 2 && (!r.ReadI64(&j.active_ttl_ms) || j.active_ttl_ms < 0)) ||
        !r.ReadI64(&j.lease_expire_at_ms) || !r.ReadU32(&j.pending_deps) || !r.ReadU8(&odf_u8) ||
        !r.ReadU8(&kc_u8) || !r.ReadU8(&ld_u8)) {
      return QErr::kCorruptStream;
    }
    if (st_u8 > static_cast<uint8_t>(JobState::kCancelled) || bt_u8 > static_cast<uint8_t>(BackoffType::kExp) ||
        odf_u8 > static_cast<uint8_t>(OnDepFail::kIgnore) || j.max_attempts == 0) {
      return QErr::kCorruptStream;
    }
    j.state = static_cast<JobState>(st_u8);
    j.backoff_type = static_cast<BackoffType>(bt_u8);
    j.on_dep_fail = static_cast<OnDepFail>(odf_u8);
    j.keep_completed = (kc_u8 != 0);
    j.has_lifecycle_dedup = (ld_u8 != 0);

    uint32_t dep_cnt = 0;
    if (!r.ReadU32(&dep_cnt)) return QErr::kCorruptStream;
    if (static_cast<size_t>(dep_cnt) > r.Remaining() / 4) return QErr::kCorruptStream;
    j.deps.reserve(dep_cnt);
    for (uint32_t d = 0; d < dep_cnt; ++d) {
      RmString dep_id;
      if (!r.ReadLengthPrefixed(&dep_id)) return QErr::kCorruptStream;
      j.deps.push_back(std::move(dep_id));
    }

    uint32_t unres_cnt = 0;
    if (!r.ReadU32(&unres_cnt)) return QErr::kCorruptStream;
    if (static_cast<size_t>(unres_cnt) > r.Remaining() / 4) return QErr::kCorruptStream;
    j.unresolved_deps.reserve(unres_cnt);
    for (uint32_t d = 0; d < unres_cnt; ++d) {
      RmString dep_id;
      if (!r.ReadLengthPrefixed(&dep_id)) return QErr::kCorruptStream;
      if (!j.unresolved_deps.insert(std::move(dep_id)).second) return QErr::kCorruptStream;
    }

    QErr err = out->LoadDecodedJob(std::move(j));
    if (err != QErr::kOk) return err;
  }

  for (uint32_t i = 0; i < dedup_count; ++i) {
    RmString key;
    int64_t exp = 0;
    uint64_t job_create_seq = 0;
    uint8_t last_state_u8 = 0;
    RmString jid;
    if (!r.ReadLengthPrefixed(&key) || !r.ReadI64(&exp) || !r.ReadU64(&job_create_seq) || !r.ReadU8(&last_state_u8) ||
        !r.ReadLengthPrefixed(&jid)) {
      return QErr::kCorruptStream;
    }
    if (key.empty() || jid.empty() || exp < 0 || last_state_u8 > static_cast<uint8_t>(JobState::kCancelled)) {
      return QErr::kCorruptStream;
    }
    out->LoadDecodedDedup(std::move(key), exp, job_create_seq, static_cast<JobState>(last_state_u8), std::move(jid));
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
