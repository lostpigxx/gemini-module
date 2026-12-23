#pragma once

#include <cstddef>

struct ValkeyModuleCtx;
struct ValkeyModuleKey;
struct ValkeyModuleString;

// Private module API. Only Redis handles and bytes cross the shared-library
// boundary. The caller owns the returned string; OK with null means no match.
inline constexpr char kGeminiJsonReadPath[] = "GeminiJSON.ReadLocalPath.v1";
using GeminiJsonReadPath = int(ValkeyModuleCtx*, ValkeyModuleKey*, const char*, std::size_t,
                               ValkeyModuleString**);
