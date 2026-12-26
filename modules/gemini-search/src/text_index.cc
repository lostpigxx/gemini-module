#include "text_index.h"
#include "phonetic.h"
#include "stemmer.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <set>
#include <unordered_set>

static const std::unordered_set<std::string> kStopWords = {
    "a",    "an",   "and",  "are",  "as",   "at",   "be",   "but",
    "by",   "for",  "if",   "in",   "into", "is",   "it",   "no",
    "not",  "of",   "on",   "or",   "such", "that", "the",  "their",
    "then", "there","these","they", "this", "to",   "was",  "will",
    "with",
};

static bool DecodeUtf8(const std::string& s, size_t pos, uint32_t& cp,
                       size_t& byte_len) {
  if (pos >= s.size()) return false;
  unsigned char c0 = static_cast<unsigned char>(s[pos]);
  if (c0 < 0x80) {
    cp = c0;
    byte_len = 1;
    return true;
  }
  if ((c0 & 0xE0) == 0xC0 && pos + 1 < s.size()) {
    unsigned char c1 = static_cast<unsigned char>(s[pos + 1]);
    if ((c1 & 0xC0) == 0x80) {
      cp = ((c0 & 0x1Fu) << 6) | (c1 & 0x3Fu);
      byte_len = 2;
      return true;
    }
  } else if ((c0 & 0xF0) == 0xE0 && pos + 2 < s.size()) {
    unsigned char c1 = static_cast<unsigned char>(s[pos + 1]);
    unsigned char c2 = static_cast<unsigned char>(s[pos + 2]);
    if ((c1 & 0xC0) == 0x80 && (c2 & 0xC0) == 0x80) {
      cp = ((c0 & 0x0Fu) << 12) | ((c1 & 0x3Fu) << 6) | (c2 & 0x3Fu);
      byte_len = 3;
      return true;
    }
  } else if ((c0 & 0xF8) == 0xF0 && pos + 3 < s.size()) {
    unsigned char c1 = static_cast<unsigned char>(s[pos + 1]);
    unsigned char c2 = static_cast<unsigned char>(s[pos + 2]);
    unsigned char c3 = static_cast<unsigned char>(s[pos + 3]);
    if ((c1 & 0xC0) == 0x80 && (c2 & 0xC0) == 0x80 && (c3 & 0xC0) == 0x80) {
      cp = ((c0 & 0x07u) << 18) | ((c1 & 0x3Fu) << 12) |
           ((c2 & 0x3Fu) << 6) | (c3 & 0x3Fu);
      byte_len = 4;
      return true;
    }
  }
  cp = c0;
  byte_len = 1;
  return true;
}

static bool IsCjkCodepoint(uint32_t cp) {
  return (cp >= 0x4E00 && cp <= 0x9FFF) ||  // CJK Unified Ideographs
         (cp >= 0x3400 && cp <= 0x4DBF) ||  // CJK Extension A
         (cp >= 0xF900 && cp <= 0xFAFF) ||  // CJK Compatibility Ideographs
         (cp >= 0x3040 && cp <= 0x30FF) ||  // Hiragana & Katakana
         (cp >= 0xAC00 && cp <= 0xD7AF);    // Hangul Syllables
}

static std::vector<std::string> TokenizeImpl(
    const std::string& text, bool filter_stopwords,
    const std::unordered_set<std::string>* custom_sw = nullptr,
    const std::unordered_set<std::string>* custom_dict = nullptr) {
  std::vector<std::string> tokens;
  const auto& sw = custom_sw ? *custom_sw : kStopWords;
  size_t i = 0;
  while (i < text.size()) {
    unsigned char ch = static_cast<unsigned char>(text[i]);
    if (ch < 0x80) {
      if (!std::isalnum(ch)) {
        i++;
        continue;
      }
      size_t start = i;
      while (i < text.size() &&
             static_cast<unsigned char>(text[i]) < 0x80 &&
             std::isalnum(static_cast<unsigned char>(text[i]))) {
        i++;
      }
      std::string token;
      token.reserve(i - start);
      for (size_t j = start; j < i; j++) {
        token += static_cast<char>(std::tolower(static_cast<unsigned char>(text[j])));
      }
      if (!token.empty() && (!filter_stopwords || sw.find(token) == sw.end())) {
        tokens.push_back(std::move(token));
      }
    } else {
      uint32_t cp = 0;
      size_t blen = 0;
      DecodeUtf8(text, i, cp, blen);
      if (!IsCjkCodepoint(cp)) {
        i += blen;
        continue;
      }
      // Collect contiguous CJK run
      std::vector<std::string> cjk_chars;
      while (i < text.size()) {
        uint32_t c2 = 0;
        size_t l2 = 0;
        DecodeUtf8(text, i, c2, l2);
        if (!IsCjkCodepoint(c2)) break;
        cjk_chars.push_back(text.substr(i, l2));
        i += l2;
      }
      if (custom_dict && !custom_dict->empty()) {
        // Phase 54: Forward Maximum Matching (FMM) with bigram fallback
        size_t n = cjk_chars.size();
        size_t pos = 0;
        bool prev_was_bigram = false;
        while (pos < n) {
          bool matched = false;
          size_t max_len = std::min(n - pos, size_t{16});
          for (size_t len = max_len; len >= 2; len--) {
            std::string cand;
            for (size_t k = 0; k < len; k++) cand += cjk_chars[pos + k];
            if (custom_dict->find(cand) != custom_dict->end()) {
              if (!filter_stopwords || sw.find(cand) == sw.end()) {
                tokens.push_back(std::move(cand));
              }
              pos += len;
              matched = true;
              prev_was_bigram = false;
              break;
            }
          }
          if (!matched) {
            if (pos + 1 < n) {
              std::string bigram = cjk_chars[pos] + cjk_chars[pos + 1];
              if (!filter_stopwords || sw.find(bigram) == sw.end()) {
                tokens.push_back(std::move(bigram));
              }
              prev_was_bigram = true;
              pos += 1;
            } else {
              if (!prev_was_bigram) {
                if (!filter_stopwords || sw.find(cjk_chars[pos]) == sw.end()) {
                  tokens.push_back(cjk_chars[pos]);
                }
              }
              pos += 1;
            }
          }
        }
      } else if (cjk_chars.size() == 1) {
        if (!filter_stopwords || sw.find(cjk_chars[0]) == sw.end()) {
          tokens.push_back(std::move(cjk_chars[0]));
        }
      } else {
        for (size_t ci = 0; ci + 1 < cjk_chars.size(); ci++) {
          std::string bigram = cjk_chars[ci] + cjk_chars[ci + 1];
          if (!filter_stopwords || sw.find(bigram) == sw.end()) {
            tokens.push_back(std::move(bigram));
          }
        }
      }
    }
  }
  return tokens;
}

bool TextIndex::IsStopword(const std::string& term) { return kStopWords.count(term) != 0; }

std::vector<std::string> TextIndex::Tokenize(const std::string& text) {
  return TokenizeImpl(text, true);
}

std::vector<std::string> TextIndex::Tokenize(const std::string& text,
                                              const std::vector<std::string>& stopwords) {
  std::unordered_set<std::string> sw_set(stopwords.begin(), stopwords.end());
  return TokenizeImpl(text, true, &sw_set);
}

std::vector<std::string> TextIndex::TokenizeRaw(const std::string& text) {
  return TokenizeImpl(text, false);
}

std::vector<std::string> TextIndex::TokenizeWithDict(
    const std::string& text, const std::unordered_set<std::string>& dict,
    bool filter_stopwords) {
  return TokenizeImpl(text, filter_stopwords, nullptr, &dict);
}

void TextIndex::UpdateAvgDocLen() {
  if (live_docs_ == 0) {
    avg_doc_len_ = 0.0;
    return;
  }
  avg_doc_len_ = static_cast<double>(total_doc_len_) / static_cast<double>(live_docs_);
}

