/**
 * @file sg_test_common.h
 * @brief Shared test utilities for SG-TopK unit tests (Batch 1 - Batch 4).
 *
 * Modules:
 * 1. Assertion and diagnostic macros (SG_CHECK, SG_CHECK_EQ, SG_CHECK_NEAR)
 * 2. Single-instance test harness (SGTestHarness)
 * 3. White-box 32 B cold bucket inspector & collision generator (ColdBucketInspector)
 * 4. Scoped microsecond timer (ScopedTimerUs) & independent RNG factory (CreateIndependentRngs)
 * 5. Total logical budget helper (ComputeSGTotalLogicalBytes) & read-heavy trace builder (BuildReadHeavyTrace)
 */
#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "common/execute_topk.h"
#include "common/kv_adapter.h"
#include "common/rocksdb_stub.h"
#include "common/trace_runner.h"
#include "sg/sg_metadata.h"
#include "sg/sg_topk.h"

namespace topk_sim::sg_test {

// ============================================================================
// 1.1 Assertion & Diagnostic Macros
// ============================================================================

#define SG_CHECK(cond, msg)                                                                   \
  do {                                                                                        \
    if (!(cond)) {                                                                            \
      std::cerr << "[FAIL] " << __func__ << ":" << __LINE__ << " -> " << (msg) << "\n";       \
      std::exit(1);                                                                           \
    }                                                                                         \
  } while (0)

#define SG_CHECK_EQ(actual, expected, msg)                                                    \
  do {                                                                                        \
    const auto sg_actual_val_ = (actual);                                                     \
    const auto sg_expected_val_ = (expected);                                                 \
    if (!(sg_actual_val_ == sg_expected_val_)) {                                              \
      std::cerr << "[FAIL] " << __func__ << ":" << __LINE__ << " -> " << (msg)                \
                << " | actual=" << sg_actual_val_ << " expected=" << sg_expected_val_ << "\n";\
      std::exit(1);                                                                           \
    }                                                                                         \
  } while (0)

#define SG_CHECK_NEAR(actual, expected, eps, msg)                                             \
  do {                                                                                        \
    const double sg_actual_d_ = static_cast<double>(actual);                                  \
    const double sg_expected_d_ = static_cast<double>(expected);                              \
    const double sg_eps_d_ = static_cast<double>(eps);                                        \
    const double sg_diff_d_ = std::fabs(sg_actual_d_ - sg_expected_d_);                       \
    if (!std::isfinite(sg_actual_d_) || !std::isfinite(sg_expected_d_) ||                     \
        sg_diff_d_ > sg_eps_d_) {                                                             \
      std::cerr << "[FAIL] " << __func__ << ":" << __LINE__ << " -> " << (msg)                \
                << " | actual=" << sg_actual_d_ << " expected=" << sg_expected_d_             \
                << " diff=" << sg_diff_d_ << " eps=" << sg_eps_d_ << "\n";                    \
      std::exit(1);                                                                           \
    }                                                                                         \
  } while (0)

inline bool IsInvalidArgStatus(const rocksdb::Status &s) {
#ifdef TOPK_SIM_USE_ROCKSDB
  return s.IsInvalidArgument();
#else
  return !s.ok() && s.ToString().rfind("InvalidArgument", 0) == 0;
#endif
}

inline KVStats DiffKVStats(const KVStats &after, const KVStats &before) {
  KVStats d;
  d.get_count = after.get_count - before.get_count;
  d.multiget_calls = after.multiget_calls - before.multiget_calls;
  d.multiget_keys = after.multiget_keys - before.multiget_keys;
  d.put_count = after.put_count - before.put_count;
  d.delete_count = after.delete_count - before.delete_count;
  d.write_bytes = after.write_bytes - before.write_bytes;
  return d;
}

// ============================================================================
// 1.2 Single-Instance Test Harness (SGTestHarness)
// ============================================================================

class SGTestHarness {
 public:
  SGTestHarness(std::string key, SGParams params, uint64_t rng_seed)
      : key_(std::move(key)),
        kv_(key_, /*version=*/1),
        params_(params),
        decay_table_(params.decay),
        rng_(rng_seed) {}

