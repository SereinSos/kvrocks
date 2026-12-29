/**
 * @file sg_batch4_protocol_repl_test.cc
 * @brief Batch 4 SG-TopK unit tests: multi-arg batch expelled semantics, TOPK.COUNT across hot/cold/rejected,
 *        hash_seed replication & thread-isolated Rng determinism, and fp64-only (no-'V') verification boundary.
 *
 * Covers UT-4.1, UT-4.2, UT-4.3, UT-4.4 from material/plan/sg-topk-test-spec.md.
 */
#include <cstdint>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include "tests/sg_test_common.h"

namespace {

using namespace topk_sim;
using namespace topk_sim::sg_test;

// UT-4.1: Multi-arg duplicate items in ADD and mixed INCRBY expelled slot-by-slot verification.
void TestUT4_1_BatchExpelledSemantics() {
  const SGParams p = SGParams::FromExactBudget(/*k=*/3, /*budget_bytes=*/64 * 32, /*decay=*/0.9,
                                               /*seed=*/42ULL);
  SGTestHarness h("sg_ut4_1", p, /*rng_seed=*/401);
  h.Exec(TopKCommand{CommandType::kReserve, {}, {}});

  // Step 1: Single ADD {"a", "a", "a", "b", "c", "d"}.
  // Cold start: a->3, b->1, c->1 (min_count=1); d->1 (not > min_count=1, no eviction).
  CommandReply r1;
  h.Exec(TopKCommand{CommandType::kAdd, {"a", "a", "a", "b", "c", "d"}, {}}, &r1);
  SG_CHECK_EQ(r1.expelled.size(), 6U, "UT-4.1: ADD reply must have 6 expelled slots");
  for (size_t i = 0; i < 6U; ++i) {
    SG_CHECK(!r1.expelled[i].has_value(), "UT-4.1: all 6 positions in initial ADD must be std::nullopt");
  }

  // Step 2: Single INCRBY items={"d", "e", "d"}, increments={5, 10, 2}.
  // pos 0: d becomes 1+5=6 > 1 -> expels b or c.
  // pos 1: e becomes 10 > 1 -> expels the other of b or c.
  // pos 2: d is already hot -> increments in-place to 8, expelled=nullopt.
  CommandReply r2;
  h.Exec(TopKCommand{CommandType::kIncrBy, {"d", "e", "d"}, {5U, 10U, 2U}}, &r2);
  SG_CHECK_EQ(r2.expelled.size(), 3U, "UT-4.1: INCRBY reply must have 3 expelled slots");
  SG_CHECK(r2.expelled[0].has_value(), "UT-4.1: pos 0 must expel one of b/c");
  SG_CHECK(r2.expelled[1].has_value(), "UT-4.1: pos 1 must expel the other of b/c");
  SG_CHECK(!r2.expelled[2].has_value(), "UT-4.1: pos 2 hot hit on 'd' must return std::nullopt");

  const std::set<std::string> evicted_set{*r2.expelled[0], *r2.expelled[1]};
  const std::set<std::string> expected_evicted{"b", "c"};
  SG_CHECK(evicted_set == expected_evicted, "UT-4.1: pos 0 and pos 1 must expel exactly {'b', 'c'}");

  // Step 3: INCRBY with inc=0 -> OK, expelled=nullopt, zero Puts.
  CommandReply r3;
  KVStats zero_delta{};
  h.MeasureCommand(TopKCommand{CommandType::kIncrBy, {"a"}, {0U}}, &r3, &zero_delta);
  SG_CHECK_EQ(r3.expelled.size(), 1U, "UT-4.1: INCRBY inc=0 must emit 1 reply slot");
  SG_CHECK(!r3.expelled[0].has_value(), "UT-4.1: INCRBY inc=0 must return std::nullopt");
  SG_CHECK_EQ(zero_delta.put_count, 0U, "UT-4.1: INCRBY inc=0 must emit zero Puts");

  // Step 4: TOPK.LIST must match exact hand-traced counts: e=10, d=8, a=3.
  CommandReply rl;
  h.Exec(TopKCommand{CommandType::kList, {}, {}}, &rl);
  const std::vector<std::pair<std::string, uint32_t>> expected_list{
      {"e", 10U}, {"d", 8U}, {"a", 3U}};
  SG_CHECK(rl.list_results == expected_list, "UT-4.1: final TOPK.LIST mismatch");

  std::cout << "[PASS] UT-4.1 Batch ADD/INCRBY expelled semantics\n";
}

// UT-4.2: TOPK.COUNT across hot, demoted cold, rejected cold, and never-seen items.
void TestUT4_2_CountAcrossHotColdRejected() {
  const SGParams p = SGParams::FromExactBudget(/*k=*/2, /*budget_bytes=*/16 * 32, /*decay=*/0.9,
                                               /*seed=*/42ULL);
  SGTestHarness h("sg_ut4_2", p, /*rng_seed=*/402);
  h.Exec(TopKCommand{CommandType::kReserve, {}, {}});

  // Hot zone: h1=500, h2=400.
  h.Exec(TopKCommand{CommandType::kIncrBy, {"h1", "h2"}, {500U, 400U}});

  // Step 1: h3=450 expels h2(400) into cold bucket; COUNT h1 h3 h2 -> {500, 450, 400}.
  CommandReply ev_rep;
  h.Exec(TopKCommand{CommandType::kIncrBy, {"h3"}, {450U}}, &ev_rep);
  SG_CHECK(ev_rep.expelled.size() == 1U && ev_rep.expelled[0].has_value() && *ev_rep.expelled[0] == "h2",
           "UT-4.2: h3(450) must expel h2(400)");

  CommandReply c1;
  h.Exec(TopKCommand{CommandType::kCount, {"h1", "h3", "h2"}, {}}, &c1);
  const std::vector<uint32_t> expected_c1{500U, 450U, 400U};
  SG_CHECK(c1.count_results == expected_c1, "UT-4.2: COUNT for hot + demoted cold mismatch");

  // Step 2: Fill bucket 0 with 7 slots at cnt=8,000, add rejected cold mouse_1 -> COUNT == 0.
  sg_detail::ColdBucket32B full_b{};
  std::unordered_set<uint16_t> used_fps;
  for (size_t i = 0; i < sg_detail::ColdBucket32B::kNumSlots; ++i) {
    full_b.fp[i] = static_cast<uint16_t>(301U + i);
    full_b.cnt[i] = 8000U;
    used_fps.insert(full_b.fp[i]);
  }
  ColdBucketInspector::WriteBucketRaw(&h.kv(), p, /*b_idx=*/0, full_b);

  const auto mice = ColdBucketInspector::FindItemsInSameBucket(
      p.hash_seed, p.num_buckets, /*target_bucket=*/0, /*count=*/1,
      /*require_distinct_fp16=*/true, &used_fps);
  const std::string &mouse_1 = mice[0];

  h.Exec(TopKCommand{CommandType::kAdd, {mouse_1}, {}});
  CommandReply c2;
  h.Exec(TopKCommand{CommandType::kCount, {mouse_1}, {}}, &c2);
  SG_CHECK_EQ(c2.count_results.size(), 1U, "UT-4.2: mouse_1 COUNT reply size mismatch");
  SG_CHECK_EQ(c2.count_results[0], 0U, "UT-4.2: rejected cold item must report COUNT == 0");

  // Step 3: Never-seen item -> COUNT == 0 and put_count == 0.
  CommandReply c3;
  KVStats c3_delta{};
  h.MeasureCommand(TopKCommand{CommandType::kCount, {"never_seen"}, {}}, &c3, &c3_delta);
  SG_CHECK_EQ(c3.count_results.size(), 1U, "UT-4.2: never_seen COUNT reply size mismatch");
  SG_CHECK_EQ(c3.count_results[0], 0U, "UT-4.2: never_seen item must report COUNT == 0");
  SG_CHECK_EQ(c3_delta.put_count, 0U, "UT-4.2: COUNT on never_seen must emit zero Puts");

  std::cout << "[PASS] UT-4.2 TOPK.COUNT across hot, demoted cold, rejected, and unseen\n";
}

// UT-4.3: hash_seed persistence across replica recovery, wrong-seed failure, and thread-isolated Rng determinism.
void TestUT4_3_HashSeedReplicationAndRngDeterminism() {
  constexpr uint64_t kSeedA = 0xA1B2C3D4E5F60708ULL;
  SGMetadata meta;
  meta.version = 1ULL;
  meta.params = SGParams::FromReserve(/*k=*/10, /*w=*/64, /*d=*/7, /*decay=*/0.9, kSeedA);

  std::string raw_meta;
  meta.Encode(&raw_meta);
  SG_CHECK_EQ(raw_meta.size(), SGMetadata::kEncodedSize, "UT-4.3: encoded metadata must be 44 B");

  // Build deterministic 50-command mixed ADD/INCRBY stream.
  std::vector<TopKCommand> cmds;
  cmds.reserve(50);
  std::vector<std::string> all_items;
  std::unordered_set<std::string> item_set;
  for (uint32_t i = 0; i < 50U; ++i) {
    const std::string item = "repl_item_" + std::to_string(i % 25U);
    if (item_set.insert(item).second) {
      all_items.push_back(item);
    }
    if (i % 2U == 0U) {
      cmds.push_back(TopKCommand{CommandType::kAdd, {item}, {}});
    } else {
      cmds.push_back(TopKCommand{CommandType::kIncrBy, {item}, {1U + (i % 7U)}});
    }
  }

  SGTestHarness primary("sg_ut4_3_primary", meta.params, /*rng_seed=*/2026ULL);
  primary.Exec(TopKCommand{CommandType::kReserve, {}, {}});
  for (const auto &cmd : cmds) {
    primary.Exec(cmd);
  }

  // 1. Primary-Replica consistency using decoded 44 B SGMetadata.
  SGMetadata decoded;
  SG_CHECK(decoded.Decode(raw_meta).ok(), "UT-4.3: failed to decode 44 B SGMetadata");
  SGTestHarness replica = primary.CloneReadOnlyReplica(decoded.params);

  CommandReply pq, rq, pc, rc, pl, rl;
  primary.Exec(TopKCommand{CommandType::kQuery, all_items, {}}, &pq);
  replica.Exec(TopKCommand{CommandType::kQuery, all_items, {}}, &rq);
  SG_CHECK(pq.query_results == rq.query_results, "UT-4.3: replica QUERY diverged from primary");

  primary.Exec(TopKCommand{CommandType::kCount, all_items, {}}, &pc);
  replica.Exec(TopKCommand{CommandType::kCount, all_items, {}}, &rc);
  SG_CHECK(pc.count_results == rc.count_results, "UT-4.3: replica COUNT diverged from primary");

  primary.Exec(TopKCommand{CommandType::kList, {}, {}}, &pl);
  replica.Exec(TopKCommand{CommandType::kList, {}, {}}, &rl);
  SG_CHECK(pl.list_results == rl.list_results, "UT-4.3: replica LIST diverged from primary");
  SG_CHECK(!pl.list_results.empty(), "UT-4.3: primary LIST must be non-empty");

  // 2. Wrong hash_seed invalidates QUERY on all original hot items.
  SGParams wrong_seed_params = decoded.params;
  wrong_seed_params.hash_seed ^= 1ULL;
  SGTestHarness bad_replica = primary.CloneReadOnlyReplica(wrong_seed_params);

  std::vector<std::string> hot_items;
  hot_items.reserve(pl.list_results.size());
  for (const auto &[it, cnt] : pl.list_results) {
    (void)cnt;
    hot_items.push_back(it);
  }
  CommandReply bad_q;
  bad_replica.Exec(TopKCommand{CommandType::kQuery, hot_items, {}}, &bad_q);
  SG_CHECK_EQ(bad_q.query_results.size(), hot_items.size(), "UT-4.3: bad_replica QUERY size mismatch");
  for (size_t i = 0; i < bad_q.query_results.size(); ++i) {
    SG_CHECK(!bad_q.query_results[i],
             "UT-4.3: wrong hash_seed replica must return false on original hot items");
  }

  // 3. Stochastic RNG determinism & thread isolation (deliberately exercises full-bucket coin flips).
  // Use k=2, num_buckets=1 with hot counts=100,000 and 7 pre-filled cold slots (cnt=2..4) so every
  // cold ADD enters the probabilistic decay loop (DecayProb(2) = 0.81) and advances the instance Rng.
  const SGParams stoch_params =
      SGParams::FromExactBudget(/*k=*/2, /*budget_bytes=*/32, /*decay=*/0.9, kSeedA);
  sg_detail::ColdBucket32B initial_cold{};
  std::unordered_set<uint16_t> preset_fps;
  for (size_t i = 0; i < sg_detail::ColdBucket32B::kNumSlots; ++i) {
    initial_cold.fp[i] = static_cast<uint16_t>(501U + i);
    initial_cold.cnt[i] = static_cast<uint32_t>(2U + (i % 3U));
    preset_fps.insert(initial_cold.fp[i]);
  }
  const auto stoch_items = ColdBucketInspector::FindItemsInSameBucket(
      stoch_params.hash_seed, stoch_params.num_buckets, /*target_bucket=*/0, /*count=*/40,
      /*require_distinct_fp16=*/true, &preset_fps);

  auto run_stochastic = [&](Rng rng_copy) {
    SGTestHarness th("sg_ut4_3_stoch", stoch_params, std::move(rng_copy));
    th.Exec(TopKCommand{CommandType::kReserve, {}, {}});
    th.Exec(TopKCommand{CommandType::kIncrBy, {"king_a", "king_b"}, {100000U, 100000U}});
    ColdBucketInspector::WriteBucketRaw(&th.kv(), stoch_params, /*b_idx=*/0, initial_cold);
    for (const auto &it : stoch_items) {
      th.Exec(TopKCommand{CommandType::kAdd, {it}, {}});
    }
    CommandReply lr;
    th.Exec(TopKCommand{CommandType::kList, {}, {}}, &lr);
    return std::make_pair(th.kv().snapshot(), std::move(lr.list_results));
  };

  constexpr size_t kThreads = 4;

  // 3a. Same-seed replay across 4 threads must produce byte-identical snapshots and actually mutate bucket 0.
  {
    std::vector<std::map<std::string, std::string>> same_snaps(kThreads);
    std::vector<std::vector<std::pair<std::string, uint32_t>>> same_lists(kThreads);
    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (size_t t = 0; t < kThreads; ++t) {
      workers.emplace_back([&, t]() {
        auto [snap, lst] = run_stochastic(Rng(2026ULL));
        same_snaps[t] = std::move(snap);
        same_lists[t] = std::move(lst);
      });
    }
    for (auto &w : workers) w.join();

    // Verify RNG actually drove cold-bucket mutations (bucket 0 changed from initial_cold).
    std::string initial_b0_raw(32, '\0');
    initial_cold.Encode(reinterpret_cast<uint8_t *>(initial_b0_raw.data()));
    const std::string b0_key = sg_detail::MakeSubKey32('B', 0U);
    SG_CHECK(same_snaps[0].count(b0_key) == 1U && same_snaps[0].at(b0_key) != initial_b0_raw,
             "UT-4.3: stochastic workload must exercise RNG decay mutations on bucket 0");

    for (size_t t = 1; t < kThreads; ++t) {
      SG_CHECK(same_snaps[t] == same_snaps[0],
               "UT-4.3: same-seed parallel runs must produce byte-identical snapshots");
      SG_CHECK(same_lists[t] == same_lists[0],
               "UT-4.3: same-seed parallel runs must produce identical LIST results");
    }
  }

  // 3b. Distinct-seed independent Rngs (CreateIndependentRngs(2026, 4)):
  //     (i) verify derived RNG streams are distinct and reproducible across factory calls;
  //     (ii) verify each parallel thread matches its own serial reference byte-for-byte.
  {
    std::vector<Rng> check_a = CreateIndependentRngs(/*base_seed=*/2026ULL, kThreads);
    std::vector<Rng> check_b = CreateIndependentRngs(/*base_seed=*/2026ULL, kThreads);
    std::unordered_set<uint64_t> first_draws;
    for (size_t t = 0; t < kThreads; ++t) {
      const uint64_t draw_a = check_a[t].NextU64();
      const uint64_t draw_b = check_b[t].NextU64();
      SG_CHECK_EQ(draw_a, draw_b, "UT-4.3: CreateIndependentRngs must be deterministic per index");
      first_draws.insert(draw_a);
    }
    SG_CHECK_EQ(first_draws.size(), kThreads,
                "UT-4.3: CreateIndependentRngs must produce distinct RNG streams");

    std::vector<Rng> parallel_rngs = CreateIndependentRngs(/*base_seed=*/2026ULL, kThreads);
    std::vector<Rng> serial_rngs = CreateIndependentRngs(/*base_seed=*/2026ULL, kThreads);

    std::vector<std::map<std::string, std::string>> par_snaps(kThreads);
    std::vector<std::vector<std::pair<std::string, uint32_t>>> par_lists(kThreads);
    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (size_t t = 0; t < kThreads; ++t) {
      workers.emplace_back([&, t]() {
        auto [snap, lst] = run_stochastic(parallel_rngs[t]);
        par_snaps[t] = std::move(snap);
        par_lists[t] = std::move(lst);
      });
    }
    for (auto &w : workers) w.join();

    for (size_t t = 0; t < kThreads; ++t) {
      auto [ref_snap, ref_list] = run_stochastic(serial_rngs[t]);
      SG_CHECK(par_snaps[t] == ref_snap,
               "UT-4.3: parallel thread snapshot diverged from serial reference for independent Rng");
      SG_CHECK(par_lists[t] == ref_list,
               "UT-4.3: parallel thread LIST diverged from serial reference for independent Rng");
    }
  }

  std::cout << "[PASS] UT-4.3 hash_seed replication & thread-isolated Rng determinism\n";
}

// UT-4.4: fp64-only (no-'V' byte verification) semantic boundary for QUERY/COUNT vs LIST.
void TestUT4_4_NoVByteVerificationBoundary() {
  const SGParams p = SGParams::FromExactBudget(/*k=*/3, /*budget_bytes=*/16 * 32, /*decay=*/0.9,
                                               /*seed=*/42ULL);
  SGTestHarness h("sg_ut4_4", p, /*rng_seed=*/404);
  h.Exec(TopKCommand{CommandType::kReserve, {}, {}});

  // Fill 3 hot items so slot 0 = "alpha" (30), slot 1 = "beta" (20), slot 2 = "gamma" (10).
  h.Exec(TopKCommand{CommandType::kIncrBy, {"alpha", "beta", "gamma"}, {30U, 20U, 10U}});

  const std::string d_key(1, 'D');
  const std::string h0_key = sg_detail::MakeSubKey32('H', 0U);

  // 1 & 2. Verify exact Get operations for QUERY ('D' only) and COUNT ('D' + 'H'0), with 0 'V' reads.
  h.kv().SetRecordOps(true);

  h.kv().ClearOpLog();
  CommandReply q_rep;
  KVStats q_delta{};
  h.MeasureCommand(TopKCommand{CommandType::kQuery, {"alpha"}, {}}, &q_rep, &q_delta);
  SG_CHECK(q_rep.query_results.size() == 1U && q_rep.query_results[0], "UT-4.4: QUERY alpha must be true");
  SG_CHECK_EQ(q_delta.put_count, 0U, "UT-4.4: QUERY must perform zero Puts");
  SG_CHECK_EQ(h.kv().op_log().size(), 1U, "UT-4.4: QUERY must perform exactly 1 KV op ('D' Get)");
  SG_CHECK(h.kv().op_log()[0].type == KVOpRecord::Type::kGet &&
               h.kv().op_log()[0].keys.size() == 1U && h.kv().op_log()[0].keys[0] == d_key,
           "UT-4.4: QUERY op_log[0] must be Get('D')");

  h.kv().ClearOpLog();
  CommandReply c_rep;
  KVStats c_delta{};
  h.MeasureCommand(TopKCommand{CommandType::kCount, {"alpha"}, {}}, &c_rep, &c_delta);
  SG_CHECK_EQ(c_rep.count_results.size(), 1U, "UT-4.4: COUNT alpha reply size mismatch");
  SG_CHECK_EQ(c_rep.count_results[0], 30U, "UT-4.4: COUNT alpha must equal 30");
  SG_CHECK_EQ(c_delta.put_count, 0U, "UT-4.4: COUNT must perform zero Puts");
  SG_CHECK_EQ(h.kv().op_log().size(), 2U,
              "UT-4.4: hot COUNT must perform exactly 2 KV ops (Get('D') and Get('H'0))");
  SG_CHECK(h.kv().op_log()[0].type == KVOpRecord::Type::kGet &&
               h.kv().op_log()[0].keys.size() == 1U && h.kv().op_log()[0].keys[0] == d_key,
           "UT-4.4: COUNT op_log[0] must be Get('D')");
  SG_CHECK(h.kv().op_log()[1].type == KVOpRecord::Type::kGet &&
               h.kv().op_log()[1].keys.size() == 1U && h.kv().op_log()[1].keys[0] == h0_key,
           "UT-4.4: COUNT op_log[1] must be Get('H'0)");

  // 3. Tamper 'V' + BE32(0) payload: QUERY alpha still returns true (fp64 match), while LIST returns tampered string.
  const std::string v0_key = sg_detail::MakeSubKey32('V', 0U);
  const std::string tampered = "TAMPERED_V0_PAYLOAD";
  {
    auto batch = h.kv().NewBatch();
    SG_CHECK(h.kv().Put(batch, v0_key, tampered).ok(), "UT-4.4: tamper Put failed");
    SG_CHECK(h.kv().Write(batch).ok(), "UT-4.4: tamper Write failed");
  }

  CommandReply q_after;
  h.Exec(TopKCommand{CommandType::kQuery, {"alpha"}, {}}, &q_after);
  SG_CHECK(q_after.query_results.size() == 1U && q_after.query_results[0],
           "UT-4.4: QUERY alpha must still return true based solely on fp64 in 'D'");

  CommandReply l_after;
  h.Exec(TopKCommand{CommandType::kList, {}, {}}, &l_after);
  bool found_tampered = false;
  bool found_alpha = false;
  for (const auto &[item, cnt] : l_after.list_results) {
    if (item == tampered && cnt == 30U) found_tampered = true;
    if (item == "alpha") found_alpha = true;
  }
  SG_CHECK(found_tampered && !found_alpha,
           "UT-4.4: LIST must return tampered 'V' payload with count 30");

  std::cout << "[PASS] UT-4.4 fp64-only (no-'V') verification semantic boundary\n";
}

}  // namespace

int main(int argc, char **argv) {
  return RunSelectedCases(
      argc, argv,
      {
          {"UT-4.1", TestUT4_1_BatchExpelledSemantics},
          {"UT-4.2", TestUT4_2_CountAcrossHotColdRejected},
          {"UT-4.3", TestUT4_3_HashSeedReplicationAndRngDeterminism},
          {"UT-4.4", TestUT4_4_NoVByteVerificationBoundary},
      },
      "sg_batch4_protocol_repl_test");
}
