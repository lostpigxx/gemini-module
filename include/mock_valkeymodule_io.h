#pragma once

// Mock ValkeyModuleIO for unit-testing RDB serialization without a running
// Redis server.  Backs the standard Save*/Load* function-pointer API with
// a simple in-memory byte buffer.
//
// Usage:
//   MockRdbStream stream;
//   ValkeyModuleIO* rdb = stream.IO();
//   RdbSaveXxx(rdb, value);        // writes into buffer
//   stream.Rewind();
//   void* loaded = RdbLoadXxx(rdb, encver);  // reads back

#include <cstdarg>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#ifdef __APPLE__
#include <malloc/malloc.h>
#define MOCK_MALLOC_SIZE(p) malloc_size(p)
#else
#include <malloc.h>
#define MOCK_MALLOC_SIZE(p) malloc_usable_size(p)
#endif

struct MockRdbStream {
  std::vector<uint8_t> buf;
  size_t read_pos = 0;
  bool error = false;

  // Treat the stream struct itself as ValkeyModuleIO* — the mock functions
  // receive it via the opaque pointer and static_cast back.
  ValkeyModuleIO* IO() { return reinterpret_cast<ValkeyModuleIO*>(this); }

  void Rewind() { read_pos = 0; error = false; }
  void Clear()  { buf.clear(); read_pos = 0; error = false; }

  // --- write helpers ---
  void WriteBytes(const void* data, size_t len) {
    auto* p = static_cast<const uint8_t*>(data);
    buf.insert(buf.end(), p, p + len);
  }

  // --- read helpers ---
  bool ReadBytes(void* dst, size_t len) {
    if (read_pos + len > buf.size()) { error = true; return false; }
    std::memcpy(dst, buf.data() + read_pos, len);
    read_pos += len;
    return true;
  }
};

static inline MockRdbStream* StreamOf(ValkeyModuleIO* io) {
  return reinterpret_cast<MockRdbStream*>(io);
}

// Mock ValkeyModuleDigest for unit-testing digest callbacks without a running
// Redis server. Accumulates raw bytes so tests can compare digests for
// equality/inequality; this does not replicate the real SHA1 mixing, only
// the accumulation-then-terminate call sequence a digest callback makes.
struct MockDigest {
  std::vector<uint8_t> bytes;
  bool ended = false;

  ValkeyModuleDigest* Handle() { return reinterpret_cast<ValkeyModuleDigest*>(this); }
};

static inline MockDigest* DigestOf(ValkeyModuleDigest* md) {
  return reinterpret_cast<MockDigest*>(md);
}

static void Mock_DigestAddStringBuffer(ValkeyModuleDigest* md, const char* ele, size_t len) {
  auto* d = DigestOf(md);
  auto* p = reinterpret_cast<const uint8_t*>(ele);
  d->bytes.insert(d->bytes.end(), p, p + len);
}

static void Mock_DigestAddLongLong(ValkeyModuleDigest* md, long long ele) {
  auto* d = DigestOf(md);
  auto* p = reinterpret_cast<const uint8_t*>(&ele);
  d->bytes.insert(d->bytes.end(), p, p + sizeof(ele));
}

static void Mock_DigestEndSequence(ValkeyModuleDigest* md) {
  DigestOf(md)->ended = true;
}

// Mock ValkeyModule_DefragAlloc that actually relocates memory (rather than a
// no-op stub), so tests can verify defrag callbacks correctly update
// pointers and preserve data, not just that they compile. Always relocates.
static void* Mock_DefragAlloc(ValkeyModuleDefragCtx* ctx, void* ptr) {
  (void)ctx;
  if (!ptr) return nullptr;
  size_t len = MOCK_MALLOC_SIZE(ptr);
  void* newPtr = std::malloc(len);
  if (!newPtr) return nullptr;
  std::memcpy(newPtr, ptr, len);
  std::free(ptr);
  return newPtr;
}

// --- Mock implementations of Redis Module IO API ---

static void Mock_SaveUnsigned(ValkeyModuleIO* io, uint64_t v) {
  StreamOf(io)->WriteBytes(&v, sizeof(v));
}

static uint64_t Mock_LoadUnsigned(ValkeyModuleIO* io) {
  uint64_t v = 0;
  StreamOf(io)->ReadBytes(&v, sizeof(v));
  return v;
}

static void Mock_SaveSigned(ValkeyModuleIO* io, int64_t v) {
  StreamOf(io)->WriteBytes(&v, sizeof(v));
}

static int64_t Mock_LoadSigned(ValkeyModuleIO* io) {
  int64_t v = 0;
  StreamOf(io)->ReadBytes(&v, sizeof(v));
  return v;
}

