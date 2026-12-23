#pragma once

#ifndef VALKEYMODULE_API
#define VALKEYMODULE_API extern
#define _JSON_TYPE_API_DEFINED
#endif

extern "C" {
#include "valkeymodule.h"
}

#ifdef _JSON_TYPE_API_DEFINED
#undef VALKEYMODULE_API
#undef _JSON_TYPE_API_DEFINED
#endif

extern ValkeyModuleType* JsonModuleType;
extern ValkeyModuleType* JsonAlternateType;

// Compat mode: when true, use "ReJSON-RL" type name + JSON text RDB
// for cross-module migration with RedisJSON.
// Controlled by GeminiJSON.compat-mode at startup.
extern bool JsonCompatMode;

// Binary format (native): encver 2
// Text format (compat): encver 3. Type lookup precedes version dispatch,
// so both names must be registered to read mixed snapshots.
constexpr int kJsonEncVerBinary = 2;
constexpr int kJsonEncVerCompat = 3;

void* RdbLoadJson(ValkeyModuleIO* rdb, int encver);
void RdbSaveJson(ValkeyModuleIO* rdb, void* value);
void RdbSaveAlternateJson(ValkeyModuleIO* rdb, void* value);
void AofRewriteJson(ValkeyModuleIO* aof, ValkeyModuleString* key, void* value);
void FreeJson(void* value);
size_t JsonMemUsage(const void* value);
void DigestJson(ValkeyModuleDigest* digest, void* value);
void* CopyJson2(ValkeyModuleKeyOptCtx* ctx, const void* value);
size_t FreeEffortJson2(ValkeyModuleKeyOptCtx* ctx, const void* value);
int DefragJson(ValkeyModuleDefragCtx* ctx, ValkeyModuleString* key, void** value);