  SGTestHarness(std::string key, SGParams params, Rng rng)
      : key_(std::move(key)),
        kv_(key_, /*version=*/1),
        params_(params),
        decay_table_(params.decay),
        rng_(std::move(rng)) {}

  void Exec(const TopKCommand &cmd, CommandReply *reply = nullptr) {
    SGTopK<KvrocksKV> sg(&kv_, params_, &rng_, &decay_table_);
    rocksdb::Status s = sg.ExecuteCommand(cmd, reply);
    SG_CHECK(s.ok(), std::string("SGTopK::ExecuteCommand failed: ") + s.ToString());
  }

  void MeasureCommand(const TopKCommand &cmd, CommandReply *reply, KVStats *delta_out) {
    const KVStats before = kv_.stats();
    Exec(cmd, reply);
    if (delta_out != nullptr) {
      *delta_out = DiffKVStats(kv_.stats(), before);
    }
  }

  size_t CountSubkeysByPrefix(char prefix) const {
    size_t count = 0;
    for (const auto &[sk, val] : kv_.snapshot()) {
      (void)val;
      if (!sk.empty() && sk[0] == prefix) {
        ++count;
      }
    }
    return count;
  }

  uint64_t TotalBytesByPrefix(char prefix) const {
    uint64_t total = 0;
    for (const auto &[sk, val] : kv_.snapshot()) {
      if (!sk.empty() && sk[0] == prefix) {
        total += val.size();
      }
    }
    return total;
  }

  SGTestHarness CloneReadOnlyReplica(const SGParams &replica_params,
                                     uint64_t replica_rng_seed = 0) const {
    SGTestHarness replica(key_ + "_replica", replica_params, replica_rng_seed);
    auto batch = replica.kv_.NewBatch();
    for (const auto &[sk, val] : kv_.snapshot()) {
      rocksdb::Status ps = replica.kv_.Put(batch, sk, val);
      SG_CHECK(ps.ok(), "CloneReadOnlyReplica Put failed");
    }
    rocksdb::Status ws = replica.kv_.Write(batch);
    SG_CHECK(ws.ok(), "CloneReadOnlyReplica Write failed");
    replica.kv_.ResetStats();
    replica.kv_.ClearOpLog();
    return replica;
  }

  KvrocksKV &kv() { return kv_; }
  const KvrocksKV &kv() const { return kv_; }
  const SGParams &params() const { return params_; }
  const SGDecayTable &decay_table() const { return decay_table_; }
  Rng &rng() { return rng_; }
  const std::string &key() const { return key_; }

 private:
  std::string key_;
  KvrocksKV kv_;
  SGParams params_;
  SGDecayTable decay_table_;
  Rng rng_;
};

// ============================================================================
// 1.3 Cold Bucket Inspector & Collision Generator (ColdBucketInspector)
// ============================================================================

class ColdBucketInspector {
 public:
  static uint32_t BucketsPerBPage(const SGParams &p) {
    return std::max<uint32_t>(1U, p.page_size / SGParams::kColdBucketBytes);
  }

  static sg_detail::ColdBucket32B DecodeBucket(const KvrocksKV &kv,
                                               const SGParams &p,
                                               uint32_t b_idx) {
    SG_CHECK(b_idx < p.num_buckets, "DecodeBucket: b_idx out of range");
    const uint32_t bpp = BucketsPerBPage(p);
    const uint32_t bp = b_idx / bpp;
    const uint32_t boff = (b_idx % bpp) * SGParams::kColdBucketBytes;
    const std::string sk = sg_detail::MakeSubKey32('B', bp);

    sg_detail::ColdBucket32B bucket{};
    const auto &snap = kv.snapshot();
    auto it = snap.find(sk);
    if (it == snap.end()) {
      return bucket;
    }
    SG_CHECK(it->second.size() >= boff + SGParams::kColdBucketBytes,
             "DecodeBucket: 'B' page truncated");
    bucket.Decode(reinterpret_cast<const uint8_t *>(it->second.data()) + boff);
    return bucket;
  }

