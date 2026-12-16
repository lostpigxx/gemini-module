#pragma once

#include "json_value.h"
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

struct SerializeOptions {
  const char* indent = nullptr;
  const char* newline = nullptr;
  const char* space = nullptr;
  bool noescape = false;
  size_t byte_limit = SIZE_MAX;  // Empty result signals overflow.
};

struct NamedMatchList {
  std::string_view name;
  const JsonValue* const* items = nullptr;
  size_t count = 0;
};

struct NamedValue {
  std::string_view name;
  const JsonValue* value = nullptr;
};

std::string JsonSerialize(const JsonValue* value, const SerializeOptions& opts = {});

// Format a JSON floating-point number into buf (requires cap >= 64), appending
// ".0" when the shortest representation has no decimal point or exponent so
// floating-point type fidelity is preserved on round-trip. Returns bytes written.
size_t FormatJsonDouble(double d, char* buf, size_t cap);

// Zero-copy streaming serialization of a JSON array of existing JsonValue*
// pointers (avoids cloning matched subtrees in JSON.GET / JSON.MGET).
std::string JsonSerializeArray(const JsonValue* const* items, size_t count,
                               const SerializeOptions& opts = {});

// Zero-copy streaming serialization of { path: [matches...], ... } for multi-path JSON.GET.
std::string JsonSerializeObjectOfArrays(const NamedMatchList* lists, size_t count,
                                        const SerializeOptions& opts = {});

// Zero-copy streaming serialization of { path: value, ... } for all-legacy multi-path JSON.GET.
std::string JsonSerializeObjectOfValues(const NamedValue* items, size_t count,
                                        const SerializeOptions& opts = {});
