#include "json_path.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <list>
#include <unordered_map>
#include <unordered_set>
#include <utility>

constexpr size_t kMaxRegexInputLen = 65536;
constexpr size_t kMaxNfaStates = 4096;

static std::atomic<size_t> regex_bytes{0};
static std::atomic<size_t> regex_count{0};

size_t JsonRegexBytesEstimate() { return regex_bytes.load(std::memory_order_relaxed); }
size_t JsonRegexCount() { return regex_count.load(std::memory_order_relaxed); }

namespace {

uint32_t DecodeUtf8(std::string_view s, size_t& pos) {
  unsigned char b0 = static_cast<unsigned char>(s[pos]);
  if (b0 < 0x80) {
    pos += 1;
    return b0;
  }
  if ((b0 & 0xE0) == 0xC0 && pos + 1 < s.size()) {
    unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
    if ((b1 & 0xC0) == 0x80) {
      uint32_t cp = (static_cast<uint32_t>(b0 & 0x1Fu) << 6) | static_cast<uint32_t>(b1 & 0x3Fu);
      if (cp >= 0x80) {
        pos += 2;
        return cp;
      }
    }
  } else if ((b0 & 0xF0) == 0xE0 && pos + 2 < s.size()) {
    unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
    unsigned char b2 = static_cast<unsigned char>(s[pos + 2]);
    if ((b1 & 0xC0) == 0x80 && (b2 & 0xC0) == 0x80) {
      uint32_t cp = (static_cast<uint32_t>(b0 & 0x0Fu) << 12) |
                    (static_cast<uint32_t>(b1 & 0x3Fu) << 6) |
                    static_cast<uint32_t>(b2 & 0x3Fu);
      if (cp >= 0x800 && !(cp >= 0xD800 && cp <= 0xDFFF)) {
        pos += 3;
        return cp;
      }
    }
  } else if ((b0 & 0xF8) == 0xF0 && pos + 3 < s.size()) {
    unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
    unsigned char b2 = static_cast<unsigned char>(s[pos + 2]);
    unsigned char b3 = static_cast<unsigned char>(s[pos + 3]);
    if ((b1 & 0xC0) == 0x80 && (b2 & 0xC0) == 0x80 && (b3 & 0xC0) == 0x80) {
      uint32_t cp = (static_cast<uint32_t>(b0 & 0x07u) << 18) |
                    (static_cast<uint32_t>(b1 & 0x3Fu) << 12) |
                    (static_cast<uint32_t>(b2 & 0x3Fu) << 6) |
                    static_cast<uint32_t>(b3 & 0x3Fu);
      if (cp >= 0x10000 && cp <= 0x10FFFF) {
        pos += 4;
        return cp;
      }
    }
  }
  pos += 1;
  return 0x110000u + b0;
}

inline uint32_t FoldAscii(uint32_t cp, bool icase) {
  if (icase && cp >= 'A' && cp <= 'Z') return cp + ('a' - 'A');
  return cp;
}

struct RegexCharClass {
  std::array<uint64_t, 4> ascii = {0, 0, 0, 0};
  std::vector<std::pair<uint32_t, uint32_t>> ranges;
  bool negated = false;

  void SetAscii(uint32_t cp) {
    ascii[cp >> 6] |= (1ULL << (cp & 63));
  }

  void AddChar(uint32_t cp, bool icase) {
    if (cp < 256) {
      SetAscii(cp);
      if (icase) {
        if (cp >= 'A' && cp <= 'Z') SetAscii(cp + ('a' - 'A'));
        else if (cp >= 'a' && cp <= 'z') SetAscii(cp - ('a' - 'A'));
      }
    } else {
      ranges.emplace_back(cp, cp);
    }
  }

  void AddRange(uint32_t lo, uint32_t hi, bool icase) {
    if (lo > hi) return;
    if (hi < 256) {
      for (uint32_t c = lo; c <= hi; ++c) AddChar(c, icase);
    } else if (lo < 256) {
      for (uint32_t c = lo; c < 256; ++c) AddChar(c, icase);
      ranges.emplace_back(256u, hi);
    } else {
      ranges.emplace_back(lo, hi);
    }
  }

  bool AddPosix(std::string_view name, bool icase) {
    auto add_pred = [&](auto pred) {
      for (uint32_t c = 0; c < 128; ++c) {
        if (pred(static_cast<unsigned char>(c))) AddChar(c, icase);
      }
    };
    if (name == "digit") { add_pred([](unsigned char c) { return std::isdigit(c) != 0; }); return true; }
    if (name == "alpha") { add_pred([](unsigned char c) { return std::isalpha(c) != 0; }); return true; }
    if (name == "alnum") { add_pred([](unsigned char c) { return std::isalnum(c) != 0; }); return true; }
    if (name == "space") { add_pred([](unsigned char c) { return std::isspace(c) != 0; }); return true; }
    if (name == "blank") { AddChar(' ', false); AddChar('\t', false); return true; }
    if (name == "lower") { add_pred([](unsigned char c) { return std::islower(c) != 0; }); return true; }
    if (name == "upper") { add_pred([](unsigned char c) { return std::isupper(c) != 0; }); return true; }
    if (name == "xdigit") { add_pred([](unsigned char c) { return std::isxdigit(c) != 0; }); return true; }
    if (name == "punct") { add_pred([](unsigned char c) { return std::ispunct(c) != 0; }); return true; }
    if (name == "print") { add_pred([](unsigned char c) { return std::isprint(c) != 0; }); return true; }
    if (name == "graph") { add_pred([](unsigned char c) { return std::isgraph(c) != 0; }); return true; }
    if (name == "cntrl") { add_pred([](unsigned char c) { return std::iscntrl(c) != 0; }); return true; }
    return false;
  }

  void AddShorthand(char c) {
    switch (c) {
      case 'd': AddRange('0', '9', false); break;
      case 'w':
        AddRange('0', '9', false);
        AddRange('A', 'Z', false);
        AddRange('a', 'z', false);
        AddChar('_', false);
        break;
      case 's':
        AddChar(' ', false); AddChar('\t', false); AddChar('\n', false);
        AddChar('\r', false); AddChar('\f', false); AddChar('\v', false);
        break;
      default: break;
    }
  }

  bool Matches(uint32_t cp) const {
    bool hit = false;
    if (cp < 256) {
      hit = (ascii[cp >> 6] & (1ULL << (cp & 63))) != 0;
    } else {
      for (const auto& [lo, hi] : ranges) {
        if (cp >= lo && cp <= hi) { hit = true; break; }
      }
    }
    return negated ? !hit : hit;
  }
};

struct NfaState {
  enum class Op : uint8_t { kChar, kAny, kAnyNoCrLf, kClass, kSplit, kAnchorStart, kAnchorEnd, kMatch };
  Op op = Op::kSplit;
  uint32_t ch = 0;
  int out1 = -1;
  int out2 = -1;
  int class_idx = -1;
};

}  // namespace

struct CompiledRegex {
  size_t bytes = 0;
  std::vector<NfaState> states;
  std::vector<RegexCharClass> classes;
  int start = -1;
  bool anchor_full = false;
  bool icase = false;
  bool valid = false;

  CompiledRegex() = default;
  CompiledRegex(const CompiledRegex&) = delete;
  CompiledRegex& operator=(const CompiledRegex&) = delete;
  ~CompiledRegex() {
    if (valid) {
      regex_bytes.fetch_sub(bytes, std::memory_order_relaxed);
      regex_count.fetch_sub(1, std::memory_order_relaxed);
    }
  }

  bool Match(std::string_view sv) const {
    if (!valid || start < 0 || sv.size() > kMaxRegexInputLen) return false;
    const size_t nstates = states.size();
    if (nstates == 0) return false;

    std::array<int, 512> cur_stack{}, next_stack{}, estack_buf{};
    std::array<uint32_t, 512> seen_stack{};
    std::vector<int> cur_heap, next_heap, estack_heap;
    std::vector<uint32_t> seen_heap;

    int* cur = cur_stack.data();
    int* next = next_stack.data();
    int* estack = estack_buf.data();
    uint32_t* seen = seen_stack.data();
    if (nstates > cur_stack.size()) {
      cur_heap.resize(nstates);
      next_heap.resize(nstates);
      estack_heap.resize(nstates);
      seen_heap.assign(nstates, 0);
      cur = cur_heap.data();
      next = next_heap.data();
      estack = estack_heap.data();
      seen = seen_heap.data();
    }

    const size_t len = sv.size();
    uint32_t gen = 1;
    size_t cur_len = 0;
    size_t next_len = 0;

    auto add_state = [&](int s, size_t pos, int* dst, size_t& dst_len, uint32_t g) {
      if (s < 0) return;
      size_t sp = 0;
      estack[sp++] = s;
      while (sp > 0) {
        int id = estack[--sp];
        if (id < 0 || seen[id] == g) continue;
        seen[id] = g;
        const NfaState& st = states[id];
        switch (st.op) {
          case NfaState::Op::kSplit:
            if (st.out2 >= 0) estack[sp++] = st.out2;
            if (st.out1 >= 0) estack[sp++] = st.out1;
            break;
          case NfaState::Op::kAnchorStart:
            if (pos == 0 && st.out1 >= 0) estack[sp++] = st.out1;
            break;
          case NfaState::Op::kAnchorEnd:
            if (pos == len && st.out1 >= 0) estack[sp++] = st.out1;
            break;
          default:
            dst[dst_len++] = id;
            break;
        }
      }
    };

    if (anchor_full) {
      add_state(start, 0, cur, cur_len, gen);
    }

    size_t pos = 0;
    while (true) {
      if (!anchor_full) {
        add_state(start, pos, cur, cur_len, gen);
      }
      for (size_t i = 0; i < cur_len; ++i) {
        if (states[cur[i]].op == NfaState::Op::kMatch) {
          if (!anchor_full || pos == len) return true;
        }
      }
      if (pos >= len) break;

      uint32_t cp = DecodeUtf8(sv, pos);
      uint32_t folded = FoldAscii(cp, icase);
      if (++gen == 0) {
        std::memset(seen, 0, nstates * sizeof(uint32_t));
        gen = 1;
      }
      next_len = 0;
      for (size_t i = 0; i < cur_len; ++i) {
        const NfaState& st = states[cur[i]];
        bool matched = false;
        if (st.op == NfaState::Op::kChar) {
          matched = (folded == st.ch);
        } else if (st.op == NfaState::Op::kAny) {
          matched = true;
        } else if (st.op == NfaState::Op::kAnyNoCrLf) {
          // RFC 9485 Section 5.3: I-Regexp '.' matches any char except LF (U+000A) and CR (U+000D).
          matched = (cp != '\n' && cp != '\r');
        } else if (st.op == NfaState::Op::kClass) {
          matched = classes[st.class_idx].Matches(cp);
        }
        if (matched) {
          add_state(st.out1, pos, next, next_len, gen);
        }
      }
      std::swap(cur, next);
      cur_len = next_len;
      if (anchor_full && cur_len == 0) return false;
    }
    return false;
  }
};

namespace {

constexpr size_t kMaxRegexPatternLen = 512;
constexpr int kMaxFilterParenDepth = 32;
constexpr size_t kMaxPathLen = 65536;
constexpr size_t kMaxPathSegments = 128;
constexpr size_t kMaxUnionMembers = 1024;
constexpr size_t kMaxFilterNodes = 1024;
constexpr size_t kMaxCacheablePathLen = 4096;

struct PathParser {
  const char* pos;
  const char* end;
  const char* error = nullptr;
  size_t regexes = 0;

