// Clang libFuzzer target for gemini-crdt STATE, DELTA (CRDT.MERGE), and CONTEXT decoders.
// Build: cmake -B build-fuzz -DCMAKE_CXX_COMPILER=clang++ -DENABLE_FUZZER=ON -DENABLE_ASAN=ON -DENABLE_UBSAN=ON
//        cmake --build build-fuzz --target crdt_codec_fuzzer

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "crdt_codec.h"
#include "crdt_hlc.h"
#include "crdt_object.h"

namespace {

using namespace gemini_crdt;

struct CrdtFixtures {
  std::unique_ptr<CrdtObject> objects[5];
  uint64_t epoch = 7;

  CrdtFixtures() {
    HybridClock clock;
    uint64_t wid_seq = 100;
    auto make_env = [&](std::string_view site, uint64_t now_ms) {
      LocalEnv env;
      env.site = site;
      env.epoch = epoch;
      env.now_ms = now_ms;
      env.clock = &clock;
      env.random_wid = [&]() { return ++wid_seq; };
      return env;
    };

    const CrdtType types[5] = {CrdtType::kCounter, CrdtType::kSet, CrdtType::kLww, CrdtType::kMvReg, CrdtType::kMap};
    for (int i = 0; i < 5; ++i) {
      auto obj = std::make_unique<CrdtObject>(types[i]);
      obj->binding = 0x123456789abcdef0ULL + static_cast<uint64_t>(i);
      LocalEnv env = make_env("dc1", 100000 + static_cast<uint64_t>(i) * 10);
      Delta dl;
      LocalResult lr;
      switch (types[i]) {
        case CrdtType::kCounter:
          (void)obj->CounterIncr(env, 42, 0, &dl, &lr);
          (void)obj->CounterIncr(env, 0, 5, &dl, &lr);
          break;
        case CrdtType::kSet:
          (void)obj->SetAdd(env, {"alpha", "beta"}, &dl, &lr);
          (void)obj->SetRem(env, {"beta"}, &dl, &lr);
          break;
        case CrdtType::kLww:
          (void)obj->RegSet(env, "v1", &dl, &lr);
          break;
        case CrdtType::kMvReg:
          (void)obj->RegSet(env, "mv1", &dl, &lr);
          break;
        case CrdtType::kMap:
          (void)obj->MapSet(env, {{"k1", "v1"}, {"k2", "v2"}}, &dl, &lr);
          (void)obj->MapIncr(env, "cnt", 10, 0, &dl, &lr);
          (void)obj->MapDel(env, {"k2"}, &dl, &lr);
          break;
        default:
          break;
      }
      objects[i] = std::move(obj);
    }
  }

  const CrdtObject* ForType(CrdtType t) const {
    switch (t) {
      case CrdtType::kCounter:
        return objects[0].get();
      case CrdtType::kSet:
        return objects[1].get();
      case CrdtType::kLww:
        return objects[2].get();
      case CrdtType::kMvReg:
        return objects[3].get();
      case CrdtType::kMap:
        return objects[4].get();
      default:
        return objects[0].get();
    }
  }
};

const CrdtFixtures& GetFixtures() {
  static const CrdtFixtures kFixtures;
  return kFixtures;
}

bool IsLoadable(const CrdtObject& o) {
  std::string enc;
  EncodeState(o, &enc);
  CrdtObject back;
  return DecodeState(enc, &back) == CrdtErr::kOk;
}

void ExerciseState(std::string_view input) {
  CrdtObject obj;
  if (DecodeState(input, &obj) != CrdtErr::kOk) return;

  std::string reencoded;
  EncodeState(obj, &reencoded);
  if (reencoded != input) std::abort();

  std::string why;
  if (!obj.CheckInvariants(&why)) std::abort();

  uint8_t digest[16];
  StateDigest(obj, digest);
  std::string conv = ConvergenceDigestHex(obj);
  if (conv.size() != 32) std::abort();

  CrdtObject cloned;
  obj.CloneInto(&cloned);
  if (!cloned.CheckInvariants(&why)) std::abort();

  Delta out;
  if (obj.ExtractDelta(nullptr, "fz", &out) == CrdtErr::kOk) {
    std::string enc;
    EncodeDelta(out, &enc);
    Delta back;
    if (DecodeDelta(enc, &back) != CrdtErr::kOk) std::abort();
  }
}

void ExerciseDelta(std::string_view input) {
  Delta d;
  if (DecodeDelta(input, &d) != CrdtErr::kOk) return;

  std::string reencoded;
  EncodeDelta(d, &reencoded);
  if (reencoded != input) std::abort();

  const CrdtFixtures& fx = GetFixtures();
  const CrdtObject* proto = fx.ForType(d.st.type);

  // 1) Merge into an empty object and 2) MergeExternal into an active local object.
  for (int pass = 0; pass < 2; ++pass) {
    CrdtObject target;
    if (pass == 1 && proto != nullptr) {
      proto->CloneInto(&target);
      target.own = proto->own;
    }
    std::string before;
    EncodeState(target, &before);

    MergeStats ms;
    CrdtErr err = (pass == 0) ? target.Merge(d, &ms) : target.MergeExternal(d, fx.epoch, &ms);
    if (err != CrdtErr::kOk) {
      std::string after;
      EncodeState(target, &after);
      if (after != before) std::abort();
      continue;
    }

    std::string why;
    if (!target.CheckInvariants(&why)) std::abort();
    if (!IsLoadable(target)) std::abort();

    Delta extracted;
    if (target.ExtractDelta(nullptr, "fz", &extracted) != CrdtErr::kOk) std::abort();
    std::string enc;
    EncodeDelta(extracted, &enc);
    Delta back;
    if (DecodeDelta(enc, &back) != CrdtErr::kOk) std::abort();
  }
}

void ExerciseContext(std::string_view input) {
  ContextMsg msg;
  if (DecodeContext(input, &msg) != CrdtErr::kOk) return;

  std::string reencoded;
  EncodeContext(msg.tables, msg.ctx, &reencoded, msg.write_gen, msg.folded_gen);
  if (reencoded != input) std::abort();

  const CrdtFixtures& fx = GetFixtures();
  CrdtObject target;
  fx.objects[4]->CloneInto(&target);

  Delta out;
  if (target.ExtractDelta(&msg, "fz", &out) != CrdtErr::kOk) std::abort();
  std::string enc;
  EncodeDelta(out, &enc);
  Delta back;
  if (DecodeDelta(enc, &back) != CrdtErr::kOk) std::abort();

  CausalContext eff;
  bool changed = false;
  target.ApplyFloor(target.ToLocal(msg), &eff, &changed);
  std::string why;
  if (!target.CheckInvariants(&why)) std::abort();
  if (!IsLoadable(target)) std::abort();
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  std::string_view input(reinterpret_cast<const char*>(data), size);
  // GMCD header self-identifies EncKind (0=State, 1=Delta, 2=Context), so
  // testing all three directly keeps corpus files raw wire payloads.
  ExerciseState(input);
  ExerciseDelta(input);
  ExerciseContext(input);
  return 0;
}