void TextIndex::Add(const std::string& doc_id, const std::string& text,
                    bool phonetic, const std::string& language,
                    bool nofreqs, bool nooffsets,
                    const std::unordered_set<std::string>* custom_dict) {
  Remove(doc_id);
  auto tokens = (custom_dict && !custom_dict->empty())
                    ? TokenizeWithDict(text, *custom_dict, false)
                    : TokenizeRaw(text);

  uint32_t did = 0;
  if (!free_ids_.empty()) {
    did = free_ids_.back();
    free_ids_.pop_back();
    id_to_str_[did] = doc_id;
    doc_lengths_[did] = static_cast<int>(tokens.size());
    alive_[did] = 1;
    doc_term_spans_[did] = {0, 0};
  } else {
    did = static_cast<uint32_t>(id_to_str_.size());
    id_to_str_.push_back(doc_id);
    doc_lengths_.push_back(static_cast<int>(tokens.size()));
    alive_.push_back(1);
    doc_term_spans_.push_back({0, 0});
  }
  str_to_id_[doc_id] = did;
  live_docs_++;
  total_doc_len_ += tokens.size();
  UpdateAvgDocLen();

  struct TermInfo {
    int tf = 0;
    uint32_t first_pos = 0;
    uint32_t pos_count = 0;
    std::vector<uint32_t> extra_pos;
  };
  std::unordered_map<std::string, TermInfo> tf_map;
  for (int i = 0; i < static_cast<int>(tokens.size()); i++) {
    auto& info = tf_map[tokens[i]];
    info.tf = nofreqs ? 1 : (info.tf + 1);
    if (!nooffsets) {
      if (info.pos_count == 0) {
        info.first_pos = static_cast<uint32_t>(i);
      } else {
        if (info.pos_count == 1) info.extra_pos.push_back(info.first_pos);
        info.extra_pos.push_back(static_cast<uint32_t>(i));
      }
      info.pos_count++;
    }
  }

  if (flat_doc_terms_.size() + tf_map.size() > std::numeric_limits<uint32_t>::max()) {
    CompactDocTerms();
  }
  uint32_t span_off = static_cast<uint32_t>(flat_doc_terms_.size());
  uint32_t span_len = 0;
  flat_doc_terms_.reserve(flat_doc_terms_.size() + tf_map.size());
  for (auto& [term, info] : tf_map) {
    uint32_t tid = 0;
    auto tit = term_str_to_id_.find(term);
    if (tit != term_str_to_id_.end()) {
      tid = tit->second;
    } else if (!free_term_ids_.empty()) {
      tid = free_term_ids_.back();
      free_term_ids_.pop_back();
      term_id_to_str_[tid] = term;
      term_str_to_id_.emplace(term, tid);
      postings_[tid] = {};
      term_stats_[tid].Store(0, 0, false);
    } else {
      tid = static_cast<uint32_t>(term_id_to_str_.size());
      term_id_to_str_.push_back(term);
      term_str_to_id_.emplace(term, tid);
      postings_.emplace_back();
      term_stats_.emplace_back();
    }
    flat_doc_terms_.push_back(tid);
    span_len++;
    auto& vec = postings_[tid];
    if (vec.empty()) {
      sorted_terms_dirty_.store(true, std::memory_order_relaxed);
      reversed_terms_dirty_.store(true, std::memory_order_relaxed);
    }
    Posting p;
    p.doc_id = did;
    uint32_t tf_clamped =
        static_cast<uint32_t>(std::min(info.tf, static_cast<int>(Posting::kPayloadMask)));
    if (info.pos_count == 0) {
      p.meta = tf_clamped;
    } else if (info.pos_count == 1 &&
               tf_clamped <= Posting::kInlineTfMask &&
               info.first_pos <= Posting::kInlinePosMax) {
      p.meta = Posting::kFlagHasPos | Posting::kFlagInlinePos |
               (info.first_pos << Posting::kInlineTfBits) | tf_clamped;
    } else {
      uint32_t cnt = (info.pos_count == 1) ? 1u : static_cast<uint32_t>(info.extra_pos.size());
      if (extra_pos_pool_.size() + 2U + cnt > Posting::kPayloadMask) {
        CompactExtraPosPool();
      }
      if (extra_pos_pool_.size() + 2U + cnt <= Posting::kPayloadMask) {
        uint32_t off = static_cast<uint32_t>(extra_pos_pool_.size());
        extra_pos_pool_.push_back(tf_clamped);
        extra_pos_pool_.push_back(cnt);
        if (info.pos_count == 1) {
          extra_pos_pool_.push_back(info.first_pos);
        } else {
          extra_pos_pool_.insert(extra_pos_pool_.end(),
                                 info.extra_pos.begin(), info.extra_pos.end());
        }
        p.meta = Posting::kFlagHasPos | off;
      } else {
        // Pool saturated at 30-bit offset limit: degrade gracefully to clamped inline pos.
        uint32_t tf_i = std::min(tf_clamped, Posting::kInlineTfMask);
        uint32_t pos_i = std::min(info.first_pos, Posting::kInlinePosMax);
        p.meta = Posting::kFlagHasPos | Posting::kFlagInlinePos |
                 (pos_i << Posting::kInlineTfBits) | tf_i;
      }
    }
    vec.Insert(p);
    auto& st = term_stats_[tid];
    int dl = doc_lengths_[did];
    int cur_mtf = 0, cur_mdl = 0;
    bool cur_dirty = false;
    st.Load(cur_mtf, cur_mdl, cur_dirty);
    if (cur_mtf == 0 && cur_mdl == 0) {
      st.Store(info.tf, dl, false);
    } else {
      if (info.tf > cur_mtf) cur_mtf = info.tf;
      if (dl < cur_mdl) cur_mdl = dl;
      st.Store(cur_mtf, cur_mdl, cur_dirty);
    }
    auto stemmed = StemWord(term, language);
    if (stemmed != term) {
      stem_map_[stemmed].insert(term);
      auto& stems = term_stems_[tid];
      if (std::find(stems.begin(), stems.end(), stemmed) == stems.end()) {
        stems.push_back(stemmed);
      }
    }
    if (phonetic) {
      auto [p1, p2] = DoubleMetaphone(term);
      if (!p1.empty()) phonetic_map_[p1].insert(term);
      if (!p2.empty() && p2 != p1) phonetic_map_[p2].insert(term);
    }
  }
  doc_term_spans_[did] = {span_off, span_len};
}

void TextIndex::Remove(const std::string& doc_id) {
  auto it = str_to_id_.find(doc_id);
  if (it == str_to_id_.end()) return;
  uint32_t did = it->second;
  str_to_id_.erase(it);

  total_doc_len_ -= static_cast<uint64_t>(doc_lengths_[did]);
  live_docs_--;
  UpdateAvgDocLen();

  DocTermSpan span = doc_term_spans_[did];
  for (uint32_t si = 0; si < span.len; si++) {
    uint32_t tid = flat_doc_terms_[span.off + si];
    if (tid >= postings_.size()) continue;
    auto& vec = postings_[tid];
    if (vec.empty()) continue;
    Posting removed;
    if (vec.Remove(did, &removed)) {
      int removed_tf = PostingTf(removed);
      if (removed.UsesExtraPool()) {
        uint32_t off = removed.ExtraOffset();
        if (off + 1 < extra_pos_pool_.size()) {
          extra_pos_dead_ += 2U + static_cast<size_t>(extra_pos_pool_[off + 1]);
        }
      }
      if (!vec.empty()) {
        int cur_mtf = 0, cur_mdl = 0;
        bool cur_dirty = false;
        term_stats_[tid].Load(cur_mtf, cur_mdl, cur_dirty);
        if (removed_tf >= cur_mtf || doc_lengths_[did] <= cur_mdl) {
          term_stats_[tid].Store(cur_mtf, cur_mdl, true);
        }
      }
    }
    if (vec.empty()) {
      vec = {};
      term_stats_[tid].Store(0, 0, false);
      const std::string& term = term_id_to_str_[tid];
      sorted_terms_dirty_.store(true, std::memory_order_relaxed);
      reversed_terms_dirty_.store(true, std::memory_order_relaxed);
      auto ts_it = term_stems_.find(tid);
      if (ts_it != term_stems_.end()) {
        for (const auto& stemmed : ts_it->second) {
          auto sm_it = stem_map_.find(stemmed);
          if (sm_it != stem_map_.end()) {
            sm_it->second.erase(term);
            if (sm_it->second.empty()) stem_map_.erase(sm_it);
          }
        }
        term_stems_.erase(ts_it);
      }
      if (!phonetic_map_.empty()) {
        auto [p1, p2] = DoubleMetaphone(term);
        if (!p1.empty()) {
          auto pm_it = phonetic_map_.find(p1);
          if (pm_it != phonetic_map_.end()) {
            pm_it->second.erase(term);
            if (pm_it->second.empty()) phonetic_map_.erase(pm_it);
          }
        }
        if (!p2.empty() && p2 != p1) {
          auto pm_it = phonetic_map_.find(p2);
          if (pm_it != phonetic_map_.end()) {
            pm_it->second.erase(term);
            if (pm_it->second.empty()) phonetic_map_.erase(pm_it);
          }
        }
      }
      term_str_to_id_.erase(term);
      std::string().swap(term_id_to_str_[tid]);
      free_term_ids_.push_back(tid);
    }
  }

  flat_doc_terms_dead_ += span.len;
  doc_term_spans_[did] = {0, 0};
  id_to_str_[did].clear();
  doc_lengths_[did] = 0;
  alive_[did] = 0;
  free_ids_.push_back(did);

  if (extra_pos_dead_ > 1024 && extra_pos_dead_ * 2 > extra_pos_pool_.size()) {
    CompactExtraPosPool();
  }
  if (flat_doc_terms_dead_ > 1024 && flat_doc_terms_dead_ * 2 > flat_doc_terms_.size()) {
    CompactDocTerms();
  }
}

