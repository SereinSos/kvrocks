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

// UT-3.1: SGParams::IsValid parameter boundaries and invalid parameter rejection.
void TestUT3_1_SGParamsValidation() {
  const SGParams base = SGParams::FromReserve(10, 64, 7, 0.9, 42ULL);
  SG_CHECK(base.IsValid(), "UT-3.1: base SGParams must be valid");

  std::vector<std::pair<std::string, SGParams>> invalid_cases;
  auto add_invalid = [&](const std::string &name, auto mutator) {
    SGParams p = base;
    mutator(p);
    invalid_cases.emplace_back(name, p);
  };

  add_invalid("k=0", [](SGParams &p) { p.k = 0; });
  add_invalid("width=0", [](SGParams &p) { p.width = 0; });
  add_invalid("depth=0", [](SGParams &p) { p.depth = 0; });
  add_invalid("num_buckets=0", [](SGParams &p) { p.num_buckets = 0; });
  add_invalid("decay=0.0", [](SGParams &p) { p.decay = 0.0; });
  add_invalid("decay=-0.1", [](SGParams &p) { p.decay = -0.1; });
  add_invalid("decay=1.0001", [](SGParams &p) { p.decay = 1.0001; });
  add_invalid("decay=NaN", [](SGParams &p) { p.decay = std::numeric_limits<double>::quiet_NaN(); });
  add_invalid("decay=+Inf", [](SGParams &p) { p.decay = std::numeric_limits<double>::infinity(); });
  add_invalid("page_size=16", [](SGParams &p) { p.page_size = 16; });
  add_invalid("page_size=48", [](SGParams &p) { p.page_size = 48; });
  // Upper bound is kRocksDBDefaultBlockSize (16,384 B): one 32 B step above it is rejected.
  add_invalid("page_size=16416", [](SGParams &p) { p.page_size = 16416; });

  KvrocksKV kv("sg_ut3_1", 1);
  Rng rng(301);

  for (const auto &[name, p] : invalid_cases) {
    SG_CHECK(!p.IsValid(), std::string("UT-3.1: expected IsValid()==false for ") + name);
    SGTopK<KvrocksKV> sg(&kv, p, &rng, nullptr);

    std::optional<std::string> expelled;
    SG_CHECK(IsInvalidArgStatus(sg.Add("x", &expelled)),
             std::string("UT-3.1: Add must return InvalidArgument for ") + name);
    bool in_topk = false;
    SG_CHECK(IsInvalidArgStatus(sg.Query("x", &in_topk)),
             std::string("UT-3.1: Query must return InvalidArgument for ") + name);
    uint32_t cnt = 0;
    SG_CHECK(IsInvalidArgStatus(sg.Count("x", &cnt)),
             std::string("UT-3.1: Count must return InvalidArgument for ") + name);
    std::vector<std::pair<std::string, uint32_t>> list_out;
    SG_CHECK(IsInvalidArgStatus(sg.List(&list_out)),
             std::string("UT-3.1: List must return InvalidArgument for ") + name);
  }

  // Valid boundary cases.
  auto check_valid = [&](const std::string &name, auto mutator) {
    SGParams p = base;
    mutator(p);
    SG_CHECK(p.IsValid(), std::string("UT-3.1: expected IsValid()==true for ") + name);
  };
  check_valid("k=1", [](SGParams &p) { p.k = 1; });
  check_valid("decay=1.0", [](SGParams &p) { p.decay = 1.0; });
  check_valid("decay=1e-9", [](SGParams &p) { p.decay = 1e-9; });
  check_valid("page_size=32", [](SGParams &p) { p.page_size = 32; });
  check_valid("page_size=4096", [](SGParams &p) { p.page_size = 4096; });
  check_valid("page_size=8192", [](SGParams &p) { p.page_size = 8192; });
  check_valid("page_size=16384", [](SGParams &p) { p.page_size = kRocksDBDefaultBlockSize; });

  std::cout << "[PASS] UT-3.1 SGParams::IsValid boundary & rejection\n";
}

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

