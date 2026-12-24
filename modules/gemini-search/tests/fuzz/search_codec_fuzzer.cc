// Clang libFuzzer target for gemini-search Cluster RPC frame, Bus Hello, and payload decoders.
// Build: cmake -B build-fuzz -DCMAKE_CXX_COMPILER=clang++ -DENABLE_FUZZER=ON -DENABLE_ASAN=ON -DENABLE_UBSAN=ON
//        cmake --build build-fuzz --target search_codec_fuzzer

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "cluster_codec.h"

namespace {

template <typename T, bool (*DecodeFn)(std::string_view, T&)>
void FuzzDecodePayload(std::string_view payload) {
  T out;
  (void)DecodeFn(payload, out);
}

}  // namespace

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
    case 0:
      FuzzDecodePayload<RpcErrorPayload, DecodeErrorPayload>(payload);
      break;
    case 1:
      FuzzDecodePayload<RpcPingPayload, DecodePingPayload>(payload);
      break;
    case 2:
      FuzzDecodePayload<RpcPongPayload, DecodePongPayload>(payload);
      break;
    case 3:
      FuzzDecodePayload<RpcDdlRequest, DecodeDdlRequest>(payload);
      break;
    case 4:
      FuzzDecodePayload<RpcDdlResponse, DecodeDdlResponse>(payload);
      break;
    case 5:
      FuzzDecodePayload<SchemaIndexSnapshot, DecodeSchemaIndexSnapshot>(payload);
      break;
    case 6:
      FuzzDecodePayload<RpcSchemaSyncRequest, DecodeSchemaSyncRequest>(payload);
      break;
    case 7:
      FuzzDecodePayload<RpcSchemaSyncResponse, DecodeSchemaSyncResponse>(payload);
      break;
    case 8:
      FuzzDecodePayload<RpcSearchPhase1Request, DecodeSearchPhase1Request>(payload);
      break;
    case 9:
      FuzzDecodePayload<RpcSearchPhase1Response, DecodeSearchPhase1Response>(payload);
      break;
    case 10:
      FuzzDecodePayload<RpcFetchDocsRequest, DecodeFetchDocsRequest>(payload);
      break;
    case 11:
      FuzzDecodePayload<RpcFetchDocsResponse, DecodeFetchDocsResponse>(payload);
      break;
    case 12:
      FuzzDecodePayload<RpcDfsTermStatsRequest, DecodeDfsTermStatsRequest>(payload);
      break;
    case 13:
      FuzzDecodePayload<RpcDfsTermStatsResponse, DecodeDfsTermStatsResponse>(payload);
      break;
    case 14:
      FuzzDecodePayload<RpcHybridPhase1Request, DecodeHybridPhase1Request>(payload);
      break;
    case 15:
      FuzzDecodePayload<RpcHybridPhase1Response, DecodeHybridPhase1Response>(payload);
      break;
    case 16:
      FuzzDecodePayload<RpcInfoStatsRequest, DecodeInfoStatsRequest>(payload);
      break;
    case 17:
      FuzzDecodePayload<RpcInfoStatsResponse, DecodeInfoStatsResponse>(payload);
      break;
    case 18:
      FuzzDecodePayload<RpcTagValsRequest, DecodeTagValsRequest>(payload);
      break;
    case 19:
      FuzzDecodePayload<RpcTagValsResponse, DecodeTagValsResponse>(payload);
      break;
    case 20:
      FuzzDecodePayload<RpcSpellCheckRequest, DecodeSpellCheckRequest>(payload);
      break;
    case 21:
      FuzzDecodePayload<RpcSpellCheckResponse, DecodeSpellCheckResponse>(payload);
      break;
    case 22:
      FuzzDecodePayload<RpcSuggestRequest, DecodeSuggestRequest>(payload);
      break;
    case 23:
      FuzzDecodePayload<RpcSuggestResponse, DecodeSuggestResponse>(payload);
      break;
    case 24:
      FuzzDecodePayload<RpcAggMapRequest, DecodeAggMapRequest>(payload);
      break;
    case 25:
      FuzzDecodePayload<RpcAggMapResponse, DecodeAggMapResponse>(payload);
      break;
    case 26:
      FuzzDecodePayload<RpcCursorRequest, DecodeCursorRequest>(payload);
      break;
    case 27:
      FuzzDecodePayload<RpcCursorResponse, DecodeCursorResponse>(payload);
      break;
    case 28:
      FuzzDecodePayload<RpcSlotSkipMembersRequest, DecodeSlotSkipMembersRequest>(payload);
      break;
    case 29:
      FuzzDecodePayload<RpcSlotSkipMembersResponse, DecodeSlotSkipMembersResponse>(payload);
      break;
    case 30:
      FuzzDecodePayload<RpcSlotSkipMembersAckRequest, DecodeSlotSkipMembersAckRequest>(payload);
      break;
    case 31:
      FuzzDecodePayload<RpcSlotSkipMembersAckResponse, DecodeSlotSkipMembersAckResponse>(payload);
      break;
  }
  return 0;
}