  static void WriteBucketRaw(KvrocksKV *kv,
                             const SGParams &p,
                             uint32_t b_idx,
                             const sg_detail::ColdBucket32B &bucket) {
    SG_CHECK(kv != nullptr, "WriteBucketRaw: null kv");
    SG_CHECK(b_idx < p.num_buckets, "WriteBucketRaw: b_idx out of range");
    const uint32_t bpp = BucketsPerBPage(p);
    const uint32_t bp = b_idx / bpp;
    const uint32_t base = bp * bpp;
    const uint32_t nb = std::min<uint32_t>(bpp, p.num_buckets - base);
    const size_t expected_bytes = static_cast<size_t>(nb) * SGParams::kColdBucketBytes;
    const uint32_t boff = (b_idx % bpp) * SGParams::kColdBucketBytes;
    const std::string sk = sg_detail::MakeSubKey32('B', bp);

    std::string raw;
    const auto &snap = kv->snapshot();
    auto it = snap.find(sk);
    if (it != snap.end()) {
      SG_CHECK_EQ(it->second.size(), expected_bytes, "WriteBucketRaw: existing 'B' page size mismatch");
      raw = it->second;
    } else {
      raw.assign(expected_bytes, '\0');
    }

    bucket.Encode(reinterpret_cast<uint8_t *>(raw.data()) + boff);
    auto batch = kv->NewBatch();
    SG_CHECK(kv->Put(batch, sk, raw).ok(), "WriteBucketRaw: Put failed");
    SG_CHECK(kv->Write(batch).ok(), "WriteBucketRaw: Write failed");
  }

  static void AssertNoDuplicateFp16(const sg_detail::ColdBucket32B &b) {
    std::unordered_set<uint16_t> seen;
    for (size_t i = 0; i < sg_detail::ColdBucket32B::kNumSlots; ++i) {
      if (b.fp[i] != 0) {
        SG_CHECK(seen.insert(b.fp[i]).second,
                 "duplicate non-zero fp16 detected in ColdBucket32B");
      }
    }
  }

  static void AssertAllBucketsValid(const KvrocksKV &kv, const SGParams &p) {
    (void)p;
    for (const auto &[sk, val] : kv.snapshot()) {
      if (sk.empty() || sk[0] != 'B') continue;
      SG_CHECK_EQ(val.size() % SGParams::kColdBucketBytes, 0U,
                  "AssertAllBucketsValid: 'B' page size must be a multiple of 32 B");
      const size_t nb = val.size() / SGParams::kColdBucketBytes;
      for (size_t bi = 0; bi < nb; ++bi) {
        sg_detail::ColdBucket32B b;
        b.Decode(reinterpret_cast<const uint8_t *>(val.data()) +
                 bi * SGParams::kColdBucketBytes);
        AssertNoDuplicateFp16(b);
        for (size_t i = 0; i < sg_detail::ColdBucket32B::kNumSlots; ++i) {
          if (b.fp[i] == 0) {
            SG_CHECK_EQ(b.cnt[i], 0U, "empty cold slot must have zero count");
          }
          if (i < 5) {
            SG_CHECK(b.cnt[i] <= 65535U, "low cold slot (0..4) count must not exceed 65535");
          }
        }
      }
    }
  }

  static std::vector<std::string> FindItemsInSameBucket(
      uint64_t seed,
      uint32_t num_buckets,
      uint32_t target_bucket,
      size_t count,
      bool require_distinct_fp16,
      const std::unordered_set<uint16_t> *exclude_fp16 = nullptr) {
    SG_CHECK(num_buckets > 0 && target_bucket < num_buckets,
             "FindItemsInSameBucket: invalid bucket parameters");
    std::vector<std::string> result;
    result.reserve(count);
    std::unordered_set<uint16_t> used_fp16;
    if (exclude_fp16 != nullptr) {
      used_fp16 = *exclude_fp16;
    }

    for (uint64_t idx = 0; result.size() < count; ++idx) {
      std::string cand = "item_" + std::to_string(idx);
      const uint64_t fp64 = sg_detail::SipHash24(cand.data(), cand.size(), seed);
      if (static_cast<uint32_t>(fp64 % num_buckets) != target_bucket) {
        continue;
      }
      const uint16_t fp16 = sg_detail::DeriveColdFp16(fp64);
      if (exclude_fp16 != nullptr && exclude_fp16->count(fp16) > 0) {
        continue;
      }
      if (require_distinct_fp16 && !used_fp16.insert(fp16).second) {
        continue;
      }
      result.push_back(std::move(cand));
    }
    return result;
  }
};

// ============================================================================
// 1.4 Timer & Concurrent Independent RNG Factory
// ============================================================================

class ScopedTimerUs {
 public:
  ScopedTimerUs() : start_(std::chrono::steady_clock::now()) {}

