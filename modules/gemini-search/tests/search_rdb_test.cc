#define VALKEYMODULE_API
extern "C" {
#include "valkeymodule.h"
}

#include "mock_valkeymodule_io.h"

#include <gtest/gtest.h>
#include "document_store.h"
#include "index_spec.h"
#include "query_parser.h"
#include "search_commands.h"
#include "search_internal.h"
#include "search_rdb.h"

#include <cmath>
#include <future>
#include <limits>
#include <string>
#include <unordered_map>
#include <vector>

class SearchRdbTest : public ::testing::Test {
 protected:
  void SetUp() override {
    InstallMockValkeyModuleIO();
    ClearAllGlobalState();
  }

  void TearDown() override { ClearAllGlobalState(); }
};

static bool CreateTestIndex(
    const std::string& name, IndexSpec spec,
    const std::vector<std::pair<std::string, std::unordered_map<std::string, std::string>>>& docs) {
  IndexEntry entry;
  entry.spec = std::move(spec);
  entry.RefreshQuerySchema();
  entry.SetLastAccessMs(NowMs());
  for (const auto& [id, fields] : docs) {
    entry.doc_store.Add(id, fields);
    AddDocToIndicesInternal(entry, id, fields);
  }
  return CreateIndexEntry(name, std::move(entry));
}

static void RoundTripAux() {
  MockRdbStream stream;
  AuxSaveSearch(stream.IO(), VALKEYMODULE_AUX_AFTER_RDB);
  ClearAllGlobalState();
  stream.Rewind();
  ASSERT_EQ(ValkeyModule_LoadUnsigned(stream.IO()), kSearchAuxEncVer);
  stream.Rewind();
  ASSERT_EQ(AuxLoadSearch(stream.IO(), kSearchEncVer, VALKEYMODULE_AUX_AFTER_RDB), VALKEYMODULE_OK);
  EXPECT_EQ(stream.read_pos, stream.buf.size());
}

TEST_F(SearchRdbTest, RoundTripTagAndNumeric) {
  IndexSpec spec;
  spec.name = "testidx";
  spec.fields = {
      {"name", FieldType::kTag, {}},
      {"price", FieldType::kNumeric, {}},
  };

  std::vector<std::pair<std::string, std::unordered_map<std::string, std::string>>>
      docs = {
          {"doc1", {{"name", "shoes"}, {"price", "100"}}},
          {"doc2", {{"name", "hat"}, {"price", "50"}}},
          {"doc3", {{"name", "shoes"}, {"price", "200"}}},
      };

  CreateTestIndex("testidx", spec, docs);

  RoundTripAux();

  auto* loaded = GetIndexEntry("testidx");
  ASSERT_NE(loaded, nullptr);
  EXPECT_EQ(loaded->spec.name, "testidx");
  EXPECT_EQ(loaded->spec.fields.size(), 2u);
  EXPECT_EQ(loaded->doc_store.Size(), 3u);

  auto* d1 = loaded->doc_store.Get("doc1");
  ASSERT_NE(d1, nullptr);
  EXPECT_EQ(d1->fields.at("name"), "shoes");
  EXPECT_EQ(d1->fields.at("price"), "100");

  auto* tag_idx = loaded->tag_indices.Get("name");
  ASSERT_NE(tag_idx, nullptr);
  EXPECT_EQ(tag_idx->Lookup("shoes").size(), 2u);

  auto* num_idx = loaded->numeric_indices.Get("price");
  ASSERT_NE(num_idx, nullptr);
  EXPECT_EQ(num_idx->RangeQuery(0, false, 150, false).size(), 2u);
}

TEST_F(SearchRdbTest, RoundTripVector) {
  IndexSpec spec;
  spec.name = "vecidx";
  VectorFieldParams vp;
  vp.algorithm = VectorAlgorithm::kFlat;
  vp.dim = 3;
  vp.metric = DistanceMetric::kL2;
  spec.fields = {
      {"label", FieldType::kTag, {}},
      {"embedding", FieldType::kVector, vp},
  };

  float v1[] = {1.0f, 0.0f, 0.0f};
  float v2[] = {0.0f, 1.0f, 0.0f};
  std::string blob1(reinterpret_cast<const char*>(v1), sizeof(v1));
  std::string blob2(reinterpret_cast<const char*>(v2), sizeof(v2));

  std::vector<std::pair<std::string, std::unordered_map<std::string, std::string>>>
      docs = {
          {"d1", {{"label", "x"}, {"embedding", blob1}}},
          {"d2", {{"label", "y"}, {"embedding", blob2}}},
      };

  CreateTestIndex("vecidx", spec, docs);

  RoundTripAux();

  auto* loaded = GetIndexEntry("vecidx");
  ASSERT_NE(loaded, nullptr);
  EXPECT_EQ(loaded->spec.fields[1].type, FieldType::kVector);
  EXPECT_EQ(loaded->spec.fields[1].vector_params.dim, 3u);
  EXPECT_EQ(loaded->spec.fields[1].vector_params.metric, DistanceMetric::kL2);
  EXPECT_EQ(loaded->doc_store.Size(), 2u);

  auto* vidx = loaded->vector_indices.Get("embedding");
  ASSERT_NE(vidx, nullptr);
  float query[] = {1.0f, 0.0f, 0.0f};
  auto results = vidx->KnnQuery(query, 1);
  ASSERT_EQ(results.size(), 1u);
  EXPECT_EQ(results[0].doc_id, "d1");
}

TEST_F(SearchRdbTest, RoundTripEmptyIndex) {
  IndexSpec spec;
  spec.name = "emptyidx";
  spec.fields = {{"tag", FieldType::kTag, {}}};
  CreateTestIndex("emptyidx", spec, {});

  RoundTripAux();

  auto* loaded = GetIndexEntry("emptyidx");
  ASSERT_NE(loaded, nullptr);
  EXPECT_EQ(loaded->doc_store.Size(), 0u);
  EXPECT_EQ(loaded->spec.fields.size(), 1u);
}

TEST_F(SearchRdbTest, RoundTripAllOptionsAndSynonyms) {
  IndexSpec spec;
  spec.name = "fullidx";
  spec.prefixes = {"item:", "prod:"};
  spec.language = "french";
  spec.source_type = IndexSourceType::kJson;
  spec.has_custom_stopwords = true;
  spec.custom_stopwords = {"le", "la"};
  spec.nofreqs = true;
  spec.nooffsets = true;
  spec.nohl = true;
  spec.temporary_ttl = 300;

  FieldSpec f1;
  f1.name = "title";
  f1.type = FieldType::kText;
  f1.json_path = "$.title";
  f1.nostem = true;
  f1.phonetic = "dm:en";
  f1.sortable = true;
  f1.noindex = false;
  f1.weight = 2.5;

  FieldSpec f2;
  f2.name = "notes";
  f2.type = FieldType::kText;
  f2.json_path = "$.notes";
  f2.noindex = true;

  VectorFieldParams vp;
  vp.algorithm = VectorAlgorithm::kHnsw;
  vp.dim = 4;
  vp.metric = DistanceMetric::kCosine;
  vp.m = 24;
  vp.ef_construction = 128;
  FieldSpec f3;
  f3.name = "vec";
  f3.type = FieldType::kVector;
  f3.vector_params = vp;

  spec.fields = {f1, f2, f3};

  CreateTestIndex("fullidx", spec, {
      {"item:1", {{"title", "Jon Smith"}, {"notes", "internal"}}},
  });
  auto* entry = GetIndexEntry("fullidx");
  ASSERT_NE(entry, nullptr);
  entry->synonyms.Update("g1", {"fast", "quick", "rapid"});
  entry->synonyms.Update("g2", {"car", "auto"});

  RoundTripAux();

  auto* loaded = GetIndexEntry("fullidx");
  ASSERT_NE(loaded, nullptr);
  EXPECT_EQ(loaded->spec.prefixes, (std::vector<std::string>{"item:", "prod:"}));
  EXPECT_EQ(loaded->spec.language, "french");
  EXPECT_EQ(loaded->spec.source_type, IndexSourceType::kJson);
  EXPECT_TRUE(loaded->spec.has_custom_stopwords);
  EXPECT_EQ(loaded->spec.custom_stopwords, (std::vector<std::string>{"le", "la"}));
  EXPECT_TRUE(loaded->spec.nofreqs);
  EXPECT_TRUE(loaded->spec.nooffsets);
  EXPECT_TRUE(loaded->spec.nohl);
  EXPECT_EQ(loaded->spec.temporary_ttl, 300);

  ASSERT_EQ(loaded->spec.fields.size(), 3u);
  EXPECT_TRUE(loaded->spec.fields[0].nostem);
  EXPECT_EQ(loaded->spec.fields[0].phonetic, "dm:en");
  EXPECT_TRUE(loaded->spec.fields[0].sortable);
  EXPECT_DOUBLE_EQ(loaded->spec.fields[0].weight, 2.5);
  EXPECT_EQ(loaded->spec.fields[0].json_path, "$.title");
  EXPECT_TRUE(loaded->spec.fields[1].noindex);
  EXPECT_EQ(loaded->spec.fields[2].vector_params.algorithm, VectorAlgorithm::kHnsw);
  EXPECT_EQ(loaded->spec.fields[2].vector_params.m, 24u);
  EXPECT_EQ(loaded->spec.fields[2].vector_params.ef_construction, 128u);

  // Verify phonetic index rebuilt after RDB load
  auto* txt = loaded->text_indices.Get("title");
  ASSERT_NE(txt, nullptr);
  EXPECT_EQ(txt->PhoneticLookup("John").size(), 1u);

  // Verify synonyms preserved
  auto syn_dump = loaded->synonyms.Dump();
  ASSERT_EQ(syn_dump.size(), 2u);
  EXPECT_EQ(syn_dump[0].first, "g1");
  EXPECT_EQ(syn_dump[1].first, "g2");
  EXPECT_EQ(loaded->synonyms.Expand("fast").size(), 2u);
}

