#pragma once

#include "posting_list.h"
#include "search_alloc.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct TextSearchResult {
  std::string doc_id;
  double score;
};

// Zero-copy candidate reference pairing a pointer to an index-owned doc_id string
// with a monotonic hint ID from the driving index (e.g., TagIndex or another TextIndex).
struct DocCandRef {
  const std::string* doc_id = nullptr;
  uint32_t hint_did = 0;
};

// Optional cluster-wide BM25 statistics for 2-Phase DFS exact scoring (Phase 69).
struct GlobalBm25Stats {
  uint64_t total_docs = 0;
  double avg_doc_len = 0.0;
  std::unordered_map<std::string, uint64_t> term_df;
};

class TextIndex {
  // Compact 8-byte trivially-copyable posting entry (Phase 81):
  // - bit 31 (kFlagHasPos): positions recorded (!nooffsets)
  // - bit 30 (kFlagInlinePos):
  //     * HasPos && InlinePos: bits 0..13 = tf (1..16383), bits 14..29 = single pos (0..65535)
  //     * HasPos && !InlinePos: bits 0..29 = offset in extra_pos_pool_ storing [tf, count, pos0, ...]
  //     * !HasPos: bits 0..29 = tf (up to 1B)
  struct Posting {
    static constexpr uint32_t kFlagHasPos = 1u << 31;
    static constexpr uint32_t kFlagInlinePos = 1u << 30;
    static constexpr uint32_t kPayloadMask = (1u << 30) - 1u;
    static constexpr uint32_t kInlineTfBits = 14u;
    static constexpr uint32_t kInlineTfMask = (1u << kInlineTfBits) - 1u;
    static constexpr uint32_t kInlinePosMax = (1u << 16) - 1u;

    uint32_t doc_id = 0;
    uint32_t meta = 0;

    bool HasPositions() const { return (meta & kFlagHasPos) != 0; }
    bool HasInlinePos() const {
      return (meta & (kFlagHasPos | kFlagInlinePos)) == (kFlagHasPos | kFlagInlinePos);
    }
    bool UsesExtraPool() const {
      return (meta & (kFlagHasPos | kFlagInlinePos)) == kFlagHasPos;
    }
    uint32_t ExtraOffset() const { return meta & kPayloadMask; }
    int InlineTf() const { return static_cast<int>(meta & kInlineTfMask); }
    uint32_t InlinePos() const { return (meta >> kInlineTfBits) & kInlinePosMax; }
  };
  static_assert(sizeof(Posting) == 8, "Posting must remain 8 bytes");

  struct DocTermSpan {
    uint32_t off = 0;
    uint32_t len = 0;
  };

  // Dense uint32_t doc ID table with slot reuse (allocated via ValkeyModule_Alloc)
  gemini_search::RmVector<std::string> id_to_str_;
  gemini_search::RmVector<int> doc_lengths_;
  gemini_search::RmVector<uint8_t> alive_;
  gemini_search::RmVector<DocTermSpan> doc_term_spans_;
  gemini_search::RmVector<uint32_t> flat_doc_terms_;
  size_t flat_doc_terms_dead_ = 0;
  gemini_search::RmVector<uint32_t> free_ids_;
  gemini_search::RmUnorderedMap<std::string, uint32_t> str_to_id_;
  gemini_search::RmVector<std::string> term_id_to_str_;
  gemini_search::RmVector<uint32_t> free_term_ids_;
  gemini_search::RmUnorderedMap<std::string, uint32_t> term_str_to_id_;
  size_t live_docs_ = 0;
  uint64_t total_doc_len_ = 0;
  double avg_doc_len_ = 0.0;

  // Inverted index with postings sorted by uint32_t doc_id, indexed directly by uint32_t tid.
  // TermStats packs (max_tf:31, min_dl:31, dirty:1) into a single atomic uint64_t so
  // concurrent SearchTopK() readers under shared_lock can lazily refresh dirty stats
  // without mutating term_stats_ structure or racing on non-atomic fields.
  struct TermStats {
    static constexpr uint64_t kMask31 = (1ULL << 31) - 1ULL;
    static constexpr uint64_t kDirtyBit = 1ULL << 62;

    mutable std::atomic<uint64_t> packed{0};

    TermStats() = default;
    TermStats(const TermStats& o)
        : packed(o.packed.load(std::memory_order_relaxed)) {}
    TermStats& operator=(const TermStats& o) {
      packed.store(o.packed.load(std::memory_order_relaxed),
                   std::memory_order_relaxed);
      return *this;
    }

