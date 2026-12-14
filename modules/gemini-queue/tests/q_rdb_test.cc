#define REDISMODULE_EXPERIMENTAL_API
extern "C" {
#include "redismodule.h"
}
#include "mock_redismodule_io.h"

#include <gtest/gtest.h>

#include <new>
#include <string>

#include "q_codec.h"
#include "q_engine.h"
#include "q_type.h"
#include "rm_alloc.h"

using namespace gemini_queue;

class QueueRdbTest : public ::testing::Test {
 protected:
  void SetUp() override { InstallMockRedisModuleIO(); }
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
  RedisModuleString* fake_key = reinterpret_cast<RedisModuleString*>(const_cast<char*>("myq"));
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

  FreeQueue(copied_raw);
  FreeQueue(loaded);
  FreeQueue(q);
}