  bool HasMore() const { return pos < end; }
  char Peek() const { return *pos; }
  char Advance() { return *pos++; }

  bool ParseInt(int32_t& out) {
    if (!HasMore()) return false;
    const char* start = pos;
    bool neg = false;
    if (*pos == '-') { neg = true; pos++; }
    if (!HasMore() || *pos < '0' || *pos > '9') { pos = start; return false; }
    int64_t val = 0;
    while (HasMore() && *pos >= '0' && *pos <= '9') {
      val = val * 10 + (*pos - '0');
      if (val > static_cast<int64_t>(INT32_MAX) + 1) {
        pos = start;
        return false;
      }
      pos++;
    }
    if (neg) val = -val;
    if (val < INT32_MIN || val > INT32_MAX) { pos = start; return false; }
    out = static_cast<int32_t>(val);
    return true;
  }

  void SkipSpaces() {
    while (HasMore() && (*pos == ' ' || *pos == '\t' || *pos == '\n' || *pos == '\r')) pos++;
  }

  bool ParseNumberLiteral(FilterValue& out) {
    if (!HasMore()) return false;
    const char* start = pos;
    const char* p = pos;
    bool neg = false;
    if (p < end && *p == '-') { neg = true; p++; }
    if (p >= end || *p < '0' || *p > '9') return false;
    const char* digits_start = p;
    while (p < end && *p >= '0' && *p <= '9') p++;
    const char* digits_end = p;

    bool is_float = false;
    if (p < end && *p == '.') {
      is_float = true;
      p++;
      if (p >= end || *p < '0' || *p > '9') return false;
      while (p < end && *p >= '0' && *p <= '9') p++;
    }
    if (p < end && (*p == 'e' || *p == 'E')) {
      is_float = true;
      p++;
      if (p < end && (*p == '+' || *p == '-')) p++;
      if (p >= end || *p < '0' || *p > '9') return false;
      while (p < end && *p >= '0' && *p <= '9') p++;
    }

    if (!is_float) {
      uint64_t acc = 0;
      bool overflow = false;
      for (const char* d = digits_start; d < digits_end; d++) {
        uint64_t digit = static_cast<uint64_t>(*d - '0');
        if (acc > (UINT64_MAX - digit) / 10) {
          overflow = true;
          break;
        }
        acc = acc * 10 + digit;
      }
      if (!overflow) {
        if (neg) {
          if (acc <= static_cast<uint64_t>(INT64_MAX)) {
            out.kind = FilterValue::Kind::kInteger;
            out.int_val = -static_cast<int64_t>(acc);
            pos = p;
            return true;
          }
          if (acc == static_cast<uint64_t>(INT64_MAX) + 1ULL) {
            out.kind = FilterValue::Kind::kInteger;
            out.int_val = INT64_MIN;
            pos = p;
            return true;
          }
        } else {
          if (acc <= static_cast<uint64_t>(INT64_MAX)) {
            out.kind = FilterValue::Kind::kInteger;
            out.int_val = static_cast<int64_t>(acc);
          } else {
            out.kind = FilterValue::Kind::kUnsigned;
            out.uint_val = acc;
          }
          pos = p;
          return true;
        }
      }
    }

    size_t len = static_cast<size_t>(p - start);
    char stack_buf[64];
    std::string heap_buf;
    const char* cstr = stack_buf;
    if (len < sizeof(stack_buf)) {
      std::memcpy(stack_buf, start, len);
      stack_buf[len] = '\0';
    } else {
      heap_buf.assign(start, len);
      cstr = heap_buf.c_str();
    }

    char* endptr = nullptr;
    errno = 0;
    double val = std::strtod(cstr, &endptr);
    if (errno == ERANGE || endptr != cstr + len || !std::isfinite(val)) {
      return false;
    }
    out.kind = FilterValue::Kind::kNumber;
    out.num_val = val;
    pos = p;
    return true;
  }
};

static int HexDigit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

static int ParseHex4(PathParser& p) {
  if (p.end - p.pos < 4) return -1;
  int val = 0;
  for (int i = 0; i < 4; i++) {
    int d = HexDigit(p.pos[i]);
    if (d < 0) return -1;
    val = (val << 4) | d;
  }
  p.pos += 4;
  return val;
}

static void AppendUtf8(std::string& out, uint32_t cp) {
  if (cp <= 0x7F) {
    out.push_back(static_cast<char>(cp));
  } else if (cp <= 0x7FF) {
    out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp <= 0xFFFF) {
    out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp <= 0x10FFFF) {
    out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  }
}

static bool ParseQuotedKey(PathParser& p, std::string& out) {
  if (!p.HasMore()) return false;
  char quote = p.Peek();
  if (quote != '\'' && quote != '"') return false;
  p.Advance();
  out.clear();
  while (p.HasMore()) {
    char c = p.Advance();
    if (c == quote) return true;
    if (c == '\\') {
      if (!p.HasMore()) return false;
      char esc = p.Advance();
      switch (esc) {
        case '"':  out.push_back('"'); break;
        case '\'': out.push_back('\''); break;
        case '\\': out.push_back('\\'); break;
        case '/':  out.push_back('/'); break;
        case 'b':  out.push_back('\b'); break;
        case 'f':  out.push_back('\f'); break;
        case 'n':  out.push_back('\n'); break;
        case 'r':  out.push_back('\r'); break;
        case 't':  out.push_back('\t'); break;
        case 'u': {
          int cp = ParseHex4(p);
          if (cp < 0) return false;
          if (cp >= 0xD800 && cp <= 0xDBFF) {
            if (p.end - p.pos < 2 || p.pos[0] != '\\' || p.pos[1] != 'u') return false;
            p.pos += 2;
            int low = ParseHex4(p);
            if (low < 0xDC00 || low > 0xDFFF) return false;
            cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
          } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
            return false;
          }
          AppendUtf8(out, static_cast<uint32_t>(cp));
          break;
        }
        default:
          out.push_back(esc);
          break;
      }
    } else {
      out.push_back(c);
    }
  }
  return false;
}

static bool IsIdentChar(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '_' || c == '-' ||
         (static_cast<unsigned char>(c) >= 0x80);
}

static bool ParseDotKey(PathParser& p, std::string& out) {
  out.clear();
  while (p.HasMore() && IsIdentChar(p.Peek())) {
    out += p.Advance();
  }
  return !out.empty();
}

static PathSegment MakeSeg(PathSegType type) {
  PathSegment seg;
  seg.type = type;
  return seg;
}

// --- Filter Expression Recursive-Descent Parser ---

static bool ParseFilterPathOperand(PathParser& p, FilterOperand& out) {
  char lead = p.Advance();  // '@' or '$'
  out.kind = (lead == '@') ? FilterOperand::Kind::kCurrentPath
                           : FilterOperand::Kind::kRootPath;
  out.steps.clear();

  while (p.HasMore()) {
    if (out.steps.size() >= kMaxPathSegments && (p.Peek() == '.' || p.Peek() == '[')) {
      p.error = "too many steps in filter path";
      return false;
    }
    if (p.Peek() == '.') {
      p.Advance();
      if (p.HasMore() && p.Peek() == '*') {
        p.Advance();
        FilterStep st;
        st.is_wildcard = true;
        out.steps.push_back(std::move(st));
        continue;
      }
      std::string key;
      if (p.HasMore() && (p.Peek() == '\'' || p.Peek() == '"')) {
        if (!ParseQuotedKey(p, key)) { p.error = "invalid quoted key in filter"; return false; }
      } else if (!ParseDotKey(p, key)) {
        p.error = "expected field name after '.' in filter";
        return false;
      }
      FilterStep st;
      st.is_index = false;
      st.key = std::move(key);
      out.steps.push_back(std::move(st));
    } else if (p.Peek() == '[') {
      p.Advance();
      p.SkipSpaces();
      if (!p.HasMore()) { p.error = "unterminated '[' in filter"; return false; }
      if (p.Peek() == '*') {
        p.Advance();
        p.SkipSpaces();
        if (!p.HasMore() || p.Peek() != ']') { p.error = "expected ']' in filter"; return false; }
        p.Advance();
        FilterStep st;
        st.is_wildcard = true;
        out.steps.push_back(std::move(st));
      } else if (p.Peek() == '\'' || p.Peek() == '"') {
        std::string key;
        if (!ParseQuotedKey(p, key)) { p.error = "invalid quoted key in filter"; return false; }
        p.SkipSpaces();
        if (!p.HasMore() || p.Peek() != ']') { p.error = "expected ']' in filter"; return false; }
        p.Advance();
        FilterStep st;
        st.is_index = false;
        st.key = std::move(key);
        out.steps.push_back(std::move(st));
      } else {
        int32_t idx = 0;
        if (!p.ParseInt(idx)) { p.error = "expected index in filter bracket"; return false; }
        p.SkipSpaces();
        if (!p.HasMore() || p.Peek() != ']') { p.error = "expected ']' in filter"; return false; }
        p.Advance();
        FilterStep st;
        st.is_index = true;
        st.index = idx;
        out.steps.push_back(std::move(st));
      }
    } else {
      break;
    }
  }
  return true;
}

// Validate regex bounds and reject backreferences / nested counted group repeats.
static bool CheckRegex(std::string_view pat, size_t& units) {
  units = pat.size();
  for (size_t i = 0; i < pat.size(); ++i) {
    if (pat[i] == '\\') {
      if (++i == pat.size() || (pat[i] >= '0' && pat[i] <= '9')) return false;
      continue;
    }
    if (pat[i] != '{') continue;
    if (i == 0) return false;
    char atom = pat[i - 1];
    if (!(atom == ']' || atom == '.' || atom == '_' || (atom >= '0' && atom <= '9') ||
          (atom >= 'A' && atom <= 'Z') || (atom >= 'a' && atom <= 'z'))) return false;
    auto count = [&]() {
      size_t start = i;
      size_t n = 0;
      while (i < pat.size() && pat[i] >= '0' && pat[i] <= '9') {
        n = n * 10 + static_cast<size_t>(pat[i++] - '0');
        if (n > 64) return false;
      }
      if (i == start) return false;
      units += n;
      return units <= kMaxRegexPatternLen;
    };
    ++i;
    if (!count()) return false;
    if (i < pat.size() && pat[i] == ',') {
      ++i;
      if (i < pat.size() && pat[i] != '}' && !count()) return false;
    }
    if (i == pat.size() || pat[i] != '}') return false;
  }
  return true;
}

namespace {

struct NfaPatch {
  int state;
  bool second;
};

struct NfaFrag {
  int start = -1;
  std::vector<NfaPatch> outs;
};

struct NfaCompiler {
  std::string_view pat;
  size_t pos = 0;
  bool icase = false;
  bool i_regexp = false;
  int paren_depth = 0;
  CompiledRegex* out = nullptr;
  bool ok = true;

  int AddState(NfaState st) {
    if (out->states.size() >= kMaxNfaStates) {
      ok = false;
      return -1;
    }
    int id = static_cast<int>(out->states.size());
    out->states.push_back(st);
    return id;
  }

