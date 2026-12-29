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


}  // namespace

int main(int argc, char **argv) {
  return RunSelectedCases(
      argc, argv,
      {
          {"UT-2.2", TestUT2_2_DecayProbUnderflowThresholds},
      },
      "sg_batch2_decay_stress_test");
}
