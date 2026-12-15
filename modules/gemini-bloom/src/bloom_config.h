#pragma once

#include <charconv>
#include <cstdint>
#include <cstdio>
#include <string>

#ifndef REDISMODULE_API
#define REDISMODULE_API extern
#define _BF_CFG_API_DEFINED
#endif

extern "C" {
#include "redismodule.h"
}

#ifdef _BF_CFG_API_DEFINED
#undef REDISMODULE_API
#undef _BF_CFG_API_DEFINED
#endif

struct BloomConfig {
  double defaultErrorRate = 0.01;
  uint64_t defaultCapacity = 100;
  unsigned defaultExpansion = 2;
};

extern BloomConfig g_bloomConfig;

inline std::string FormatDoubleRoundTrip(double v) {
  char buf[64];
  auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), v);
  if (ec == std::errc{}) return std::string(buf, static_cast<size_t>(ptr - buf));
  int n = std::snprintf(buf, sizeof(buf), "%.17g", v);
  return n > 0 ? std::string(buf, static_cast<size_t>(n)) : std::string("0");
}

int BloomConfigLoad(RedisModuleCtx* ctx, RedisModuleString** argv, int argc);