  void PatchList(const std::vector<NfaPatch>& outs, int target) {
    for (const auto& p : outs) {
      if (p.second) out->states[p.state].out2 = target;
      else out->states[p.state].out1 = target;
    }
  }

  NfaFrag MakeEmpty() {
    NfaState st;
    st.op = NfaState::Op::kSplit;
    int id = AddState(st);
    if (!ok) return {};
    return {id, {{id, false}}};
  }

  NfaFrag Concat(NfaFrag a, NfaFrag b) {
    if (!ok) return {};
    if (a.start < 0) return b;
    if (b.start < 0) return a;
    PatchList(a.outs, b.start);
    return {a.start, std::move(b.outs)};
  }

  NfaFrag WrapOptional(NfaFrag a) {
    if (!ok) return {};
    NfaState st;
    st.op = NfaState::Op::kSplit;
    st.out1 = a.start;
    int id = AddState(st);
    if (!ok) return {};
    std::vector<NfaPatch> outs = std::move(a.outs);
    outs.push_back({id, true});
    return {id, std::move(outs)};
  }

  NfaFrag WrapStar(NfaFrag a) {
    if (!ok) return {};
    NfaState st;
    st.op = NfaState::Op::kSplit;
    st.out1 = a.start;
    int id = AddState(st);
    if (!ok) return {};
    PatchList(a.outs, id);
    return {id, {{id, true}}};
  }

  NfaFrag WrapPlus(NfaFrag a) {
    if (!ok) return {};
    NfaState st;
    st.op = NfaState::Op::kSplit;
    st.out1 = a.start;
    int id = AddState(st);
    if (!ok) return {};
    PatchList(a.outs, id);
    return {a.start, {{id, true}}};
  }

  uint32_t ParseClassChar() {
    if (pos >= pat.size()) { ok = false; return 0; }
    if (pat[pos] == '\\') {
      ++pos;
      if (pos >= pat.size()) { ok = false; return 0; }
      char esc = pat[pos++];
      if (esc == 'n') return '\n';
      if (esc == 'r') return '\r';
      if (esc == 't') return '\t';
      return static_cast<unsigned char>(esc);
    }
    return DecodeUtf8(pat, pos);
  }

  NfaFrag ParseCharClass() {
    ++pos;  // skip '['
    RegexCharClass cc;
    if (pos < pat.size() && pat[pos] == '^') {
      cc.negated = true;
      ++pos;
    }
    bool first = true;
    while (pos < pat.size()) {
      if (!first && pat[pos] == ']') {
        ++pos;
        int cidx = static_cast<int>(out->classes.size());
        out->classes.push_back(std::move(cc));
        NfaState st;
        st.op = NfaState::Op::kClass;
        st.class_idx = cidx;
        int id = AddState(st);
        if (!ok) return {};
        return {id, {{id, false}}};
      }
      first = false;

      // POSIX [:class:]
      if (pat[pos] == '[' && pos + 1 < pat.size() && pat[pos + 1] == ':') {
        size_t close = pat.find(":]", pos + 2);
        if (close == std::string_view::npos) { ok = false; return {}; }
        std::string_view cname = pat.substr(pos + 2, close - (pos + 2));
        if (!cc.AddPosix(cname, icase)) { ok = false; return {}; }
        pos = close + 2;
        continue;
      }

      // Shorthand \d \w \s inside [...]
      if (pat[pos] == '\\' && pos + 1 < pat.size()) {
        char sc = pat[pos + 1];
        if (sc == 'd' || sc == 'w' || sc == 's') {
          cc.AddShorthand(sc);
          pos += 2;
          continue;
        }
      }

      uint32_t c1 = ParseClassChar();
      if (!ok) return {};
      if (pos + 1 < pat.size() && pat[pos] == '-' && pat[pos + 1] != ']') {
        ++pos;  // skip '-'
        uint32_t c2 = ParseClassChar();
        if (!ok || c1 > c2) { ok = false; return {}; }
        cc.AddRange(c1, c2, icase);
      } else {
        cc.AddChar(c1, icase);
      }
    }
    ok = false;  // unclosed '['
    return {};
  }

  NfaFrag ParseAtom() {
    if (pos >= pat.size()) { ok = false; return {}; }
    char c = pat[pos];
    if (c == '(') {
      if (++paren_depth > 32) { ok = false; return {}; }
      ++pos;
      NfaFrag inner = ParseAlt();
      if (!ok || pos >= pat.size() || pat[pos] != ')') { ok = false; return {}; }
      ++pos;
      --paren_depth;
      return inner;
    }
    if (c == '[') return ParseCharClass();
    if (c == '.') {
      ++pos;
      NfaState st;
      st.op = i_regexp ? NfaState::Op::kAnyNoCrLf : NfaState::Op::kAny;
      int id = AddState(st);
      if (!ok) return {};
      return {id, {{id, false}}};
    }
    if (!i_regexp && c == '^') {
      ++pos;
      NfaState st;
      st.op = NfaState::Op::kAnchorStart;
      int id = AddState(st);
      if (!ok) return {};
      return {id, {{id, false}}};
    }
    if (!i_regexp && c == '$') {
      ++pos;
      NfaState st;
      st.op = NfaState::Op::kAnchorEnd;
      int id = AddState(st);
      if (!ok) return {};
      return {id, {{id, false}}};
    }
    if (c == '*' || c == '+' || c == '?' || c == '{') {
      ok = false;
      return {};
    }
    if (c == '\\') {
      ++pos;
      if (pos >= pat.size()) { ok = false; return {}; }
      char esc = pat[pos++];
      if (esc == 'd' || esc == 'D' || esc == 'w' || esc == 'W' || esc == 's' || esc == 'S') {
        RegexCharClass cc;
        cc.AddShorthand(static_cast<char>(std::tolower(static_cast<unsigned char>(esc))));
        cc.negated = (esc == 'D' || esc == 'W' || esc == 'S');
        int cidx = static_cast<int>(out->classes.size());
        out->classes.push_back(std::move(cc));
        NfaState st;
        st.op = NfaState::Op::kClass;
        st.class_idx = cidx;
        int id = AddState(st);
        if (!ok) return {};
        return {id, {{id, false}}};
      }
      uint32_t cp = static_cast<unsigned char>(esc);
      if (esc == 'n') cp = '\n';
      else if (esc == 'r') cp = '\r';
      else if (esc == 't') cp = '\t';
      NfaState st;
      st.op = NfaState::Op::kChar;
      st.ch = FoldAscii(cp, icase);
      int id = AddState(st);
      if (!ok) return {};
      return {id, {{id, false}}};
    }
    uint32_t cp = DecodeUtf8(pat, pos);
    NfaState st;
    st.op = NfaState::Op::kChar;
    st.ch = FoldAscii(cp, icase);
    int id = AddState(st);
    if (!ok) return {};
    return {id, {{id, false}}};
  }

  NfaFrag ParseQuantified() {
    size_t atom_begin = pos;
    NfaFrag atom = ParseAtom();
    if (!ok || pos >= pat.size()) return atom;

    char q = pat[pos];
    NfaFrag result = atom;
    if (q == '*') {
      ++pos;
      result = WrapStar(std::move(atom));
    } else if (q == '+') {
      ++pos;
      result = WrapPlus(std::move(atom));
    } else if (q == '?') {
      ++pos;
      result = WrapOptional(std::move(atom));
    } else if (q == '{') {
      ++pos;
      size_t min_rep = 0, max_rep = 0;
      bool has_max = true;
      auto parse_num = [&](size_t& v) {
        size_t s = pos;
        v = 0;
        while (pos < pat.size() && pat[pos] >= '0' && pat[pos] <= '9') {
          v = v * 10 + static_cast<size_t>(pat[pos++] - '0');
          if (v > 64) { ok = false; return false; }
        }
        if (pos == s) { ok = false; return false; }
        return true;
      };
      if (!parse_num(min_rep)) return {};
      if (pos < pat.size() && pat[pos] == ',') {
        ++pos;
        if (pos < pat.size() && pat[pos] == '}') {
          has_max = false;
        } else {
          if (!parse_num(max_rep)) return {};
        }
      } else {
        max_rep = min_rep;
      }
      if (pos >= pat.size() || pat[pos] != '}') { ok = false; return {}; }
      ++pos;
      if (has_max && min_rep > max_rep) { ok = false; return {}; }

      size_t after_quant = pos;
      auto clone_atom = [&]() -> NfaFrag {
        pos = atom_begin;
        NfaFrag copy = ParseAtom();
        pos = after_quant;
        return copy;
      };

      if (min_rep == 0 && has_max && max_rep == 0) {
        result = MakeEmpty();
      } else {
        bool used_initial = false;
        auto take_atom = [&]() -> NfaFrag {
          if (!used_initial) {
            used_initial = true;
            return std::move(atom);
          }
          return clone_atom();
        };
        NfaFrag acc;
        for (size_t i = 0; i < min_rep && ok; ++i) {
          acc = Concat(std::move(acc), take_atom());
        }
        if (!has_max) {
          acc = Concat(std::move(acc), WrapStar(take_atom()));
        } else {
          for (size_t i = min_rep; i < max_rep && ok; ++i) {
            acc = Concat(std::move(acc), WrapOptional(take_atom()));
          }
        }
        result = std::move(acc);
      }
    }

    if (ok && pos < pat.size() &&
        (pat[pos] == '*' || pat[pos] == '+' || pat[pos] == '?' || pat[pos] == '{')) {
      ok = false;
      return {};
    }
    return result;
  }

  NfaFrag ParseBranch() {
    NfaFrag acc;
    while (pos < pat.size() && pat[pos] != '|' && pat[pos] != ')') {
      NfaFrag item = ParseQuantified();
      if (!ok) return {};
      acc = Concat(std::move(acc), std::move(item));
    }
    if (acc.start < 0) return MakeEmpty();
    return acc;
  }

  NfaFrag ParseAlt() {
    NfaFrag left = ParseBranch();
    while (ok && pos < pat.size() && pat[pos] == '|') {
      ++pos;
      NfaFrag right = ParseBranch();
      if (!ok) return {};
      NfaState st;
      st.op = NfaState::Op::kSplit;
      st.out1 = left.start;
      st.out2 = right.start;
      int id = AddState(st);
      if (!ok) return {};
      std::vector<NfaPatch> outs = std::move(left.outs);
      outs.insert(outs.end(), right.outs.begin(), right.outs.end());
      left = {id, std::move(outs)};
    }
    return left;
  }
};

}  // namespace

