#include "cluster_codec.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace gemini_search;

TEST(ClusterCodecTest, Crc32KnownVectors) {
  EXPECT_EQ(ComputeCrc32(""), 0u);
  EXPECT_EQ(ComputeCrc32("123456789"), 0xCBF43926u);
  EXPECT_NE(ComputeCrc32("hello"), ComputeCrc32("hellp"));
}

TEST(ClusterCodecTest, BinaryWriterReaderPrimitives) {
  BinaryWriter w;
  w.WriteU8(0xAB);
  w.WriteU16(0x1234);
  w.WriteU32(0xDEADBEEFu);
  w.WriteU64(0x0123456789ABCDEFull);
  w.WriteI64(-9876543210123LL);
  w.WriteDouble(3.141592653589793);
  w.WriteBool(true);
  w.WriteBool(false);
  w.WriteVarUint(0);
  w.WriteVarUint(127);
  w.WriteVarUint(128);
  w.WriteVarUint(std::numeric_limits<uint64_t>::max());
  w.WriteVarInt(0);
  w.WriteVarInt(-1);
  w.WriteVarInt(1);
  w.WriteVarInt(std::numeric_limits<int64_t>::min());
  w.WriteVarInt(std::numeric_limits<int64_t>::max());
  w.WriteString("gemini-search-cluster");
  w.WriteString("");
  std::vector<std::string> vec = {"alpha", "", "gamma", std::string("a\0b", 3)};
  w.WriteStringVec(vec);

  BinaryReader r(w.Buffer());
  uint8_t u8 = 0;
  uint16_t u16 = 0;
  uint32_t u32 = 0;
  uint64_t u64 = 0;
  int64_t i64 = 0;
  double d = 0.0;
  bool b1 = false, b2 = true;
  uint64_t vu0 = 1, vu1 = 0, vu2 = 0, vumax = 0;
  int64_t vi0 = 1, vim1 = 0, vi1 = 0, vimin = 0, vimax = 0;
  std::string s1, s2;
  std::vector<std::string> vec_out;

  ASSERT_TRUE(r.ReadU8(u8));
  ASSERT_TRUE(r.ReadU16(u16));
  ASSERT_TRUE(r.ReadU32(u32));
  ASSERT_TRUE(r.ReadU64(u64));
  ASSERT_TRUE(r.ReadI64(i64));
  ASSERT_TRUE(r.ReadDouble(d));
  ASSERT_TRUE(r.ReadBool(b1));
  ASSERT_TRUE(r.ReadBool(b2));
  ASSERT_TRUE(r.ReadVarUint(vu0));
  ASSERT_TRUE(r.ReadVarUint(vu1));
  ASSERT_TRUE(r.ReadVarUint(vu2));
  ASSERT_TRUE(r.ReadVarUint(vumax));
  ASSERT_TRUE(r.ReadVarInt(vi0));
  ASSERT_TRUE(r.ReadVarInt(vim1));
  ASSERT_TRUE(r.ReadVarInt(vi1));
  ASSERT_TRUE(r.ReadVarInt(vimin));
  ASSERT_TRUE(r.ReadVarInt(vimax));
  ASSERT_TRUE(r.ReadString(s1));
  ASSERT_TRUE(r.ReadString(s2));
  ASSERT_TRUE(r.ReadStringVec(vec_out));
  EXPECT_TRUE(r.AtEnd());

  EXPECT_EQ(u8, 0xAB);
  EXPECT_EQ(u16, 0x1234);
  EXPECT_EQ(u32, 0xDEADBEEFu);
  EXPECT_EQ(u64, 0x0123456789ABCDEFull);
  EXPECT_EQ(i64, -9876543210123LL);
  EXPECT_DOUBLE_EQ(d, 3.141592653589793);
  EXPECT_TRUE(b1);
  EXPECT_FALSE(b2);
  EXPECT_EQ(vu0, 0u);
  EXPECT_EQ(vu1, 127u);
  EXPECT_EQ(vu2, 128u);
  EXPECT_EQ(vumax, std::numeric_limits<uint64_t>::max());
  EXPECT_EQ(vi0, 0);
  EXPECT_EQ(vim1, -1);
  EXPECT_EQ(vi1, 1);
  EXPECT_EQ(vimin, std::numeric_limits<int64_t>::min());
  EXPECT_EQ(vimax, std::numeric_limits<int64_t>::max());
  EXPECT_EQ(s1, "gemini-search-cluster");
  EXPECT_EQ(s2, "");
  EXPECT_EQ(vec_out, vec);
}

TEST(ClusterCodecTest, ReaderRejectsMalformedBounds) {
  // Non-finite double rejected by default
  BinaryWriter w;
  w.WriteDouble(std::numeric_limits<double>::quiet_NaN());
  w.WriteDouble(std::numeric_limits<double>::infinity());
  BinaryReader r(w.Buffer());
  double d = 0.0;
  EXPECT_FALSE(r.ReadDouble(d));
  EXPECT_FALSE(r.ReadDouble(d));

  // Invalid bool value (2)
  uint8_t bad_bool[1] = {2};
  BinaryReader rb(bad_bool, 1);
  bool bv = false;
  EXPECT_FALSE(rb.ReadBool(bv));

  // Overflow varint (10th byte > 1)
  uint8_t overflow_vi[10] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x02};
  BinaryReader rvi(overflow_vi, sizeof(overflow_vi));
  uint64_t vu = 0;
  EXPECT_FALSE(rvi.ReadVarUint(vu));

  // Huge claimed string length with small buffer (must reject without OOM)
  BinaryWriter ws;
  ws.WriteVarUint(1000000000ULL);
  BinaryReader rs(ws.Buffer());
  std::string out_s;
  EXPECT_FALSE(rs.ReadString(out_s));

  // Huge claimed vector count with tiny buffer
  BinaryWriter wv;
  wv.WriteVarUint(999999ULL);
  BinaryReader rv(wv.Buffer());
  std::vector<std::string> out_v;
  EXPECT_FALSE(rv.ReadStringVec(out_v));
}

TEST(ClusterCodecTest, AllOpCodesFrameRoundTrip) {
  const std::vector<RpcOpCode> all_ops = {
      RpcOpCode::kRpcPing,           RpcOpCode::kRpcPong,
      RpcOpCode::kRpcDdlCreate,      RpcOpCode::kRpcDdlDrop,
      RpcOpCode::kRpcDdlAlter,       RpcOpCode::kRpcDdlAlias,
      RpcOpCode::kRpcDdlSyn,         RpcOpCode::kRpcDdlDict,
      RpcOpCode::kRpcDdlResp,        RpcOpCode::kRpcSchemaSyncReq,
      RpcOpCode::kRpcSchemaSyncResp, RpcOpCode::kRpcSearchPhase1,
      RpcOpCode::kRpcSearchPhase1Resp, RpcOpCode::kRpcFetchDocs,
      RpcOpCode::kRpcFetchDocsResp,  RpcOpCode::kRpcDfsTermStats,
      RpcOpCode::kRpcDfsTermStatsResp, RpcOpCode::kRpcHybridPhase1,
      RpcOpCode::kRpcHybridPhase1Resp, RpcOpCode::kRpcAggMap,
      RpcOpCode::kRpcAggMapResp,     RpcOpCode::kRpcInfoStats,
      RpcOpCode::kRpcInfoStatsResp,  RpcOpCode::kRpcTagVals,
      RpcOpCode::kRpcTagValsResp,    RpcOpCode::kRpcSpellCheck,
      RpcOpCode::kRpcSpellCheckResp, RpcOpCode::kRpcSuggest,
      RpcOpCode::kRpcSuggestResp,    RpcOpCode::kRpcCursor,
      RpcOpCode::kRpcCursorResp,     RpcOpCode::kRpcSlotSkipMembers,
      RpcOpCode::kRpcSlotSkipMembersResp, RpcOpCode::kRpcSlotSkipMembersAck,
      RpcOpCode::kRpcSlotSkipMembersAckResp,
  };

  uint64_t req_id = 100;
  for (RpcOpCode op : all_ops) {
    std::string payload = "payload_for_" + std::to_string(static_cast<uint16_t>(op));
    std::string encoded;
    ASSERT_TRUE(EncodeRpcFrame(op, kRpcFlagResponse, req_id, payload, encoded));

    RpcFrame decoded;
    size_t consumed = 0;
    EXPECT_EQ(DecodeRpcFrame(reinterpret_cast<const uint8_t*>(encoded.data()), encoded.size(),
                             decoded, consumed),
              FrameDecodeStatus::kOk);
    EXPECT_EQ(consumed, encoded.size());
    EXPECT_EQ(decoded.header.version, kRpcProtocolVersion);
    EXPECT_EQ(decoded.header.opcode, op);
    EXPECT_EQ(decoded.header.flags, kRpcFlagResponse);
    EXPECT_EQ(decoded.header.request_id, req_id);
    EXPECT_EQ(decoded.payload, payload);
    req_id++;
  }
}

TEST(ClusterCodecTest, FrameValidationAndStreaming) {
  std::string encoded;
  ASSERT_TRUE(EncodeRpcFrame(RpcOpCode::kRpcSearchPhase1, kRpcFlagNone, 42, "hello world", encoded));

  // Partial streaming byte-by-byte returns kIncomplete until final byte
  RpcFrame frame;
  size_t consumed = 0;
  for (size_t partial = 0; partial < encoded.size(); partial++) {
    EXPECT_EQ(DecodeRpcFrame(reinterpret_cast<const uint8_t*>(encoded.data()), partial, frame,
                             consumed),
              FrameDecodeStatus::kIncomplete);
    EXPECT_EQ(consumed, 0u);
  }
  EXPECT_EQ(DecodeRpcFrame(reinterpret_cast<const uint8_t*>(encoded.data()), encoded.size(), frame,
                           consumed),
            FrameDecodeStatus::kOk);
  EXPECT_EQ(consumed, encoded.size());

  // Bad magic
  std::string bad_magic = encoded;
  bad_magic[0] = 'X';
  EXPECT_EQ(DecodeRpcFrame(reinterpret_cast<const uint8_t*>(bad_magic.data()), bad_magic.size(),
                           frame, consumed),
            FrameDecodeStatus::kInvalidMagic);

  // Header CRC mismatch
  std::string bad_hcrc = encoded;
  bad_hcrc[10] ^= 0x01;
  EXPECT_EQ(DecodeRpcFrame(reinterpret_cast<const uint8_t*>(bad_hcrc.data()), bad_hcrc.size(),
                           frame, consumed),
            FrameDecodeStatus::kHeaderCrcMismatch);

  // Payload CRC mismatch
  std::string bad_pcrc = encoded;
  bad_pcrc.back() ^= 0x80;
  EXPECT_EQ(DecodeRpcFrame(reinterpret_cast<const uint8_t*>(bad_pcrc.data()), bad_pcrc.size(),
                           frame, consumed),
            FrameDecodeStatus::kPayloadCrcMismatch);

  // Unsupported version (with valid header CRC)
  std::string bad_ver = encoded;
  bad_ver[4] = kRpcProtocolVersion - 1;
  bad_ver[5] = 0;
  uint32_t new_hcrc = ComputeCrc32(reinterpret_cast<const uint8_t*>(bad_ver.data()), 22);
  bad_ver[22] = static_cast<char>(new_hcrc & 0xFF);
  bad_ver[23] = static_cast<char>((new_hcrc >> 8) & 0xFF);
  bad_ver[24] = static_cast<char>((new_hcrc >> 16) & 0xFF);
  bad_ver[25] = static_cast<char>((new_hcrc >> 24) & 0xFF);
  EXPECT_EQ(DecodeRpcFrame(reinterpret_cast<const uint8_t*>(bad_ver.data()), bad_ver.size(), frame,
                           consumed),
            FrameDecodeStatus::kUnsupportedVersion);

  // Oversized payload_len (> 32 MiB) in header with valid header CRC
  std::string oversized = encoded;
  uint32_t huge_len = kMaxRpcPayloadBytes + 1;
  oversized[18] = static_cast<char>(huge_len & 0xFF);
  oversized[19] = static_cast<char>((huge_len >> 8) & 0xFF);
  oversized[20] = static_cast<char>((huge_len >> 16) & 0xFF);
  oversized[21] = static_cast<char>((huge_len >> 24) & 0xFF);
  uint32_t ov_hcrc = ComputeCrc32(reinterpret_cast<const uint8_t*>(oversized.data()), 22);
  oversized[22] = static_cast<char>(ov_hcrc & 0xFF);
  oversized[23] = static_cast<char>((ov_hcrc >> 8) & 0xFF);
  oversized[24] = static_cast<char>((ov_hcrc >> 16) & 0xFF);
  oversized[25] = static_cast<char>((ov_hcrc >> 24) & 0xFF);
  RpcFrameHeader hdr;
  EXPECT_EQ(DecodeRpcHeader(reinterpret_cast<const uint8_t*>(oversized.data()), oversized.size(),
                            hdr),
            FrameDecodeStatus::kPayloadTooLarge);
}

