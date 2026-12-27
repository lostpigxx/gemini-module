#include <gtest/gtest.h>
#include "stemmer.h"
#include "text_index.h"

#include <algorithm>
#include <atomic>
#include <string>
#include <thread>
#include <vector>

TEST(PostingListTest, MixedWritesSeeksAndPageRemoval) {
  gemini_search::PostingList<uint32_t> ids;
  EXPECT_EQ(ids.begin(), ids.end());
  for (uint32_t i = 0; i < 2048; ++i) ASSERT_TRUE(ids.Insert(i));
  for (uint32_t i = 255; i < 768; ++i) ASSERT_TRUE(ids.Remove(i));
  const auto bytes = ids.MemoryUsage();
  for (uint32_t i = 0; i < 500; ++i) {
    ASSERT_TRUE(ids.Remove(10));
    EXPECT_EQ(*ids.AtOffset(10), 11u);
    ASSERT_TRUE(ids.Insert(10));
    EXPECT_EQ(*ids.AtOffset(10), 10u);
    EXPECT_EQ(*ids.AtOffset(255), 768u);
    EXPECT_EQ(*ids.LowerBound(255), 768u);
    EXPECT_EQ(*ids.LowerBound(500), 768u);
    EXPECT_EQ(ids.LowerBound(2048), ids.end());
    EXPECT_EQ(ids.AtOffset(ids.size()), ids.end());
  }
  EXPECT_EQ(bytes, ids.MemoryUsage());
  EXPECT_EQ(static_cast<size_t>(std::distance(ids.begin(), ids.end())), ids.size());
  for (uint32_t i = 768; i < 2048; ++i) ASSERT_TRUE(ids.Remove(i));
  for (uint32_t i = 128; i < 255; ++i) ASSERT_TRUE(ids.Remove(i));
  ASSERT_EQ(ids.size(), 128u);
  EXPECT_EQ(*ids.LowerBound(127), 127u);
  EXPECT_EQ(ids.LowerBound(128), ids.end());
}

TEST(PostingListTest, PagedSliceAndSeekAfterUpdates) {
  TextIndex idx;
  for (int i = 0; i < 2000; ++i) {
    idx.Add(std::to_string(i), i % 2 ? "alpha" : "alpha beta");
  }
  idx.Remove("255");
  size_t total = 0;
  const std::vector<std::string> expected{"254", "256", "257"};
  EXPECT_EQ(idx.LookupSlice("alpha", 254, 3, total), expected);
  EXPECT_EQ(total, 1999u);
  EXPECT_EQ(idx.PrefixLookupSlice("alph", 254, 3, 5, total), expected);
  EXPECT_EQ(idx.LookupAnd({"alpha", "beta"}).size(), 1000u);
  EXPECT_EQ(idx.PhraseLookup({"alpha", "beta"}, 0, true).size(), 1000u);
  std::vector<uint64_t> hits(4);
  idx.MarkCandidatesMatchingMultiTerms({"1998", "255", "25", "0"}, {"alpha", "beta"},
                                       false, "english", 3, 3, hits);
  EXPECT_EQ(hits, (std::vector<uint64_t>{3, 0, 1, 3}));
}

TEST(TextIndexTokenize, BasicTokenization) {
  auto tokens = TextIndex::Tokenize("Hello World");
  ASSERT_EQ(tokens.size(), 2u);
  EXPECT_EQ(tokens[0], "hello");
  EXPECT_EQ(tokens[1], "world");
}

TEST(TextIndexTokenize, PunctuationSplit) {
  auto tokens = TextIndex::Tokenize("hello, world! foo-bar");
  ASSERT_EQ(tokens.size(), 4u);
  EXPECT_EQ(tokens[0], "hello");
  EXPECT_EQ(tokens[1], "world");
  EXPECT_EQ(tokens[2], "foo");
  EXPECT_EQ(tokens[3], "bar");
}

TEST(TextIndexTokenize, StopWordsRemoved) {
  auto tokens = TextIndex::Tokenize("the quick brown fox is a test");
  // "the", "is", "a" are stop words
  ASSERT_EQ(tokens.size(), 4u);
  EXPECT_EQ(tokens[0], "quick");
  EXPECT_EQ(tokens[1], "brown");
  EXPECT_EQ(tokens[2], "fox");
  EXPECT_EQ(tokens[3], "test");
}