static bool CompileRegexFromString(PathParser& p, std::string pat, bool anchor_full, bool icase,
                                   bool i_regexp, std::shared_ptr<const CompiledRegex>& out_re) {
  if (++p.regexes > 4) {
    p.error = "too many regexes in JSONPath";
    return false;
  }
  if (pat.compare(0, 4, "(?i)") == 0) {
    icase = true;
    pat.erase(0, 4);
  }
  size_t units = 0;
  if (pat.size() > kMaxRegexPatternLen || !CheckRegex(pat, units)) {
    p.error = "unsupported or oversized regex pattern";
    return false;
  }
  auto compiled = std::make_shared<CompiledRegex>();
  compiled->anchor_full = anchor_full;
  compiled->icase = icase;

  NfaCompiler compiler;
  compiler.pat = pat;
  compiler.icase = icase;
  compiler.i_regexp = i_regexp;
  compiler.out = compiled.get();
  NfaFrag frag = compiler.ParseAlt();
  if (!compiler.ok || compiler.pos != pat.size()) {
    p.error = "invalid regex pattern";
    return false;
  }
  NfaState match_st;
  match_st.op = NfaState::Op::kMatch;
  int match_id = compiler.AddState(match_st);
  if (!compiler.ok) {
    p.error = "unsupported or oversized regex pattern";
    return false;
  }
  compiler.PatchList(frag.outs, match_id);
  compiled->start = frag.start;
  compiled->states.shrink_to_fit();
  compiled->classes.shrink_to_fit();

  size_t est_bytes = sizeof(CompiledRegex) +
                     compiled->states.capacity() * sizeof(NfaState) +
                     compiled->classes.capacity() * sizeof(RegexCharClass);
  for (const auto& cc : compiled->classes) {
    est_bytes += cc.ranges.capacity() * sizeof(std::pair<uint32_t, uint32_t>);
  }
  compiled->bytes = est_bytes;
  regex_bytes.fetch_add(compiled->bytes, std::memory_order_relaxed);
  regex_count.fetch_add(1, std::memory_order_relaxed);
  compiled->valid = true;
  out_re = std::move(compiled);
  return true;
}

static bool HasWildcard(const FilterOperand& op) {
  return std::any_of(op.steps.begin(), op.steps.end(), [](const FilterStep& step) { return step.is_wildcard; });
}

static bool ParseFilterOperand(PathParser& p, FilterOperand& out);

static bool ParseFilterFuncCall(PathParser& p, std::string_view fname, FilterOperand& out) {
  FilterFuncKind fk = FilterFuncKind::kNone;
  size_t expected_args = 0;
  if (fname == "length") { fk = FilterFuncKind::kLength; expected_args = 1; }
  else if (fname == "count") { fk = FilterFuncKind::kCount; expected_args = 1; }
  else if (fname == "match") { fk = FilterFuncKind::kMatch; expected_args = 2; }
  else if (fname == "search") { fk = FilterFuncKind::kSearch; expected_args = 2; }
  else {
    p.error = "unknown filter function";
    return false;
  }

  p.Advance();  // skip '('
  out.kind = FilterOperand::Kind::kFuncCall;
  out.func = fk;
  out.func_args.clear();

  for (size_t i = 0; i < expected_args; i++) {
    if (i > 0) {
      p.SkipSpaces();
      if (!p.HasMore() || p.Peek() != ',') {
        p.error = "expected ',' between function arguments";
        return false;
      }
      p.Advance();
    }
    FilterOperand arg;
    if (!ParseFilterOperand(p, arg)) return false;
    if (fk != FilterFuncKind::kCount && HasWildcard(arg)) {
      p.error = "expected singular path in filter function";
      return false;
    }
    out.func_args.push_back(std::move(arg));
  }

  p.SkipSpaces();
  if (!p.HasMore() || p.Peek() != ')') {
    p.error = "expected ')' after function arguments";
    return false;
  }
  p.Advance();

  if (fk == FilterFuncKind::kCount) {
    if (out.func_args[0].kind != FilterOperand::Kind::kCurrentPath &&
        out.func_args[0].kind != FilterOperand::Kind::kRootPath) {
      p.error = "count() requires a path argument";
      return false;
    }
  } else if (fk == FilterFuncKind::kMatch || fk == FilterFuncKind::kSearch) {
    const auto& pat_arg = out.func_args[1];
    if (pat_arg.kind != FilterOperand::Kind::kLiteral ||
        pat_arg.literal.kind != FilterValue::Kind::kString) {
      p.error = "match()/search() requires a string literal pattern";
      return false;
    }
    if (!CompileRegexFromString(p, pat_arg.literal.str_val, fk == FilterFuncKind::kMatch,
                                false, /*i_regexp=*/true, out.compiled_regex)) {
      return false;
    }
  }
  return true;
}

static bool ParseFilterOperand(PathParser& p, FilterOperand& out) {
  p.SkipSpaces();
  if (!p.HasMore()) { p.error = "expected operand in filter"; return false; }

  char c = p.Peek();
  if (c == '@' || c == '$') {
    return ParseFilterPathOperand(p, out);
  }
  out.kind = FilterOperand::Kind::kLiteral;
  if (c == '\'' || c == '"') {
    std::string str;
    if (!ParseQuotedKey(p, str)) { p.error = "invalid string in filter"; return false; }
    out.literal.kind = FilterValue::Kind::kString;
    out.literal.str_val = std::move(str);
    return true;
  }
  if (c == 't' && p.end - p.pos >= 4 && std::memcmp(p.pos, "true", 4) == 0 &&
      (p.end - p.pos == 4 || !IsIdentChar(p.pos[4]))) {
    p.pos += 4;
    out.literal.kind = FilterValue::Kind::kBool;
    out.literal.bool_val = true;
    return true;
  }
  if (c == 'f' && p.end - p.pos >= 5 && std::memcmp(p.pos, "false", 5) == 0 &&
      (p.end - p.pos == 5 || !IsIdentChar(p.pos[5]))) {
    p.pos += 5;
    out.literal.kind = FilterValue::Kind::kBool;
    out.literal.bool_val = false;
    return true;
  }
  if (c == 'n' && p.end - p.pos >= 4 && std::memcmp(p.pos, "null", 4) == 0 &&
      (p.end - p.pos == 4 || !IsIdentChar(p.pos[4]))) {
    p.pos += 4;
    out.literal.kind = FilterValue::Kind::kNull;
    return true;
  }
  if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
    const char* fstart = p.pos;
    while (p.HasMore() && ((p.Peek() >= 'a' && p.Peek() <= 'z') ||
                           (p.Peek() >= 'A' && p.Peek() <= 'Z') ||
                           p.Peek() == '_')) {
      p.Advance();
    }
    std::string_view fname(fstart, static_cast<size_t>(p.pos - fstart));
    p.SkipSpaces();
    if (p.HasMore() && p.Peek() == '(') {
      return ParseFilterFuncCall(p, fname, out);
    }
    p.error = "unexpected identifier in filter";
    return false;
  }
  if (c == '-' || (c >= '0' && c <= '9')) {
    if (!p.ParseNumberLiteral(out.literal)) {
      p.error = "invalid number in filter";
      return false;
    }
    return true;
  }
  p.error = "unexpected token in filter";
  return false;
}

static bool ParseRegexPattern(PathParser& p, std::string& pattern, bool& icase,
                              std::shared_ptr<const CompiledRegex>& out_re) {
  p.SkipSpaces();
  icase = false;
  pattern.clear();
  out_re.reset();
  if (!p.HasMore()) { p.error = "expected regex pattern after '=~'"; return false; }

  if (p.Peek() == '/') {
    p.Advance();
    bool closed = false;
    while (p.HasMore()) {
      char c = p.Advance();
      if (c == '/') {
        closed = true;
        while (p.HasMore() && (p.Peek() == 'i' || p.Peek() == 'm' || p.Peek() == 's')) {
          if (p.Advance() == 'i') icase = true;
        }
        break;
      }
      if (c == '\\' && p.HasMore()) {
        char next = p.Advance();
        if (next != '/') pattern.push_back('\\');
        pattern.push_back(next);
      } else {
        pattern.push_back(c);
      }
    }
    if (!closed) {
      p.error = "unterminated regex literal";
      return false;
    }
  } else if (p.Peek() == '\'' || p.Peek() == '"') {
    if (!ParseQuotedKey(p, pattern)) {
      p.error = "invalid regex string";
      return false;
    }
    if (pattern.size() >= 4 && pattern.compare(0, 4, "(?i)") == 0) {
      icase = true;
      pattern.erase(0, 4);
    }
  } else {
    p.error = "expected string or /regex/ after '=~'";
    return false;
  }

  return CompileRegexFromString(p, pattern, false, icase, /*i_regexp=*/false, out_re);
}

static int32_t ParseFilterOr(PathParser& p, std::vector<FilterNode>& nodes, int depth);

static int32_t ParseFilterPrimary(PathParser& p, std::vector<FilterNode>& nodes, int depth) {
  if (depth > kMaxFilterParenDepth) {
    p.error = "filter expression nested too deeply";
    return -1;
  }
  if (nodes.size() >= kMaxFilterNodes) {
    p.error = "filter expression too complex";
    return -1;
  }
  p.SkipSpaces();
  if (!p.HasMore()) { p.error = "unexpected end in filter"; return -1; }

  if (p.Peek() == '!') {
    p.Advance();
    int32_t child = ParseFilterPrimary(p, nodes, depth + 1);
    if (child < 0) return -1;
    FilterNode n;
    n.kind = FilterNode::Kind::kNot;
    n.left = child;
    nodes.push_back(std::move(n));
    return static_cast<int32_t>(nodes.size() - 1);
  }

  if (p.Peek() == '(') {
    p.Advance();
    int32_t inner = ParseFilterOr(p, nodes, depth + 1);
    if (inner < 0) return -1;
    p.SkipSpaces();
    if (!p.HasMore() || p.Peek() != ')') {
      p.error = "expected ')' in filter";
      return -1;
    }
    p.Advance();
    return inner;
  }

  FilterOperand lhs;
  if (!ParseFilterOperand(p, lhs)) return -1;

  p.SkipSpaces();

  // Check for comparison operator
  FilterOp op = FilterOp::kExists;
  bool has_op = false;
  if (p.HasMore()) {
    char c1 = p.Peek();
    char c2 = (p.end - p.pos >= 2) ? p.pos[1] : '\0';
    if (c1 == '=' && c2 == '=') { op = FilterOp::kEq; p.pos += 2; has_op = true; }
    else if (c1 == '!' && c2 == '=') { op = FilterOp::kNe; p.pos += 2; has_op = true; }
    else if (c1 == '>' && c2 == '=') { op = FilterOp::kGe; p.pos += 2; has_op = true; }
    else if (c1 == '<' && c2 == '=') { op = FilterOp::kLe; p.pos += 2; has_op = true; }
    else if (c1 == '=' && c2 == '~') { op = FilterOp::kRegex; p.pos += 2; has_op = true; }
    else if (c1 == '>') { op = FilterOp::kGt; p.pos += 1; has_op = true; }
    else if (c1 == '<') { op = FilterOp::kLt; p.pos += 1; has_op = true; }
  }

  if (!has_op) {
    if (lhs.kind == FilterOperand::Kind::kFuncCall &&
        (lhs.func == FilterFuncKind::kMatch || lhs.func == FilterFuncKind::kSearch)) {
      FilterNode n;
      n.kind = FilterNode::Kind::kCompare;
      n.op = FilterOp::kEq;
      n.lhs = std::move(lhs);
      n.rhs.kind = FilterOperand::Kind::kLiteral;
      n.rhs.literal.kind = FilterValue::Kind::kBool;
      n.rhs.literal.bool_val = true;
      nodes.push_back(std::move(n));
      return static_cast<int32_t>(nodes.size() - 1);
    }
    if (lhs.kind == FilterOperand::Kind::kLiteral ||
        lhs.kind == FilterOperand::Kind::kFuncCall) {
      p.error = "expected comparison operator after expression in filter";
      return -1;
    }
    FilterNode n;
    n.kind = FilterNode::Kind::kExists;
    n.op = FilterOp::kExists;
    n.lhs = std::move(lhs);
    nodes.push_back(std::move(n));
    return static_cast<int32_t>(nodes.size() - 1);
  }

  if (HasWildcard(lhs)) {
    p.error = "expected singular path in comparison";
    return -1;
  }
  if (op == FilterOp::kRegex) {
    std::string pat;
    bool icase = false;
    std::shared_ptr<const CompiledRegex> compiled;
    if (!ParseRegexPattern(p, pat, icase, compiled)) return -1;
    FilterNode n;
    n.kind = FilterNode::Kind::kCompare;
    n.op = FilterOp::kRegex;
    n.lhs = std::move(lhs);
    n.rhs.kind = FilterOperand::Kind::kLiteral;
    n.rhs.literal.kind = FilterValue::Kind::kString;
    n.rhs.literal.str_val = std::move(pat);
    n.regex_icase = icase;
    n.compiled_regex = std::move(compiled);
    nodes.push_back(std::move(n));
    return static_cast<int32_t>(nodes.size() - 1);
  }

  FilterOperand rhs;
  if (!ParseFilterOperand(p, rhs)) return -1;

  if (HasWildcard(rhs)) {
    p.error = "expected singular path in comparison";
    return -1;
  }
  FilterNode n;
  n.kind = FilterNode::Kind::kCompare;
  n.op = op;
  n.lhs = std::move(lhs);
  n.rhs = std::move(rhs);
  nodes.push_back(std::move(n));
  return static_cast<int32_t>(nodes.size() - 1);
}

