#include "json_serialize.h"
#include "json_simd.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstring>
#include <utility>

namespace {

// 0 = copy directly, non-zero = needs escaping:
// 1 = control char (\u00xx), otherwise the escape letter ('"', '\\', 'b', 'f', 'n', 'r', 't')
static constexpr uint8_t kEscapeTable[256] = {
  1,1,1,1,1,1,1,1, 'b','t','n',1,'f','r',1,1,
  1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1,
  0,0,'"',0,0,0,0,0, 0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0, 0,0,0,0,'\\',0,0,0,
  // rest are 0
};

static constexpr char kHexChars[16] = {
  '0','1','2','3','4','5','6','7','8','9','a','b','c','d','e','f'
};

struct Writer {
  std::string out;
  const SerializeOptions& opts;
  int depth = 0;
  size_t indent_len = 0;
  size_t newline_len = 0;
  size_t space_len = 0;
  const bool compact;
  // Each formatted number is copied before the next value is visited.
  char number[64];
  bool overflow = false;
  const size_t byte_limit;

  Writer(size_t reserve, const SerializeOptions& op)
      : opts(op),
        indent_len(op.indent ? std::strlen(op.indent) : 0),
        newline_len(op.newline ? std::strlen(op.newline) : 0),
        space_len(op.space ? std::strlen(op.space) : 0),
        compact(indent_len == 0 && newline_len == 0 && space_len == 0),
        byte_limit(op.byte_limit) {
    out.reserve(std::min(reserve, byte_limit));
  }

  std::string Finish() {
    if (overflow) out.clear();
    return std::move(out);
  }

  void Append(const char* data, size_t length) {
    if (overflow || length > byte_limit - out.size()) {
      overflow = true;
      return;
    }
    out.append(data, length);
  }

  void Push(char c) { Append(&c, 1); }

  inline void WriteIndent() {
    if (newline_len > 0) Append(opts.newline, newline_len);
    if (indent_len > 0) {
      for (int i = 0; i < depth; i++) Append(opts.indent, indent_len);
    }
  }

  void WriteString(const char* data, uint32_t len) {
    Push('"');
    const char* cur = data;
    const char* end = data + len;
    while (cur < end && !overflow) {
      const char* special = json_simd::FindNextEscapeInSerialize(cur, end);
      if (special > cur) {
        Append(cur, static_cast<size_t>(special - cur));
      }
      if (special >= end) break;

      auto c = static_cast<uint8_t>(*special);
      uint8_t esc = kEscapeTable[c];
      if (esc == 1) {
        char buf[6] = {'\\', 'u', '0', '0', kHexChars[c >> 4], kHexChars[c & 0x0F]};
        Append(buf, 6);
      } else {
        char buf[2] = {'\\', static_cast<char>(esc)};
        Append(buf, 2);
      }
      cur = special + 1;
    }
    Push('"');
  }

  template <typename Integer>
  void WriteInteger(Integer value) {
    const auto result = std::to_chars(number, number + sizeof(number), value);
    Append(number, static_cast<size_t>(result.ptr - number));
  }

  void WriteDouble(double value) {
    const size_t len = FormatJsonDouble(value, number, sizeof(number));
    Append(number, len);
  }

  void WriteKey(std::string_view key) {
    WriteString(key.data(), static_cast<uint32_t>(key.size()));
    Push(':');
    if (space_len > 0) Append(opts.space, space_len);
  }

  // Both document containers and reply wrappers contribute to indentation.
  // Only document children advance the depth checked in WriteValue.
  template <typename Count, typename WriteItem>
  void WriteContainer(const char (&delimiters)[3], Count count, WriteItem write_item) {
    if (count == 0) {
      Append(delimiters, 2);
      return;
    }
    const bool pretty = !compact;
    Push(delimiters[0]);
    ++depth;
    for (Count i = 0; i < count && !overflow; ++i) {
      if (i > 0) Push(',');
      if (pretty) WriteIndent();
      write_item(i);
    }
    --depth;
    if (pretty) WriteIndent();
    Push(delimiters[1]);
  }

  void WriteTypedArray(const JsonValue* v) {
    const uint32_t len = v->ArrayLen();
    // ArrayGet boxes typed arrays, so read their contiguous values directly.
    if (v->IsIntArray()) {
      const int64_t* data = v->IntArrayData();
      WriteContainer("[]", len, [&](uint32_t i) { WriteInteger(data[i]); });
    } else {
      const double* data = v->DoubleArrayData();
      WriteContainer("[]", len, [&](uint32_t i) { WriteDouble(data[i]); });
    }
  }

