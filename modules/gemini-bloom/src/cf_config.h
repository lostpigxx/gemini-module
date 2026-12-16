#pragma once

#include <cstdint>

struct CfConfig {
  uint32_t defaultBucketSize = 2;
  uint64_t defaultCapacity = 1024;
  uint32_t defaultMaxIterations = 20;
  uint32_t defaultExpansion = 1;
  uint32_t defaultMaxExpansions = 32;
};

extern CfConfig g_cfConfig;