static int32_t ParseFilterAnd(PathParser& p, std::vector<FilterNode>& nodes, int depth) {
  int32_t lhs = ParseFilterPrimary(p, nodes, depth);
  if (lhs < 0) return -1;

  while (true) {
    p.SkipSpaces();
    if (p.end - p.pos >= 2 && p.pos[0] == '&' && p.pos[1] == '&') {
      p.pos += 2;
      int32_t rhs = ParseFilterPrimary(p, nodes, depth);
      if (rhs < 0) return -1;
      FilterNode n;
      n.kind = FilterNode::Kind::kAnd;
      n.left = lhs;
      n.right = rhs;
      nodes.push_back(std::move(n));
      lhs = static_cast<int32_t>(nodes.size() - 1);
    } else {
      break;
    }
  }
  return lhs;
}

static int32_t ParseFilterOr(PathParser& p, std::vector<FilterNode>& nodes, int depth) {
  int32_t lhs = ParseFilterAnd(p, nodes, depth);
  if (lhs < 0) return -1;

  while (true) {
    p.SkipSpaces();
    if (p.end - p.pos >= 2 && p.pos[0] == '|' && p.pos[1] == '|') {
      p.pos += 2;
      int32_t rhs = ParseFilterAnd(p, nodes, depth);
      if (rhs < 0) return -1;
      FilterNode n;
      n.kind = FilterNode::Kind::kOr;
      n.left = lhs;
      n.right = rhs;
      nodes.push_back(std::move(n));
      lhs = static_cast<int32_t>(nodes.size() - 1);
    } else {
      break;
    }
  }
  return lhs;
}

static bool ParseFilterExpression(PathParser& p, FilterCondition& cond) {
  p.SkipSpaces();

  cond.nodes.clear();
  int32_t root = ParseFilterOr(p, cond.nodes, 0);
  if (root < 0) return false;

  p.SkipSpaces();
  cond.root = root;

  return true;
}

static bool ParseSliceSpec(PathParser& p, SliceParams& slice) {
  p.SkipSpaces();
  if (p.HasMore() && p.Peek() != ':') {
    if (!p.ParseInt(slice.start)) { p.error = "invalid slice start"; return false; }
    slice.start_set = true;
    p.SkipSpaces();
  }
  if (!p.HasMore() || p.Peek() != ':') { p.error = "expected ':' in slice"; return false; }
  p.Advance();
  p.SkipSpaces();

  if (p.HasMore() && p.Peek() != ':' && p.Peek() != ']' && p.Peek() != ',') {
    if (!p.ParseInt(slice.stop)) { p.error = "invalid slice stop"; return false; }
    slice.stop_set = true;
    p.SkipSpaces();
  }
  if (p.HasMore() && p.Peek() == ':') {
    p.Advance();
    p.SkipSpaces();
    if (p.HasMore() && p.Peek() != ']' && p.Peek() != ',') {
      if (!p.ParseInt(slice.step)) { p.error = "invalid slice step"; return false; }
      p.SkipSpaces();
    }
  }
  return true;
}

static bool ParseUnionContent(PathParser& p, UnionParams& params) {
  params.members.clear();

  while (true) {
    if (params.members.size() >= kMaxUnionMembers) {
      p.error = "too many union members";
      return false;
    }
    p.SkipSpaces();
    if (!p.HasMore()) { p.error = "unterminated union"; return false; }

    if (p.Peek() == '\'' || p.Peek() == '"') {
      std::string key;
      if (!ParseQuotedKey(p, key)) { p.error = "invalid key in union"; return false; }
      UnionMember m;
      m.kind = UnionMember::Kind::kKey;
      m.key = std::move(key);
      params.members.push_back(std::move(m));
    } else {
      // Check if this member contains ':' before ',' or ']' (slice in union)
      bool is_slice = false;
      for (const char* s = p.pos; s < p.end && *s != ',' && *s != ']'; s++) {
        if (*s == ':') { is_slice = true; break; }
      }
      if (is_slice) {
        SliceParams sp;
        if (!ParseSliceSpec(p, sp)) return false;
        UnionMember m;
        m.kind = UnionMember::Kind::kSlice;
        m.slice = sp;
        params.members.push_back(std::move(m));
      } else {
        int32_t idx = 0;
        if (!p.ParseInt(idx)) { p.error = "invalid index in union"; return false; }
        UnionMember m;
        m.kind = UnionMember::Kind::kIndex;
        m.index = idx;
        params.members.push_back(std::move(m));
      }
    }

    p.SkipSpaces();
    if (!p.HasMore()) { p.error = "unterminated union"; return false; }
    if (p.Peek() == ']') break;
    if (p.Peek() != ',') { p.error = "expected ',' or ']' in union"; return false; }
    p.Advance();
  }

  return true;
}

static bool ParseBracketContent(PathParser& p, std::vector<PathSegment>& segments) {
  p.Advance(); // skip '['
  p.SkipSpaces();

  if (!p.HasMore()) { p.error = "unexpected end after '['"; return false; }

  if (p.Peek() == '*') {
    p.Advance();
    p.SkipSpaces();
    if (!p.HasMore() || p.Peek() != ']') {
      p.error = "expected ']' after '*'"; return false;
    }
    p.Advance();
    segments.push_back(MakeSeg(PathSegType::kWildcard));
    return true;
  }

  if (p.Peek() == '?') {
    p.Advance();
    FilterCondition cond;
    if (!ParseFilterExpression(p, cond)) return false;
    if (!p.HasMore() || p.Peek() != ']') {
      p.error = "expected ']' after filter"; return false;
    }
    p.Advance();
    PathSegment seg = MakeSeg(PathSegType::kFilter);
    seg.filter = std::move(cond);
    segments.push_back(std::move(seg));
    return true;
  }

  // Quote-aware scan for ':' and ',' at bracket depth 1
  bool has_colon = false, has_comma = false;
  {
    const char* scan = p.pos;
    int bracket_depth = 1;
    char in_quote = 0;
    while (scan < p.end && bracket_depth > 0) {
      char c = *scan;
      if (in_quote) {
        if (c == '\\' && scan + 1 < p.end) {
          scan += 2;
          continue;
        }
        if (c == in_quote) in_quote = 0;
      } else {
        if (c == '\'' || c == '"') in_quote = c;
        else if (c == '[') bracket_depth++;
        else if (c == ']') bracket_depth--;
        else if (c == ':' && bracket_depth == 1) has_colon = true;
        else if (c == ',' && bracket_depth == 1) has_comma = true;
      }
      scan++;
    }
  }

  if (has_comma) {
    UnionParams params;
    if (!ParseUnionContent(p, params)) return false;
    if (!p.HasMore() || p.Peek() != ']') {
      p.error = "expected ']' after union"; return false;
    }
    p.Advance();
    PathSegment seg = MakeSeg(PathSegType::kUnion);
    seg.union_params = std::move(params);
    segments.push_back(std::move(seg));
    return true;
  }

  if (p.Peek() == '\'' || p.Peek() == '"') {
    std::string key;
    if (!ParseQuotedKey(p, key)) {
      p.error = "invalid quoted key in bracket";
      return false;
    }
    p.SkipSpaces();
    if (!p.HasMore() || p.Peek() != ']') {
      p.error = "expected ']' after quoted key"; return false;
    }
    p.Advance();
    PathSegment seg = MakeSeg(PathSegType::kKey);
    seg.key = std::move(key);
    segments.push_back(std::move(seg));
    return true;
  }

  if (has_colon) {
    SliceParams slice;
    if (!ParseSliceSpec(p, slice)) return false;
    if (!p.HasMore() || p.Peek() != ']') {
      p.error = "expected ']' after slice"; return false;
    }
    p.Advance();
    PathSegment seg = MakeSeg(PathSegType::kSlice);
    seg.slice = slice;
    segments.push_back(std::move(seg));
    return true;
  }

  // Simple index
  int32_t idx = 0;
  if (!p.ParseInt(idx)) {
    p.error = "expected integer index in brackets";
    return false;
  }
  p.SkipSpaces();
  if (!p.HasMore() || p.Peek() != ']') {
    p.error = "expected ']' after index";
    return false;
  }
  p.Advance();
  PathSegment seg = MakeSeg(PathSegType::kIndex);
  seg.index = idx;
  segments.push_back(std::move(seg));
  return true;
}

// --- Evaluation Helpers ---

static inline int64_t ResolveIndex64(int32_t idx, uint32_t len) {
  int64_t r = idx;
  if (r < 0) {
    if (len == 0) return -1;
    r += static_cast<int64_t>(len);
    if (r < 0) r = 0;
  }
  return r;
}

static void ResolveSlice(const SliceParams& sp, uint32_t len,
                         int64_t& start, int64_t& stop, int64_t step) {
  int64_t n = static_cast<int64_t>(len);

  if (step > 0) {
    start = sp.start_set ? static_cast<int64_t>(sp.start) : 0;
    stop = sp.stop_set ? static_cast<int64_t>(sp.stop) : n;
  } else {
    start = sp.start_set ? static_cast<int64_t>(sp.start) : n - 1;
    stop = sp.stop_set ? static_cast<int64_t>(sp.stop) : -n - 1;
  }

  if (start < 0) start += n;
  if (stop < 0) stop += n;

  if (step > 0) {
    if (start < 0) start = 0;
    if (stop > n) stop = n;
  } else {
    if (start >= n) start = n - 1;
    if (stop < -1) stop = -1;
  }
}

struct EvalValue {
  enum class Kind : uint8_t { kMissing, kNull, kBool, kInteger, kUnsigned, kNumber, kString, kContainer };
  Kind kind = Kind::kMissing;
  bool bool_val = false;
  int64_t int_val = 0;
  uint64_t uint_val = 0;
  double num_val = 0.0;
  std::string_view str_val;
  const JsonValue* json_ptr = nullptr;
};

static size_t CountUtf8CodePoints(std::string_view sv) {
  size_t count = 0;
  for (unsigned char c : sv) {
    if ((c & 0xC0) != 0x80) count++;
  }
  return count;
}

