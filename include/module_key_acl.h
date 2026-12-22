#pragma once

// Include after the module's Redis API declarations. A user handle is valid
// only during the command callback and must never be passed to a worker.
#include <string_view>

namespace gemini {

class KeyAcl {
 public:
  explicit KeyAcl(ValkeyModuleCtx* ctx) : ctx_(ctx) {
    auto* name = ValkeyModule_GetCurrentUserName(ctx);
    if (name) {
      user_ = ValkeyModule_GetModuleUserFromUserName(name);
      ValkeyModule_FreeString(ctx, name);
    }
  }

  ~KeyAcl() {
    if (user_) ValkeyModule_FreeModuleUser(user_);
  }
  KeyAcl(const KeyAcl&) = delete;
  KeyAcl& operator=(const KeyAcl&) = delete;

  bool Allows(ValkeyModuleString* key, int flags) const {
    return user_ && ValkeyModule_ACLCheckKeyPermissions(user_, key, flags) == VALKEYMODULE_OK;
  }

  bool Allows(std::string_view name, int flags) const {
    auto* key = ValkeyModule_CreateString(ctx_, name.data(), name.size());
    bool allowed = Allows(key, flags);
    ValkeyModule_FreeString(ctx_, key);
    return allowed;
  }

  // Dynamic deletes have no native key positions. A separate key check cannot
  // establish which selector granted the command, so require a single selector.
  // Remote shards additionally require an unconditional write grant.
  bool AllowsDynamicDelete(bool cluster) const {
    if (!user_) return false;
    auto* acl = ValkeyModule_GetModuleUserACLString(user_);
    if (!acl) return false;
    size_t len = 0;
    const char* data = ValkeyModule_StringPtrLen(acl, &len);
    std::string_view rules(data, len);
    bool allowed = !cluster;
    while (!rules.empty()) {
      auto end = rules.find(' ');
      auto token = rules.substr(0, end);
      if (token.starts_with('(')) {
        allowed = false;
        break;
      }
      if (token == "~*" || token == "%W~*" || token == "%RW~*") {
        allowed = true;
      }
      if (end == std::string_view::npos) break;
      rules.remove_prefix(end + 1);
    }
    ValkeyModule_FreeString(nullptr, acl);
    return allowed;
  }

 private:
  ValkeyModuleCtx* ctx_;
  ValkeyModuleUser* user_ = nullptr;
};

}  // namespace gemini
