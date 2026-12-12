#pragma once

// Include after the module's Redis API declarations. A user handle is valid
// only during the command callback and must never be passed to a worker.
#include <string_view>

namespace gemini {

class KeyAcl {
 public:
  explicit KeyAcl(RedisModuleCtx* ctx) : ctx_(ctx) {
    auto* name = RedisModule_GetCurrentUserName(ctx);
    if (name) {
      user_ = RedisModule_GetModuleUserFromUserName(name);
      RedisModule_FreeString(ctx, name);
    }
  }

  ~KeyAcl() {
    if (user_) RedisModule_FreeModuleUser(user_);
  }
  KeyAcl(const KeyAcl&) = delete;
  KeyAcl& operator=(const KeyAcl&) = delete;

  bool Allows(RedisModuleString* key, int flags) const {
    return user_ && RedisModule_ACLCheckKeyPermissions(user_, key, flags) == REDISMODULE_OK;
  }

  bool Allows(std::string_view name, int flags) const {
    auto* key = RedisModule_CreateString(ctx_, name.data(), name.size());
    bool allowed = Allows(key, flags);
    RedisModule_FreeString(ctx_, key);
    return allowed;
  }

  // Cluster DDL does not carry client credentials to the other shards. Only
  // accept an explicit global write grant in the user's root selector.
  bool CanWriteAllKeys() const {
    if (!user_) return false;
    auto* acl = RedisModule_GetModuleUserACLString(user_);
    if (!acl) return false;
    size_t len = 0;
    const char* data = RedisModule_StringPtrLen(acl, &len);
    std::string_view rules(data, len);
    bool allowed = false;
    while (!rules.empty()) {
      auto end = rules.find(' ');
      auto token = rules.substr(0, end);
      if (token.starts_with('(')) break;
      if (token == "~*" || token == "%W~*" || token == "%RW~*") {
        allowed = true;
        break;
      }
      if (end == std::string_view::npos) break;
      rules.remove_prefix(end + 1);
    }
    RedisModule_FreeString(nullptr, acl);
    return allowed;
  }

 private:
  RedisModuleCtx* ctx_;
  RedisModuleUser* user_ = nullptr;
};

}  // namespace gemini
