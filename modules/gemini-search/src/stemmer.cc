// Clean-room Porter2 (Snowball) English stemmer.
// Based on the publicly documented algorithm at snowballstem.org/algorithms/english/stemmer.html

#include "stemmer.h"

#include <algorithm>
#include <span>
#include <string>
#include <string_view>

static bool IsVowel(char c) {
  return c == 'a' || c == 'e' || c == 'i' || c == 'o' || c == 'u';
}

static bool IsVowelY(const std::string& w, size_t i) {
  if (w[i] == 'y') return i > 0 && !IsVowel(w[i - 1]);
  return IsVowel(w[i]);
}

static bool EndsWithDouble(const std::string& w) {
  if (w.size() < 2) return false;
  char c = w.back();
  return w[w.size() - 2] == c &&
         (c == 'b' || c == 'd' || c == 'f' || c == 'g' || c == 'm' ||
          c == 'n' || c == 'p' || c == 'r' || c == 't');
}

static bool IsShortSyllable(const std::string& w, size_t i) {
  if (i == 0) return w.size() > 0 && IsVowel(w[0]) && (w.size() == 1 || !IsVowel(w[1]));
  if (i >= w.size()) return false;
  return i >= 1 && i + 1 < w.size() && !IsVowel(w[i - 1]) && IsVowelY(w, i) &&
         !IsVowel(w[i + 1]) && w[i + 1] != 'w' && w[i + 1] != 'x' && w[i + 1] != 'Y';
}

static size_t FindR(const std::string& w, size_t start) {
  for (size_t i = start; i < w.size(); i++) {
    if (i > start && IsVowelY(w, i - 1) && !IsVowelY(w, i)) return i + 1;
  }
  return w.size();
}

static bool ContainsVowel(const std::string& w, size_t start, size_t end) {
  for (size_t i = start; i < end && i < w.size(); i++) {
    if (IsVowelY(w, i)) return true;
  }
  return false;
}

static bool IsShortWord(const std::string& w, size_t r1) {
  if (r1 < w.size()) return false;
  if (w.size() < 2) return true;
  return IsShortSyllable(w, w.size() - 2);
}

static constexpr std::string_view kExceptions[][2] = {
    {"skis", "ski"},     {"skies", "sky"}, {"dying", "die"},   {"lying", "lie"}, {"tying", "tie"},    {"idly", "idl"},
    {"gently", "gentl"}, {"ugly", "ugli"}, {"early", "earli"}, {"only", "onli"}, {"singly", "singl"},
};

static constexpr std::string_view kExceptions2[] = {
    "inning", "outing", "canning", "herring", "earring", "proceed", "exceed", "succeed",
};

static constexpr std::string_view kInvariant[] = {
    "sky", "news", "howe", "atlas", "cosmos", "bias", "andes",
};