    static uint64_t Pack(int max_tf, int min_dl, bool dirty) {
      uint64_t mtf = (max_tf > 0) ? (static_cast<uint64_t>(max_tf) & kMask31) : 0ULL;
      uint64_t mdl = (min_dl > 0) ? (static_cast<uint64_t>(min_dl) & kMask31) : 0ULL;
      return mtf | (mdl << 31) | (dirty ? kDirtyBit : 0ULL);
    }
    void Load(int& max_tf, int& min_dl, bool& dirty) const {
      uint64_t v = packed.load(std::memory_order_relaxed);
      max_tf = static_cast<int>(v & kMask31);
      min_dl = static_cast<int>((v >> 31) & kMask31);
      dirty = (v & kDirtyBit) != 0;
    }
    void Store(int max_tf, int min_dl, bool dirty) const {
      packed.store(Pack(max_tf, min_dl, dirty), std::memory_order_relaxed);
    }
  };
  gemini_search::RmVector<gemini_search::PostingList<Posting>> postings_;
  gemini_search::RmVector<TermStats> term_stats_;
  // Flat contiguous pool for multi-position postings: [count, pos0, pos1, ...].
  // Eliminates per-posting RmVector header (24B) + heap allocation overhead.
  gemini_search::RmVector<uint32_t> extra_pos_pool_;
  size_t extra_pos_dead_ = 0;
  // Lazily-built sorted / reversed term arrays for prefix & suffix wildcard queries.
  // Eliminates 2 red-black tree nodes per unique term during indexing.
  mutable std::mutex term_cache_mu_;
  mutable std::atomic<bool> sorted_terms_dirty_{true};
  mutable std::atomic<bool> reversed_terms_dirty_{true};
  mutable gemini_search::RmVector<std::string> sorted_terms_;
  mutable gemini_search::RmVector<std::string> reversed_terms_;
  gemini_search::RmUnorderedMap<std::string, gemini_search::RmSet<std::string>> stem_map_;
  gemini_search::RmUnorderedMap<uint32_t, gemini_search::RmVector<std::string>> term_stems_;
  gemini_search::RmUnorderedMap<std::string, gemini_search::RmSet<std::string>> phonetic_map_;

  void EnsureSortedTerms() const;
  void EnsureReversedTerms() const;
  void CompactExtraPosPool();
  void CompactDocTerms();

  using TermCursor = gemini_search::PostingList<Posting>::Cursor;
  struct ScoredCursor {
    TermCursor cursor;
    double idf;
  };
  std::vector<TermCursor> MatchingCursors(const std::string& term, bool use_stem, const std::string& language,
                                          size_t min_stem_len) const;
  std::vector<ScoredCursor> ScoringCursors(const std::string& term, bool use_stem, const std::string& language,
                                           size_t min_stem_len, const GlobalBm25Stats* stats) const;
  double LengthFactor(const GlobalBm25Stats* stats) const;
  bool ScoreTerm(std::vector<ScoredCursor>& lists, uint32_t did, double dl_factor, double& score) const;
  const gemini_search::PostingList<Posting>* FindPostings(const std::string& term) const {
    auto it = term_str_to_id_.find(term);
    if (it == term_str_to_id_.end()) return nullptr;
    return &postings_[it->second];
  }
  inline bool ResolveDocId(const std::string& doc_id, uint32_t hint_did, int64_t& delta, uint32_t& out_did) const {
    int64_t guess = static_cast<int64_t>(hint_did) + delta;
    if (guess >= 0 && static_cast<size_t>(guess) < id_to_str_.size()) {
      uint32_t g = static_cast<uint32_t>(guess);
      if (alive_[g] && id_to_str_[g] == doc_id) {
        out_did = g;
        return true;
      }
    }
    auto dit = str_to_id_.find(doc_id);
    if (dit == str_to_id_.end()) return false;
    out_did = dit->second;
    delta = static_cast<int64_t>(out_did) - static_cast<int64_t>(hint_did);
    return true;
  }
  int PostingTf(const Posting& p) const {
    if (!p.HasPositions()) return static_cast<int>(p.meta & Posting::kPayloadMask);
    if (p.HasInlinePos()) return p.InlineTf();
    uint32_t off = p.ExtraOffset();
    return (off < extra_pos_pool_.size()) ? static_cast<int>(extra_pos_pool_[off]) : 1;
  }
  void AppendPositions(const Posting& p, std::vector<int>& out) const {
    if (!p.HasPositions()) return;
    if (p.HasInlinePos()) {
      out.push_back(static_cast<int>(p.InlinePos()));
      return;
    }
    uint32_t off = p.ExtraOffset();
    if (off + 1 < extra_pos_pool_.size()) {
      uint32_t cnt = extra_pos_pool_[off + 1];
      out.reserve(out.size() + cnt);
      for (uint32_t i = 0; i < cnt && off + 2 + i < extra_pos_pool_.size(); i++) {
        out.push_back(static_cast<int>(extra_pos_pool_[off + 2 + i]));
      }
    }
  }
  void UpdateAvgDocLen();