TEST(TextIndexTokenize, EmptyInput) {
  auto tokens = TextIndex::Tokenize("");
  EXPECT_TRUE(tokens.empty());
}

TEST(TextIndexTokenize, OnlyStopWords) {
  auto tokens = TextIndex::Tokenize("the a an is");
  EXPECT_TRUE(tokens.empty());
}

TEST(TextIndexTokenize, Numbers) {
  auto tokens = TextIndex::Tokenize("item123 456abc");
  ASSERT_EQ(tokens.size(), 2u);
  EXPECT_EQ(tokens[0], "item123");
  EXPECT_EQ(tokens[1], "456abc");
}

TEST(TextIndexTokenize, CaseNormalization) {
  auto tokens = TextIndex::Tokenize("UPPER lower MiXeD");
  ASSERT_EQ(tokens.size(), 3u);
  EXPECT_EQ(tokens[0], "upper");
  EXPECT_EQ(tokens[1], "lower");
  EXPECT_EQ(tokens[2], "mixed");
}

class TextIndexTest : public ::testing::Test {
 protected:
  TextIndex idx;

  void SetUp() override {
    idx.Add("d1", "the quick brown fox jumps over the lazy dog");
    idx.Add("d2", "a quick red car drives fast");
    idx.Add("d3", "the brown bear sleeps in the forest");
    idx.Add("d4", "quick quick quick fox fox");
  }
};

TEST_F(TextIndexTest, LookupSingleTerm) {
  auto ids = idx.Lookup("quick");
  ASSERT_EQ(ids.size(), 3u);
  EXPECT_EQ(ids[0], "d1");
  EXPECT_EQ(ids[1], "d2");
  EXPECT_EQ(ids[2], "d4");
}

TEST_F(TextIndexTest, LookupMissing) {
  auto ids = idx.Lookup("nonexistent");
  EXPECT_TRUE(ids.empty());
}

TEST_F(TextIndexTest, LookupStopWordIndexed) {
  // Stop words are indexed (for NOSTOPWORDS support) but filtered at query time
  auto ids = idx.Lookup("the");
  ASSERT_EQ(ids.size(), 2u);
  EXPECT_EQ(ids[0], "d1");
  EXPECT_EQ(ids[1], "d3");
}

TEST_F(TextIndexTest, SearchSingleTerm) {
  auto results = idx.Search({"fox"});
  ASSERT_EQ(results.size(), 2u);
  // d4 has higher TF for fox (2 occurrences in shorter doc)
  bool found_d1 = false, found_d4 = false;
  for (auto& r : results) {
    if (r.doc_id == "d1") found_d1 = true;
    if (r.doc_id == "d4") found_d4 = true;
    EXPECT_GT(r.score, 0.0);
  }
  EXPECT_TRUE(found_d1);
  EXPECT_TRUE(found_d4);
}

TEST_F(TextIndexTest, SearchMultipleTerms) {
  auto results = idx.Search({"quick", "fox"});
  ASSERT_GE(results.size(), 1u);
  // d1 and d4 contain both terms, should score higher
  EXPECT_TRUE(results[0].doc_id == "d4" || results[0].doc_id == "d1");
}

TEST_F(TextIndexTest, SearchBM25Ordering) {
  // "quick" appears 3 times in d4 (5 tokens total), once in d1 (7 tokens), once in d2 (5 tokens)
  auto results = idx.Search({"quick"});
  ASSERT_GE(results.size(), 3u);
  // d4 should rank highest due to highest TF
  EXPECT_EQ(results[0].doc_id, "d4");
}

TEST_F(TextIndexTest, SearchNoMatch) {
  auto results = idx.Search({"nonexistent"});
  EXPECT_TRUE(results.empty());
}

TEST_F(TextIndexTest, Remove) {
  idx.Remove("d1");
  auto ids = idx.Lookup("fox");
  ASSERT_EQ(ids.size(), 1u);
  EXPECT_EQ(ids[0], "d4");
}

