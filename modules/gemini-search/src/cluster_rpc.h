#pragma once

#include "cluster_codec.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace gemini_search {

enum class RpcStatus {
  kOk = 0,
  kTimeout,
  kDisconnected,
  kConnectFailed,
  kProtocolError,
  kInvalidArgument,
  kShutdown,
};

const char* RpcStatusToString(RpcStatus st);

struct RpcResponse {
  RpcStatus status = RpcStatus::kOk;
  RpcOpCode opcode = RpcOpCode::kRpcPong;
  uint16_t flags = kRpcFlagNone;
  std::string payload;
  std::string error_msg;
  int64_t rtt_ms = 0;
};

struct RpcServerStats {
  uint64_t active_connections = 0;
  uint64_t total_connections = 0;
  uint64_t requests_handled = 0;
  uint64_t rejected_frames = 0;
  uint64_t auth_rejected = 0;
  uint64_t peer_rejected = 0;
  uint64_t inflight_rejected = 0;
  uint64_t inflight_requests = 0;
  uint64_t bytes_received = 0;
  uint64_t bytes_sent = 0;
};

struct RpcClientStats {
  uint64_t active_connections = 0;
  uint64_t inflight_requests = 0;
  uint64_t requests_sent = 0;
  uint64_t requests_succeeded = 0;
  uint64_t requests_failed = 0;
  uint64_t requests_timed_out = 0;
  uint64_t inflight_rejected = 0;
};

// Monotonic clock in milliseconds (pure POSIX, no valkeymodule.h)
int64_t ClusterNowMs();

// Overflow-safe deadline addition: returns INT64_MAX on overflow.
int64_t SafeAddDeadlineMs(int64_t now_ms, int64_t timeout_ms);

// Full 256-bit HMAC-SHA256 authentication MAC for RPC frames (used when CLUSTER_AUTH_TOKEN is set).
constexpr size_t kRpcAuthMacBytes = 32;
std::array<uint8_t, kRpcAuthMacBytes> ComputeRpcAuthMac(std::string_view token, RpcOpCode opcode,
                                                        uint16_t flags, uint64_t request_id,
                                                        std::string_view payload);

// 64-bit truncated view of ComputeRpcAuthMac.
uint64_t ComputeRpcAuthTag(std::string_view token, RpcOpCode opcode, uint64_t request_id,
                           std::string_view payload, uint16_t flags = kRpcFlagNone);

// Optional TLS / mTLS configuration for Cluster RPC (pure C++, no valkeymodule.h).
struct RpcTlsConfig {
  bool enabled = false;
  std::string cert_file;
  std::string key_file;
  std::string ca_file;
  bool auth_clients = true;  // Require & verify client cert (mTLS) when ca_file is configured
};

// Async non-blocking TCP binary RPC server running on its own I/O thread.
class ClusterRpcServer {
 public:
  using ResponseSender = std::function<void(RpcOpCode resp_op, uint16_t flags, std::string payload)>;
  using RequestHandler =
      std::function<void(const RpcFrame& req, const std::string& peer_ip, ResponseSender send_resp)>;
  using PeerValidator = std::function<bool(const std::string& peer_ip)>;

  ClusterRpcServer();
  ~ClusterRpcServer();

  ClusterRpcServer(const ClusterRpcServer&) = delete;
  ClusterRpcServer& operator=(const ClusterRpcServer&) = delete;

  void SetRequestHandler(RequestHandler handler);
  void SetPeerValidator(PeerValidator validator);
  void RevalidatePeers();
  void SetAuthToken(std::string token);
  bool HasAuthToken() const;
  bool SetTlsConfig(const RpcTlsConfig& tls_cfg, std::string* err_out = nullptr);
  bool IsTlsEnabled() const { return tls_enabled_.load(std::memory_order_acquire); }
  void SetMaxInflightRequests(size_t max_inflight);
  void SetMaxConnections(size_t max_connections);

  // Starts listening on bind_ip:port. If port == 0, binds an ephemeral port.
  // If port != 0 and bind fails with EADDRINUSE and allow_ephemeral_fallback is true,
  // falls back to an OS-assigned ephemeral port.
  bool Start(const std::string& bind_ip, int port, bool allow_ephemeral_fallback = true);
  void Stop();

  bool IsRunning() const { return running_.load(std::memory_order_acquire); }
  std::string BoundAddress() const;
  int BoundPort() const { return bound_port_.load(std::memory_order_acquire); }
  RpcServerStats GetStats() const;

