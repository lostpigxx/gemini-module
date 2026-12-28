#pragma once

#include <cstddef>
#include <cstdint>

namespace json_number {

enum class Syntax { kDocument, kFilter };
enum class Kind { kSigned, kUnsigned, kDouble };

struct Number {
  Kind kind;
  int64_t integer;
  uint64_t unsigned_integer;
  double floating;
};

inline bool HasDigit(const char* p, const char* end) {
  return p < end && *p >= '0' && *p <= '9';
}

// The caller has already checked the first digit.
inline const char* SkipDigits(const char* p, const char* end) {
  do {
    ++p;
  } while (HasDigit(p, end));
  return p;
}

inline uint64_t AppendDigit(uint64_t value, char digit) {
  return value * 10 + static_cast<uint64_t>(digit - '0');
}

// Accumulate the first 19 digits, which always fit in a uint64_t. A
// possible twentieth digit is checked separately before multiplication.
inline const char* ScanInteger(const char* p, const char* end, uint64_t& value) {
  const char* first = p;
  value = static_cast<uint64_t>(*p++ - '0');
  while (HasDigit(p, end)) {
    if (p - first == 19) return SkipDigits(p, end);
    value = AppendDigit(value, *p);
    ++p;
  }
  return p;
}

// The filter scanner has already validated these digits. Accumulate only
// the prefix that is known to fit in a uint64_t (at most 19 digits).
inline uint64_t ReadMagnitude(const char* first, const char* last) {
  uint64_t value = 0;
  for (; first < last; ++first) value = AppendDigit(value, *first);
  return value;
}

// Documents provide the magnitude from ScanInteger. Filters allow zero
// padding and need only accumulate when the token fits in 20 digits.
template <Syntax syntax>
inline bool TryInteger(const char* first, const char* last, bool negative, uint64_t value, Number& out) {
  if constexpr (syntax == Syntax::kFilter) {
    while (*first == '0' && first + 1 < last) ++first;
  }
  const auto count = last - first;
  if (count > 20) return false;
  if (count == 20) {
    if (negative) return false;
    if constexpr (syntax == Syntax::kFilter) value = ReadMagnitude(first, first + 19);
    const auto digit = static_cast<uint64_t>(last[-1] - '0');
    if (value > UINT64_MAX / 10 || (value == UINT64_MAX / 10 && digit > UINT64_MAX % 10)) return false;
    out.kind = Kind::kUnsigned;
    out.unsigned_integer = value * 10 + digit;
    return true;
  }

  if constexpr (syntax == Syntax::kFilter) value = ReadMagnitude(first, last);
  if (value <= INT64_MAX) {
    out.kind = Kind::kSigned;
    out.integer = negative ? -static_cast<int64_t>(value) : static_cast<int64_t>(value);
  } else if (!negative) {
    out.kind = Kind::kUnsigned;
    out.unsigned_integer = value;
  } else if (value == static_cast<uint64_t>(INT64_MAX) + 1) {
    out.kind = Kind::kSigned;
    out.integer = INT64_MIN;
  } else {
    return false;
  }
  return true;
}

// Parse one token in [pos, end). Syntax errors leave pos at the start.
// Conversion errors leave it at the end. Only the field selected by kind
// is valid on success. Filters pass a temporary cursor to roll back both.
template <Syntax syntax, auto ParseDouble>
const char* Parse(const char*& pos, const char* end, Number& out) {
  const char* start = pos;
  const bool negative = pos < end && *pos == '-';
  const char* first = negative ? pos + 1 : pos;
  if (!HasDigit(first, end)) return "invalid number";
  // Documents often contain homogeneous integer arrays. Accumulate while
  // scanning there. Filters only need the magnitude for integer literals.
  uint64_t value = 0;
  const char* digits_end;
  if constexpr (syntax == Syntax::kDocument) {
    if (*first == '0' && HasDigit(first + 1, end)) return "leading zeros not allowed";
    digits_end = ScanInteger(first, end, value);
  } else {
    digits_end = SkipDigits(first, end);
  }
  const char* p = digits_end;
  if (p < end && *p == '.') {
    ++p;
    if (!HasDigit(p, end)) return "expected digit after decimal point";
    p = SkipDigits(p, end);
  }
  if (p < end && (*p == 'e' || *p == 'E')) {
    ++p;
    if (p < end && (*p == '+' || *p == '-')) ++p;
    if (!HasDigit(p, end)) return "expected digit in exponent";
    p = SkipDigits(p, end);
  }

  pos = p;
  if (p == digits_end && TryInteger<syntax>(first, digits_end, negative, value, out)) return nullptr;
  if (!ParseDouble(start, p, out.floating)) return "invalid number";
  out.kind = Kind::kDouble;
  return nullptr;
}

}  // namespace json_number
