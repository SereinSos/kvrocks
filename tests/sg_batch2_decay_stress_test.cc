/**
 * @file sg_batch2_decay_stress_test.cc
 * @brief Batch 2 SG-TopK unit tests: decay loop DoS bound, IEEE-754 underflow threshold,
 *        delayed heavy hitter deadlock, and low-skew (alpha=0.6) oscillation.
 *
 * Covers UT-2.1, UT-2.2, UT-2.3, UT-2.4 from material/plan/sg-topk-test-spec.md.
 */
#include <bit>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <string>
#include <unordered_set>
#include <vector>

#include "tests/sg_test_common.h"

namespace {

using namespace topk_sim;
using namespace topk_sim::sg_test;

// UT-2.1: Large INCRBY on full cold bucket with underflowed decay probability (DoS latency bound).
void TestUT2_1_ColdBucketLargeIncrByDecayBound() {
  const SGParams p = SGParams::FromExactBudget(/*k=*/2, /*budget_bytes=*/16 * 32, /*decay=*/0.9,
                                               /*seed=*/42ULL);
  SGTestHarness h("sg_ut2_1", p, /*rng_seed=*/201);
  h.Exec(TopKCommand{CommandType::kReserve, {}, {}});

  // Pre-fill hot zone with 2 ultra-hot items (10^9).
  h.Exec(TopKCommand{CommandType::kIncrBy, {"hot_king_1", "hot_king_2"}, {1000000000U, 1000000000U}});

  // Fill all 7 slots of bucket 0 with distinct fp16 and count = 8,000 (pow(0.9, 8000) == 0.0).
  sg_detail::ColdBucket32B full_bucket{};
  std::unordered_set<uint16_t> used_fps;
  for (size_t i = 0; i < sg_detail::ColdBucket32B::kNumSlots; ++i) {
    full_bucket.fp[i] = static_cast<uint16_t>(101U + i);
    full_bucket.cnt[i] = 8000U;
    used_fps.insert(full_bucket.fp[i]);
  }
  ColdBucketInspector::WriteBucketRaw(&h.kv(), p, /*b_idx=*/0, full_bucket);

  const auto attackers = ColdBucketInspector::FindItemsInSameBucket(
      p.hash_seed, p.num_buckets, /*target_bucket=*/0, /*count=*/1,
      /*require_distinct_fp16=*/true, &used_fps);
  const std::string &attacker = attackers[0];
  const uint16_t attacker_fp16 =
      sg_detail::DeriveColdFp16(sg_detail::SipHash24(attacker.data(), attacker.size(), p.hash_seed));

  SG_CHECK_EQ(h.decay_table().Prob(8000U), 0.0, "UT-2.1: DecayProb(8000) for decay=0.9 must be 0.0");

  KVStats delta{};
  double elapsed_ms = 0.0;
  {
    ScopedTimerUs timer;
    h.MeasureCommand(TopKCommand{CommandType::kIncrBy, {attacker}, {10000000U}}, nullptr, &delta);
    elapsed_ms = timer.ElapsedMs();
  }

  std::cout << "  [INFO] UT-2.1 INCRBY inc=1e7 on full underflow bucket elapsed_ms=" << elapsed_ms
            << " put_count=" << delta.put_count << "\n";

  // 1. Latency bound: < 1 ms (exposes per-unit decay loop CPU spin; passes once jump-sampling or prob==0 exit is added).
  SG_CHECK(elapsed_ms < 1.0,
           "UT-2.1: single INCRBY inc=1e7 exceeded 1 ms (per-unit decay loop DoS risk)");
  // 2. Zero dirty write when DecayProb(8000) == 0.0.
  SG_CHECK_EQ(delta.put_count, 0U, "UT-2.1: no dirty write allowed when DecayProb(8000) == 0.0");

  // 3. Normal decay replacement path: lower slot 0 count to 1 and run INCRBY attacker 100.
  full_bucket.cnt[0] = 1U;
  ColdBucketInspector::WriteBucketRaw(&h.kv(), p, /*b_idx=*/0, full_bucket);
  h.Exec(TopKCommand{CommandType::kIncrBy, {attacker}, {100U}});

  ColdBucketInspector::AssertAllBucketsValid(h.kv(), p);
  const sg_detail::ColdBucket32B after = ColdBucketInspector::DecodeBucket(h.kv(), p, /*b_idx=*/0);
  SG_CHECK_EQ(after.fp[0], attacker_fp16, "UT-2.1: attacker must replace min slot (slot 0) on normal decay");
  SG_CHECK(after.cnt[0] > 0U && after.cnt[0] <= 100U,
           "UT-2.1: replaced slot must carry remaining increment in (0, 100]");

  std::cout << "[PASS] UT-2.1 Cold bucket large INCRBY decay bound\n";
}

// UT-2.2: IEEE-754 decay probability underflow threshold measurement across multiple decay values.
void TestUT2_2_DecayProbUnderflowThresholds() {
  const double decays[] = {0.9, 0.925, 0.95, 0.99};
  for (double decay : decays) {
    SGDecayTable table(decay);

    // Binary search for smallest c_zero such that table.Prob(c_zero) == 0.0.
    uint32_t lo = 1U;
    uint32_t hi = 200000U;
    SG_CHECK_EQ(table.Prob(hi), 0.0, "UT-2.2: upper bound must underflow to 0.0");
    while (lo < hi) {
      const uint32_t mid = lo + (hi - lo) / 2U;
      if (table.Prob(mid) == 0.0) {
        hi = mid;
      } else {
        lo = mid + 1U;
      }
    }
    const uint32_t c_zero = lo;
    SG_CHECK(c_zero > 1U, "UT-2.2: c_zero must be > 1");
    SG_CHECK(table.Prob(c_zero - 1U) > 0.0, "UT-2.2: Prob(c_zero - 1) must be > 0.0");
    SG_CHECK_EQ(table.Prob(c_zero), 0.0, "UT-2.2: Prob(c_zero) must be 0.0");

    if (decay == 0.9) {
      // IEEE-754 binary64 gradual underflow: 0.9^c crosses 2^-1075 at c ~= 7072.2245 -> c_zero == 7073.
      SG_CHECK_EQ(c_zero, 7073U, "UT-2.2: decay=0.9 IEEE-754 underflow threshold must be 7073");
      SG_CHECK(table.Prob(7072U) > 0.0, "UT-2.2: decay=0.9 Prob(7072) must be > 0.0");
      SG_CHECK_EQ(table.Prob(7073U), 0.0, "UT-2.2: decay=0.9 Prob(7073) must be 0.0");
    }

    // Verify table/fallback continuity at table size boundary (8191 vs 8192) with genuine 4-ULP check.
    const double p8191 = table.Prob(8191U);
    const double p8192 = table.Prob(8192U);
    const double ref8191 = std::pow(decay, 8191.0);
    const double ref8192 = std::pow(decay, 8192.0);
    auto check_prob_match = [](double actual, double ref, const char *msg) {
      if (ref == 0.0) {
        SG_CHECK_EQ(actual, 0.0, msg);
      } else {
        SG_CHECK(std::isfinite(actual) && actual > 0.0, msg);
        const uint64_t bits_a = std::bit_cast<uint64_t>(actual);
        const uint64_t bits_r = std::bit_cast<uint64_t>(ref);
        const uint64_t ulp_diff = (bits_a >= bits_r) ? (bits_a - bits_r) : (bits_r - bits_a);
        SG_CHECK(ulp_diff <= 4ULL, msg);
      }
    };
    check_prob_match(p8191, ref8191, "UT-2.2: Prob(8191) must match std::pow within 4 ULP");
    check_prob_match(p8192, ref8192, "UT-2.2: Prob(8192) must match std::pow within 4 ULP");
    if (decay == 0.99) {
      SG_CHECK(ref8191 > 0.0 && ref8192 > 0.0,
               "UT-2.2: decay=0.99 must exercise non-zero regime across 8191/8192 boundary");
    }
    SG_CHECK(p8192 <= p8191, "UT-2.2: Prob must be monotonically non-increasing across 8191->8192");

    std::cout << "  [INFO] UT-2.2 decay=" << decay << " -> c_zero=" << c_zero
              << " (Prob(8191)=" << p8191 << ", Prob(8192)=" << p8192 << ")\n";
  }

  std::cout << "[PASS] UT-2.2 IEEE-754 decay underflow thresholds\n";
}

// UT-2.3: Full-bucket underflow deadlock & Delayed Heavy Hitter recovery behavior.
void TestUT2_3_ColdBucketUnderflowDeadlockDelayedHeavyHitter() {
  const SGParams p = SGParams::FromExactBudget(/*k=*/4, /*budget_bytes=*/16 * 32, /*decay=*/0.9,
                                               /*seed=*/42ULL);
  SGTestHarness h("sg_ut2_3", p, /*rng_seed=*/203);
  h.Exec(TopKCommand{CommandType::kReserve, {}, {}});

  // Pre-fill 4 hot slots with count = 20,000.
  h.Exec(TopKCommand{CommandType::kIncrBy,
                     {"hot_0", "hot_1", "hot_2", "hot_3"},
                     {20000U, 20000U, 20000U, 20000U}});

  // Fill all 7 slots of bucket 0 with count = 8,000 (underflowed decay probability).
  sg_detail::ColdBucket32B locked_bucket{};
  std::unordered_set<uint16_t> used_fps;
  for (size_t i = 0; i < sg_detail::ColdBucket32B::kNumSlots; ++i) {
    locked_bucket.fp[i] = static_cast<uint16_t>(201U + i);
    locked_bucket.cnt[i] = 8000U;
    used_fps.insert(locked_bucket.fp[i]);
  }
  ColdBucketInspector::WriteBucketRaw(&h.kv(), p, /*b_idx=*/0, locked_bucket);

  const auto items = ColdBucketInspector::FindItemsInSameBucket(
      p.hash_seed, p.num_buckets, /*target_bucket=*/0, /*count=*/1,
      /*require_distinct_fp16=*/true, &used_fps);
  const std::string &delayed_elephant = items[0];

  const uint64_t puts_before = h.kv().stats().put_count;
  const TopKCommand add_cmd{CommandType::kAdd, {delayed_elephant}, {}};
  for (uint32_t i = 0; i < 50000U; ++i) {
    h.Exec(add_cmd);
  }
  const uint64_t total_puts = h.kv().stats().put_count - puts_before;

  CommandReply q_rep;
  CommandReply c_rep;
  h.Exec(TopKCommand{CommandType::kQuery, {delayed_elephant}, {}}, &q_rep);
  h.Exec(TopKCommand{CommandType::kCount, {delayed_elephant}, {}}, &c_rep);
  SG_CHECK_EQ(q_rep.query_results.size(), 1U, "UT-2.3: QUERY reply size mismatch");
  SG_CHECK_EQ(c_rep.count_results.size(), 1U, "UT-2.3: COUNT reply size mismatch");

  std::cout << "  [INFO] UT-2.3 delayed_elephant after 50,000 ADDs: query=" << q_rep.query_results[0]
            << " count=" << c_rep.count_results[0] << " total_puts=" << total_puts << "\n";

#ifdef SG_TOPK_HAS_MIN_PROB_FLOOR
  SG_CHECK(q_rep.query_results[0], "UT-2.3: with min_prob floor, delayed_elephant must enter Top-K");
  SG_CHECK(c_rep.count_results[0] > 20000U,
           "UT-2.3: with min_prob floor, delayed_elephant count must exceed 20,000");
#else
  // Quantifies single-key deadlock condition when no min_prob floor is configured.
  SG_CHECK(!q_rep.query_results[0], "UT-2.3: without min_prob floor, bucket must deadlock (QUERY=false)");
  SG_CHECK_EQ(c_rep.count_results[0], 0U, "UT-2.3: without min_prob floor, COUNT must remain 0");
  SG_CHECK_EQ(total_puts, 0U, "UT-2.3: without min_prob floor, zero puts occur across 50,000 ADDs");
#endif

  std::cout << "[PASS] UT-2.3 Cold bucket underflow deadlock & delayed heavy hitter\n";
}

// UT-2.4: Low-skew (alpha = 0.6) hot/cold boundary oscillation and write amplification.
void TestUT2_4_LowSkewBoundaryOscillation() {
  WorkloadConfig cfg;
  cfg.total_commands = 50000;
  cfg.universe_size = 5000;
  cfg.zipf_alpha = 0.6;
  cfg.add_ratio = 1.0;
  cfg.incrby_ratio = 0.0;
  cfg.query_ratio = 0.0;
  cfg.count_ratio = 0.0;
  cfg.list_ratio = 0.0;
  cfg.workload_seed = 20261122ULL;

  const SGParams p = SGParams::FromExactBudget(/*k=*/50, /*budget_bytes=*/4096, /*decay=*/0.9,
                                               /*seed=*/42ULL);
  SGTestHarness h("sg_ut2_4", p, /*rng_seed=*/204);
  ZipfCommandStream stream(cfg);
  ExactTopKOracle oracle;

  uint64_t expel_count = 0;
  std::vector<std::pair<std::string, uint32_t>> final_list;
  TopKCommand cmd;
  while (stream.Next(&cmd)) {
    oracle.Observe(cmd);
    CommandReply rep;
    h.Exec(cmd, &rep);
    for (const auto &ex : rep.expelled) {
      if (ex.has_value()) {
        ++expel_count;
      }
    }
    if (cmd.type == CommandType::kList) {
      final_list = std::move(rep.list_results);
    }
  }

  ColdBucketInspector::AssertAllBucketsValid(h.kv(), p);

  const AccuracyMetrics acc = oracle.Evaluate(p.k, final_list);
  const KVStats &st = h.kv().stats();
  const double expel_rate = static_cast<double>(expel_count) / static_cast<double>(cfg.total_commands);
  const double avg_write_bytes =
      static_cast<double>(st.write_bytes) / static_cast<double>(cfg.total_commands);

  std::cout << "  [INFO] UT-2.4 alpha=0.6: recall=" << acc.recall
            << " precision=" << acc.precision
            << " are=" << acc.are
            << " expels=" << expel_count
            << " expel_rate=" << expel_rate
            << " put_count=" << st.put_count
            << " avg_write_bytes=" << avg_write_bytes << "\n";

  // Proposed pre-execution regression bounds for fixed input (alpha=0.6, N=50k, U=5k, k=50, 4 KiB 'B');
  // tighten to measured bounds once execution is authorized.
  SG_CHECK_EQ(final_list.size(), static_cast<size_t>(p.k), "UT-2.4: final LIST must contain k items");
  SG_CHECK(acc.recall >= 0.40 && acc.recall <= 1.0,
           "UT-2.4: recall outside proposed regression bound [0.40, 1.0]");
  SG_CHECK(std::isfinite(acc.are) && acc.are >= 0.0 && acc.are <= 0.50,
           "UT-2.4: ARE outside proposed regression bound [0.0, 0.50]");
  SG_CHECK(expel_count > 0U, "UT-2.4: expected non-zero hot/cold boundary churn under alpha=0.6");
  SG_CHECK(expel_rate > 0.0 && expel_rate <= 0.25,
           "UT-2.4: expel_rate outside proposed regression bound (0.0, 0.25]");
  SG_CHECK(st.put_count > 0U, "UT-2.4: expected non-zero put_count");
  SG_CHECK(avg_write_bytes > 0.0 && avg_write_bytes <= 2048.0,
           "UT-2.4: avg_write_bytes outside proposed regression bound (0.0, 2048.0]");

  std::cout << "[PASS] UT-2.4 Low-skew (alpha=0.6) boundary oscillation\n";
}

}  // namespace

int main(int argc, char **argv) {
  return RunSelectedCases(
      argc, argv,
      {
          {"UT-2.1", TestUT2_1_ColdBucketLargeIncrByDecayBound},
          {"UT-2.2", TestUT2_2_DecayProbUnderflowThresholds},
          {"UT-2.3", TestUT2_3_ColdBucketUnderflowDeadlockDelayedHeavyHitter},
          {"UT-2.4", TestUT2_4_LowSkewBoundaryOscillation},
      },
      "sg_batch2_decay_stress_test");
}