TEST(ClusterCodecTest, ControlPayloadsRoundTrip) {
  RpcErrorPayload err_in{503, "shard unavailable"};
  std::string err_buf;
  EncodeErrorPayload(err_in, err_buf);
  RpcErrorPayload err_out;
  ASSERT_TRUE(DecodeErrorPayload(err_buf, err_out));
  EXPECT_EQ(err_out.code, err_in.code);
  EXPECT_EQ(err_out.message, err_in.message);

  RpcPingPayload ping_in{"0123456789abcdef0123456789abcdef01234567", 123456789ULL, 77ULL, 26379};
  std::string ping_buf;
  EncodePingPayload(ping_in, ping_buf);
  RpcPingPayload ping_out;
  ASSERT_TRUE(DecodePingPayload(ping_buf, ping_out));
  EXPECT_EQ(ping_out.sender_node_id, ping_in.sender_node_id);
  EXPECT_EQ(ping_out.timestamp_ms, ping_in.timestamp_ms);
  EXPECT_EQ(ping_out.schema_epoch, ping_in.schema_epoch);
  EXPECT_EQ(ping_out.rpc_port, ping_in.rpc_port);

  RpcPongPayload pong_in{"fedcba9876543210fedcba9876543210fedcba98", 123456789ULL, 123456795ULL,
                         88ULL, 26380};
  std::string pong_buf;
  EncodePongPayload(pong_in, pong_buf);
  RpcPongPayload pong_out;
  ASSERT_TRUE(DecodePongPayload(pong_buf, pong_out));
  EXPECT_EQ(pong_out.responder_node_id, pong_in.responder_node_id);
  EXPECT_EQ(pong_out.echo_timestamp_ms, pong_in.echo_timestamp_ms);
  EXPECT_EQ(pong_out.responder_time_ms, pong_in.responder_time_ms);
  EXPECT_EQ(pong_out.schema_epoch, pong_in.schema_epoch);
  EXPECT_EQ(pong_out.rpc_port, pong_in.rpc_port);

  ClusterBusHello hello_in{kClusterBusHelloVersion, 27001, 9999ULL, kRpcProtocolVersion, 1};
  std::string hello_buf;
  EncodeClusterBusHello(hello_in, hello_buf);
  ASSERT_EQ(hello_buf.size(), kClusterBusHelloBytes);
  ClusterBusHello hello_out;
  ASSERT_TRUE(DecodeClusterBusHello(reinterpret_cast<const uint8_t*>(hello_buf.data()),
                                    hello_buf.size(), hello_out));
  EXPECT_EQ(hello_out.rpc_port, 27001u);
  EXPECT_EQ(hello_out.schema_epoch, 9999ULL);
  EXPECT_EQ(hello_out.protocol_ver, kRpcProtocolVersion);
  EXPECT_EQ(hello_out.flags, 1u);
  hello_in.protocol_ver = kRpcProtocolVersion - 1;
  std::string incompatible;
  EncodeClusterBusHello(hello_in, incompatible);
  EXPECT_FALSE(DecodeClusterBusHello(reinterpret_cast<const uint8_t*>(incompatible.data()),
                                     incompatible.size(), hello_out));

  // Corrupt ClusterBusHello CRC
  hello_buf[10] ^= 0x04;
  EXPECT_FALSE(DecodeClusterBusHello(reinterpret_cast<const uint8_t*>(hello_buf.data()),
                                     hello_buf.size(), hello_out));
}

TEST(ClusterCodecTest, FuzzTruncationAndBitFlips10000Iterations) {
  RpcPingPayload ping{"0123456789abcdef0123456789abcdef01234567", 424242, 123, 27000};
  std::string ping_payload;
  EncodePingPayload(ping, ping_payload);
  std::string valid_frame;
  ASSERT_TRUE(EncodeRpcFrame(RpcOpCode::kRpcPing, kRpcFlagNone, 999, ping_payload, valid_frame));

  ClusterBusHello hello{kClusterBusHelloVersion, 27000, 123, kRpcProtocolVersion, 1};
  std::string valid_hello;
  EncodeClusterBusHello(hello, valid_hello);

  std::mt19937_64 rng(0xCAFEBABE12345678ULL);

  for (int iter = 0; iter < 10000; iter++) {
    int mode = iter % 4;
    if (mode == 0) {
      // Random truncation of valid frame
      size_t cut = rng() % valid_frame.size();
      RpcFrame out;
      size_t consumed = 0;
      FrameDecodeStatus st = DecodeRpcFrame(
          reinterpret_cast<const uint8_t*>(valid_frame.data()), cut, out, consumed);
      EXPECT_EQ(st, FrameDecodeStatus::kIncomplete);
    } else if (mode == 1) {
      // Bit flip in valid frame must NEVER decode as kOk
      std::string mutated = valid_frame;
      size_t pos = rng() % mutated.size();
      uint8_t mask = static_cast<uint8_t>(1u << (rng() % 8));
      mutated[pos] = static_cast<char>(static_cast<uint8_t>(mutated[pos]) ^ mask);
      RpcFrame out;
      size_t consumed = 0;
      FrameDecodeStatus st = DecodeRpcFrame(
          reinterpret_cast<const uint8_t*>(mutated.data()), mutated.size(), out, consumed);
      EXPECT_NE(st, FrameDecodeStatus::kOk);
    } else if (mode == 2) {
      // Completely random bytes fed to all decoders
      size_t rlen = rng() % 128;
      std::string rand_buf(rlen, '\0');
      for (size_t i = 0; i < rlen; i++) rand_buf[i] = static_cast<char>(rng() & 0xFF);
      RpcFrame out;
      size_t consumed = 0;
      (void)DecodeRpcFrame(reinterpret_cast<const uint8_t*>(rand_buf.data()), rand_buf.size(), out,
                           consumed);
      RpcPingPayload po;
      (void)DecodePingPayload(rand_buf, po);
      RpcPongPayload pgo;
      (void)DecodePongPayload(rand_buf, pgo);
      RpcErrorPayload eo;
      (void)DecodeErrorPayload(rand_buf, eo);
      ClusterBusHello ho;
      (void)DecodeClusterBusHello(reinterpret_cast<const uint8_t*>(rand_buf.data()),
                                  rand_buf.size(), ho);
    } else {
      // Bit flip or truncation on ClusterBusHello
      std::string mutated = valid_hello;
      if (rng() % 2 == 0) {
        mutated.resize(rng() % valid_hello.size());
      } else {
        size_t pos = rng() % mutated.size();
        mutated[pos] = static_cast<char>(static_cast<uint8_t>(mutated[pos]) ^ (1u << (rng() % 8)));
      }
      ClusterBusHello ho;
      EXPECT_FALSE(DecodeClusterBusHello(reinterpret_cast<const uint8_t*>(mutated.data()),
                                         mutated.size(), ho));
    }
  }
}

