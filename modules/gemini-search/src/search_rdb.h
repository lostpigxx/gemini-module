#pragma once

#ifndef VALKEYMODULE_API
#define VALKEYMODULE_API extern
#define _SEARCH_RDB_API_DEFINED
#endif

extern "C" {
#include "valkeymodule.h"
}

#ifdef _SEARCH_RDB_API_DEFINED
#undef VALKEYMODULE_API
#undef _SEARCH_RDB_API_DEFINED
#endif

#include <cstdint>

constexpr int kSearchEncVer = 15;
constexpr uint64_t kSearchAuxEncVer = 6;

void AuxSaveSearch(ValkeyModuleIO* rdb, int when);
int AuxLoadSearch(ValkeyModuleIO* rdb, int encver, int when);
