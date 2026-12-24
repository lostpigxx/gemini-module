// Clang libFuzzer target for gemini-search Cluster RPC frame, Bus Hello, and payload decoders.
// Build: cmake -B build-fuzz -DCMAKE_CXX_COMPILER=clang++ -DENABLE_FUZZER=ON -DENABLE_ASAN=ON -DENABLE_UBSAN=ON
//        cmake --build build-fuzz --target search_codec_fuzzer

#include <cstddef>
#include <cstdint>
#include <string>

#include "cluster_codec.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace gemini_search;

  if (size == 0) return 0;

  // Always exercise frame and Bus Hello decoders on the raw bytes.
  RpcFrame frame;
  size_t consumed = 0;
  (void)DecodeRpcFrame(data, size, frame, consumed);

  ClusterBusHello hello;
  (void)DecodeClusterBusHello(data, size, hello);

  if (size < 2) return 0;
  uint8_t selector = data[0];
  std::string payload(reinterpret_cast<const char*>(data + 1), size - 1);

  switch (selector % 32) {
    case 0: { RpcErrorPayload o; (void)DecodeErrorPayload(payload, o); break; }
    case 1: { RpcPingPayload o; (void)DecodePingPayload(payload, o); break; }
    case 2: { RpcPongPayload o; (void)DecodePongPayload(payload, o); break; }
    case 3: { RpcDdlRequest o; (void)DecodeDdlRequest(payload, o); break; }
    case 4: { RpcDdlResponse o; (void)DecodeDdlResponse(payload, o); break; }
    case 5: { SchemaIndexSnapshot o; (void)DecodeSchemaIndexSnapshot(payload, o); break; }
    case 6: { RpcSchemaSyncRequest o; (void)DecodeSchemaSyncRequest(payload, o); break; }
    case 7: { RpcSchemaSyncResponse o; (void)DecodeSchemaSyncResponse(payload, o); break; }
    case 8: { RpcSearchPhase1Request o; (void)DecodeSearchPhase1Request(payload, o); break; }
    case 9: { RpcSearchPhase1Response o; (void)DecodeSearchPhase1Response(payload, o); break; }
    case 10: { RpcFetchDocsRequest o; (void)DecodeFetchDocsRequest(payload, o); break; }
    case 11: { RpcFetchDocsResponse o; (void)DecodeFetchDocsResponse(payload, o); break; }
    case 12: { RpcDfsTermStatsRequest o; (void)DecodeDfsTermStatsRequest(payload, o); break; }
    case 13: { RpcDfsTermStatsResponse o; (void)DecodeDfsTermStatsResponse(payload, o); break; }
    case 14: { RpcHybridPhase1Request o; (void)DecodeHybridPhase1Request(payload, o); break; }
    case 15: { RpcHybridPhase1Response o; (void)DecodeHybridPhase1Response(payload, o); break; }
    case 16: { RpcInfoStatsRequest o; (void)DecodeInfoStatsRequest(payload, o); break; }
    case 17: { RpcInfoStatsResponse o; (void)DecodeInfoStatsResponse(payload, o); break; }
    case 18: { RpcTagValsRequest o; (void)DecodeTagValsRequest(payload, o); break; }
    case 19: { RpcTagValsResponse o; (void)DecodeTagValsResponse(payload, o); break; }
    case 20: { RpcSpellCheckRequest o; (void)DecodeSpellCheckRequest(payload, o); break; }
    case 21: { RpcSpellCheckResponse o; (void)DecodeSpellCheckResponse(payload, o); break; }
    case 22: { RpcSuggestRequest o; (void)DecodeSuggestRequest(payload, o); break; }
    case 23: { RpcSuggestResponse o; (void)DecodeSuggestResponse(payload, o); break; }
    case 24: { RpcAggMapRequest o; (void)DecodeAggMapRequest(payload, o); break; }
    case 25: { RpcAggMapResponse o; (void)DecodeAggMapResponse(payload, o); break; }
    case 26: { RpcCursorRequest o; (void)DecodeCursorRequest(payload, o); break; }
    case 27: { RpcCursorResponse o; (void)DecodeCursorResponse(payload, o); break; }
    case 28: { RpcSlotSkipMembersRequest o; (void)DecodeSlotSkipMembersRequest(payload, o); break; }
    case 29: { RpcSlotSkipMembersResponse o; (void)DecodeSlotSkipMembersResponse(payload, o); break; }
    case 30: { RpcSlotSkipMembersAckRequest o; (void)DecodeSlotSkipMembersAckRequest(payload, o); break; }
    case 31: { RpcSlotSkipMembersAckResponse o; (void)DecodeSlotSkipMembersAckResponse(payload, o); break; }
  }
  return 0;
}