TEST(ClusterCodecTest, DdlAndSchemaSyncPayloadsRoundTrip) {
  RpcDdlRequest ddl_req;
  ddl_req.schema_epoch = 4242;
  ddl_req.coordinator_node_id = "0123456789abcdef0123456789abcdef01234567";
  ddl_req.cmd_name = "FT.CREATE";
  ddl_req.args = {"idx1", "ON", "HASH", "PREFIX", "1", "doc:", "SCHEMA", "title", "TEXT"};
  ddl_req.flags = kDdlPrepare;
  ddl_req.transaction = 93;

  std::string ddl_req_buf;
  EncodeDdlRequest(ddl_req, ddl_req_buf);
  RpcDdlRequest ddl_req_out;
  ASSERT_TRUE(DecodeDdlRequest(ddl_req_buf, ddl_req_out));
  EXPECT_EQ(ddl_req_out.schema_epoch, ddl_req.schema_epoch);
  EXPECT_EQ(ddl_req_out.coordinator_node_id, ddl_req.coordinator_node_id);
  EXPECT_EQ(ddl_req_out.cmd_name, ddl_req.cmd_name);
  EXPECT_EQ(ddl_req_out.args, ddl_req.args);
  EXPECT_EQ(ddl_req_out.flags, ddl_req.flags);
  ddl_req.flags = kDdlFlagNone;
  EncodeDdlRequest(ddl_req, ddl_req_buf);
  EXPECT_FALSE(DecodeDdlRequest(ddl_req_buf, ddl_req_out));
  for (auto phase : {kDdlPrepare, kDdlCommit, kDdlAbort}) {
    ddl_req.flags = phase;
    ddl_req.transaction = 93;
    ddl_req.schema_digest = 12345;
    ddl_req.deadline_ms = 123456789;
    EncodeDdlRequest(ddl_req, ddl_req_buf);
    ASSERT_TRUE(DecodeDdlRequest(ddl_req_buf, ddl_req_out));
    EXPECT_EQ(ddl_req_out.flags, phase);
    EXPECT_EQ(ddl_req_out.transaction, 93u);
    EXPECT_EQ(ddl_req_out.schema_digest, 12345u);
    EXPECT_EQ(ddl_req_out.deadline_ms, 123456789);
    ddl_req_buf.pop_back();
    EXPECT_FALSE(DecodeDdlRequest(ddl_req_buf, ddl_req_out));
  }

  RpcDdlResponse ddl_resp{true, 3, 4242, ""};
  std::string ddl_resp_buf;
  EncodeDdlResponse(ddl_resp, ddl_resp_buf);
  RpcDdlResponse ddl_resp_out;
  ASSERT_TRUE(DecodeDdlResponse(ddl_resp_buf, ddl_resp_out));
  EXPECT_TRUE(ddl_resp_out.ok);
  EXPECT_EQ(ddl_resp_out.int_reply, 3);
  EXPECT_EQ(ddl_resp_out.applied_epoch, 4242u);
  EXPECT_TRUE(ddl_resp_out.error_msg.empty());

  // Full SchemaSync round-trip including all field types & vector HNSW BQ+RERANK
  RpcSchemaSyncRequest sync_req{"fedcba9876543210fedcba9876543210fedcba98", 10};
  std::string sync_req_buf;
  EncodeSchemaSyncRequest(sync_req, sync_req_buf);
  RpcSchemaSyncRequest sync_req_out;
  ASSERT_TRUE(DecodeSchemaSyncRequest(sync_req_buf, sync_req_out));
  EXPECT_EQ(sync_req_out.requester_node_id, sync_req.requester_node_id);
  EXPECT_EQ(sync_req_out.local_schema_epoch, 10u);
  EXPECT_EQ(sync_req_out.schema_digest, 0u);
  sync_req_buf.resize(sync_req_buf.size() - sizeof(uint64_t));
  EXPECT_FALSE(DecodeSchemaSyncRequest(sync_req_buf, sync_req_out));
  sync_req.schema_digest = 9901;
  EncodeSchemaSyncRequest(sync_req, sync_req_buf);
  ASSERT_TRUE(DecodeSchemaSyncRequest(sync_req_buf, sync_req_out));
  EXPECT_EQ(sync_req_out.schema_digest, 9901u);

  RpcSchemaSyncResponse sync_resp;
  sync_resp.schema_epoch = 99;
  SchemaIndexSnapshot snap;
  snap.spec.name = "full_cluster_idx";
  snap.spec.prefixes = {"doc:", "item:"};
  snap.spec.source_type = IndexSourceType::kJson;
  snap.spec.language = "chinese";
  snap.spec.language_field = "lang";
  snap.spec.custom_dict = "cjk_dict";
  snap.spec.has_custom_stopwords = true;
  snap.spec.custom_stopwords = {"the", "a"};
  snap.spec.nofreqs = true;
  snap.spec.nooffsets = false;
  snap.spec.nohl = true;
  snap.spec.temporary_ttl = 3600;
  snap.spec.filter_expr = "@price > 10";
  snap.spec.skip_initial_scan = false;

  FieldSpec f_txt;
  f_txt.name = "title";
  f_txt.type = FieldType::kText;
  f_txt.json_path = "$.title";
  f_txt.sortable = true;
  f_txt.weight = 2.5;
  f_txt.nostem = true;
  f_txt.phonetic = "dm:en";
  f_txt.index_missing = true;
  snap.spec.fields.push_back(f_txt);

  FieldSpec f_vec;
  f_vec.name = "emb";
  f_vec.type = FieldType::kVector;
  f_vec.vector_params.algorithm = VectorAlgorithm::kHnsw;
  f_vec.vector_params.dim = 128;
  f_vec.vector_params.metric = DistanceMetric::kCosine;
  f_vec.vector_params.m = 24;
  f_vec.vector_params.ef_construction = 128;
  f_vec.vector_params.data_type = VectorDataType::kFloat16;
  f_vec.vector_params.quantization = VectorQuantization::kBq;
  f_vec.vector_params.rerank = VectorRerankType::kFp16;
  f_vec.vector_params.bq_oversample = 6;
  snap.spec.fields.push_back(f_vec);

  FieldSpec f_tag;
  f_tag.name = "tags";
  f_tag.type = FieldType::kTag;
  f_tag.tag_separator = '|';
  f_tag.case_sensitive = true;
  f_tag.index_empty = true;
  snap.spec.fields.push_back(f_tag);

  snap.synonyms = {{"g1", {"fast", "quick"}}, {"g2", {"big", "large"}}};
  sync_resp.indices.push_back(std::move(snap));
  sync_resp.aliases = {{"live_alias", "full_cluster_idx"}};
  sync_resp.term_dicts = {{"cjk_dict", {"redis", "cluster"}}};

  std::string sync_resp_buf;
  EncodeSchemaSyncResponse(sync_resp, sync_resp_buf);
  RpcSchemaSyncResponse sync_resp_out;
  ASSERT_TRUE(DecodeSchemaSyncResponse(sync_resp_buf, sync_resp_out));

  EXPECT_EQ(sync_resp_out.schema_epoch, 99u);
  ASSERT_EQ(sync_resp_out.indices.size(), 1u);
  const auto& os = sync_resp_out.indices[0].spec;
  EXPECT_EQ(os.name, "full_cluster_idx");
  EXPECT_EQ(os.prefixes, (std::vector<std::string>{"doc:", "item:"}));
  EXPECT_EQ(os.source_type, IndexSourceType::kJson);
  EXPECT_EQ(os.language, "chinese");
  EXPECT_EQ(os.language_field, "lang");
  EXPECT_EQ(os.custom_dict, "cjk_dict");
  EXPECT_TRUE(os.has_custom_stopwords);
  EXPECT_EQ(os.custom_stopwords, (std::vector<std::string>{"the", "a"}));
  EXPECT_EQ(os.temporary_ttl, 3600);
  EXPECT_EQ(os.filter_expr, "@price > 10");
  ASSERT_EQ(os.fields.size(), 3u);
  EXPECT_EQ(os.fields[0].json_path, "$.title");
  EXPECT_DOUBLE_EQ(os.fields[0].weight, 2.5);
  EXPECT_EQ(os.fields[1].vector_params.algorithm, VectorAlgorithm::kHnsw);
  EXPECT_EQ(os.fields[1].vector_params.dim, 128u);
  EXPECT_EQ(os.fields[1].vector_params.quantization, VectorQuantization::kBq);
  EXPECT_EQ(os.fields[1].vector_params.rerank, VectorRerankType::kFp16);
  EXPECT_EQ(os.fields[1].vector_params.bq_oversample, 6u);
  EXPECT_EQ(os.fields[2].tag_separator, '|');
  EXPECT_TRUE(os.fields[2].case_sensitive);
  EXPECT_EQ(sync_resp_out.indices[0].synonyms.size(), 2u);
  EXPECT_EQ(sync_resp_out.aliases.size(), 1u);
  EXPECT_EQ(sync_resp_out.term_dicts.size(), 1u);

  // Truncation fuzzing on DDL & SchemaSync decoders
  for (size_t cut = 0; cut < ddl_req_buf.size(); cut++) {
    RpcDdlRequest tmp;
    EXPECT_FALSE(DecodeDdlRequest(std::string_view(ddl_req_buf.data(), cut), tmp));
  }
  for (size_t cut = 0; cut < sync_resp_buf.size(); cut++) {
    RpcSchemaSyncResponse tmp;
    EXPECT_FALSE(DecodeSchemaSyncResponse(std::string_view(sync_resp_buf.data(), cut), tmp));
  }
}

TEST(ClusterCodecTest, YieldDistanceAllowsInfinityAndRejectsNaN) {
  RpcSearchPhase1Response response;
  response.ok = true;
  response.total_hits = 1;
  response.items = {{"doc", 0, 0, "", true, 0}};
  std::string wire;
  RpcSearchPhase1Response decoded;
  const double inf = std::numeric_limits<double>::infinity();
  for (double distance : {inf, -inf}) {
    response.items[0].yield_dist = distance;
    EncodeSearchPhase1Response(response, wire);
    ASSERT_TRUE(DecodeSearchPhase1Response(wire, decoded));
    ASSERT_EQ(decoded.items.size(), 1u);
    EXPECT_EQ(decoded.items[0].yield_dist, distance);
  }
  response.items[0].yield_dist = std::numeric_limits<double>::quiet_NaN();
  EncodeSearchPhase1Response(response, wire);
  EXPECT_FALSE(DecodeSearchPhase1Response(wire, decoded));
}

TEST(ClusterCodecTest, ShardRequestsKeepCompleteParamsAndSlotRanges) {
  auto check = [](auto req, auto encode, auto decode) {
    req.index_name = "idx";
    req.params = {{"vec", std::string("x\0y", 3)}, {"vec", std::string(4097, 'z')}};
    req.dialect = 100;
    req.assigned_slots = {{16383, 16383}, {0, 3}};
    std::string wire;
    encode(req, wire);
    // The last field is a count followed by little-endian pairs in the original order.
    ASSERT_TRUE(wire.ends_with(std::string("\x02\xff\x3f\xff\x3f\x00\x00\x03\x00", 9)));
    decltype(req) out;
    ASSERT_TRUE(decode(wire, out));
    EXPECT_EQ(out.params, req.params);
    EXPECT_EQ(out.assigned_slots, req.assigned_slots);
    EXPECT_EQ(out.dialect, 100);
    EXPECT_FALSE(decode(wire + "x", out));
    EXPECT_EQ(out.assigned_slots, req.assigned_slots);

    // A reused output is reset. A truncated pair must not replace a complete one.
    const auto value = wire.find(req.params.back().second);
    ASSERT_NE(value, std::string::npos);
    EXPECT_FALSE(decode(std::string_view(wire).substr(0, value + 1), out));
    ASSERT_EQ(out.params.size(), 1u);
    EXPECT_EQ(out.params.front(), req.params.front());
    EXPECT_TRUE(out.assigned_slots.empty());
    for (size_t missing = 1; missing <= 4; ++missing) {
      EXPECT_FALSE(decode(std::string_view(wire).substr(0, wire.size() - missing), out));
      ASSERT_EQ(out.assigned_slots.size(), 1u);
      EXPECT_EQ(out.assigned_slots.front(), req.assigned_slots.front());
    }
    for (auto invalid : {std::pair<uint16_t, uint16_t>{3, 2}, {0, 16384}}) {
      req.assigned_slots.back() = invalid;
      encode(req, wire);
      EXPECT_FALSE(decode(wire, out));
      EXPECT_EQ(out.assigned_slots.size(), 1u);
    }

    req.assigned_slots.clear();
    req.params.back().first.assign(4097, 'p');
    encode(req, wire);
    EXPECT_FALSE(decode(wire, out));
    EXPECT_EQ(out.params.size(), 1u);
    req.params.back().first.resize(4096);
    req.assigned_slots.assign(16384, {0, 0});
    req.params.resize(10000);
    encode(req, wire);
    ASSERT_TRUE(decode(wire, out));
    req.params.emplace_back("extra", "");
    encode(req, wire);
    EXPECT_FALSE(decode(wire, out));
    EXPECT_TRUE(out.params.empty());
    req.params.clear();
    req.assigned_slots.emplace_back(0, 0);
    encode(req, wire);
    EXPECT_FALSE(decode(wire, out));
    EXPECT_TRUE(out.assigned_slots.empty());
  };

  check(RpcSearchPhase1Request{}, EncodeSearchPhase1Request, DecodeSearchPhase1Request);
  RpcHybridPhase1Request hybrid;
  hybrid.vec_field = "v";
  hybrid.vec_param = "vec";
  check(hybrid, EncodeHybridPhase1Request, DecodeHybridPhase1Request);
  check(RpcAggMapRequest{}, EncodeAggMapRequest, DecodeAggMapRequest);
}

TEST(ClusterCodecTest, SearchRequestOptionAndFilterBoundaries) {
  RpcSearchPhase1Request req, out;
  req.index_name = "idx";
  req.has_slop = true;
  req.slop = 1000000;
  req.dialect = 0;
  const double inf = std::numeric_limits<double>::infinity();
  req.numeric_filters = {{"price", -inf, inf, true, false}, {"rating", 0, 5, false, true}};
  req.has_geofilter = true;
  req.geofilter_field = "loc";
  auto decode = [&] {
    std::string wire;
    EncodeSearchPhase1Request(req, wire);
    return DecodeSearchPhase1Request(wire, out);
  };
  ASSERT_TRUE(decode());
  EXPECT_EQ(out.slop, req.slop);
  EXPECT_EQ(out.dialect, 0);
  req.dialect = 101;
  EXPECT_FALSE(decode());
  // SLOP and DIALECT are assigned only after both values are valid.
  EXPECT_TRUE(out.has_slop);
  EXPECT_EQ(out.slop, 0);
  EXPECT_EQ(out.dialect, 2);
  req.dialect = 2;
  req.slop = 1000001;
  EXPECT_FALSE(decode());
  req.slop = 0;
  req.numeric_filters.back().max = std::numeric_limits<double>::quiet_NaN();
  EXPECT_FALSE(decode());
  EXPECT_EQ(out.numeric_filters.size(), 1u);
  EXPECT_FALSE(out.has_geofilter);
  req.numeric_filters.back().max = 5;
  req.geofilter_lat = inf;
  EXPECT_FALSE(decode());
  EXPECT_TRUE(out.has_geofilter);
  EXPECT_EQ(out.geofilter_field, "loc");
}