 private:
  struct OutboundMsg {
    uint64_t conn_id = 0;
    std::string encoded_frame;
  };

  // Shared outbound state captured weakly by ResponseSender so asynchronous workers
  // can never trigger UAF or wakeup_pipe_ races after ClusterRpcServer::Stop()/destruction.
  struct OutboundSink {
    std::mutex mu;
    bool alive = false;
    int wakeup_write_fd = -1;
    std::deque<OutboundMsg> pending_responses;
    std::string auth_token;

    void Enqueue(uint64_t conn_id, std::string encoded_frame);
    void WakeupLocked();
  };

  struct Connection {
    uint64_t id = 0;
    int fd = -1;
    std::string peer_ip;
    void* ssl = nullptr;
    bool tls_handshake_done = false;
    bool tls_hs_want_read = false;
    bool tls_hs_want_write = false;
    bool tls_read_want_write = false;
    bool tls_write_want_read = false;
    bool tls_write_want_write = false;
    std::string read_buf;
    size_t read_pos = 0;
    std::deque<std::string> write_queue;
    size_t write_offset = 0;
    size_t write_queue_bytes = 0;
    bool authenticated = false;
    bool closing = false;
  };

  void FlushReadyConnections();
  void IoLoop();
  void AcceptPending();
  bool AdvanceTlsHandshake(Connection& conn);
  bool HandleRead(Connection& conn);
  bool HandleWrite(Connection& conn);
  void FreeConnSsl(Connection& conn);
  void FlushPendingResponses();
  void RevalidateConnections();
  void EnqueueResponse(uint64_t conn_id, std::string encoded_frame);
  void WakeupIo();
  void DrainWakeupPipe();
  void CloseAllSockets();

  int listen_fd_ = -1;
  int wakeup_pipe_[2] = {-1, -1};
  std::atomic<bool> running_{false};
  std::atomic<bool> stop_requested_{false};
  std::atomic<bool> revalidate_peers_{false};
  std::atomic<int> bound_port_{0};
  std::thread io_thread_;

  mutable std::mutex handler_mu_;
  RequestHandler request_handler_;
  PeerValidator peer_validator_;
  std::string auth_token_;
  std::atomic<size_t> max_inflight_requests_{4096};
  std::atomic<size_t> max_connections_{1024};

  std::shared_ptr<OutboundSink> outbound_sink_ = std::make_shared<OutboundSink>();

  std::unordered_map<uint64_t, Connection> conns_;
  uint64_t next_conn_id_ = 1;
  void* ssl_ctx_ = nullptr;
  std::atomic<bool> tls_enabled_{false};

  // Stats
  std::shared_ptr<std::atomic<uint64_t>> inflight_requests_ =
      std::make_shared<std::atomic<uint64_t>>(0);
  std::atomic<uint64_t> active_connections_{0};
  std::atomic<uint64_t> total_connections_{0};
  std::atomic<uint64_t> requests_handled_{0};
  std::atomic<uint64_t> rejected_frames_{0};
  std::atomic<uint64_t> auth_rejected_{0};
  std::atomic<uint64_t> peer_rejected_{0};
  std::atomic<uint64_t> inflight_rejected_{0};
  std::atomic<uint64_t> bytes_received_{0};
  std::atomic<uint64_t> bytes_sent_{0};
};

// Async multiplexed TCP RPC client connection pool keyed by node_id.
class ClusterRpcClient {
 public:
  using RpcCallback = std::function<void(RpcResponse)>;

  ClusterRpcClient();
  ~ClusterRpcClient();

  ClusterRpcClient(const ClusterRpcClient&) = delete;
  ClusterRpcClient& operator=(const ClusterRpcClient&) = delete;

  bool Start();
  void Stop();
  bool IsRunning() const { return running_.load(std::memory_order_acquire); }
  void SetAuthToken(std::string token);
  bool SetTlsConfig(const RpcTlsConfig& tls_cfg, std::string* err_out = nullptr);
  bool IsTlsEnabled() const { return tls_enabled_.load(std::memory_order_acquire); }
  void SetMaxInflightPerPeer(size_t max_inflight);

  // Asynchronous RPC call. Returns request_id (> 0) on acceptance, or 0 if rejected synchronously.
  uint64_t SendAsync(const std::string& node_id, const std::string& ip, int port,
                     RpcOpCode opcode, std::string_view payload, int64_t timeout_ms,
                     RpcCallback cb, uint16_t flags = kRpcFlagNone);