namespace {

struct EnglishRegions {
  size_t r1;
  size_t r2;
};

EnglishRegions FindEnglishRegions(const std::string& w) {
  size_t r1 = FindR(w, 0);
  // Both boundaries are fixed before any suffix removal. The prefix adjustment
  // applies only to R1, so it must not change where the R2 scan starts.
  const size_t r2 = FindR(w, r1);
  if (w.starts_with("gener") || w.starts_with("arsen")) {
    r1 = std::max<size_t>(r1, 5);
  } else if (w.starts_with("commun")) {
    r1 = std::max<size_t>(r1, 6);
  }
  return {r1, r2};
}

struct SuffixRule {
  std::string_view suffix;
  std::string_view replacement = "";
};

// The first match wins. The returned rule belongs to a static table, never to
// the word, which the caller may then resize.
const SuffixRule* MatchSuffix(std::string_view text, std::span<const SuffixRule> rules) {
  if (text.empty()) return nullptr;
  for (const auto& rule : rules) {
    if (text.back() == rule.suffix.back() && text.ends_with(rule.suffix)) return &rule;
  }
  return nullptr;
}

void ReplaceSuffix(std::string& w, const SuffixRule& rule) {
  w.replace(w.size() - rule.suffix.size(), rule.suffix.size(), rule.replacement);
}

// Steps 1b and 2 choose a suffix in the whole word first. A match outside R1
// prevents fallback to a shorter suffix even though the word stays unchanged.
bool ApplyFirstMatchInR1(std::string& w, size_t r1, std::span<const SuffixRule> rules) {
  const auto* rule = MatchSuffix(w, rules);
  if (!rule) return false;
  if (w.size() - rule->suffix.size() >= r1) ReplaceSuffix(w, *rule);
  return true;
}

// Step 0 and step 1a: remove a possessive before processing plurals.
void StripPossessiveAndPlural(std::string& w) {
  if (w.ends_with("'s'")) {
    w.resize(w.size() - 3);
  } else if (w.ends_with("'s")) {
    w.resize(w.size() - 2);
  } else if (w.ends_with('\'')) {
    w.pop_back();
  }

  if (w.ends_with("sses")) {
    w.resize(w.size() - 2);
  } else if (w.ends_with("ied") || w.ends_with("ies")) {
    w.resize(w.size() - (w.size() > 4 ? 2 : 1));
  } else if (w.size() > 2 && w.back() == 's' && !w.ends_with("us") && !w.ends_with("ss") &&
             ContainsVowel(w, 0, w.size() - 2)) {
    w.pop_back();
  }
}

// Step 1b: only a vowel-bearing stem stripped of ed/ing (with optional ly)
// receives the extra short-word or doubled-consonant adjustment.
void StripVerbEnding(std::string& w, size_t r1) {
  static constexpr SuffixRule kEed[] = {{"eedly", "ee"}, {"eed", "ee"}};
  if (ApplyFirstMatchInR1(w, r1, kEed)) return;

  static constexpr SuffixRule kEndings[] = {{"ingly"}, {"edly"}, {"ing"}, {"ed"}};
  const auto* rule = MatchSuffix(w, kEndings);
  if (!rule) return;
  const size_t base = w.size() - rule->suffix.size();
  if (!ContainsVowel(w, 0, base)) return;
  w.resize(base);
  if (w.ends_with("at") || w.ends_with("bl") || w.ends_with("iz")) {
    w += 'e';
  } else if (EndsWithDouble(w)) {
    w.pop_back();
  } else if (IsShortWord(w, r1)) {
    w += 'e';
  }
}

// Step 2 preserves the existing index's suffix choices: ogi has no extra
// preceding-letter test, and fulli falls through to the restricted li rule.
void RewriteDerivationalSuffix(std::string& w, size_t r1) {
  static constexpr SuffixRule kRules[] = {
      {"ational", "ate"}, {"tional", "tion"}, {"enci", "ence"},   {"anci", "ance"}, {"izer", "ize"},
      {"ogi", "og"},      {"bli", "ble"},     {"alli", "al"},     {"entli", "ent"}, {"eli", "e"},
      {"ousli", "ous"},   {"ization", "ize"}, {"ation", "ate"},   {"ator", "ate"},  {"alism", "al"},
      {"iveness", "ive"}, {"fulness", "ful"}, {"ousness", "ous"}, {"aliti", "al"},  {"iviti", "ive"},
      {"biliti", "ble"},
  };
  if (ApplyFirstMatchInR1(w, r1, kRules)) return;
  constexpr std::string_view kValidLiEndings = "cdeghkmnrt";
  if (w.size() >= 3 && w.ends_with("li") && w.size() - 2 >= r1 &&
      kValidLiEndings.find(w[w.size() - 3]) != std::string_view::npos) {
    w.resize(w.size() - 2);
  }
}

// Steps 3 and 4 search within the region, so a shorter overlapping suffix
// can still match when a longer one falls outside it (e.g. ement, ment, ent).
void StripRegionalSuffixes(std::string& w, EnglishRegions regions) {
  static constexpr SuffixRule kStep3[] = {
      {"ational", "ate"}, {"tional", "tion"}, {"alize", "al"}, {"icate", "ic"},
      {"iciti", "ic"},    {"ical", "ic"},     {"ful"},         {"ness"},
  };
  if (w.size() > regions.r1) {
    if (const auto* rule = MatchSuffix(std::string_view(w).substr(regions.r1), kStep3)) {
      ReplaceSuffix(w, *rule);
    } else if (w.ends_with("ative") && w.size() - 5 >= regions.r2) {
      w.resize(w.size() - 5);
    }
  }

  static constexpr SuffixRule kStep4[] = {
      {"al"},   {"ance"}, {"ence"}, {"er"},  {"ic"},  {"able"}, {"ible"}, {"ant"}, {"ement"},
      {"ment"}, {"ent"},  {"ism"},  {"ate"}, {"iti"}, {"ous"},  {"ive"},  {"ize"},
  };
  if (w.size() <= regions.r2) return;
  const auto tail = std::string_view(w).substr(regions.r2);
  if (const auto* rule = MatchSuffix(tail, kStep4)) {
    ReplaceSuffix(w, *rule);
  } else if (tail.ends_with("ion") && w.size() >= 4) {
    const char prev = w[w.size() - 4];
    if (prev == 's' || prev == 't') w.resize(w.size() - 3);
  }
}

// Step 5: only e is eligible. The index's double-consonant set excludes l.
void StripFinalE(std::string& w, EnglishRegions regions) {
  if (!w.ends_with('e')) return;
  const size_t start = w.size() - 1;
  if (start >= regions.r2 || (start >= regions.r1 && !IsShortSyllable(w, w.size() - 3))) w.pop_back();
}

}  // namespace