TEST(ClusterCodecTest, SearchPhase1AndFetchDocsRoundTripAndFuzz) {
  RpcSearchPhase1Request p1_req;
  p1_req.index_name = "idx_prod";
  p1_req.query_str = "(@cat:{db})=>[KNN 10 @vec $qv EF_RUNTIME 64]";
  p1_req.params = {{"qv", std::string("\x00\x00\x80\x3f\x00\x00\x00\x00", 8)}};
  p1_req.remaining_timeout_ms = 2500;
  p1_req.limit_k = 30;
  p1_req.count_only = false;
  p1_req.withscores = true;
  p1_req.verbatim = false;
  p1_req.nostopwords = true;
  p1_req.inorder = true;
  p1_req.has_slop = true;
  p1_req.slop = 2;
  p1_req.dialect = 2;
  p1_req.scorer = 1;
  p1_req.has_language = true;
  p1_req.language = "english";
  p1_req.infields = {"title", "body"};
  p1_req.has_inkeys = true;
  p1_req.inkeys = {"doc:1", "doc:2"};
  p1_req.has_sortby = true;
  p1_req.sortby_field = "price";
  p1_req.sortby_desc = true;
  p1_req.numeric_filters = {{"price", -std::numeric_limits<double>::infinity(), 100.0, false, true}};
  p1_req.has_geofilter = true;
  p1_req.geofilter_field = "loc";
  p1_req.geofilter_lon = -122.4194;
  p1_req.geofilter_lat = 37.7749;
  p1_req.geofilter_radius = 10.5;
  p1_req.geofilter_unit = 1;

  std::string p1_req_buf;
  EncodeSearchPhase1Request(p1_req, p1_req_buf);
  RpcSearchPhase1Request p1_req_out;
  ASSERT_TRUE(DecodeSearchPhase1Request(p1_req_buf, p1_req_out));
  EXPECT_EQ(p1_req_out.index_name, p1_req.index_name);
  EXPECT_EQ(p1_req_out.query_str, p1_req.query_str);
  EXPECT_EQ(p1_req_out.params, p1_req.params);
  EXPECT_EQ(p1_req_out.limit_k, 30u);
  EXPECT_TRUE(p1_req_out.withscores);
  EXPECT_TRUE(p1_req_out.has_sortby);
  EXPECT_EQ(p1_req_out.sortby_field, "price");
  ASSERT_EQ(p1_req_out.numeric_filters.size(), 1u);
  EXPECT_TRUE(std::isinf(p1_req_out.numeric_filters[0].min));
  EXPECT_TRUE(p1_req_out.has_geofilter);
  EXPECT_DOUBLE_EQ(p1_req_out.geofilter_radius, 10.5);
  EXPECT_TRUE(p1_req_out.has_slop);
  EXPECT_EQ(p1_req_out.slop, 2);
  for (bool enabled : {true, false}) {
    auto zero = p1_req;
    zero.has_slop = enabled;
    zero.slop = 0;
    std::string encoded;
    EncodeSearchPhase1Request(zero, encoded);
    RpcSearchPhase1Request decoded;
    ASSERT_TRUE(DecodeSearchPhase1Request(encoded, decoded));
    EXPECT_EQ(decoded.has_slop, enabled);
    EXPECT_EQ(decoded.slop, 0);
  }

  RpcSearchPhase1Response p1_resp;
  p1_resp.ok = true;
  p1_resp.total_hits = 1234;
  p1_resp.sort_mode = 2;
  p1_resp.is_knn = true;
  p1_resp.score_alias = "dist";
  p1_resp.items = {
      {"doc:1", 0.125, 10.0, "10", true, 4.5},
      {"doc:2", 0.25, 20.0, "20", false},
  };
  std::string p1_resp_buf;
  EncodeSearchPhase1Response(p1_resp, p1_resp_buf);
  RpcSearchPhase1Response p1_resp_out;
  ASSERT_TRUE(DecodeSearchPhase1Response(p1_resp_buf, p1_resp_out));
  EXPECT_TRUE(p1_resp_out.ok);
  EXPECT_EQ(p1_resp_out.total_hits, 1234u);
  EXPECT_EQ(p1_resp_out.score_alias, "dist");
  ASSERT_EQ(p1_resp_out.items.size(), 2u);
  EXPECT_EQ(p1_resp_out.items[0].doc_id, "doc:1");
  EXPECT_TRUE(p1_resp_out.items[0].has_yield_dist);
  EXPECT_DOUBLE_EQ(p1_resp_out.items[0].yield_dist, 4.5);

  RpcFetchDocsRequest f_req;
  f_req.index_name = "idx_prod";
  f_req.doc_ids = {"doc:1", "doc:2"};
  f_req.nocontent = false;
  f_req.withpayloads = true;
  f_req.has_return = true;
  f_req.return_fields = {"title", "price"};
  f_req.return_aliases = {{"title", "t"}};
  f_req.has_highlight = true;
  f_req.highlight_fields = {"title"};
  f_req.highlight_open = "<em>";
  f_req.highlight_close = "</em>";
  f_req.has_summarize = true;
  f_req.summarize_fields = {"body"};
  f_req.summarize_frags = 2;
  f_req.summarize_len = 15;
  f_req.summarize_separator = " | ";
  f_req.query_terms = {"redis", "search"};

  std::string f_req_buf;
  EncodeFetchDocsRequest(f_req, f_req_buf);
  RpcFetchDocsRequest f_req_out;
  ASSERT_TRUE(DecodeFetchDocsRequest(f_req_buf, f_req_out));
  EXPECT_EQ(f_req_out.doc_ids, f_req.doc_ids);
  EXPECT_EQ(f_req_out.return_aliases, f_req.return_aliases);
  EXPECT_EQ(f_req_out.highlight_open, "<em>");
  EXPECT_EQ(f_req_out.summarize_separator, " | ");

  RpcFetchDocsResponse f_resp;
  f_resp.ok = true;
  f_resp.docs = {
      {"doc:1", true, true, std::string("p\0ay", 4), {{"t", "<em>redis</em>"}, {"price", "10"}}},
      {"doc:2", false, false, "", {}},
  };
  std::string f_resp_buf;
  EncodeFetchDocsResponse(f_resp, f_resp_buf);
  RpcFetchDocsResponse f_resp_out;
  ASSERT_TRUE(DecodeFetchDocsResponse(f_resp_buf, f_resp_out));
  EXPECT_TRUE(f_resp_out.ok);
  ASSERT_EQ(f_resp_out.docs.size(), 2u);
  EXPECT_TRUE(f_resp_out.docs[0].found);
  EXPECT_EQ(f_resp_out.docs[0].payload, std::string("p\0ay", 4));
  EXPECT_FALSE(f_resp_out.docs[1].found);

  // Truncation fuzzing on all 4 Search/Fetch codecs
  for (size_t cut = 0; cut < p1_req_buf.size(); cut++) {
    RpcSearchPhase1Request tmp;
    EXPECT_FALSE(DecodeSearchPhase1Request(std::string_view(p1_req_buf.data(), cut), tmp));
  }
  for (size_t cut = 0; cut < p1_resp_buf.size(); cut++) {
    RpcSearchPhase1Response tmp;
    EXPECT_FALSE(DecodeSearchPhase1Response(std::string_view(p1_resp_buf.data(), cut), tmp));
  }
  for (size_t cut = 0; cut < f_req_buf.size(); cut++) {
    RpcFetchDocsRequest tmp;
    EXPECT_FALSE(DecodeFetchDocsRequest(std::string_view(f_req_buf.data(), cut), tmp));
  }
  for (size_t cut = 0; cut < f_resp_buf.size(); cut++) {
    RpcFetchDocsResponse tmp;
    EXPECT_FALSE(DecodeFetchDocsResponse(std::string_view(f_resp_buf.data(), cut), tmp));
  }
}

