#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "ts_label_index.h"

using namespace gemini_ts;

TEST(TsLabelIndexTest, ParseAndQueryAllSixOperators) {
  DbLabelIndex idx;
  idx.Upsert("ts:1", {{"env", "prod"}, {"region", "us"}, {"tier", "web"}});
  idx.Upsert("ts:2", {{"env", "prod"}, {"region", "eu"}});
  idx.Upsert("ts:3", {{"env", "stage"}, {"region", "us"}});
  idx.Upsert("ts:4", {{"env", "dev"}, {"region", "ap"}, {"tier", "db"}});

  auto query = [&](const std::vector<std::string>& exprs) {
    std::vector<LabelFilter> fs;
    for (const auto& e : exprs) {
      LabelFilter f;
      EXPECT_TRUE(ParseFilterExpr(e, &f)) << "Failed parsing: " << e;
      fs.push_back(std::move(f));
    }
    std::vector<std::string> res;
    EXPECT_TRUE(idx.Query(fs, &res));
    return res;
  };

  EXPECT_EQ(query({"env=prod"}), (std::vector<std::string>{"ts:1", "ts:2"}));
  EXPECT_EQ(query({"env=prod", "region!=eu"}), (std::vector<std::string>{"ts:1"}));
  EXPECT_EQ(query({"env=prod", "tier!="}), (std::vector<std::string>{"ts:1"}));
  EXPECT_EQ(query({"env=prod", "tier="}), (std::vector<std::string>{"ts:2"}));
  EXPECT_EQ(query({"env=(prod,stage)", "region=us"}), (std::vector<std::string>{"ts:1", "ts:3"}));
  EXPECT_EQ(query({"region=(us,eu,ap)", "env!=(dev,stage)"}), (std::vector<std::string>{"ts:1", "ts:2"}));

  // Negative-only query must return false
  LabelFilter neg;
  ASSERT_TRUE(ParseFilterExpr("env!=prod", &neg));
  std::vector<std::string> out;
  EXPECT_FALSE(idx.Query({neg}, &out));

  // Update, Rename, Remove lifecycle
  idx.Upsert("ts:2", {{"env", "stage"}, {"region", "eu"}});
  EXPECT_EQ(query({"env=prod"}), (std::vector<std::string>{"ts:1"}));
  idx.Rename("ts:1", "ts:1_renamed");
  EXPECT_EQ(query({"env=prod"}), (std::vector<std::string>{"ts:1_renamed"}));
  idx.Remove("ts:1_renamed");
  EXPECT_EQ(query({"env=prod"}), (std::vector<std::string>{}));
}