TEST_F(SearchRdbTest, AuxRoundTripGlobalState) {
  GetAliases()["prod_alias"] = "idx_prod";
  GetAliases()["dev_alias"] = "idx_dev";

  GetTermDicts()["custom_dict"].Add({"alpha", "beta", "gamma"});

  GetConfig()["DEFAULT_DIALECT"] = "1";
  GetConfig()["TIMEOUT"] = "1500";
  GetConfig()["MINSTEMLEN"] = "65";  // Invalid value.

  MockRdbStream stream;
  AuxSaveSearch(stream.IO(), VALKEYMODULE_AUX_AFTER_RDB);
  stream.Rewind();

  ClearAllGlobalState();
  EXPECT_TRUE(GetAliases().empty());
  EXPECT_TRUE(GetTermDicts().empty());
  EXPECT_EQ(GetConfig()["DEFAULT_DIALECT"], "2");

  EXPECT_EQ(AuxLoadSearch(stream.IO(), kSearchEncVer, VALKEYMODULE_AUX_AFTER_RDB),
            VALKEYMODULE_OK);

  EXPECT_EQ(GetAliases().size(), 2u);
  EXPECT_EQ(GetAliases()["prod_alias"], "idx_prod");
  EXPECT_EQ(GetAliases()["dev_alias"], "idx_dev");

  ASSERT_EQ(GetTermDicts().count("custom_dict"), 1u);
  EXPECT_TRUE(GetTermDicts()["custom_dict"].Contains("beta"));
  EXPECT_EQ(GetTermDicts()["custom_dict"].Size(), 3u);

  EXPECT_EQ(GetConfig()["DEFAULT_DIALECT"], "1");
  EXPECT_EQ(GetConfig()["TIMEOUT"], "1500");
  EXPECT_EQ(GetConfig()["MINSTEMLEN"], "3");
}

TEST_F(SearchRdbTest, AuxCorruptedStreamIsAtomicAndReturnsErr) {
  GetAliases()["keep_me"] = "idx1";

  MockRdbStream bad;
  ValkeyModule_SaveUnsigned(bad.IO(), kSearchAuxEncVer);
  ValkeyModule_SaveUnsigned(bad.IO(), 5);  // claims 5 aliases, but truncated
  bad.Rewind();

  EXPECT_EQ(AuxLoadSearch(bad.IO(), kSearchEncVer, VALKEYMODULE_AUX_AFTER_RDB),
            VALKEYMODULE_ERR);
  // Existing global state untouched
  EXPECT_EQ(GetAliases().size(), 1u);
  EXPECT_EQ(GetAliases()["keep_me"], "idx1");
}

TEST_F(SearchRdbTest, AuxRejectsUnsupportedVersionsWithoutReplacingState) {
  MockRdbStream stream;
  AuxSaveSearch(stream.IO(), VALKEYMODULE_AUX_AFTER_RDB);
  GetAliases()["keep"] = "idx";
  stream.Rewind();
  ASSERT_EQ(AuxLoadSearch(stream.IO(), kSearchEncVer - 1, VALKEYMODULE_AUX_AFTER_RDB), VALKEYMODULE_ERR);
  for (uint64_t version : {0, 1, 2, 3, 4, 5, 6, 7, 9, 999}) {
    MockRdbStream bad;
    ValkeyModule_SaveUnsigned(bad.IO(), version);
    bad.buf.insert(bad.buf.end(), stream.buf.begin() + bad.buf.size(), stream.buf.end());
    bad.Rewind();
    EXPECT_EQ(AuxLoadSearch(bad.IO(), kSearchEncVer, VALKEYMODULE_AUX_AFTER_RDB), VALKEYMODULE_ERR);
    EXPECT_EQ(GetAliases().at("keep"), "idx");
  }
}

TEST_F(SearchRdbTest, AuxRejectsInvalidSchema) {
  IndexSpec spec;
  spec.name = "bad";
  spec.fields = {{"title", FieldType::kText, {}}};
  auto reject = [](const IndexSpec& invalid) {
    ClearAllGlobalState();
    ASSERT_TRUE(CreateTestIndex(invalid.name, invalid, {}));
    MockRdbStream stream;
    AuxSaveSearch(stream.IO(), VALKEYMODULE_AUX_AFTER_RDB);
    stream.Rewind();
    EXPECT_EQ(AuxLoadSearch(stream.IO(), kSearchEncVer, VALKEYMODULE_AUX_AFTER_RDB), VALKEYMODULE_ERR);
  };
  spec.fields[0].weight = -1;
  reject(spec);
  spec.fields[0].weight = std::numeric_limits<double>::quiet_NaN();
  reject(spec);
  spec.fields[0].weight = 1;
  spec.fields[0].type = static_cast<FieldType>(255);
  reject(spec);
  spec.fields[0].type = FieldType::kVector;
  spec.fields[0].vector_params.dim = 0;
  reject(spec);
}

TEST_F(SearchRdbTest, QueuedQueryRejectsReplacementFromSnapshot) {
  IndexSpec spec;
  spec.name = "queued";
  auto& field = spec.fields.emplace_back();
  field.name = "t";
  field.type = FieldType::kText;
  ASSERT_TRUE(CreateTestIndex(spec.name, spec, {}));
  auto original = GetIndexEntryShared(spec.name);
  ASSERT_TRUE(IsCurrentIndex(spec.name, original));

  MockRdbStream stream;
  AuxSaveSearch(stream.IO(), VALKEYMODULE_AUX_AFTER_RDB);
  stream.Rewind();
  SearchExecutor worker(1);
  std::promise<void> resume;
  auto barrier = resume.get_future().share();
  worker.Submit([barrier, original, name = spec.name]() {
    barrier.wait();
    EXPECT_FALSE(IsCurrentIndex(name, original));
  });
  EXPECT_EQ(AuxLoadSearch(stream.IO(), kSearchEncVer, VALKEYMODULE_AUX_AFTER_RDB), VALKEYMODULE_OK);
  resume.set_value();
  worker.Shutdown();
  EXPECT_TRUE(IsCurrentIndex(spec.name, GetIndexEntryShared(spec.name)));
}