TEST(ClusterCodecTest, Phase69PayloadsAndClusterHashSlotRoundTrip) {
  // Known Redis Cluster CRC16 slot test vectors
  EXPECT_EQ(ComputeClusterHashSlot("123456789"), 12739u);
  EXPECT_EQ(ComputeClusterHashSlot("foo"), 12182u);
  EXPECT_EQ(ComputeClusterHashSlot("user:{foo}:profile"), ComputeClusterHashSlot("foo"));
  EXPECT_EQ(ComputeClusterHashSlot("a{}b"), ComputeClusterHashSlot("a{}b"));

  // DFS Term Stats
  RpcDfsTermStatsRequest dfs_req;
  dfs_req.index_name = "idx_dfs";
  dfs_req.query_str = "@title:redis cluster";
  dfs_req.verbatim = true;
  dfs_req.nostopwords = false;
  dfs_req.dialect = 2;
  dfs_req.has_language = true;
  dfs_req.language = "english";
  dfs_req.infields = {"title", "body"};
  std::string dfs_req_buf;
  EncodeDfsTermStatsRequest(dfs_req, dfs_req_buf);
  RpcDfsTermStatsRequest dfs_req_out;
  ASSERT_TRUE(DecodeDfsTermStatsRequest(dfs_req_buf, dfs_req_out));
  EXPECT_EQ(dfs_req_out.index_name, dfs_req.index_name);
  EXPECT_EQ(dfs_req_out.query_str, dfs_req.query_str);
  EXPECT_EQ(dfs_req_out.infields, dfs_req.infields);

  RpcDfsTermStatsResponse dfs_resp;
  dfs_resp.ok = true;
  dfs_resp.fields = {{"body", 1000, 14500, {{"cluster", 25}, {"redis", 90}}}};
  std::string dfs_resp_buf;
  EncodeDfsTermStatsResponse(dfs_resp, dfs_resp_buf);
  RpcDfsTermStatsResponse dfs_resp_out;
  ASSERT_TRUE(DecodeDfsTermStatsResponse(dfs_resp_buf, dfs_resp_out));
  ASSERT_TRUE(dfs_resp_out.ok);
  ASSERT_EQ(dfs_resp_out.fields.size(), 1u);
  EXPECT_EQ(dfs_resp_out.fields[0].live_docs, 1000u);
  EXPECT_EQ(dfs_resp_out.fields[0].total_doc_len, 14500u);
  EXPECT_EQ(dfs_resp_out.fields[0].term_df.size(), 2u);

  // Hybrid Phase 1
  RpcHybridPhase1Request h_req;
  h_req.index_name = "idx_hyb";
  h_req.text_query = "distributed search";
  h_req.scorer = 0;
  h_req.text_limit = 50;
  h_req.vec_field = "emb";
  h_req.vec_param = "qvec";
  h_req.knn_k = 20;
  h_req.ef_runtime = 64;
  h_req.oversample = 4;
  h_req.vec_filter_query = "@cat:{tech}";
  h_req.params = {{"qvec", std::string("\x01\x02\x00\x03", 4)}};
  h_req.dialect = 2;
  h_req.remaining_timeout_ms = 3500;
  h_req.global_bm25_stats = dfs_resp.fields;
  std::string h_req_buf;
  EncodeHybridPhase1Request(h_req, h_req_buf);
  RpcHybridPhase1Request h_req_out;
  ASSERT_TRUE(DecodeHybridPhase1Request(h_req_buf, h_req_out));
  EXPECT_EQ(h_req_out.text_query, h_req.text_query);
  EXPECT_EQ(h_req_out.knn_k, 20u);
  EXPECT_EQ(h_req_out.global_bm25_stats.size(), 1u);

  RpcHybridPhase1Response h_resp;
  h_resp.ok = true;
  h_resp.text_hits = {{"doc:1", 4.5}, {"doc:2", 2.1}};
  h_resp.vec_hits = {{"doc:2", 0.12f}, {"doc:3", 0.34f}};
  std::string h_resp_buf;
  EncodeHybridPhase1Response(h_resp, h_resp_buf);
  RpcHybridPhase1Response h_resp_out;
  ASSERT_TRUE(DecodeHybridPhase1Response(h_resp_buf, h_resp_out));
  ASSERT_TRUE(h_resp_out.ok);
  EXPECT_EQ(h_resp_out.text_hits.size(), 2u);
  EXPECT_EQ(h_resp_out.vec_hits.size(), 2u);

  // InfoStats
  RpcInfoStatsRequest info_req{"idx_info"};
  std::string info_req_buf;
  EncodeInfoStatsRequest(info_req, info_req_buf);
  RpcInfoStatsRequest info_req_out;
  ASSERT_TRUE(DecodeInfoStatsRequest(info_req_buf, info_req_out));
  EXPECT_EQ(info_req_out.index_name, "idx_info");

  RpcInfoStatsResponse info_resp{true, "", 500, 1200, 65536, 131072, true, 250, 500, 0.50, 2, 10, 8};
  std::string info_resp_buf;
  EncodeInfoStatsResponse(info_resp, info_resp_buf);
  RpcInfoStatsResponse info_resp_out;
  ASSERT_TRUE(DecodeInfoStatsResponse(info_resp_buf, info_resp_out));
  EXPECT_EQ(info_resp_out.num_docs, 500u);
  EXPECT_TRUE(info_resp_out.bg_indexing);
  EXPECT_DOUBLE_EQ(info_resp_out.percent_indexed, 0.50);
  EXPECT_EQ(info_resp_out.failures.vector, 0u);
  info_resp.failures = {255, 3, 5};
  std::string extended;
  EncodeInfoStatsResponse(info_resp, extended);
  ASSERT_TRUE(DecodeInfoStatsResponse(extended, info_resp_out));
  EXPECT_EQ(info_resp_out.failures.vector, 255u);
  EXPECT_EQ(info_resp_out.failures.geo, 3u);
  EXPECT_EQ(info_resp_out.failures.shape, 5u);
  for (size_t n = 0; n < extended.size(); ++n) {
    EXPECT_FALSE(DecodeInfoStatsResponse(extended.substr(0, n), info_resp_out));
  }
  info_resp.failures = {1, 2, 3, 7};
  std::string extended_json;
  EncodeInfoStatsResponse(info_resp, extended_json);
  ASSERT_TRUE(DecodeInfoStatsResponse(extended_json, info_resp_out));
  EXPECT_EQ(info_resp_out.failures.json, 7u);

  // TagVals
  RpcTagValsRequest tv_req{"idx_tv", "tags"};
  std::string tv_req_buf;
  EncodeTagValsRequest(tv_req, tv_req_buf);
  RpcTagValsRequest tv_req_out;
  ASSERT_TRUE(DecodeTagValsRequest(tv_req_buf, tv_req_out));
  EXPECT_EQ(tv_req_out.field_name, "tags");

  RpcTagValsResponse tv_resp{true, "", {"alpha", "beta", "gamma"}};
  std::string tv_resp_buf;
  EncodeTagValsResponse(tv_resp, tv_resp_buf);
  RpcTagValsResponse tv_resp_out;
  ASSERT_TRUE(DecodeTagValsResponse(tv_resp_buf, tv_resp_out));
  EXPECT_EQ(tv_resp_out.tags, tv_resp.tags);

  // SpellCheck
  RpcSpellCheckRequest sp_req{"idx_sp", "redsi serch", 2, {"inc_d"}, {"exc_d"}};
  std::string sp_req_buf;
  EncodeSpellCheckRequest(sp_req, sp_req_buf);
  RpcSpellCheckRequest sp_req_out;
  ASSERT_TRUE(DecodeSpellCheckRequest(sp_req_buf, sp_req_out));
  EXPECT_EQ(sp_req_out.max_dist, 2);
  EXPECT_EQ(sp_req_out.include_dicts, sp_req.include_dicts);

  RpcSpellCheckResponse sp_resp;
  sp_resp.ok = true;
  sp_resp.known_terms = {"redis"};
  sp_resp.term_suggestions = {{"serch", {{"doc:1", 2.5}, {"search", 1.0}}}};
  std::string sp_resp_buf;
  EncodeSpellCheckResponse(sp_resp, sp_resp_buf);
  RpcSpellCheckResponse sp_resp_out;
  ASSERT_TRUE(DecodeSpellCheckResponse(sp_resp_buf, sp_resp_out));
  EXPECT_EQ(sp_resp_out.known_terms, sp_resp.known_terms);
  ASSERT_EQ(sp_resp_out.term_suggestions.size(), 1u);

  // Suggest
  RpcSuggestRequest sug_req{"FT.SUGGET", {"ac", "red", "FUZZY", "MAX", "5"}};
  std::string sug_req_buf;
  EncodeSuggestRequest(sug_req, sug_req_buf);
  RpcSuggestRequest sug_req_out;
  ASSERT_TRUE(DecodeSuggestRequest(sug_req_buf, sug_req_out));
  EXPECT_EQ(sug_req_out.cmd_name, "FT.SUGGET");
  EXPECT_EQ(sug_req_out.args, sug_req.args);

  RpcSuggestResponse sug_resp{true, "", 3, {{"redis", 10.5, "p1"}, {"redwood", 3.0, ""}}};
  std::string sug_resp_buf;
  EncodeSuggestResponse(sug_resp, sug_resp_buf);
  RpcSuggestResponse sug_resp_out;
  ASSERT_TRUE(DecodeSuggestResponse(sug_resp_buf, sug_resp_out));
  EXPECT_EQ(sug_resp_out.int_reply, 3);
  ASSERT_EQ(sug_resp_out.entries.size(), 2u);
  EXPECT_EQ(sug_resp_out.entries[0].payload, "p1");

  // Truncation fuzzing on all Phase 69 codecs
  auto FuzzTrunc = [](const std::string& buf, auto decode_fn) {
    for (size_t cut = 0; cut < buf.size(); cut++) {
      EXPECT_FALSE(decode_fn(std::string_view(buf.data(), cut)));
    }
  };
  FuzzTrunc(dfs_req_buf, [](std::string_view v) { RpcDfsTermStatsRequest o; return DecodeDfsTermStatsRequest(v, o); });
  FuzzTrunc(dfs_resp_buf, [](std::string_view v) { RpcDfsTermStatsResponse o; return DecodeDfsTermStatsResponse(v, o); });
  FuzzTrunc(h_req_buf, [](std::string_view v) { RpcHybridPhase1Request o; return DecodeHybridPhase1Request(v, o); });
  FuzzTrunc(h_resp_buf, [](std::string_view v) { RpcHybridPhase1Response o; return DecodeHybridPhase1Response(v, o); });
  FuzzTrunc(info_req_buf, [](std::string_view v) { RpcInfoStatsRequest o; return DecodeInfoStatsRequest(v, o); });
  FuzzTrunc(info_resp_buf, [](std::string_view v) { RpcInfoStatsResponse o; return DecodeInfoStatsResponse(v, o); });
  FuzzTrunc(tv_req_buf, [](std::string_view v) { RpcTagValsRequest o; return DecodeTagValsRequest(v, o); });
  FuzzTrunc(tv_resp_buf, [](std::string_view v) { RpcTagValsResponse o; return DecodeTagValsResponse(v, o); });
  FuzzTrunc(sp_req_buf, [](std::string_view v) { RpcSpellCheckRequest o; return DecodeSpellCheckRequest(v, o); });
  FuzzTrunc(sp_resp_buf, [](std::string_view v) { RpcSpellCheckResponse o; return DecodeSpellCheckResponse(v, o); });
  FuzzTrunc(sug_req_buf, [](std::string_view v) { RpcSuggestRequest o; return DecodeSuggestRequest(v, o); });
  FuzzTrunc(sug_resp_buf, [](std::string_view v) { RpcSuggestResponse o; return DecodeSuggestResponse(v, o); });
}

TEST(ClusterCodecTest, AggregateReplyFieldLimitsAndFailurePrefix) {
  for (bool grouped : {false, true}) {
    SCOPED_TRACE(grouped);
    RpcAggMapResponse in, out;
    in.ok = true;
    in.mode = grouped ? 1 : 0;
    in.slot_moved = true;
    in.raw_rows.resize(2);
    in.partial_groups.resize(2);
    in.raw_rows.front().doc_id = in.partial_groups.front().group_key = "first";
    auto& fields = grouped ? in.partial_groups.back().key_fields : in.raw_rows.back().fields;
    fields = {{"key", std::string("a\0b", 3)}, {"key", std::string(4097, 'v')}};
    auto size = [&] { return grouped ? out.partial_groups.size() : out.raw_rows.size(); };
    std::string wire;
    auto decode = [&] {
      EncodeAggMapResponse(in, wire);
      return DecodeAggMapResponse(wire, out);
    };

    ASSERT_TRUE(decode());
    ASSERT_EQ(size(), 2u);
    EXPECT_EQ(grouped ? out.partial_groups.back().key_fields : out.raw_rows.back().fields, fields);
    EXPECT_FALSE(DecodeAggMapResponse(wire + "x", out));
    EXPECT_TRUE(out.slot_moved);
    EXPECT_EQ(size(), 2u);
    EXPECT_FALSE(DecodeAggMapResponse(std::string_view(wire).substr(0, wire.size() - 1), out));
    EXPECT_FALSE(out.slot_moved);
    EXPECT_EQ(size(), 2u);

    // A cut inside a field must discard its entire row or group, even when reusing the output.
    const size_t value = wire.find(fields.back().second);
    ASSERT_NE(value, std::string::npos);
    EXPECT_FALSE(DecodeAggMapResponse(std::string_view(wire).substr(0, value + 1), out));
    ASSERT_EQ(size(), 1u);
    EXPECT_EQ(grouped ? out.partial_groups.front().group_key : out.raw_rows.front().doc_id, "first");
    fields.back().first.assign(4097, 'k');
    EXPECT_FALSE(decode());
    EXPECT_EQ(size(), 1u);
    fields.back().first.resize(4096);
    fields.resize(grouped ? 1024 : 65536);
    ASSERT_TRUE(decode());
    fields.emplace_back("extra", "");
    EXPECT_FALSE(decode());
    EXPECT_EQ(size(), 1u);
  }
}

