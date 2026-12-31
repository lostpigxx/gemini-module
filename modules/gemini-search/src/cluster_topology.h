#pragma once

#ifndef VALKEYMODULE_API
#define VALKEYMODULE_API extern
#define _CLUSTER_TOPO_API_DEFINED
#endif

extern "C" {
#include "valkeymodule.h"
}

#ifdef _CLUSTER_TOPO_API_DEFINED
#undef VALKEYMODULE_API
#undef _CLUSTER_TOPO_API_DEFINED
#endif

#include "cluster_codec.h"
#include "cluster_rpc.h"

#include <array>
#include <atomic>
#include <bitset>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace gemini_search {

constexpr uint16_t kHelloFlagNone = 0;
constexpr uint16_t kHelloFlagRequestReply = 1u << 0;

struct ShardNodeInfo {
  std::string node_id;      // 40-byte Redis Cluster node ID
  std::string ip;           // Node IP address
  int redis_port = 0;       // Redis client port
  int rpc_port = 0;         // Discovered internal RPC port (0 if not yet discovered)
  uint64_t schema_epoch = 0;
  int64_t last_hello_ms = 0;
  int flags = 0;            // VALKEYMODULE_NODE_*
  bool is_myself = false;
  bool is_master = false;
  bool is_healthy = false;  // !(flags & (VALKEYMODULE_NODE_FAIL | VALKEYMODULE_NODE_PFAIL))
  bool rpc_port_discovered = false;
  bool owns_slots = false;  // True if master currently owns >= 1 hash slot in CLUSTER SLOTS
};

struct ClusterTopology {
  uint64_t version = 0;
  std::string my_node_id;
  int my_redis_port = 0;
  int my_rpc_port = 0;
  bool has_slot_map = false;           // True if CLUSTER SLOTS returned at least one slot range
  std::vector<ShardNodeInfo> nodes;    // All known cluster nodes sorted by node_id
  std::vector<ShardNodeInfo> masters;  // All master nodes sorted by node_id
  std::array<int16_t, 16384> slot_to_master{};
  void BuildMasterSlotRanges();
  std::vector<std::vector<std::pair<uint16_t, uint16_t>>> master_slot_ranges;

  ClusterTopology() { slot_to_master.fill(-1); }

  const ShardNodeInfo* FindMasterForSlot(uint16_t slot) const {
    if (slot >= 16384) return nullptr;
    int16_t idx = slot_to_master[slot];
    if (idx < 0 || static_cast<size_t>(idx) >= masters.size()) return nullptr;
    return &masters[static_cast<size_t>(idx)];
  }

  const std::vector<std::pair<uint16_t, uint16_t>>& SlotRangesForMaster(int16_t master_idx) const {
    static const std::vector<std::pair<uint16_t, uint16_t>> kEmpty;
    if (!has_slot_map || master_idx < 0 || static_cast<size_t>(master_idx) >= master_slot_ranges.size()) {
      return kEmpty;
    }
    return master_slot_ranges[static_cast<size_t>(master_idx)];
  }
};

class ClusterManager {
 public:
  static ClusterManager& Instance();

  ClusterManager(const ClusterManager&) = delete;
  ClusterManager& operator=(const ClusterManager&) = delete;

  // Initializes cluster detection, optional module args, RPC server/client, and Cluster Bus.
  // In standalone mode (non-cluster), starts no threads and opens no listening sockets.
  int Init(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);

  // Cleanly stops RPC server/client threads (called on Redis shutdown).
  void Shutdown();

  // Refreshes topology snapshot from Redis Cluster APIs (must be called on Redis main thread).
  void RefreshTopology(ValkeyModuleCtx* ctx);

  // Broadcasts local Hello (rpc_port + schema_epoch) over Cluster Bus (main thread).
  void BroadcastHello(ValkeyModuleCtx* ctx, bool request_reply);

  // Handles incoming Cluster Bus Hello message (main thread callback).
  void OnBusHello(ValkeyModuleCtx* ctx, const char* sender_id, const unsigned char* payload,
                  uint32_t len);

  // Fast inline-friendly checks (zero allocation, safe from any thread)
  bool IsClusterMode() const { return cluster_mode_.load(std::memory_order_acquire); }
  bool IsClusterEnabled() const { return cluster_enabled_.load(std::memory_order_acquire); }
  void SetClusterEnabled(bool enabled) { cluster_enabled_.store(enabled, std::memory_order_release); }
  bool IsClusterScatterEnabled() const {
    return cluster_mode_.load(std::memory_order_acquire) &&
           cluster_enabled_.load(std::memory_order_acquire) &&
           scatter_enabled_.load(std::memory_order_acquire);
  }