TEST_F(SearchRdbTest, AuxClusterMetadataAndHnswRoundTrip) {
  SetClusterRdbMode(true);
  SetPersistedSchemaEpoch(7777);

  IndexSpec spec;
  spec.name = "cluster_hnsw_idx";
  spec.prefixes = {"vec:"};
  spec.language = "english";
  VectorFieldParams vp;
  vp.algorithm = VectorAlgorithm::kHnsw;
  vp.dim = 4;
  vp.metric = DistanceMetric::kL2;
  vp.m = 8;
  vp.ef_construction = 32;
  spec.fields = {
      {"title", FieldType::kText, {}},
      {"emb", FieldType::kVector, vp},
  };

  auto MakeVec = [](float a, float b, float c, float d) {
    float vals[4] = {a, b, c, d};
    return std::string(reinterpret_cast<const char*>(vals), sizeof(vals));
  };
  std::vector<std::pair<std::string, std::unordered_map<std::string, std::string>>> docs = {
      {"vec:1", {{"title", "alpha"}, {"emb", MakeVec(1.0f, 0.0f, 0.0f, 0.0f)}}},
      {"vec:2", {{"title", "beta"}, {"emb", MakeVec(0.0f, 1.0f, 0.0f, 0.0f)}}},
  };
  ASSERT_TRUE(CreateTestIndex("cluster_hnsw_idx", spec, docs));
  GetIndexEntry("cluster_hnsw_idx")->synonyms.Update("g1", {"alpha", "first"});
  GetAliases()["cluster_hnsw_idx"] = "other_index";  // Conflicting alias.
  GetAliases()["ch_alias"] = "cluster_hnsw_idx";

  MockRdbStream stream;
  AuxSaveSearch(stream.IO(), VALKEYMODULE_AUX_AFTER_RDB);
  stream.Rewind();

  ClearAllGlobalState();
  EXPECT_EQ(GetIndexEntry("cluster_hnsw_idx"), nullptr);
  EXPECT_EQ(GetPersistedSchemaEpoch(), 0u);

  ASSERT_EQ(AuxLoadSearch(stream.IO(), kSearchEncVer, VALKEYMODULE_AUX_AFTER_RDB), VALKEYMODULE_OK);
  EXPECT_EQ(GetPersistedSchemaEpoch(), 7777u);
  EXPECT_EQ(GetAliases().count("cluster_hnsw_idx"), 0u);
  EXPECT_EQ(GetAliases()["ch_alias"], "cluster_hnsw_idx");
  ASSERT_EQ(GetPendingClusterRecoveries().size(), 1u);
  EXPECT_EQ(GetPendingClusterRecoveries()[0], "cluster_hnsw_idx");

  auto* loaded = GetIndexEntry("cluster_hnsw_idx");
  ASSERT_NE(loaded, nullptr);
  EXPECT_EQ(loaded->spec.prefixes, (std::vector<std::string>{"vec:"}));
  EXPECT_EQ(loaded->synonyms.Dump().size(), 1u);

  // Prebuilt HNSW graph restored directly from aux_load without rebuilding!
  const auto* vidx = loaded->vector_indices.Get("emb");
  ASSERT_NE(vidx, nullptr);
  EXPECT_EQ(vidx->Size(), 2u);
  float q[4] = {0.99f, 0.01f, 0.0f, 0.0f};
  auto knn = vidx->KnnQuery(q, 1);
  ASSERT_EQ(knn.size(), 1u);
  EXPECT_EQ(knn[0].doc_id, "vec:1");
}

TEST_F(SearchRdbTest, ClusterSkipSnapshotPersistsOnlyKnownMembers) {
  SetClusterRdbMode(true);
  IndexSpec spec;
  spec.name = "limited";
  spec.skip_initial_scan = true;
  spec.prefixes = {"d:"};
  spec.fields = {{"t", FieldType::kText, {}}};
  ASSERT_TRUE(CreateTestIndex(spec.name, spec, {{"d:new", {{"t", "apple"}}}}));
  GetIndexEntry(spec.name)->pending_members.insert("d:pending");
  MockRdbStream stream;
  AuxSaveSearch(stream.IO(), VALKEYMODULE_AUX_AFTER_RDB);
  ClearAllGlobalState();
  stream.Rewind();
  EXPECT_EQ(ValkeyModule_LoadUnsigned(stream.IO()), kSearchAuxEncVer);
  stream.Rewind();
  ASSERT_EQ(AuxLoadSearch(stream.IO(), kSearchEncVer, VALKEYMODULE_AUX_AFTER_RDB), VALKEYMODULE_OK);
  auto* entry = GetIndexEntry(spec.name);
  ASSERT_NE(entry, nullptr);
  EXPECT_EQ(entry->pending_members, (std::unordered_set<std::string>{"d:new", "d:pending"}));
  EXPECT_EQ(entry->doc_store.Size(), 0u);
  EXPECT_EQ(GetPendingClusterRecoveries(), std::vector<std::string>{"limited"});
}

TEST_F(SearchRdbTest, StandalonePreservesDeferredJsonInsertsAndUpdates) {
  SetClusterRdbMode(false);
  IndexSpec spec;
  spec.name = "deferred";
  spec.prefixes = {"j:"};
  spec.source_type = IndexSourceType::kJson;
  spec.fields = {{"t", FieldType::kText, {}}};
  spec.fields[0].json_path = "$.t";
  ASSERT_TRUE(CreateTestIndex(spec.name, spec, {{"j:existing", {{"t", "before"}}}}));
  GetIndexEntry(spec.name)->pending_members = {"j:new", "j:existing"};
  RoundTripAux();

  auto* entry = GetIndexEntry(spec.name);
  ASSERT_NE(entry, nullptr);
  EXPECT_EQ(entry->pending_members, (std::unordered_set<std::string>{"j:new", "j:existing"}));
  EXPECT_FALSE(entry->bg_indexing);
  EXPECT_TRUE(GetPendingClusterRecoveries().empty());
  ASSERT_NE(entry->doc_store.Get("j:existing"), nullptr);
  EXPECT_EQ(entry->doc_store.Get("j:existing")->fields.at("t"), "before");
  EXPECT_FALSE(entry->doc_store.Contains("j:new"));

  entry->pending_members.insert("outside:prefix");
  MockRdbStream bad;
  AuxSaveSearch(bad.IO(), VALKEYMODULE_AUX_AFTER_RDB);
  bad.Rewind();
  EXPECT_EQ(AuxLoadSearch(bad.IO(), kSearchEncVer, VALKEYMODULE_AUX_AFTER_RDB), VALKEYMODULE_ERR);
  EXPECT_EQ(GetIndexEntry(spec.name), entry);
}

TEST_F(SearchRdbTest, FlatScanResumesOnlyWhenIncomplete) {
  SetClusterRdbMode(false);
  IndexSpec spec;
  spec.prefixes = {"d:"};
  VectorFieldParams vp;
  vp.algorithm = VectorAlgorithm::kFlat;
  vp.dim = 2;
  spec.fields = {{"v", FieldType::kVector, vp}};
  spec.name = "full";
  ASSERT_TRUE(CreateTestIndex(spec.name, spec, {}));
  GetIndexEntry("full")->bg_indexing = true;
  spec.name = "complete";
  ASSERT_TRUE(CreateTestIndex(spec.name, spec, {}));
  spec.name = "limited";
  spec.skip_initial_scan = true;
  ASSERT_TRUE(CreateTestIndex(spec.name, spec, {}));
  MockRdbStream stream;
  AuxSaveSearch(stream.IO(), VALKEYMODULE_AUX_AFTER_RDB);
  ClearAllGlobalState();
  stream.Rewind();
  ASSERT_EQ(AuxLoadSearch(stream.IO(), kSearchEncVer, VALKEYMODULE_AUX_AFTER_RDB), VALKEYMODULE_OK);
  ASSERT_NE(GetIndexEntry("full"), nullptr);
  ASSERT_NE(GetIndexEntry("limited"), nullptr);
  EXPECT_TRUE(GetIndexEntry("full")->bg_indexing);
  ASSERT_NE(GetIndexEntry("complete"), nullptr);
  EXPECT_FALSE(GetIndexEntry("complete")->bg_indexing);
  EXPECT_FALSE(GetIndexEntry("limited")->bg_indexing);
}