TEST(ClusterCodecTest, AggregateReplyOptionalNumbersAndReducerLimits) {
  RpcAggMapResponse in, out;
  in.ok = true;
  in.raw_rows.resize(2);
  const double inf = std::numeric_limits<double>::infinity();
  auto decode = [&] {
    std::string wire;
    EncodeAggMapResponse(in, wire);
    return DecodeAggMapResponse(wire, out);
  };
  in.raw_rows.back().knn_dist = inf;
  ASSERT_TRUE(decode());
  in.raw_rows.back().has_knn_dist = true;
  EXPECT_FALSE(decode());
  EXPECT_EQ(out.raw_rows.size(), 1u);

  in.mode = 1;
  in.partial_groups.resize(2);
  auto& reducers = in.partial_groups.back().reducers;
  reducers.resize(1);
  auto& st = reducers.front();
  st.first_val = std::string("t\0v", 3);
  st.sum = st.min_val = st.max_val = st.first_sort_val = -inf;
  for (auto op : {ReduceFunc::kMin, ReduceFunc::kMax, ReduceFunc::kSum, ReduceFunc::kFirstValue}) {
    st.func = op;
    st.has_val = false;
    ASSERT_TRUE(decode());
    st.has_val = true;
    EXPECT_FALSE(decode());
    EXPECT_EQ(out.partial_groups.size(), 1u);
    EXPECT_TRUE(out.raw_rows.empty());
  }
  st.func = ReduceFunc::kStddev;
  st.count = std::numeric_limits<uint64_t>::max();
  st.m2 = -1.0;
  EXPECT_FALSE(decode());
  st.m2 = -0.0;
  reducers.resize(1024);
  ASSERT_TRUE(decode());
  ASSERT_EQ(out.partial_groups.size(), 2u);
  ASSERT_EQ(out.partial_groups.back().reducers.size(), 1024u);
  EXPECT_EQ(out.partial_groups.back().reducers.front().count, std::numeric_limits<uint64_t>::max());
  reducers.emplace_back();
  EXPECT_FALSE(decode());
  EXPECT_EQ(out.partial_groups.size(), 1u);
  reducers.resize(1);
  reducers.front().func = ReduceFunc::kCount;
  reducers.front().count = 0;
  std::string wire;
  EncodeAggMapResponse(in, wire);
  ASSERT_TRUE(DecodeAggMapResponse(wire, out));
  // The final five bytes are the reducer tag, zero count, empty migrating-row/slot counts, and slot-moved flag.
  ASSERT_GE(wire.size(), 5u);
  ASSERT_EQ(wire[wire.size() - 5], static_cast<char>(ReduceFunc::kCount));
  wire[wire.size() - 5] = '\xff';
  EXPECT_FALSE(DecodeAggMapResponse(wire, out));
  EXPECT_EQ(out.partial_groups.size(), 1u);
}

TEST(ClusterCodecTest, AggregateReplySketchWireBoundaries) {
  RpcAggMapResponse in, out;
  in.ok = true;
  in.mode = 1;
  in.partial_groups.resize(2);
  auto& st = in.partial_groups.back().reducers.emplace_back();
  auto check = [&](bool valid) {
    std::string wire;
    EncodeAggMapResponse(in, wire);
    EXPECT_EQ(DecodeAggMapResponse(wire, out), valid);
    EXPECT_EQ(out.partial_groups.size(), valid ? 2u : 1u);
    if (valid) {
      std::string round_trip;
      EncodeAggMapResponse(out, round_trip);
      EXPECT_EQ(round_trip, wire);
    }
  };
  st.func = ReduceFunc::kCountDistinctish;
  st.hll.sparse = {{0, 1}, {16383, 51}};
  check(true);
  st.hll.sparse.back().first = 16384;
  check(false);
  st.hll.is_dense = true;
  st.hll.dense.assign(HllSketch::kNumRegs - 1, 1);
  check(false);
  st.hll.dense.push_back(0);
  check(true);
  st.hll.dense.push_back(0);
  check(false);

  st.func = ReduceFunc::kQuantile;
  st.quantile.exact_vals.assign(QuantileSketch::kExactLimit, -1.0);
  check(true);
  st.quantile.exact_vals.back() = std::numeric_limits<double>::quiet_NaN();
  check(false);
  st.quantile.exact_vals.back() = 0.0;
  st.quantile.exact_vals.push_back(1.0);
  check(false);
  st.quantile.is_compressed = true;
  // The wire format accepts more centroids than the local compressor emits.
  st.quantile.centroids.assign(4096, {1.5, 0.0});
  check(true);
  st.quantile.centroids.back().second = -1.0;
  check(false);
  st.quantile.centroids.back().second = 1.0;
  st.quantile.centroids.emplace_back(2.5, 1.0);
  check(false);
}

TEST(ClusterCodecTest, Phase70AggMapAndCursorCodecsAndFuzz) {
  // Cluster cursor ID node tag encoding
  std::string n0 = "0123456789abcdef0123456789abcdef01234567";
  std::string n1 = "fedcba9876543210fedcba9876543210fedcba98";
  uint64_t c0 = MakeClusterCursorId(n0, 42);
  uint64_t c1 = MakeClusterCursorId(n1, 42);
  EXPECT_GT(c0, 0u);
  EXPECT_LT(c0, static_cast<uint64_t>(INT64_MAX));
  EXPECT_EQ(ExtractCursorNodeTag(c0), ComputeCursorNodeTag(n0));
  EXPECT_EQ(ExtractCursorNodeTag(c1), ComputeCursorNodeTag(n1));
  EXPECT_NE(ExtractCursorNodeTag(c0), ExtractCursorNodeTag(c1));

  // RpcAggMapRequest with pre-stages + GROUPBY + all reducer params
  RpcAggMapRequest areq;
  areq.verbatim = true;
  areq.index_name = "agg_idx";
  areq.query_str = "@cat:{tech}";
  areq.params = {{"qv", std::string("\x00\x01\x02\x03", 4)}};
  areq.dialect = 2;
  areq.remaining_timeout_ms = 4000;
  areq.mode = 1;
  {
    PipelineStage st;
    st.type = PipelineStageType::kApply;
    st.apply_expr = "@price * 1.1";
    st.apply_alias = "taxed";
    areq.map_stages.push_back(st);
  }
  areq.groupby_stage.type = PipelineStageType::kGroupby;
  areq.groupby_stage.groupby_fields = {"cat", "tier"};
  for (uint8_t f = 0; f <= static_cast<uint8_t>(ReduceFunc::kCountDistinctish); f++) {
    ReduceOp op;
    op.func = static_cast<ReduceFunc>(f);
    op.field = "price";
    op.alias = "r_" + std::to_string(f);
    op.quantile_pct = 0.95;
    op.first_value_by = "ts";
    op.first_value_desc = true;
    op.random_sample_count = 5;
    areq.groupby_stage.reducers.push_back(op);
  }
  areq.max_groups = 100000;

  std::string areq_buf;
  EncodeAggMapRequest(areq, areq_buf);
  RpcAggMapRequest areq_out;
  ASSERT_TRUE(DecodeAggMapRequest(areq_buf, areq_out));
  EXPECT_TRUE(areq_out.verbatim);
  EXPECT_EQ(areq_out.index_name, areq.index_name);
  EXPECT_EQ(areq_out.mode, 1u);
  EXPECT_EQ(areq_out.map_stages.size(), 1u);
  EXPECT_EQ(areq_out.groupby_stage.reducers.size(), 12u);

  // RpcAggMapResponse mode=1 with representative reducer states, including sparse HLL and compressed quantiles.
  RpcAggMapResponse aresp;
  aresp.ok = true;
  aresp.mode = 1;
  PartialGroup pg;
  pg.group_key = "tech\x01t1";
  pg.key_fields = {{"cat", "tech"}, {"tier", "t1"}};
  {
    PartialReducerState s;
    s.func = ReduceFunc::kCount;
    s.count = 42;
    pg.reducers.push_back(s);
  }
  {
    PartialReducerState s;
    s.func = ReduceFunc::kStddev;
    s.count = 100;
    s.mean = 50.5;
    s.m2 = 1234.56;
    pg.reducers.push_back(s);
  }
  {
    PartialReducerState s;
    s.func = ReduceFunc::kCountDistinctish;
    s.hll.is_dense = false;
    s.hll.sparse = {{10, 3}, {500, 7}, {16383, 1}};
    pg.reducers.push_back(s);
  }
  {
    PartialReducerState s;
    s.func = ReduceFunc::kQuantile;
    s.quantile.is_compressed = true;
    s.quantile.centroids = {{1.5, 10.0}, {50.0, 200.0}, {99.5, 5.0}};
    pg.reducers.push_back(s);
  }
  {
    PartialReducerState s;
    s.func = ReduceFunc::kFirstValue;
    s.has_val = true;
    s.first_val = "sku:99";
    s.first_sort_val = 999.0;
    pg.reducers.push_back(s);
  }
  aresp.partial_groups.push_back(std::move(pg));

  std::string aresp_buf;
  EncodeAggMapResponse(aresp, aresp_buf);
  RpcAggMapResponse aresp_out;
  ASSERT_TRUE(DecodeAggMapResponse(aresp_buf, aresp_out));
  ASSERT_TRUE(aresp_out.ok);
  ASSERT_EQ(aresp_out.partial_groups.size(), 1u);
  ASSERT_EQ(aresp_out.partial_groups[0].reducers.size(), 5u);
  EXPECT_EQ(aresp_out.partial_groups[0].reducers[0].count, 42u);
  EXPECT_DOUBLE_EQ(aresp_out.partial_groups[0].reducers[1].m2, 1234.56);
  EXPECT_EQ(aresp_out.partial_groups[0].reducers[2].hll.sparse.size(), 3u);
  EXPECT_EQ(aresp_out.partial_groups[0].reducers[3].quantile.centroids.size(), 3u);
  EXPECT_EQ(aresp_out.partial_groups[0].reducers[4].first_val, "sku:99");

  // RpcCursorRequest & RpcCursorResponse
  RpcCursorRequest creq{kRpcCursorOpRead, "agg_idx", c0, true, 25};
  std::string creq_buf;
  EncodeCursorRequest(creq, creq_buf);
  RpcCursorRequest creq_out;
  ASSERT_TRUE(DecodeCursorRequest(creq_buf, creq_out));
  EXPECT_EQ(creq_out.cursor_id, c0);
  EXPECT_TRUE(creq_out.has_count);
  EXPECT_EQ(creq_out.count, 25u);

  RpcCursorResponse cresp;
  cresp.ok = true;
  cresp.next_cursor_id = c0;
  cresp.rows = {{{"cat", "tech"}, {"cnt", "10"}}, {{"cat", "books"}, {"cnt", "5"}}};
  cresp.list_fields.insert("cat");
  std::string cresp_buf;
  EncodeCursorResponse(cresp, cresp_buf);
  RpcCursorResponse cresp_out;
  ASSERT_TRUE(DecodeCursorResponse(cresp_buf, cresp_out));
  EXPECT_TRUE(cresp_out.ok);
  EXPECT_EQ(cresp_out.list_fields, cresp.list_fields);
  EXPECT_EQ(cresp_out.next_cursor_id, c0);
  ASSERT_EQ(cresp_out.rows.size(), 2u);

  auto FuzzTrunc = [](const std::string& buf, auto decode_fn) {
    for (size_t cut = 0; cut < buf.size(); cut++) {
      EXPECT_FALSE(decode_fn(std::string_view(buf.data(), cut)));
    }
  };
  FuzzTrunc(areq_buf, [](std::string_view v) { RpcAggMapRequest o; return DecodeAggMapRequest(v, o); });
  FuzzTrunc(aresp_buf, [](std::string_view v) { RpcAggMapResponse o; return DecodeAggMapResponse(v, o); });
  FuzzTrunc(creq_buf, [](std::string_view v) { RpcCursorRequest o; return DecodeCursorRequest(v, o); });
  FuzzTrunc(cresp_buf, [](std::string_view v) { RpcCursorResponse o; return DecodeCursorResponse(v, o); });
}