  void WriteValue(const JsonValue* v, int document_depth = 0) {
    if (!v || document_depth > kMaxJsonDepth) {
      Append("null", 4);
      return;
    }

    switch (v->Type()) {
      case JsonType::kNull:
        Append("null", 4);
        break;
      case JsonType::kBool:
        if (v->GetBool()) Append("true", 4);
        else Append("false", 5);
        break;
      case JsonType::kInteger:
        if (v->IsUnsigned())
          WriteInteger(v->GetUnsigned());
        else
          WriteInteger(v->GetInteger());
        break;
      case JsonType::kNumber:
        WriteDouble(v->GetNumber());
        break;
      case JsonType::kString: {
        auto sv = v->GetString();
        WriteString(sv.data(), static_cast<uint32_t>(sv.size()));
        break;
      }
      case JsonType::kArray:
        if (v->IsTypedArray()) {
          WriteTypedArray(v);
        } else {
          WriteContainer("[]", v->ArrayLen(), [&](uint32_t i) { WriteValue(v->ArrayGet(i), document_depth + 1); });
        }
        break;
      case JsonType::kObject:
        WriteContainer("{}", v->ObjectLen(), [&](uint32_t i) {
          WriteKey(v->ObjectKeyAt(i));
          WriteValue(v->ObjectValueAt(i), document_depth + 1);
        });
        break;
    }
  }

  void WriteArraySlice(const JsonValue* const* items, size_t count) {
    WriteContainer("[]", count, [&](size_t i) { WriteValue(items[i]); });
  }
};

static size_t EstimateReserve(const JsonValue* v, int depth = 0) {
  if (!v) return 4;
  switch (v->Type()) {
    case JsonType::kNull:
      return 4;
    case JsonType::kBool:
      return 5;
    case JsonType::kInteger:
      return 12;
    case JsonType::kNumber:
      return 16;
    case JsonType::kString:
      return v->GetString().size() + 2;
    case JsonType::kArray: {
      uint32_t len = v->ArrayLen();
      if (len == 0) return 2;
      if (v->IsIntArray()) return static_cast<size_t>(len) * 8 + 2;
      if (v->IsDoubleArray()) return static_cast<size_t>(len) * 14 + 2;
      if (depth >= 4) return static_cast<size_t>(len) * 16 + 2;
      uint32_t sample = len < 4 ? len : 4;
      size_t sum = 0;
      for (uint32_t i = 0; i < sample; i++) {
        sum += EstimateReserve(v->ArrayGet(i), depth + 1) + 1;
      }
      size_t avg = (sum + sample - 1) / sample;
      size_t est = static_cast<size_t>(len) * avg + 2;
      constexpr size_t kMaxPrealloc = 64ULL * 1024 * 1024;
      return est > kMaxPrealloc ? kMaxPrealloc : est;
    }
    case JsonType::kObject: {
      uint32_t len = v->ObjectLen();
      if (len == 0) return 2;
      if (depth >= 4) return static_cast<size_t>(len) * 24 + 2;
      uint32_t sample = len < 8 ? len : 8;
      size_t sum = 0;
      for (uint32_t i = 0; i < sample; i++) {
        sum += v->ObjectKeyAt(i).size() + 4 + EstimateReserve(v->ObjectValueAt(i), depth + 1);
      }
      size_t avg = (sum + sample - 1) / sample;
      size_t est = static_cast<size_t>(len) * avg + 2;
      constexpr size_t kMaxPrealloc = 64ULL * 1024 * 1024;
      return est > kMaxPrealloc ? kMaxPrealloc : est;
    }
  }
  return 16;
}

} // namespace

size_t FormatJsonDouble(double d, char* buf, size_t cap) {
  if (std::isinf(d) || std::isnan(d)) {
    std::memcpy(buf, "null", 4);
    return 4;
  }
  auto [ptr, ec] = std::to_chars(buf, buf + cap - 2, d);
  size_t len = static_cast<size_t>(ptr - buf);
  bool has_dot_or_exp = false;
  for (size_t i = 0; i < len; i++) {
    if (buf[i] == '.' || buf[i] == 'e' || buf[i] == 'E') {
      has_dot_or_exp = true;
      break;
    }
  }
  if (!has_dot_or_exp) {
    buf[len++] = '.';
    buf[len++] = '0';
  }
  return len;
}

std::string JsonSerialize(const JsonValue* value, const SerializeOptions& opts) {
  Writer w{EstimateReserve(value), opts};
  w.WriteValue(value);
  return w.Finish();
}

std::string JsonSerializeArray(const JsonValue* const* items, size_t count,
                               const SerializeOptions& opts) {
  size_t est = 2;
  for (size_t i = 0; i < count && i < 16; i++) est += EstimateReserve(items[i]);
  if (count > 16) est = (est / 16) * count;
  Writer w{est, opts};
  w.WriteArraySlice(items, count);
  return w.Finish();
}

std::string JsonSerializeObjectOfArrays(const NamedMatchList* lists, size_t count,
                                        const SerializeOptions& opts) {
  Writer w{count * 64 + 16, opts};
  w.WriteContainer("{}", count, [&](size_t i) {
    w.WriteKey(lists[i].name);
    w.WriteArraySlice(lists[i].items, lists[i].count);
  });
  return w.Finish();
}

std::string JsonSerializeObjectOfValues(const NamedValue* items, size_t count,
                                        const SerializeOptions& opts) {
  Writer w{count * 64 + 16, opts};
  w.WriteContainer("{}", count, [&](size_t i) {
    w.WriteKey(items[i].name);
    w.WriteValue(items[i].value);
  });
  return w.Finish();
}