static size_t CountPathMatches(EvalBudget& budget, const std::vector<FilterStep>& steps, size_t idx,
                               JsonValue* cur, bool first_only = false) {
  if (!budget.Charge() || !cur) return 0;
  if (idx >= steps.size()) return 1;
  const auto& step = steps[idx];
  if (step.is_wildcard) {
    size_t total = 0;
    if (cur->IsArray()) {
      for (uint32_t i = 0; i < cur->ArrayLen(); i++) {
        total += CountPathMatches(budget, steps, idx + 1, budget.Element(cur, i), first_only);
        if (budget.exhausted) return 0;
        if (first_only && total) return 1;
      }
    } else if (cur->IsObject()) {
      for (uint32_t i = 0; i < cur->ObjectLen(); i++) {
        total += CountPathMatches(budget, steps, idx + 1, cur->ObjectValueAt(i), first_only);
        if (budget.exhausted) return 0;
        if (first_only && total) return 1;
      }
    }
    return total;
  }
  if (step.is_index) {
    if (!cur->IsArray()) return 0;
    int64_t r = ResolveIndex64(step.index, cur->ArrayLen());
    if (r < 0 || r >= static_cast<int64_t>(cur->ArrayLen())) return 0;
    return CountPathMatches(budget, steps, idx + 1, budget.Element(cur, static_cast<uint32_t>(r)), first_only);
  }
  if (!cur->IsObject()) return 0;
  return CountPathMatches(budget, steps, idx + 1, cur->ObjectGetByInternId(step.key, step.intern_key_id), first_only);
}

static EvalValue ResolveOperand(EvalBudget& budget, const FilterOperand& op, JsonValue* elem, JsonValue* root) {
  EvalValue out;
  if (!budget.Charge()) return out;
  if (op.kind == FilterOperand::Kind::kLiteral) {
    switch (op.literal.kind) {
      case FilterValue::Kind::kNull:     out.kind = EvalValue::Kind::kNull; break;
      case FilterValue::Kind::kBool:     out.kind = EvalValue::Kind::kBool; out.bool_val = op.literal.bool_val; break;
      case FilterValue::Kind::kInteger:  out.kind = EvalValue::Kind::kInteger; out.int_val = op.literal.int_val; break;
      case FilterValue::Kind::kUnsigned: out.kind = EvalValue::Kind::kUnsigned; out.uint_val = op.literal.uint_val; break;
      case FilterValue::Kind::kNumber:   out.kind = EvalValue::Kind::kNumber; out.num_val = op.literal.num_val; break;
      case FilterValue::Kind::kString:   out.kind = EvalValue::Kind::kString; out.str_val = op.literal.str_val; break;
    }
    return out;
  }

  if (op.kind == FilterOperand::Kind::kFuncCall) {
    switch (op.func) {
      case FilterFuncKind::kLength: {
        EvalValue arg = ResolveOperand(budget, op.func_args[0], elem, root);
        if (!budget.Charge(arg.str_val.size() / 64)) return out;
        if (arg.kind == EvalValue::Kind::kString) {
          out.kind = EvalValue::Kind::kInteger;
          out.int_val = static_cast<int64_t>(CountUtf8CodePoints(arg.str_val));
        } else if (arg.kind == EvalValue::Kind::kContainer && arg.json_ptr) {
          if (arg.json_ptr->IsArray()) {
            out.kind = EvalValue::Kind::kInteger;
            out.int_val = static_cast<int64_t>(arg.json_ptr->ArrayLen());
          } else if (arg.json_ptr->IsObject()) {
            out.kind = EvalValue::Kind::kInteger;
            out.int_val = static_cast<int64_t>(arg.json_ptr->ObjectLen());
          }
        }
        return out;
      }
      case FilterFuncKind::kCount: {
        const auto& path_arg = op.func_args[0];
        JsonValue* base = (path_arg.kind == FilterOperand::Kind::kCurrentPath) ? elem : root;
        out.kind = EvalValue::Kind::kInteger;
        out.int_val = static_cast<int64_t>(CountPathMatches(budget, path_arg.steps, 0, base));
        return out;
      }
      case FilterFuncKind::kMatch:
      case FilterFuncKind::kSearch: {
        EvalValue arg = ResolveOperand(budget, op.func_args[0], elem, root);
        if (!budget.Charge(arg.str_val.size() / 64)) return out;
        out.kind = EvalValue::Kind::kBool;
        out.bool_val = (arg.kind == EvalValue::Kind::kString && op.compiled_regex)
                           ? op.compiled_regex->Match(arg.str_val)
                           : false;
        return out;
      }
      case FilterFuncKind::kNone:
        return out;
    }
    return out;
  }

  JsonValue* cur = (op.kind == FilterOperand::Kind::kCurrentPath) ? elem : root;
  for (const auto& step : op.steps) {
    if (!budget.Charge() || !cur) return out;
    if (step.is_index) {
      if (!cur->IsArray()) return out;
      int64_t r = ResolveIndex64(step.index, cur->ArrayLen());
      if (r < 0 || r >= static_cast<int64_t>(cur->ArrayLen())) return out;
      cur = budget.Element(cur, static_cast<uint32_t>(r));
    } else {
      if (!cur->IsObject()) return out;
      cur = cur->ObjectGetByInternId(step.key, step.intern_key_id);
    }
  }
  if (!budget.Charge() || !cur) return out;

  out.json_ptr = cur;
  switch (cur->Type()) {
    case JsonType::kNull:    out.kind = EvalValue::Kind::kNull; break;
    case JsonType::kBool:    out.kind = EvalValue::Kind::kBool; out.bool_val = cur->GetBool(); break;
    case JsonType::kInteger:
      if (cur->IsUnsigned()) {
        out.kind = EvalValue::Kind::kUnsigned;
        out.uint_val = cur->GetUnsigned();
      } else {
        out.kind = EvalValue::Kind::kInteger;
        out.int_val = cur->GetInteger();
      }
      break;
    case JsonType::kNumber:  out.kind = EvalValue::Kind::kNumber; out.num_val = cur->GetNumber(); break;
    case JsonType::kString:  out.kind = EvalValue::Kind::kString; out.str_val = cur->GetString(); break;
    default:                 out.kind = EvalValue::Kind::kContainer; break;
  }
  return out;
}

static int CompareIntUint(int64_t i, uint64_t u) {
  if (i < 0) return -1;
  uint64_t iu = static_cast<uint64_t>(i);
  return (iu < u) ? -1 : (iu > u ? 1 : 0);
}

static int CompareIntDouble(int64_t i, double d) {
  constexpr double kMinInt64D = -9223372036854775808.0;
  constexpr double kMaxInt64ExclusiveD = 9223372036854775808.0;
  if (d < kMinInt64D) return 1;
  if (d >= kMaxInt64ExclusiveD) return -1;
  double fl = std::floor(d);
  int64_t di = static_cast<int64_t>(fl);
  if (i < di) return -1;
  if (i > di) return 1;
  if (d > fl) return -1;
  return 0;
}

static int CompareUintDouble(uint64_t u, double d) {
  constexpr double kMaxUint64ExclusiveD = 18446744073709551616.0;
  if (d < 0.0) return 1;
  if (d >= kMaxUint64ExclusiveD) return -1;
  double fl = std::floor(d);
  uint64_t du = static_cast<uint64_t>(fl);
  if (u < du) return -1;
  if (u > du) return 1;
  if (d > fl) return -1;
  return 0;
}

static bool EvalValuesEqual(EvalBudget& budget, const EvalValue& lhs, const EvalValue& rhs) {
  // RFC 9535 Section 2.3.5.2.2: Nothing == Nothing is true; Nothing != JSON null.
  if (lhs.kind == EvalValue::Kind::kMissing || rhs.kind == EvalValue::Kind::kMissing) {
    return lhs.kind == EvalValue::Kind::kMissing && rhs.kind == EvalValue::Kind::kMissing;
  }

  auto IsNumeric = [](EvalValue::Kind k) {
    return k == EvalValue::Kind::kInteger || k == EvalValue::Kind::kUnsigned ||
           k == EvalValue::Kind::kNumber;
  };
  if (IsNumeric(lhs.kind) && IsNumeric(rhs.kind)) {
    if ((lhs.kind == EvalValue::Kind::kNumber && std::isnan(lhs.num_val)) ||
        (rhs.kind == EvalValue::Kind::kNumber && std::isnan(rhs.num_val))) {
      return false;
    }
    if (lhs.kind == EvalValue::Kind::kInteger && rhs.kind == EvalValue::Kind::kInteger) {
      return lhs.int_val == rhs.int_val;
    }
    if (lhs.kind == EvalValue::Kind::kUnsigned && rhs.kind == EvalValue::Kind::kUnsigned) {
      return lhs.uint_val == rhs.uint_val;
    }
    if (lhs.kind == EvalValue::Kind::kInteger && rhs.kind == EvalValue::Kind::kUnsigned) {
      return CompareIntUint(lhs.int_val, rhs.uint_val) == 0;
    }
    if (lhs.kind == EvalValue::Kind::kUnsigned && rhs.kind == EvalValue::Kind::kInteger) {
      return CompareIntUint(rhs.int_val, lhs.uint_val) == 0;
    }
    if (lhs.kind == EvalValue::Kind::kInteger) {
      return CompareIntDouble(lhs.int_val, rhs.num_val) == 0;
    }
    if (rhs.kind == EvalValue::Kind::kInteger) {
      return CompareIntDouble(rhs.int_val, lhs.num_val) == 0;
    }
    if (lhs.kind == EvalValue::Kind::kUnsigned) {
      return CompareUintDouble(lhs.uint_val, rhs.num_val) == 0;
    }
    if (rhs.kind == EvalValue::Kind::kUnsigned) {
      return CompareUintDouble(rhs.uint_val, lhs.num_val) == 0;
    }
    return lhs.num_val == rhs.num_val;
  }

  if (lhs.kind != rhs.kind) return false;
  switch (lhs.kind) {
    case EvalValue::Kind::kNull: return true;
    case EvalValue::Kind::kBool: return lhs.bool_val == rhs.bool_val;
    case EvalValue::Kind::kString: return lhs.str_val == rhs.str_val;
    case EvalValue::Kind::kContainer:
      return lhs.json_ptr && rhs.json_ptr && lhs.json_ptr->DeepEqual(rhs.json_ptr, &budget);
    default: return false;
  }
}

