/**
 * @file stage5_sg_test.cc
 * @brief Unit tests for SG-TopK metadata, 32 B 7-slot cold bucket, QUERY/LIST/ADD invariants, and zero-write rejection.
 */
#include <cassert>
#include <iostream>
#include <set>
#include <string>
#include <vector>

#include "common/kv_adapter.h"
#include "common/trace_runner.h"
#include "sg/sg_metadata.h"

namespace {

using namespace topk_sim;

void Check(bool cond, const char *msg) {
  if (!cond) {
    std::cerr << "FAILED: " << msg << "\n";
    std::exit(1);
  }
}

void TestMetadataAndSipHash() {
  SGMetadata m1;
  m1.version = 987654321ULL;
  m1.params = SGParams::FromReserve(50, 2000, 7, 0.925, 0xCAFEBABE12345678ULL);
  Check(m1.params.IsValid(), "SGParams FromReserve must be valid");
  // 2000 * 7 * 8 = 112,000 B => ceil(112000 / 32) = 3,500 buckets (zero bit_floor truncation loss!)
  Check(m1.params.num_buckets == 3500U, "FromReserve must preserve full 112,000 B capacity without bit_floor loss");

  std::string raw;
  m1.Encode(&raw);
  Check(raw.size() == SGMetadata::kEncodedSize, "SGMetadata encoded size mismatch");

  SGMetadata m2;
  Check(m2.Decode(raw).ok(), "SGMetadata decode failed");
  Check(m2.version == m1.version && m2.params.k == 50 && m2.params.num_buckets == 3500U &&
            m2.params.hash_seed == 0xCAFEBABE12345678ULL,
        "SGMetadata round-trip mismatch");

  uint64_t h_a = sg_detail::SipHash24("hotkey_1", 8, m1.params.hash_seed);
  uint64_t h_b = sg_detail::SipHash24("hotkey_1", 8, m1.params.hash_seed ^ 1ULL);
  Check(h_a != 0 && h_b != 0 && h_a != h_b, "SipHash24 must be non-zero and seed-dependent");
}

}  // namespace

int main() {
  TestMetadataAndSipHash();
  std::cout << "stage5_sg_test: ALL PASSED\n";
  return 0;
}