void TextIndex::CompactDocTerms() {
  if (flat_doc_terms_dead_ == 0) return;
  gemini_search::RmVector<uint32_t> new_pool;
  if (flat_doc_terms_.size() > flat_doc_terms_dead_) {
    new_pool.reserve(flat_doc_terms_.size() - flat_doc_terms_dead_);
  }
  for (uint32_t did = 0; did < doc_term_spans_.size(); did++) {
    if (!alive_[did] || doc_term_spans_[did].len == 0) {
      doc_term_spans_[did] = {0, 0};
      continue;
    }
    uint32_t old_off = doc_term_spans_[did].off;
    uint32_t len = doc_term_spans_[did].len;
    uint32_t new_off = static_cast<uint32_t>(new_pool.size());
    new_pool.insert(new_pool.end(),
                    flat_doc_terms_.begin() + old_off,
                    flat_doc_terms_.begin() + old_off + len);
    doc_term_spans_[did] = {new_off, len};
  }
  flat_doc_terms_.swap(new_pool);
  flat_doc_terms_dead_ = 0;
}

void TextIndex::CompactExtraPosPool() {
  if (extra_pos_dead_ == 0) return;
  gemini_search::RmVector<uint32_t> new_pool;
  if (extra_pos_pool_.size() > extra_pos_dead_) {
    new_pool.reserve(extra_pos_pool_.size() - extra_pos_dead_);
  }
  for (auto& vec : postings_) {
    vec.Update([&](Posting& p) {
      if (!p.UsesExtraPool()) return;
      uint32_t old_off = p.ExtraOffset();
      if (old_off + 1 < extra_pos_pool_.size()) {
        uint32_t tf_val = extra_pos_pool_[old_off];
        uint32_t cnt = extra_pos_pool_[old_off + 1];
        if (old_off + 2U + cnt <= extra_pos_pool_.size()) {
          uint32_t new_off = static_cast<uint32_t>(new_pool.size());
          new_pool.push_back(tf_val);
          new_pool.push_back(cnt);
          new_pool.insert(new_pool.end(),
                          extra_pos_pool_.begin() + old_off + 2,
                          extra_pos_pool_.begin() + old_off + 2 + cnt);
          p.meta = Posting::kFlagHasPos | new_off;
        }
      }
    });
  }
  extra_pos_pool_.swap(new_pool);
  extra_pos_dead_ = 0;
}

std::vector<TextSearchResult> TextIndex::Search(
    const std::vector<std::string>& terms,
    const GlobalBm25Stats* global_stats) const {
  if (live_docs_ == 0) return {};

  double N = static_cast<double>(live_docs_);
  double avgdl = avg_doc_len_;
  if (global_stats && global_stats->total_docs > 0 && global_stats->avg_doc_len > 0.0) {
    N = static_cast<double>(global_stats->total_docs);
    avgdl = global_stats->avg_doc_len;
  }
  double k1 = 1.2;
  double b = 0.75;

  std::unordered_map<uint32_t, double> scores;

  for (auto& term : terms) {
    const auto* posts_ptr = FindPostings(term);
    if (!posts_ptr || posts_ptr->empty()) continue;
    const auto& posts = *posts_ptr;
    double df = static_cast<double>(posts.size());
    if (global_stats) {
      auto gdit = global_stats->term_df.find(term);
      if (gdit != global_stats->term_df.end() && gdit->second > 0) {
        df = static_cast<double>(gdit->second);
      }
    }
    double idf = std::log((N - df + 0.5) / (df + 0.5) + 1.0);

    for (auto& p : posts) {
      double tf = static_cast<double>(PostingTf(p));
      double dl = static_cast<double>(doc_lengths_[p.doc_id]);
      double tf_norm = (tf * (k1 + 1.0)) / (tf + k1 * (1.0 - b + b * dl / avgdl));
      scores[p.doc_id] += idf * tf_norm;
    }
  }

  std::vector<TextSearchResult> results;
  results.reserve(scores.size());
  for (auto& [did, score] : scores) {
    results.push_back({id_to_str_[did], score});
  }
  std::sort(results.begin(), results.end(),
            [](const TextSearchResult& a, const TextSearchResult& b) {
              if (a.score != b.score) return a.score > b.score;
              return a.doc_id < b.doc_id;
            });
  return results;
}

std::vector<TextSearchResult> TextIndex::SearchTopK(
    const std::vector<std::string>& terms, size_t k,
    size_t* total_hits) const {
  if (total_hits) *total_hits = 0;
  if (live_docs_ == 0 || k == 0 || terms.empty()) return {};

  constexpr double k1 = 1.2;
  constexpr double b = 0.75;
  const double N = static_cast<double>(live_docs_);

  // Combine duplicate query terms into weights preserving query order
  std::vector<std::pair<std::string, int>> ordered_terms;
  std::unordered_map<std::string, size_t> term_pos;
  for (const auto& t : terms) {
    auto [it, inserted] = term_pos.emplace(t, ordered_terms.size());
    if (inserted) {
      ordered_terms.emplace_back(t, 1);
    } else {
      ordered_terms[it->second].second++;
    }
  }

  struct WandCursor {
    const gemini_search::PostingList<Posting>* posts = nullptr;
    gemini_search::PostingList<Posting>::const_iterator current;
    double idf = 0.0;
    double ub = 0.0;
    int weight = 1;
    size_t q_order = 0;
    uint32_t CurDoc() const { return current->doc_id; }
  };

  std::vector<WandCursor> cursors;
  cursors.reserve(ordered_terms.size());
  for (size_t qi = 0; qi < ordered_terms.size(); qi++) {
    const auto& [term, weight] = ordered_terms[qi];
    auto tit = term_str_to_id_.find(term);
    if (tit == term_str_to_id_.end() || postings_[tit->second].empty()) continue;
    const auto& posts = postings_[tit->second];
    const auto& st = term_stats_[tit->second];

    int mtf = 0;
    int mdl = 0;
    bool dirty = true;
    st.Load(mtf, mdl, dirty);
    if (dirty || (mtf == 0 && mdl == 0)) {
      mtf = 0;
      mdl = doc_lengths_[posts.begin()->doc_id];
      for (const auto& p : posts) {
        int ptf = PostingTf(p);
        if (ptf > mtf) mtf = ptf;
        int dl = doc_lengths_[p.doc_id];
        if (dl < mdl) mdl = dl;
      }
      st.Store(mtf, mdl, false);
    }

    double df = static_cast<double>(posts.size());
    double idf = std::log((N - df + 0.5) / (df + 0.5) + 1.0);
    double max_tf = static_cast<double>(mtf);
    double min_dl = static_cast<double>(mdl);
    double max_tf_norm =
        (max_tf * (k1 + 1.0)) /
        (max_tf + k1 * (1.0 - b + b * min_dl / avg_doc_len_));
    double ub = static_cast<double>(weight) * idf * max_tf_norm + 1e-9;
    cursors.push_back({&posts, posts.begin(), idf, ub, weight, qi});
  }
  if (cursors.empty()) return {};

  if (total_hits) {
    if (cursors.size() == 1) {
      *total_hits = cursors[0].posts->size();
    } else {
      auto scan = cursors;
      size_t union_cnt = 0;
      while (true) {
        uint32_t min_doc = std::numeric_limits<uint32_t>::max();
        bool any = false;
        for (size_t i = 0; i < cursors.size(); i++) {
          if (scan[i].current != scan[i].posts->end()) {
            uint32_t d = scan[i].CurDoc();
            if (!any || d < min_doc) {
              min_doc = d;
              any = true;
            }
          }
        }
        if (!any) break;
        union_cnt++;
        for (size_t i = 0; i < cursors.size(); i++) {
          if (scan[i].current != scan[i].posts->end() &&
              scan[i].CurDoc() == min_doc) {
            ++scan[i].current;
          }
        }
      }
      *total_hits = union_cnt;
    }
  }

  struct HeapEntry {
    double score;
    uint32_t doc_id;
  };
  // Min-heap: worst candidate (lowest score, or tie with larger doc_id string) on top
  auto heap_cmp = [this](const HeapEntry& a, const HeapEntry& b) {
    if (a.score != b.score) return a.score > b.score;
    return id_to_str_[a.doc_id] < id_to_str_[b.doc_id];
  };
  std::vector<HeapEntry> heap;
  heap.reserve(k + 1);
  double theta = 0.0;

  while (!cursors.empty()) {
    std::sort(cursors.begin(), cursors.end(),
              [](const WandCursor& a, const WandCursor& b) {
                if (a.CurDoc() != b.CurDoc()) return a.CurDoc() < b.CurDoc();
                return a.q_order < b.q_order;
              });

    double acc_ub = 0.0;
    size_t pivot_idx = cursors.size();
    for (size_t i = 0; i < cursors.size(); i++) {
      acc_ub += cursors[i].ub;
      if (heap.size() < k || acc_ub >= theta - 1e-9) {
        pivot_idx = i;
        break;
      }
    }
    if (pivot_idx == cursors.size()) break;

    uint32_t pivot_doc = cursors[pivot_idx].CurDoc();
    if (cursors[0].CurDoc() == pivot_doc) {
      double score = 0.0;
      double dl = static_cast<double>(doc_lengths_[pivot_doc]);
      double dl_factor = k1 * (1.0 - b + b * dl / avg_doc_len_);
      size_t out_n = 0;
      for (size_t i = 0; i < cursors.size(); i++) {
        auto& c = cursors[i];
        if (c.CurDoc() == pivot_doc) {
          double tf = static_cast<double>(PostingTf(*c.current));
          double tf_norm = (tf * (k1 + 1.0)) / (tf + dl_factor);
          for (int w = 0; w < c.weight; w++) score += c.idf * tf_norm;
          ++c.current;
        }
        if (c.current != c.posts->end()) {
          if (out_n != i) cursors[out_n] = c;
          out_n++;
        }
      }
      cursors.resize(out_n);

      HeapEntry cand{score, pivot_doc};
      if (heap.size() < k) {
        heap.push_back(cand);
        std::push_heap(heap.begin(), heap.end(), heap_cmp);
        if (heap.size() == k) theta = heap.front().score;
      } else if (heap_cmp(cand, heap.front())) {
        std::pop_heap(heap.begin(), heap.end(), heap_cmp);
        heap.back() = cand;
        std::push_heap(heap.begin(), heap.end(), heap_cmp);
        theta = heap.front().score;
      }
    } else {
      // Advance cursors before pivot_idx to >= pivot_doc via page lookup
      size_t out_n = 0;
      for (size_t i = 0; i < cursors.size(); i++) {
        auto& c = cursors[i];
        if (i < pivot_idx && c.CurDoc() < pivot_doc) {
          c.current = c.posts->LowerBound(pivot_doc);
        }
        if (c.current != c.posts->end()) {
          if (out_n != i) cursors[out_n] = c;
          out_n++;
        }
      }
      cursors.resize(out_n);
    }
  }

  std::vector<TextSearchResult> results;
  results.reserve(heap.size());
  for (const auto& h : heap) {
    results.push_back({id_to_str_[h.doc_id], h.score});
  }
  std::sort(results.begin(), results.end(),
            [](const TextSearchResult& a, const TextSearchResult& b) {
              if (a.score != b.score) return a.score > b.score;
              return a.doc_id < b.doc_id;
            });
  return results;
}