 public:
  void Add(const std::string& doc_id, const std::string& text,
           bool phonetic = false, const std::string& language = "english",
           bool nofreqs = false, bool nooffsets = false,
           const std::unordered_set<std::string>* custom_dict = nullptr);
  void Remove(const std::string& doc_id);
  std::vector<TextSearchResult> Search(
      const std::vector<std::string>& terms,
      const GlobalBm25Stats* global_stats = nullptr) const;
  std::vector<TextSearchResult> SearchTopK(const std::vector<std::string>& terms,
                                           size_t k,
                                           size_t* total_hits = nullptr) const;
  std::vector<std::string> Lookup(const std::string& term) const;
  std::vector<std::string> LookupSlice(const std::string& term, size_t offset,
                                       size_t count, size_t& total_hits) const;
  std::vector<std::string> PrefixLookupSlice(const std::string& prefix,
                                             size_t offset, size_t count,
                                             size_t max_expansions,
                                             size_t& total_hits) const;
  std::vector<std::string> LookupAnd(const std::vector<std::string>& terms) const;
  // Marks matched[i] = 1 for each candidate doc_id in `cands` that contains `term`
  // (or its stem expansions when `use_stem` is true), without materializing or sorting postings.
  void MarkCandidatesMatchingTerm(const std::vector<std::string>& cands,
                                  const std::string& term,
                                  bool use_stem,
                                  const std::string& language,
                                  size_t min_stem_len,
                                  std::vector<uint8_t>& matched) const;
  void MarkCandidatesMatchingTerm(const std::vector<DocCandRef>& cands, const std::string& term, bool use_stem,
                                  const std::string& language, size_t min_stem_len,
                                  std::vector<uint8_t>& matched) const;

  // Batched multi-term candidate filter: looks up each candidate doc_id once
  // and sets bit `ti` in `hit_mask[i]` for every term `terms[ti]` present in this field.
  // Uses monotonic galloping cursors + hint_did O(1) resolution.
  void MarkCandidatesMatchingMultiTerms(const std::vector<std::string>& cands,
                                        const std::vector<std::string>& terms,
                                        bool use_stem,
                                        const std::string& language,
                                        size_t min_stem_len,
                                        uint64_t all_mask,
                                        std::vector<uint64_t>& hit_mask) const;
  void MarkCandidatesMatchingMultiTerms(const std::vector<DocCandRef>& cands, const std::vector<std::string>& terms,
                                        bool use_stem, const std::string& language, size_t min_stem_len,
                                        uint64_t all_mask, std::vector<uint64_t>& hit_mask) const;

  // Candidate-filtered BM25 scoring: updates scores[i] and sets matched[i] = 1 for matching cands[i].
  void ScoreCandidatesForTerm(const std::vector<std::string>& cands,
                              const std::string& term,
                              bool use_stem,
                              const std::string& language,
                              size_t min_stem_len,
                              double weight,
                              bool is_dismax,
                              const GlobalBm25Stats* global_stats,
                              std::vector<double>& scores,
                              std::vector<uint8_t>& matched) const;

  // Batched multi-term BM25/DISMAX scoring over zero-copy candidate references.
  // When `is_dismax` is false, accumulates term BM25 scores directly into `scores[i]` (size = cands.size()).
  // When `is_dismax` is true, stores per-term max in `term_dismax[i * terms.size() + ti]`.
  void ScoreCandidatesForMultiTerms(const std::vector<DocCandRef>& cands, const std::vector<std::string>& terms,
                                    bool use_stem, const std::string& language, size_t min_stem_len, double weight,
                                    bool is_dismax, const GlobalBm25Stats* global_stats,
                                    std::vector<uint64_t>& hit_mask, std::vector<double>& scores,
                                    std::vector<double>* term_dismax = nullptr) const;

