#pragma once

// Mock RedisModuleIO for unit-testing RDB serialization without a running
// Redis server.  Backs the standard Save*/Load* function-pointer API with
// a simple in-memory byte buffer.
//
// Usage:
//   MockRdbStream stream;
//   RedisModuleIO* rdb = stream.IO();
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

  // Treat the stream struct itself as RedisModuleIO* — the mock functions
  // receive it via the opaque pointer and static_cast back.
  RedisModuleIO* IO() { return reinterpret_cast<RedisModuleIO*>(this); }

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

static inline MockRdbStream* StreamOf(RedisModuleIO* io) {
  return reinterpret_cast<MockRdbStream*>(io);
}

// Mock RedisModuleDigest for unit-testing digest callbacks without a running
// Redis server. Accumulates raw bytes so tests can compare digests for
// equality/inequality; this does not replicate the real SHA1 mixing, only
// the accumulation-then-terminate call sequence a digest callback makes.
struct MockDigest {
  std::vector<uint8_t> bytes;
  bool ended = false;

  RedisModuleDigest* Handle() { return reinterpret_cast<RedisModuleDigest*>(this); }
};

static inline MockDigest* DigestOf(RedisModuleDigest* md) {
  return reinterpret_cast<MockDigest*>(md);
}

static void Mock_DigestAddStringBuffer(RedisModuleDigest* md, const char* ele, size_t len) {
  auto* d = DigestOf(md);
  auto* p = reinterpret_cast<const uint8_t*>(ele);
  d->bytes.insert(d->bytes.end(), p, p + len);
}

static void Mock_DigestAddLongLong(RedisModuleDigest* md, long long ele) {
  auto* d = DigestOf(md);
  auto* p = reinterpret_cast<const uint8_t*>(&ele);
  d->bytes.insert(d->bytes.end(), p, p + sizeof(ele));
}

static void Mock_DigestEndSequence(RedisModuleDigest* md) {
  DigestOf(md)->ended = true;
}

// Mock RedisModule_DefragAlloc that actually relocates memory (rather than a
// no-op stub), so tests can verify defrag callbacks correctly update
// pointers and preserve data, not just that they compile. Always relocates.
static void* Mock_DefragAlloc(RedisModuleDefragCtx* ctx, void* ptr) {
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

static void Mock_SaveUnsigned(RedisModuleIO* io, uint64_t v) {
  StreamOf(io)->WriteBytes(&v, sizeof(v));
}

static uint64_t Mock_LoadUnsigned(RedisModuleIO* io) {
  uint64_t v = 0;
  StreamOf(io)->ReadBytes(&v, sizeof(v));
  return v;
}

static void Mock_SaveSigned(RedisModuleIO* io, int64_t v) {
  StreamOf(io)->WriteBytes(&v, sizeof(v));
}

static int64_t Mock_LoadSigned(RedisModuleIO* io) {
  int64_t v = 0;
  StreamOf(io)->ReadBytes(&v, sizeof(v));
  return v;
}

static void Mock_SaveDouble(RedisModuleIO* io, double v) {
  StreamOf(io)->WriteBytes(&v, sizeof(v));
}

static double Mock_LoadDouble(RedisModuleIO* io) {
  double v = 0.0;
  StreamOf(io)->ReadBytes(&v, sizeof(v));
  return v;
}

static void Mock_SaveStringBuffer(RedisModuleIO* io, const char* str, size_t len) {
  // length-prefixed: write len as uint64, then raw bytes
  uint64_t n = len;
  StreamOf(io)->WriteBytes(&n, sizeof(n));
  StreamOf(io)->WriteBytes(str, len);
}

static char* Mock_LoadStringBuffer(RedisModuleIO* io, size_t* lenptr) {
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

static int Mock_IsIOError(RedisModuleIO* io) {
  return StreamOf(io)->error ? 1 : 0;
}

static void Mock_Free(void* ptr) {
  std::free(ptr);
}

// Mock AOF stream for unit-testing aof_rewrite callbacks (e.g. RedisModule_EmitAOF).
struct MockAofCommand {
  std::string cmdname;
  std::vector<std::string> args;
};

struct MockAofStream {
  std::vector<MockAofCommand> commands;
  RedisModuleIO* IO() { return reinterpret_cast<RedisModuleIO*>(this); }
};

static void Mock_EmitAOFStream(RedisModuleIO* io, const char* cmdname, const char* fmt, ...) {
  auto* stream = reinterpret_cast<MockAofStream*>(io);
  MockAofCommand cmd;
  cmd.cmdname = cmdname ? cmdname : "";
  va_list ap;
  va_start(ap, fmt);
  for (const char* p = fmt; p && *p; ++p) {
    if (*p == 's') {
      // RedisModuleString* (opaque in unit tests; record placeholder or C-string if castable)
      (void)va_arg(ap, RedisModuleString*);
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
// to wire up the function pointers that redismodule.h declares as extern.
static inline void InstallMockRedisModuleIO() {
  RedisModule_SaveUnsigned    = Mock_SaveUnsigned;
  RedisModule_LoadUnsigned    = Mock_LoadUnsigned;
  RedisModule_SaveSigned      = Mock_SaveSigned;
  RedisModule_LoadSigned      = Mock_LoadSigned;
  RedisModule_SaveDouble      = Mock_SaveDouble;
  RedisModule_LoadDouble      = Mock_LoadDouble;
  RedisModule_SaveStringBuffer = Mock_SaveStringBuffer;
  RedisModule_LoadStringBuffer = Mock_LoadStringBuffer;
  RedisModule_Free            = Mock_Free;
  RedisModule_IsIOError       = Mock_IsIOError;
  RedisModule_DigestAddStringBuffer = Mock_DigestAddStringBuffer;
  RedisModule_DigestAddLongLong     = Mock_DigestAddLongLong;
  RedisModule_DigestEndSequence     = Mock_DigestEndSequence;
  RedisModule_DefragAlloc          = Mock_DefragAlloc;
  RedisModule_EmitAOF              = Mock_EmitAOFStream;
}
