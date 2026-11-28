/**
 * @file stage1_test.cc
 * @brief 阶段 1 公共底座自测（非算法验证）：验证 Heap-Blob、Heap-Slot、Index 二级索引与流式 Zipf/Oracle。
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
 * @brief 测试 Heap-Blob：多变长槽打包写回、单次 Get 读全榜、无变化不标脏、全清空转 Delete。
 */
void TestHeapBlob() {
  KvrocksKV kv("test_heap_blob", /*version=*/1);
  const Geometry geo{/*total_cells=*/64, /*cell_bytes=*/8, /*page_size=*/512};

  // 命令 1：写入 3 个变长槽，应只产生 1 条 Put
  // 写入操作：通过WriteSlot方法 + FlushTo方法配合实现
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

  // 命令 2：新建命令级 store，读 3 个槽只应触发 1 次 Get，且写相同值不产生 Put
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

  // 命令 3：清空全部槽，已有记录变为全空应转为 1 次 Delete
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
 * @brief 测试 Heap-Slot：按槽独立存储、只写脏槽、清空已有槽转 Delete。
 */
void TestHeapSlot() {
  KvrocksKV kv("test_heap_slot", /*version=*/1);
  const Geometry geo{/*total_cells=*/64, /*cell_bytes=*/8, /*page_size=*/512};

  // 命令 1：写入 3 个槽 -> 3 次 Put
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

  // 命令 2：读 3 个槽，仅改 slot 1 -> 只应新增 1 次 Put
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

  // 命令 3：清空已有 slot 2 -> 1 次 Delete，再读为空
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
 * @brief 测试 Heap 二级索引（'I' + item => 4 B slot_index）：写入、点查、更新与无前置读直接删除。
 * 这里的 K: 'I' + item（比如Ifp_conduct0 V: slot_index)
 */
void TestHeapIndex() {
  KvrocksKV kv("test_heap_index", /*version=*/1);
  const Geometry geo{/*total_cells=*/64, /*cell_bytes=*/8, /*page_size=*/512};

  // 命令 1：写入槽 3 与对应索引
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

  // 命令 2：跨命令点查索引并更新槽位下标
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

  // 命令 3：确认更新生效，并在未先 ReadIndex 的情况下直接 DeleteIndex（模拟挤出旧元素）
  {
    TopKStore<KvrocksKV, BucketPageLayout, HeapSlotLayout, true> store(
        &kv, geo, BucketPageLayout{512}, HeapSlotLayout{});
    std::optional<uint32_t> slot;
    CHECK(store.ReadIndex("hot_item", &slot).ok() && slot.has_value() && *slot == 1,
          "ReadIndex should see updated slot 1");
  }

  // 命令 4: 确认DeleteIndex不需要先Read——即DeleteIndex自动挡触发load进内存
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

  // 命令 4：再次点查应为空
  {
    TopKStore<KvrocksKV, BucketPageLayout, HeapSlotLayout, true> store(
        &kv, geo, BucketPageLayout{512}, HeapSlotLayout{});
    std::optional<uint32_t> slot;
    CHECK(store.ReadIndex("hot_item", &slot).ok() && !slot.has_value(),
          "deleted index should return nullopt");
  }
}

/**
 * @brief 测试流式 ZipfCommandStream 可复现性与 ExactTopKOracle 指标计算准确性。
 */
void TestZipfStreamAndOracle() {
  WorkloadConfig cfg;
  cfg.total_commands = 2000;
  cfg.universe_size = 500;
  cfg.zipf_alpha = 1.0;
  cfg.item_len = 13;
  cfg.workload_seed = 42;

  ZipfCommandStream stream(cfg); // 在这就把命令生成好了
  std::vector<TopKCommand> run1;
  TopKCommand cmd;
  while (stream.Next(&cmd)) {
    run1.push_back(cmd);
  }
  
  // 这里的校验是在验证cmd在读入cfg时候是否完整读取
  CHECK(run1.size() == cfg.total_commands + 2, "expected RESERVE + N main + final LIST");
  CHECK(run1.front().type == CommandType::kReserve, "first command must be RESERVE");
  CHECK(run1.back().type == CommandType::kList, "last command must be LIST");

  // 验证 Reset 后回放逐条完全一致，且定长 item 符合预期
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

  // 验证 ExactTopKOracle 手算口径：真实频次 a=10, b=5, c=2, d=1，k=2 真实榜为 {a, b}
  ExactTopKOracle oracle;
  oracle.Observe(TopKCommand{CommandType::kIncrBy, {"a", "b", "c", "d"}, {10, 5, 2, 1}});
  // 预测榜为 (a, 12) 与 (c, 2)：命中 1/2，Recall=0.5，Precision=0.5，ARE=(|12-10|/10 + |2-2|/2)/2 = 0.1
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
 * @brief 测试 Page 利用率采集（空库、稀疏页、满页及非 'B' 记录忽略）。
 */
void TestBucketPageUtil() {
  constexpr uint32_t kCellBytes = 16;
  constexpr size_t kPageBytes = 512;
  constexpr size_t kBucketsPerPage = kPageBytes / kCellBytes;  // 32

  // 1. 空库：写 0 条 'B' 记录（可包含非 'B' 记录）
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

  // 2. 稀疏页：写 1 页 512 B（cell_bytes = 16，共 32 桶），仅 2 桶非全 0
  {
    const std::string ns_key = "test_page_util_sparse";
    KvrocksKV kv(ns_key, /*version=*/1);
    std::string page(kPageBytes, '\0');
    page[0] = '\x01';              // 桶 0 非全 0
    page[5 * kCellBytes + 15] = '\x7F';  // 桶 5 非全 0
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

  // 3. 满页：全部 32 桶非全 0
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
