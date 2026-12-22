extern "C" {
#include "valkeymodule.h"
}

#include <string>

#include "gemini_version.h"
#include "bitmap_commands.h"
#include "bitmap_simd.h"
#include "bitmap_type.h"

using namespace gemini_bitmap;

namespace {

ValkeyModuleCtx* g_info_query_ctx = nullptr;

struct ServerPersistenceSnapshot {
  bool valid = false;
  uint64_t rdb_saves = 0;
  uint64_t aof_rewrites = 0;
  uint64_t aof_rewrites_consecutive_failures = 0;
  std::string rdb_last_bgsave_status;
  std::string aof_last_bgrewrite_status;
};

ServerPersistenceSnapshot QueryServerPersistence() {
  ServerPersistenceSnapshot snap;
  if (!g_info_query_ctx || !ValkeyModule_GetServerInfo || !ValkeyModule_FreeServerInfo) {
    return snap;
  }
  ValkeyModuleServerInfoData* info = ValkeyModule_GetServerInfo(g_info_query_ctx, "persistence");
  if (!info) return snap;

  if (ValkeyModule_ServerInfoGetFieldUnsigned) {
    int err = 0;
    unsigned long long v = ValkeyModule_ServerInfoGetFieldUnsigned(info, "rdb_saves", &err);
    if (err == 0) {
      snap.rdb_saves = v;
      snap.valid = true;
    }
    err = 0;
    v = ValkeyModule_ServerInfoGetFieldUnsigned(info, "aof_rewrites", &err);
    if (err == 0) snap.aof_rewrites = v;
    err = 0;
    v = ValkeyModule_ServerInfoGetFieldUnsigned(info, "aof_rewrites_consecutive_failures", &err);
    if (err == 0) snap.aof_rewrites_consecutive_failures = v;
  }
  if (ValkeyModule_ServerInfoGetFieldC) {
    if (const char* s = ValkeyModule_ServerInfoGetFieldC(info, "rdb_last_bgsave_status")) {
      snap.rdb_last_bgsave_status = s;
    }
    if (const char* s = ValkeyModule_ServerInfoGetFieldC(info, "aof_last_bgrewrite_status")) {
      snap.aof_last_bgrewrite_status = s;
    }
  }
  ValkeyModule_FreeServerInfo(g_info_query_ctx, info);
  return snap;
}

}  // namespace

