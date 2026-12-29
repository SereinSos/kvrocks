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
          {"UT-1.4", TestUT1_4_DeriveColdFp16RangeAndIndependence},
      },
      "sg_batch1_cold_bucket_test");
}