  // Fast local slot ownership tracking (atomic bitset for zero-GIL cutover checks)
  void SetLocalSlotsOwned(const ValkeyModuleSlotRange* ranges, uint32_t count, bool owned);
  bool FastLocalOwnsSlot(uint16_t slot) const;
  bool FastLocalOwnsSlots(const std::vector<std::pair<uint16_t, uint16_t>>& assigned_slots) const;
  bool VerifyLocalOwnsSlotsWithRefresh(const std::vector<std::pair<uint16_t, uint16_t>>& assigned_slots);

  // Legacy CLUSTER SETSLOT <slot> IMPORTING / MIGRATING tracking (excludes ASM importing slots)
  bool HasLocalLegacyImportingSlots() const {
    return has_local_legacy_importing_slots_.load(std::memory_order_acquire);
  }
  bool HasLocalLegacyMigratingSlots() const {
    return has_local_legacy_migrating_slots_.load(std::memory_order_acquire);
  }
  bool HasAnyLocalLegacyMigrationSlots() const {
    return HasLocalLegacyImportingSlots() || HasLocalLegacyMigratingSlots();
  }
  bool FastLocalHasLegacyImportingSlot(uint16_t slot) const;
  void MergeLocalLegacyImportingSlots(std::bitset<16384>& mask) const;
  void MergeLocalLegacyMigrationSlots(std::bitset<16384>& mask, std::vector<uint16_t>& out_slots) const;
  // Returns true if any previously tracked legacy importing/migrating slot cleared.
  bool RefreshLocalLegacyImportingSlots(ValkeyModuleCtx* ctx, bool refresh_topology_on_clear = true);
  void RefreshLocalLegacyImportingSlotsWithLock();

  // Test fault-injection toggles (controlled via FT._DEBUG CLUSTER)
  void SetForceSlotMovedForTest(bool v) { force_slot_moved_.store(v, std::memory_order_release); }
  bool ForceSlotMovedForTest() const { return force_slot_moved_.load(std::memory_order_acquire); }
  void SetFailSkipSyncForTest(bool v) { fail_skip_sync_.store(v, std::memory_order_release); }
  bool FailSkipSyncForTest() const { return fail_skip_sync_.load(std::memory_order_acquire); }

  // Thread-safe immutable snapshot access
  std::shared_ptr<const ClusterTopology> GetTopology() const;

  // True if any known remote node has not yet advertised its rpc_port
  bool HasUndiscoveredPeers() const;

  // Schema epoch management (for Phase 67+)
  uint64_t GetSchemaEpoch() const { return schema_epoch_.load(std::memory_order_acquire); }
  uint64_t AdvanceSchemaEpoch();
  void SetSchemaEpoch(uint64_t epoch) { schema_epoch_.store(epoch, std::memory_order_release); }

  int MyRpcPort() const { return my_rpc_port_.load(std::memory_order_acquire); }
  const std::string& MyNodeId() const { return my_node_id_; }

  ClusterRpcServer& RpcServer() { return rpc_server_; }
  ClusterRpcClient& RpcClient() { return rpc_client_; }
  const ClusterRpcServer& RpcServer() const { return rpc_server_; }
  const ClusterRpcClient& RpcClient() const { return rpc_client_; }

  // Detached thread-safe context for background RPC handlers that need Redis GIL
  std::mutex& DetachedCtxMutex() { return detached_ctx_mu_; }
  ValkeyModuleCtx* DetachedCtx() const { return detached_ctx_; }
  bool IsShuttingDown() const { return shutting_down_.load(std::memory_order_acquire); }

  // Register custom RPC opcode handler (used by Phase 67-70)
  void RegisterRpcHandler(RpcOpCode opcode, ClusterRpcServer::RequestHandler handler);

  // Periodic tick invoked from cluster discovery timer & maintenance timer (main thread)
  void OnClusterTick(ValkeyModuleCtx* ctx);

  // Phase 71: Observability metrics & auth status
  void RecordPartialResult() { partial_results_total_.fetch_add(1, std::memory_order_relaxed); }
  uint64_t PartialResultsTotal() const {
    return partial_results_total_.load(std::memory_order_relaxed);
  }
  bool IsAuthEnabled() const;
  void SetAuthToken(std::string token);
  std::string GetAuthToken() const;
  bool IsTlsEnabled() const { return tls_config_.enabled && rpc_server_.IsTlsEnabled(); }
  RpcTlsConfig& MutableTlsConfig() { return tls_config_; }
  const RpcTlsConfig& GetTlsConfig() const { return tls_config_; }