static void Mock_SaveDouble(ValkeyModuleIO* io, double v) {
  StreamOf(io)->WriteBytes(&v, sizeof(v));
}

static double Mock_LoadDouble(ValkeyModuleIO* io) {
  double v = 0.0;
  StreamOf(io)->ReadBytes(&v, sizeof(v));
  return v;
}

static void Mock_SaveStringBuffer(ValkeyModuleIO* io, const char* str, size_t len) {
  // length-prefixed: write len as uint64, then raw bytes
  uint64_t n = len;
  StreamOf(io)->WriteBytes(&n, sizeof(n));
  StreamOf(io)->WriteBytes(str, len);
}

static char* Mock_LoadStringBuffer(ValkeyModuleIO* io, size_t* lenptr) {
  auto* s = StreamOf(io);
  uint64_t n = 0;
  s->ReadBytes(&n, sizeof(n));
  if (s->error || n > s->buf.size() - s->read_pos) {
    s->error = true;
    if (lenptr) *lenptr = 0;
    return nullptr;
  }
  if (lenptr) *lenptr = static_cast<size_t>(n);
  // Allocate with malloc — matches Mock_Free below and the TESTING alloc path
  auto* buf = static_cast<char*>(std::malloc(static_cast<size_t>(n) + 1));
  if (buf) {
    s->ReadBytes(buf, static_cast<size_t>(n));
    buf[n] = '\0';
  }
  return buf;
}

static int Mock_IsIOError(ValkeyModuleIO* io) {
  return StreamOf(io)->error ? 1 : 0;
}

static void Mock_Free(void* ptr) {
  std::free(ptr);
}

// Mock AOF stream for unit-testing aof_rewrite callbacks (e.g. ValkeyModule_EmitAOF).
struct MockAofCommand {
  std::string cmdname;
  std::vector<std::string> args;
};

struct MockAofStream {
  std::vector<MockAofCommand> commands;
  ValkeyModuleIO* IO() { return reinterpret_cast<ValkeyModuleIO*>(this); }
};

static void Mock_EmitAOFStream(ValkeyModuleIO* io, const char* cmdname, const char* fmt, ...) {
  auto* stream = reinterpret_cast<MockAofStream*>(io);
  MockAofCommand cmd;
  cmd.cmdname = cmdname ? cmdname : "";
  va_list ap;
  va_start(ap, fmt);
  for (const char* p = fmt; p && *p; ++p) {
    if (*p == 's') {
      // ValkeyModuleString* (opaque in unit tests; record placeholder or C-string if castable)
      (void)va_arg(ap, ValkeyModuleString*);
      cmd.args.emplace_back("<key>");
    } else if (*p == 'c') {
      const char* s = va_arg(ap, const char*);
      cmd.args.emplace_back(s ? s : "");
    } else if (*p == 'b') {
      const char* buf = va_arg(ap, const char*);
      size_t len = va_arg(ap, size_t);
      cmd.args.emplace_back(buf ? buf : "", len);
    } else if (*p == 'l') {
      long long v = va_arg(ap, long long);
      cmd.args.emplace_back(std::to_string(v));
    } else if (*p == 'd') {
      double v = va_arg(ap, double);
      cmd.args.emplace_back(std::to_string(v));
    }
  }
  va_end(ap);
  stream->commands.push_back(std::move(cmd));
}

// Call this once at the start of each test binary (or in a global fixture)
// to wire up the function pointers that valkeymodule.h declares as extern.
static inline void InstallMockValkeyModuleIO() {
  ValkeyModule_SaveUnsigned    = Mock_SaveUnsigned;
  ValkeyModule_LoadUnsigned    = Mock_LoadUnsigned;
  ValkeyModule_SaveSigned      = Mock_SaveSigned;
  ValkeyModule_LoadSigned      = Mock_LoadSigned;
  ValkeyModule_SaveDouble      = Mock_SaveDouble;
  ValkeyModule_LoadDouble      = Mock_LoadDouble;
  ValkeyModule_SaveStringBuffer = Mock_SaveStringBuffer;
  ValkeyModule_LoadStringBuffer = Mock_LoadStringBuffer;
  ValkeyModule_Free            = Mock_Free;
  ValkeyModule_IsIOError       = Mock_IsIOError;
  ValkeyModule_DigestAddStringBuffer = Mock_DigestAddStringBuffer;
  ValkeyModule_DigestAddLongLong     = Mock_DigestAddLongLong;
  ValkeyModule_DigestEndSequence     = Mock_DigestEndSequence;
  ValkeyModule_DefragAlloc          = Mock_DefragAlloc;
  ValkeyModule_EmitAOF              = Mock_EmitAOFStream;
}
