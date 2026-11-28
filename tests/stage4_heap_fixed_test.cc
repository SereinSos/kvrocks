/**
 * @file stage4_heap_fixed_test.cc
 * @brief Stage 4 Heap-Fixed storage layer unit tests (covering all 10 storage cases plus CC/HK equivalence).
 */
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <unordered_set>
#include <vector>

#include "cc/cc_metadata.h"
#include "cc/cuckoo_counter.h"
#include "common/execute_topk.h"
#include "common/heap_fixed.h"
#include "common/kv_adapter.h"
#include "common/layouts.h"
#include "common/topk_store.h"
#include "common/trace_runner.h"
#include "hk/heavy_keeper.h"
#include "hk/hk_metadata.h"

namespace {

using namespace topk_sim;

#define CHECK(cond, msg)                                                                 \
  do {                                                                                   \
    if (!(cond)) {                                                                       \
      std::cerr << "[FAIL] " << __func__ << ":" << __LINE__ << " -> " << (msg) << "\n"; \
      std::exit(1);                                                                      \
    }                                                                                    \
  } while (0)

std::string MakeTail8(uint32_t a, uint32_t b) {
  std::string t;
  t.reserve(8);
  for (int shift = 24; shift >= 0; shift -= 8) t.push_back(static_cast<char>((a >> shift) & 0xFFU));
  for (int shift = 24; shift >= 0; shift -= 8) t.push_back(static_cast<char>((b >> shift) & 0xFFU));
  return t;
}

size_t CountOpsByPrefix(const std::vector<KVOpRecord> &log, KVOpRecord::Type type, char prefix) {
  size_t count = 0;
  for (const auto &rec : log) {
    if (rec.type == type && !rec.keys.empty() && !rec.keys[0].empty() && rec.keys[0][0] == prefix) {
      ++count;
    }
  }
  return count;
}

using StoreHF = TopKStore<KvrocksKV, BucketPageLayout, HeapFixedLayout, false>;

/**
 * @brief Cases 1-7: initial write, tail update, no-op tail write, swap, replace, clear one slot, clear all.
 */
void TestWriteUpdateSwapReplaceClear() {
  KvrocksKV kv("test_hf_basic", /*version=*/1);
  kv.SetRecordOps(true);
  const Geometry geo{/*total_cells=*/64, /*cell_bytes=*/8, /*page_size=*/512};
  const BucketPageLayout bl{512};
  const HeapFixedLayout hl{/*tail_bytes=*/8};

  // Case 1: write 3 new slots -> 1 'H' Put + 3 'V' Puts
  {
    kv.ClearOpLog();
    StoreHF store(&kv, geo, bl, hl);
    CHECK(store.WriteSlotFull(0, "alpha", MakeTail8(10, 10), 0).ok(), "write slot 0");
    CHECK(store.WriteSlotFull(1, "beta_item", MakeTail8(20, 20), 1).ok(), "write slot 1");
    CHECK(store.WriteSlotFull(2, "gamma", MakeTail8(30, 30), 2).ok(), "write slot 2");

    auto batch = kv.NewBatch();
    CHECK(store.FlushTo(batch).ok(), "flush 3 slots");
    CHECK(kv.Write(batch).ok(), "commit 3 slots");
    CHECK(CountOpsByPrefix(kv.op_log(), KVOpRecord::Type::kPut, kHeapSubKeyPrefix) == 1,
          "case 1 must emit 1 'H' Put");
    CHECK(CountOpsByPrefix(kv.op_log(), KVOpRecord::Type::kPut, kValueSubKeyPrefix) == 3,
          "case 1 must emit 3 'V' Puts");
    CHECK(kv.stats().delete_count == 0, "no deletes expected");
    CHECK(kv.snapshot().size() == 4, "snapshot should contain 'H' and 3 'V' records");

    // Verify item_index uniqueness across present slots
    std::unordered_set<uint32_t> seen_idx;
    for (uint32_t i = 0; i < store.NumMetaSlots(); ++i) {
      HeapMetaSlot slot;
      CHECK(store.ReadMetaSlot(i, &slot).ok(), "read meta slot");
      if (slot.present) {
        CHECK(seen_idx.insert(slot.item_index).second, "present item_index must be unique");
      }
    }
    CHECK(seen_idx.size() == 3, "3 present slots");
  }

  // Case 2: update tail of 1 slot -> 1 'H' Put, 0 'V' Puts
  {
    kv.ClearOpLog();
    StoreHF store(&kv, geo, bl, hl);
    CHECK(store.WriteSlotTail(1, MakeTail8(25, 20)).ok(), "update slot 1 tail");

    auto batch = kv.NewBatch();
    CHECK(store.FlushTo(batch).ok(), "flush tail update");
    CHECK(kv.Write(batch).ok(), "commit tail update");
    CHECK(CountOpsByPrefix(kv.op_log(), KVOpRecord::Type::kPut, kHeapSubKeyPrefix) == 1,
          "case 2 must emit 1 'H' Put");
    CHECK(CountOpsByPrefix(kv.op_log(), KVOpRecord::Type::kPut, kValueSubKeyPrefix) == 0,
          "case 2 must emit 0 'V' Puts");
  }

  // Case 3: write identical tail -> 0 Puts
  {
    kv.ClearOpLog();
    StoreHF store(&kv, geo, bl, hl);
    CHECK(store.WriteSlotTail(1, MakeTail8(25, 20)).ok(), "write identical tail");

    auto batch = kv.NewBatch();
    CHECK(store.FlushTo(batch).ok(), "flush identical tail");
    CHECK(kv.Write(batch).ok(), "commit identical tail");
    CHECK(CountOpsByPrefix(kv.op_log(), KVOpRecord::Type::kPut, kHeapSubKeyPrefix) == 0,
          "case 3 must emit 0 'H' Puts");
    CHECK(CountOpsByPrefix(kv.op_log(), KVOpRecord::Type::kPut, kValueSubKeyPrefix) == 0,
          "case 3 must emit 0 'V' Puts");
  }

  // Case 4: swap 2 slots -> 1 'H' Put, 0 'V' Puts, item_index moves with slot
  {
    kv.ClearOpLog();
    StoreHF store(&kv, geo, bl, hl);
    CHECK(store.SwapMetaSlots(0, 2).ok(), "swap slot 0 and 2");

    auto batch = kv.NewBatch();
    CHECK(store.FlushTo(batch).ok(), "flush swap");
    CHECK(kv.Write(batch).ok(), "commit swap");
    CHECK(CountOpsByPrefix(kv.op_log(), KVOpRecord::Type::kPut, kHeapSubKeyPrefix) == 1,
          "case 4 must emit 1 'H' Put");
    CHECK(CountOpsByPrefix(kv.op_log(), KVOpRecord::Type::kPut, kValueSubKeyPrefix) == 0,
          "case 4 must emit 0 'V' Puts");

    StoreHF verify(&kv, geo, bl, hl);
    HeapMetaSlot s0, s2;
    CHECK(verify.ReadMetaSlot(0, &s0).ok(), "read swapped slot 0");
    CHECK(verify.ReadMetaSlot(2, &s2).ok(), "read swapped slot 2");
    CHECK(s0.item_index == 2 && s2.item_index == 0, "item_index must move with slot");
    std::string v0, v2;
    CHECK(verify.ReadSlotItem(0, &v0).ok() && v0 == "gamma", "slot 0 item should be gamma");
    CHECK(verify.ReadSlotItem(2, &v2).ok() && v2 == "alpha", "slot 2 item should be alpha");
  }

  // Case 5: replace 1 slot (including ReadSlotItem for expelled item) -> 2 Gets + 2 Puts, 'V' Put overwrites original item_index
  {
    kv.ClearOpLog();
    size_t keys_before = kv.snapshot().size();
    StoreHF store(&kv, geo, bl, hl);
    HeapMetaSlot old_s0;
    CHECK(store.ReadMetaSlot(0, &old_s0).ok(), "read slot 0 before replace");
    CHECK(old_s0.item_index == 2, "slot 0 currently holds item_index 2");

    std::string expelled;
    CHECK(store.ReadSlotItem(0, &expelled).ok() && expelled == "gamma",
          "ReadSlotItem must return expelled item");
    CHECK(store.WriteSlotFull(0, "delta_new", MakeTail8(50, 50), old_s0.item_index).ok(),
          "replace slot 0");
    auto batch = kv.NewBatch();
    CHECK(store.FlushTo(batch).ok(), "flush replace");
    CHECK(kv.Write(batch).ok(), "commit replace");

    CHECK(CountOpsByPrefix(kv.op_log(), KVOpRecord::Type::kGet, kHeapSubKeyPrefix) == 1,
          "case 5 must emit 1 'H' Get");
    CHECK(CountOpsByPrefix(kv.op_log(), KVOpRecord::Type::kGet, kValueSubKeyPrefix) == 1,
          "case 5 must emit 1 'V' Get");
    CHECK(CountOpsByPrefix(kv.op_log(), KVOpRecord::Type::kPut, kHeapSubKeyPrefix) == 1,
          "case 5 must emit 1 'H' Put");
    CHECK(CountOpsByPrefix(kv.op_log(), KVOpRecord::Type::kPut, kValueSubKeyPrefix) == 1,
          "case 5 must emit 1 'V' Put");

    bool matched_v_key = false;
    const std::string expected_v_key = hl.ValueSubKey(2);
    for (const auto &rec : kv.op_log()) {
      if (rec.type == KVOpRecord::Type::kPut && !rec.keys.empty() &&
          rec.keys[0][0] == kValueSubKeyPrefix) {
        CHECK(rec.keys[0] == expected_v_key, "case 5 'V' Put must overwrite original item_index 2");
        matched_v_key = true;
      }
    }
    CHECK(matched_v_key, "case 5 must record 'V' Put for item_index 2");
    CHECK(kv.snapshot().size() == keys_before, "replacing existing item_index must not add new key");

    StoreHF verify(&kv, geo, bl, hl);
    std::string v0;
    CHECK(verify.ReadSlotItem(0, &v0).ok() && v0 == "delta_new", "replaced item should be delta_new");
  }

  // Case 6: clear 1 slot -> 1 'H' Put, no 'V' Put or Delete
  {
    kv.ClearOpLog();
    size_t keys_before = kv.snapshot().size();
    StoreHF store(&kv, geo, bl, hl);
    CHECK(store.ClearMetaSlot(1).ok(), "clear slot 1");

    auto batch = kv.NewBatch();
    CHECK(store.FlushTo(batch).ok(), "flush clear 1 slot");
    CHECK(kv.Write(batch).ok(), "commit clear 1 slot");
    CHECK(CountOpsByPrefix(kv.op_log(), KVOpRecord::Type::kPut, kHeapSubKeyPrefix) == 1,
          "case 6 must emit 1 'H' Put");
    CHECK(CountOpsByPrefix(kv.op_log(), KVOpRecord::Type::kPut, kValueSubKeyPrefix) == 0,
          "case 6 must emit 0 'V' Puts");
    CHECK(CountOpsByPrefix(kv.op_log(), KVOpRecord::Type::kDelete, kHeapSubKeyPrefix) == 0,
          "case 6 must emit 0 'H' Deletes");
    CHECK(CountOpsByPrefix(kv.op_log(), KVOpRecord::Type::kDelete, kValueSubKeyPrefix) == 0,
          "case 6 must emit 0 'V' Deletes");
    CHECK(kv.snapshot().size() == keys_before, "'V' record must remain in snapshot");
  }

  // Case 7: clear all slots -> 1 Delete for existing 'H' record, no 'V' Delete
  {
    kv.ClearOpLog();
    StoreHF store(&kv, geo, bl, hl);
    CHECK(store.ClearMetaSlot(0).ok(), "clear slot 0");
    CHECK(store.ClearMetaSlot(2).ok(), "clear slot 2");

    auto batch = kv.NewBatch();
    CHECK(store.FlushTo(batch).ok(), "flush clear all");
    CHECK(kv.Write(batch).ok(), "commit clear all");
    CHECK(CountOpsByPrefix(kv.op_log(), KVOpRecord::Type::kPut, kHeapSubKeyPrefix) == 0,
          "case 7 must emit 0 'H' Puts");
    CHECK(CountOpsByPrefix(kv.op_log(), KVOpRecord::Type::kPut, kValueSubKeyPrefix) == 0,
          "case 7 must emit 0 'V' Puts");
    CHECK(CountOpsByPrefix(kv.op_log(), KVOpRecord::Type::kDelete, kHeapSubKeyPrefix) == 1,
          "case 7 must emit 1 'H' Delete");
    CHECK(CountOpsByPrefix(kv.op_log(), KVOpRecord::Type::kDelete, kValueSubKeyPrefix) == 0,
          "case 7 must emit 0 'V' Deletes");
    CHECK(kv.snapshot().find(hl.SubKey(0)) == kv.snapshot().end(), "'H' record must be deleted");
    CHECK(kv.snapshot().size() == 3, "all 3 'V' records must remain without Delete");
  }
}

/**
 * @brief Case 8: ReadAllSlotItems (multi-miss -> 1 MultiGet, single-miss -> 1 MultiGet, all-hit -> 0 MultiGet).
 */
void TestReadAllSlotItems() {
  const Geometry geo{/*total_cells=*/64, /*cell_bytes=*/8, /*page_size=*/512};
  const BucketPageLayout bl{512};
  const HeapFixedLayout hl{/*tail_bytes=*/4};

  // Subcase A: 3 slots (1 empty in middle) -> single MultiGet
  {
    KvrocksKV kv("test_hf_mget_multi", /*version=*/1);
    {
      StoreHF store(&kv, geo, bl, hl);
      CHECK(store.WriteSlotFull(0, "k0", "1234", 0).ok(), "write 0");
      CHECK(store.WriteSlotFull(2, "k2", "5678", 2).ok(), "write 2");
      auto batch = kv.NewBatch();
      CHECK(store.FlushTo(batch).ok() && kv.Write(batch).ok(), "commit");
    }

    uint64_t gets_before = kv.stats().get_count;
    uint64_t mget_calls_before = kv.stats().multiget_calls;
    uint64_t mget_keys_before = kv.stats().multiget_keys;

    StoreHF reader(&kv, geo, bl, hl);
    std::vector<std::string> items;
    CHECK(reader.ReadAllSlotItems(&items).ok(), "ReadAllSlotItems multi");
    CHECK(items.size() == 3, "items aligned to NumMetaSlots()");
    CHECK(items[0] == "k0" && items[1].empty() && items[2] == "k2", "items content mismatch");
    CHECK(kv.stats().get_count - gets_before == 1, "1 Get for HeapMeta");
    CHECK(kv.stats().multiget_calls - mget_calls_before == 1, "exactly 1 MultiGet call");
    CHECK(kv.stats().multiget_keys - mget_keys_before == 2, "2 keys in MultiGet");

    // Repeated call on same store: all cached, 0 MultiGet
    uint64_t mget_calls_mid = kv.stats().multiget_calls;
    std::vector<std::string> items2;
    CHECK(reader.ReadAllSlotItems(&items2).ok(), "ReadAllSlotItems cached");
    CHECK(items2 == items, "cached items match");
    CHECK(kv.stats().multiget_calls == mget_calls_mid, "all-cached must emit 0 MultiGets");
  }

  // Subcase B: single missing item still issues 1 MultiGet
  {
    KvrocksKV kv("test_hf_mget_single", /*version=*/1);
    {
      StoreHF store(&kv, geo, bl, hl);
      CHECK(store.WriteSlotFull(0, "only_one", "abcd", 0).ok(), "write 0");
      auto batch = kv.NewBatch();
      CHECK(store.FlushTo(batch).ok() && kv.Write(batch).ok(), "commit");
    }
    uint64_t gets_before = kv.stats().get_count;
    uint64_t mget_calls_before = kv.stats().multiget_calls;
    StoreHF reader(&kv, geo, bl, hl);
    std::vector<std::string> items;
    CHECK(reader.ReadAllSlotItems(&items).ok(), "ReadAllSlotItems single");
    CHECK(items.size() == 1 && items[0] == "only_one", "single item content");
    CHECK(kv.stats().get_count - gets_before == 1, "1 Get for HeapMeta");
    CHECK(kv.stats().multiget_calls - mget_calls_before == 1, "1 missing item still emits 1 MultiGet");
  }
}

/**
 * @brief Case 9: truncated/mismatched/invalid HeapMeta returns Corruption; tail_bytes == 0 returns InvalidArgument.
 */
void TestHeapMetaCorruption() {
  std::vector<HeapMetaSlot> slots;

  // 0 bytes / truncated header
  CHECK(DecodeHeapMeta("", 8, &slots).IsCorruption(), "empty raw must be Corruption");
  CHECK(DecodeHeapMeta("abc", 8, &slots).IsCorruption(), "3-byte header must be Corruption");

  // Truncated by 1 byte / 1 trailing byte / invalid present flag
  std::vector<HeapMetaSlot> good = {
      HeapMetaSlot{true, HeapItemFingerprint("x"), MakeTail8(1, 2), 0},
  };
  std::string encoded;
  CHECK(EncodeHeapMeta(good, 8, &encoded).ok(), "encode valid");

  std::string truncated = encoded.substr(0, encoded.size() - 1);
  CHECK(DecodeHeapMeta(truncated, 8, &slots).IsCorruption(), "truncated payload must be Corruption");

  std::string trailing = encoded + '\0';
  CHECK(DecodeHeapMeta(trailing, 8, &slots).IsCorruption(), "trailing byte must be Corruption");

  std::string bad_flag = encoded;
  bad_flag[4] = static_cast<char>(2);
  CHECK(DecodeHeapMeta(bad_flag, 8, &slots).IsCorruption(), "invalid present flag must be Corruption");

  // EncodeHeapMeta mismatched tail length -> Corruption
  std::vector<HeapMetaSlot> bad_tail = {HeapMetaSlot{false, 0, "", 0}};
  std::string dummy;
  CHECK(EncodeHeapMeta(bad_tail, 8, &dummy).IsCorruption(), "mismatched tail length must be Corruption");

  // Reading corrupted 'H' record via TopKStore -> Corruption
  KvrocksKV kv("test_hf_corrupt", /*version=*/1);
  {
    auto batch = kv.NewBatch();
    CHECK(kv.Put(batch, std::string{kHeapSubKeyPrefix}, truncated).ok(), "put corrupt H");
    CHECK(kv.Write(batch).ok(), "commit corrupt H");
  }
  const Geometry geo{/*total_cells=*/64, /*cell_bytes=*/8, /*page_size=*/512};
  StoreHF store(&kv, geo, BucketPageLayout{512}, HeapFixedLayout{8});
  HeapMetaSlot out;
  CHECK(store.ReadMetaSlot(0, &out).IsCorruption(), "TopKStore::ReadMetaSlot must surface Corruption");

  // tail_bytes == 0 -> InvalidArgument
  StoreHF bad_layout(&kv, geo, BucketPageLayout{512}, HeapFixedLayout{0});
  auto s = bad_layout.ReadMetaSlot(0, &out);
  CHECK(s.ToString().rfind("InvalidArgument", 0) == 0,
        "tail_bytes == 0 must fail with InvalidArgument");
}

/**
 * @brief Case 10: record > 1 MiB returns NotSupported; record == 1 MiB returns OK.
 */
void TestOneMiBLimit() {
  const Geometry geo{/*total_cells=*/64, /*cell_bytes=*/8, /*page_size=*/512};
  const std::string exact_1mib(kMaxSingleRecordBytes, 'e');
  const std::string oversized(kMaxSingleRecordBytes + 1, 'x');

  // Boundary: exactly 1 MiB must return OK (strict > check)
  {
    KvrocksKV kv("test_hf_exact_1mib", /*version=*/1);
    StoreHF store(&kv, geo, BucketPageLayout{512}, HeapFixedLayout{4});
    CHECK(store.WriteSlotFull(0, exact_1mib, "1234", 0).ok(), "stage exact 1 MiB item");
    auto batch = kv.NewBatch();
    CHECK(store.FlushTo(batch).ok(), "record == 1 MiB must succeed");
    CHECK(kv.Write(batch).ok(), "commit exact 1 MiB item");
  }

  // Heap-Fixed: 'V' record > 1 MiB -> NotSupported
  {
    KvrocksKV kv("test_hf_1mib", /*version=*/1);
    StoreHF store(&kv, geo, BucketPageLayout{512}, HeapFixedLayout{4});
    CHECK(store.WriteSlotFull(0, oversized, "1234", 0).ok(), "stage oversized item");
    auto batch = kv.NewBatch();
    auto s = store.FlushTo(batch);
    CHECK(s.IsNotSupported(), "Heap-Fixed record > 1 MiB must return NotSupported");
    CHECK(kv.snapshot().empty(), "failed FlushTo must not commit to KV");
  }

  // Existing Heap-Blob layout: record > 1 MiB -> NotSupported
  {
    KvrocksKV kv("test_hb_1mib", /*version=*/1);
    TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false> store(
        &kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
    CHECK(store.WriteSlot(0, oversized).ok(), "stage oversized heap blob");
    auto batch = kv.NewBatch();
    auto s = store.FlushTo(batch);
    CHECK(s.IsNotSupported(), "Heap-Blob record > 1 MiB must return NotSupported");
    CHECK(kv.snapshot().empty(), "failed FlushTo must not commit to KV");
  }
}

/**
 * @brief Equivalence check between CC Heap-Fixed (M10) and Heap-Blob (M1) on LIST, Recall, Precision, and ARE.
 */
void TestCuckooCounterHeapFixedEquivalence() {
  CCParams params;
  params.k = 50;
  params.w = 2048;
  params.epsilon = 0.01;
  params.delta = 10;
  params.maxloop = 0;
  params.bucket_encoding = CCBucketEncoding::k16B_3Entries;
  params.page_size = 512;
  const Geometry geo = params.ToGeometry();

  // 1. End-to-end RunStream comparison of Recall / Precision / ARE
  WorkloadConfig wcfg;
  wcfg.total_commands = 20000;
  wcfg.universe_size = 5000;
  wcfg.zipf_alpha = 1.0;
  wcfg.item_len = 13;
  wcfg.workload_seed = 42;
  ZipfCommandStream stream(wcfg);

  RunOptions opts;
  opts.collect_latency = false;
  auto res_m1 = RunStream<CuckooCounter, BucketPageLayout, HeapBlobLayout, false>(
      "CC_M1_REF", stream, geo, params, BucketPageLayout{512}, HeapBlobLayout{}, /*seed=*/42, opts);
  stream.Reset();
  auto res_hf = RunStream<CuckooCounter, BucketPageLayout, HeapFixedLayout, false>(
      "CC_HF_TEST", stream, geo, params, BucketPageLayout{512}, HeapFixedLayout{8}, /*seed=*/42, opts);

  CHECK(res_m1.accuracy.recall == res_hf.accuracy.recall, "CC Heap-Fixed recall must match M1");
  CHECK(res_m1.accuracy.precision == res_hf.accuracy.precision, "CC Heap-Fixed precision must match M1");
  CHECK(res_m1.accuracy.are == res_hf.accuracy.are, "CC Heap-Fixed ARE must match M1");

  // 2. Command-by-command comparison of ADD expelled / QUERY / COUNT / LIST outputs
  WorkloadConfig trace_cfg = wcfg;
  trace_cfg.total_commands = 5000;
  ZipfCommandStream trace_stream(trace_cfg);

  KvrocksKV kv_m1("cc_eq_m1", /*version=*/1);
  KvrocksKV kv_hf("cc_eq_hf", /*version=*/1);
  Rng rng_m1(42);
  Rng rng_hf(42);

  TopKCommand cmd;
  uint64_t replace_count = 0;
  uint64_t non_empty_list_cmds = 0;
  while (trace_stream.Next(&cmd)) {
    CommandReply rep_m1;
    CommandReply rep_hf;
    {
      TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false> store(
          &kv_m1, geo, BucketPageLayout{512}, HeapBlobLayout{});
      CuckooCounter algo(&store, params, &rng_m1);
      CHECK(ExecuteTopK(cmd, kv_m1, store, algo, &rep_m1).ok(), "ExecuteTopK CC M1");
    }
    {
      TopKStore<KvrocksKV, BucketPageLayout, HeapFixedLayout, false> store(
          &kv_hf, geo, BucketPageLayout{512}, HeapFixedLayout{8});
      CuckooCounter algo(&store, params, &rng_hf);
      CHECK(ExecuteTopK(cmd, kv_hf, store, algo, &rep_hf).ok(), "ExecuteTopK CC HF");
    }
    CHECK(rep_m1.expelled == rep_hf.expelled, "CC ADD expelled must match M1");
    CHECK(rep_m1.query_results == rep_hf.query_results, "CC QUERY result must match M1");
    CHECK(rep_m1.count_results == rep_hf.count_results, "CC COUNT result must match M1");
    CHECK(rep_m1.list_results == rep_hf.list_results, "CC LIST result must match M1");
    for (const auto &e : rep_hf.expelled) {
      if (e.has_value()) ++replace_count;
    }
    if (cmd.type == CommandType::kList && !rep_hf.list_results.empty()) {
      ++non_empty_list_cmds;
    }
  }
  CHECK(replace_count > 0, "CC equivalence trace must cover replacements (R > 0)");
  CHECK(kv_hf.stats().get_count - kv_m1.stats().get_count == replace_count,
        "CC Heap-Fixed extra Gets must equal replacement count R (guide 7.4)");
  CHECK(kv_hf.stats().multiget_calls - kv_m1.stats().multiget_calls == non_empty_list_cmds,
        "CC Heap-Fixed extra MultiGet calls must equal non-empty LIST count (guide 7.4)");

  std::cout << "[CC Equivalence 20k RunStream]\n"
            << "  M1 : recall=" << res_m1.accuracy.recall
            << " precision=" << res_m1.accuracy.precision
            << " are=" << res_m1.accuracy.are
            << " gets=" << res_m1.kv_stats.get_count
            << " mget_calls=" << res_m1.kv_stats.multiget_calls
            << " mget_keys=" << res_m1.kv_stats.multiget_keys
            << " puts=" << res_m1.kv_stats.put_count
            << " deletes=" << res_m1.kv_stats.delete_count
            << " write_bytes=" << res_m1.kv_stats.write_bytes << "\n"
            << "  HF : recall=" << res_hf.accuracy.recall
            << " precision=" << res_hf.accuracy.precision
            << " are=" << res_hf.accuracy.are
            << " gets=" << res_hf.kv_stats.get_count
            << " mget_calls=" << res_hf.kv_stats.multiget_calls
            << " mget_keys=" << res_hf.kv_stats.multiget_keys
            << " puts=" << res_hf.kv_stats.put_count
            << " deletes=" << res_hf.kv_stats.delete_count
            << " write_bytes=" << res_hf.kv_stats.write_bytes << "\n"
            << "[CC Equivalence 5k Trace] replacements(R)=" << replace_count
            << " non_empty_list_cmds=" << non_empty_list_cmds
            << " M1_gets=" << kv_m1.stats().get_count
            << " HF_gets=" << kv_hf.stats().get_count
            << " M1_puts=" << kv_m1.stats().put_count
            << " HF_puts=" << kv_hf.stats().put_count
            << " M1_mget_calls=" << kv_m1.stats().multiget_calls
            << " HF_mget_calls=" << kv_hf.stats().multiget_calls << "\n";
}

/**
 * @brief Equivalence check between HK Heap-Fixed (H10) and Heap-Blob (H1) on LIST, Recall, Precision, and ARE.
 */
void TestHeavyKeeperHeapFixedEquivalence() {
  HKParams params;
  params.k = 50;
  params.width = 1170;
  params.depth = 7;
  params.decay = 0.9;
  params.page_size = 512;
  const Geometry geo = params.ToGeometry();

  // 1. End-to-end RunStream comparison of Recall / Precision / ARE
  WorkloadConfig wcfg;
  wcfg.total_commands = 20000;
  wcfg.universe_size = 5000;
  wcfg.zipf_alpha = 1.0;
  wcfg.item_len = 13;
  wcfg.workload_seed = 42;
  ZipfCommandStream stream(wcfg);

  RunOptions opts;
  opts.collect_latency = false;
  auto res_h1 = RunStream<HeavyKeeper, BucketPageLayout, HeapBlobLayout, false>(
      "HK_H1_REF", stream, geo, params, BucketPageLayout{512}, HeapBlobLayout{}, /*seed=*/42, opts);
  stream.Reset();
  auto res_hf = RunStream<HeavyKeeper, BucketPageLayout, HeapFixedLayout, false>(
      "HK_HF_TEST", stream, geo, params, BucketPageLayout{512}, HeapFixedLayout{4}, /*seed=*/42, opts);

  CHECK(res_h1.accuracy.recall == res_hf.accuracy.recall, "HK Heap-Fixed recall must match H1");
  CHECK(res_h1.accuracy.precision == res_hf.accuracy.precision, "HK Heap-Fixed precision must match H1");
  CHECK(res_h1.accuracy.are == res_hf.accuracy.are, "HK Heap-Fixed ARE must match H1");

  // 2. Command-by-command comparison of ADD expelled / QUERY / COUNT / LIST outputs
  WorkloadConfig trace_cfg = wcfg;
  trace_cfg.total_commands = 5000;
  ZipfCommandStream trace_stream(trace_cfg);

  KvrocksKV kv_h1("hk_eq_h1", /*version=*/1);
  KvrocksKV kv_hf("hk_eq_hf", /*version=*/1);
  Rng rng_h1(42);
  Rng rng_hf(42);

  TopKCommand cmd;
  uint64_t replace_count = 0;
  uint64_t non_empty_list_cmds = 0;
  while (trace_stream.Next(&cmd)) {
    CommandReply rep_h1;
    CommandReply rep_hf;
    {
      TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false> store(
          &kv_h1, geo, BucketPageLayout{512}, HeapBlobLayout{});
      HeavyKeeper algo(&store, params, &rng_h1);
      CHECK(ExecuteTopK(cmd, kv_h1, store, algo, &rep_h1).ok(), "ExecuteTopK HK H1");
    }
    {
      TopKStore<KvrocksKV, BucketPageLayout, HeapFixedLayout, false> store(
          &kv_hf, geo, BucketPageLayout{512}, HeapFixedLayout{4});
      HeavyKeeper algo(&store, params, &rng_hf);
      CHECK(ExecuteTopK(cmd, kv_hf, store, algo, &rep_hf).ok(), "ExecuteTopK HK HF");
    }
    CHECK(rep_h1.expelled == rep_hf.expelled, "HK ADD expelled must match H1");
    CHECK(rep_h1.query_results == rep_hf.query_results, "HK QUERY result must match H1");
    CHECK(rep_h1.count_results == rep_hf.count_results, "HK COUNT result must match H1");
    CHECK(rep_h1.list_results == rep_hf.list_results, "HK LIST result must match H1");
    for (const auto &e : rep_hf.expelled) {
      if (e.has_value()) ++replace_count;
    }
    if (cmd.type == CommandType::kList && !rep_hf.list_results.empty()) {
      ++non_empty_list_cmds;
    }
  }
  CHECK(replace_count > 0, "HK equivalence trace must cover replacements (R > 0)");
  CHECK(kv_hf.stats().get_count - kv_h1.stats().get_count == replace_count,
        "HK Heap-Fixed extra Gets must equal replacement count R (guide 7.4)");
  CHECK(kv_hf.stats().put_count - kv_h1.stats().put_count == params.k + replace_count,
        "HK Heap-Fixed extra Puts must equal initial fills (k) + replacement count R (guide 7.4)");
  CHECK(kv_hf.stats().multiget_calls - kv_h1.stats().multiget_calls == non_empty_list_cmds,
        "HK Heap-Fixed extra MultiGet calls must equal non-empty LIST count (guide 7.4)");

  std::cout << "[HK Equivalence 20k RunStream]\n"
            << "  H1 : recall=" << res_h1.accuracy.recall
            << " precision=" << res_h1.accuracy.precision
            << " are=" << res_h1.accuracy.are
            << " gets=" << res_h1.kv_stats.get_count
            << " mget_calls=" << res_h1.kv_stats.multiget_calls
            << " mget_keys=" << res_h1.kv_stats.multiget_keys
            << " puts=" << res_h1.kv_stats.put_count
            << " deletes=" << res_h1.kv_stats.delete_count
            << " write_bytes=" << res_h1.kv_stats.write_bytes << "\n"
            << "  HF : recall=" << res_hf.accuracy.recall
            << " precision=" << res_hf.accuracy.precision
            << " are=" << res_hf.accuracy.are
            << " gets=" << res_hf.kv_stats.get_count
            << " mget_calls=" << res_hf.kv_stats.multiget_calls
            << " mget_keys=" << res_hf.kv_stats.multiget_keys
            << " puts=" << res_hf.kv_stats.put_count
            << " deletes=" << res_hf.kv_stats.delete_count
            << " write_bytes=" << res_hf.kv_stats.write_bytes << "\n"
            << "[HK Equivalence 5k Trace] replacements(R)=" << replace_count
            << " non_empty_list_cmds=" << non_empty_list_cmds
            << " H1_gets=" << kv_h1.stats().get_count
            << " HF_gets=" << kv_hf.stats().get_count
            << " H1_puts=" << kv_h1.stats().put_count
            << " HF_puts=" << kv_hf.stats().put_count
            << " H1_mget_calls=" << kv_h1.stats().multiget_calls
            << " HF_mget_calls=" << kv_hf.stats().multiget_calls << "\n";
}

}  // namespace

int main() {
  TestWriteUpdateSwapReplaceClear();
  TestReadAllSlotItems();
  TestHeapMetaCorruption();
  TestOneMiBLimit();
  TestCuckooCounterHeapFixedEquivalence();
  TestHeavyKeeperHeapFixedEquivalence();
  std::cout << "Stage 4 Heap-Fixed tests: ALL 10 CASES + CC & HK EQUIVALENCE PASSED\n";
  return 0;
}
