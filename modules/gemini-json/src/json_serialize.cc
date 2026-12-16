#include "json_serialize.h"
#include "json_simd.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstring>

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
  std::string& out;
  const SerializeOptions& opts;
  int depth = 0;
  size_t indent_len = 0;
  size_t newline_len = 0;
  size_t space_len = 0;
  bool compact = true;

  Writer(std::string& o, const SerializeOptions& op)
      : out(o),
        opts(op),
        indent_len(op.indent ? std::strlen(op.indent) : 0),
        newline_len(op.newline ? std::strlen(op.newline) : 0),
        space_len(op.space ? std::strlen(op.space) : 0),
        compact(indent_len == 0 && newline_len == 0 && space_len == 0) {}

  bool overflow = false;

  void Append(const char* data, size_t length) {
    if (overflow || length > opts.byte_limit - out.size()) {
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

  inline void WriteColon() {
    Push(':');
    if (space_len > 0) Append(opts.space, space_len);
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

  void WriteValue(const JsonValue* v, int document_depth = 0) {
    // Reply wrappers affect indentation only.
    if (!v || document_depth > kMaxJsonDepth) { Append("null", 4); return; }

    switch (v->Type()) {
      case JsonType::kNull:
        Append("null", 4);
        break;

      case JsonType::kBool:
        if (v->GetBool()) Append("true", 4);
        else Append("false", 5);
        break;

      case JsonType::kInteger: {
        char buf[32];
        if (v->IsUnsigned()) {
          auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), v->GetUnsigned());
          Append(buf, static_cast<size_t>(ptr - buf));
        } else {
          auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), v->GetInteger());
          Append(buf, static_cast<size_t>(ptr - buf));
        }
        break;
      }

      case JsonType::kNumber: {
        char buf[64];
        size_t len = FormatJsonDouble(v->GetNumber(), buf, sizeof(buf));
        Append(buf, len);
        break;
      }

      case JsonType::kString: {
        auto sv = v->GetString();
        WriteString(sv.data(), static_cast<uint32_t>(sv.size()));
        break;
      }

      case JsonType::kArray: {
        uint32_t len = v->ArrayLen();
        if (len == 0) { Append("[]", 2); break; }
        Push('[');
        depth++;
        if (v->IsIntArray()) {
          const int64_t* data = v->IntArrayData();
          char buf[32];
          for (uint32_t i = 0; i < len && !overflow; i++) {
            if (i > 0) Push(',');
            if (!compact) WriteIndent();
            auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), data[i]);
            Append(buf, static_cast<size_t>(ptr - buf));
          }
        } else if (v->IsDoubleArray()) {
          const double* data = v->DoubleArrayData();
          char buf[64];
          for (uint32_t i = 0; i < len && !overflow; i++) {
            if (i > 0) Push(',');
            if (!compact) WriteIndent();
            size_t n = FormatJsonDouble(data[i], buf, sizeof(buf));
            Append(buf, n);
          }
        } else {
          for (uint32_t i = 0; i < len && !overflow; i++) {
            if (i > 0) Push(',');
            if (!compact) WriteIndent();
            WriteValue(v->ArrayGet(i), document_depth + 1);
          }
        }
        depth--;
        if (!compact) WriteIndent();
        Push(']');
        break;
      }

      case JsonType::kObject: {
        uint32_t len = v->ObjectLen();
        if (len == 0) { Append("{}", 2); break; }
        Push('{');
        depth++;
        if (compact) {
          for (uint32_t i = 0; i < len && !overflow; i++) {
            if (i > 0) Push(',');
            std::string_view key = v->ObjectKeyAt(i);
            WriteString(key.data(), key.size());
            Push(':');
            WriteValue(v->ObjectValueAt(i), document_depth + 1);
          }
        } else {
          for (uint32_t i = 0; i < len && !overflow; i++) {
            if (i > 0) Push(',');
            WriteIndent();
            std::string_view key = v->ObjectKeyAt(i);
            WriteString(key.data(), key.size());
            WriteColon();
            WriteValue(v->ObjectValueAt(i), document_depth + 1);
          }
        }
        depth--;
        if (!compact) WriteIndent();
        Push('}');
        break;
      }
    }
  }

  void WriteArraySlice(const JsonValue* const* items, size_t count) {
    if (count == 0) { Append("[]", 2); return; }
    Push('[');
    depth++;
    for (size_t i = 0; i < count && !overflow; i++) {
      if (i > 0) Push(',');
      if (!compact) WriteIndent();
      WriteValue(items[i]);
    }
    depth--;
    if (!compact) WriteIndent();
    Push(']');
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
  std::string result;
  result.reserve(std::min(EstimateReserve(value), opts.byte_limit));
  Writer w{result, opts};
  w.WriteValue(value);
  if (w.overflow) result.clear();
  return result;
}

std::string JsonSerializeArray(const JsonValue* const* items, size_t count,
                               const SerializeOptions& opts) {
  std::string result;
  size_t est = 2;
  for (size_t i = 0; i < count && i < 16; i++) est += EstimateReserve(items[i]);
  if (count > 16) est = (est / 16) * count;
  result.reserve(std::min(est, opts.byte_limit));
  Writer w{result, opts};
  w.WriteArraySlice(items, count);
  if (w.overflow) result.clear();
  return result;
}

std::string JsonSerializeObjectOfArrays(const NamedMatchList* lists, size_t count,
                                        const SerializeOptions& opts) {
  std::string result;
  result.reserve(std::min(count * 64 + 16, opts.byte_limit));
  Writer w{result, opts};
  if (count == 0) {
    w.Append("{}", 2);
    if (w.overflow) result.clear();
    return result;
  }
  w.Push('{');
  w.depth++;
  for (size_t i = 0; i < count && !w.overflow; i++) {
    if (i > 0) w.Push(',');
    w.WriteIndent();
    w.WriteString(lists[i].name.data(), static_cast<uint32_t>(lists[i].name.size()));
    w.WriteColon();
    w.WriteArraySlice(lists[i].items, lists[i].count);
  }
  w.depth--;
  w.WriteIndent();
  w.Push('}');
  if (w.overflow) result.clear();
  return result;
}

std::string JsonSerializeObjectOfValues(const NamedValue* items, size_t count,
                                        const SerializeOptions& opts) {
  std::string result;
  result.reserve(std::min(count * 64 + 16, opts.byte_limit));
  Writer w{result, opts};
  if (count == 0) {
    w.Append("{}", 2);
    if (w.overflow) result.clear();
    return result;
  }
  w.Push('{');
  w.depth++;
  for (size_t i = 0; i < count && !w.overflow; i++) {
    if (i > 0) w.Push(',');
    w.WriteIndent();
    w.WriteString(items[i].name.data(), static_cast<uint32_t>(items[i].name.size()));
    w.WriteColon();
    w.WriteValue(items[i].value);
  }
  w.depth--;
  w.WriteIndent();
  w.Push('}');
  if (w.overflow) result.clear();
  return result;
}