TEST_F(TextIndexTest, RemoveNonexistent) {
  idx.Remove("d999");
  EXPECT_EQ(idx.NumDocs(), 4u);
}

TEST_F(TextIndexTest, AddReplace) {
  idx.Add("d1", "completely new content");
  auto ids = idx.Lookup("fox");
  ASSERT_EQ(ids.size(), 1u);
  EXPECT_EQ(ids[0], "d4");
  auto ids2 = idx.Lookup("completely");
  ASSERT_EQ(ids2.size(), 1u);
  EXPECT_EQ(ids2[0], "d1");
}

TEST_F(TextIndexTest, NumTermsAndDocs) {
  EXPECT_EQ(idx.NumDocs(), 4u);
  EXPECT_GT(idx.NumTerms(), 0u);
}

TEST_F(TextIndexTest, Clear) {
  idx.Clear();
  EXPECT_EQ(idx.NumDocs(), 0u);
  EXPECT_EQ(idx.NumTerms(), 0u);
  auto ids = idx.Lookup("quick");
  EXPECT_TRUE(ids.empty());
}

TEST(TextFieldIndicesTest, GetOrCreate) {
  TextFieldIndices indices;
  auto& idx1 = indices.GetOrCreate("title");
  idx1.Add("d1", "hello world");
  auto* idx2 = indices.Get("title");
  ASSERT_NE(idx2, nullptr);
  auto ids = idx2->Lookup("hello");
  ASSERT_EQ(ids.size(), 1u);
}

TEST(TextFieldIndicesTest, GetMissing) {
  TextFieldIndices indices;
  EXPECT_EQ(indices.Get("nonexistent"), nullptr);
}

// =============================================================
// Phase 45: CJK / Unicode Tokenization Tests
// =============================================================

TEST(CjkTokenizeTest, ChineseBigramAndUnigram) {
  auto bigrams = TextIndex::Tokenize("搜索引擎");
  ASSERT_EQ(bigrams.size(), 3u);
  EXPECT_EQ(bigrams[0], "搜索");
  EXPECT_EQ(bigrams[1], "索引");
  EXPECT_EQ(bigrams[2], "引擎");

  auto unigram = TextIndex::Tokenize("龙");
  ASSERT_EQ(unigram.size(), 1u);
  EXPECT_EQ(unigram[0], "龙");
}

TEST(CjkTokenizeTest, MixedAsciiAndCjk) {
  auto toks = TextIndex::Tokenize("Redis向量数据库v7");
  ASSERT_EQ(toks.size(), 6u);
  EXPECT_EQ(toks[0], "redis");
  EXPECT_EQ(toks[1], "向量");
  EXPECT_EQ(toks[2], "量数");
  EXPECT_EQ(toks[3], "数据");
  EXPECT_EQ(toks[4], "据库");
  EXPECT_EQ(toks[5], "v7");
}

TEST(CjkTokenizeTest, JapaneseAndKorean) {
  auto jp = TextIndex::Tokenize("データベース検索");
  EXPECT_GE(jp.size(), 6u);
  auto kr = TextIndex::Tokenize("검색엔진");
  ASSERT_EQ(kr.size(), 3u);
  EXPECT_EQ(kr[0], "검색");
  EXPECT_EQ(kr[1], "색엔");
  EXPECT_EQ(kr[2], "엔진");
}

TEST(CjkTokenizeTest, MalformedUtf8DoesNotCrash) {
  std::string bad = "\xFF\xFE\xC0hello\xE0\x80";
  auto toks = TextIndex::Tokenize(bad);
  ASSERT_EQ(toks.size(), 1u);
  EXPECT_EQ(toks[0], "hello");
}

TEST(CjkTokenizeTest, ChineseBm25AndPhraseSearch) {
  TextIndex idx;
  idx.Add("d1", "Redis向量搜索引擎支持高速检索", false, "chinese");
  idx.Add("d2", "传统关系型数据库", false, "chinese");

  auto hits = idx.Lookup("搜索");
  ASSERT_EQ(hits.size(), 1u);
  EXPECT_EQ(hits[0], "d1");

  auto phrase_tokens = TextIndex::TokenizeRaw("搜索引擎");
  auto ph = idx.PhraseSearch(phrase_tokens, 0, true);
  ASSERT_EQ(ph.size(), 1u);
  EXPECT_EQ(ph[0].doc_id, "d1");
}

