extern "C" {
#include "valkeymodule.h"
}
#include "mock_valkeymodule_io.h"

#include <gtest/gtest.h>

#include <new>
#include <string>

#include "q_codec.h"
#include "q_engine.h"
#include "q_type.h"
#include "gemini_alloc.h"

using namespace gemini_queue;

class QueueRdbTest : public ::testing::Test {
 protected:
  void SetUp() override { InstallMockValkeyModuleIO(); }
};

TEST_F(QueueRdbTest, RdbSaveLoadCopyDigestAndMemUsage) {
  auto* q = new (RMAlloc(sizeof(QueueEngine))) QueueEngine();
  QueueLimits lim;

  EnqueueOpts o1;
  o1.job_id = "p1";
  o1.payload = "hello";
  o1.priority = 5;
  ASSERT_EQ(q->Enqueue(o1, 1000, lim).err, QErr::kOk);

  EnqueueOpts o2;
  o2.job_id = "c1";
  o2.payload = "child";
  o2.depends_on = {"p1"};
  ASSERT_EQ(q->Enqueue(o2, 1000, lim).err, QErr::kOk);

  auto dq = q->Dequeue(1, "w1", 5000, 1010, lim);
  ASSERT_EQ(dq.size(), 1u);

  MockRdbStream stream;
  RdbSaveQueue(stream.IO(), q);
  stream.Rewind();

  void* raw = RdbLoadQueue(stream.IO(), kQueueRdbEncVer);
  ASSERT_NE(raw, nullptr);
  auto* loaded = static_cast<QueueEngine*>(raw);

  EXPECT_EQ(loaded->TotalJobs(), q->TotalJobs());
  EXPECT_GT(QueueMemUsage2(nullptr, loaded, 0), 0u);
  EXPECT_EQ(FreeEffortQueue2(nullptr, loaded), loaded->TotalJobs() + 1);

  MockDigest d1, d2, d3;
  DigestQueue(d1.Handle(), q);
  DigestQueue(d2.Handle(), loaded);
  EXPECT_TRUE(d1.ended);
  EXPECT_EQ(d1.bytes, d2.bytes);

  void* copied_raw = CopyQueue2(nullptr, q);
  ASSERT_NE(copied_raw, nullptr);
  DigestQueue(d3.Handle(), copied_raw);
  EXPECT_EQ(d1.bytes, d3.bytes);

  // Verify deep copy isolation
  auto* copied_q = static_cast<QueueEngine*>(copied_raw);
  ASSERT_EQ(copied_q->Ack("p1", dq[0].lease_id, true, "done", 1020, lim).err, QErr::kOk);
  EXPECT_EQ(copied_q->Counts().ready, 1u);
  EXPECT_EQ(q->Counts().active, 1u);

  // Unsupported encver
  stream.Rewind();
  EXPECT_EQ(RdbLoadQueue(stream.IO(), 99), nullptr);

  // Verify multi-chunk (>64 KB) AofRewriteQueue emits Q.LOADCHUNK chunks that reassemble & decode with matching digest
  for (int i = 0; i < 80; ++i) {
    EnqueueOpts big;
    big.job_id = "big_" + std::to_string(i);
    big.payload = std::string(1024, static_cast<char>('a' + (i % 26)));
    ASSERT_EQ(q->Enqueue(big, 1050 + i, lim).err, QErr::kOk);
  }
  MockAofStream aof;
  ValkeyModuleString* fake_key = reinterpret_cast<ValkeyModuleString*>(const_cast<char*>("myq"));
  AofRewriteQueue(aof.IO(), fake_key, q);
  ASSERT_GE(aof.commands.size(), 2u);
  std::string reassembled;
  for (size_t i = 0; i < aof.commands.size(); ++i) {
    EXPECT_EQ(aof.commands[i].cmdname, "Q.LOADCHUNK");
    ASSERT_EQ(aof.commands[i].args.size(), 4u);
    reassembled.append(aof.commands[i].args[3]);
  }
  QueueEngine decoded_aof;
  ASSERT_EQ(DecodeQueue(reassembled, &decoded_aof), QErr::kOk);
  uint8_t da[16], db[16];
  ComputeCanonicalDigest(*q, da);
  ComputeCanonicalDigest(decoded_aof, db);
  EXPECT_EQ(std::memcmp(da, db, 16), 0);

  // DefragQueue relocates QueueEngine and all internal heap buffers while preserving state & digest.
  MockDigest d_before;
  DigestQueue(d_before.Handle(), q);
  void* defrag_val = q;
  EXPECT_EQ(DefragQueue(nullptr, nullptr, &defrag_val), 0);
  EXPECT_NE(defrag_val, static_cast<void*>(q));
  q = static_cast<QueueEngine*>(defrag_val);
  MockDigest d_after;
  DigestQueue(d_after.Handle(), q);
  EXPECT_EQ(d_before.bytes, d_after.bytes);
  // Mutations after defrag remain healthy.
  ASSERT_EQ(q->Ack("p1", dq[0].lease_id, true, "done_after_defrag", 1200, lim).err, QErr::kOk);
  EXPECT_EQ(q->Counts().active, 0u);
  EXPECT_EQ(DefragQueue(nullptr, nullptr, nullptr), 0);
  void* null_val = nullptr;
  EXPECT_EQ(DefragQueue(nullptr, nullptr, &null_val), 0);

  FreeQueue(copied_raw);
  FreeQueue(loaded);
  FreeQueue(q);
}