std::string StemEnglish(const std::string& word) {
  if (word.size() <= 2) return word;
  for (const auto& [from, to] : kExceptions) {
    if (word == from) return std::string(to);
  }
  for (const auto& invariant : kInvariant) {
    if (word == invariant) return word;
  }

  std::string w = word;
  if (w.front() == '\'') w.erase(0, 1);
  for (size_t i = 0; i < w.size(); ++i) {
    if (w[i] == 'y' && (i == 0 || IsVowel(w[i - 1]))) w[i] = 'Y';
  }

  const auto regions = FindEnglishRegions(w);
  StripPossessiveAndPlural(w);
  if (w.empty()) return w;
  for (const auto& exception : kExceptions2) {
    if (w == exception) return w;
  }

  StripVerbEnding(w, regions.r1);
  // Step 1c
  if (w.size() > 2 && (w.back() == 'y' || w.back() == 'Y') && !IsVowel(w[w.size() - 2])) w.back() = 'i';
  RewriteDerivationalSuffix(w, regions.r1);
  StripRegionalSuffixes(w, regions);
  StripFinalE(w, regions);
  std::replace(w.begin(), w.end(), 'Y', 'y');
  return w;
}

static std::string StripSuffixList(const std::string& word,
                                   const char* const* suffixes,
                                   size_t count, size_t min_stem_len) {
  std::string w;
  w.reserve(word.size());
  for (auto c : word) {
    w += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  if (w.size() <= min_stem_len) return w;
  for (size_t i = 0; i < count; i++) {
    std::string_view suf(suffixes[i]);
    if (w.size() > suf.size() && w.size() - suf.size() >= min_stem_len &&
        w.compare(w.size() - suf.size(), suf.size(), suf) == 0) {
      return w.substr(0, w.size() - suf.size());
    }
  }
  return w;
}

std::string StemFrench(const std::string& word) {
  static constexpr const char* kSuffixes[] = {
      "ements", "ations", "ismes", "ables", "iques", "euses",
      "ement", "ation", "isme", "able", "ique", "euse",
      "ments", "ions", "ment", "ion", "ant", "ent",
      "ais", "ait", "er", "ir", "es", "e", "s",
  };
  return StripSuffixList(word, kSuffixes, sizeof(kSuffixes) / sizeof(kSuffixes[0]), 3);
}

std::string StemGerman(const std::string& word) {
  static constexpr const char* kSuffixes[] = {
      "lichkeiten", "lichkeit", "keiten", "heiten", "lichen", "ischen", "ungen",
      "keit", "heit", "lich", "isch", "ung",
      "ern", "em", "en", "er", "es", "e", "s",
  };
  return StripSuffixList(word, kSuffixes, sizeof(kSuffixes) / sizeof(kSuffixes[0]), 3);
}

std::string StemSpanish(const std::string& word) {
  static constexpr const char* kSuffixes[] = {
      "amientos", "imientos", "aciones", "adores", "idades",
      "amiento", "imiento", "acion", "ador", "idad",
      "mente", "iendo", "ando", "ados", "idos", "ado", "ido",
      "es", "s",
  };
  return StripSuffixList(word, kSuffixes, sizeof(kSuffixes) / sizeof(kSuffixes[0]), 3);
}

static std::string LowerLang(const std::string& lang) {
  std::string out;
  out.reserve(lang.size());
  for (auto c : lang) {
    out += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return out;
}

bool IsSupportedStemLanguage(const std::string& language) {
  std::string l = LowerLang(language);
  return l == "english" || l == "french" || l == "german" || l == "spanish";
}

std::string StemWord(const std::string& word, const std::string& language) {
  std::string l = LowerLang(language);
  if (l == "french") return StemFrench(word);
  if (l == "german") return StemGerman(word);
  if (l == "spanish") return StemSpanish(word);
  return StemEnglish(word);
}