TEST(ClusterCodecTest, HybridDistanceOutOfFloatRangeAndInvalidHllRhoRejected) {
  // 1. Craft RpcHybridPhase1Response with double distance > FLT_MAX (would be UB casting to float)
  auto MakeHybridRespWire = [](double bad_dist) {
    RpcHybridPhase1Response r;
    r.ok = true;
    r.vec_hits.push_back({"d1", 1.0f});
    std::string wire;
    EncodeHybridPhase1Response(r, wire);
    // Last 8 bytes are the double distance of vec_hits[0]
    uint64_t bits = 0;
    std::memcpy(&bits, &bad_dist, sizeof(bits));
    for (size_t i = 0; i < 8; i++) {
      wire[wire.size() - 8 + i] = static_cast<char>((bits >> (8 * i)) & 0xFF);
    }
    return wire;
  };
  {
    RpcHybridPhase1Response out;
    EXPECT_FALSE(DecodeHybridPhase1Response(MakeHybridRespWire(1e100), out));
    EXPECT_FALSE(DecodeHybridPhase1Response(MakeHybridRespWire(-1e100), out));
    EXPECT_FALSE(DecodeHybridPhase1Response(
        MakeHybridRespWire(std::numeric_limits<double>::infinity()), out));
    EXPECT_FALSE(DecodeHybridPhase1Response(
        MakeHybridRespWire(std::numeric_limits<double>::quiet_NaN()), out));
  }

  // 2. Reject HLL sparse entry with rho == 0 or rho > 51 (64 - 14 + 1)
  auto TestBadRho = [](uint8_t bad_rho) {
    RpcAggMapResponse resp;
    resp.ok = true;
    resp.mode = 1;
    PartialGroup pg;
    pg.group_key = "g1";
    pg.key_fields = {{"g", "g1"}};
    PartialReducerState st;
    st.func = ReduceFunc::kCountDistinctish;
    st.hll.is_dense = false;
    st.hll.sparse.push_back({100, bad_rho});
    pg.reducers.push_back(std::move(st));
    resp.partial_groups.push_back(std::move(pg));
    std::string wire;
    EncodeAggMapResponse(resp, wire);
    RpcAggMapResponse out;
    return DecodeAggMapResponse(wire, out);
  };
  EXPECT_FALSE(TestBadRho(0));
  EXPECT_FALSE(TestBadRho(52));
  EXPECT_TRUE(TestBadRho(1));
  EXPECT_TRUE(TestBadRho(51));

  // 3. RpcAggMapRequest raw_zero_limit round-trip
  RpcAggMapRequest req;
  req.index_name = "idx";
  req.query_str = "*";
  req.raw_zero_limit = true;
  req.raw_has_projection = true;
  req.raw_projected_fields = {"cat", "price", "sku"};
  req.force_raw_slots = {42, 16383};
  std::string wire;
  EncodeAggMapRequest(req, wire);
  RpcAggMapRequest out_req;
  ASSERT_TRUE(DecodeAggMapRequest(wire, out_req));
  EXPECT_TRUE(out_req.raw_zero_limit);
  EXPECT_TRUE(out_req.raw_has_projection);
  EXPECT_EQ(out_req.raw_projected_fields, req.raw_projected_fields);
  EXPECT_EQ(out_req.force_raw_slots, req.force_raw_slots);
  // Truncated projection/force_raw_slots payload must fail cleanly
  for (size_t cut = 1; cut < wire.size(); ++cut) {
    RpcAggMapRequest partial;
    EXPECT_FALSE(DecodeAggMapRequest(std::string_view(wire.data(), cut), partial));
  }

  // Mode 1 RpcAggMapResponse round-trip with migrating_raw_rows and raw_slots
  RpcAggMapResponse mresp;
  mresp.ok = true;
  mresp.mode = 1;
  RpcAggRawRow mrow;
  mrow.doc_id = "doc:mig:1";
  mrow.fields = {{"cat", "books"}, {"price", "10"}};
  mresp.migrating_raw_rows.push_back(mrow);
  mresp.raw_slots = {42};
  std::string mwire;
  EncodeAggMapResponse(mresp, mwire);
  RpcAggMapResponse mout;
  ASSERT_TRUE(DecodeAggMapResponse(mwire, mout));
  EXPECT_TRUE(mout.ok);
  EXPECT_EQ(mout.mode, 1);
  ASSERT_EQ(mout.migrating_raw_rows.size(), 1u);
  EXPECT_EQ(mout.migrating_raw_rows[0].doc_id, "doc:mig:1");
  EXPECT_EQ(mout.raw_slots, (std::vector<uint16_t>{42}));

  // ParseClusterNodesMyselfLegacySlotStates parses both importing (-<-) and migrating (->-) on `myself` line
  const std::string cluster_nodes =
      "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa 127.0.0.1:7000@17000 master - 0 1 1 connected 0-5460 "
      "[99-<-bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb]\n"
      "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb 127.0.0.1:7001@17001 myself,master - 0 2 2 connected 5461-10922 "
      "[42-<-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa] [100->-cccccccccccccccccccccccccccccccccccccccc] "
      "[16383-<-cccccccccccccccccccccccccccccccccccccccc] [16384-<-bad] [abc-<-bad]\n";
  MyselfLegacySlotStates states;
  ParseClusterNodesMyselfLegacySlotStates(cluster_nodes, states);
  EXPECT_TRUE(states.has_importing);
  EXPECT_TRUE(states.has_migrating);
  auto has_imp = [&](uint16_t s) { return (states.importing_bits[s >> 6] & (1ULL << (s & 63u))) != 0ULL; };
  auto has_mig = [&](uint16_t s) { return (states.migrating_bits[s >> 6] & (1ULL << (s & 63u))) != 0ULL; };
  EXPECT_TRUE(has_imp(42));
  EXPECT_TRUE(has_imp(16383));
  EXPECT_FALSE(has_imp(99));   // belongs to non-myself peer
  EXPECT_FALSE(has_imp(100));  // migrating (->-), not importing (-<-)
  EXPECT_TRUE(has_mig(100));
  EXPECT_FALSE(has_mig(42));

  std::array<uint64_t, 256> imp_bits{};
  EXPECT_TRUE(ParseClusterNodesMyselfImportingSlots(cluster_nodes, imp_bits));
  EXPECT_EQ(imp_bits, states.importing_bits);
  const std::string no_imp =
      "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb 127.0.0.1:7001@17001 myself,master - 0 2 2 connected 0-16383\n";
  EXPECT_FALSE(ParseClusterNodesMyselfImportingSlots(no_imp, imp_bits));
  EXPECT_EQ((imp_bits[42 >> 6] & (1ULL << (42 & 63u))), 0ULL);

  // 4. Thread-safe concurrent ComputeCrc32
  std::vector<std::thread> threads;
  std::atomic<int> mismatches{0};
  const std::string payload = "gemini-search-cluster-crc32-concurrent-test";
  uint32_t expected_crc = ComputeCrc32(reinterpret_cast<const uint8_t*>(payload.data()),
                                       payload.size());
  for (int t = 0; t < 16; t++) {
    threads.emplace_back([&]() {
      for (int i = 0; i < 1000; i++) {
        uint32_t c = ComputeCrc32(reinterpret_cast<const uint8_t*>(payload.data()),
                                  payload.size());
        if (c != expected_crc) mismatches.fetch_add(1);
      }
    });
  }
  for (auto& th : threads) th.join();
  EXPECT_EQ(mismatches.load(), 0);
}

