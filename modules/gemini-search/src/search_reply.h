#pragma once

#include "search_internal.h"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gemini_search {

// Worker and shard rows own the projected values until the blocked client's reply is complete.
struct FetchedSearchRow {
  std::string doc_id;
  double score = 0;
  std::string sort_key;
  bool has_payload = false;
  std::string payload;
  std::vector<std::pair<std::string, std::string>> fields;
};

template <class Options>
bool EmitSearchSortKey(const Options& opts, bool knn) {
  return !knn && !opts.withscores && opts.withsortkeys && opts.has_sortby;
}

// Borrow command options or the coordinator's plan for the duration of the reply.
// A synchronous caller streams fields under the index lock. Other callers already own them.
template <class Options>
class SearchReply {
 public:
  SearchReply(ValkeyModuleCtx* ctx, const Options& opts, bool knn, long long total, long returned)
      : ctx_(ctx),
        opts_(opts),
        resp3_(IsResp3Client(ctx)),
        scores_(!knn && opts.withscores),
        sortkeys_(EmitSearchSortKey(opts, knn)),
        width_(1 + scores_ + sortkeys_ + opts.withpayloads + !opts.nocontent) {
    if (resp3_) {
      ValkeyModule_ReplyWithMap(ctx_, 3);
      ValkeyModule_ReplyWithSimpleString(ctx_, "total_results");
      ValkeyModule_ReplyWithLongLong(ctx_, total);
      ValkeyModule_ReplyWithSimpleString(ctx_, "results");
      ValkeyModule_ReplyWithArray(ctx_, returned);
    } else {
      ValkeyModule_ReplyWithArray(ctx_, 1 + returned * width_);
      ValkeyModule_ReplyWithLongLong(ctx_, total);
    }
  }

  bool IsResp3() const { return resp3_; }

  void BeginRow(const std::string& id, double score, const std::string& sort_key, bool has_payload,
                std::string_view payload) const {
    if (resp3_) {
      ValkeyModule_ReplyWithMap(ctx_, width_);
      ValkeyModule_ReplyWithSimpleString(ctx_, "id");
    }
    ValkeyModule_ReplyWithStringBuffer(ctx_, id.data(), id.size());
    if (scores_) ReplyScore(score);
    if (sortkeys_) {
      if (resp3_) ValkeyModule_ReplyWithSimpleString(ctx_, "sortkey");
      ValkeyModule_ReplyWithStringBuffer(ctx_, sort_key.data(), sort_key.size());
    }
    if (opts_.withpayloads) {
      if (resp3_) ValkeyModule_ReplyWithSimpleString(ctx_, "payload");
      if (has_payload)
        ValkeyModule_ReplyWithStringBuffer(ctx_, payload.data(), payload.size());
      else
        ValkeyModule_ReplyWithNull(ctx_);
    }
    if (resp3_ && !opts_.nocontent) ValkeyModule_ReplyWithSimpleString(ctx_, "extra_attributes");
  }

  int Finish() const {
    if (resp3_) {
      ValkeyModule_ReplyWithSimpleString(ctx_, "warning");
      ValkeyModule_ReplyWithArray(ctx_, 0);
    }
    return VALKEYMODULE_OK;
  }

 private:
  void ReplyScore(double score) const {
    if (resp3_) {
      ValkeyModule_ReplyWithSimpleString(ctx_, "score");
      ValkeyModule_ReplyWithDouble(ctx_, score);
      return;
    }
    const auto value = std::to_string(score);
    if (opts_.explainscore) ValkeyModule_ReplyWithArray(ctx_, 2);
    ValkeyModule_ReplyWithStringBuffer(ctx_, value.data(), value.size());
    if (opts_.explainscore) {
      const std::string explanation = opts_.scorer_name + "(score=" + value + ")";
      ValkeyModule_ReplyWithArray(ctx_, 1);
      ValkeyModule_ReplyWithStringBuffer(ctx_, explanation.data(), explanation.size());
    }
  }

  ValkeyModuleCtx* ctx_;
  const Options& opts_;
  bool resp3_;
  bool scores_;
  bool sortkeys_;
  long width_;
};

template <class Options, class Row>
int ReplyFetchedSearch(ValkeyModuleCtx* ctx, const Options& opts, bool knn, long long total,
                       const std::vector<Row>& rows) {
  SearchReply reply(ctx, opts, knn, total, static_cast<long>(rows.size()));
  for (const FetchedSearchRow& row : rows) {
    reply.BeginRow(row.doc_id, row.score, row.sort_key, row.has_payload, row.payload);
    if (opts.nocontent) continue;
    const auto size = static_cast<long>(row.fields.size());
    if (reply.IsResp3())
      ValkeyModule_ReplyWithMap(ctx, size);
    else
      ValkeyModule_ReplyWithArray(ctx, size * 2);
    for (const auto& [key, value] : row.fields) {
      ValkeyModule_ReplyWithStringBuffer(ctx, key.data(), key.size());
      ValkeyModule_ReplyWithStringBuffer(ctx, value.data(), value.size());
    }
  }
  return reply.Finish();
}

// LIMIT 0 0 has no rows to encode, even when score or payload flags are set.
inline int ReplySearchCount(ValkeyModuleCtx* ctx, long long total) {
  if (IsResp3Client(ctx)) {
    ValkeyModule_ReplyWithMap(ctx, 3);
    ValkeyModule_ReplyWithSimpleString(ctx, "total_results");
    ValkeyModule_ReplyWithLongLong(ctx, total);
    ValkeyModule_ReplyWithSimpleString(ctx, "results");
    ValkeyModule_ReplyWithArray(ctx, 0);
    ValkeyModule_ReplyWithSimpleString(ctx, "warning");
    ValkeyModule_ReplyWithArray(ctx, 0);
  } else {
    ValkeyModule_ReplyWithArray(ctx, 1);
    ValkeyModule_ReplyWithLongLong(ctx, total);
  }
  return VALKEYMODULE_OK;
}

}  // namespace gemini_search