TEST_F(SearchRdbTest, AuxStandaloneInlineDocsAndHnswRoundTrip) {
  SetClusterRdbMode(false);

  IndexSpec spec;
  spec.name = "standalone_aux_idx";
  spec.language = "english";
  VectorFieldParams vp;
  vp.algorithm = VectorAlgorithm::kHnsw;
  vp.dim = 4;
  vp.metric = DistanceMetric::kL2;
  vp.m = 8;
  vp.ef_construction = 32;
  spec.fields = {
      {"tag", FieldType::kTag, {}},
      {"title", FieldType::kText, {}},
      {"emb", FieldType::kVector, vp},
  };

  auto MakeVec = [](float a, float b, float c, float d) {
    float vals[4] = {a, b, c, d};
    return std::string(reinterpret_cast<const char*>(vals), sizeof(vals));
  };
  std::vector<std::pair<std::string, std::unordered_map<std::string, std::string>>> docs = {
      {"d1", {{"tag", "red"}, {"title", "fast engine"}, {"emb", MakeVec(1.0f, 0.0f, 0.0f, 0.0f)}}},
      {"d2", {{"tag", "blue"}, {"title", "vector search"}, {"emb", MakeVec(0.0f, 1.0f, 0.0f, 0.0f)}}},
  };
  ASSERT_TRUE(CreateTestIndex("standalone_aux_idx", spec, docs));
  GetIndexEntry("standalone_aux_idx")->doc_store.SetPayload("d1", "pl_one");
  GetIndexEntry("standalone_aux_idx")->synonyms.Update("g1", {"fast", "quick"});

  MockRdbStream stream;
  AuxSaveSearch(stream.IO(), VALKEYMODULE_AUX_AFTER_RDB);
  stream.Rewind();

  // Add a stale index that should be replaced by the authoritative snapshot.
  IndexSpec stale_spec;
  stale_spec.name = "stale_idx";
  stale_spec.fields = {{"t", FieldType::kTag, {}}};
  ASSERT_TRUE(CreateTestIndex("stale_idx", stale_spec, {}));

  ASSERT_EQ(AuxLoadSearch(stream.IO(), kSearchEncVer, VALKEYMODULE_AUX_AFTER_RDB), VALKEYMODULE_OK);
  EXPECT_EQ(GetIndexEntry("stale_idx"), nullptr);
  EXPECT_TRUE(GetPendingClusterRecoveries().empty());

  auto* loaded = GetIndexEntry("standalone_aux_idx");
  ASSERT_NE(loaded, nullptr);
  EXPECT_EQ(loaded->doc_store.Size(), 2u);
  ASSERT_NE(loaded->doc_store.Get("d1"), nullptr);
  EXPECT_TRUE(loaded->doc_store.Get("d1")->has_payload);
  EXPECT_EQ(loaded->doc_store.Get("d1")->payload, "pl_one");
  EXPECT_EQ(loaded->synonyms.Dump().size(), 1u);

  // Secondary indices (tag + text + prebuilt HNSW) all restored directly.
  const auto* tidx = loaded->tag_indices.Get("tag");
  ASSERT_NE(tidx, nullptr);
  EXPECT_EQ(tidx->Lookup("red").size(), 1u);

  const auto* vidx = loaded->vector_indices.Get("emb");
  ASSERT_NE(vidx, nullptr);
  EXPECT_EQ(vidx->Size(), 2u);
  float q[4] = {0.99f, 0.01f, 0.0f, 0.0f};
  auto knn = vidx->KnnQuery(q, 1);
  ASSERT_EQ(knn.size(), 1u);
  EXPECT_EQ(knn[0].doc_id, "d1");
}

TEST_F(SearchRdbTest, AuxStandaloneEmptySnapshotClearsStaleIndices) {
  SetClusterRdbMode(false);
  MockRdbStream empty_stream;
  AuxSaveSearch(empty_stream.IO(), VALKEYMODULE_AUX_AFTER_RDB);
  empty_stream.Rewind();

  IndexSpec spec;
  spec.name = "to_be_cleared";
  spec.fields = {{"t", FieldType::kTag, {}}};
  ASSERT_TRUE(CreateTestIndex("to_be_cleared", spec, {}));
  ASSERT_NE(GetIndexEntry("to_be_cleared"), nullptr);

  ASSERT_EQ(AuxLoadSearch(empty_stream.IO(), kSearchEncVer, VALKEYMODULE_AUX_AFTER_RDB),
            VALKEYMODULE_OK);
  EXPECT_EQ(GetIndexEntry("to_be_cleared"), nullptr);
}

TEST_F(SearchRdbTest, AuxHandlesMoreThanTenFieldsAndBinaryVectors) {
  IndexSpec spec;
  spec.name = "wideidx";
  spec.language = "english";
  VectorFieldParams vp;
  vp.algorithm = VectorAlgorithm::kFlat;
  vp.dim = 2;
  vp.metric = DistanceMetric::kL2;

  for (int i = 0; i < 14; i++) {
    spec.fields.push_back({"f" + std::to_string(i), FieldType::kTag, {}});
  }
  spec.fields.push_back({"vec", FieldType::kVector, vp});

  std::unordered_map<std::string, std::string> doc_fields;
  for (int i = 0; i < 14; i++) {
    doc_fields["f" + std::to_string(i)] = "val" + std::to_string(i);
  }
  float v[] = {0.0f, 1.5f};  // contains NUL bytes
  std::string vblob(reinterpret_cast<const char*>(v), sizeof(v));
  doc_fields["vec"] = vblob;

  CreateTestIndex("wideidx", spec, {{"doc_wide", doc_fields}});
  GetIndexEntry("wideidx")->synonyms.Update("syn1", {"big", "large"});

  RoundTripAux();
  auto* entry = GetIndexEntry("wideidx");
  ASSERT_NE(entry, nullptr);
  auto* doc = entry->doc_store.Get("doc_wide");
  ASSERT_NE(doc, nullptr);
  EXPECT_EQ(doc->FieldsCopy(), doc_fields);
  EXPECT_EQ(entry->synonyms.Dump().size(), 1u);
}

TEST_F(SearchRdbTest, RoundTripVectorBqAndCustomDict) {
  IndexSpec spec;
  spec.name = "bqidx";
  spec.language = "english";
  spec.language_field = "lang";
  spec.custom_dict = "my_dict";

  VectorFieldParams vp;
  vp.algorithm = VectorAlgorithm::kHnsw;
  vp.dim = 64;
  vp.metric = DistanceMetric::kCosine;
  vp.m = 16;
  vp.ef_construction = 64;
  vp.quantization = VectorQuantization::kBq;
  spec.fields = {
      {"title", FieldType::kText, {}},
      {"vec", FieldType::kVector, vp},
  };

  std::vector<float> v1(64, 1.0f);
  std::vector<float> v2(64, -1.0f);
  std::string b1(reinterpret_cast<const char*>(v1.data()), v1.size() * sizeof(float));
  std::string b2(reinterpret_cast<const char*>(v2.data()), v2.size() * sizeof(float));

  CreateTestIndex("bqidx", spec, {
      {"d1", {{"title", "positive"}, {"vec", b1}}},
      {"d2", {{"title", "negative"}, {"vec", b2}}},
  });

  RoundTripAux();

  auto* loaded = GetIndexEntry("bqidx");
  ASSERT_NE(loaded, nullptr);
  EXPECT_EQ(loaded->spec.custom_dict, "my_dict");
  EXPECT_EQ(loaded->spec.language_field, "lang");
  EXPECT_EQ(loaded->spec.fields[1].vector_params.quantization, VectorQuantization::kBq);

  auto* vidx = loaded->vector_indices.Get("vec");
  ASSERT_NE(vidx, nullptr);
  auto res = vidx->KnnQuery(v1.data(), 1);
  ASSERT_EQ(res.size(), 1u);
  EXPECT_EQ(res[0].doc_id, "d1");
}