std::vector<std::string> TextIndex::Lookup(const std::string& term) const {
  const auto* posts = FindPostings(term);
  if (!posts || posts->empty()) return {};
  std::vector<std::string> ids;
  ids.reserve(posts->size());
  for (auto& p : *posts) ids.push_back(id_to_str_[p.doc_id]);
  std::sort(ids.begin(), ids.end());
  return ids;
}

std::vector<std::string> TextIndex::LookupSlice(const std::string& term,
                                                size_t offset, size_t count,
                                                size_t& total_hits) const {
  total_hits = 0;
  const auto* posts_ptr = FindPostings(term);
  if (!posts_ptr || posts_ptr->empty()) return {};
  const auto& posts = *posts_ptr;
  total_hits = posts.size();
  if (offset >= total_hits || count == 0) return {};
  size_t take = std::min(count, total_hits - offset);
  std::vector<std::string> ids;
  ids.reserve(take);
  for (auto it = posts.AtOffset(offset); ids.size() < take; ++it) {
    ids.push_back(id_to_str_[it->doc_id]);
  }
  return ids;
}

std::vector<std::string> TextIndex::PrefixLookupSlice(
    const std::string& prefix, size_t offset, size_t count,
    size_t max_expansions, size_t& total_hits) const {
  total_hits = 0;
  if (prefix.size() < 2) return {};
  EnsureSortedTerms();
  std::vector<const gemini_search::PostingList<Posting>*> lists;
  size_t matched = 0;
  for (auto it = std::lower_bound(sorted_terms_.begin(), sorted_terms_.end(), prefix);
       it != sorted_terms_.end(); ++it) {
    if (it->size() < prefix.size() || it->compare(0, prefix.size(), prefix) != 0) break;
    if (const auto* p = FindPostings(*it); p && !p->empty()) {
      lists.push_back(p);
    }
    if (++matched >= max_expansions) break;
  }
  if (lists.empty()) return {};
  if (lists.size() == 1) {
    const auto& posts = *lists[0];
    total_hits = posts.size();
    if (offset >= total_hits || count == 0) return {};
    size_t take = std::min(count, total_hits - offset);
    std::vector<std::string> ids;
    ids.reserve(take);
    for (auto it = posts.AtOffset(offset); ids.size() < take; ++it) {
      ids.push_back(id_to_str_[it->doc_id]);
    }
    return ids;
  }
  std::vector<uint32_t> merged;
  size_t est = 0;
  for (const auto* l : lists) est += l->size();
  merged.reserve(est);
  for (const auto* l : lists) {
    for (const auto& p : *l) merged.push_back(p.doc_id);
  }
  std::sort(merged.begin(), merged.end());
  merged.erase(std::unique(merged.begin(), merged.end()), merged.end());
  total_hits = merged.size();
  if (offset >= total_hits || count == 0) return {};
  size_t take = std::min(count, total_hits - offset);
  std::vector<std::string> ids;
  ids.reserve(take);
  for (size_t i = offset; i < offset + take; i++) {
    ids.push_back(id_to_str_[merged[i]]);
  }
  return ids;
}

bool TextIndex::HasStemExpansion(const std::string& term,
                                 const std::string& language) const {
  std::string stemmed = StemWord(term, language);
  if (stemmed != term) return true;
  auto sit = stem_map_.find(stemmed);
  return sit != stem_map_.end() && !sit->second.empty();
}

void TextIndex::MarkCandidatesMatchingTerm(const std::vector<std::string>& cands,
                                           const std::string& term,
                                           bool use_stem,
                                           const std::string& language,
                                           size_t min_stem_len,
                                           std::vector<uint8_t>& matched) const {
  if (cands.empty() || live_docs_ == 0 || matched.size() != cands.size()) return;
  std::vector<gemini_search::PostingList<Posting>::Cursor> cursors;
  if (use_stem) {
    auto expanded = ExpandStemTerms(term, language, min_stem_len);
    cursors.reserve(expanded.size());
    for (const auto& et : expanded) {
      if (const auto* p = FindPostings(et); p && !p->empty()) {
        cursors.emplace_back(p);
      }
    }
  } else {
    if (const auto* p = FindPostings(term); p && !p->empty()) {
      cursors.emplace_back(p);
    }
  }
  if (cursors.empty()) return;

  for (size_t i = 0; i < cands.size(); i++) {
    if (matched[i]) continue;
    auto dit = str_to_id_.find(cands[i]);
    if (dit == str_to_id_.end()) continue;
    uint32_t did = dit->second;
    for (auto& cur : cursors) {
      if (cur.Find(did) != nullptr) {
        matched[i] = 1;
        break;
      }
    }
  }
}

void TextIndex::MarkCandidatesMatchingTerm(const std::vector<DocCandRef>& cands, const std::string& term, bool use_stem,
                                           const std::string& language, size_t min_stem_len,
                                           std::vector<uint8_t>& matched) const {
  if (cands.empty() || live_docs_ == 0 || matched.size() != cands.size()) return;
  std::vector<gemini_search::PostingList<Posting>::Cursor> cursors;
  if (use_stem) {
    auto expanded = ExpandStemTerms(term, language, min_stem_len);
    cursors.reserve(expanded.size());
    for (const auto& et : expanded) {
      if (const auto* p = FindPostings(et); p && !p->empty()) {
        cursors.emplace_back(p);
      }
    }
  } else {
    if (const auto* p = FindPostings(term); p && !p->empty()) {
      cursors.emplace_back(p);
    }
  }
  if (cursors.empty()) return;

  int64_t delta = 0;
  for (size_t i = 0; i < cands.size(); i++) {
    if (matched[i]) continue;
    uint32_t did = 0;
    if (!ResolveDocId(*cands[i].doc_id, cands[i].hint_did, delta, did)) continue;
    for (auto& cur : cursors) {
      if (cur.Find(did) != nullptr) {
        matched[i] = 1;
        break;
      }
    }
  }
}

