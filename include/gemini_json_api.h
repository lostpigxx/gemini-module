#pragma once

#include <cstddef>

struct RedisModuleCtx;
struct RedisModuleKey;
struct RedisModuleString;

// Private module API. Only Redis handles and bytes cross the shared-library
// boundary. The caller owns the returned string; OK with null means no match.
inline constexpr char kGeminiJsonReadPath[] = "GeminiJSON.ReadLocalPath.v1";
using GeminiJsonReadPath = int(RedisModuleCtx*, RedisModuleKey*, const char*, std::size_t,
                               RedisModuleString**);