TEST_F(SearchRdbTest, RdbByteByByteTruncationAndBitFlipFuzz) {
  IndexSpec spec;
  spec.name = "fuzzidx";
  spec.prefixes = {"f:"};
  spec.language = "english";
  spec.language_field = "lang";
  spec.custom_dict = "dict1";
  spec.has_custom_stopwords = true;
  spec.custom_stopwords = {"the"};

  VectorFieldParams vp;
  vp.algorithm = VectorAlgorithm::kHnsw;
  vp.dim = 8;
  vp.metric = DistanceMetric::kL2;
  vp.quantization = VectorQuantization::kBq;

  spec.fields = {
      {"title", FieldType::kText, {}},
      {"tag", FieldType::kTag, {}},
      {"price", FieldType::kNumeric, {}},
      {"vec", FieldType::kVector, vp},
  };

  float v[8] = {1, -1, 2, -2, 3, -3, 4, -4};
  std::string vblob(reinterpret_cast<const char*>(v), sizeof(v));
  CreateTestIndex("fuzzidx", spec, {
      {"f:1", {{"title", "hello world"}, {"tag", "a,b"}, {"price", "42.5"}, {"vec", vblob}}},
  });
  GetIndexEntry("fuzzidx")->doc_store.SetPayload("f:1", "payload_bytes");
  GetIndexEntry("fuzzidx")->synonyms.Update("g1", {"hello", "hi"});

  MockRdbStream full;
  AuxSaveSearch(full.IO(), VALKEYMODULE_AUX_AFTER_RDB);
  EraseIndexEntry("fuzzidx");

  for (size_t cut = 0; cut < full.buf.size(); cut++) {
    MockRdbStream partial;
    partial.buf.assign(full.buf.begin(), full.buf.begin() + static_cast<ptrdiff_t>(cut));
    partial.Rewind();
    ASSERT_EQ(AuxLoadSearch(partial.IO(), kSearchEncVer, VALKEYMODULE_AUX_AFTER_RDB), VALKEYMODULE_ERR)
        << "cut=" << cut;
    EXPECT_EQ(GetIndexEntry("fuzzidx"), nullptr);
  }

  // Deterministic single-byte bit-flip fuzzing across the buffer
  for (size_t pos = 0; pos < full.buf.size(); pos += 3) {
    MockRdbStream corrupted;
    corrupted.buf = full.buf;
    corrupted.buf[pos] ^= 0xFF;
    corrupted.Rewind();
    ClearAllGlobalState();
    int rc = AuxLoadSearch(corrupted.IO(), kSearchEncVer, VALKEYMODULE_AUX_AFTER_RDB);
    if (rc == VALKEYMODULE_ERR) EXPECT_EQ(GetIndexEntry("fuzzidx"), nullptr);
  }
}

TEST_F(SearchRdbTest, MultiValueNumericIndexingAndRdbRoundTrip) {
  IndexSpec spec;
  spec.name = "mvnum";
  FieldSpec f;
  f.name = "prices";
  f.type = FieldType::kNumeric;
  f.sortable = true;
  spec.fields = {f};

  CreateTestIndex("mvnum", spec, {
      {"d1", {{"prices", "10,50,100"}}},
      {"d2", {{"prices", "25"}}},
  });

  auto* entry = GetIndexEntry("mvnum");
  ASSERT_NE(entry, nullptr);
  auto* nidx = entry->numeric_indices.Get("prices");
  ASSERT_NE(nidx, nullptr);
  EXPECT_EQ(nidx->RangeQuery(9, false, 11, false), (std::vector<std::string>{"d1"}));
  EXPECT_EQ(nidx->RangeQuery(49, false, 51, false), (std::vector<std::string>{"d1"}));
  EXPECT_EQ(nidx->RangeQuery(99, false, 101, false), (std::vector<std::string>{"d1"}));
  EXPECT_EQ(nidx->RangeQuery(0, false, 200, false), (std::vector<std::string>{"d1", "d2"}));

  // RDB round-trip preserves all multi-value numeric entries
  RoundTripAux();
  auto* loaded = GetIndexEntry("mvnum");
  ASSERT_NE(loaded, nullptr);
  auto* nidx2 = loaded->numeric_indices.Get("prices");
  ASSERT_NE(nidx2, nullptr);
  EXPECT_EQ(nidx2->RangeQuery(99, false, 101, false), (std::vector<std::string>{"d1"}));

  // Removing doc cleans up all multi-value numeric entries
  RemoveDocFromIndices(*loaded, "d1");
  loaded->doc_store.Remove("d1");
  EXPECT_TRUE(nidx2->RangeQuery(9, false, 11, false).empty());
  EXPECT_TRUE(nidx2->RangeQuery(49, false, 51, false).empty());
  EXPECT_TRUE(nidx2->RangeQuery(99, false, 101, false).empty());
  EXPECT_EQ(nidx2->RangeQuery(0, false, 200, false), (std::vector<std::string>{"d2"}));
}

TEST_F(SearchRdbTest, RoundTripHnswDirectPersistence) {
  constexpr size_t kDim = 16;
  constexpr size_t kDocs = 60;

  IndexSpec spec;
  spec.name = "hnsw";
  spec.prefixes = {"h:"};

  VectorFieldParams vp_fp32;
  vp_fp32.algorithm = VectorAlgorithm::kHnsw;
  vp_fp32.dim = kDim;
  vp_fp32.metric = DistanceMetric::kL2;
  vp_fp32.m = 12;
  vp_fp32.ef_construction = 80;
  vp_fp32.quantization = VectorQuantization::kNone;

  VectorFieldParams vp_sq8 = vp_fp32;
  vp_sq8.metric = DistanceMetric::kCosine;
  vp_sq8.quantization = VectorQuantization::kSq8;

  VectorFieldParams vp_bq = vp_fp32;
  vp_bq.metric = DistanceMetric::kCosine;
  vp_bq.quantization = VectorQuantization::kBq;

  spec.fields = {
      {"tag", FieldType::kTag, {}},
      {"v_fp32", FieldType::kVector, vp_fp32},
      {"v_sq8", FieldType::kVector, vp_sq8},
      {"v_bq", FieldType::kVector, vp_bq},
  };

  std::vector<std::pair<std::string, std::unordered_map<std::string, std::string>>> docs;
  std::vector<float> vec(kDim);
  for (size_t i = 0; i < kDocs; i++) {
    for (size_t d = 0; d < kDim; d++) {
      vec[d] = std::sin(static_cast<float>(i * 7 + d * 3)) * 2.0f;
    }
    std::string blob(reinterpret_cast<const char*>(vec.data()), kDim * sizeof(float));
    docs.push_back({"h:" + std::to_string(i),
                    {{"tag", i % 2 == 0 ? "even" : "odd"},
                     {"v_fp32", blob},
                     {"v_sq8", blob},
                     {"v_bq", blob}}});
  }

  ASSERT_TRUE(CreateTestIndex("hnsw", spec, docs));
  auto* orig = GetIndexEntry("hnsw");
  ASSERT_NE(orig, nullptr);

  // Remove a few docs before save to test tombstone compaction
  for (size_t i = 0; i < kDocs; i += 10) {
    std::string id = "h:" + std::to_string(i);
    RemoveDocFromIndices(*orig, id);
    orig->doc_store.Remove(id);
  }

  std::vector<float> query(kDim);
  for (size_t d = 0; d < kDim; d++) query[d] = std::cos(static_cast<float>(d + 1));

  auto orig_fp32 = orig->vector_indices.Get("v_fp32")->KnnQueryEf(query.data(), 10, 32);
  auto orig_sq8 = orig->vector_indices.Get("v_sq8")->KnnQueryEf(query.data(), 10, 32);
  auto orig_bq = orig->vector_indices.Get("v_bq")->KnnQueryEf(query.data(), 10, 32);
  ASSERT_EQ(orig_fp32.size(), 10u);

  RoundTripAux();

  auto* loaded = GetIndexEntry("hnsw");
  ASSERT_NE(loaded, nullptr);
  EXPECT_EQ(loaded->doc_store.Size(), kDocs - kDocs / 10);

  auto new_fp32 = loaded->vector_indices.Get("v_fp32")->KnnQueryEf(query.data(), 10, 32);
  auto new_sq8 = loaded->vector_indices.Get("v_sq8")->KnnQueryEf(query.data(), 10, 32);
  auto new_bq = loaded->vector_indices.Get("v_bq")->KnnQueryEf(query.data(), 10, 32);

  ASSERT_EQ(new_fp32.size(), orig_fp32.size());
  ASSERT_EQ(new_sq8.size(), orig_sq8.size());
  ASSERT_EQ(new_bq.size(), orig_bq.size());
  for (size_t i = 0; i < 10; i++) {
    EXPECT_EQ(new_fp32[i].doc_id, orig_fp32[i].doc_id);
    EXPECT_FLOAT_EQ(new_fp32[i].score, orig_fp32[i].score);
    EXPECT_EQ(new_sq8[i].doc_id, orig_sq8[i].doc_id);
    EXPECT_FLOAT_EQ(new_sq8[i].score, orig_sq8[i].score);
    EXPECT_EQ(new_bq[i].doc_id, orig_bq[i].doc_id);
    EXPECT_FLOAT_EQ(new_bq[i].score, orig_bq[i].score);
  }
}