  // Collects unique DocCandRef entries matching `term` (with optional stem expansion)
  // in ascending internal doc_id order without copying doc_id strings.
  void CollectDocRefsForTerm(const std::string& term, bool use_stem, const std::string& language, size_t min_stem_len,
                             std::vector<DocCandRef>& out) const;
  bool HasStemExpansion(const std::string& term,
                        const std::string& language = "english") const;
  std::vector<std::string> PrefixLookup(const std::string& prefix,
                                         size_t max_expansions = 200) const;
  std::vector<std::string> SuffixLookup(const std::string& suffix,
                                         size_t max_expansions = 200) const;
  std::vector<std::string> InfixLookup(const std::string& infix,
                                        size_t max_expansions = 200) const;
  std::vector<std::string> FuzzyLookup(const std::string& term, int max_dist,
                                        size_t max_expansions = 200) const;
  std::vector<TextSearchResult> PrefixSearch(
      const std::string& prefix, size_t max_expansions = 200,
      const GlobalBm25Stats* global_stats = nullptr) const;
  std::vector<TextSearchResult> SuffixSearch(
      const std::string& suffix, size_t max_expansions = 200,
      const GlobalBm25Stats* global_stats = nullptr) const;
  std::vector<TextSearchResult> InfixSearch(
      const std::string& infix, size_t max_expansions = 200,
      const GlobalBm25Stats* global_stats = nullptr) const;
  std::vector<TextSearchResult> FuzzySearch(
      const std::string& term, int max_dist, size_t max_expansions = 200,
      const GlobalBm25Stats* global_stats = nullptr) const;
  std::vector<std::string> PhraseLookup(const std::vector<std::string>& terms,
                                         int slop, bool inorder) const;
  std::vector<TextSearchResult> PhraseSearch(
      const std::vector<std::string>& terms, int slop, bool inorder,
      const GlobalBm25Stats* global_stats = nullptr) const;
  std::vector<std::string> StemLookup(const std::string& term,
                                       const std::string& language = "english",
                                       size_t min_stem_len = 3) const;
  std::vector<TextSearchResult> StemSearch(
      const std::string& term, const std::string& language = "english",
      size_t min_stem_len = 3,
      const GlobalBm25Stats* global_stats = nullptr) const;
  std::vector<std::string> PhoneticLookup(const std::string& term) const;
  std::vector<TextSearchResult> PhoneticSearch(
      const std::string& term,
      const GlobalBm25Stats* global_stats = nullptr) const;

  // Phase 69: Helpers for 2-Phase DFS term statistics collection
  uint64_t TotalDocLen() const { return total_doc_len_; }
  uint64_t TermDocFreq(const std::string& term) const;
  std::vector<std::string> ExpandPrefixTerms(const std::string& prefix,
                                             size_t max_expansions = 200) const;
  std::vector<std::string> ExpandSuffixTerms(const std::string& suffix,
                                             size_t max_expansions = 200) const;
  std::vector<std::string> ExpandInfixTerms(const std::string& infix,
                                            size_t max_expansions = 200) const;
  std::vector<std::string> ExpandFuzzyTerms(const std::string& term, int max_dist,
                                            size_t max_expansions = 200) const;
  std::vector<std::pair<std::string, size_t>> FuzzyTermsWithDf(
      const std::string& term, int max_dist, size_t max_expansions = 200) const;
  std::vector<std::string> ExpandStemTerms(const std::string& term,
                                           const std::string& language = "english",
                                           size_t min_stem_len = 3) const;
  std::vector<std::string> ExpandPhoneticTerms(const std::string& term) const;

  size_t NumTerms() const;
  size_t NumDocs() const;
  size_t TermTableSize() const { return term_id_to_str_.size(); }
  size_t MemoryUsage() const;
  size_t StemMapSize() const { return stem_map_.size(); }
  size_t PhoneticMapSize() const { return phonetic_map_.size(); }
  void Clear();

  static bool IsStopword(const std::string& term);
  static std::vector<std::string> Tokenize(const std::string& text);
  static std::vector<std::string> Tokenize(const std::string& text,
                                            const std::vector<std::string>& stopwords);
  static std::vector<std::string> TokenizeRaw(const std::string& text);
  static std::vector<std::string> TokenizeWithDict(
      const std::string& text, const std::unordered_set<std::string>& dict,
      bool filter_stopwords = false);
  static int LevenshteinDistance(const std::string& a, const std::string& b);
};

class TextFieldIndices {
  std::unordered_map<std::string, TextIndex> field_indices_;

 public:
  TextIndex& GetOrCreate(const std::string& field_name);
  const TextIndex* Get(const std::string& field_name) const;
  void Clear();
};