static bool EvalValuesLess(const EvalValue& lhs, const EvalValue& rhs) {
  auto IsNumeric = [](EvalValue::Kind k) {
    return k == EvalValue::Kind::kInteger || k == EvalValue::Kind::kUnsigned ||
           k == EvalValue::Kind::kNumber;
  };
  if (IsNumeric(lhs.kind) && IsNumeric(rhs.kind)) {
    if ((lhs.kind == EvalValue::Kind::kNumber && std::isnan(lhs.num_val)) ||
        (rhs.kind == EvalValue::Kind::kNumber && std::isnan(rhs.num_val))) {
      return false;
    }
    if (lhs.kind == EvalValue::Kind::kInteger && rhs.kind == EvalValue::Kind::kInteger) {
      return lhs.int_val < rhs.int_val;
    }
    if (lhs.kind == EvalValue::Kind::kUnsigned && rhs.kind == EvalValue::Kind::kUnsigned) {
      return lhs.uint_val < rhs.uint_val;
    }
    if (lhs.kind == EvalValue::Kind::kInteger && rhs.kind == EvalValue::Kind::kUnsigned) {
      return CompareIntUint(lhs.int_val, rhs.uint_val) < 0;
    }
    if (lhs.kind == EvalValue::Kind::kUnsigned && rhs.kind == EvalValue::Kind::kInteger) {
      return CompareIntUint(rhs.int_val, lhs.uint_val) > 0;
    }
    if (lhs.kind == EvalValue::Kind::kInteger) {
      return CompareIntDouble(lhs.int_val, rhs.num_val) < 0;
    }
    if (rhs.kind == EvalValue::Kind::kInteger) {
      return CompareIntDouble(rhs.int_val, lhs.num_val) > 0;
    }
    if (lhs.kind == EvalValue::Kind::kUnsigned) {
      return CompareUintDouble(lhs.uint_val, rhs.num_val) < 0;
    }
    if (rhs.kind == EvalValue::Kind::kUnsigned) {
      return CompareUintDouble(rhs.uint_val, lhs.num_val) > 0;
    }
    return lhs.num_val < rhs.num_val;
  }
  if (lhs.kind == EvalValue::Kind::kString && rhs.kind == EvalValue::Kind::kString) {
    return lhs.str_val < rhs.str_val;
  }
  return false;
}

static bool CompareEvalValues(EvalBudget& budget, const EvalValue& lhs, FilterOp op,
                              const EvalValue& rhs,
                              const std::shared_ptr<const CompiledRegex>& compiled_re) {
  if (!budget.Charge((lhs.str_val.size() + rhs.str_val.size()) / 64)) return false;

  if (op == FilterOp::kRegex) {
    if (lhs.kind != EvalValue::Kind::kString || !compiled_re) {
      return false;
    }
    return compiled_re->Match(lhs.str_val);
  }

  // RFC 9535 Section 2.3.5.2.2: derive all 6 comparisons from == and <.
  switch (op) {
    case FilterOp::kEq: {
      bool eq = EvalValuesEqual(budget, lhs, rhs);
      return !budget.exhausted && eq;
    }
    case FilterOp::kNe: {
      bool eq = EvalValuesEqual(budget, lhs, rhs);
      return !budget.exhausted && !eq;
    }
    case FilterOp::kLt:
      return EvalValuesLess(lhs, rhs);
    case FilterOp::kLe: {
      if (EvalValuesLess(lhs, rhs)) return true;
      bool eq = EvalValuesEqual(budget, lhs, rhs);
      return !budget.exhausted && eq;
    }
    case FilterOp::kGt:
      return EvalValuesLess(rhs, lhs);
    case FilterOp::kGe: {
      if (EvalValuesLess(rhs, lhs)) return true;
      bool eq = EvalValuesEqual(budget, lhs, rhs);
      return !budget.exhausted && eq;
    }
    default:
      return false;
  }
}

static bool EvalFilterNode(EvalBudget& budget, const FilterCondition& cond, int32_t node_idx,
                           JsonValue* elem, JsonValue* root) {
  if (!budget.Charge() || node_idx < 0 || static_cast<size_t>(node_idx) >= cond.nodes.size()) return false;
  const FilterNode& n = cond.nodes[static_cast<size_t>(node_idx)];
  switch (n.kind) {
    case FilterNode::Kind::kOr:
      return EvalFilterNode(budget, cond, n.left, elem, root) ||
             EvalFilterNode(budget, cond, n.right, elem, root);
    case FilterNode::Kind::kAnd:
      return EvalFilterNode(budget, cond, n.left, elem, root) &&
             EvalFilterNode(budget, cond, n.right, elem, root);
    case FilterNode::Kind::kNot:
      return !EvalFilterNode(budget, cond, n.left, elem, root);
    case FilterNode::Kind::kExists: {
      JsonValue* base = n.lhs.kind == FilterOperand::Kind::kCurrentPath ? elem : root;
      return CountPathMatches(budget, n.lhs.steps, 0, base, /*first_only=*/true) != 0;
    }
    case FilterNode::Kind::kCompare: {
      EvalValue lv = ResolveOperand(budget, n.lhs, elem, root);
      EvalValue rv = ResolveOperand(budget, n.rhs, elem, root);
      return CompareEvalValues(budget, lv, n.op, rv, n.compiled_regex);
    }
  }
  return false;
}

using MatchVec = std::vector<PathMatch>;
using ReadOnlyMatchVec = std::vector<const JsonValue*>;

template <bool ReadOnly>
struct EvalState {
  using OutVec = std::conditional_t<ReadOnly, ReadOnlyMatchVec, MatchVec>;
  const JsonPath& path;
  JsonValue* root;
  OutVec& results;
  EvalBudget& budget;
};

template <bool ReadOnly>
static void Evaluate(EvalState<ReadOnly>& st, size_t seg_idx,
                     JsonValue* current, JsonValue* parent,
                     int32_t arr_idx, std::string_view obj_key,
                     bool has_obj_key, int depth);

template <bool ReadOnly>
static void EvalRecursive(EvalState<ReadOnly>& st, size_t seg_idx,
                          JsonValue* current, JsonValue* parent,
                          int32_t arr_idx, std::string_view obj_key,
                          bool has_obj_key, int depth) {
  if (depth > kMaxJsonDepth || !st.budget.Charge()) return;

  Evaluate(st, seg_idx, current, parent, arr_idx, obj_key, has_obj_key, depth);

  if (current->IsArray()) {
    uint32_t n = current->ArrayLen();
    for (uint32_t i = 0; i < n && !st.budget.exhausted; i++) {
      EvalRecursive(st, seg_idx, st.budget.Element(current, i), current,
                    static_cast<int32_t>(i), {}, false, depth + 1);
    }
  } else if (current->IsObject()) {
    uint32_t n = current->ObjectLen();
    for (uint32_t i = 0; i < n && !st.budget.exhausted; i++) {
      if constexpr (ReadOnly) {
        EvalRecursive(st, seg_idx, current->ObjectValueAt(i), nullptr, -1, {}, false, depth + 1);
      } else {
        EvalRecursive(st, seg_idx, current->ObjectValueAt(i), current, -1,
                      current->ObjectKeyAt(i), true, depth + 1);
      }
    }
  }
}

template <bool ReadOnly>
static void EvalSlice(EvalState<ReadOnly>& st, size_t next_seg, const SliceParams& sp,
                      JsonValue* current, int depth) {
  if (!current->IsArray()) return;
  if (sp.step == 0) return;  // RFC 9535: step == 0 yields empty result

  int64_t start = 0, stop = 0;
  int64_t step = sp.step;
  uint32_t len = current->ArrayLen();
  ResolveSlice(sp, len, start, stop, step);

  if (step > 0) {
    for (int64_t i = start; i < stop && !st.budget.exhausted; i += step) {
      if (i >= 0 && i < static_cast<int64_t>(len)) {
        Evaluate(st, next_seg, st.budget.Element(current, static_cast<uint32_t>(i)),
                 current, static_cast<int32_t>(i), {}, false, depth + 1);
      }
    }
  } else {
    for (int64_t i = start; i > stop && !st.budget.exhausted; i += step) {
      if (i >= 0 && i < static_cast<int64_t>(len)) {
        Evaluate(st, next_seg, st.budget.Element(current, static_cast<uint32_t>(i)),
                 current, static_cast<int32_t>(i), {}, false, depth + 1);
      }
    }
  }
}

template <bool ReadOnly>
static void EvalFilterSeg(EvalState<ReadOnly>& st, size_t next_seg, const FilterCondition& cond,
                          JsonValue* current, int depth) {
  if (current->IsArray()) {
    uint32_t n = current->ArrayLen();
    for (uint32_t i = 0; i < n && !st.budget.exhausted; i++) {
      JsonValue* elem = st.budget.Element(current, i);
      if (EvalFilterNode(st.budget, cond, cond.root, elem, st.root)) {
        Evaluate(st, next_seg, elem, current, static_cast<int32_t>(i), {}, false, depth + 1);
      }
    }
  } else if (current->IsObject()) {
    uint32_t n = current->ObjectLen();
    for (uint32_t i = 0; i < n && !st.budget.exhausted; i++) {
      JsonValue* child = current->ObjectValueAt(i);
      if (EvalFilterNode(st.budget, cond, cond.root, child, st.root)) {
        if constexpr (ReadOnly) {
          Evaluate(st, next_seg, child, nullptr, -1, {}, false, depth + 1);
        } else {
          Evaluate(st, next_seg, child, current, -1, current->ObjectKeyAt(i), true, depth + 1);
        }
      }
    }
  }
}

template <bool ReadOnly>
static void EvalUnionSeg(EvalState<ReadOnly>& st, size_t next_seg, const UnionParams& up,
                         JsonValue* current, int depth) {
  for (const auto& member : up.members) {
    if (!st.budget.Charge()) return;
    if (member.kind == UnionMember::Kind::kIndex) {
      if (current->IsArray()) {
        int64_t resolved = ResolveIndex64(member.index, current->ArrayLen());
        if (resolved >= 0 && resolved < static_cast<int64_t>(current->ArrayLen())) {
          Evaluate(st, next_seg, st.budget.Element(current, static_cast<uint32_t>(resolved)),
                   current, static_cast<int32_t>(resolved), {}, false, depth + 1);
        }
      }
    } else if (member.kind == UnionMember::Kind::kKey) {
      if (current->IsObject()) {
        auto* child = current->ObjectGetByInternId(member.key, member.intern_key_id);
        if (child) {
          Evaluate(st, next_seg, child, current, -1, member.key, true, depth + 1);
        }
      }
    } else if (member.kind == UnionMember::Kind::kSlice) {
      EvalSlice(st, next_seg, member.slice, current, depth);
    }
  }
}

template <bool ReadOnly>
static void EvalWildcardSeg(EvalState<ReadOnly>& st, size_t next_seg, JsonValue* current, int depth) {
  if (current->IsArray()) {
    uint32_t n = current->ArrayLen();
    for (uint32_t i = 0; i < n && !st.budget.exhausted; i++) {
      Evaluate(st, next_seg, st.budget.Element(current, i), current, static_cast<int32_t>(i), {}, false, depth + 1);
    }
  } else if (current->IsObject()) {
    uint32_t n = current->ObjectLen();
    for (uint32_t i = 0; i < n && !st.budget.exhausted; i++) {
      if constexpr (ReadOnly) {
        Evaluate(st, next_seg, current->ObjectValueAt(i), nullptr, -1, {}, false, depth + 1);
      } else {
        Evaluate(st, next_seg, current->ObjectValueAt(i), current, -1, current->ObjectKeyAt(i), true, depth + 1);
      }
    }
  }
}