TEST_F(SearchRdbTest, RoundTripBqRerank) {
  constexpr size_t kDim = 16;
  IndexSpec spec;
  spec.name = "bqrr";

  VectorFieldParams vp_fp16;
  vp_fp16.algorithm = VectorAlgorithm::kHnsw;
  vp_fp16.dim = kDim;
  vp_fp16.metric = DistanceMetric::kCosine;
  vp_fp16.quantization = VectorQuantization::kBq;
  vp_fp16.rerank = VectorRerankType::kFp16;
  vp_fp16.bq_oversample = 6;

  VectorFieldParams vp_sq8 = vp_fp16;
  vp_sq8.algorithm = VectorAlgorithm::kFlat;
  vp_sq8.rerank = VectorRerankType::kSq8;
  vp_sq8.bq_oversample = 8;

  spec.fields = {
      {"v_hnsw", FieldType::kVector, vp_fp16},
      {"v_flat", FieldType::kVector, vp_sq8},
  };

  std::vector<std::pair<std::string, std::unordered_map<std::string, std::string>>> docs;
  std::vector<float> vec(kDim);
  for (size_t i = 0; i < 24; i++) {
    for (size_t d = 0; d < kDim; d++) vec[d] = std::sin(static_cast<float>(i * 5 + d));
    std::string blob(reinterpret_cast<const char*>(vec.data()), kDim * sizeof(float));
    docs.push_back({"r" + std::to_string(i), {{"v_hnsw", blob}, {"v_flat", blob}}});
  }

  ASSERT_TRUE(CreateTestIndex("bqrr", spec, docs));

  std::vector<float> q(kDim, 0.5f);
  auto orig_h = GetIndexEntry("bqrr")->vector_indices.Get("v_hnsw")->KnnQueryEf(q.data(), 5, 32, 6);
  auto orig_f = GetIndexEntry("bqrr")->vector_indices.Get("v_flat")->KnnQueryEf(q.data(), 5, 0, 8);

  RoundTripAux();
  auto* loaded = GetIndexEntry("bqrr");
  ASSERT_NE(loaded, nullptr);
  EXPECT_EQ(loaded->spec.fields[0].vector_params.rerank, VectorRerankType::kFp16);
  EXPECT_EQ(loaded->spec.fields[0].vector_params.bq_oversample, 6u);
  EXPECT_EQ(loaded->spec.fields[1].vector_params.rerank, VectorRerankType::kSq8);
  EXPECT_EQ(loaded->spec.fields[1].vector_params.bq_oversample, 8u);

  auto post_h = loaded->vector_indices.Get("v_hnsw")->KnnQueryEf(q.data(), 5, 32, 6);
  auto post_f = loaded->vector_indices.Get("v_flat")->KnnQueryEf(q.data(), 5, 0, 8);
  ASSERT_EQ(post_h.size(), orig_h.size());
  ASSERT_EQ(post_f.size(), orig_f.size());
  for (size_t i = 0; i < 5; i++) {
    EXPECT_EQ(post_h[i].doc_id, orig_h[i].doc_id);
    EXPECT_FLOAT_EQ(post_h[i].score, orig_h[i].score);
    EXPECT_EQ(post_f[i].doc_id, orig_f[i].doc_id);
    EXPECT_FLOAT_EQ(post_f[i].score, orig_f[i].score);
  }
}

TEST_F(SearchRdbTest, ClusterAuxLoadClearsStaleIndicesEvenWhenEmpty) {
  // 1. Save an empty Cluster AUX snapshot (0 cluster indices)
  ClearAllGlobalState();
  SetClusterRdbMode(true);
  MockRdbStream empty_cluster_aux;
  AuxSaveSearch(empty_cluster_aux.IO(), VALKEYMODULE_AUX_AFTER_RDB);

  // 2. Populate a stale index (simulating Replica before PSYNC full resync)
  IndexSpec stale_spec;
  stale_spec.name = "stale_idx";
  stale_spec.fields = {{"t", FieldType::kTag, {}}};
  ASSERT_TRUE(CreateTestIndex("stale_idx", stale_spec, {{"d1", {{"t", "v1"}}}}));
  ASSERT_NE(GetIndexEntry("stale_idx"), nullptr);

  // Loading empty cluster AUX snapshot in cluster mode MUST clear stale indices
  empty_cluster_aux.Rewind();
  ASSERT_EQ(AuxLoadSearch(empty_cluster_aux.IO(), kSearchEncVer, VALKEYMODULE_AUX_AFTER_RDB),
            VALKEYMODULE_OK);
  EXPECT_EQ(GetIndexEntry("stale_idx"), nullptr);
}

TEST_F(SearchRdbTest, RoundTripIndexInstanceIdAndMultiUpstreamSkipSyncState) {
  SetClusterRdbMode(true);
  SetPersistedSchemaEpoch(42);

  IndexSpec spec;
  spec.name = "skip_idx";
  spec.prefixes = {"doc:"};
  spec.skip_initial_scan = true;
  spec.instance_id = 39;
  spec.fields = {{"body", FieldType::kText, {}}};
  ASSERT_TRUE(CreateTestIndex("skip_idx", spec, {{"doc:one", {{"body", "hello"}}}}));

  {
    std::lock_guard<std::mutex> slk(GetAsmSkipSyncMutex());
    PersistedPendingSkipJob pjob;
    pjob.job_name = "job_local";
    pjob.slot_ranges = {{13362, 13363}};
    pjob.upstreams = {
        {"job_up_1", "node_a", {{13362, 13362}}},
        {"job_up_2", "node_b", {{13363, 13363}}},
    };
    pjob.target_indices = {{"skip_idx", 39}};
    pjob.deferred_keys = {"doc:{asm9}:one", "doc:{t21948}:one"};
    pjob.pre_collected_members = {{"skip_idx", 39, "doc:{asm9}:one"}};
    pjob.source_unknown = true;
    GetPersistedPendingSkipJobs()["job_local"] = std::move(pjob);

    PersistedExportSkipSnapshot snap;
    snap.created_ms = 123456;
    snap.slot_ranges = {{13362, 13363}};
    snap.upstreams = {{"job_origin", "node_orig", {{13363, 13363}}}};
    snap.entries = {
        {"skip_idx", 39, "doc:{asm9}:one"},
        {"skip_idx", 11, "doc:{asm9}:stale_old_inst"},
    };
    GetPersistedExportSkipSnapshots()["job_export"] = std::move(snap);
    RecomputeAsmSkipSyncIncompleteSlotsLocked();
  }

  RoundTripAux();

  auto* loaded = GetIndexEntry("skip_idx");
  ASSERT_NE(loaded, nullptr);
  EXPECT_EQ(loaded->spec.instance_id, 39u);

  std::lock_guard<std::mutex> slk(GetAsmSkipSyncMutex());
  ASSERT_EQ(GetPersistedPendingSkipJobs().size(), 1u);
  const auto& pjob = GetPersistedPendingSkipJobs().at("job_local");
  EXPECT_EQ(pjob.slot_ranges, (std::vector<std::pair<uint16_t, uint16_t>>{{13362, 13363}}));
  ASSERT_EQ(pjob.upstreams.size(), 2u);
  EXPECT_EQ(pjob.upstreams[0].job_name, "job_up_1");
  EXPECT_EQ(pjob.upstreams[0].slot_ranges, (std::vector<std::pair<uint16_t, uint16_t>>{{13362, 13362}}));
  EXPECT_EQ(pjob.upstreams[1].job_name, "job_up_2");
  EXPECT_EQ(pjob.upstreams[1].slot_ranges, (std::vector<std::pair<uint16_t, uint16_t>>{{13363, 13363}}));
  ASSERT_EQ(pjob.target_indices.size(), 1u);
  EXPECT_EQ(pjob.target_indices[0].name, "skip_idx");
  EXPECT_EQ(pjob.target_indices[0].instance_id, 39u);
  EXPECT_EQ(pjob.deferred_keys.size(), 2u);
  ASSERT_EQ(pjob.pre_collected_members.size(), 1u);
  EXPECT_EQ(pjob.pre_collected_members[0].instance_id, 39u);
  EXPECT_EQ(pjob.pre_collected_members[0].doc_id, "doc:{asm9}:one");
  EXPECT_TRUE(pjob.source_unknown);

  ASSERT_EQ(GetPersistedExportSkipSnapshots().size(), 1u);
  const auto& snap = GetPersistedExportSkipSnapshots().at("job_export");
  EXPECT_EQ(snap.created_ms, 123456);
  EXPECT_EQ(snap.slot_ranges, (std::vector<std::pair<uint16_t, uint16_t>>{{13362, 13363}}));
  ASSERT_EQ(snap.upstreams.size(), 1u);
  EXPECT_EQ(snap.upstreams[0].job_name, "job_origin");
  ASSERT_EQ(snap.entries.size(), 2u);
  EXPECT_EQ(snap.entries[0].instance_id, 11u);
  EXPECT_EQ(snap.entries[1].instance_id, 39u);

  EXPECT_EQ(GetAsmSkipSyncIncompleteSlots()[13362].load(), 1u);
  EXPECT_EQ(GetAsmSkipSyncIncompleteSlots()[13363].load(), 1u);
  EXPECT_EQ(GetAsmSkipSyncIncompleteSlots()[13364].load(), 0u);
}