extern "C" int ValkeyModule_OnLoad(ValkeyModuleCtx* ctx, ValkeyModuleString** /*argv*/, int /*argc*/) {
  if (ValkeyModule_Init(ctx, "GeminiBitmap", GEMINI_MODULE_VERSION_NUM, VALKEYMODULE_APIVER_1) == VALKEYMODULE_ERR) {
    return VALKEYMODULE_ERR;
  }

  ValkeyModule_SetModuleOptions(ctx, VALKEYMODULE_OPTIONS_HANDLE_IO_ERRORS |
                                         VALKEYMODULE_OPTION_NO_IMPLICIT_SIGNAL_MODIFIED |
                                         VALKEYMODULE_OPTIONS_HANDLE_ATOMIC_SLOT_MIGRATION);

  if (ValkeyModule_RegisterNumericConfig(
          ctx, "aof-chunk-bytes", 65536, VALKEYMODULE_CONFIG_DEFAULT | VALKEYMODULE_CONFIG_MEMORY,
          4096, 16 * 1024 * 1024,
          [](const char*, void*) -> long long {
            return static_cast<long long>(GetBitmapConfig().aof_chunk_bytes.load(std::memory_order_relaxed));
          },
          [](const char*, long long val, void*, ValkeyModuleString**) -> int {
            GetBitmapConfig().aof_chunk_bytes.store(static_cast<size_t>(val), std::memory_order_relaxed);
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }
  if (ValkeyModule_RegisterBoolConfig(
          ctx, "auto-optimize-on-op", 0, VALKEYMODULE_CONFIG_DEFAULT,
          [](const char*, void*) -> int {
            return GetBitmapConfig().auto_optimize_on_op.load(std::memory_order_relaxed) ? 1 : 0;
          },
          [](const char*, int val, void*, ValkeyModuleString**) -> int {
            GetBitmapConfig().auto_optimize_on_op.store(val != 0, std::memory_order_relaxed);
            return VALKEYMODULE_OK;
          },
          nullptr, nullptr) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }
  if (ValkeyModule_LoadConfigs(ctx) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  ValkeyModuleTypeMethods tm = {};
  tm.version = VALKEYMODULE_TYPE_METHOD_VERSION;
  tm.rdb_load = RdbLoadBitmap;
  tm.rdb_save = RdbSaveBitmap;
  tm.aof_rewrite = AofRewriteBitmap;
  tm.free = FreeBitmap;
  tm.mem_usage2 = BitmapMemUsage2;
  tm.digest = DigestBitmap;
  tm.copy2 = CopyBitmap2;
  tm.free_effort2 = FreeEffortBitmap2;
  tm.defrag = DefragBitmap;

  BitmapModuleType = ValkeyModule_CreateDataType(ctx, kBitmapTypeName, kBitmapRdbEncVer, &tm);
  if (!BitmapModuleType) {
    ValkeyModule_Log(ctx, "warning", "Failed to register Bitmap data type '%s'", kBitmapTypeName);
    return VALKEYMODULE_ERR;
  }

  if (RegisterBitmapCommands(ctx) != VALKEYMODULE_OK) {
    ValkeyModule_Log(ctx, "warning", "Failed to register Bitmap commands");
    return VALKEYMODULE_ERR;
  }

  g_info_query_ctx = ValkeyModule_GetDetachedThreadSafeContext(ctx);

  ValkeyModule_RegisterInfoFunc(ctx, [](ValkeyModuleInfoCtx* ictx, int for_crash_report) {
    const auto& m = GetBitmapMetrics();
    ServerPersistenceSnapshot persist;
    if (!for_crash_report) {
      persist = QueryServerPersistence();
    }
    ValkeyModule_InfoAddSection(ictx, "info");
    ValkeyModule_InfoAddFieldCString(ictx, "version", GEMINI_MODULE_VERSION_STRING);
    ValkeyModule_InfoAddFieldCString(ictx, "git_sha", GEMINI_MODULE_GIT_SHA);
    ValkeyModule_InfoAddFieldCString(ictx, "type", kBitmapTypeName);
    ValkeyModule_InfoAddFieldLongLong(ictx, "rdb_version", kBitmapRdbEncVer);
    ValkeyModule_InfoAddFieldCString(ictx, "bit_width", "64-bit adaptive");
    ValkeyModule_InfoAddFieldCString(ictx, "simd_backend", BitmapSimdBackendName());
    ValkeyModule_InfoAddFieldULongLong(ictx, "ops_executed", m.ops_executed.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "opcards_executed", m.opcards_executed.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "optimizes_executed", m.optimizes_executed.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "imports_executed", m.imports_executed.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "exports_executed", m.exports_executed.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "loadchunks_executed", m.loadchunks_executed.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "rdb_loads", m.rdb_loads.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "rdb_saves", persist.valid ? persist.rdb_saves : 0);
    ValkeyModule_InfoAddFieldULongLong(ictx, "aof_rewrites", persist.valid ? persist.aof_rewrites : 0);
    if (persist.valid) {
      if (!persist.rdb_last_bgsave_status.empty()) {
        ValkeyModule_InfoAddFieldCString(ictx, "rdb_last_bgsave_status", persist.rdb_last_bgsave_status.c_str());
      }
      if (!persist.aof_last_bgrewrite_status.empty()) {
        ValkeyModule_InfoAddFieldCString(ictx, "aof_last_bgrewrite_status", persist.aof_last_bgrewrite_status.c_str());
      }
      ValkeyModule_InfoAddFieldULongLong(ictx, "aof_rewrites_consecutive_failures",
                                        persist.aof_rewrites_consecutive_failures);
    }
    ValkeyModule_InfoAddFieldULongLong(ictx, "rdb_keys_saved_in_process",
                                      m.rdb_keys_saved_in_process.load(std::memory_order_relaxed));
    ValkeyModule_InfoAddFieldULongLong(ictx, "aof_keys_rewritten_in_process",
                                      m.aof_keys_rewritten_in_process.load(std::memory_order_relaxed));
  });

  ValkeyModule_Log(ctx, "notice", "GeminiBitmap v%s loaded (type=%s, RDB=v%d, 64-bit adaptive Roaring, simd=%s)",
                  GEMINI_MODULE_VERSION_STRING, kBitmapTypeName, kBitmapRdbEncVer, BitmapSimdBackendName());
  return VALKEYMODULE_OK;
}

extern "C" int ValkeyModule_OnUnload(ValkeyModuleCtx* /*ctx*/) {
  if (g_info_query_ctx && ValkeyModule_FreeThreadSafeContext) {
    ValkeyModule_FreeThreadSafeContext(g_info_query_ctx);
    g_info_query_ctx = nullptr;
  }
  return VALKEYMODULE_OK;
}