TEST(TextIndexPhase47Test, SlotReuseAndFastRemoveChurn) {
  TextIndex idx;
  for (int i = 0; i < 500; i++) {
    idx.Add("doc" + std::to_string(i),
            "common term" + std::to_string(i) + " phrase target");
  }
  EXPECT_EQ(idx.NumDocs(), 500u);

  // Remove even docs
  for (int i = 0; i < 500; i += 2) {
    idx.Remove("doc" + std::to_string(i));
  }
  EXPECT_EQ(idx.NumDocs(), 250u);
  EXPECT_TRUE(idx.Lookup("term0").empty());
  EXPECT_EQ(idx.Lookup("term1").size(), 1u);

  // Re-insert with new IDs exercising free_ids_ slot reuse
  for (int i = 0; i < 250; i++) {
    idx.Add("new" + std::to_string(i), "reused phrase target");
  }
  EXPECT_EQ(idx.NumDocs(), 500u);
  auto ph = idx.PhraseLookup({"phrase", "target"}, 0, true);
  EXPECT_EQ(ph.size(), 500u);
  auto sr = idx.Search({"reused"});
  EXPECT_EQ(sr.size(), 250u);
}

TEST(CjkFmmDictTest, LongestMatchPreferenceAndBigramFallback) {
  std::unordered_set<std::string> dict = {"向量数据库", "数据库", "人工智能", "机器学习"};
  auto toks = TextIndex::TokenizeWithDict("向量数据库技术", dict);
  ASSERT_EQ(toks.size(), 2u);
  EXPECT_EQ(toks[0], "向量数据库");
  EXPECT_EQ(toks[1], "技术");

  // Mixed ASCII + Chinese FMM
  auto mixed = TextIndex::TokenizeWithDict("Redis向量数据库和机器学习v8", dict);
  EXPECT_EQ(mixed[0], "redis");
  EXPECT_EQ(mixed[1], "向量数据库");
  EXPECT_TRUE(std::find(mixed.begin(), mixed.end(), "机器学习") != mixed.end());
  EXPECT_EQ(mixed.back(), "v8");

  // Trailing single char after dict match
  auto tail = TextIndex::TokenizeWithDict("向量数据库好", dict);
  ASSERT_EQ(tail.size(), 2u);
  EXPECT_EQ(tail[0], "向量数据库");
  EXPECT_EQ(tail[1], "好");

  // OOV CJK falls back identically to bigrams
  auto oov = TextIndex::TokenizeWithDict("搜索引擎", dict);
  ASSERT_EQ(oov.size(), 3u);
  EXPECT_EQ(oov[0], "搜索");
  EXPECT_EQ(oov[1], "索引");
  EXPECT_EQ(oov[2], "引擎");

  // Empty dict falls back cleanly
  std::unordered_set<std::string> empty_dict;
  auto fb = TextIndex::TokenizeWithDict("搜索引擎", empty_dict);
  EXPECT_EQ(fb, oov);
}

TEST(CjkFmmDictTest, TextIndexAddAndExactCompoundLookup) {
  std::unordered_set<std::string> dict = {"向量数据库", "人工智能"};
  TextIndex idx;
  idx.Add("d1", "我们构建了高性能向量数据库", false, "chinese", false, false, &dict);
  idx.Add("d2", "向量和量数与数据以及据库", false, "chinese", false, false, &dict);

  // Exact compound token eliminates false-positive bigram collision on d2
  auto hits = idx.Lookup("向量数据库");
  ASSERT_EQ(hits.size(), 1u);
  EXPECT_EQ(hits[0], "d1");

  // OOV bigram in d1 still searchable
  auto oov_hits = idx.Lookup("性能");
  ASSERT_EQ(oov_hits.size(), 1u);
  EXPECT_EQ(oov_hits[0], "d1");
}