  double ElapsedUs() const {
    const auto now = std::chrono::steady_clock::now();
    return std::chrono::duration<double, std::micro>(now - start_).count();
  }

  double ElapsedMs() const { return ElapsedUs() / 1000.0; }

 private:
  std::chrono::steady_clock::time_point start_;
};

inline std::vector<Rng> CreateIndependentRngs(uint64_t base_seed, size_t n) {
  std::vector<Rng> rngs;
  rngs.reserve(n);
  for (size_t i = 0; i < n; ++i) {
    // Distinct deterministic per-instance seeds (golden-ratio stride) so each instance has independent state.
    const uint64_t seed_i = base_seed + static_cast<uint64_t>(i) * 0x9e3779b97f4a7c15ULL;
    rngs.emplace_back(seed_i);
  }
  return rngs;
}

// ============================================================================
// 1.5 Total Budget Accounting & Read-Heavy Trace Builder
// ============================================================================

inline uint64_t ComputeSGTotalLogicalBytes(const SGParams &p) {
  const uint64_t meta_bytes = SGMetadata::kEncodedSize;
  const uint64_t dir_bytes = 12ULL + 8ULL * static_cast<uint64_t>(p.k);
  const uint64_t h_bytes = 4ULL * static_cast<uint64_t>(p.k);
  const uint64_t b_bytes =
      static_cast<uint64_t>(SGParams::kColdBucketBytes) * static_cast<uint64_t>(p.num_buckets);
  return meta_bytes + dir_bytes + h_bytes + b_bytes;
}

inline Trace BuildReadHeavyTrace(uint64_t seed, size_t num_cmds, uint32_t universe) {
  SG_CHECK(universe > 0U, "BuildReadHeavyTrace: universe must be > 0");
  // Fixed ratio per spec: 10% ADD, 40% QUERY, 10% COUNT, 40% LIST.
  std::vector<CommandType> types;
  types.reserve(num_cmds);
  for (size_t i = 0; i < num_cmds; ++i) {
    const size_t slot = i % 10U;
    if (slot == 0U) {
      types.push_back(CommandType::kAdd);
    } else if (slot <= 4U) {
      types.push_back(CommandType::kQuery);
    } else if (slot == 5U) {
      types.push_back(CommandType::kCount);
    } else {
      types.push_back(CommandType::kList);
    }
  }

  Rng rng(seed);
  // Deterministic Fisher-Yates shuffle preserves exact command counts while interleaving operations.
  for (size_t i = types.size(); i > 1U; --i) {
    const size_t j = static_cast<size_t>(rng.NextU64() % i);
    std::swap(types[i - 1U], types[j]);
  }

  Trace trace;
  trace.commands.reserve(num_cmds);
  for (CommandType t : types) {
    TopKCommand cmd;
    cmd.type = t;
    if (t != CommandType::kList) {
      const uint32_t item_id = static_cast<uint32_t>(rng.NextU64() % universe);
      cmd.items.push_back("rh_item_" + std::to_string(item_id));
    }
    trace.commands.push_back(std::move(cmd));
  }
  return trace;
}

inline int RunSelectedCases(int argc,
                            char **argv,
                            const std::vector<std::pair<const char *, void (*)()>> &cases,
                            const char *suite_name) {
  if (argc <= 1) {
    for (const auto &[name, fn] : cases) {
      (void)name;
      fn();
    }
    std::cout << suite_name << ": ALL PASSED\n";
    return 0;
  }

  for (int i = 1; i < argc; ++i) {
    const std::string_view req(argv[i]);
    bool matched = false;
    for (const auto &[name, fn] : cases) {
      if (req == name) {
        fn();
        matched = true;
        break;
      }
    }
    if (!matched) {
      std::cerr << "[FAIL] " << suite_name << ": unknown test case '" << req << "'\n";
      return 1;
    }
  }
  return 0;
}

}  // namespace topk_sim::sg_test