void TextIndex::MarkCandidatesMatchingMultiTerms(
    const std::vector<std::string>& cands,
    const std::vector<std::string>& terms,
    bool use_stem,
    const std::string& language,
    size_t min_stem_len,
    uint64_t all_mask,
    std::vector<uint64_t>& hit_mask) const {
  if (cands.empty() || terms.empty() || terms.size() > 64 || live_docs_ == 0 ||
      hit_mask.size() != cands.size()) {
    return;
  }
  const size_t n_terms = terms.size();
  std::vector<std::vector<gemini_search::PostingList<Posting>::Cursor>> term_cursors(n_terms);
  bool any_list = false;
  for (size_t ti = 0; ti < n_terms; ti++) {
    if (use_stem) {
      auto expanded = ExpandStemTerms(terms[ti], language, min_stem_len);
      term_cursors[ti].reserve(expanded.size());
      for (const auto& et : expanded) {
        if (const auto* p = FindPostings(et); p && !p->empty()) {
          term_cursors[ti].emplace_back(p);
          any_list = true;
        }
      }
    } else {
      if (const auto* p = FindPostings(terms[ti]); p && !p->empty()) {
        term_cursors[ti].emplace_back(p);
        any_list = true;
      }
    }
  }
  if (!any_list) return;

  for (size_t i = 0; i < cands.size(); i++) {
    uint64_t m = hit_mask[i];
    if (m == all_mask) continue;
    auto dit = str_to_id_.find(cands[i]);
    if (dit == str_to_id_.end()) continue;
    uint32_t did = dit->second;
    for (size_t ti = 0; ti < n_terms; ti++) {
      uint64_t bit = 1ULL << ti;
      if (m & bit) continue;
      for (auto& cur : term_cursors[ti]) {
        if (cur.Find(did) != nullptr) {
          m |= bit;
          break;
        }
      }
    }
    hit_mask[i] = m;
  }
}

void TextIndex::MarkCandidatesMatchingMultiTerms(const std::vector<DocCandRef>& cands,
                                                 const std::vector<std::string>& terms, bool use_stem,
                                                 const std::string& language, size_t min_stem_len, uint64_t all_mask,
                                                 std::vector<uint64_t>& hit_mask) const {
  if (cands.empty() || terms.empty() || terms.size() > 64 || live_docs_ == 0 || hit_mask.size() != cands.size()) {
    return;
  }
  const size_t n_terms = terms.size();
  std::vector<std::vector<gemini_search::PostingList<Posting>::Cursor>> term_cursors(n_terms);
  bool any_list = false;
  for (size_t ti = 0; ti < n_terms; ti++) {
    if (use_stem) {
      auto expanded = ExpandStemTerms(terms[ti], language, min_stem_len);
      term_cursors[ti].reserve(expanded.size());
      for (const auto& et : expanded) {
        if (const auto* p = FindPostings(et); p && !p->empty()) {
          term_cursors[ti].emplace_back(p);
          any_list = true;
        }
      }
    } else {
      if (const auto* p = FindPostings(terms[ti]); p && !p->empty()) {
        term_cursors[ti].emplace_back(p);
        any_list = true;
      }
    }
  }
  if (!any_list) return;

  int64_t delta = 0;
  for (size_t i = 0; i < cands.size(); i++) {
    uint64_t m = hit_mask[i];
    if (m == all_mask) continue;
    uint32_t did = 0;
    if (!ResolveDocId(*cands[i].doc_id, cands[i].hint_did, delta, did)) continue;
    for (size_t ti = 0; ti < n_terms; ti++) {
      uint64_t bit = 1ULL << ti;
      if (m & bit) continue;
      for (auto& cur : term_cursors[ti]) {
        if (cur.Find(did) != nullptr) {
          m |= bit;
          break;
        }
      }
    }
    hit_mask[i] = m;
  }
}

void TextIndex::ScoreCandidatesForTerm(const std::vector<std::string>& cands,
                                       const std::string& term,
                                       bool use_stem,
                                       const std::string& language,
                                       size_t min_stem_len,
                                       double weight,
                                       bool is_dismax,
                                       const GlobalBm25Stats* global_stats,
                                       std::vector<double>& scores,
                                       std::vector<uint8_t>& matched) const {
  if (cands.empty() || live_docs_ == 0 || matched.size() != cands.size() ||
      scores.size() != cands.size()) {
    return;
  }

  double N = static_cast<double>(live_docs_);
  double avgdl = avg_doc_len_;
  if (global_stats && global_stats->total_docs > 0 && global_stats->avg_doc_len > 0.0) {
    N = static_cast<double>(global_stats->total_docs);
    avgdl = global_stats->avg_doc_len;
  }
  constexpr double k1 = 1.2;
  constexpr double b = 0.75;
  const double inv_avgdl = (avgdl > 0.0) ? (b / avgdl) : 0.0;

  struct TermCursor {
    gemini_search::PostingList<Posting>::Cursor cursor;
    double idf;
  };
  std::vector<TermCursor> lists;

  auto add_term_list = [&](const std::string& t) {
    const auto* p = FindPostings(t);
    if (!p || p->empty()) return;
    double df = static_cast<double>(p->size());
    if (global_stats) {
      auto gdit = global_stats->term_df.find(t);
      if (gdit != global_stats->term_df.end() && gdit->second > 0) {
        df = static_cast<double>(gdit->second);
      }
    }
    double idf = std::log((N - df + 0.5) / (df + 0.5) + 1.0);
    lists.push_back({gemini_search::PostingList<Posting>::Cursor(p), idf});
  };

  if (use_stem) {
    auto expanded = ExpandStemTerms(term, language, min_stem_len);
    lists.reserve(expanded.size());
    for (const auto& et : expanded) add_term_list(et);
  } else {
    add_term_list(term);
  }
  if (lists.empty()) return;

  for (size_t i = 0; i < cands.size(); i++) {
    auto dit = str_to_id_.find(cands[i]);
    if (dit == str_to_id_.end()) continue;
    uint32_t did = dit->second;
    double doc_s = 0.0;
    bool hit = false;
    double dl_factor = k1 * (1.0 - b + static_cast<double>(doc_lengths_[did]) * inv_avgdl);
    for (auto& tl : lists) {
      if (const Posting* p = tl.cursor.Find(did)) {
        double tf = static_cast<double>(PostingTf(*p));
        doc_s += tl.idf * ((tf * (k1 + 1.0)) / (tf + dl_factor));
        hit = true;
      }
    }
    if (hit) {
      matched[i] = 1;
      double ws = doc_s * weight;
      if (is_dismax) {
        if (ws > scores[i]) scores[i] = ws;
      } else {
        scores[i] += ws;
      }
    }
  }
}

void TextIndex::ScoreCandidatesForMultiTerms(const std::vector<DocCandRef>& cands,
                                             const std::vector<std::string>& terms, bool use_stem,
                                             const std::string& language, size_t min_stem_len, double weight,
                                             bool is_dismax, const GlobalBm25Stats* global_stats,
                                             std::vector<uint64_t>& hit_mask, std::vector<double>& scores,
                                             std::vector<double>* term_dismax) const {
  const size_t n_terms = terms.size();
  if (cands.empty() || n_terms == 0 || n_terms > 64 || live_docs_ == 0 || hit_mask.size() != cands.size() ||
      scores.size() != cands.size()) {
    return;
  }
  if (is_dismax && (!term_dismax || term_dismax->size() != cands.size() * n_terms)) {
    return;
  }

  double N = static_cast<double>(live_docs_);
  double avgdl = avg_doc_len_;
  if (global_stats && global_stats->total_docs > 0 && global_stats->avg_doc_len > 0.0) {
    N = static_cast<double>(global_stats->total_docs);
    avgdl = global_stats->avg_doc_len;
  }
  constexpr double k1 = 1.2;
  constexpr double b = 0.75;
  const double inv_avgdl = (avgdl > 0.0) ? (b / avgdl) : 0.0;

  struct TermCursor {
    gemini_search::PostingList<Posting>::Cursor cursor;
    double idf;
  };
  std::vector<std::vector<TermCursor>> term_lists(n_terms);
  bool any_list = false;

  auto add_term_list = [&](size_t ti, const std::string& t) {
    const auto* p = FindPostings(t);
    if (!p || p->empty()) return;
    double df = static_cast<double>(p->size());
    if (global_stats) {
      auto gdit = global_stats->term_df.find(t);
      if (gdit != global_stats->term_df.end() && gdit->second > 0) {
        df = static_cast<double>(gdit->second);
      }
    }
    double idf = std::log((N - df + 0.5) / (df + 0.5) + 1.0);
    term_lists[ti].push_back({gemini_search::PostingList<Posting>::Cursor(p), idf});
    any_list = true;
  };

  for (size_t ti = 0; ti < n_terms; ti++) {
    if (use_stem) {
      auto expanded = ExpandStemTerms(terms[ti], language, min_stem_len);
      term_lists[ti].reserve(expanded.size());
      for (const auto& et : expanded) add_term_list(ti, et);
    } else {
      add_term_list(ti, terms[ti]);
    }
  }
  if (!any_list) return;

  int64_t delta = 0;
  for (size_t i = 0; i < cands.size(); i++) {
    uint32_t did = 0;
    if (!ResolveDocId(*cands[i].doc_id, cands[i].hint_did, delta, did)) continue;
    double dl_factor = k1 * (1.0 - b + static_cast<double>(doc_lengths_[did]) * inv_avgdl);
    uint64_t m = hit_mask[i];
    double field_sum = 0.0;
    for (size_t ti = 0; ti < n_terms; ti++) {
      if (term_lists[ti].empty()) continue;
      double doc_s = 0.0;
      bool hit = false;
      for (auto& tl : term_lists[ti]) {
        if (const Posting* p = tl.cursor.Find(did)) {
          double tf = static_cast<double>(PostingTf(*p));
          doc_s += tl.idf * ((tf * (k1 + 1.0)) / (tf + dl_factor));
          hit = true;
        }
      }
      if (hit) {
        m |= (1ULL << ti);
        double ws = doc_s * weight;
        if (is_dismax) {
          double& slot = (*term_dismax)[i * n_terms + ti];
          if (ws > slot) slot = ws;
        } else {
          field_sum += ws;
        }
      }
    }
    hit_mask[i] = m;
    if (!is_dismax && field_sum > 0.0) {
      scores[i] += field_sum;
    }
  }
}