TEST(TextIndexWandTest, SearchTopKExactEquivalenceWithFullSearch) {
  TextIndex idx;
  std::vector<std::string> vocab = {
      "redis", "search", "vector", "engine", "fast",
      "memory", "cache", "index", "query", "hybrid"};
  for (int i = 0; i < 1000; i++) {
    std::string text;
    int len = 3 + (i % 12);
    for (int j = 0; j < len; j++) {
      if (j > 0) text += " ";
      text += vocab[(i * 7 + j * 3) % vocab.size()];
    }
    if (i % 50 == 0) text += " redis redis vector";
    idx.Add("doc_" + std::to_string(i), text);
  }
  // Exercise Remove + dirty TermStats recomputation
  for (int i = 0; i < 200; i += 3) {
    idx.Remove("doc_" + std::to_string(i));
  }

  std::vector<std::vector<std::string>> queries = {
      {"redis", "vector", "engine"},
      {"search", "fast", "cache", "hybrid"},
      {"redis", "redis", "index"},
      {"nonexistent", "redis"},
      {"nonexistent"},
  };
  const size_t ks[] = {1, 5, 10, 50, 2000};
  for (const auto& q : queries) {
    auto full = idx.Search(q);
    for (size_t k : ks) {
      auto topk = idx.SearchTopK(q, k);
      size_t expected_n = std::min(k, full.size());
      ASSERT_EQ(topk.size(), expected_n);
      for (size_t i = 0; i < expected_n; i++) {
        EXPECT_EQ(topk[i].doc_id, full[i].doc_id) << "rank=" << i << " k=" << k;
        EXPECT_NEAR(topk[i].score, full[i].score, 1e-9) << "rank=" << i << " k=" << k;
      }
    }
  }
  EXPECT_TRUE(idx.SearchTopK({"redis"}, 0).empty());
}

TEST(TextIndexWandTest, ConcurrentSearchTopKAfterRemoveThreadSafe) {
  TextIndex idx;
  std::vector<std::string> vocab = {
      "alpha", "beta", "gamma", "delta", "epsilon", "zeta", "eta", "theta"};
  for (int i = 0; i < 600; i++) {
    std::string text;
    for (int j = 0; j < 6; j++) {
      if (j > 0) text += " ";
      text += vocab[(i * 5 + j * 3) % vocab.size()];
    }
    if (i % 15 == 0) text += " alpha alpha beta";
    idx.Add("d_" + std::to_string(i), text);
  }
  // Remove docs to mark term_stats_ dirty across multiple terms
  for (int i = 0; i < 300; i += 2) {
    idx.Remove("d_" + std::to_string(i));
  }

  std::vector<std::vector<std::string>> queries = {
      {"alpha", "beta", "gamma"},
      {"delta", "epsilon", "zeta"},
      {"eta", "theta", "alpha"},
      {"nonexistent_term", "beta"},
  };
  std::vector<decltype(idx.Search(queries[0]))> expected;
  for (const auto& q : queries) {
    auto full = idx.Search(q);
    if (full.size() > 15) full.resize(15);
    expected.push_back(std::move(full));
  }

  // Hammer SearchTopK concurrently on const TextIndex while term_stats_ is dirty
  const TextIndex& cidx = idx;
  std::atomic<int> failures{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < 8; t++) {
    threads.emplace_back([&, t]() {
      for (int iter = 0; iter < 50; iter++) {
        size_t qi = static_cast<size_t>((t + iter) % queries.size());
        auto got = cidx.SearchTopK(queries[qi], 15);
        if (got.size() != expected[qi].size()) {
          failures.fetch_add(1);
          continue;
        }
        for (size_t i = 0; i < got.size(); i++) {
          if (got[i].doc_id != expected[qi][i].doc_id ||
              std::abs(got[i].score - expected[qi][i].score) > 1e-9) {
            failures.fetch_add(1);
            break;
          }
        }
      }
    });
  }
  for (auto& th : threads) th.join();
  EXPECT_EQ(failures.load(), 0);
}

