#include "cluster_coordinator.h"
#include "cluster_topology.h"
#include "search_internal.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <unordered_set>

namespace gemini_search {

namespace {

constexpr int64_t kFastDiscoveryTickMs = 200;
constexpr int64_t kSteadyDiscoveryTickMs = 1000;
constexpr int64_t kHelloBroadcastIntervalMs = 2000;

void ClusterDiscoveryTimerCallback(ValkeyModuleCtx* ctx, void* /*data*/) {
  auto& mgr = ClusterManager::Instance();
  if (!mgr.IsClusterMode()) return;
  mgr.OnClusterTick(ctx);
  mstime_t next_ms = mgr.HasUndiscoveredPeers() ? kFastDiscoveryTickMs : kSteadyDiscoveryTickMs;
  ValkeyModule_CreateTimer(ctx, next_ms, ClusterDiscoveryTimerCallback, nullptr);
}

struct ClusterPingResult {
  std::string node_id;
  std::string ip;
  int rpc_port = 0;
  RpcStatus status = RpcStatus::kOk;
  int64_t rtt_ms = 0;
  uint32_t remote_rpc_port = 0;
  uint64_t remote_schema_epoch = 0;
  std::string error_msg;
};

struct ClusterPingContext {
  ValkeyModuleBlockedClient* bc = nullptr;
  std::mutex mu;
  std::vector<ClusterPingResult> results;
  size_t pending = 0;
  bool cancelled = false;
  bool finished = false;
};

BlockedClientRegistry<ClusterPingContext> g_active_pings;

int ClusterPingReplyCallback(ValkeyModuleCtx* ctx, ValkeyModuleString** /*argv*/, int /*argc*/) {
  auto* holder = static_cast<std::shared_ptr<ClusterPingContext>*>(
      ValkeyModule_GetBlockedClientPrivateData(ctx));
  if (!holder || !(*holder)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR internal cluster ping state missing");
  }
  auto& ping_ctx = **holder;
  std::lock_guard<std::mutex> lk(ping_ctx.mu);

  // Sort deterministically by node_id
  std::sort(ping_ctx.results.begin(), ping_ctx.results.end(),
            [](const ClusterPingResult& a, const ClusterPingResult& b) {
              return a.node_id < b.node_id;
            });

  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(ping_ctx.results.size()));
  for (const auto& r : ping_ctx.results) {
    ValkeyModule_ReplyWithArray(ctx, 12);
    ValkeyModule_ReplyWithSimpleString(ctx, "node_id");
    ValkeyModule_ReplyWithStringBuffer(ctx, r.node_id.data(), r.node_id.size());
    ValkeyModule_ReplyWithSimpleString(ctx, "status");
    ValkeyModule_ReplyWithSimpleString(ctx, RpcStatusToString(r.status));
    ValkeyModule_ReplyWithSimpleString(ctx, "rtt_ms");
    ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(r.rtt_ms));
    ValkeyModule_ReplyWithSimpleString(ctx, "rpc_port");
    ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(r.remote_rpc_port));
    ValkeyModule_ReplyWithSimpleString(ctx, "schema_epoch");
    ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(r.remote_schema_epoch));
    ValkeyModule_ReplyWithSimpleString(ctx, "error");
    ValkeyModule_ReplyWithStringBuffer(ctx, r.error_msg.data(), r.error_msg.size());
  }
  return VALKEYMODULE_OK;
}

int ClusterPingTimeoutCallback(ValkeyModuleCtx* ctx, ValkeyModuleString** /*argv*/, int /*argc*/) {
  return ValkeyModule_ReplyWithError(ctx, "ERR cluster ping timed out");
}

void ClusterPingFreePrivData(ValkeyModuleCtx* /*ctx*/, void* privdata) {
  auto* holder = static_cast<std::shared_ptr<ClusterPingContext>*>(privdata);
  delete holder;
}

void ClusterPingDisconnectCallback(ValkeyModuleCtx* /*ctx*/, ValkeyModuleBlockedClient* bc) {
  g_active_pings.OnDisconnect(bc);
}

}  // namespace