template <bool ReadOnly>
static void Evaluate(EvalState<ReadOnly>& st, size_t seg_idx,
                     JsonValue* current, JsonValue* parent,
                     int32_t arr_idx, std::string_view obj_key,
                     bool has_obj_key, int depth) {
  if (depth > kMaxJsonDepth || !st.budget.Charge()) return;
  if (seg_idx >= st.path.segments.size()) {
    if (!st.budget.Match()) return;
    if constexpr (ReadOnly) {
      st.results.push_back(current);
    } else {
      st.results.push_back({current, parent, arr_idx,
                            has_obj_key ? std::string(obj_key) : std::string(),
                            has_obj_key, depth});
    }
    return;
  }

  const auto& seg = st.path.segments[seg_idx];

  switch (seg.type) {
    case PathSegType::kRoot:
      Evaluate(st, seg_idx + 1, current, nullptr, -1, {}, false, depth);
      break;

    case PathSegType::kKey:
      if (current->IsObject()) {
        auto* child = current->ObjectGetByInternId(seg.key, seg.intern_key_id);
        if (child) {
          Evaluate(st, seg_idx + 1, child, current, -1, seg.key, true, depth + 1);
        }
      }
      break;

    case PathSegType::kIndex:
      if (current->IsArray()) {
        int64_t resolved = ResolveIndex64(seg.index, current->ArrayLen());
        if (resolved >= 0 && resolved < static_cast<int64_t>(current->ArrayLen())) {
          Evaluate(st, seg_idx + 1, st.budget.Element(current, static_cast<uint32_t>(resolved)),
                   current, static_cast<int32_t>(resolved), {}, false, depth + 1);
        }
      }
      break;

    case PathSegType::kSlice:
      EvalSlice(st, seg_idx + 1, seg.slice, current, depth);
      break;

    case PathSegType::kWildcard:
      EvalWildcardSeg(st, seg_idx + 1, current, depth);
      break;

    case PathSegType::kRecursive:
      EvalRecursive(st, seg_idx + 1, current, parent, arr_idx, obj_key, has_obj_key, depth);
      break;

    case PathSegType::kFilter:
      EvalFilterSeg(st, seg_idx + 1, seg.filter, current, depth);
      break;

    case PathSegType::kUnion:
      EvalUnionSeg(st, seg_idx + 1, seg.union_params, current, depth);
      break;
  }
}

static void FinalizePathFlags(JsonPath& path) {
  bool simple = true;
  int rec_count = 0;
  for (const auto& seg : path.segments) {
    if (seg.type != PathSegType::kRoot &&
        seg.type != PathSegType::kKey &&
        seg.type != PathSegType::kIndex) {
      simple = false;
    }
    if (seg.type == PathSegType::kRecursive) rec_count++;
  }
  path.is_simple = simple;
  path.has_multi_recursive = (rec_count >= 2);
}

// 128-entry LRU cache for parsed JsonPaths (Redis main thread is single-threaded)
struct PathLruCache {
  static constexpr size_t kMaxEntries = 128;

  struct Entry {
    std::string raw;
    JsonPath path;
  };

  std::list<Entry> lru;
  std::unordered_map<std::string_view, std::list<Entry>::iterator> map;

  const JsonPath* GetOrParse(std::string_view input, const char** error) {
    if (input.size() == 1) {
      if (input[0] == '$') {
        static const JsonPath kDollar = [] { return ParsePath("$").path; }();
        if (error) *error = nullptr;
        return &kDollar;
      }
      if (input[0] == '.') {
        static const JsonPath kDot = [] { return ParsePath(".").path; }();
        if (error) *error = nullptr;
        return &kDot;
      }
    }
    if (!lru.empty() && lru.front().raw == input) {
      if (error) *error = nullptr;
      return &lru.front().path;
    }
    if (input.size() > kMaxCacheablePathLen) {
      // Oversized paths bypass LRU cache using a single reusable slot
      auto pr = ParsePath(input);
      if (pr.error) {
        if (error) *error = pr.error;
        return nullptr;
      }
      oversized_slot = std::move(pr.path);
      if (error) *error = nullptr;
      return &oversized_slot;
    }
    auto it = map.find(input);
    if (it != map.end()) {
      if (it->second != lru.begin()) lru.splice(lru.begin(), lru, it->second);
      if (error) *error = nullptr;
      return &it->second->path;
    }

    auto pr = ParsePath(input);
    if (pr.error) {
      if (error) *error = pr.error;
      return nullptr;
    }

    if (lru.size() >= kMaxEntries) {
      map.erase(lru.back().raw);
      lru.pop_back();
    }

    lru.push_front({std::string(input), std::move(pr.path)});
    auto front = lru.begin();
    map.emplace(std::string_view(front->raw), front);
    if (error) *error = nullptr;
    return &front->path;
  }

  JsonPath oversized_slot;
};

} // namespace

PathParseResult ParsePath(std::string_view input) {
  PathParseResult result;

  if (input.size() > kMaxPathLen) {
    result.error = "path too long";
    return result;
  }

  if (input.empty()) {
    result.error = "empty path";
    return result;
  }

  if (input == "." || input == "$") {
    result.path.segments.push_back(MakeSeg(PathSegType::kRoot));
    result.path.is_legacy = (input != "$");
    FinalizePathFlags(result.path);
    return result;
  }

  PathParser p;
  p.pos = input.data();
  p.end = input.data() + input.size();

  if (p.Peek() == '$') {
    result.path.is_legacy = false;
    result.path.segments.push_back(MakeSeg(PathSegType::kRoot));
    p.Advance();
  } else {
    result.path.is_legacy = true;
    result.path.segments.push_back(MakeSeg(PathSegType::kRoot));
    if (p.Peek() == '.') {
      // Legacy path starts with dot
    } else if (p.Peek() != '[') {
      std::string key;
      if (ParseDotKey(p, key)) {
        PathSegment seg = MakeSeg(PathSegType::kKey);
        seg.key = std::move(key);
        result.path.segments.push_back(std::move(seg));
      }
    }
  }

  // Do not count the synthetic kRoot segment against kMaxPathSegments so that
  // leaves at depth kMaxJsonDepth (128) are addressable via $ + 128 selectors.
  auto exceeds_segment_limit = [&]() {
    return result.path.segments.size() > kMaxPathSegments + 1;
  };

  while (p.HasMore()) {
    if (result.path.segments.size() >= kMaxPathSegments + 1) {
      result.error = "path has too many segments";
      return result;
    }
    char c = p.Peek();

    if (c == '.') {
      p.Advance();
      if (p.HasMore() && p.Peek() == '.') {
        p.Advance();
        result.path.segments.push_back(MakeSeg(PathSegType::kRecursive));
        if (p.HasMore() && p.Peek() == '[') {
          if (exceeds_segment_limit()) {
            result.error = "path has too many segments";
            return result;
          }
          continue;
        }
        if (p.HasMore() && p.Peek() == '*') {
          p.Advance();
          result.path.segments.push_back(MakeSeg(PathSegType::kWildcard));
          if (exceeds_segment_limit()) {
            result.error = "path has too many segments";
            return result;
          }
          continue;
        }
        std::string key;
        if (ParseDotKey(p, key)) {
          PathSegment seg = MakeSeg(PathSegType::kKey);
          seg.key = std::move(key);
          result.path.segments.push_back(std::move(seg));
        } else {
          result.error = "expected key after '..'";
          return result;
        }
      } else if (p.HasMore() && p.Peek() == '*') {
        p.Advance();
        result.path.segments.push_back(MakeSeg(PathSegType::kWildcard));
      } else if (p.HasMore() && p.Peek() == '[') {
        if (!ParseBracketContent(p, result.path.segments)) {
          result.error = p.error;
          return result;
        }
      } else {
        std::string key;
        if (ParseDotKey(p, key)) {
          PathSegment seg = MakeSeg(PathSegType::kKey);
          seg.key = std::move(key);
          result.path.segments.push_back(std::move(seg));
        } else {
          result.error = "expected key after '.'";
          return result;
        }
      }
    } else if (c == '[') {
      if (!ParseBracketContent(p, result.path.segments)) {
        result.error = p.error;
        return result;
      }
    } else {
      result.error = "unexpected character in path";
      return result;
    }
    if (exceeds_segment_limit()) {
      result.error = "path has too many segments";
      return result;
    }
  }

  FinalizePathFlags(result.path);
  return result;
}

const JsonPath* ParsePathCached(std::string_view input, const char** error) {
  static PathLruCache cache;
  return cache.GetOrParse(input, error);
}

std::vector<PathMatch> EvaluatePath(const JsonPath& path, JsonValue* root, EvalBudget& budget) {
  MatchVec results;
  if (!root || path.segments.empty()) return results;

  // Iterative fast path for deterministic paths (only kRoot / kKey / kIndex)
  if (path.is_simple) {
    JsonValue* cur = root;
    JsonValue* parent = nullptr;
    int32_t arr_idx = -1;
    std::string_view obj_key;
    bool has_obj_key = false;

    int depth = 0;
    for (const auto& seg : path.segments) {
      if (!budget.Charge()) return results;
      if (seg.type == PathSegType::kRoot) {
        parent = nullptr;
        arr_idx = -1;
        has_obj_key = false;
        depth = 0;
      } else if (seg.type == PathSegType::kKey) {
        if (!cur->IsObject()) return results;
        JsonValue* child = cur->ObjectGetByInternId(seg.key, seg.intern_key_id);
        if (!child) return results;
        parent = cur;
        cur = child;
        arr_idx = -1;
        obj_key = seg.key;
        has_obj_key = true;
        depth++;
      } else if (seg.type == PathSegType::kIndex) {
        if (!cur->IsArray()) return results;
        int64_t r = ResolveIndex64(seg.index, cur->ArrayLen());
        if (r < 0 || r >= static_cast<int64_t>(cur->ArrayLen())) return results;
        parent = cur;
        cur = budget.Element(cur, static_cast<uint32_t>(r));
        arr_idx = static_cast<int32_t>(r);
        has_obj_key = false;
        depth++;
      }
    }
    if (!budget.Match()) return results;
    results.push_back({cur, parent, arr_idx,
                       has_obj_key ? std::string(obj_key) : std::string(),
                       has_obj_key, depth});
    return results;
  }

  EvalState<false> st{path, root, results, budget};
  Evaluate(st, 0, root, nullptr, -1, {}, false, 0);
  if (budget.exhausted) results.clear();
  return results;
}

const JsonValue* EvaluateSimplePathReadOnly(const JsonPath& path, JsonValue* root, EvalBudget& budget) {
  if (!root || path.segments.empty()) return nullptr;
  JsonValue* cur = root;
  for (const auto& seg : path.segments) {
    if (!budget.Charge()) return nullptr;
    if (seg.type == PathSegType::kKey) {
      if (!cur->IsObject()) return nullptr;
      cur = cur->ObjectGetByInternId(seg.key, seg.intern_key_id);
      if (!cur) return nullptr;
    } else if (seg.type == PathSegType::kIndex) {
      if (!cur->IsArray()) return nullptr;
      int64_t r = ResolveIndex64(seg.index, cur->ArrayLen());
      if (r < 0 || r >= static_cast<int64_t>(cur->ArrayLen())) return nullptr;
      cur = budget.Element(cur, static_cast<uint32_t>(r));
    }
  }
  if (!budget.Match()) return nullptr;
  return cur;
}

void EvaluatePathReadOnly(const JsonPath& path, JsonValue* root, EvalBudget& budget,
                          std::vector<const JsonValue*>& out) {
  out.clear();
  if (!root || path.segments.empty()) return;
  if (path.is_simple) {
    if (const JsonValue* v = EvaluateSimplePathReadOnly(path, root, budget)) {
      out.push_back(v);
    }
    return;
  }
  EvalState<true> st{path, root, out, budget};
  Evaluate(st, 0, root, nullptr, -1, {}, false, 0);
  if (budget.exhausted) out.clear();
}
