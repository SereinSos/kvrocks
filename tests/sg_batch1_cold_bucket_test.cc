/**
 * @file sg_batch1_cold_bucket_test.cc
 * @brief Batch 1 SG-TopK unit tests: cold bucket fp16 dedup, 3+ elephant truncation, and DeriveColdFp16 properties.
 *
 * Covers UT-1.1, UT-1.2, UT-1.3, UT-1.4 from material/plan/sg-topk-test-spec.md.
 */
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <string>
#include <type_traits>
#include <unordered_set>
#include <vector>

#include "tests/sg_test_common.h"

namespace {

using namespace topk_sim;
using namespace topk_sim::sg_test;

// UT-1.1: PlaceInColdBucket low-value branch (val <= 65,535) same-bucket fp16 dedup.
void TestUT1_1_PlaceInColdBucketLowValueDedup() {
  const SGParams p = SGParams::FromExactBudget(/*k=*/2, /*budget_bytes=*/16 * 32, /*decay=*/0.9,
                                               /*seed=*/42ULL);
  SGTestHarness h("sg_ut1_1", p, /*rng_seed=*/101);
  h.Exec(TopKCommand{CommandType::kReserve, {}, {}});

  const auto b0_items = ColdBucketInspector::FindItemsInSameBucket(
      p.hash_seed, p.num_buckets, /*target_bucket=*/0, /*count=*/1, /*require_distinct_fp16=*/true);
  const auto b1_items = ColdBucketInspector::FindItemsInSameBucket(
      p.hash_seed, p.num_buckets, /*target_bucket=*/1, /*count=*/2, /*require_distinct_fp16=*/true);

  const std::string &evict_item = b0_items[0];
  const std::string &hot_other = b1_items[0];
  const std::string &challenger = b1_items[1];

  const uint64_t fp64_e = sg_detail::SipHash24(evict_item.data(), evict_item.size(), p.hash_seed);
  const uint16_t fp_e = sg_detail::DeriveColdFp16(fp64_e);

  // Pre-seed bucket 0: slot 0 empty, slot 5 already holds (fp_e, 10).
  sg_detail::ColdBucket32B preset{};
  preset.fp[0] = 0;
  preset.cnt[0] = 0;
  preset.fp[5] = fp_e;
  preset.cnt[5] = 10;
  ColdBucketInspector::WriteBucketRaw(&h.kv(), p, /*b_idx=*/0, preset);

  // Step 1: Fill hot zone so evict_item is at min_slot (cnt=100) and hot_other is hotter (cnt=150).
  h.Exec(TopKCommand{CommandType::kIncrBy, {evict_item, hot_other}, {100, 150}});

  // Step 2: Insert challenger (cnt=200) -> promotes challenger and demotes evict_item(100) to bucket 0.
  CommandReply rep;
  h.Exec(TopKCommand{CommandType::kIncrBy, {challenger}, {200}}, &rep);
  SG_CHECK_EQ(rep.expelled.size(), 1U, "UT-1.1: expected 1 expelled entry");
  SG_CHECK(rep.expelled[0].has_value() && *rep.expelled[0] == evict_item,
           "UT-1.1: expected evict_item to be expelled");

  // Verify bucket 0 has no duplicate fp16 and holds exactly one fp_e with cnt=100.
  const sg_detail::ColdBucket32B after = ColdBucketInspector::DecodeBucket(h.kv(), p, /*b_idx=*/0);
  ColdBucketInspector::AssertNoDuplicateFp16(after);

  size_t match_slots = 0;
  uint32_t observed_cnt = 0;
  for (size_t i = 0; i < sg_detail::ColdBucket32B::kNumSlots; ++i) {
    if (after.fp[i] == fp_e) {
      ++match_slots;
      observed_cnt = after.cnt[i];
    }
  }
  SG_CHECK_EQ(match_slots, 1U, "UT-1.1: fp_e must appear in exactly 1 slot");
  SG_CHECK_EQ(observed_cnt, 100U, "UT-1.1: demoted fp_e must store count 100");

  CommandReply cnt_rep;
  h.Exec(TopKCommand{CommandType::kCount, {evict_item}, {}}, &cnt_rep);
  SG_CHECK_EQ(cnt_rep.count_results.size(), 1U, "UT-1.1: COUNT reply size mismatch");
  SG_CHECK_EQ(cnt_rep.count_results[0], 100U, "UT-1.1: TOPK.COUNT must return 100 rather than stale 10");

  std::cout << "[PASS] UT-1.1 PlaceInColdBucket low-value dedup\n";
}

// UT-1.2: PlaceInColdBucket high-value branch (val > 65,535) cross-region fp16 dedup.
void TestUT1_2_PlaceInColdBucketHighValueCrossRegionDedup() {
  const SGParams p = SGParams::FromExactBudget(/*k=*/2, /*budget_bytes=*/16 * 32, /*decay=*/0.9,
                                               /*seed=*/42ULL);
  SGTestHarness h("sg_ut1_2", p, /*rng_seed=*/102);
  h.Exec(TopKCommand{CommandType::kReserve, {}, {}});

  const auto b0_items = ColdBucketInspector::FindItemsInSameBucket(
      p.hash_seed, p.num_buckets, /*target_bucket=*/0, /*count=*/1, /*require_distinct_fp16=*/true);
  const auto b1_items = ColdBucketInspector::FindItemsInSameBucket(
      p.hash_seed, p.num_buckets, /*target_bucket=*/1, /*count=*/2, /*require_distinct_fp16=*/true);

  const std::string &evict_item = b0_items[0];
  const std::string &hot_other = b1_items[0];
  const std::string &challenger = b1_items[1];

  const uint64_t fp64_e = sg_detail::SipHash24(evict_item.data(), evict_item.size(), p.hash_seed);
  const uint16_t fp_e = sg_detail::DeriveColdFp16(fp64_e);

  // Pre-seed bucket 0: slot 0 holds (fp_e, 500), slots 5 and 6 are empty.
  sg_detail::ColdBucket32B preset{};
  preset.fp[0] = fp_e;
  preset.cnt[0] = 500;
  preset.fp[5] = 0;
  preset.cnt[5] = 0;
  preset.fp[6] = 0;
  preset.cnt[6] = 0;
  ColdBucketInspector::WriteBucketRaw(&h.kv(), p, /*b_idx=*/0, preset);

  // Step 1: Fill hot zone with evict_item=80,000 (min_slot) and hot_other=120,000.
  h.Exec(TopKCommand{CommandType::kIncrBy, {evict_item, hot_other}, {80000, 120000}});

  // Step 2: Insert challenger=100,000 -> expels evict_item(80,000) into bucket 0.
  CommandReply rep;
  h.Exec(TopKCommand{CommandType::kIncrBy, {challenger}, {100000}}, &rep);
  SG_CHECK_EQ(rep.expelled.size(), 1U, "UT-1.2: expected 1 expelled entry");
  SG_CHECK(rep.expelled[0].has_value() && *rep.expelled[0] == evict_item,
           "UT-1.2: expected evict_item to be expelled");

  // Verify bucket 0 has no duplicate fp16, fp_e migrated to slot 5 or 6 with 80,000, and slot 0 is cleared.
  const sg_detail::ColdBucket32B after = ColdBucketInspector::DecodeBucket(h.kv(), p, /*b_idx=*/0);
  ColdBucketInspector::AssertNoDuplicateFp16(after);
  SG_CHECK_EQ(after.fp[0], 0U, "UT-1.2: old low slot 0 fp must be cleared after high-slot migration");
  SG_CHECK_EQ(after.cnt[0], 0U, "UT-1.2: old low slot 0 cnt must be cleared after high-slot migration");

  const bool in_hi_slot = (after.fp[5] == fp_e && after.cnt[5] == 80000U) ||
                          (after.fp[6] == fp_e && after.cnt[6] == 80000U);
  SG_CHECK(in_hi_slot, "UT-1.2: fp_e must reside in slot 5 or 6 with count 80,000");

  CommandReply cnt_rep;
  h.Exec(TopKCommand{CommandType::kCount, {evict_item}, {}}, &cnt_rep);
  SG_CHECK_EQ(cnt_rep.count_results.size(), 1U, "UT-1.2: COUNT reply size mismatch");
  SG_CHECK_EQ(cnt_rep.count_results[0], 80000U,
              "UT-1.2: TOPK.COUNT must return 80,000 rather than stale 500");

  std::cout << "[PASS] UT-1.2 PlaceInColdBucket high-value cross-region dedup\n";
}

// UT-1.3: 3+ elephants (> 65,535) in the same cold bucket truncation and subsequent 32-bit replacement.
void TestUT1_3_ThreeElephantsSameBucketTruncation() {
  const SGParams p = SGParams::FromExactBudget(/*k=*/2, /*budget_bytes=*/16 * 32, /*decay=*/0.9,
                                               /*seed=*/42ULL);
  SGTestHarness h("sg_ut1_3", p, /*rng_seed=*/103);
  h.Exec(TopKCommand{CommandType::kReserve, {}, {}});

  // Pre-fill hot zone with 2 ultra-hot items so cold items never promote.
  h.Exec(TopKCommand{CommandType::kIncrBy, {"king_1", "king_2"}, {500000, 400000}});

  const auto elephants = ColdBucketInspector::FindItemsInSameBucket(
      p.hash_seed, p.num_buckets, /*target_bucket=*/0, /*count=*/3, /*require_distinct_fp16=*/true);
  const std::string &e1 = elephants[0];
  const std::string &e2 = elephants[1];
  const std::string &e3 = elephants[2];

  const uint16_t fp1 = sg_detail::DeriveColdFp16(sg_detail::SipHash24(e1.data(), e1.size(), p.hash_seed));
  const uint16_t fp2 = sg_detail::DeriveColdFp16(sg_detail::SipHash24(e2.data(), e2.size(), p.hash_seed));
  const uint16_t fp3 = sg_detail::DeriveColdFp16(sg_detail::SipHash24(e3.data(), e3.size(), p.hash_seed));

  // Step 1: Place e1 (100,000) and e2 (90,000) into the two 32-bit slots (slots 5 and 6).
  h.Exec(TopKCommand{CommandType::kIncrBy, {e1}, {100000}});
  h.Exec(TopKCommand{CommandType::kIncrBy, {e2}, {90000}});

  // Step 2: Increment e3 to 50,000 (low slot), then +30,000 -> total 80,000 > 65,535 but <= min(100k, 90k).
  h.Exec(TopKCommand{CommandType::kIncrBy, {e3}, {50000}});
  h.Exec(TopKCommand{CommandType::kIncrBy, {e3}, {30000}});

  ColdBucketInspector::AssertAllBucketsValid(h.kv(), p);
  const sg_detail::ColdBucket32B b = ColdBucketInspector::DecodeBucket(h.kv(), p, /*b_idx=*/0);

  const bool hi_ok = ((b.fp[5] == fp1 && b.cnt[5] == 100000U && b.fp[6] == fp2 && b.cnt[6] == 90000U) ||
                      (b.fp[5] == fp2 && b.cnt[5] == 90000U && b.fp[6] == fp1 && b.cnt[6] == 100000U));
  SG_CHECK(hi_ok, "UT-1.3: slots 5 and 6 must hold e1(100,000) and e2(90,000)");

  int e3_lo_slot = -1;
  for (size_t i = 0; i < 5; ++i) {
    if (b.fp[i] == fp3) {
      e3_lo_slot = static_cast<int>(i);
      break;
    }
  }
  SG_CHECK(e3_lo_slot >= 0, "UT-1.3: e3 must remain in a low slot (0..4) after failed 32-bit upgrade");
  SG_CHECK_EQ(b.cnt[e3_lo_slot], 65535U, "UT-1.3: e3 count must be clamped to 65,535 in low slot");

  const double rel_err = std::fabs(static_cast<double>(b.cnt[e3_lo_slot]) - 80000.0) / 80000.0;
  SG_CHECK_NEAR(rel_err, 0.1808125, 1e-4, "UT-1.3: expected ~18.08% relative truncation error");

  // Step 4: Add +50,000 to e3 -> 65,535 + 50,000 = 115,535 > 90,000 -> replaces e2 in 32-bit slot.
  h.Exec(TopKCommand{CommandType::kIncrBy, {e3}, {50000}});
  ColdBucketInspector::AssertAllBucketsValid(h.kv(), p);
  const sg_detail::ColdBucket32B b_after = ColdBucketInspector::DecodeBucket(h.kv(), p, /*b_idx=*/0);
  ColdBucketInspector::AssertNoDuplicateFp16(b_after);

  const bool e3_promoted_hi = (b_after.fp[5] == fp3 && b_after.cnt[5] == 115535U) ||
                              (b_after.fp[6] == fp3 && b_after.cnt[6] == 115535U);
  SG_CHECK(e3_promoted_hi, "UT-1.3: e3 must replace smaller 32-bit slot with count 115,535");

  std::cout << "[PASS] UT-1.3 Three elephants truncation (rel_err=" << rel_err << ")\n";
}

// UT-1.4: DeriveColdFp16 range [1, 65535], boundary values, and low/high bit independence.
void TestUT1_4_DeriveColdFp16RangeAndIndependence() {
  // Compile-time upper bound check (avoids tautological uint16_t <= 65535U -Wtype-limits warning).
  static_assert(std::is_same_v<decltype(sg_detail::DeriveColdFp16(0ULL)), uint16_t>,
                "DeriveColdFp16 must return uint16_t");
  static_assert(std::numeric_limits<uint16_t>::max() == 65535U,
                "uint16_t upper bound must be 65535");

  const uint64_t boundary_h64[] = {
      0ULL,
      0xFFFFFFFFULL,
      0xFFFFFFFFFFFFFFFFULL,
      1ULL << 32,
      (65535ULL << 32),
      (65534ULL << 32),
  };
  for (uint64_t h : boundary_h64) {
    const uint16_t fp = sg_detail::DeriveColdFp16(h);
    SG_CHECK(fp != 0U, "UT-1.4: boundary DeriveColdFp16 must be non-zero (in [1, 65535])");
  }

  const uint64_t seed = 0x243F6A8885A308D3ULL;
  constexpr size_t kSamples = 100000;
  std::vector<uint64_t> hashes;
  hashes.reserve(kSamples);

  for (size_t i = 0; i < kSamples; ++i) {
    const std::string s = "fp_sample_" + std::to_string(i);
    const uint64_t h64 = sg_detail::SipHash24(s.data(), s.size(), seed);
    const uint16_t fp16 = sg_detail::DeriveColdFp16(h64);
    SG_CHECK(fp16 != 0U, "UT-1.4: sampled DeriveColdFp16 must be non-zero (in [1, 65535])");
    hashes.push_back(h64);
  }

  auto check_independence = [&](uint32_t num_buckets) {
    std::vector<std::unordered_set<uint16_t>> per_bucket_fps(num_buckets);
    for (uint64_t h64 : hashes) {
      const uint32_t b_idx = static_cast<uint32_t>(h64 % num_buckets);
      per_bucket_fps[b_idx].insert(sg_detail::DeriveColdFp16(h64));
    }
    size_t total_distinct = 0;
    for (const auto &set : per_bucket_fps) {
      total_distinct += set.size();
    }
    const double distinct_ratio = static_cast<double>(total_distinct) / static_cast<double>(kSamples);
    SG_CHECK(distinct_ratio > 0.98,
             "UT-1.4: low distinct fp16 ratio indicates degenerate correlation with bucket index");
    return distinct_ratio;
  };

  const double ratio_pow2 = check_independence(1024U);
  const double ratio_non_pow2 = check_independence(3500U);

  std::cout << "[PASS] UT-1.4 DeriveColdFp16 range & independence (1024=" << ratio_pow2
            << ", 3500=" << ratio_non_pow2 << ")\n";
}

}  // namespace

int main(int argc, char **argv) {
  return RunSelectedCases(
      argc, argv,
      {
          {"UT-1.1", TestUT1_1_PlaceInColdBucketLowValueDedup},
          {"UT-1.2", TestUT1_2_PlaceInColdBucketHighValueCrossRegionDedup},
          {"UT-1.3", TestUT1_3_ThreeElephantsSameBucketTruncation},
          {"UT-1.4", TestUT1_4_DeriveColdFp16RangeAndIndependence},
      },
      "sg_batch1_cold_bucket_test");
}