DetachedCtxGuard::DetachedCtxGuard(ClusterManager& mgr) {
  while (!mgr.IsShuttingDown()) {
    {
      std::lock_guard<std::mutex> lk(mgr.DetachedCtxMutex());
      if (mgr.IsShuttingDown()) return;
      ValkeyModuleCtx* tctx = mgr.DetachedCtx();
      if (!tctx) return;
      if (ValkeyModule_ThreadSafeContextTryLock(tctx) == VALKEYMODULE_OK) {
        ctx_ = tctx;
        return;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
}

DetachedCtxGuard::~DetachedCtxGuard() {
  if (ctx_) {
    ValkeyModule_ThreadSafeContextUnlock(ctx_);
  }
}

ClusterManager& ClusterManager::Instance() {
  static ClusterManager instance;
  return instance;
}

void ClusterManager::ParseModuleArgs(ValkeyModuleString** argv, int argc) {
  if (!argv || argc <= 0) return;
  for (int i = 0; i < argc; i++) {
    auto arg = ArgView(argv[i]);
    if (MatchArg(arg, "CLUSTER_RPC_PORT") && i + 1 < argc) {
      i++;
      std::string val(ArgView(argv[i]));
      char* ep = nullptr;
      long p = std::strtol(val.c_str(), &ep, 10);
      if (*ep == '\0' && p > 0 && p <= 65535) {
        explicit_rpc_port_ = static_cast<int>(p);
      }
    } else if (MatchArg(arg, "CLUSTER_RPC_BIND") && i + 1 < argc) {
      i++;
      explicit_bind_ip_ = std::string(ArgView(argv[i]));
    } else if (MatchArg(arg, "CLUSTER_RPC_PORT_OFFSET") && i + 1 < argc) {
      i++;
      std::string val(ArgView(argv[i]));
      char* ep = nullptr;
      long off = std::strtol(val.c_str(), &ep, 10);
      if (*ep == '\0' && off >= 0 && off <= 50000) {
        std::unique_lock<std::shared_mutex> clk(GetConfigMutex());
        GetConfig()["CLUSTER_RPC_PORT_OFFSET"] = val;
        SyncCachedConfigLocked();
      }
    } else if (MatchArg(arg, "CLUSTER_ENABLED") && i + 1 < argc) {
      i++;
      std::string val(ArgView(argv[i]));
      if (val == "0" || MatchArg(val, "FALSE") || MatchArg(val, "NO")) {
        {
          std::unique_lock<std::shared_mutex> clk(GetConfigMutex());
          GetConfig()["CLUSTER_ENABLED"] = "0";
          SyncCachedConfigLocked();
        }
        cluster_enabled_.store(false, std::memory_order_release);
      } else if (val == "1" || MatchArg(val, "TRUE") || MatchArg(val, "YES")) {
        {
          std::unique_lock<std::shared_mutex> clk(GetConfigMutex());
          GetConfig()["CLUSTER_ENABLED"] = "1";
          SyncCachedConfigLocked();
        }
        cluster_enabled_.store(true, std::memory_order_release);
      }
    } else if (MatchArg(arg, "CLUSTER_AUTH_TOKEN") && i + 1 < argc) {
      i++;
      SetAuthToken(std::string(ArgView(argv[i])));
    } else if (MatchArg(arg, "CLUSTER_TLS_ENABLED") && i + 1 < argc) {
      i++;
      auto val = ArgView(argv[i]);
      tls_config_.enabled = (val == "1" || MatchArg(val, "TRUE") || MatchArg(val, "YES"));
    } else if (MatchArg(arg, "CLUSTER_TLS_CERT_FILE") && i + 1 < argc) {
      i++;
      tls_config_.cert_file = std::string(ArgView(argv[i]));
    } else if (MatchArg(arg, "CLUSTER_TLS_KEY_FILE") && i + 1 < argc) {
      i++;
      tls_config_.key_file = std::string(ArgView(argv[i]));
    } else if (MatchArg(arg, "CLUSTER_TLS_CA_FILE") && i + 1 < argc) {
      i++;
      tls_config_.ca_file = std::string(ArgView(argv[i]));
    } else if (MatchArg(arg, "CLUSTER_TLS_AUTH_CLIENTS") && i + 1 < argc) {
      i++;
      auto val = ArgView(argv[i]);
      tls_config_.auth_clients = (val == "1" || MatchArg(val, "TRUE") || MatchArg(val, "YES"));
    }
  }
}

void ClusterManager::SetAuthToken(std::string token) {
  {
    std::lock_guard<std::mutex> lk(auth_cfg_mu_);
    auth_token_ = token;
  }
  if (initialized_.load(std::memory_order_acquire) && cluster_mode_.load(std::memory_order_acquire)) {
    rpc_server_.SetAuthToken(token);
    rpc_client_.SetAuthToken(token);
  }
}

bool ClusterManager::IsAuthEnabled() const {
  std::lock_guard<std::mutex> lk(auth_cfg_mu_);
  return !auth_token_.empty();
}

std::string ClusterManager::GetAuthToken() const {
  std::lock_guard<std::mutex> lk(auth_cfg_mu_);
  return auth_token_;
}

std::string ClusterManager::DetectConfigBindIp(ValkeyModuleCtx* ctx) {
  // Query Redis CONFIG GET bind to stay consistent with Redis network binding
  ValkeyModuleCallReply* rep = ValkeyModule_Call(ctx, "CONFIG", "cc", "GET", "bind");
  if (rep) {
    if (ValkeyModule_CallReplyType(rep) == VALKEYMODULE_REPLY_ARRAY &&
        ValkeyModule_CallReplyLength(rep) >= 2) {
      ValkeyModuleCallReply* val_rep = ValkeyModule_CallReplyArrayElement(rep, 1);
      if (val_rep && ValkeyModule_CallReplyType(val_rep) == VALKEYMODULE_REPLY_STRING) {
        size_t len = 0;
        const char* s = ValkeyModule_CallReplyStringPtr(val_rep, &len);
        std::string bind_cfg(s, len);
        // Extract first non-wildcard address only if single bind address (e.g., "127.0.0.1")
        size_t first_non_sp = bind_cfg.find_first_not_of(" \t");
        if (first_non_sp != std::string::npos) {
          size_t next_sp = bind_cfg.find_first_of(" \t", first_non_sp);
          std::string first_addr = bind_cfg.substr(
              first_non_sp, next_sp == std::string::npos ? std::string::npos : next_sp - first_non_sp);
          bool has_more = (next_sp != std::string::npos &&
                           bind_cfg.find_first_not_of(" \t", next_sp) != std::string::npos);
          // Strip Redis 7 optional leading '-' prefix on bind addresses
          if (!first_addr.empty() && first_addr[0] == '-') first_addr.erase(0, 1);
          if (!has_more && first_addr != "*" && first_addr != "-*" && first_addr != "0.0.0.0" &&
              first_addr != "::") {
            ValkeyModule_FreeCallReply(rep);
            return first_addr;
          }
        }
      }
    }
    ValkeyModule_FreeCallReply(rep);
  }
  return "0.0.0.0";
}

std::string ClusterManager::DetectBindIp(ValkeyModuleCtx* ctx, const std::string& node_ip) {
  if (!explicit_bind_ip_.empty()) return explicit_bind_ip_;
  if (!node_ip.empty() && node_ip != "0.0.0.0" && node_ip != "::") {
    return node_ip;
  }
  return DetectConfigBindIp(ctx);
}

int ClusterManager::Init(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (initialized_.exchange(true, std::memory_order_acq_rel)) {
    return VALKEYMODULE_OK;
  }

  ParseModuleArgs(argv, argc);
  cluster_enabled_.store(GetClusterEnabledConfig(), std::memory_order_release);

  int ctx_flags = ValkeyModule_GetContextFlags(ctx);
  if ((ctx_flags & VALKEYMODULE_CTX_FLAGS_CLUSTER) == 0) {
    // Standalone mode: zero overhead — no listening socket, no threads, no bus registration
    cluster_mode_.store(false, std::memory_order_release);
    auto empty_topo = std::make_shared<ClusterTopology>();
    std::lock_guard<std::mutex> lk(topo_mu_);
    topology_ = std::move(empty_topo);
    return VALKEYMODULE_OK;
  }

  cluster_mode_.store(true, std::memory_order_release);
  shutting_down_.store(false, std::memory_order_release);
  SetClusterRdbMode(true);

  if (ValkeyModule_GetDetachedThreadSafeContext) {
    detached_ctx_ = ValkeyModule_GetDetachedThreadSafeContext(ctx);
  }

  const char* my_id = ValkeyModule_GetMyClusterID ? ValkeyModule_GetMyClusterID() : nullptr;
  if (my_id) {
    my_node_id_.assign(my_id, VALKEYMODULE_NODE_ID_LEN);
  }

  char ip_buf[64] = {};
  int redis_port = 0;
  int node_flags = 0;
  if (ValkeyModule_GetClusterNodeInfo && !my_node_id_.empty()) {
    ValkeyModule_GetClusterNodeInfo(ctx, my_node_id_.c_str(), ip_buf, nullptr, &redis_port,
                                   &node_flags);
  }
  my_redis_port_ = redis_port;

  std::string bind_ip = DetectBindIp(ctx, std::string(ip_buf));
  int target_rpc_port = explicit_rpc_port_;
  if (target_rpc_port <= 0) {
    int offset = GetClusterRpcPortOffset();
    if (redis_port > 0 && redis_port + offset <= 65535) {
      target_rpc_port = redis_port + offset;
    } else {
      target_rpc_port = 0;  // Ephemeral fallback
    }
  }

  rpc_server_.SetRequestHandler(
      [this](const RpcFrame& req, const std::string& peer_ip,
             ClusterRpcServer::ResponseSender send_resp) {
        DispatchRpcRequest(req, peer_ip, std::move(send_resp));
      });

  // An empty topology grants no access, including during startup.
  rpc_server_.SetPeerValidator([this](const std::string& peer_ip) -> bool {
    std::lock_guard<std::mutex> lk(allowed_ips_mu_);
    std::string norm = peer_ip;
    if (norm.size() > 7 && norm.compare(0, 7, "::ffff:") == 0) {
      norm.erase(0, 7);
    }
    return allowed_peer_ips_.count(norm) > 0 || allowed_peer_ips_.count(peer_ip) > 0;
  });

  std::string tok = GetAuthToken();
  if (!tok.empty()) {
    rpc_server_.SetAuthToken(tok);
    rpc_client_.SetAuthToken(tok);
    ValkeyModule_Log(ctx, "notice", "GeminiSearch cluster: RPC auth token enabled (with replay protection)");
  }
  const bool authenticated = !tok.empty() || (tls_config_.enabled && tls_config_.auth_clients);
  if (!authenticated) {
    // One-way TLS authenticates only the server. Redis ACLs do not cover RPC.
    bind_ip = (bind_ip.find(':') != std::string::npos) ? "::1" : "127.0.0.1";
    ValkeyModule_Log(ctx, "warning",
                    "GeminiSearch cluster: limiting RPC to loopback until a token or mTLS is configured at startup");
  }

  if (tls_config_.enabled) {
    std::string tls_err;
    if (!rpc_server_.SetTlsConfig(tls_config_, &tls_err)) {
      ValkeyModule_Log(ctx, "warning", "GeminiSearch cluster: failed to configure RPC server TLS: %s",
                      tls_err.c_str());
      return VALKEYMODULE_ERR;
    }
    if (!rpc_client_.SetTlsConfig(tls_config_, &tls_err)) {
      ValkeyModule_Log(ctx, "warning", "GeminiSearch cluster: failed to configure RPC client TLS: %s",
                      tls_err.c_str());
      return VALKEYMODULE_ERR;
    }
    ValkeyModule_Log(ctx, "notice", "GeminiSearch cluster: RPC TLS enabled (mTLS=%s)",
                    tls_config_.auth_clients ? "yes" : "no");
  }

  bool started = rpc_server_.Start(bind_ip, target_rpc_port, /*allow_ephemeral_fallback=*/true);
  if (!started && authenticated && explicit_bind_ip_.empty()) {
    std::string cfg_bind = DetectConfigBindIp(ctx);
    if (cfg_bind != bind_ip && cfg_bind != "0.0.0.0") {
      started = rpc_server_.Start(cfg_bind, target_rpc_port, /*allow_ephemeral_fallback=*/true);
      if (started) bind_ip = cfg_bind;
    }
  }
  if (!started) {
    ValkeyModule_Log(ctx, "warning",
                    "GeminiSearch cluster: failed to start RPC server on %s:%d",
                    bind_ip.c_str(), target_rpc_port);
  } else {
    my_rpc_port_.store(rpc_server_.BoundPort(), std::memory_order_release);
    ValkeyModule_Log(ctx, "notice",
                    "GeminiSearch cluster: RPC server listening on %s:%d (node=%.8s)",
                    rpc_server_.BoundAddress().c_str(), my_rpc_port_.load(), my_node_id_.c_str());
  }

  if (!rpc_client_.Start()) {
    ValkeyModule_Log(ctx, "warning", "GeminiSearch cluster: failed to start RPC client");
  }

  if (ValkeyModule_RegisterClusterMessageReceiver) {
    ValkeyModule_RegisterClusterMessageReceiver(ctx, kClusterMsgHello, OnClusterBusHelloCallback);
  }

  ValkeyModule_SubscribeToServerEvent(ctx, ValkeyModuleEvent_Shutdown, OnClusterShutdownEvent);

  RegisterClusterCoordinatorHandlers();
  RefreshTopology(ctx);
  BroadcastHello(ctx, /*request_reply=*/true);

  ValkeyModule_CreateTimer(ctx, kFastDiscoveryTickMs, ClusterDiscoveryTimerCallback, nullptr);
  return VALKEYMODULE_OK;
}

void ClusterManager::Shutdown() {
  if (!initialized_.exchange(false, std::memory_order_acq_rel)) return;
  shutting_down_.store(true, std::memory_order_release);
  rpc_client_.Stop();
  rpc_server_.Stop();
  // Drain in-flight SearchExecutor workers cleanly before freeing detached_ctx_.
  // Safe from AB-BA deadlock because all worker GIL acquisitions use DetachedCtxGuard
  // (ValkeyModule_ThreadSafeContextTryLock + IsShuttingDown() check).
  GetSearchExecutor().Shutdown();
  my_rpc_port_.store(0, std::memory_order_release);
  {
    std::lock_guard<std::mutex> lk(detached_ctx_mu_);
    if (detached_ctx_ && ValkeyModule_FreeThreadSafeContext) {
      ValkeyModule_FreeThreadSafeContext(detached_ctx_);
      detached_ctx_ = nullptr;
    }
  }
}

void ClusterManager::RegisterRpcHandler(RpcOpCode opcode, ClusterRpcServer::RequestHandler handler) {
  std::lock_guard<std::mutex> lk(handlers_mu_);
  rpc_handlers_[static_cast<uint16_t>(opcode)] = std::move(handler);
}

void ClusterManager::DispatchRpcRequest(const RpcFrame& req, const std::string& peer_ip,
                                        ClusterRpcServer::ResponseSender send_resp) {
  if (req.header.opcode == RpcOpCode::kRpcPing) {
    HandlePingRequest(req, std::move(send_resp));
    return;
  }

  ClusterRpcServer::RequestHandler handler;
  {
    std::lock_guard<std::mutex> lk(handlers_mu_);
    auto it = rpc_handlers_.find(static_cast<uint16_t>(req.header.opcode));
    if (it != rpc_handlers_.end()) handler = it->second;
  }

  if (handler) {
    handler(req, peer_ip, std::move(send_resp));
    return;
  }

  RpcErrorPayload err{404, "unsupported RPC opcode"};
  std::string err_bytes;
  EncodeErrorPayload(err, err_bytes);
  send_resp(req.header.opcode, kRpcFlagError, std::move(err_bytes));
}

void ClusterManager::HandlePingRequest(const RpcFrame& req,
                                       ClusterRpcServer::ResponseSender send_resp) {
  RpcPingPayload ping;
  if (!DecodePingPayload(req.payload, ping)) {
    RpcErrorPayload err{400, "malformed PING payload"};
    std::string err_bytes;
    EncodeErrorPayload(err, err_bytes);
    send_resp(RpcOpCode::kRpcPong, kRpcFlagError, std::move(err_bytes));
    return;
  }

  RpcPongPayload pong;
  pong.responder_node_id = my_node_id_;
  pong.echo_timestamp_ms = ping.timestamp_ms;
  pong.responder_time_ms = static_cast<uint64_t>(ClusterNowMs());
  pong.schema_epoch = schema_epoch_.load(std::memory_order_acquire);
  pong.rpc_port = static_cast<uint32_t>(my_rpc_port_.load(std::memory_order_acquire));

  std::string out;
  EncodePongPayload(pong, out);
  send_resp(RpcOpCode::kRpcPong, kRpcFlagNone, std::move(out));
}

void ClusterManager::SendHelloTo(ValkeyModuleCtx* ctx, const char* target_id, bool request_reply) {
  if (!ValkeyModule_SendClusterMessage) return;
  int rpc_port = my_rpc_port_.load(std::memory_order_acquire);
  if (rpc_port <= 0) return;

  ClusterBusHello hello;
  hello.version = kClusterBusHelloVersion;
  hello.rpc_port = static_cast<uint32_t>(rpc_port);
  hello.schema_epoch = schema_epoch_.load(std::memory_order_acquire);
  hello.protocol_ver = kRpcProtocolVersion;
  hello.flags = request_reply ? kHelloFlagRequestReply : kHelloFlagNone;

  std::string encoded;
  EncodeClusterBusHello(hello, encoded);
  ValkeyModule_SendClusterMessage(ctx, target_id, kClusterMsgHello, encoded.data(),
                                 static_cast<uint32_t>(encoded.size()));
}

void ClusterManager::BroadcastHello(ValkeyModuleCtx* ctx, bool request_reply) {
  if (!IsClusterMode()) return;
  // target_id == nullptr broadcasts to all connected cluster peers
  SendHelloTo(ctx, nullptr, request_reply);
  last_broadcast_ms_ = ClusterNowMs();
}

void ClusterManager::OnBusHello(ValkeyModuleCtx* ctx, const char* sender_id,
                                const unsigned char* payload, uint32_t len) {
  if (!sender_id || !payload) return;
  ClusterBusHello hello;
  if (!DecodeClusterBusHello(payload, len, hello)) return;
  if (hello.rpc_port == 0 || hello.rpc_port > 65535) return;

  std::string sid(sender_id, VALKEYMODULE_NODE_ID_LEN);
  if (sid == my_node_id_) return;

  bool newly_discovered = false;
  bool epoch_changed = false;
  {
    std::lock_guard<std::mutex> lk(topo_mu_);
    auto it = peer_hellos_.find(sid);
    if (it == peer_hellos_.end() || it->second.rpc_port != static_cast<int>(hello.rpc_port)) {
      newly_discovered = true;
    }
    if (it == peer_hellos_.end() || it->second.schema_epoch != hello.schema_epoch) {
      epoch_changed = true;
    }
    PeerHelloInfo info;
    info.rpc_port = static_cast<int>(hello.rpc_port);
    info.schema_epoch = hello.schema_epoch;
    info.protocol_ver = hello.protocol_ver;
    info.last_hello_ms = ClusterNowMs();
    peer_hellos_[sid] = info;
  }

  // Reply directly if sender requested a reply or we hadn't discovered them yet
  if ((hello.flags & kHelloFlagRequestReply) != 0 || newly_discovered) {
    SendHelloTo(ctx, sid.c_str(), /*request_reply=*/false);
  }

  if (newly_discovered || epoch_changed) {
    RefreshTopology(ctx);
    if (hello.schema_epoch > schema_epoch_.load(std::memory_order_acquire)) {
      TriggerSchemaSyncIfNeeded(ctx);
    }
  }
}

void ClusterTopology::BuildMasterSlotRanges() {
  master_slot_ranges.assign(masters.size(), {});
  int16_t cur_m = -1;
  int range_start = -1;
  for (int s = 0; s < 16384; ++s) {
    int16_t m = slot_to_master[static_cast<size_t>(s)];
    if (m != cur_m) {
      if (cur_m >= 0 && range_start >= 0) {
        master_slot_ranges[static_cast<size_t>(cur_m)].emplace_back(static_cast<uint16_t>(range_start),
                                                                    static_cast<uint16_t>(s - 1));
      }
      cur_m = m;
      range_start = (m >= 0) ? s : -1;
    }
  }
  if (cur_m >= 0 && range_start >= 0) {
    master_slot_ranges[static_cast<size_t>(cur_m)].emplace_back(static_cast<uint16_t>(range_start),
                                                                static_cast<uint16_t>(16383));
  }
}

void ClusterManager::PublishLocalSlots(ValkeyModuleCtx* ctx, const ClusterTopology& topo) {
  int16_t my_master_idx = -1;
  for (size_t mi = 0; mi < topo.masters.size(); ++mi) {
    if (topo.masters[mi].is_myself) {
      my_master_idx = static_cast<int16_t>(mi);
      break;
    }
  }
  uint64_t bits[256] = {};
  if (my_master_idx >= 0) {
    for (const auto& [lo, hi] : topo.master_slot_ranges[static_cast<size_t>(my_master_idx)]) {
      for (int s = lo; s <= hi; ++s) {
        if (!IsAsmSlotImportingByIndex(s)) {
          bits[s >> 6] |= (1ULL << (s & 63));
        }
      }
    }
  }
  for (size_t w = 0; w < 256; ++w) {
    local_owned_slots_bits_[w].store(bits[w], std::memory_order_release);
  }
  local_owned_slots_ready_.store(true, std::memory_order_release);
  RefreshLocalLegacyImportingSlots(ctx, /*refresh_topology_on_clear=*/false);
}

void ClusterManager::RefreshTopology(ValkeyModuleCtx* ctx) {
  if (!IsClusterMode() || !ValkeyModule_GetClusterNodesList || !ValkeyModule_GetClusterNodeInfo) {
    return;
  }

  size_t num_nodes = 0;
  char** ids = ValkeyModule_GetClusterNodesList(ctx, &num_nodes);
  if (!ids) return;

  auto topo = std::make_shared<ClusterTopology>();
  topo->my_node_id = my_node_id_;
  topo->my_redis_port = my_redis_port_;
  topo->my_rpc_port = my_rpc_port_.load(std::memory_order_acquire);

  std::unordered_map<std::string, PeerHelloInfo> hellos_copy;
  {
    std::lock_guard<std::mutex> lk(topo_mu_);
    hellos_copy = peer_hellos_;
  }

  std::unordered_set<std::string> known_ids;
  known_ids.reserve(num_nodes);

  for (size_t i = 0; i < num_nodes; i++) {
    if (!ids[i]) continue;
    // Redis 7.2.11 RM_GetClusterNodesList allocates VALKEYMODULE_NODE_ID_LEN bytes without
    // a trailing NUL, whereas RM_GetClusterNodeInfo calls strlen(id). Always pass a NUL-terminated copy.
    std::string node_id_str(ids[i], VALKEYMODULE_NODE_ID_LEN);
    char ip[64] = {};
    char master_id[VALKEYMODULE_NODE_ID_LEN + 1] = {};
    int port = 0;
    int flags = 0;
    if (ValkeyModule_GetClusterNodeInfo(ctx, node_id_str.c_str(), ip, master_id, &port, &flags) !=
        VALKEYMODULE_OK) {
      continue;
    }

    ShardNodeInfo node;
    node.node_id = std::move(node_id_str);
    node.ip = std::string(ip);
    node.redis_port = port;
    node.flags = flags;
    node.is_myself = (flags & VALKEYMODULE_NODE_MYSELF) != 0;
    node.is_master = (flags & VALKEYMODULE_NODE_PRIMARY) != 0;
    node.is_healthy = (flags & (VALKEYMODULE_NODE_FAIL | VALKEYMODULE_NODE_PFAIL)) == 0;

    if (node.is_myself) {
      node.rpc_port = topo->my_rpc_port;
      node.schema_epoch = schema_epoch_.load(std::memory_order_acquire);
      node.rpc_port_discovered = (node.rpc_port > 0);
      if (node.redis_port > 0) {
        my_redis_port_ = node.redis_port;
        topo->my_redis_port = node.redis_port;
      }
    } else {
      auto hit = hellos_copy.find(node.node_id);
      if (hit != hellos_copy.end()) {
        node.rpc_port = hit->second.rpc_port;
        node.schema_epoch = hit->second.schema_epoch;
        node.last_hello_ms = hit->second.last_hello_ms;
        node.rpc_port_discovered = (node.rpc_port > 0);
      }
    }

    known_ids.insert(node.node_id);
    if (node.is_master) {
      topo->masters.push_back(node);
    }
    topo->nodes.push_back(std::move(node));
  }

  if (ValkeyModule_FreeClusterNodesList) {
    ValkeyModule_FreeClusterNodesList(ids);
  }

  auto by_id = [](const ShardNodeInfo& a, const ShardNodeInfo& b) { return a.node_id < b.node_id; };
  std::sort(topo->nodes.begin(), topo->nodes.end(), by_id);
  std::sort(topo->masters.begin(), topo->masters.end(), by_id);

  // Populate slot_to_master table from CLUSTER SLOTS (used for FT.SUG* single-shard routing)
  if (!topo->masters.empty()) {
    std::unordered_map<std::string, int16_t> id_to_midx;
    id_to_midx.reserve(topo->masters.size());
    for (size_t mi = 0; mi < topo->masters.size(); mi++) {
      id_to_midx[topo->masters[mi].node_id] = static_cast<int16_t>(mi);
    }
    ValkeyModuleCallReply* slots_rep = ValkeyModule_Call(ctx, "CLUSTER", "c", "SLOTS");
    if (slots_rep) {
      if (ValkeyModule_CallReplyType(slots_rep) == VALKEYMODULE_REPLY_ARRAY) {
        size_t n_ranges = ValkeyModule_CallReplyLength(slots_rep);
        for (size_t ri = 0; ri < n_ranges; ri++) {
          ValkeyModuleCallReply* range = ValkeyModule_CallReplyArrayElement(slots_rep, ri);
          if (!range || ValkeyModule_CallReplyType(range) != VALKEYMODULE_REPLY_ARRAY ||
              ValkeyModule_CallReplyLength(range) < 3) {
            continue;
          }
          ValkeyModuleCallReply* s_rep = ValkeyModule_CallReplyArrayElement(range, 0);
          ValkeyModuleCallReply* e_rep = ValkeyModule_CallReplyArrayElement(range, 1);
          ValkeyModuleCallReply* m_rep = ValkeyModule_CallReplyArrayElement(range, 2);
          if (!s_rep || !e_rep || !m_rep ||
              ValkeyModule_CallReplyType(s_rep) != VALKEYMODULE_REPLY_INTEGER ||
              ValkeyModule_CallReplyType(e_rep) != VALKEYMODULE_REPLY_INTEGER ||
              ValkeyModule_CallReplyType(m_rep) != VALKEYMODULE_REPLY_ARRAY ||
              ValkeyModule_CallReplyLength(m_rep) < 2) {
            continue;
          }
          long long start_slot = ValkeyModule_CallReplyInteger(s_rep);
          long long end_slot = ValkeyModule_CallReplyInteger(e_rep);
          if (start_slot < 0 || end_slot >= 16384 || start_slot > end_slot) continue;

          int16_t master_idx = -1;
          if (ValkeyModule_CallReplyLength(m_rep) >= 3) {
            ValkeyModuleCallReply* nid_rep = ValkeyModule_CallReplyArrayElement(m_rep, 2);
            if (nid_rep && ValkeyModule_CallReplyType(nid_rep) == VALKEYMODULE_REPLY_STRING) {
              size_t nlen = 0;
              const char* nptr = ValkeyModule_CallReplyStringPtr(nid_rep, &nlen);
              if (nptr && nlen > 0) {
                auto mit = id_to_midx.find(std::string(nptr, nlen));
                if (mit != id_to_midx.end()) master_idx = mit->second;
              }
            }
          }
          if (master_idx < 0) {
            ValkeyModuleCallReply* ip_rep = ValkeyModule_CallReplyArrayElement(m_rep, 0);
            ValkeyModuleCallReply* pt_rep = ValkeyModule_CallReplyArrayElement(m_rep, 1);
            if (ip_rep && pt_rep &&
                ValkeyModule_CallReplyType(ip_rep) == VALKEYMODULE_REPLY_STRING &&
                ValkeyModule_CallReplyType(pt_rep) == VALKEYMODULE_REPLY_INTEGER) {
              size_t ilen = 0;
              const char* iptr = ValkeyModule_CallReplyStringPtr(ip_rep, &ilen);
              int mport = static_cast<int>(ValkeyModule_CallReplyInteger(pt_rep));
              std::string mip(iptr ? iptr : "", ilen);
              for (size_t mi = 0; mi < topo->masters.size(); mi++) {
                if (topo->masters[mi].redis_port == mport && topo->masters[mi].ip == mip) {
                  master_idx = static_cast<int16_t>(mi);
                  break;
                }
              }
            }
          }
          if (master_idx >= 0) {
            topo->has_slot_map = true;
            topo->masters[static_cast<size_t>(master_idx)].owns_slots = true;
            for (long long s = start_slot; s <= end_slot; s++) {
              topo->slot_to_master[static_cast<size_t>(s)] = master_idx;
            }
          }
        }
      }
      ValkeyModule_FreeCallReply(slots_rep);
    }
  }

  // Mirror owns_slots into topo->nodes, build peer IP whitelist, and collect unhealthy peers
  if (topo->has_slot_map) {
    topo->BuildMasterSlotRanges();
    PublishLocalSlots(ctx, *topo);
  }
  std::unordered_set<std::string> slot_owner_ids;
  size_t slot_owning_masters = 0;
  size_t healthy_masters = 0;
  bool myself_owns_slots = false;
  for (const auto& m : topo->masters) {
    if (m.is_healthy) healthy_masters++;
    if (m.owns_slots) {
      slot_owner_ids.insert(m.node_id);
      slot_owning_masters++;
      if (m.is_myself) myself_owns_slots = true;
    }
  }

  std::unordered_set<std::string> new_allowed_ips;
  std::vector<std::string> unhealthy_ids;
  for (auto& n : topo->nodes) {
    if (slot_owner_ids.count(n.node_id) > 0) {
      n.owns_slots = true;
    }
    if (!n.ip.empty()) {
      new_allowed_ips.insert(n.ip);
      if (n.ip == "127.0.0.1") new_allowed_ips.insert("::1");
      if (n.ip == "::1") new_allowed_ips.insert("127.0.0.1");
    }
    if (!n.is_myself && !n.is_healthy) {
      unhealthy_ids.push_back(n.node_id);
    }
  }
  bool whitelist_changed = false;
  {
    std::lock_guard<std::mutex> lk(allowed_ips_mu_);
    whitelist_changed = allowed_peer_ips_ != new_allowed_ips;
    allowed_peer_ips_ = std::move(new_allowed_ips);
  }
  if (whitelist_changed && rpc_server_.IsRunning()) {
    rpc_server_.RevalidatePeers();
  }

  uint64_t new_ver = topology_version_.fetch_add(1, std::memory_order_acq_rel) + 1;
  topo->version = new_ver;
  size_t effective_masters =
      (topo->has_slot_map && slot_owning_masters > 0) ? slot_owning_masters : topo->masters.size();
  master_count_.store(effective_masters, std::memory_order_release);
  // Enable cluster scatter whenever >1 healthy masters exist (including 1 slot-owning + 1 empty master),
  // >1 slot-owning masters exist, or a single slot-owning master exists that is NOT this node.
  bool scatter = (healthy_masters > 1) || (slot_owning_masters > 1) ||
                 (slot_owning_masters == 1 && !myself_owns_slots);
  scatter_enabled_.store(scatter, std::memory_order_release);

  bool known_set_changed = false;
  {
    std::lock_guard<std::mutex> lk(topo_mu_);
    topology_ = std::move(topo);
    known_set_changed = (known_ids != last_known_node_ids_);
    if (known_set_changed) {
      last_known_node_ids_ = known_ids;
    }
    // Prune stale peer_hellos for nodes no longer in cluster
    for (auto it = peer_hellos_.begin(); it != peer_hellos_.end();) {
      if (known_ids.count(it->first) == 0) {
        it = peer_hellos_.erase(it);
      } else {
        ++it;
      }
    }
  }

  if (rpc_client_.IsRunning()) {
    if (known_set_changed) {
      rpc_client_.PrunePeers(known_ids);
    }
    // Fast circuit break: immediately drop sockets & fail hung RPCs for FAIL/PFAIL nodes
    for (const auto& uid : unhealthy_ids) {
      rpc_client_.DisconnectPeer(uid);
    }
  }
}

void ClusterManager::OnClusterTick(ValkeyModuleCtx* ctx) {
  if (!IsClusterMode()) return;
  RefreshTopology(ctx);
  TriggerSchemaSyncIfNeeded(ctx);

  int64_t now = ClusterNowMs();
  bool missing_peers = HasUndiscoveredPeers();
  if (missing_peers || now - last_broadcast_ms_ >= kHelloBroadcastIntervalMs) {
    BroadcastHello(ctx, /*request_reply=*/missing_peers);
  }
}

std::shared_ptr<const ClusterTopology> ClusterManager::GetTopology() const {
  std::lock_guard<std::mutex> lk(topo_mu_);
  return topology_;
}

void ClusterManager::SetLocalSlotsOwned(const ValkeyModuleSlotRange* ranges, uint32_t count, bool owned) {
  if (!ranges || count == 0) return;
  for (uint32_t i = 0; i < count; ++i) {
    int lo = std::max(0, ranges[i].start);
    int hi = std::min(16383, ranges[i].end);
    if (lo > hi) continue;
    int w_lo = lo >> 6;
    int w_hi = hi >> 6;
    for (int w = w_lo; w <= w_hi; ++w) {
      int b0 = (w == w_lo) ? (lo & 63) : 0;
      int b1 = (w == w_hi) ? (hi & 63) : 63;
      uint64_t mask = (b0 == 0 && b1 == 63) ? ~0ULL : (((1ULL << (b1 - b0 + 1)) - 1ULL) << b0);
      if (owned) {
        local_owned_slots_bits_[static_cast<size_t>(w)].fetch_or(mask, std::memory_order_release);
      } else {
        local_owned_slots_bits_[static_cast<size_t>(w)].fetch_and(~mask, std::memory_order_release);
      }
    }
  }
  local_owned_slots_ready_.store(true, std::memory_order_release);
}

bool ClusterManager::FastLocalOwnsSlot(uint16_t slot) const {
  if (!local_owned_slots_ready_.load(std::memory_order_acquire) || slot >= 16384u) return true;
  uint64_t word = local_owned_slots_bits_[slot >> 6].load(std::memory_order_acquire);
  return (word & (1ULL << (slot & 63u))) != 0ULL;
}

bool ClusterManager::FastLocalHasLegacyImportingSlot(uint16_t slot) const {
  if (!has_local_legacy_importing_slots_.load(std::memory_order_acquire) || slot >= 16384u) return false;
  uint64_t word = local_legacy_importing_slots_bits_[slot >> 6].load(std::memory_order_acquire);
  return (word & (1ULL << (slot & 63u))) != 0ULL;
}

void ClusterManager::MergeLocalLegacyImportingSlots(std::bitset<16384>& mask) const {
  if (!has_local_legacy_importing_slots_.load(std::memory_order_acquire)) return;
  for (size_t w = 0; w < 256; ++w) {
    uint64_t word = local_legacy_importing_slots_bits_[w].load(std::memory_order_acquire);
    while (word != 0ULL) {
      unsigned bit = static_cast<unsigned>(__builtin_ctzll(word));
      mask.set((w << 6) + bit);
      word &= (word - 1ULL);
    }
  }
}

void ClusterManager::MergeLocalLegacyMigrationSlots(std::bitset<16384>& mask, std::vector<uint16_t>& out_slots) const {
  const bool has_imp = has_local_legacy_importing_slots_.load(std::memory_order_acquire);
  const bool has_mig = has_local_legacy_migrating_slots_.load(std::memory_order_acquire);
  if (!has_imp && !has_mig) return;
  for (size_t w = 0; w < 256; ++w) {
    uint64_t word = 0ULL;
    if (has_imp) word |= local_legacy_importing_slots_bits_[w].load(std::memory_order_acquire);
    if (has_mig) word |= local_legacy_migrating_slots_bits_[w].load(std::memory_order_acquire);
    while (word != 0ULL) {
      unsigned bit = static_cast<unsigned>(__builtin_ctzll(word));
      uint16_t slot = static_cast<uint16_t>((w << 6) + bit);
      if (!mask.test(slot)) {
        mask.set(slot);
        out_slots.push_back(slot);
      }
      word &= (word - 1ULL);
    }
  }
}

bool ClusterManager::RefreshLocalLegacyImportingSlots(ValkeyModuleCtx* ctx, bool refresh_topology_on_clear) {
  MyselfLegacySlotStates states;
  ValkeyModuleCallReply* rep = ValkeyModule_Call(ctx, "CLUSTER", "c", "NODES");
  if (rep) {
    if (ValkeyModule_CallReplyType(rep) == VALKEYMODULE_REPLY_STRING) {
      size_t len = 0;
      const char* ptr = ValkeyModule_CallReplyStringPtr(rep, &len);
      if (ptr && len > 0) {
        ParseClusterNodesMyselfLegacySlotStates(std::string_view(ptr, len), states);
      }
    }
    ValkeyModule_FreeCallReply(rep);
  }
  bool any_imp = false;
  if (states.has_importing) {
    for (size_t w = 0; w < 256; ++w) {
      uint64_t word = states.importing_bits[w];
      uint64_t filtered = word;
      while (word != 0ULL) {
        unsigned bit = static_cast<unsigned>(__builtin_ctzll(word));
        int slot = static_cast<int>((w << 6) + bit);
        if (IsAsmSlotImportingByIndex(slot)) filtered &= ~(1ULL << bit);
        word &= (word - 1ULL);
      }
      states.importing_bits[w] = filtered;
      if (filtered != 0ULL) any_imp = true;
    }
  }
  bool cleared_any = false;
  for (size_t w = 0; w < 256; ++w) {
    uint64_t prev_imp = local_legacy_importing_slots_bits_[w].load(std::memory_order_acquire);
    uint64_t prev_mig = local_legacy_migrating_slots_bits_[w].load(std::memory_order_acquire);
    if (((prev_imp & ~states.importing_bits[w]) | (prev_mig & ~states.migrating_bits[w])) != 0ULL) {
      cleared_any = true;
    }
  }
  if (cleared_any && refresh_topology_on_clear) {
    // Update local_owned_slots_bits_ before clearing importing/migrating bits so a slot
    // transitioning from IMPORTING to OWNED is never transiently invisible.
    RefreshTopology(ctx);
    return true;
  }
  for (size_t w = 0; w < 256; ++w) {
    local_legacy_importing_slots_bits_[w].store(states.importing_bits[w], std::memory_order_release);
    local_legacy_migrating_slots_bits_[w].store(states.migrating_bits[w], std::memory_order_release);
  }
  has_local_legacy_importing_slots_.store(any_imp, std::memory_order_release);
  has_local_legacy_migrating_slots_.store(states.has_migrating, std::memory_order_release);
  return cleared_any;
}

void ClusterManager::RefreshLocalLegacyImportingSlotsWithLock() {
  if (shutting_down_.load(std::memory_order_acquire)) return;
  DetachedCtxGuard guard(*this);
  if (!guard) return;
  RefreshLocalLegacyImportingSlots(guard.get(), /*refresh_topology_on_clear=*/true);
}

bool ClusterManager::FastLocalOwnsSlots(
    const std::vector<std::pair<uint16_t, uint16_t>>& assigned_slots) const {
  if (force_slot_moved_.load(std::memory_order_acquire)) return false;
  if (assigned_slots.empty() || !local_owned_slots_ready_.load(std::memory_order_acquire)) {
    return true;
  }
  // Bidirectional exact slot-set match catches both slots moved out from this shard
  // and slots newly owned by this shard that the coordinator's topology has not seen yet.
  uint64_t expected[256] = {};
  for (const auto& [lo, hi] : assigned_slots) {
    uint16_t end = std::min<uint16_t>(hi, 16383);
    if (lo > end) continue;
    size_t w_lo = lo >> 6;
    size_t w_hi = end >> 6;
    for (size_t w = w_lo; w <= w_hi; ++w) {
      uint32_t b0 = (w == w_lo) ? (lo & 63u) : 0u;
      uint32_t b1 = (w == w_hi) ? (end & 63u) : 63u;
      expected[w] |= (b0 == 0u && b1 == 63u) ? ~0ULL : (((1ULL << (b1 - b0 + 1u)) - 1ULL) << b0);
    }
  }
  for (size_t w = 0; w < 256; ++w) {
    if (local_owned_slots_bits_[w].load(std::memory_order_acquire) != expected[w]) return false;
  }
  return true;
}

bool ClusterManager::VerifyLocalOwnsSlotsWithRefresh(
    const std::vector<std::pair<uint16_t, uint16_t>>& assigned_slots) {
  if (force_slot_moved_.load(std::memory_order_acquire)) return false;
  if (assigned_slots.empty()) return true;
  if (FastLocalOwnsSlots(assigned_slots)) return true;
  // Rare mismatch: refresh topology once under detached context to distinguish stale local
  // CLUSTER SLOTS cache (e.g., right after CLUSTER ADDSLOTS) from a genuine slot cutover.
  if (shutting_down_.load(std::memory_order_acquire)) return false;
  std::lock_guard<std::mutex> lock(detached_ctx_mu_);
  if (!detached_ctx_ || shutting_down_.load(std::memory_order_acquire)) return false;
  ValkeyModule_ThreadSafeContextLock(detached_ctx_);
  RefreshTopology(detached_ctx_);
  ValkeyModule_ThreadSafeContextUnlock(detached_ctx_);
  return FastLocalOwnsSlots(assigned_slots);
}

bool ClusterManager::HasUndiscoveredPeers() const {
  auto topo = GetTopology();
  if (!topo) return false;
  for (const auto& n : topo->nodes) {
    if (!n.is_myself && n.is_healthy && !n.rpc_port_discovered) {
      return true;
    }
  }
  return false;
}

uint64_t ClusterManager::AdvanceSchemaEpoch() {
  // Logical Lamport clock across Master nodes (never uses per-host CLOCK_MONOTONIC,
  // so replicas or longer-running hosts can never outrank newer Master DDLs).
  uint64_t max_master_epoch = 0;
  auto topo = GetTopology();
  if (topo) {
    for (const auto& m : topo->masters) {
      if (m.schema_epoch > max_master_epoch) max_master_epoch = m.schema_epoch;
    }
  }
  uint64_t cur = schema_epoch_.load(std::memory_order_acquire);
  uint64_t next = std::max(cur, max_master_epoch) + 1;
  while (!schema_epoch_.compare_exchange_weak(cur, next, std::memory_order_acq_rel)) {
    next = std::max(cur, max_master_epoch) + 1;
  }
  return next;
}

void OnClusterBusHelloCallback(ValkeyModuleCtx* ctx, const char* sender_id, uint8_t type,
                               const unsigned char* payload, uint32_t len) {
  if (type != kClusterMsgHello) return;
  ClusterManager::Instance().OnBusHello(ctx, sender_id, payload, len);
}

void OnClusterShutdownEvent(ValkeyModuleCtx* /*ctx*/, ValkeyModuleEvent /*eid*/,
                            uint64_t /*subevent*/, void* /*data*/) {
  ClusterManager::Instance().Shutdown();
}

int HandleDebugClusterCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  auto& mgr = ClusterManager::Instance();

  // Subcommand: FT._DEBUG CLUSTER FORCE_SLOT_MOVED <0|1>
  if (argc >= 4 && MatchArg(ArgView(argv[2]), "FORCE_SLOT_MOVED")) {
    mgr.SetForceSlotMovedForTest(ArgView(argv[3]) == "1");
    return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
  }

  // Subcommand: FT._DEBUG CLUSTER FAIL_SKIP_SYNC <0|1>
  if (argc >= 4 && MatchArg(ArgView(argv[2]), "FAIL_SKIP_SYNC")) {
    mgr.SetFailSkipSyncForTest(ArgView(argv[3]) == "1");
    return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
  }

  // Subcommand: FT._DEBUG CLUSTER PING [timeout_ms]
  if (argc >= 3 && MatchArg(ArgView(argv[2]), "PING")) {
    if (!mgr.IsClusterMode()) {
      return ValkeyModule_ReplyWithError(ctx, "ERR cluster mode is not enabled");
    }

    int64_t timeout_ms = static_cast<int64_t>(GetClusterQueryTimeoutMs());
    if (argc >= 4) {
      char* ep = nullptr;
      long long v = std::strtoll(ArgStr(argv[3]).c_str(), &ep, 10);
      if (*ep != '\0' || v <= 0) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid ping timeout_ms");
      }
      timeout_ms = v;
    }

    mgr.RefreshTopology(ctx);
    auto topo = mgr.GetTopology();
    std::vector<ShardNodeInfo> targets;
    if (topo) {
      for (const auto& n : topo->nodes) {
        if (!n.is_myself && n.is_healthy && n.rpc_port_discovered && n.rpc_port > 0 &&
            !n.ip.empty()) {
          targets.push_back(n);
        }
      }
    }

    if (targets.empty()) {
      ValkeyModule_ReplyWithArray(ctx, 0);
      return VALKEYMODULE_OK;
    }

    auto ping_ctx = std::make_shared<ClusterPingContext>();
    ping_ctx->pending = targets.size();
    ping_ctx->results.reserve(targets.size());

    // Pass timeout=0 to ValkeyModule_BlockClient because ClusterRpcClient::SendAsync enforces
    // the exact timeout_ms deadline on every peer and guarantees callback completion.
    ValkeyModuleBlockedClient* bc = ValkeyModule_BlockClient(
        ctx, ClusterPingReplyCallback, ClusterPingTimeoutCallback, ClusterPingFreePrivData, 0);
    if (!bc) {
      return ValkeyModule_ReplyWithError(ctx, "ERR failed to block client for cluster ping");
    }
    ping_ctx->bc = bc;
    g_active_pings.Register(bc, ping_ctx);
    ValkeyModule_SetDisconnectCallback(bc, ClusterPingDisconnectCallback);

    RpcPingPayload ping_payload;
    ping_payload.sender_node_id = mgr.MyNodeId();
    ping_payload.timestamp_ms = static_cast<uint64_t>(ClusterNowMs());
    ping_payload.schema_epoch = mgr.GetSchemaEpoch();
    ping_payload.rpc_port = static_cast<uint32_t>(mgr.MyRpcPort());

    std::string encoded_ping;
    EncodePingPayload(ping_payload, encoded_ping);

    for (const auto& target : targets) {
      std::string tid = target.node_id;
      std::string tip = target.ip;
      int tport = target.rpc_port;
      mgr.RpcClient().SendAsync(
          tid, tip, tport, RpcOpCode::kRpcPing, encoded_ping, timeout_ms,
          [ping_ctx, tid, tip, tport](RpcResponse resp) {
            ClusterPingResult res;
            res.node_id = tid;
            res.ip = tip;
            res.rpc_port = tport;
            res.status = resp.status;
            res.rtt_ms = resp.rtt_ms;
            res.error_msg = resp.error_msg;
            if (resp.status == RpcStatus::kOk && (resp.flags & kRpcFlagError) == 0) {
              RpcPongPayload pong;
              if (DecodePongPayload(resp.payload, pong)) {
                res.remote_rpc_port = pong.rpc_port;
                res.remote_schema_epoch = pong.schema_epoch;
              } else {
                res.status = RpcStatus::kProtocolError;
                res.error_msg = "malformed PONG payload";
              }
            }

            ValkeyModuleBlockedClient* to_unblock = nullptr;
            {
              std::lock_guard<std::mutex> lk(ping_ctx->mu);
              ping_ctx->results.push_back(std::move(res));
              if (ping_ctx->pending > 0) ping_ctx->pending--;
              if (ping_ctx->pending == 0 && !ping_ctx->finished && !ping_ctx->cancelled) {
                ping_ctx->finished = true;
                to_unblock = ping_ctx->bc;
                ping_ctx->bc = nullptr;
              }
            }
            if (to_unblock) {
              g_active_pings.Unblock(ping_ctx, to_unblock);
            }
          });
    }

    return VALKEYMODULE_OK;
  }

  // Default: FT._DEBUG CLUSTER (topology & RPC diagnostics)
  if (mgr.IsClusterMode()) {
    mgr.RefreshTopology(ctx);
  }
  auto topo = mgr.GetTopology();
  auto srv_stats = mgr.RpcServer().GetStats();
  auto cli_stats = mgr.RpcClient().GetStats();

  ValkeyModule_ReplyWithArray(ctx, 46);

  ValkeyModule_ReplyWithSimpleString(ctx, "mode");
  ValkeyModule_ReplyWithSimpleString(ctx, mgr.IsClusterMode() ? "cluster" : "standalone");

  ValkeyModule_ReplyWithSimpleString(ctx, "cluster_enabled");
  ValkeyModule_ReplyWithLongLong(ctx, mgr.IsClusterEnabled() ? 1 : 0);

  ValkeyModule_ReplyWithSimpleString(ctx, "scatter_enabled");
  ValkeyModule_ReplyWithLongLong(ctx, mgr.IsClusterScatterEnabled() ? 1 : 0);

  ValkeyModule_ReplyWithSimpleString(ctx, "my_node_id");
  ValkeyModule_ReplyWithStringBuffer(ctx, mgr.MyNodeId().data(), mgr.MyNodeId().size());

  ValkeyModule_ReplyWithSimpleString(ctx, "my_redis_port");
  ValkeyModule_ReplyWithLongLong(ctx, topo ? topo->my_redis_port : 0);

  ValkeyModule_ReplyWithSimpleString(ctx, "my_rpc_port");
  ValkeyModule_ReplyWithLongLong(ctx, mgr.MyRpcPort());

  ValkeyModule_ReplyWithSimpleString(ctx, "rpc_server_running");
  ValkeyModule_ReplyWithLongLong(ctx, mgr.RpcServer().IsRunning() ? 1 : 0);

  ValkeyModule_ReplyWithSimpleString(ctx, "schema_epoch");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(mgr.GetSchemaEpoch()));

  ValkeyModule_ReplyWithSimpleString(ctx, "topology_version");
  ValkeyModule_ReplyWithLongLong(ctx, topo ? static_cast<long long>(topo->version) : 0);

  ValkeyModule_ReplyWithSimpleString(ctx, "cluster_size");
  ValkeyModule_ReplyWithLongLong(ctx, topo ? static_cast<long long>(topo->nodes.size()) : 0);

  ValkeyModule_ReplyWithSimpleString(ctx, "master_count");
  ValkeyModule_ReplyWithLongLong(ctx, topo ? static_cast<long long>(topo->masters.size()) : 0);

  ValkeyModule_ReplyWithSimpleString(ctx, "rpc_server_active_conns");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(srv_stats.active_connections));

  ValkeyModule_ReplyWithSimpleString(ctx, "rpc_server_requests_handled");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(srv_stats.requests_handled));

  ValkeyModule_ReplyWithSimpleString(ctx, "rpc_server_rejected_frames");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(srv_stats.rejected_frames));

  ValkeyModule_ReplyWithSimpleString(ctx, "rpc_client_active_conns");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(cli_stats.active_connections));

  ValkeyModule_ReplyWithSimpleString(ctx, "rpc_client_requests_sent");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(cli_stats.requests_sent));

  ValkeyModule_ReplyWithSimpleString(ctx, "rpc_client_requests_succeeded");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(cli_stats.requests_succeeded));

  ValkeyModule_ReplyWithSimpleString(ctx, "cluster_partial_results_total");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(mgr.PartialResultsTotal()));

  ValkeyModule_ReplyWithSimpleString(ctx, "rpc_auth_enabled");
  ValkeyModule_ReplyWithLongLong(ctx, mgr.IsAuthEnabled() ? 1 : 0);

  ValkeyModule_ReplyWithSimpleString(ctx, "rpc_server_auth_rejected");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(srv_stats.auth_rejected));

  ValkeyModule_ReplyWithSimpleString(ctx, "rpc_server_peer_rejected");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(srv_stats.peer_rejected));

  ValkeyModule_ReplyWithSimpleString(ctx, "rpc_server_inflight_rejected");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(srv_stats.inflight_rejected));

  ValkeyModule_ReplyWithSimpleString(ctx, "nodes");
  if (!topo) {
    ValkeyModule_ReplyWithArray(ctx, 0);
  } else {
    ValkeyModule_ReplyWithArray(ctx, static_cast<long>(topo->nodes.size()));
    for (const auto& n : topo->nodes) {
      ValkeyModule_ReplyWithArray(ctx, 20);
      ValkeyModule_ReplyWithSimpleString(ctx, "node_id");
      ValkeyModule_ReplyWithStringBuffer(ctx, n.node_id.data(), n.node_id.size());
      ValkeyModule_ReplyWithSimpleString(ctx, "ip");
      ValkeyModule_ReplyWithStringBuffer(ctx, n.ip.data(), n.ip.size());
      ValkeyModule_ReplyWithSimpleString(ctx, "redis_port");
      ValkeyModule_ReplyWithLongLong(ctx, n.redis_port);
      ValkeyModule_ReplyWithSimpleString(ctx, "rpc_port");
      ValkeyModule_ReplyWithLongLong(ctx, n.rpc_port);
      ValkeyModule_ReplyWithSimpleString(ctx, "role");
      ValkeyModule_ReplyWithSimpleString(ctx, n.is_master ? "master" : "replica");
      ValkeyModule_ReplyWithSimpleString(ctx, "healthy");
      ValkeyModule_ReplyWithLongLong(ctx, n.is_healthy ? 1 : 0);
      ValkeyModule_ReplyWithSimpleString(ctx, "discovered");
      ValkeyModule_ReplyWithLongLong(ctx, n.rpc_port_discovered ? 1 : 0);
      ValkeyModule_ReplyWithSimpleString(ctx, "myself");
      ValkeyModule_ReplyWithLongLong(ctx, n.is_myself ? 1 : 0);
      ValkeyModule_ReplyWithSimpleString(ctx, "schema_epoch");
      ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(n.schema_epoch));
      ValkeyModule_ReplyWithSimpleString(ctx, "owns_slots");
      ValkeyModule_ReplyWithLongLong(ctx, n.owns_slots ? 1 : 0);
    }
  }
  return VALKEYMODULE_OK;
}

}  // namespace gemini_search
