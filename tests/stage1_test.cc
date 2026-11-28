/**
 * @file stage1_test.cc
 * @brief Stage 1 shared-infrastructure unit tests: Heap-Blob, Heap-Slot, secondary index, Zipf stream, Oracle, and page utilization.
 */
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

#include "common/kv_adapter.h"
#include "common/layouts.h"
#include "common/topk_store.h"
#include "common/trace_runner.h"

namespace {

using namespace topk_sim;

#ifdef TOPK_SIM_DEBUG
bool g_debug_mode = true;
#else
bool g_debug_mode = false;
#endif

void DebugLogKV(const char *tag, const KvrocksKV &kv) {
  if (!g_debug_mode) return;
  const auto &st = kv.stats();
  std::cout << "  [DEBUG] " << tag
            << " | get=" << st.get_count
            << " mget_calls=" << st.multiget_calls
            << " put=" << st.put_count
            << " del=" << st.delete_count
            << " write_bytes=" << st.write_bytes
            << " snapshot_keys=" << kv.snapshot().size() << "\n";
}

#define CHECK(cond, msg)                                                                  \
  do {                                                                                    \
    if (!(cond)) {                                                                        \
      std::cerr << "[FAIL] " << __func__ << ":" << __LINE__ << " -> " << (msg) << "\n";  \
      std::exit(1);                                                                       \
    }                                                                                     \
  } while (0)

/**
 * @brief Test Heap-Blob: packed write-back, single-Get read, no-op write suppression, full-clear Delete.
 */
void TestHeapBlob() {
  KvrocksKV kv("test_heap_blob", /*version=*/1);
  const Geometry geo{/*total_cells=*/64, /*cell_bytes=*/8, /*page_size=*/512};

  // Command 1: write 3 variable-length slots -> 1 Put
  // Write path via WriteSlot + FlushTo
  {
    TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false> store(
        &kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
    CHECK(store.WriteSlot(0, "alpha").ok(), "write slot 0");
    CHECK(store.WriteSlot(1, "beta_longer_item").ok(), "write slot 1");
    CHECK(store.WriteSlot(2, "g").ok(), "write slot 2");

    auto batch = kv.NewBatch();
    CHECK(store.FlushTo(batch).ok(), "flush heap blob");
    CHECK(kv.Write(batch).ok(), "commit heap blob");
    CHECK(kv.stats().put_count == 1, "Heap-Blob should emit exactly 1 Put");
    DebugLogKV("HeapBlob after write 3 slots", kv);
  }

  // Command 2: new per-command store reading 3 slots triggers 1 Get; writing identical values triggers 0 Puts
  {
    uint64_t gets_before = kv.stats().get_count;
    uint64_t puts_before = kv.stats().put_count;
    TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false> store(
        &kv, geo, BucketPageLayout{512}, HeapBlobLayout{});

    std::string s0, s1, s2, s5;
    CHECK(store.ReadSlot(0, &s0).ok() && s0 == "alpha", "read slot 0");
    CHECK(store.ReadSlot(1, &s1).ok() && s1 == "beta_longer_item", "read slot 1");
    CHECK(store.ReadSlot(2, &s2).ok() && s2 == "g", "read slot 2");
    CHECK(store.ReadSlot(5, &s5).ok() && s5.empty(), "out-of-range slot should be empty");
    CHECK(kv.stats().get_count - gets_before == 1, "Heap-Blob should load all slots in 1 Get");

    CHECK(store.WriteSlot(1, "beta_longer_item").ok(), "write identical slot 1");
    auto batch = kv.NewBatch();
    CHECK(store.FlushTo(batch).ok(), "flush clean heap blob");
    CHECK(kv.Write(batch).ok(), "commit clean heap blob");
    CHECK(kv.stats().put_count == puts_before, "identical write must not dirty Heap-Blob");
    DebugLogKV("HeapBlob after read + clean write", kv);
  }

  // Command 3: clear all slots -> 1 Delete for existing record
  {
    TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false> store(
        &kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
    CHECK(store.WriteSlot(0, "").ok(), "clear slot 0");
    CHECK(store.WriteSlot(1, "").ok(), "clear slot 1");
    CHECK(store.WriteSlot(2, "").ok(), "clear slot 2");

    auto batch = kv.NewBatch();
    CHECK(store.FlushTo(batch).ok(), "flush empty heap blob");
    CHECK(kv.Write(batch).ok(), "commit empty heap blob");
    CHECK(kv.stats().delete_count == 1, "clearing existing Heap-Blob must emit 1 Delete");
    CHECK(kv.snapshot().empty(), "snapshot should be empty after Delete");
    DebugLogKV("HeapBlob after clear all", kv);
  }
}

/**
 * @brief Test Heap-Slot: per-slot storage, dirty-only writes, Delete on clearing an existing slot.
 */
void TestHeapSlot() {
  KvrocksKV kv("test_heap_slot", /*version=*/1);
  const Geometry geo{/*total_cells=*/64, /*cell_bytes=*/8, /*page_size=*/512};

  // Command 1: write 3 slots -> 3 Puts
  {
    TopKStore<KvrocksKV, BucketPageLayout, HeapSlotLayout, false> store(
        &kv, geo, BucketPageLayout{512}, HeapSlotLayout{});
    CHECK(store.WriteSlot(0, "slot_0").ok(), "write slot 0");
    CHECK(store.WriteSlot(1, "slot_1").ok(), "write slot 1");
    CHECK(store.WriteSlot(2, "slot_2").ok(), "write slot 2");

    auto batch = kv.NewBatch();
    CHECK(store.FlushTo(batch).ok(), "flush 3 slots");
    CHECK(kv.Write(batch).ok(), "commit 3 slots");
    CHECK(kv.stats().put_count == 3, "Heap-Slot should emit 3 Puts");
  }

  // Command 2: read 3 slots, modify only slot 1 -> 1 new Put
  {
    uint64_t puts_before = kv.stats().put_count;
    TopKStore<KvrocksKV, BucketPageLayout, HeapSlotLayout, false> store(
        &kv, geo, BucketPageLayout{512}, HeapSlotLayout{});
    std::string s0, s1, s2;
    CHECK(store.ReadSlot(0, &s0).ok() && s0 == "slot_0", "read slot 0");
    CHECK(store.ReadSlot(1, &s1).ok() && s1 == "slot_1", "read slot 1");
    CHECK(store.ReadSlot(2, &s2).ok() && s2 == "slot_2", "read slot 2");

    CHECK(store.WriteSlot(0, "slot_0").ok(), "no-op write slot 0");
    CHECK(store.WriteSlot(1, "slot_1_updated").ok(), "update slot 1");

    auto batch = kv.NewBatch();
    CHECK(store.FlushTo(batch).ok(), "flush dirty slot 1");
    CHECK(kv.Write(batch).ok(), "commit dirty slot 1");
    CHECK(kv.stats().put_count - puts_before == 1, "only modified slot should be written");
    DebugLogKV("HeapSlot after update slot 1", kv);
  }

  // Command 3: clear existing slot 2 -> 1 Delete, subsequent read empty
  {
    TopKStore<KvrocksKV, BucketPageLayout, HeapSlotLayout, false> store(
        &kv, geo, BucketPageLayout{512}, HeapSlotLayout{});
    CHECK(store.WriteSlot(2, "").ok(), "clear slot 2");
    auto batch = kv.NewBatch();
    CHECK(store.FlushTo(batch).ok(), "flush cleared slot 2");
    CHECK(kv.Write(batch).ok(), "commit cleared slot 2");
    CHECK(kv.stats().delete_count == 1, "clearing existing slot must emit 1 Delete");
    DebugLogKV("HeapSlot after delete slot 2", kv);
  }

  // Dead Code
  {
    TopKStore<KvrocksKV, BucketPageLayout, HeapSlotLayout, false> store(
        &kv, geo, BucketPageLayout{512}, HeapSlotLayout{});
    std::string s1, s2;
    CHECK(store.ReadSlot(1, &s1).ok() && s1 == "slot_1_updated", "verify updated slot 1");
    CHECK(store.ReadSlot(2, &s2).ok() && s2.empty(), "verify deleted slot 2");
  }
}

/**
 * @brief Test Heap secondary index ('I' + item => 4 B slot_index): write, lookup, update, and direct delete without prior read.
 * Key: 'I' + item, Value: 4 B slot_index.
 */
void TestHeapIndex() {
  KvrocksKV kv("test_heap_index", /*version=*/1);
  const Geometry geo{/*total_cells=*/64, /*cell_bytes=*/8, /*page_size=*/512};

  // Command 1: write slot 3 and its secondary index
  {
    TopKStore<KvrocksKV, BucketPageLayout, HeapSlotLayout, true> store(
        &kv, geo, BucketPageLayout{512}, HeapSlotLayout{});
    CHECK(store.WriteSlot(3, "hot_item").ok(), "write slot 3");
    CHECK(store.WriteIndex("hot_item", 3).ok(), "write index for hot_item");

    auto batch = kv.NewBatch();
    CHECK(store.FlushTo(batch).ok(), "flush slot + index");
    CHECK(kv.Write(batch).ok(), "commit slot + index");
    CHECK(kv.stats().put_count == 2, "slot + index should emit 2 Puts");
  }

  // Command 2: look up index across commands and update slot index
  {
    TopKStore<KvrocksKV, BucketPageLayout, HeapSlotLayout, true> store(
        &kv, geo, BucketPageLayout{512}, HeapSlotLayout{});
    std::optional<uint32_t> slot;
    CHECK(store.ReadIndex("hot_item", &slot).ok() && slot.has_value() && *slot == 3,
          "ReadIndex should find slot 3");
    CHECK(store.ReadIndex("missing_item", &slot).ok() && !slot.has_value(),
          "ReadIndex for missing item should be nullopt");

    CHECK(store.WriteIndex("hot_item", 1).ok(), "update index to slot 1");
    auto batch = kv.NewBatch();
    CHECK(store.FlushTo(batch).ok(), "flush updated index");
    CHECK(kv.Write(batch).ok(), "commit updated index");
  }

  // Command 3: verify update and call DeleteIndex without prior ReadIndex (simulating eviction)
  {
    TopKStore<KvrocksKV, BucketPageLayout, HeapSlotLayout, true> store(
        &kv, geo, BucketPageLayout{512}, HeapSlotLayout{});
    std::optional<uint32_t> slot;
    CHECK(store.ReadIndex("hot_item", &slot).ok() && slot.has_value() && *slot == 1,
          "ReadIndex should see updated slot 1");
  }

  // Verify DeleteIndex does not require a prior ReadIndex
  {
    TopKStore<KvrocksKV, BucketPageLayout, HeapSlotLayout, true> store(
        &kv, geo, BucketPageLayout{512}, HeapSlotLayout{});
    CHECK(store.DeleteIndex("hot_item").ok(), "delete index directly");
    auto batch = kv.NewBatch();
    CHECK(store.FlushTo(batch).ok(), "flush deleted index");
    CHECK(kv.Write(batch).ok(), "commit deleted index");
    CHECK(kv.stats().delete_count == 1, "DeleteIndex must emit 1 Delete");
    DebugLogKV("HeapIndex after DeleteIndex", kv);
  }

  // Command 4: subsequent lookup returns empty
  {
    TopKStore<KvrocksKV, BucketPageLayout, HeapSlotLayout, true> store(
        &kv, geo, BucketPageLayout{512}, HeapSlotLayout{});
    std::optional<uint32_t> slot;
    CHECK(store.ReadIndex("hot_item", &slot).ok() && !slot.has_value(),
          "deleted index should return nullopt");
  }
}

/**
 * @brief Test streaming ZipfCommandStream reproducibility and ExactTopKOracle metric calculation.
 */
void TestZipfStreamAndOracle() {
  WorkloadConfig cfg;
  cfg.total_commands = 2000;
  cfg.universe_size = 500;
  cfg.zipf_alpha = 1.0;
  cfg.item_len = 13;
  cfg.workload_seed = 42;

  ZipfCommandStream stream(cfg); // Commands are generated deterministically from cfg
  std::vector<TopKCommand> run1;
  TopKCommand cmd;
  while (stream.Next(&cmd)) {
    run1.push_back(cmd);
  }
  
  // Verify command stream covers the configured length
  CHECK(run1.size() == cfg.total_commands + 2, "expected RESERVE + N main + final LIST");
  CHECK(run1.front().type == CommandType::kReserve, "first command must be RESERVE");
  CHECK(run1.back().type == CommandType::kList, "last command must be LIST");

  // Verify replay after Reset is identical and fixed-length items match
  stream.Reset();
  size_t idx = 0;
  while (stream.Next(&cmd)) {
    CHECK(idx < run1.size(), "run2 length overflow");
    CHECK(cmd.type == run1[idx].type, "command type mismatch on replay");
    CHECK(cmd.items == run1[idx].items, "command items mismatch on replay");
    CHECK(cmd.increments == run1[idx].increments, "command increments mismatch on replay");
    for (const auto &item : cmd.items) {
      CHECK(item.size() >= cfg.item_len, "item length should be at least cfg.item_len");
    }
    ++idx;
  }
  CHECK(idx == run1.size(), "run2 length mismatch");

  // Verify ExactTopKOracle manually: true counts a=10, b=5, c=2, d=1 -> top-2 is {a, b}
  ExactTopKOracle oracle;
  oracle.Observe(TopKCommand{CommandType::kIncrBy, {"a", "b", "c", "d"}, {10, 5, 2, 1}});
  // Predicted {(a, 12), (c, 2)}: 1/2 hit -> Recall=0.5, Precision=0.5, ARE=(|12-10|/10 + |2-2|/2)/2 = 0.1
  auto metrics = oracle.Evaluate(/*k=*/2, {{"a", 12}, {"c", 2}});
  CHECK(std::abs(metrics.recall - 0.5) < 1e-9, "recall should be 0.5");
  CHECK(std::abs(metrics.precision - 0.5) < 1e-9, "precision should be 0.5");
  CHECK(std::abs(metrics.are - 0.1) < 1e-9, "ARE should be 0.1");
  if (g_debug_mode) {
    std::cout << "  [DEBUG] ZipfStream cmds=" << run1.size()
              << " | Oracle recall=" << metrics.recall
              << " precision=" << metrics.precision
              << " are=" << metrics.are << "\n";
  }
}

/**
 * @brief Test page utilization collection (empty DB, sparse page, full page, ignoring non-'B' records).
 */
void TestBucketPageUtil() {
  constexpr uint32_t kCellBytes = 16;
  constexpr size_t kPageBytes = 512;
  constexpr size_t kBucketsPerPage = kPageBytes / kCellBytes;  // 32

  // 1. Empty DB: 0 'B' records (non-'B' records ignored)
  {
    KvrocksKV kv("test_page_util_empty", /*version=*/1);
    auto batch = kv.NewBatch();
    CHECK(kv.Put(batch, "H_meta", std::string(32, '\x01')).ok(), "put non-B record");
    CHECK(kv.Write(batch).ok(), "commit non-B record");

    SpaceMetricsSnapshot space;
    kv.AccumulateBucketUtil(kCellBytes, &space);
    CHECK(space.has_bucket_util, "empty db should still set has_bucket_util=true");
    CHECK(space.allocated_bucket_pages == 0, "empty db allocated_bucket_pages should be 0");
    CHECK(space.nonempty_buckets == 0, "empty db nonempty_buckets should be 0");
    CHECK(space.allocated_bucket_value_bytes == 0, "empty db value bytes should be 0");
    CHECK(space.allocated_bucket_kv_bytes == 0, "empty db kv bytes should be 0");

    StorageMetrics sm;
    runner_detail::PopulatePhysicalMetrics({}, {}, space, 0, 0, &sm, kCellBytes);
    CHECK(sm.has_bucket_util, "StorageMetrics.has_bucket_util should be true");
    CHECK(sm.allocated_bucket_pages == 0, "sm.allocated_bucket_pages should be 0");
    CHECK(sm.nonempty_buckets == 0, "sm.nonempty_buckets should be 0");
    CHECK(!std::isfinite(sm.bucket_page_util), "empty db bucket_page_util should be NaN (NA in CSV)");
    CHECK(!std::isfinite(sm.bucket_payload_ratio), "empty db bucket_payload_ratio should be NaN (NA in CSV)");
  }

  // 2. Sparse page: 1 page of 512 B (cell_bytes = 16, 32 buckets), only 2 buckets non-zero
  {
    const std::string ns_key = "test_page_util_sparse";
    KvrocksKV kv(ns_key, /*version=*/1);
    std::string page(kPageBytes, '\0');
    page[0] = '\x01';              // Bucket 0 non-zero
    page[5 * kCellBytes + 15] = '\x7F';  // Bucket 5 non-zero
    const std::string subkey = BucketPageLayout{512}.SubKey(0);
    auto batch = kv.NewBatch();
    CHECK(kv.Put(batch, subkey, page).ok(), "put sparse page");
    CHECK(kv.Write(batch).ok(), "commit sparse page");

    SpaceMetricsSnapshot space;
    kv.AccumulateBucketUtil(kCellBytes, &space);
    CHECK(space.has_bucket_util, "sparse page has_bucket_util should be true");
    CHECK(space.allocated_bucket_pages == 1, "sparse page allocated_bucket_pages should be 1");
    CHECK(space.nonempty_buckets == 2, "sparse page nonempty_buckets should be 2");

    StorageMetrics sm;
    runner_detail::PopulatePhysicalMetrics({}, {}, space, 0, 0, &sm, kCellBytes);
    CHECK(sm.has_bucket_util, "sm.has_bucket_util should be true");
    CHECK(sm.allocated_bucket_pages == 1, "sm.allocated_bucket_pages should be 1");
    CHECK(sm.nonempty_buckets == 2, "sm.nonempty_buckets should be 2");
    CHECK(std::abs(sm.bucket_page_util - (32.0 / 512.0)) < 1e-9,
          "sparse page bucket_page_util should be 32.0 / 512.0");
    const uint64_t sparse_key_len =
        kRocksDBInternalKeyFixedOverhead + ns_key.size() + subkey.size();
    const double expected_sparse_payload =
        32.0 / (512.0 + static_cast<double>(sparse_key_len));
    CHECK(std::abs(sm.bucket_payload_ratio - expected_sparse_payload) < 1e-9,
          "sparse page bucket_payload_ratio mismatch");
  }

  // 3. Full page: all 32 buckets non-zero
  {
    const std::string ns_key = "test_page_util_full";
    KvrocksKV kv(ns_key, /*version=*/1);
    std::string page(kPageBytes, '\0');
    for (size_t i = 0; i < kBucketsPerPage; ++i) {
      page[i * kCellBytes] = static_cast<char>(1 + (i % 127));
    }
    const std::string subkey = BucketPageLayout{512}.SubKey(0);
    const uint64_t internal_key_len =
        kRocksDBInternalKeyFixedOverhead + ns_key.size() + subkey.size();
    auto batch = kv.NewBatch();
    CHECK(kv.Put(batch, subkey, page).ok(), "put full page");
    CHECK(kv.Write(batch).ok(), "commit full page");

    SpaceMetricsSnapshot space;
    kv.AccumulateBucketUtil(kCellBytes, &space);
    StorageMetrics sm;
    runner_detail::PopulatePhysicalMetrics({}, {}, space, 0, 0, &sm, kCellBytes);
    CHECK(sm.has_bucket_util, "full page has_bucket_util should be true");
    CHECK(sm.allocated_bucket_pages == 1, "full page allocated_bucket_pages should be 1");
    CHECK(sm.nonempty_buckets == kBucketsPerPage, "full page nonempty_buckets should be 32");
    CHECK(std::abs(sm.bucket_page_util - 1.0) < 1e-9, "full page bucket_page_util should be 1.0");
    const double expected_payload_ratio =
        512.0 / (512.0 + static_cast<double>(internal_key_len));
    CHECK(std::abs(sm.bucket_payload_ratio - expected_payload_ratio) < 1e-9,
          "full page bucket_payload_ratio mismatch");
  }
}

}  // namespace

int main(int argc, char **argv) {
  for (int i = 1; i < argc; ++i) {
    if (std::string(argv[i]) == "--debug") {
      g_debug_mode = true;
    }
  }
  TestHeapBlob();
  TestHeapSlot();
  TestHeapIndex();
  TestZipfStreamAndOracle();
  TestBucketPageUtil();
  std::cout << "Stage 1 self-tests: ALL 5 PASSED (HeapBlob, HeapSlot, HeapIndex, ZipfStream/Oracle, BucketPageUtil)\n";
  return 0;
}