// UT-3.4: Large-k (1,000 / 5,000 / 10,000) 'D' size and RecomputeMin() trigger characteristics.
void TestUT3_4_LargeKDirSizeAndRecomputeMin() {
  struct LargeKCase {
    uint32_t k;
    size_t expected_h_pages;
  };
  const LargeKCase cases[] = {
      {1000U, 8U},
      {5000U, 40U},
      {10000U, 79U},
  };

  for (const auto &[k, expected_h_pages] : cases) {
    const SGParams p = SGParams::FromExactBudget(k, /*budget_bytes=*/4096, /*decay=*/0.9, /*seed=*/42ULL);
    SGTestHarness h("sg_ut3_4_k" + std::to_string(k), p, /*rng_seed=*/304);
    h.Exec(TopKCommand{CommandType::kReserve, {}, {}});

    // Fill all k hot slots: slot 0 ("hot_0") = 10 (unique min_slot), slots 1..k-1 = 100.
    TopKCommand seed_cmd;
    seed_cmd.type = CommandType::kIncrBy;
    seed_cmd.items.reserve(k);
    seed_cmd.increments.reserve(k);
    for (uint32_t i = 0; i < k; ++i) {
      seed_cmd.items.push_back("hot_" + std::to_string(i));
      seed_cmd.increments.push_back(i == 0 ? 10U : 100U);
    }
    h.Exec(seed_cmd);

    const uint64_t expected_dir_bytes = 12ULL + 8ULL * static_cast<uint64_t>(k);
    const std::string h0_key = sg_detail::MakeSubKey32('H', 0U);
    const std::string d_key(1, 'D');

    SG_CHECK_EQ(h.CountSubkeysByPrefix('D'), 1U, "UT-3.4: expected exactly 1 'D' subkey");
    SG_CHECK_EQ(h.TotalBytesByPrefix('D'), expected_dir_bytes, "UT-3.4: 'D' encoded size mismatch");
    SG_CHECK_EQ(h.CountSubkeysByPrefix('H'), expected_h_pages,
                "UT-3.4: 'H' page count must match literal 8 / 40 / 79");

    // Non-min_slot hot hit (slot 1): 1 Put (only 512 B 'H'0), 0 MultiGets, 'D' untouched.
    h.kv().SetRecordOps(true);
    h.kv().ClearOpLog();
    KVStats non_min_delta{};
    h.MeasureCommand(TopKCommand{CommandType::kAdd, {"hot_1"}, {}}, nullptr, &non_min_delta);
    SG_CHECK_EQ(non_min_delta.put_count, 1U, "UT-3.4: non-min_slot hit must emit exactly 1 Put");
    SG_CHECK_EQ(non_min_delta.multiget_calls, 0U, "UT-3.4: non-min_slot hit must not call MultiGet");
    size_t non_min_h0_puts = 0;
    for (const auto &op : h.kv().op_log()) {
      if (op.type == KVOpRecord::Type::kPut) {
        SG_CHECK_EQ(op.keys.size(), 1U, "UT-3.4: Put op must carry 1 key");
        SG_CHECK_EQ(op.keys[0], h0_key, "UT-3.4: non-min_slot hit must only write 'H'0");
        SG_CHECK_EQ(op.value.size(), 512U, "UT-3.4: 'H'0 value length must be 512 B");
        ++non_min_h0_puts;
      }
    }
    SG_CHECK_EQ(non_min_h0_puts, 1U, "UT-3.4: expected exactly 1 'H'0 Put in op_log");

    // min_slot hot hit (slot 0): triggers RecomputeMin() -> 1 MultiGet for remaining (H_pages - 1),
    // 2 Puts ('H'0 of 512 B + full 'D' of 12 + 8*k B).
    h.kv().ClearOpLog();
    KVStats min_delta{};
    double min_hit_us = 0.0;
    {
      ScopedTimerUs timer;
      h.MeasureCommand(TopKCommand{CommandType::kAdd, {"hot_0"}, {}}, nullptr, &min_delta);
      min_hit_us = timer.ElapsedUs();
    }
    SG_CHECK_EQ(min_delta.multiget_calls, 1U,
                "UT-3.4: min_slot hit must trigger 1 MultiGet in RecomputeMin()");
    SG_CHECK_EQ(min_delta.multiget_keys, expected_h_pages - 1U,
                "UT-3.4: RecomputeMin() MultiGet must fetch ceil(k/128) - 1 remaining 'H' pages");
    SG_CHECK_EQ(min_delta.put_count, 2U,
                "UT-3.4: min_slot hit must emit 2 Puts (1 'H' page + full 'D')");

    size_t min_h0_puts = 0;
    size_t min_d_puts = 0;
    for (const auto &op : h.kv().op_log()) {
      if (op.type != KVOpRecord::Type::kPut) continue;
      SG_CHECK_EQ(op.keys.size(), 1U, "UT-3.4: Put op must carry 1 key");
      if (op.keys[0] == h0_key) {
        SG_CHECK_EQ(op.value.size(), 512U, "UT-3.4: min_slot 'H'0 Put length must be 512 B");
        ++min_h0_puts;
      } else if (op.keys[0] == d_key) {
        SG_CHECK_EQ(op.value.size(), expected_dir_bytes,
                    "UT-3.4: min_slot 'D' Put length must equal 12 + 8*k");
        ++min_d_puts;
      } else {
        SG_CHECK(false, "UT-3.4: unexpected Put subkey on min_slot hit");
      }
    }
    SG_CHECK_EQ(min_h0_puts, 1U, "UT-3.4: min_slot hit must Put 'H'0 once");
    SG_CHECK_EQ(min_d_puts, 1U, "UT-3.4: min_slot hit must Put 'D' once");

    std::cout << "  [INFO] UT-3.4 k=" << k
              << " dir_bytes=" << expected_dir_bytes
              << " h_pages=" << expected_h_pages
              << " min_hit_us=" << min_hit_us
              << " min_hit_write_bytes=" << min_delta.write_bytes << "\n";
  }

  std::cout << "[PASS] UT-3.4 Large-k 'D' sizing & RecomputeMin characteristics\n";
}