  // Synchronous wrapper over SendAsync (exception-free, uses condition_variable).
  RpcResponse SendSync(const std::string& node_id, const std::string& ip, int port,
                       RpcOpCode opcode, std::string_view payload, int64_t timeout_ms,
                       uint16_t flags = kRpcFlagNone);

  bool CancelRequest(uint64_t request_id);
  void DisconnectPeer(const std::string& node_id);
  void PrunePeers(const std::unordered_set<std::string>& active_node_ids);

  RpcClientStats GetStats() const;

 private:
  enum class ConnState {
    kDisconnected = 0,
    kConnecting,
    kTlsHandshake,
    kConnected,
  };

  struct PendingRequest {
    uint64_t request_id = 0;
    RpcOpCode req_opcode = RpcOpCode::kRpcPing;
    std::string node_id;
    int64_t sent_ms = 0;
    int64_t deadline_ms = 0;
    RpcCallback callback;
  };

  struct PeerConn {
    std::string node_id;
    std::string ip;
    int port = 0;
    int fd = -1;
    ConnState state = ConnState::kDisconnected;
    void* ssl = nullptr;
    bool tls_hs_want_read = false;
    bool tls_hs_want_write = false;
    bool tls_read_want_write = false;
    bool tls_write_want_read = false;
    bool tls_write_want_write = false;
    std::string read_buf;
    size_t read_pos = 0;
    std::deque<std::string> write_queue;
    size_t write_offset = 0;
    std::unordered_set<uint64_t> req_ids;
  };

  struct QueuedSend {
    uint64_t request_id = 0;
    RpcOpCode req_opcode = RpcOpCode::kRpcPing;
    std::string node_id;
    std::string ip;
    int port = 0;
    std::string encoded_frame;
    int64_t sent_ms = 0;
    int64_t deadline_ms = 0;
    RpcCallback callback;
  };

  struct CompletedCallback {
    RpcCallback cb;
    RpcResponse resp;
  };

  void IoLoop();
  void ProcessCommands(std::vector<CompletedCallback>& completions);
  bool StartConnect(PeerConn& peer, std::vector<CompletedCallback>& completions);
  void HandleConnectComplete(PeerConn& peer, std::vector<CompletedCallback>& completions);
  void HandleTlsHandshake(PeerConn& peer, std::vector<CompletedCallback>& completions);
  void HandlePeerRead(PeerConn& peer, std::vector<CompletedCallback>& completions);
  void HandlePeerWrite(PeerConn& peer, std::vector<CompletedCallback>& completions);
  void FreePeerSsl(PeerConn& peer);
  void FailPeer(PeerConn& peer, RpcStatus status, const std::string& msg,
                std::vector<CompletedCallback>& completions);
  void SweepTimeouts(int64_t now_ms, std::vector<CompletedCallback>& completions);
  int ComputePollTimeoutMs(int64_t now_ms) const;
  void DispatchCompletions(std::vector<CompletedCallback>& completions);
  void WakeupIoLocked();
  void DrainWakeupPipe();
  void UpdateActiveConnStat();

  int wakeup_pipe_[2] = {-1, -1};
  std::atomic<bool> running_{false};
  std::atomic<bool> stop_requested_{false};
  std::thread io_thread_;
  std::atomic<uint64_t> next_request_id_{1};

  // Command queue from callers -> I/O thread
  std::mutex cmd_mu_;
  std::deque<QueuedSend> queued_sends_;
  std::vector<uint64_t> queued_cancels_;
  std::vector<std::string> queued_disconnects_;
  bool has_prune_ = false;
  std::unordered_set<std::string> prune_active_set_;

  // I/O thread owned state
  std::unordered_map<std::string, PeerConn> peers_;
  std::unordered_map<uint64_t, PendingRequest> inflight_;

  // Auth & quota config
  mutable std::mutex auth_mu_;
  std::string auth_token_;
  std::atomic<size_t> max_inflight_per_peer_{1024};
  void* ssl_ctx_ = nullptr;
  std::atomic<bool> tls_enabled_{false};

  // Stats
  std::atomic<uint64_t> active_connections_{0};
  std::atomic<uint64_t> inflight_count_{0};
  std::atomic<uint64_t> requests_sent_{0};
  std::atomic<uint64_t> requests_succeeded_{0};
  std::atomic<uint64_t> requests_failed_{0};
  std::atomic<uint64_t> requests_timed_out_{0};
  std::atomic<uint64_t> inflight_rejected_{0};
};

}  // namespace gemini_search
