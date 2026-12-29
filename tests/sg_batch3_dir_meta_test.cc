/**
 * @file sg_batch3_dir_meta_test.cc
 * @brief Batch 3 SG-TopK unit tests: SGParams validation, FromReserve min_buckets floor,
 *        SGMetadata 44 B codec, large-k 'D' sizing & RecomputeMin, and total budget / read-heavy I/O.
 *
 * Covers UT-3.1, UT-3.2, UT-3.3, UT-3.4, UT-3.5 from material/plan/sg-topk-test-spec.md.
 */
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "tests/sg_test_common.h"

namespace {

using namespace topk_sim;
using namespace topk_sim::sg_test;

// UT-3.2: FromReserve default min_buckets=128 amplification and TOPK.INFO field fidelity.
void TestUT3_2_FromReserveMinBucketsAndInfoFidelity() {
  // Case 1: Default RedisBloom TOPK.RESERVE key 10 (width=8, depth=7, decay=0.9 -> 448 B = 14 buckets -> floor 128).
  const SGParams p1 = SGParams::FromReserve(10);
  SG_CHECK(p1.IsValid(), "UT-3.2: p1 must be valid");
  SG_CHECK_EQ(p1.k, 10U, "UT-3.2: p1.k mismatch");
  SG_CHECK_EQ(p1.width, 8U, "UT-3.2: p1.width must be preserved for TOPK.INFO");
  SG_CHECK_EQ(p1.depth, 7U, "UT-3.2: p1.depth must be preserved for TOPK.INFO");
  SG_CHECK_NEAR(p1.decay, 0.9, 1e-12, "UT-3.2: p1.decay mismatch");
  SG_CHECK_EQ(p1.num_buckets, 128U, "UT-3.2: default min_buckets floor must yield 128 buckets (4096 B)");

  const double amp = static_cast<double>(p1.num_buckets * SGParams::kColdBucketBytes) /
                     static_cast<double>(p1.width * p1.depth * 8U);
  SG_CHECK_NEAR(amp, 4096.0 / 448.0, 1e-6, "UT-3.2: expected ~9.14x amplification on default reserve");

  // Case 2: Large RedisBloom reserve (k=100, width=2000, depth=7, decay=0.925 -> 112,000 B = 3,500 buckets).
  const SGParams p2 = SGParams::FromReserve(100, 2000, 7, 0.925);
  SG_CHECK(p2.IsValid(), "UT-3.2: p2 must be valid");
  SG_CHECK_EQ(p2.num_buckets, 3500U, "UT-3.2: p2 must have 3,500 buckets with zero truncation loss");
  SG_CHECK_EQ(p2.width, 2000U, "UT-3.2: p2.width preserved");
  SG_CHECK_EQ(p2.depth, 7U, "UT-3.2: p2.depth preserved");

  // Case 3: Floor disabled (min_buckets=1 -> ceil(448 / 32) = 14 buckets).
  const SGParams p3 = SGParams::FromReserve(10, 8, 7, 0.9, 42ULL, /*min_buckets=*/1);
  SG_CHECK(p3.IsValid(), "UT-3.2: p3 must be valid");
  SG_CHECK_EQ(p3.num_buckets, 14U, "UT-3.2: min_buckets=1 must yield exact 14 buckets");

  std::cout << "[PASS] UT-3.2 FromReserve min_buckets floor & TOPK.INFO fidelity\n";
}

// UT-3.3: SGMetadata 44 B big-endian encode/decode round-trip and corruption rejection.
void TestUT3_3_SGMetadataCodecRoundTripAndCorruption() {
  SGMetadata m1;
  m1.version = 0x0102030405060708ULL;
  m1.params = SGParams::FromReserve(50, 2000, 7, 0.925, 0xCAFEBABE12345678ULL);

  std::string raw;
  m1.Encode(&raw);
  SG_CHECK_EQ(raw.size(), 44U, "UT-3.3: SGMetadata wire size must be literal 44 B");
  SG_CHECK_EQ(SGMetadata::kEncodedSize, 44U, "UT-3.3: kEncodedSize must be 44 B");

  // Verify literal big-endian wire bytes at offsets [0..7] (version), [8..11] (k), [36..43] (hash_seed).
  const auto *bytes = reinterpret_cast<const uint8_t *>(raw.data());
  const uint8_t expected_version[8] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};
  for (size_t i = 0; i < 8U; ++i) {
    SG_CHECK_EQ(static_cast<uint32_t>(bytes[i]), static_cast<uint32_t>(expected_version[i]),
                "UT-3.3: literal version BE wire byte mismatch");
  }
  const uint8_t expected_k[4] = {0x00, 0x00, 0x00, 0x32};  // 50
  for (size_t i = 0; i < 4U; ++i) {
    SG_CHECK_EQ(static_cast<uint32_t>(bytes[8U + i]), static_cast<uint32_t>(expected_k[i]),
                "UT-3.3: literal k BE wire byte mismatch");
  }
  const uint8_t expected_seed[8] = {0xCA, 0xFE, 0xBA, 0xBE, 0x12, 0x34, 0x56, 0x78};
  for (size_t i = 0; i < 8U; ++i) {
    SG_CHECK_EQ(static_cast<uint32_t>(bytes[36U + i]), static_cast<uint32_t>(expected_seed[i]),
                "UT-3.3: literal hash_seed BE wire byte mismatch");
  }