// UT-3.5: Equal total budget (Meta + D + H + B) accounting and read-heavy trace I/O path counts.
void TestUT3_5_TotalBudgetAccountingAndReadHeavyIO() {
  // 1. Budget accounting check: k = 100, budget = 512 B.
  const SGParams p = SGParams::FromExactBudget(/*k=*/100, /*budget_bytes=*/512, /*decay=*/0.9,
                                               /*seed=*/42ULL);
  SG_CHECK_EQ(p.num_buckets, 16U, "UT-3.5: FromExactBudget(100, 512) assigns 512 B (16 buckets) to 'B'");

  const uint64_t total_logical = ComputeSGTotalLogicalBytes(p);
  const uint64_t expected_total = 44ULL + (12ULL + 8ULL * 100ULL) + (4ULL * 100ULL) + 512ULL;
  SG_CHECK_EQ(total_logical, 1768ULL, "UT-3.5: total logical bytes (Meta+D+H+B) must equal 1,768 B");
  SG_CHECK_EQ(total_logical, expected_total, "UT-3.5: logical bytes formula mismatch");
  const uint64_t dh_bytes = (12ULL + 8ULL * 100ULL) + (4ULL * 100ULL);
  SG_CHECK(dh_bytes > 2ULL * 512ULL, "UT-3.5: 'D' + 'H' alone exceeds 2x of the 512 B 'B' budget");

  // 2. Read-heavy I/O check: fill hot zone of k = 100, then run BuildReadHeavyTrace(42, 200, 1000).
  SGTestHarness h("sg_ut3_5", p, /*rng_seed=*/305);
  h.Exec(TopKCommand{CommandType::kReserve, {}, {}});
  {
    TopKCommand seed_cmd;
    seed_cmd.type = CommandType::kIncrBy;
    seed_cmd.items.reserve(p.k);
    seed_cmd.increments.reserve(p.k);
    for (uint32_t i = 0; i < p.k; ++i) {
      seed_cmd.items.push_back("rh_item_" + std::to_string(i));
      seed_cmd.increments.push_back(1000U + i);
    }
    h.Exec(seed_cmd);
  }

  const Trace rh_trace = BuildReadHeavyTrace(/*seed=*/42ULL, /*num_cmds=*/200, /*universe=*/1000U);
  SG_CHECK_EQ(rh_trace.commands.size(), 200U, "UT-3.5: read-heavy trace length must be 200");
  size_t add_cnt = 0, qry_cnt = 0, cnt_cnt = 0, lst_cnt = 0;
  for (const auto &cmd : rh_trace.commands) {
    switch (cmd.type) {
      case CommandType::kAdd: ++add_cnt; break;
      case CommandType::kQuery: ++qry_cnt; break;
      case CommandType::kCount: ++cnt_cnt; break;
      case CommandType::kList: ++lst_cnt; break;
      default: SG_CHECK(false, "UT-3.5: unexpected command type in BuildReadHeavyTrace");
    }
    h.Exec(cmd);
  }
  SG_CHECK_EQ(add_cnt, 20U, "UT-3.5: fixed-ratio trace must contain 20 ADD (10%)");
  SG_CHECK_EQ(qry_cnt, 80U, "UT-3.5: fixed-ratio trace must contain 80 QUERY (40%)");
  SG_CHECK_EQ(cnt_cnt, 20U, "UT-3.5: fixed-ratio trace must contain 20 COUNT (10%)");
  SG_CHECK_EQ(lst_cnt, 80U, "UT-3.5: fixed-ratio trace must contain 80 LIST (40%)");

  // Measure 1 full TOPK.LIST: 1 'D' Get, 1 'H' Get (since k=100 => 1 H page), 1 'V' MultiGet (100 keys), 0 Puts.
  h.kv().SetRecordOps(true);
  h.kv().ClearOpLog();
  CommandReply list_rep;
  KVStats list_delta{};
  h.MeasureCommand(TopKCommand{CommandType::kList, {}, {}}, &list_rep, &list_delta);
  SG_CHECK_EQ(list_rep.list_results.size(), 100U, "UT-3.5: full LIST must return k=100 items");
  SG_CHECK_EQ(list_delta.put_count, 0U, "UT-3.5: LIST must perform zero Puts");

  size_t list_d_gets = 0;
  size_t list_h_reads = 0;
  size_t list_v_mgets = 0;
  size_t list_v_keys = 0;
  for (const auto &op : h.kv().op_log()) {
    if (op.type == KVOpRecord::Type::kGet && !op.keys.empty()) {
      if (op.keys[0][0] == 'D') ++list_d_gets;
      if (op.keys[0][0] == 'H') ++list_h_reads;
    } else if (op.type == KVOpRecord::Type::kMultiGet && !op.keys.empty()) {
      if (op.keys[0][0] == 'H') ++list_h_reads;
      if (op.keys[0][0] == 'V') {
        ++list_v_mgets;
        list_v_keys += op.keys.size();
      }
    }
  }
  SG_CHECK_EQ(list_d_gets, 1U, "UT-3.5: LIST must read 'D' once");
  SG_CHECK_EQ(list_h_reads, 1U, "UT-3.5: LIST must read all 'H' pages in 1 Get/MultiGet");
  SG_CHECK_EQ(list_v_mgets, 1U, "UT-3.5: LIST must read all 'V' records in 1 MultiGet");
  SG_CHECK_EQ(list_v_keys, 100U, "UT-3.5: LIST 'V' MultiGet must request all k=100 keys");

  // Measure 1 cold TOPK.COUNT: 1 'D' Get + 1 'B' Get, 0 Puts.
  h.kv().ClearOpLog();
  CommandReply cnt_rep;
  KVStats cnt_delta{};
  h.MeasureCommand(TopKCommand{CommandType::kCount, {"cold_probe_item_999999"}, {}}, &cnt_rep, &cnt_delta);
  SG_CHECK_EQ(cnt_delta.put_count, 0U, "UT-3.5: cold COUNT must perform zero Puts");
  SG_CHECK_EQ(cnt_delta.get_count, 2U, "UT-3.5: cold COUNT must perform exactly 2 Gets ('D' + 'B')");
  SG_CHECK_EQ(cnt_delta.multiget_calls, 0U, "UT-3.5: cold COUNT must perform zero MultiGets");

  size_t cnt_d_gets = 0;
  size_t cnt_b_gets = 0;
  for (const auto &op : h.kv().op_log()) {
    if (op.type == KVOpRecord::Type::kGet && !op.keys.empty()) {
      if (op.keys[0][0] == 'D') ++cnt_d_gets;
      if (op.keys[0][0] == 'B') ++cnt_b_gets;
    }
  }
  SG_CHECK_EQ(cnt_d_gets, 1U, "UT-3.5: cold COUNT must read 'D' once");
  SG_CHECK_EQ(cnt_b_gets, 1U, "UT-3.5: cold COUNT must read 1 'B' page");

  std::cout << "[PASS] UT-3.5 Total budget accounting (1768 B) & read-heavy I/O counts\n";
}

}  // namespace

int main(int argc, char **argv) {
  return RunSelectedCases(
      argc, argv,
      {
          {"UT-3.1", TestUT3_1_SGParamsValidation},
          {"UT-3.2", TestUT3_2_FromReserveMinBucketsAndInfoFidelity},
          {"UT-3.3", TestUT3_3_SGMetadataCodecRoundTripAndCorruption},
          {"UT-3.4", TestUT3_4_LargeKDirSizeAndRecomputeMin},
          {"UT-3.5", TestUT3_5_TotalBudgetAccountingAndReadHeavyIO},
      },
      "sg_batch3_dir_meta_test");
}