TEST_F(QueueRdbTest, DefragStepIncrementalYieldAndMidMutation) {
  auto* q = new (RMAlloc(sizeof(QueueEngine))) QueueEngine();
  QueueLimits lim;
  for (int i = 0; i < 600; ++i) {
    EnqueueOpts o;
    o.job_id = "yield_job_long_identifier_" + std::to_string(i);
    o.dedup_key = "yield_dedup_long_identifier_" + std::to_string(i);
    o.dedup_ttl_ms = 60000;
    o.payload = "job_payload_exceeding_sso_threshold_" + std::to_string(i);
    ASSERT_EQ(q->Enqueue(o, 1000 + i, lim).err, QErr::kOk);
  }

  MockDigest d_before;
  DigestQueue(d_before.Handle(), q);

  auto reloc = [](void*, void* ptr) -> void* { return Mock_DefragAlloc(nullptr, ptr); };
  auto always_stop = [](void* ctx) -> bool {
    ++(*static_cast<int*>(ctx));
    return true;
  };

  uint64_t cursor = 0;
  int checks = 0;
  int ticks = 0;
  while (true) {
    ++ticks;
    if (q->DefragStep(reloc, always_stop, &checks, &cursor)) break;
    ASSERT_LT(ticks, 1000);
  }
  EXPECT_EQ(cursor, 0u);
  EXPECT_GE(ticks, 6);  // phase 0 + id_to_slot_ + dedup_map_ + slots_ multiple 256-item slices

  MockDigest d_after;
  DigestQueue(d_after.Handle(), q);
  EXPECT_EQ(d_before.bytes, d_after.bytes);

  // Second incremental pass cancelling jobs between ticks must remain safe.
  cursor = 0;
  ticks = 0;
  while (true) {
    ++ticks;
    bool done = q->DefragStep(reloc, always_stop, &checks, &cursor);
    if (ticks == 2) {
      for (int i = 0; i < 100; ++i) {
        ASSERT_EQ(q->Cancel("yield_job_long_identifier_" + std::to_string(i), true, 2000, lim).err, QErr::kOk);
      }
    }
    if (done) break;
    ASSERT_LT(ticks, 1000);
  }
  EXPECT_EQ(cursor, 0u);
  EXPECT_EQ(q->Counts().ready, 500u);

  FreeQueue(q);
}