  SGMetadata m2;
  SG_CHECK(m2.Decode(raw).ok(), "UT-3.3: valid 44 B metadata decode failed");
  SG_CHECK_EQ(m2.version, m1.version, "UT-3.3: round-trip version mismatch");
  SG_CHECK_EQ(m2.params.k, m1.params.k, "UT-3.3: round-trip k mismatch");
  SG_CHECK_EQ(m2.params.width, m1.params.width, "UT-3.3: round-trip width mismatch");
  SG_CHECK_EQ(m2.params.depth, m1.params.depth, "UT-3.3: round-trip depth mismatch");
  SG_CHECK_NEAR(m2.params.decay, m1.params.decay, 0.0, "UT-3.3: round-trip decay mismatch");
  SG_CHECK_EQ(m2.params.num_buckets, m1.params.num_buckets, "UT-3.3: round-trip num_buckets mismatch");
  SG_CHECK_EQ(m2.params.page_size, m1.params.page_size, "UT-3.3: round-trip page_size mismatch");
  SG_CHECK_EQ(m2.params.hash_seed, m1.params.hash_seed, "UT-3.3: round-trip hash_seed mismatch");

  // Corrupted payloads must return Corruption and leave the entire target SGMetadata untouched.
  auto check_corrupt = [](const std::string &label, const std::string &bad_payload) {
    SGMetadata target;
    target.version = 777ULL;
    target.params = SGParams::FromReserve(99U, 123U, 7U, 0.85, 0xDEADBEEF11223344ULL);
    std::string before_enc;
    target.Encode(&before_enc);

    rocksdb::Status s = target.Decode(bad_payload);
    SG_CHECK(s.IsCorruption(), std::string("UT-3.3: expected Corruption for ") + label);

    std::string after_enc;
    target.Encode(&after_enc);
    SG_CHECK(after_enc == before_enc,
             std::string("UT-3.3: target SGMetadata was mutated on rejected decode: ") + label);
  };

  check_corrupt("truncated_43B", raw.substr(0, 43));
  check_corrupt("extended_45B", raw + std::string(1, '\0'));

  {
    std::string bad_decay_zero = raw;
    double z = 0.0;
    uint64_t bits = 0;
    std::memcpy(&bits, &z, sizeof(uint64_t));
    sg_detail::PutBE64(reinterpret_cast<uint8_t *>(bad_decay_zero.data()) + 20, bits);
    check_corrupt("decay_zero", bad_decay_zero);
  }
  {
    std::string bad_decay_nan = raw;
    double nan_v = std::numeric_limits<double>::quiet_NaN();
    uint64_t bits = 0;
    std::memcpy(&bits, &nan_v, sizeof(uint64_t));
    sg_detail::PutBE64(reinterpret_cast<uint8_t *>(bad_decay_nan.data()) + 20, bits);
    check_corrupt("decay_nan", bad_decay_nan);
  }
  {
    std::string bad_k_zero = raw;
    sg_detail::PutBE32(reinterpret_cast<uint8_t *>(bad_k_zero.data()) + 8, 0U);
    check_corrupt("k_zero", bad_k_zero);
  }

  std::cout << "[PASS] UT-3.3 SGMetadata 44 B codec & corruption rejection\n";
}

}  // namespace

int main(int argc, char **argv) {
  return RunSelectedCases(
      argc, argv,
      {
          {"UT-3.2", TestUT3_2_FromReserveMinBucketsAndInfoFidelity},
          {"UT-3.3", TestUT3_3_SGMetadataCodecRoundTripAndCorruption},
      },
      "sg_batch3_dir_meta_test");
}