TEST_F(SearchRdbTest, SlotRangeSetAlgebra) {
  using Ranges = std::vector<std::pair<uint16_t, uint16_t>>;

  // Normalize merges adjacent & overlapping intervals
  EXPECT_EQ(NormalizeSlotRanges({{13363, 13363}, {13362, 13362}, {10, 20}, {15, 25}}),
            (Ranges{{10, 25}, {13362, 13363}}));

  // Partial split: [13362, 13363] minus [13362] leaves [13363]
  EXPECT_EQ(IntersectSlotRanges({{13362, 13363}}, {{13362, 13362}}), (Ranges{{13362, 13362}}));
  EXPECT_EQ(SubtractSlotRanges({{13362, 13363}}, {{13362, 13362}}), (Ranges{{13363, 13363}}));

  // Middle hole subtraction
  EXPECT_EQ(SubtractSlotRanges({{100, 200}}, {{120, 150}}), (Ranges{{100, 119}, {151, 200}}));

  // Multi-job merge union
  EXPECT_EQ(UnionSlotRanges({{13362, 13362}}, {{13363, 13363}}), (Ranges{{13362, 13363}}));
  EXPECT_TRUE(SlotInRanges(13362, {{13362, 13363}}));
  EXPECT_FALSE(SlotInRanges(13364, {{13362, 13363}}));
  EXPECT_TRUE(SlotRangesOverlap({{13362, 13363}}, {{13363, 13365}}));
  EXPECT_FALSE(SlotRangesOverlap({{13362, 13362}}, {{13363, 13363}}));
}

TEST_F(SearchRdbTest, RoundTripVectorPqFlatAndHnsw) {
  IndexSpec spec;
  spec.name = "pqidx";
  VectorFieldParams vp_flat;
  vp_flat.algorithm = VectorAlgorithm::kFlat;
  vp_flat.dim = 64;
  vp_flat.metric = DistanceMetric::kCosine;
  vp_flat.quantization = VectorQuantization::kPq;
  vp_flat.pq_m = 8;
  vp_flat.pq_nbits = 4;
  vp_flat.pq_train_size = 32;
  vp_flat.pq_rotate = true;

  VectorFieldParams vp_hnsw = vp_flat;
  vp_hnsw.algorithm = VectorAlgorithm::kHnsw;
  vp_hnsw.m = 12;
  vp_hnsw.ef_construction = 64;
  vp_hnsw.rerank = VectorRerankType::kFp16;
  vp_hnsw.bq_oversample = 4;

  spec.fields = {
      {"vf", FieldType::kVector, vp_flat},
      {"vh", FieldType::kVector, vp_hnsw},
  };

  std::vector<std::pair<std::string, std::unordered_map<std::string, std::string>>> docs;
  std::vector<float> target(64);
  for (size_t i = 0; i < 48; ++i) {
    std::vector<float> v(64);
    uint64_t s = 0x9e3779b97f4a7c15ULL * (i + 1);
    for (size_t d = 0; d < 64; ++d) {
      s ^= s >> 12;
      s ^= s << 25;
      s ^= s >> 27;
      uint64_t r = s * 0x2545F4914F6CDD1DULL;
      v[d] = (static_cast<float>(r >> 40) / 16777216.0f) * 2.0f - 1.0f;
    }
    if (i == 19) target = v;
    std::string blob(reinterpret_cast<const char*>(v.data()), v.size() * sizeof(float));
    docs.push_back({"doc:" + std::to_string(i), {{"vf", blob}, {"vh", blob}}});
  }

  ASSERT_TRUE(CreateTestIndex("pqidx", spec, docs));
  auto* before = GetIndexEntry("pqidx");
  ASSERT_NE(before, nullptr);
  const auto* vf_before = before->vector_indices.Get("vf");
  const auto* vh_before = before->vector_indices.Get("vh");
  ASSERT_NE(vf_before, nullptr);
  ASSERT_NE(vh_before, nullptr);
  ASSERT_EQ(vf_before->PqTrainingState(), gemini_search::PqState::kTrained);
  ASSERT_EQ(vh_before->PqTrainingState(), gemini_search::PqState::kTrained);

  auto flat_res_before = vf_before->KnnQuery(target.data(), 5);
  auto hnsw_res_before = vh_before->KnnQueryEf(target.data(), 5, 32, 4);
  ASSERT_EQ(flat_res_before[0].doc_id, "doc:19");
  ASSERT_EQ(hnsw_res_before[0].doc_id, "doc:19");
  std::string cb_before = vf_before->SerializePqCodebook();

  RoundTripAux();

  auto* after = GetIndexEntry("pqidx");
  ASSERT_NE(after, nullptr);
  const auto* vf_after = after->vector_indices.Get("vf");
  const auto* vh_after = after->vector_indices.Get("vh");
  ASSERT_NE(vf_after, nullptr);
  ASSERT_NE(vh_after, nullptr);
  EXPECT_EQ(vf_after->PqTrainingState(), gemini_search::PqState::kTrained);
  EXPECT_EQ(vh_after->PqTrainingState(), gemini_search::PqState::kTrained);
  EXPECT_EQ(vf_after->SerializePqCodebook(), cb_before);

  auto flat_res_after = vf_after->KnnQuery(target.data(), 5);
  auto hnsw_res_after = vh_after->KnnQueryEf(target.data(), 5, 32, 4);
  ASSERT_EQ(flat_res_after.size(), flat_res_before.size());
  ASSERT_EQ(hnsw_res_after.size(), hnsw_res_before.size());
  for (size_t i = 0; i < flat_res_before.size(); ++i) {
    EXPECT_EQ(flat_res_after[i].doc_id, flat_res_before[i].doc_id);
    EXPECT_FLOAT_EQ(flat_res_after[i].score, flat_res_before[i].score);
    EXPECT_EQ(hnsw_res_after[i].doc_id, hnsw_res_before[i].doc_id);
    EXPECT_FLOAT_EQ(hnsw_res_after[i].score, hnsw_res_before[i].score);
  }
}

namespace {

IndexSpec PqSnapshotSpec(VectorAlgorithm algorithm) {
  IndexSpec spec;
  spec.name = "pq";
  VectorFieldParams vp;
  vp.algorithm = algorithm;
  vp.dim = 1;
  vp.metric = DistanceMetric::kL2;
  vp.quantization = VectorQuantization::kPq;
  vp.pq_m = 1;
  vp.pq_nbits = 4;
  vp.pq_train_size = 16;
  vp.pq_rotate = false;
  spec.fields = {{"v", FieldType::kVector, vp}};
  return spec;
}

void AddPqTestDoc(IndexEntry& entry, const std::string& id, float v) {
  std::unordered_map<std::string, std::string> fields = {
      {"v", std::string(reinterpret_cast<const char*>(&v), sizeof(v))}};
  entry.doc_store.Add(id, fields);
  AddDocToIndicesInternal(entry, id, fields);
}

}  // namespace