TEST(ClusterCodecTest, SlotOwnershipAndSkipMembersRoundTrip) {
  // 1. RpcSearchPhase1Request assigned_slots + RpcSearchPhase1Response slot_moved
  RpcSearchPhase1Request sreq;
  sreq.index_name = "idx_asm";
  sreq.query_str = "@tag:{asm}";
  sreq.assigned_slots = {{0, 8191}, {13362, 13362}};
  std::string sreq_wire;
  EncodeSearchPhase1Request(sreq, sreq_wire);
  RpcSearchPhase1Request sreq_out;
  ASSERT_TRUE(DecodeSearchPhase1Request(sreq_wire, sreq_out));
  EXPECT_EQ(sreq_out.assigned_slots, sreq.assigned_slots);

  RpcSearchPhase1Response sresp;
  sresp.ok = false;
  sresp.slot_moved = true;
  std::string sresp_wire;
  EncodeSearchPhase1Response(sresp, sresp_wire);
  RpcSearchPhase1Response sresp_out;
  ASSERT_TRUE(DecodeSearchPhase1Response(sresp_wire, sresp_out));
  EXPECT_FALSE(sresp_out.ok);
  EXPECT_TRUE(sresp_out.slot_moved);

  // 2. RpcHybridPhase1Request assigned_slots + RpcHybridPhase1Response slot_moved
  RpcHybridPhase1Request hreq;
  hreq.index_name = "idx_hybrid";
  hreq.vec_field = "vec";
  hreq.vec_param = "qvec";
  hreq.knn_k = 10;
  hreq.assigned_slots = {{100, 200}};
  std::string hreq_wire;
  EncodeHybridPhase1Request(hreq, hreq_wire);
  RpcHybridPhase1Request hreq_out;
  ASSERT_TRUE(DecodeHybridPhase1Request(hreq_wire, hreq_out));
  EXPECT_EQ(hreq_out.assigned_slots, hreq.assigned_slots);

  RpcHybridPhase1Response hresp;
  hresp.ok = false;
  hresp.slot_moved = true;
  std::string hresp_wire;
  EncodeHybridPhase1Response(hresp, hresp_wire);
  RpcHybridPhase1Response hresp_out;
  ASSERT_TRUE(DecodeHybridPhase1Response(hresp_wire, hresp_out));
  EXPECT_FALSE(hresp_out.ok);
  EXPECT_TRUE(hresp_out.slot_moved);

  // 3. RpcAggMapRequest assigned_slots + RpcAggMapResponse slot_moved
  RpcAggMapRequest areq;
  areq.index_name = "idx_agg";
  areq.query_str = "*";
  areq.assigned_slots = {{8192, 16383}};
  std::string areq_wire;
  EncodeAggMapRequest(areq, areq_wire);
  RpcAggMapRequest areq_out;
  ASSERT_TRUE(DecodeAggMapRequest(areq_wire, areq_out));
  EXPECT_EQ(areq_out.assigned_slots, areq.assigned_slots);

  RpcAggMapResponse aresp;
  aresp.ok = false;
  aresp.slot_moved = true;
  std::string aresp_wire;
  EncodeAggMapResponse(aresp, aresp_wire);
  RpcAggMapResponse aresp_out;
  ASSERT_TRUE(DecodeAggMapResponse(aresp_wire, aresp_out));
  EXPECT_FALSE(aresp_out.ok);
  EXPECT_TRUE(aresp_out.slot_moved);

  // 4. RpcSlotSkipMembersRequest / Response round-trip (job_name, pagination, >4 KiB doc IDs)
  RpcSlotSkipMembersRequest mreq;
  mreq.job_name = "0123456789abcdef0123456789abcdef01234567";
  mreq.slot_ranges = {{13362, 13362}, {0, 10}};
  mreq.offset = 128;
  mreq.max_bytes = 4 * 1024 * 1024;
  std::string mreq_wire;
  EncodeSlotSkipMembersRequest(mreq, mreq_wire);
  RpcSlotSkipMembersRequest mreq_out;
  ASSERT_TRUE(DecodeSlotSkipMembersRequest(mreq_wire, mreq_out));
  EXPECT_EQ(mreq_out.job_name, mreq.job_name);
  EXPECT_EQ(mreq_out.slot_ranges, mreq.slot_ranges);
  EXPECT_EQ(mreq_out.offset, 128u);
  EXPECT_EQ(mreq_out.max_bytes, 4u * 1024u * 1024u);

  std::string long_doc_id = "{asm9}:skip_h:" + std::string(65536, 'k');
  RpcSlotSkipMembersResponse mresp;
  mresp.ok = true;
  mresp.has_more = true;
  mresp.next_offset = 256;
  mresp.upstreams = {
      {"fedcba9876543210fedcba9876543210fedcba98", "0123456789abcdef0123456789abcdef01234567",
       {{13362, 13362}}},
      {"1111111111111111111111111111111111111111", "2222222222222222222222222222222222222222",
       {{13363, 13363}, {10, 20}}},
  };
  mresp.index_members = {
      {"idx_skip_hash", 7u, {"{asm9}:skip_h:new", long_doc_id}},
      {"idx_skip_json", 9u, {"{asm9}:skip_j:new"}},
  };
  std::string mresp_wire;
  EncodeSlotSkipMembersResponse(mresp, mresp_wire);
  RpcSlotSkipMembersResponse mresp_out;
  ASSERT_TRUE(DecodeSlotSkipMembersResponse(mresp_wire, mresp_out));
  EXPECT_TRUE(mresp_out.ok);
  EXPECT_TRUE(mresp_out.has_more);
  EXPECT_EQ(mresp_out.next_offset, 256u);
  ASSERT_EQ(mresp_out.upstreams.size(), 2u);
  EXPECT_EQ(mresp_out.upstreams[0].job_name, mresp.upstreams[0].job_name);
  EXPECT_EQ(mresp_out.upstreams[0].source_node_id, mresp.upstreams[0].source_node_id);
  EXPECT_EQ(mresp_out.upstreams[0].slot_ranges, mresp.upstreams[0].slot_ranges);
  EXPECT_EQ(mresp_out.upstreams[1].job_name, mresp.upstreams[1].job_name);
  EXPECT_EQ(mresp_out.upstreams[1].source_node_id, mresp.upstreams[1].source_node_id);
  EXPECT_EQ(mresp_out.upstreams[1].slot_ranges, mresp.upstreams[1].slot_ranges);
  ASSERT_EQ(mresp_out.index_members.size(), 2u);
  EXPECT_EQ(mresp_out.index_members[0].index_name, "idx_skip_hash");
  EXPECT_EQ(mresp_out.index_members[0].instance_id, 7u);
  EXPECT_EQ(mresp_out.index_members[0].doc_ids, mresp.index_members[0].doc_ids);
  EXPECT_EQ(mresp_out.index_members[1].index_name, "idx_skip_json");
  EXPECT_EQ(mresp_out.index_members[1].instance_id, 9u);
  EXPECT_EQ(mresp_out.index_members[1].doc_ids, mresp.index_members[1].doc_ids);

  // 5. RpcSlotSkipMembersAck round-trip (including slot-scoped partial ACK & sender_node_id)
  RpcSlotSkipMembersAckRequest areq_ack{"0123456789abcdef0123456789abcdef01234567",
                                        {{13362, 13362}, {13363, 13363}},
                                        "fedcba9876543210fedcba9876543210fedcba98"};
  std::string ack_wire;
  EncodeSlotSkipMembersAckRequest(areq_ack, ack_wire);
  RpcSlotSkipMembersAckRequest ack_out;
  ASSERT_TRUE(DecodeSlotSkipMembersAckRequest(ack_wire, ack_out));
  EXPECT_EQ(ack_out.job_name, areq_ack.job_name);
  EXPECT_EQ(ack_out.slot_ranges, areq_ack.slot_ranges);
  EXPECT_EQ(ack_out.sender_node_id, areq_ack.sender_node_id);

  RpcSlotSkipMembersAckResponse aresp_ack{true};
  std::string ack_resp_wire;
  EncodeSlotSkipMembersAckResponse(aresp_ack, ack_resp_wire);
  RpcSlotSkipMembersAckResponse ack_resp_out;
  ASSERT_TRUE(DecodeSlotSkipMembersAckResponse(ack_resp_wire, ack_resp_out));
  EXPECT_TRUE(ack_resp_out.ok);

  // 6. >4 KiB doc_id round-trip across SearchPhase1, FetchDocs, HybridPhase1, and AggMap
  {
    RpcSearchPhase1Response r1;
    r1.ok = true;
    r1.total_hits = 1;
    r1.items.push_back({long_doc_id, 1.0, 0.0, "", false, 0.0});
    std::string w;
    EncodeSearchPhase1Response(r1, w);
    RpcSearchPhase1Response r1_out;
    ASSERT_TRUE(DecodeSearchPhase1Response(w, r1_out));
    ASSERT_EQ(r1_out.items.size(), 1u);
    EXPECT_EQ(r1_out.items[0].doc_id, long_doc_id);
  }
  {
    RpcFetchDocsRequest req_f;
    req_f.index_name = "idx";
    req_f.doc_ids = {long_doc_id};
    std::string w;
    EncodeFetchDocsRequest(req_f, w);
    RpcFetchDocsRequest f_out;
    ASSERT_TRUE(DecodeFetchDocsRequest(w, f_out));
    ASSERT_EQ(f_out.doc_ids.size(), 1u);
    EXPECT_EQ(f_out.doc_ids[0], long_doc_id);

    RpcFetchDocsResponse rf;
    rf.ok = true;
    rf.docs.push_back({long_doc_id, true, false, "", {{"title", "ok"}}});
    EncodeFetchDocsResponse(rf, w);
    RpcFetchDocsResponse rf_out;
    ASSERT_TRUE(DecodeFetchDocsResponse(w, rf_out));
    ASSERT_EQ(rf_out.docs.size(), 1u);
    EXPECT_EQ(rf_out.docs[0].doc_id, long_doc_id);
  }
  {
    RpcHybridPhase1Response hr;
    hr.ok = true;
    hr.text_hits.emplace_back(long_doc_id, 2.5);
    hr.vec_hits.emplace_back(long_doc_id, 0.1f);
    std::string w;
    EncodeHybridPhase1Response(hr, w);
    RpcHybridPhase1Response hr_out;
    ASSERT_TRUE(DecodeHybridPhase1Response(w, hr_out));
    ASSERT_EQ(hr_out.text_hits.size(), 1u);
    EXPECT_EQ(hr_out.text_hits[0].first, long_doc_id);
    ASSERT_EQ(hr_out.vec_hits.size(), 1u);
    EXPECT_EQ(hr_out.vec_hits[0].first, long_doc_id);
  }
  {
    RpcAggMapResponse ar;
    ar.ok = true;
    ar.mode = 0;
    ar.raw_rows.push_back({long_doc_id, false, 0.0, {{"k", "v"}}});
    std::string w;
    EncodeAggMapResponse(ar, w);
    RpcAggMapResponse ar_out;
    ASSERT_TRUE(DecodeAggMapResponse(w, ar_out));
    ASSERT_EQ(ar_out.raw_rows.size(), 1u);
    EXPECT_EQ(ar_out.raw_rows[0].doc_id, long_doc_id);
  }

  std::string frame_wire;
  ASSERT_TRUE(EncodeRpcFrame(RpcOpCode::kRpcSlotSkipMembers, kRpcFlagNone, 777, mreq_wire, frame_wire));
  RpcFrame frame_out;
  size_t consumed = 0;
  ASSERT_EQ(DecodeRpcFrame(reinterpret_cast<const uint8_t*>(frame_wire.data()), frame_wire.size(),
                           frame_out, consumed),
            FrameDecodeStatus::kOk);
  EXPECT_EQ(frame_out.header.opcode, RpcOpCode::kRpcSlotSkipMembers);
  EXPECT_EQ(frame_out.payload, mreq_wire);
}

TEST(ClusterCodecTest, IndexSpecV2PqRoundTripAndValidation) {
  SchemaIndexSnapshot snap;
  snap.spec.name = "pq_cluster_idx";
  snap.spec.prefixes = {"pq:"};
  snap.spec.source_type = IndexSourceType::kHash;
  FieldSpec f;
  f.name = "vec";
  f.type = FieldType::kVector;
  f.vector_params.algorithm = VectorAlgorithm::kHnsw;
  f.vector_params.dim = 768;
  f.vector_params.metric = DistanceMetric::kCosine;
  f.vector_params.m = 16;
  f.vector_params.ef_construction = 200;
  f.vector_params.quantization = VectorQuantization::kPq;
  f.vector_params.rerank = VectorRerankType::kSq8;
  f.vector_params.bq_oversample = 6;
  f.vector_params.pq_m = 96;
  f.vector_params.pq_nbits = 4;
  f.vector_params.pq_train_size = 2048;
  f.vector_params.pq_rotate = false;
  snap.spec.fields.push_back(f);

  std::string wire;
  EncodeSchemaIndexSnapshot(snap, wire);
  SchemaIndexSnapshot out;
  ASSERT_TRUE(DecodeSchemaIndexSnapshot(wire, out));
  ASSERT_EQ(out.spec.fields.size(), 1u);
  const auto& vp = out.spec.fields[0].vector_params;
  EXPECT_EQ(vp.quantization, VectorQuantization::kPq);
  EXPECT_EQ(vp.rerank, VectorRerankType::kSq8);
  EXPECT_EQ(vp.bq_oversample, 6u);
  EXPECT_EQ(vp.pq_m, 96u);
  EXPECT_EQ(vp.pq_nbits, 4u);
  EXPECT_EQ(vp.pq_train_size, 2048u);
  EXPECT_FALSE(vp.pq_rotate);

  // Invalid PQ nbits (e.g. 6) or non-dividing pq_m must be rejected on decode
  snap.spec.fields[0].vector_params.pq_nbits = 6;
  EncodeSchemaIndexSnapshot(snap, wire);
  EXPECT_FALSE(DecodeSchemaIndexSnapshot(wire, out));

  snap.spec.fields[0].vector_params.pq_nbits = 8;
  snap.spec.fields[0].vector_params.pq_m = 7;  // 768 % 7 != 0
  EncodeSchemaIndexSnapshot(snap, wire);
  EXPECT_FALSE(DecodeSchemaIndexSnapshot(wire, out));

  // Invalid rerank on NONE/SQ8 quantization must be rejected
  snap.spec.fields[0].vector_params.quantization = VectorQuantization::kSq8;
  snap.spec.fields[0].vector_params.rerank = VectorRerankType::kFp16;
  snap.spec.fields[0].vector_params.pq_m = 0;
  snap.spec.fields[0].vector_params.pq_nbits = 8;
  snap.spec.fields[0].vector_params.pq_train_size = 0;
  snap.spec.fields[0].vector_params.pq_rotate = true;
  EncodeSchemaIndexSnapshot(snap, wire);
  EXPECT_FALSE(DecodeSchemaIndexSnapshot(wire, out));

  // Non-default PQ fields on non-PQ quantization must be rejected
  snap.spec.fields[0].vector_params.rerank = VectorRerankType::kNone;
  snap.spec.fields[0].vector_params.pq_m = 16;
  EncodeSchemaIndexSnapshot(snap, wire);
  EXPECT_FALSE(DecodeSchemaIndexSnapshot(wire, out));
}