void TextIndex::CollectDocRefsForTerm(const std::string& term, bool use_stem, const std::string& language,
                                      size_t min_stem_len, std::vector<DocCandRef>& out) const {
  if (live_docs_ == 0) return;
  std::vector<const gemini_search::PostingList<Posting>*> lists;
  if (use_stem) {
    auto expanded = ExpandStemTerms(term, language, min_stem_len);
    lists.reserve(expanded.size());
    for (const auto& et : expanded) {
      if (const auto* p = FindPostings(et); p && !p->empty()) {
        lists.push_back(p);
      }
    }
  } else {
    if (const auto* p = FindPostings(term); p && !p->empty()) {
      lists.push_back(p);
    }
  }
  if (lists.empty()) return;
  if (lists.size() == 1) {
    const auto& posts = *lists[0];
    out.reserve(out.size() + posts.size());
    for (const auto& p : posts) {
      out.push_back({&id_to_str_[p.doc_id], p.doc_id});
    }
    return;
  }
  std::vector<uint32_t> merged;
  size_t est = 0;
  for (const auto* l : lists) est += l->size();
  merged.reserve(est);
  for (const auto* l : lists) {
    for (const auto& p : *l) merged.push_back(p.doc_id);
  }
  std::sort(merged.begin(), merged.end());
  merged.erase(std::unique(merged.begin(), merged.end()), merged.end());
  out.reserve(out.size() + merged.size());
  for (uint32_t did : merged) {
    out.push_back({&id_to_str_[did], did});
  }
}

std::vector<std::string> TextIndex::LookupAnd(
    const std::vector<std::string>& terms) const {
  if (terms.empty() || live_docs_ == 0) return {};
  if (terms.size() == 1) return Lookup(terms[0]);

  std::vector<const gemini_search::PostingList<Posting>*> lists;
  lists.reserve(terms.size());
  for (const auto& t : terms) {
    const auto* p = FindPostings(t);
    if (!p || p->empty()) return {};
    lists.push_back(p);
  }

  // Sort posting lists smallest-first for paged intersection
  std::sort(lists.begin(), lists.end(),
            [](const auto* a, const auto* b) { return a->size() < b->size(); });

  const auto& shortest = *lists[0];
  std::vector<uint32_t> matched_ids;
  matched_ids.reserve(shortest.size());

  std::vector<gemini_search::PostingList<Posting>::const_iterator> cursors;
  for (const auto* list : lists) cursors.push_back(list->begin());
  for (const auto& p : shortest) {
    uint32_t target = p.doc_id;
    bool all_found = true;
    for (size_t li = 1; li < lists.size(); li++) {
      const auto& vec = *lists[li];
      auto& cur = cursors[li];
      if (cur != vec.end() && cur->doc_id < target) {
        ++cur;
        if (cur != vec.end() && cur->doc_id < target) cur = vec.LowerBound(target);
      }
      if (cur == vec.end() || cur->doc_id != target) {
        all_found = false;
        break;
      }
    }
    if (all_found) matched_ids.push_back(target);
  }

  std::vector<std::string> ids;
  ids.reserve(matched_ids.size());
  for (uint32_t did : matched_ids) ids.push_back(id_to_str_[did]);
  std::sort(ids.begin(), ids.end());
  return ids;
}

std::vector<std::string> TextIndex::PrefixLookup(const std::string& prefix,
                                                  size_t max_expansions) const {
  if (prefix.size() < 2) return {};
  EnsureSortedTerms();
  std::unordered_set<uint32_t> seen;
  size_t matched = 0;
  for (auto it = std::lower_bound(sorted_terms_.begin(), sorted_terms_.end(), prefix);
       it != sorted_terms_.end(); ++it) {
    if (it->size() < prefix.size() || it->compare(0, prefix.size(), prefix) != 0) break;
    if (const auto* posts = FindPostings(*it)) {
      for (const auto& p : *posts) seen.insert(p.doc_id);
    }
    if (++matched >= max_expansions) break;
  }
  std::vector<std::string> result;
  result.reserve(seen.size());
  for (uint32_t did : seen) result.push_back(id_to_str_[did]);
  std::sort(result.begin(), result.end());
  return result;
}

std::vector<std::string> TextIndex::SuffixLookup(const std::string& suffix,
                                                  size_t max_expansions) const {
  auto terms = ExpandSuffixTerms(suffix, max_expansions);
  std::unordered_set<uint32_t> seen;
  for (const auto& t : terms) {
    if (const auto* posts = FindPostings(t)) {
      for (const auto& p : *posts) seen.insert(p.doc_id);
    }
  }
  std::vector<std::string> result;
  result.reserve(seen.size());
  for (uint32_t did : seen) result.push_back(id_to_str_[did]);
  std::sort(result.begin(), result.end());
  return result;
}

std::vector<std::string> TextIndex::InfixLookup(const std::string& infix,
                                                 size_t max_expansions) const {
  if (infix.size() < 2) return {};
  std::unordered_set<uint32_t> seen;
  size_t matched = 0;
  for (const auto& [term, tid] : term_str_to_id_) {
    if (term.find(infix) != std::string::npos) {
      for (const auto& p : postings_[tid]) seen.insert(p.doc_id);
      if (++matched >= max_expansions) break;
    }
  }
  std::vector<std::string> result;
  result.reserve(seen.size());
  for (uint32_t did : seen) result.push_back(id_to_str_[did]);
  std::sort(result.begin(), result.end());
  return result;
}

std::vector<std::string> TextIndex::FuzzyLookup(const std::string& term, int max_dist,
                                                 size_t max_expansions) const {
  if (max_dist < 1 || max_dist > 3) return {};
  std::unordered_set<uint32_t> seen;
  size_t matched = 0;
  const int tlen = static_cast<int>(term.size());
  for (const auto& [posting_term, tid] : term_str_to_id_) {
    if (std::abs(static_cast<int>(posting_term.size()) - tlen) > max_dist) continue;
    if (LevenshteinDistance(term, posting_term) <= max_dist) {
      for (const auto& p : postings_[tid]) seen.insert(p.doc_id);
      if (++matched >= max_expansions) break;
    }
  }
  std::vector<std::string> result;
  result.reserve(seen.size());
  for (uint32_t did : seen) result.push_back(id_to_str_[did]);
  std::sort(result.begin(), result.end());
  return result;
}

void TextIndex::EnsureSortedTerms() const {
  if (!sorted_terms_dirty_.load(std::memory_order_acquire)) return;
  std::lock_guard<std::mutex> lk(term_cache_mu_);
  if (!sorted_terms_dirty_.load(std::memory_order_relaxed)) return;
  sorted_terms_.clear();
  sorted_terms_.reserve(term_str_to_id_.size());
  for (const auto& [t, tid] : term_str_to_id_) {
    (void)tid;
    sorted_terms_.push_back(t);
  }
  std::sort(sorted_terms_.begin(), sorted_terms_.end());
  sorted_terms_dirty_.store(false, std::memory_order_release);
}