 private:
  void PublishLocalSlots(ValkeyModuleCtx* ctx, const ClusterTopology& topo);
  ClusterManager() = default;
  ~ClusterManager() { Shutdown(); }

  struct PeerHelloInfo {
    int rpc_port = 0;
    uint64_t schema_epoch = 0;
    uint16_t protocol_ver = 0;
    int64_t last_hello_ms = 0;
  };

  void ParseModuleArgs(ValkeyModuleString** argv, int argc);
  std::string DetectConfigBindIp(ValkeyModuleCtx* ctx);
  std::string DetectBindIp(ValkeyModuleCtx* ctx, const std::string& node_ip);
  void DispatchRpcRequest(const RpcFrame& req, const std::string& peer_ip,
                          ClusterRpcServer::ResponseSender send_resp);
  void HandlePingRequest(const RpcFrame& req, ClusterRpcServer::ResponseSender send_resp);
  void SendHelloTo(ValkeyModuleCtx* ctx, const char* target_id, bool request_reply);

  std::atomic<bool> initialized_{false};
  std::atomic<bool> shutting_down_{false};
  std::atomic<bool> cluster_mode_{false};
  std::atomic<bool> cluster_enabled_{true};
  std::atomic<bool> scatter_enabled_{false};
  std::atomic<size_t> master_count_{0};
  std::atomic<int> my_rpc_port_{0};
  std::atomic<uint64_t> schema_epoch_{0};
  std::atomic<uint64_t> topology_version_{0};
  std::atomic<uint64_t> partial_results_total_{0};
  std::atomic<bool> local_owned_slots_ready_{false};
  std::array<std::atomic<uint64_t>, 256> local_owned_slots_bits_{};
  std::atomic<bool> has_local_legacy_importing_slots_{false};
  std::array<std::atomic<uint64_t>, 256> local_legacy_importing_slots_bits_{};
  std::atomic<bool> has_local_legacy_migrating_slots_{false};
  std::array<std::atomic<uint64_t>, 256> local_legacy_migrating_slots_bits_{};

  std::mutex detached_ctx_mu_;
  ValkeyModuleCtx* detached_ctx_ = nullptr;

  // Module-arg overrides
  int explicit_rpc_port_ = 0;
  std::string explicit_bind_ip_;
  mutable std::mutex auth_cfg_mu_;
  std::string auth_token_;
  RpcTlsConfig tls_config_;

  mutable std::mutex allowed_ips_mu_;
  std::unordered_set<std::string> allowed_peer_ips_;

  std::string my_node_id_;
  int my_redis_port_ = 0;
  int64_t last_broadcast_ms_ = 0;

  mutable std::mutex topo_mu_;
  std::shared_ptr<const ClusterTopology> topology_;
  std::unordered_map<std::string, PeerHelloInfo> peer_hellos_;
  std::unordered_set<std::string> last_known_node_ids_;

  mutable std::mutex handlers_mu_;
  std::unordered_map<uint16_t, ClusterRpcServer::RequestHandler> rpc_handlers_;

  ClusterRpcServer rpc_server_;
  ClusterRpcClient rpc_client_;

  std::atomic<bool> force_slot_moved_{false};
  std::atomic<bool> fail_skip_sync_{false};
};

// RAII helper to acquire the Redis GIL via ClusterManager's detached thread-safe context
// without holding DetachedCtxMutex() across a blocking GIL wait (prevents AB-BA deadlock
// with ClusterManager::Shutdown() which holds the Redis GIL on the main thread).
class DetachedCtxGuard {
 public:
  explicit DetachedCtxGuard(ClusterManager& mgr);
  ~DetachedCtxGuard();

  DetachedCtxGuard(const DetachedCtxGuard&) = delete;
  DetachedCtxGuard& operator=(const DetachedCtxGuard&) = delete;

  ValkeyModuleCtx* get() const { return ctx_; }
  explicit operator bool() const { return ctx_ != nullptr; }

 private:
  ValkeyModuleCtx* ctx_ = nullptr;
};

// Redis Module callback hooks
void OnClusterBusHelloCallback(ValkeyModuleCtx* ctx, const char* sender_id, uint8_t type,
                               const unsigned char* payload, uint32_t len);
void OnClusterShutdownEvent(ValkeyModuleCtx* ctx, ValkeyModuleEvent eid, uint64_t subevent,
                            void* data);

// FT._DEBUG CLUSTER [PING [timeout_ms]]
int HandleDebugClusterCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc);

}  // namespace gemini_search