TEST(TextIndexPhase75Test, HighCardinalityTermIdSlotReuse) {
  TextIndex idx;
  // Sliding window of 50 docs, each with 5 unique high-cardinality tokens (e.g. UUIDs/order IDs),
  // churned across 5,000 total documents (25,000 distinct tokens over lifetime).
  constexpr int kWindow = 50;
  constexpr int kTotal = 5000;
  for (int i = 0; i < kTotal; i++) {
    if (i >= kWindow) {
      idx.Remove("doc:" + std::to_string(i - kWindow));
    }
    std::string text = "sharedtoken uniq" + std::to_string(i) + "a uniq" + std::to_string(i) +
                       "b uniq" + std::to_string(i) + "c uniq" + std::to_string(i) + "d";
    idx.Add("doc:" + std::to_string(i), text);
  }
  EXPECT_EQ(idx.NumDocs(), static_cast<size_t>(kWindow));
  // Active unique terms = 1 shared + 50 * 4 = 201; term table must reuse freed slots and stay bounded
  EXPECT_EQ(idx.NumTerms(), static_cast<size_t>(1 + kWindow * 4));
  EXPECT_LE(idx.TermTableSize(), static_cast<size_t>(1 + (kWindow + 2) * 4));

  // Verify lookups for live docs still work and evicted docs are gone
  EXPECT_EQ(idx.Lookup("sharedtoken").size(), static_cast<size_t>(kWindow));
  EXPECT_EQ(idx.Lookup("uniq4999a").size(), 1u);
  EXPECT_TRUE(idx.Lookup("uniq0a").empty());

  // Remove remaining docs and verify postings + terms drop to 0
  for (int i = kTotal - kWindow; i < kTotal; i++) {
    idx.Remove("doc:" + std::to_string(i));
  }
  EXPECT_EQ(idx.NumDocs(), 0u);
  EXPECT_EQ(idx.NumTerms(), 0u);
  EXPECT_EQ(idx.StemMapSize(), 0u);
  EXPECT_EQ(idx.PhoneticMapSize(), 0u);
}

TEST(EnglishStemmerTest, PossessivesCanConsumeTheWholeWord) {
  EXPECT_EQ(StemEnglish("''s"), "");
  EXPECT_EQ(StemEnglish("''s'"), "");
  EXPECT_EQ(StemEnglish("'s'"), "s");
  EXPECT_EQ(StemEnglish("'a"), "'a");
}

TEST(EnglishStemmerTest, ExceptionsAndInflectionOrder) {
  constexpr const char* cases[][2] = {
      {"skies", "sky"},      {"'skies", "ski"},       {"dying", "die"},     {"'dying", "dy"},    {"news", "news"},
      {"innings", "inning"}, {"proceeds", "proceed"}, {"gently", "gentl"},  {"ties", "tie"},     {"cries", "cri"},
      {"gas", "gas"},        {"cats", "cat"},         {"agreedly", "agre"}, {"feed", "feed"},    {"bled", "bled"},
      {"hopping", "hop"},    {"hoping", "hope"},      {"flying", "fli"},    {"playing", "play"}, {"yelling", "yell"},
  };
  for (const auto& [word, stem] : cases) EXPECT_EQ(StemEnglish(word), stem) << word;
}

TEST(EnglishStemmerTest, RegionBoundariesAndSuffixPrecedence) {
  constexpr const char* cases[][2] = {
      // The special R1 prefixes do not change the original R2.
      {"generous", "gener"},
      {"arsenal", "arsen"},
      {"communism", "commun"},
      // Step 2 accepts a suffix before testing R1. Step 4 finds the first suffix inside R2.
      {"mentli", "mentli"},
      {"quickly", "quick"},
      {"fully", "fulli"},
      {"abement", "abem"},
      {"relational", "relat"},
      {"triplicate", "triplic"},
      {"abacative", "abac"},
      {"analogi", "analog"},
      {"demagogi", "demagog"},
      {"abaction", "abact"},
      {"abacxion", "abacxion"},
      {"controll", "controll"},
      {"agile", "agil"},
  };
  for (const auto& [word, stem] : cases) EXPECT_EQ(StemWord(word, "English"), stem) << word;
}