void TextIndex::EnsureReversedTerms() const {
  if (!reversed_terms_dirty_.load(std::memory_order_acquire)) return;
  std::lock_guard<std::mutex> lk(term_cache_mu_);
  if (!reversed_terms_dirty_.load(std::memory_order_relaxed)) return;
  reversed_terms_.clear();
  reversed_terms_.reserve(term_str_to_id_.size());
  for (const auto& [t, tid] : term_str_to_id_) {
    (void)tid;
    reversed_terms_.emplace_back(t.rbegin(), t.rend());
  }
  std::sort(reversed_terms_.begin(), reversed_terms_.end());
  reversed_terms_dirty_.store(false, std::memory_order_release);
}

std::vector<std::string> TextIndex::ExpandPrefixTerms(const std::string& prefix,
                                                      size_t max_expansions) const {
  if (prefix.size() < 2 || live_docs_ == 0) return {};
  EnsureSortedTerms();
  std::vector<std::string> matching_terms;
  for (auto it = std::lower_bound(sorted_terms_.begin(), sorted_terms_.end(), prefix);
       it != sorted_terms_.end(); ++it) {
    if (it->size() < prefix.size() || it->compare(0, prefix.size(), prefix) != 0) break;
    matching_terms.push_back(*it);
    if (matching_terms.size() >= max_expansions) break;
  }
  return matching_terms;
}

std::vector<std::string> TextIndex::ExpandSuffixTerms(const std::string& suffix,
                                                      size_t max_expansions) const {
  if (suffix.size() < 2 || live_docs_ == 0) return {};
  EnsureReversedTerms();
  std::string rev_suf(suffix.rbegin(), suffix.rend());
  std::vector<std::string> matching_terms;
  std::unordered_set<std::string> seen;
  for (auto it = std::lower_bound(reversed_terms_.begin(), reversed_terms_.end(), rev_suf);
       it != reversed_terms_.end(); ++it) {
    if (it->size() < rev_suf.size() || it->compare(0, rev_suf.size(), rev_suf) != 0) break;
    std::string orig(it->rbegin(), it->rend());
    if (seen.insert(orig).second) {
      matching_terms.push_back(std::move(orig));
      if (matching_terms.size() >= max_expansions) return matching_terms;
    }
  }
  // Also include stem-derived forms whose stem ends with suffix (e.g. *ick -> quick -> quickly)
  for (const auto& [stem, forms] : stem_map_) {
    if (stem.size() >= suffix.size() &&
        stem.compare(stem.size() - suffix.size(), suffix.size(), suffix) == 0) {
      for (const auto& form : forms) {
        if (term_str_to_id_.find(form) != term_str_to_id_.end() && seen.insert(form).second) {
          matching_terms.push_back(form);
          if (matching_terms.size() >= max_expansions) return matching_terms;
        }
      }
    }
  }
  return matching_terms;
}

std::vector<std::string> TextIndex::ExpandInfixTerms(const std::string& infix,
                                                     size_t max_expansions) const {
  if (infix.size() < 2 || live_docs_ == 0) return {};
  std::vector<std::string> matching_terms;
  size_t scanned = 0;
  for (const auto& [term, tid] : term_str_to_id_) {
    (void)tid;
    if ((++scanned & 255) == 0 && gemini_search::IsQueryTimedOut()) break;
    if (term.find(infix) != std::string::npos) {
      matching_terms.push_back(term);
      if (matching_terms.size() >= max_expansions) break;
    }
  }
  return matching_terms;
}

std::vector<std::string> TextIndex::ExpandFuzzyTerms(const std::string& term, int max_dist,
                                                     size_t max_expansions) const {
  if (max_dist < 1 || max_dist > 3 || live_docs_ == 0) return {};
  std::vector<std::string> matching_terms;
  const int tlen = static_cast<int>(term.size());
  size_t scanned = 0;
  for (const auto& [posting_term, tid] : term_str_to_id_) {
    (void)tid;
    if ((++scanned & 255) == 0 && gemini_search::IsQueryTimedOut()) break;
    if (std::abs(static_cast<int>(posting_term.size()) - tlen) > max_dist) continue;
    if (LevenshteinDistance(term, posting_term) <= max_dist) {
      matching_terms.push_back(posting_term);
      if (matching_terms.size() >= max_expansions) break;
    }
  }
  return matching_terms;
}

std::vector<std::pair<std::string, size_t>> TextIndex::FuzzyTermsWithDf(
    const std::string& term, int max_dist, size_t max_expansions) const {
  if (max_dist < 1 || max_dist > 4 || live_docs_ == 0) return {};
  std::vector<std::pair<std::string, size_t>> matching_terms;
  const int tlen = static_cast<int>(term.size());
  size_t scanned = 0;
  for (const auto& [posting_term, tid] : term_str_to_id_) {
    if ((++scanned & 255) == 0 && gemini_search::IsQueryTimedOut()) break;
    const auto& posts = postings_[tid];
    if (posts.empty()) continue;
    if (std::abs(static_cast<int>(posting_term.size()) - tlen) > max_dist) continue;
    int dist = LevenshteinDistance(term, posting_term);
    if (dist > 0 && dist <= max_dist) {
      matching_terms.emplace_back(posting_term, posts.size());
      if (matching_terms.size() >= max_expansions) break;
    }
  }
  return matching_terms;
}

std::vector<TextSearchResult> TextIndex::PrefixSearch(
    const std::string& prefix, size_t max_expansions,
    const GlobalBm25Stats* global_stats) const {
  return Search(ExpandPrefixTerms(prefix, max_expansions), global_stats);
}

std::vector<TextSearchResult> TextIndex::SuffixSearch(
    const std::string& suffix, size_t max_expansions,
    const GlobalBm25Stats* global_stats) const {
  return Search(ExpandSuffixTerms(suffix, max_expansions), global_stats);
}

std::vector<TextSearchResult> TextIndex::InfixSearch(
    const std::string& infix, size_t max_expansions,
    const GlobalBm25Stats* global_stats) const {
  return Search(ExpandInfixTerms(infix, max_expansions), global_stats);
}

std::vector<TextSearchResult> TextIndex::FuzzySearch(
    const std::string& term, int max_dist, size_t max_expansions,
    const GlobalBm25Stats* global_stats) const {
  return Search(ExpandFuzzyTerms(term, max_dist, max_expansions), global_stats);
}

static bool CheckPhrasePositions(
    const std::vector<std::vector<int>>& pos_lists,
    int slop, bool inorder) {
  if (pos_lists.empty()) return false;
  if (pos_lists.size() == 1) return !pos_lists[0].empty();

  // For each starting position of the first term, try to build a chain
  for (int start_pos : pos_lists[0]) {
    int prev = start_pos;
    bool found = true;
    for (size_t t = 1; t < pos_lists.size(); t++) {
      bool term_found = false;
      for (int p : pos_lists[t]) {
        if (inorder || slop == 0) {
          int gap = p - prev - 1;
          if (gap < 0) continue;
          if (gap <= slop) {
            prev = p;
            term_found = true;
            break;
          }
        } else {
          int gap = std::abs(p - prev) - 1;
          if (gap <= slop && p != prev) {
            prev = p;
            term_found = true;
            break;
          }
        }
      }
      if (!term_found) { found = false; break; }
    }
    if (found) return true;
  }
  return false;
}

std::vector<std::string> TextIndex::PhraseLookup(
    const std::vector<std::string>& terms, int slop, bool inorder) const {
  if (terms.empty()) return {};
  if (terms.size() == 1) return Lookup(terms[0]);

  std::vector<const gemini_search::PostingList<Posting>*> all_posts;
  all_posts.reserve(terms.size());
  for (auto& term : terms) {
    const auto* p = FindPostings(term);
    if (!p || p->empty()) return {};
    all_posts.push_back(p);
  }

  // Intersect uint32_t-sorted posting lists via page lookup
  std::vector<std::string> result;
  for (const auto& first_p : *all_posts[0]) {
    uint32_t did = first_p.doc_id;
    bool missing_positions = !first_p.HasPositions();
    std::vector<std::vector<int>> pos_lists;
    if (!missing_positions) {
      pos_lists.reserve(all_posts.size());
      std::vector<int> p0;
      AppendPositions(first_p, p0);
      pos_lists.push_back(std::move(p0));
    }
    bool has_all = true;
    for (size_t t = 1; t < all_posts.size(); t++) {
      const auto& vec = *all_posts[t];
      auto pos = vec.LowerBound(did);
      if (pos == vec.end() || pos->doc_id != did) {
        has_all = false;
        break;
      }
      if (!pos->HasPositions()) {
        missing_positions = true;
      } else if (!missing_positions) {
        std::vector<int> pt;
        AppendPositions(*pos, pt);
        pos_lists.push_back(std::move(pt));
      }
    }
    if (!has_all) continue;
    // When indexed with NOOFFSETS, positions are absent; gracefully degrade to term intersection.
    if (missing_positions || CheckPhrasePositions(pos_lists, slop, inorder)) {
      result.push_back(id_to_str_[did]);
    }
  }
  std::sort(result.begin(), result.end());
  return result;
}