TEST_F(SearchRdbTest, PqRdbTrainingRetainsOriginalSampleAndUsesCurrentDocuments) {
  for (auto algorithm : {VectorAlgorithm::kFlat, VectorAlgorithm::kHnsw}) {
    ClearAllGlobalState();
    ASSERT_TRUE(CreateTestIndex("pq", PqSnapshotSpec(algorithm), {}));
    auto* entry = GetIndexEntry("pq");
    {
      ScopedPqLoadingSuppress suppress;
      for (int i = 0; i < 16; ++i) AddPqTestDoc(*entry, "z:" + std::to_string(i), i);
    }
    auto* index = entry->vector_indices.GetMutable("v");
    auto frozen = index->BeginAsyncPqTrain();
    ASSERT_EQ(index->PqTrainingState(), gemini_search::PqState::kTraining);
    for (int i = 0; i < 16; ++i) AddPqTestDoc(*entry, "a:" + std::to_string(i), 100 + i);
    auto expected = gemini_search::PqCodebook::RunBackgroundTrain(frozen);
    ASSERT_TRUE(expected.ok);
    RoundTripAux();
    auto* restored = GetIndexEntry("pq")->vector_indices.GetMutable("v");
    ASSERT_NE(restored, nullptr);
    ASSERT_TRUE(restored->TrainPqSync());
    EXPECT_EQ(restored->SerializePqCodebook(), expected.serialized_codebook);
    EXPECT_EQ(restored->Size(), 32u);
    float q = 0;
    auto hits = restored->KnnQueryFiltered(&q, 2, {"z:0", "a:0"});
    ASSERT_EQ(hits.size(), 2u);
    EXPECT_EQ(hits[0].doc_id, "z:0");
    EXPECT_FLOAT_EQ(hits[0].score, 0);
    EXPECT_FLOAT_EQ(hits[1].score, 225);
  }
}

TEST_F(SearchRdbTest, ClusterPqSkipRestoresCodebookSeparatelyFromMembers) {
  for (auto algorithm : {VectorAlgorithm::kFlat, VectorAlgorithm::kHnsw}) {
    ClearAllGlobalState();
    SetClusterRdbMode(true);
    auto spec = PqSnapshotSpec(algorithm);
    spec.skip_initial_scan = true;
    spec.prefixes = {"z:"};
    ASSERT_TRUE(CreateTestIndex("pq", spec, {}));
    auto* entry = GetIndexEntry("pq");
    for (int i = 0; i < 16; ++i) AddPqTestDoc(*entry, "z:" + std::to_string(i), i);
    const auto codebook = entry->vector_indices.Get("v")->SerializePqCodebook();
    ASSERT_FALSE(codebook.empty());
    RoundTripAux();
    auto* loaded = GetIndexEntry("pq");
    EXPECT_EQ(loaded->pending_members.size(), 16u);
    auto* index = loaded->vector_indices.Get("v");
    ASSERT_NE(index, nullptr);
    EXPECT_EQ(index->Size(), 0u);
    EXPECT_EQ(index->SerializePqCodebook(), codebook);
    AddPqTestDoc(*loaded, "z:0", 50);
    float q = 0;
    auto hits = index->KnnQuery(&q, 1);
    ASSERT_EQ(hits.size(), 1u);
    EXPECT_FLOAT_EQ(hits[0].score, 225);
  }
}

TEST_F(SearchRdbTest, PqRejectsNonFiniteAfterDecodeWithoutDroppingOtherFields) {
  auto spec = PqSnapshotSpec(VectorAlgorithm::kHnsw);
  spec.fields[0].vector_params.data_type = VectorDataType::kFloat64;
  spec.fields.push_back({"tag", FieldType::kTag, {}});
  const auto blob = [](double x) { return std::string(reinterpret_cast<const char*>(&x), sizeof(x)); };
  ASSERT_TRUE(CreateTestIndex("pq", spec,
                              {{"d:valid", {{"v", blob(3)}, {"tag", "all"}}},
                               {"d:overflow", {{"v", blob(1e100)}, {"tag", "all"}}},
                               {"d:nan", {{"v", blob(std::numeric_limits<double>::quiet_NaN())}, {"tag", "all"}}}}));
  auto* entry = GetIndexEntry("pq");
  EXPECT_EQ(entry->stats->vector_errors.load(), 2u);
  ASSERT_EQ(entry->vector_indices.Get("v")->Size(), 1u);
  RoundTripAux();
  auto* restored = GetIndexEntry("pq");
  EXPECT_TRUE(restored->vector_indices.Get("v")->Contains("d:valid"));
  EXPECT_EQ(restored->tag_indices.Get("tag")->Lookup("all").size(), 3u);
}

TEST_F(SearchRdbTest, PqAofReplayRetainsFirstSampleBeforeTheCommitRecord) {
  ASSERT_TRUE(CreateTestIndex("pq", PqSnapshotSpec(VectorAlgorithm::kFlat), {}));
  auto* entry = GetIndexEntry("pq");
  SetPqLoadMode(PqLoadMode::kReplayAof);
  for (int i = 0; i < 16; ++i) AddPqTestDoc(*entry, "z:" + std::to_string(i), i);
  for (int i = 0; i < 16; ++i) AddPqTestDoc(*entry, "a:" + std::to_string(i), 100 + i);
  SetPqLoadMode(PqLoadMode::kIdle);
  auto* index = entry->vector_indices.GetMutable("v");
  ASSERT_EQ(index->PqTrainingState(), gemini_search::PqState::kWarmup);
  ASSERT_TRUE(index->TrainPqSync());
  float q = 0;
  auto hits = index->KnnQuery(&q, 1);
  ASSERT_EQ(hits.size(), 1u);
  EXPECT_EQ(hits[0].doc_id, "z:0");
  EXPECT_FLOAT_EQ(hits[0].score, 0);
}

TEST_F(SearchRdbTest, PqReplayChecksInstanceAndSupersedesPendingWorkWithCurrentSlots) {
  for (auto algorithm : {VectorAlgorithm::kFlat, VectorAlgorithm::kHnsw}) {
    ClearAllGlobalState();
    auto spec = PqSnapshotSpec(algorithm);
    spec.instance_id = 42;
    ASSERT_TRUE(CreateTestIndex("pq", spec, {}));
    auto* entry = GetIndexEntry("pq");
    {
      ScopedPqLoadingSuppress suppress;
      for (int i = 0; i < 16; ++i) AddPqTestDoc(*entry, "z:" + std::to_string(i), i);
    }
    auto* index = entry->vector_indices.GetMutable("v");
    const auto expected = gemini_search::PqCodebook::RunBackgroundTrain(index->BeginAsyncPqTrain());
    ASSERT_TRUE(expected.ok);
    const auto& book = expected.serialized_codebook;
    AddPqTestDoc(*entry, "a", 100);
    GetAliases()["old"] = "pq";
    EXPECT_TRUE(ReplayPqBook("old", 42, "v", book));
    EXPECT_TRUE(ReplayPqBook("pq", 41, "v", book));
    EXPECT_FALSE(ReplayPqBook("pq", 42, "unknown", book));
    EXPECT_FALSE(ReplayPqBook("pq", 42, "v", book.substr(1)));
    ASSERT_EQ(index->PqTrainingState(), gemini_search::PqState::kTraining);
    ASSERT_TRUE(ReplayPqBook("pq", 42, "v", book));
    EXPECT_TRUE(ReplayPqBook("pq", 42, "v", book));
    EXPECT_FALSE(index->CommitAsyncPqTrain(expected));
    EXPECT_TRUE(index->PqFrozenSamples().empty());
    float q = 0;
    auto hits = index->KnnQueryFiltered(&q, 2, {"a", "z:0"});
    ASSERT_EQ(hits.size(), 2u);
    EXPECT_FLOAT_EQ(hits[0].score, 0);
    EXPECT_FLOAT_EQ(hits[1].score, 225);
  }
}