TEST(TextIndexLeakTest, RemoveCleansStemAndPhoneticMaps) {
  TextIndex idx;
  for (int i = 0; i < 200; i++) {
    std::string doc = "running quickly jumping stepping walking_" + std::to_string(i) + "ing";
    idx.Add("d:" + std::to_string(i), doc, /*phonetic=*/true, "english");
  }
  EXPECT_GT(idx.StemMapSize(), 0u);
  EXPECT_GT(idx.PhoneticMapSize(), 0u);

  for (int i = 0; i < 200; i++) {
    idx.Remove("d:" + std::to_string(i));
  }
  EXPECT_EQ(idx.NumDocs(), 0u);
  EXPECT_EQ(idx.NumTerms(), 0u);
  EXPECT_EQ(idx.StemMapSize(), 0u);
  EXPECT_EQ(idx.PhoneticMapSize(), 0u);
}

TEST(TextIndexMultiTermTest, MarkCandidatesMatchingMultiTermsGallopingBoundaryAndNonMonotonic) {
  TextIndex idx;
  std::vector<std::string> cands;
  for (int i = 0; i < 64; i++) {
    std::string id = "d:" + std::to_string(i);
    idx.Add(id, "redis search vector", false, "english");
    cands.push_back(id);
  }
  // Consecutive monotonic candidates hit every galloping boundary (cur+1, cur+3, cur+7, ...).
  std::vector<uint64_t> mask(cands.size(), 0ULL);
  idx.MarkCandidatesMatchingMultiTerms(cands, {"redis", "search"}, false, "english", 3, 0b11ULL, mask);
  for (size_t i = 0; i < cands.size(); i++) {
    EXPECT_EQ(mask[i], 0b11ULL) << "missed consecutive doc at index " << i;
  }

  // Non-monotonic (reversed) candidates must also match 100%.
  std::vector<std::string> rev_cands(cands.rbegin(), cands.rend());
  std::vector<uint64_t> rev_mask(rev_cands.size(), 0ULL);
  idx.MarkCandidatesMatchingMultiTerms(rev_cands, {"redis", "search"}, false, "english", 3, 0b11ULL, rev_mask);
  for (size_t i = 0; i < rev_cands.size(); i++) {
    EXPECT_EQ(rev_mask[i], 0b11ULL) << "missed reversed doc at index " << i;
  }
}

TEST(TextIndexLeakTest, ExtraPosPoolCompactsOnRepeatedUpdates) {
  TextIndex idx;
  for (int i = 0; i < 50; i++) {
    idx.Add("d:" + std::to_string(i), "alpha alpha alpha beta beta", false, "english");
  }
  size_t baseline_mem = idx.MemoryUsage();
  // Repeatedly overwrite docs with multi-position postings to trigger pool compaction.
  for (int round = 0; round < 40; round++) {
    for (int i = 0; i < 50; i++) {
      idx.Add("d:" + std::to_string(i), "alpha alpha alpha beta beta", false, "english");
    }
  }
  EXPECT_LT(idx.MemoryUsage(), baseline_mem * 3);
  // Phrase positions remain intact after compaction.
  auto hits = idx.PhraseLookup({"alpha", "beta"}, 0, true);
  EXPECT_EQ(hits.size(), 50u);
}

TEST(TextIndexBlocks, DeleteAndReinsertAcrossPages) {
  TextIndex idx;
  for (int i = 0; i < 8192; ++i) idx.Add(std::to_string(i), "hello hello world");
  EXPECT_EQ(idx.Search({"hello"}).size(), 8192u);
  for (int i = 0; i < 8192; i += 2) idx.Remove(std::to_string(i));
  EXPECT_EQ(idx.TermDocFreq("hello"), 4096u);
  for (int i = 0; i < 4096; ++i) idx.Add(std::to_string(9000 + i), "world");
  EXPECT_EQ(idx.Search({"world"}).size(), 8192u);
  for (int i = 1; i < 8192; i += 2) idx.Remove(std::to_string(i));
  EXPECT_EQ(idx.TermDocFreq("hello"), 0u);
  EXPECT_EQ(idx.TermDocFreq("world"), 4096u);
}