std::vector<TextSearchResult> TextIndex::PhraseSearch(
    const std::vector<std::string>& terms, int slop, bool inorder,
    const GlobalBm25Stats* global_stats) const {
  if (terms.empty() || live_docs_ == 0) return {};
  if (terms.size() == 1) return Search(terms, global_stats);

  auto phrase_docs = PhraseLookup(terms, slop, inorder);
  if (phrase_docs.empty()) return {};

  std::unordered_set<std::string> phrase_set(phrase_docs.begin(), phrase_docs.end());
  auto all_results = Search(terms, global_stats);

  std::vector<TextSearchResult> filtered;
  for (auto& r : all_results) {
    if (phrase_set.count(r.doc_id)) {
      filtered.push_back(r);
    }
  }
  return filtered;
}

std::vector<std::string> TextIndex::StemLookup(const std::string& term,
                                                const std::string& language,
                                                size_t min_stem_len) const {
  if (term.size() < min_stem_len) return Lookup(term);
  auto expanded = ExpandStemTerms(term, language, min_stem_len);
  std::vector<const gemini_search::PostingList<Posting>*> lists;
  lists.reserve(expanded.size());
  for (const auto& et : expanded) {
    if (const auto* p = FindPostings(et); p && !p->empty()) {
      lists.push_back(p);
    }
  }
  if (lists.empty()) return {};
  if (lists.size() == 1) {
    const auto& posts = *lists[0];
    std::vector<std::string> ids;
    ids.reserve(posts.size());
    for (const auto& p : posts) ids.push_back(id_to_str_[p.doc_id]);
    std::sort(ids.begin(), ids.end());
    return ids;
  }
  std::vector<uint32_t> merged;
  size_t est = 0;
  for (const auto* l : lists) est += l->size();
  merged.reserve(est);
  for (const auto* l : lists) {
    for (const auto& p : *l) merged.push_back(p.doc_id);
  }
  std::sort(merged.begin(), merged.end());
  merged.erase(std::unique(merged.begin(), merged.end()), merged.end());
  std::vector<std::string> ids;
  ids.reserve(merged.size());
  for (uint32_t did : merged) ids.push_back(id_to_str_[did]);
  std::sort(ids.begin(), ids.end());
  return ids;
}

std::vector<std::string> TextIndex::ExpandStemTerms(const std::string& term,
                                                    const std::string& language,
                                                    size_t min_stem_len) const {
  if (term.size() < min_stem_len) return {term};
  auto stemmed = StemWord(term, language);
  std::vector<std::string> search_terms = {term};
  auto it = stem_map_.find(stemmed);
  if (it != stem_map_.end()) {
    for (const auto& orig : it->second) {
      if (orig != term) search_terms.push_back(orig);
    }
  }
  if (stemmed != term) search_terms.push_back(stemmed);
  return search_terms;
}

std::vector<TextSearchResult> TextIndex::StemSearch(
    const std::string& term, const std::string& language, size_t min_stem_len,
    const GlobalBm25Stats* global_stats) const {
  return Search(ExpandStemTerms(term, language, min_stem_len), global_stats);
}

std::vector<std::string> TextIndex::PhoneticLookup(const std::string& term) const {
  std::set<std::string> result;
  auto ids = Lookup(term);
  result.insert(ids.begin(), ids.end());
  auto [p1, p2] = DoubleMetaphone(term);
  for (auto& code : {p1, p2}) {
    if (code.empty()) continue;
    auto it = phonetic_map_.find(code);
    if (it == phonetic_map_.end()) continue;
    for (auto& orig : it->second) {
      auto orig_ids = Lookup(orig);
      result.insert(orig_ids.begin(), orig_ids.end());
    }
  }
  return {result.begin(), result.end()};
}

std::vector<std::string> TextIndex::ExpandPhoneticTerms(const std::string& term) const {
  auto [p1, p2] = DoubleMetaphone(term);
  std::vector<std::string> search_terms = {term};
  for (auto& code : {p1, p2}) {
    if (code.empty()) continue;
    auto it = phonetic_map_.find(code);
    if (it == phonetic_map_.end()) continue;
    for (auto& orig : it->second) search_terms.push_back(orig);
  }
  return search_terms;
}

std::vector<TextSearchResult> TextIndex::PhoneticSearch(
    const std::string& term, const GlobalBm25Stats* global_stats) const {
  return Search(ExpandPhoneticTerms(term), global_stats);
}

uint64_t TextIndex::TermDocFreq(const std::string& term) const {
  const auto* p = FindPostings(term);
  return p ? static_cast<uint64_t>(p->size()) : 0;
}

int TextIndex::LevenshteinDistance(const std::string& a, const std::string& b) {
  size_t m = a.size(), n = b.size();
  if (m == 0) return static_cast<int>(n);
  if (n == 0) return static_cast<int>(m);
  std::vector<int> prev(n + 1), curr(n + 1);
  for (size_t j = 0; j <= n; j++) prev[j] = static_cast<int>(j);
  for (size_t i = 1; i <= m; i++) {
    curr[0] = static_cast<int>(i);
    for (size_t j = 1; j <= n; j++) {
      int cost = (a[i - 1] == b[j - 1]) ? 0 : 1;
      curr[j] = std::min({prev[j] + 1, curr[j - 1] + 1, prev[j - 1] + cost});
    }
    std::swap(prev, curr);
  }
  return prev[n];
}

size_t TextIndex::NumTerms() const { return term_str_to_id_.size(); }

size_t TextIndex::NumDocs() const { return live_docs_; }

size_t TextIndex::MemoryUsage() const {
  size_t bytes = sizeof(*this);
  bytes += id_to_str_.capacity() * sizeof(std::string);
  for (const auto& s : id_to_str_) bytes += s.capacity();
  bytes += doc_lengths_.capacity() * sizeof(int);
  bytes += alive_.capacity() * sizeof(uint8_t);
  bytes += free_ids_.capacity() * sizeof(uint32_t);
  bytes += doc_term_spans_.capacity() * sizeof(DocTermSpan);
  bytes += flat_doc_terms_.capacity() * sizeof(uint32_t);
  bytes += str_to_id_.bucket_count() * sizeof(void*) +
           str_to_id_.size() * (sizeof(std::pair<const std::string, uint32_t>) + sizeof(void*));
  bytes += term_id_to_str_.capacity() * sizeof(std::string);
  for (const auto& s : term_id_to_str_) bytes += s.capacity();
  bytes += free_term_ids_.capacity() * sizeof(uint32_t);
  bytes += term_str_to_id_.bucket_count() * sizeof(void*) +
           term_str_to_id_.size() * (sizeof(std::pair<const std::string, uint32_t>) + sizeof(void*));
  bytes += postings_.capacity() * sizeof(gemini_search::PostingList<Posting>);
  for (const auto& posts : postings_) {
    bytes += posts.MemoryUsage();
  }
  bytes += term_stats_.capacity() * sizeof(TermStats);
  bytes += extra_pos_pool_.capacity() * sizeof(uint32_t);
  return bytes;
}

void TextIndex::Clear() {
  id_to_str_.clear();
  doc_lengths_.clear();
  alive_.clear();
  doc_term_spans_.clear();
  flat_doc_terms_.clear();
  flat_doc_terms_dead_ = 0;
  free_ids_.clear();
  str_to_id_.clear();
  term_id_to_str_.clear();
  free_term_ids_.clear();
  term_str_to_id_.clear();
  live_docs_ = 0;
  total_doc_len_ = 0;
  avg_doc_len_ = 0.0;
  postings_.clear();
  term_stats_.clear();
  extra_pos_pool_.clear();
  extra_pos_dead_ = 0;
  sorted_terms_.clear();
  reversed_terms_.clear();
  sorted_terms_dirty_.store(true, std::memory_order_relaxed);
  reversed_terms_dirty_.store(true, std::memory_order_relaxed);
  stem_map_.clear();
  term_stems_.clear();
  phonetic_map_.clear();
}

TextIndex& TextFieldIndices::GetOrCreate(const std::string& field_name) {
  return field_indices_[field_name];
}

const TextIndex* TextFieldIndices::Get(const std::string& field_name) const {
  auto it = field_indices_.find(field_name);
  if (it == field_indices_.end()) return nullptr;
  return &it->second;
}

void TextFieldIndices::Clear() { field_indices_.clear(); }
