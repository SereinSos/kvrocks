/**
 * @file stage3_hk_test.cc
 * @brief 阶段 3 HeavyKeeper 算法层验收测试：
 *   1. HKMetadata 往返与非法参数校验；
 *   2. 8 B Bucket 编码与冲突未衰减不标脏；
 *   3. k 槽最小堆不变量与 Index 同步维护；
 *   4. PR #3242 前置校准 C0（414 次 Get）；
 *   5. H1–H9 零副作用验收与 CC（M1–M9）横向对照输出。
 */
#include <cmath>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <limits>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

#include "cc/cc_metadata.h"
#include "cc/cuckoo_counter.h"
#include "common/kv_adapter.h"
#include "common/layouts.h"
#include "common/topk_store.h"
#include "common/trace_runner.h"
#include "hk/heavy_keeper.h"
#include "hk/hk_calibration.h"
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

/**
 * @brief 验收 1：HKMetadata 编解码往返一致与非法参数拦截。
 */
void TestMetadataEncodeDecode() {
  HKMetadata meta;
  meta.version = 0x0102030405060708ULL;
  meta.params.k = 100;
  meta.params.width = 1170;
  meta.params.depth = 7;
  meta.params.decay = 0.9;
  meta.params.page_size = 2048;

  std::string encoded;
  meta.Encode(&encoded);
  CHECK(encoded.size() == HKMetadata::kEncodedSize, "encoded metadata must be 32 bytes");

  HKMetadata decoded;
  CHECK(decoded.Decode(encoded).ok(), "decode valid metadata");
  CHECK(decoded.version == meta.version, "version round-trip");
  CHECK(decoded.params.k == meta.params.k, "k round-trip");
  CHECK(decoded.params.width == meta.params.width, "width round-trip");
  CHECK(decoded.params.depth == meta.params.depth, "depth round-trip");
  CHECK(decoded.params.decay == meta.params.decay, "decay round-trip");
  CHECK(decoded.params.page_size == meta.params.page_size, "page_size round-trip");

  // 截断字节应返回 Corruption
  HKMetadata bad;
  CHECK(bad.Decode(rocksdb::Slice(encoded.data(), encoded.size() - 1)).IsCorruption(),
        "truncated metadata must fail with Corruption");

  // 非法 decay（<= 0、> 1、NaN）应返回 Corruption
  for (double bad_decay : {0.0, -0.5, 1.01, std::numeric_limits<double>::quiet_NaN(),
                           std::numeric_limits<double>::infinity()}) {
    HKMetadata invalid = meta;
    invalid.params.decay = bad_decay;
    std::string raw;
    invalid.Encode(&raw);
    HKMetadata out;
    CHECK(out.Decode(raw).IsCorruption(), "invalid decay must return Corruption");
  }

  // 非法 k / width / depth / page_size
  {
    HKMetadata invalid = meta;
    invalid.params.k = 0;
    std::string raw;
    invalid.Encode(&raw);
    HKMetadata out;
    CHECK(out.Decode(raw).IsCorruption(), "k=0 must return Corruption");
  }
  {
    HKMetadata invalid = meta;
    invalid.params.page_size = kRocksDBDefaultBlockSize + 1;
    std::string raw;
    invalid.Encode(&raw);
    HKMetadata out;
    CHECK(out.Decode(raw).IsCorruption(), "page_size > 16384 must return Corruption");
  }
}

/**
 * @brief 验收 2：8 B Bucket 编解码往返一致，且冲突未触发衰减时 FlushTo 产出 0 次 Put。
 */
void TestBucketCodecAndNoDirtyOnNonDecay() {
  HKBucket orig{0xDEADBEEFU, 0x12345678U};
  uint8_t buf[8];
  EncodeHKBucket(orig, buf);
  HKBucket decoded = DecodeHKBucket(buf);
  CHECK(decoded == orig, "8 B bucket round-trip must be byte-exact");

  // 构造 width=1, depth=1, k=1, decay=0.5；先写入高计数元素 heavy(count=500)
  HKParams params;
  params.k = 1;
  params.width = 1;
  params.depth = 1;
  params.decay = 0.5;
  params.page_size = 512;

  KvrocksKV kv("test_hk_no_dirty", /*version=*/1);
  Rng rng(2026);
  const Geometry geo = params.ToGeometry();

  // 命令 1：写入 heavy 500 次，占据唯一 bucket 与唯一堆槽
  {
    TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false> store(
        &kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
    HeavyKeeper hk(&store, params, &rng);
    std::optional<std::string> expelled;
    CHECK(hk.IncrBy("heavy_item", 500, &expelled).ok(), "seed heavy_item");
    auto batch = kv.NewBatch();
    CHECK(store.FlushTo(batch).ok(), "flush seed");
    CHECK(kv.Write(batch).ok(), "write seed");
  }

  // 命令 2：写入不同指纹的冲突元素 collider，0.5^500 极小不会触发衰减 -> 0 次 Put
  const uint64_t puts_before = kv.stats().put_count;
  const uint64_t deletes_before = kv.stats().delete_count;
  {
    TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false> store(
        &kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
    HeavyKeeper hk(&store, params, &rng);
    std::optional<std::string> expelled;
    CHECK(hk.Add("collider_item", &expelled).ok(), "add colliding item");
    CHECK(!expelled.has_value(), "collider must not expel heavy_item");
    auto batch = kv.NewBatch();
    CHECK(store.FlushTo(batch).ok(), "flush non-decay collision");
    CHECK(kv.Write(batch).ok(), "write non-decay collision");
  }
  CHECK(kv.stats().put_count == puts_before,
        "non-decay collision must emit 0 Puts");
  CHECK(kv.stats().delete_count == deletes_before,
        "non-decay collision must emit 0 Deletes");
}

/**
 * @brief 验收 3：最小堆不变量与 Index 同步维护（未满入堆、已有更新、满堆挤出、SiftUp/SiftDown）。
 */
void TestMinHeapInvariantAndIndexSync() {
  HKParams params;
  params.k = 5;
  params.width = 256;
  params.depth = 4;
  params.decay = 0.9;
  params.page_size = 512;

  KvrocksKV kv("test_hk_heap_index", /*version=*/1);
  Rng rng(777);
  const Geometry geo = params.ToGeometry();
  std::unordered_set<std::string> seen_items;

  auto verify_heap_and_index = [&](uint32_t expected_size) {
    TopKStore<KvrocksKV, BucketPageLayout, HeapSlotLayout, true> store(
        &kv, geo, BucketPageLayout{512}, HeapSlotLayout{});

    std::vector<HKHeapEntry> entries;
    for (uint32_t i = 0; i < params.k; ++i) {
      std::string raw;
      CHECK(store.ReadSlot(i, &raw).ok(), "read heap slot");
      if (raw.empty()) break;
      HKHeapEntry e;
      CHECK(DecodeHKHeapSlot(raw, &e).ok(), "decode heap slot");
      entries.push_back(std::move(e));
    }
    CHECK(entries.size() == expected_size, "unexpected heap_size");

    // 校验最小堆不变量：parent.count <= child.count
    for (uint32_t i = 0; i < entries.size(); ++i) {
      uint32_t left = 2 * i + 1;
      uint32_t right = 2 * i + 2;
      if (left < entries.size()) {
        CHECK(entries[i].count <= entries[left].count, "min-heap left invariant violated");
      }
      if (right < entries.size()) {
        CHECK(entries[i].count <= entries[right].count, "min-heap right invariant violated");
      }
    }

    // 校验每个堆内元素的 ReadIndex(item) == 实际槽下标
    std::unordered_set<std::string> in_heap;
    for (uint32_t i = 0; i < entries.size(); ++i) {
      std::optional<uint32_t> slot;
      CHECK(store.ReadIndex(entries[i].item, &slot).ok(), "read index for in-heap item");
      CHECK(slot.has_value() && *slot == i, "index must match exact heap slot");
      in_heap.insert(entries[i].item);
    }

    // 校验已挤出或未入堆元素的 ReadIndex 为空
    for (const auto &item : seen_items) {
      if (in_heap.find(item) == in_heap.end()) {
        std::optional<uint32_t> slot;
        CHECK(store.ReadIndex(item, &slot).ok(), "read index for evicted item");
        CHECK(!slot.has_value(), "evicted item must have no index entry");
      }
    }
  };

  auto run_incr = [&](const std::string &item, uint32_t n) -> std::optional<std::string> {
    seen_items.insert(item);
    TopKStore<KvrocksKV, BucketPageLayout, HeapSlotLayout, true> store(
        &kv, geo, BucketPageLayout{512}, HeapSlotLayout{});
    HeavyKeeper hk(&store, params, &rng);
    std::optional<std::string> expelled;
    CHECK(hk.IncrBy(item, n, &expelled).ok(), "IncrBy failed");
    auto batch = kv.NewBatch();
    CHECK(store.FlushTo(batch).ok(), "FlushTo failed");
    CHECK(kv.Write(batch).ok(), "Write failed");
    return expelled;
  };

  // 1. 堆未满，递减计数插入触发多次 SiftUp
  CHECK(!run_incr("k1", 50).has_value(), "no expel when heap not full");
  verify_heap_and_index(1);
  CHECK(!run_incr("k2", 40).has_value(), "no expel");
  verify_heap_and_index(2);
  CHECK(!run_incr("k3", 30).has_value(), "no expel");
  verify_heap_and_index(3);
  CHECK(!run_incr("k4", 20).has_value(), "no expel");
  verify_heap_and_index(4);
  CHECK(!run_incr("k5", 10).has_value(), "no expel");
  verify_heap_and_index(5);

  // 2. 更新堆顶元素 k5(+100 -> 110)，触发 SiftDown
  CHECK(!run_incr("k5", 100).has_value(), "updating existing item must not expel");
  verify_heap_and_index(5);

  // 3. 满堆优化 I 验证（此时堆顶为 k4=20）：
  //    - max_count == top.count (20) 不挤出；
  //    - max_count > top.count + 1 (35) 不挤出；
  //    - max_count == top.count + 1 (21) 精确挤出 k4(20)。
  CHECK(!run_incr("k_eq", 20).has_value(), "opt I: max_count == heap_min must not expel");
  verify_heap_and_index(5);
  CHECK(!run_incr("k_jump", 35).has_value(), "opt I: max_count - heap_min > 1 must not expel");
  verify_heap_and_index(5);
  auto exp1 = run_incr("k6", 21);
  CHECK(exp1.has_value() && *exp1 == "k4", "opt I: k6(21) should expel k4(20)");
  verify_heap_and_index(5);

  // 4. 再次挤出堆顶（此时最小为 k6=21，k7(22) 满足 22 - 21 == 1 精确挤出 k6）
  auto exp2 = run_incr("k7", 22);
  CHECK(exp2.has_value() && *exp2 == "k6", "opt I: k7(22) should expel k6(21)");
  verify_heap_and_index(5);

  // 5. 校验 Query / Count / List 语义
  {
    TopKStore<KvrocksKV, BucketPageLayout, HeapSlotLayout, true> store(
        &kv, geo, BucketPageLayout{512}, HeapSlotLayout{});
    HeavyKeeper hk(&store, params, &rng);
    bool in_topk = false;
    CHECK(hk.Query("k5", &in_topk).ok() && in_topk, "k5 must be in topk");
    CHECK(hk.Query("k4", &in_topk).ok() && !in_topk, "evicted k4 must not be in topk");
    CHECK(hk.Query("k6", &in_topk).ok() && !in_topk, "evicted k6 must not be in topk");
    CHECK(hk.Query("k7", &in_topk).ok() && in_topk, "k7 must be in topk");

    uint32_t cnt = 0;
    CHECK(hk.Count("k5", &cnt).ok() && cnt >= 110, "Count(k5) must return heap count");

    std::vector<std::pair<std::string, uint32_t>> list;
    CHECK(hk.List(&list).ok(), "List failed");
    CHECK(list.size() == 5, "List must return 5 items");
    for (size_t i = 1; i < list.size(); ++i) {
      CHECK(list[i - 1].second >= list[i].second, "List must be sorted descending");
    }
  }
}

/**
 * @brief 验收 4（CA-2）：PR #3242 C0 前置校准必须命中 414 次 Get、18 次 Put，且逐字段内容完全一致。
 * 这基本上是个委托的东西
 */
void TestPr3242Calibration() {
  HKCalibrationReport report;
  auto s = RunPr3242Calibration(
      MakePr3242CalibrationTrace(), MakePr3242CalibrationParams(), /*seed=*/42, &report);
  CHECK(s.ok(), "RunPr3242Calibration returned error");
  CHECK(report.actual_gets == kPr3242ExpectedGetCount,
        "C0 actual_gets must equal 414");
  CHECK(report.actual_puts == kPr3242ExpectedAddPutCount,
        "C0 actual_puts must equal 18");
  CHECK(report.fields_matched,
        ("C0 field-by-field check failed: " + report.first_mismatch).c_str());
  CHECK(report.passed, "C0 calibration report must pass");
  std::cout << "[C0 Calibration] PASSED: actual_gets=" << report.actual_gets
            << " actual_puts=" << report.actual_puts
            << " fields_matched=1\n";
}

void PrintExperimentTable(const std::string &title,
                          const std::vector<ExperimentResult> &results) {
  std::cout << "\n=== " << title << " ===\n";
  std::cout << std::left << std::setw(6) << "Case"
            << std::right << std::setw(10) << "Gets"
            << std::setw(10) << "MGetCalls"
            << std::setw(10) << "MGetKeys"
            << std::setw(10) << "Puts"
            << std::setw(10) << "Deletes"
            << std::setw(14) << "WriteBytes"
            << std::setw(10) << "Recall"
            << std::setw(10) << "Prec"
            << std::setw(10) << "ARE" << "\n";
  for (const auto &r : results) {
    std::cout << std::left << std::setw(6) << r.case_id
              << std::right << std::setw(10) << r.kv_stats.get_count
              << std::setw(10) << r.kv_stats.multiget_calls
              << std::setw(10) << r.kv_stats.multiget_keys
              << std::setw(10) << r.kv_stats.put_count
              << std::setw(10) << r.kv_stats.delete_count
              << std::setw(14) << r.kv_stats.write_bytes
              << std::fixed << std::setprecision(4)
              << std::setw(10) << r.accuracy.recall
              << std::setw(10) << r.accuracy.precision
              << std::setw(10) << r.accuracy.are << "\n";
  }
}

/**
 * @brief 验收 5：10 万条 Zipf 流与 64 KiB 预算下 H1–H9 零副作用验收及与 CC M1–M9 横向对照。
 */
void TestH1ToH9ZeroSideEffectAndCCComparison() {
  WorkloadConfig cfg;
  cfg.total_commands = 100000;
  cfg.universe_size = 100000;
  cfg.zipf_alpha = 1.0;
  cfg.item_len = 13;
  cfg.workload_seed = 42;

  // 64 KiB 对照档（与 CC w=4096 同内存预算：65520 B vs 65536 B）
  HKParams hk_params;
  hk_params.k = 100;
  hk_params.width = 1170;
  hk_params.depth = 7;
  hk_params.decay = 0.9;
  hk_params.page_size = 2048;

  const Geometry hk_geo = hk_params.ToGeometry();
  const uint64_t hk_total_bytes = hk_geo.total_cells * hk_geo.cell_bytes;
  constexpr uint64_t kSeed = 42;

  ZipfCommandStream stream(cfg);
  std::vector<ExperimentResult> hk_results;
  hk_results.reserve(9);

  auto run_hk = [&]<CellLayout BL, SlotLayout HL, bool UseIndex>(
                    const char *id, BL bl, HL hl) {
    stream.Reset();
    hk_results.push_back(RunStream<HeavyKeeper, BL, HL, UseIndex>(
        id, stream, hk_geo, hk_params, bl, hl, kSeed));
  };

  // R6 剪枝：仅当总字节 > page_size 时运行 Bucket-Page 组
  if (hk_total_bytes > 512) {
    run_hk.template operator()<BucketPageLayout, HeapBlobLayout, false>(
        "H1", BucketPageLayout{512}, HeapBlobLayout{});
    run_hk.template operator()<BucketPageLayout, HeapSlotLayout, false>(
        "H2", BucketPageLayout{512}, HeapSlotLayout{});
    run_hk.template operator()<BucketPageLayout, HeapSlotLayout, true>(
        "H3", BucketPageLayout{512}, HeapSlotLayout{});
  }
  if (hk_total_bytes > 2048) {
    run_hk.template operator()<BucketPageLayout, HeapBlobLayout, false>(
        "H4", BucketPageLayout{2048}, HeapBlobLayout{});
    run_hk.template operator()<BucketPageLayout, HeapSlotLayout, false>(
        "H5", BucketPageLayout{2048}, HeapSlotLayout{});
    run_hk.template operator()<BucketPageLayout, HeapSlotLayout, true>(
        "H6", BucketPageLayout{2048}, HeapSlotLayout{});
  }
  run_hk.template operator()<BucketBlobLayout, HeapBlobLayout, false>(
      "H7", BucketBlobLayout{}, HeapBlobLayout{});
  run_hk.template operator()<BucketBlobLayout, HeapSlotLayout, false>(
      "H8", BucketBlobLayout{}, HeapSlotLayout{});
  run_hk.template operator()<BucketBlobLayout, HeapSlotLayout, true>(
      "H9", BucketBlobLayout{}, HeapSlotLayout{});

  CHECK(!hk_results.empty(), "HK results must not be empty");
  const auto &base = hk_results.front().accuracy;
  for (size_t i = 1; i < hk_results.size(); ++i) {
    CHECK(hk_results[i].accuracy.recall == base.recall,
          "H1-H9 Recall must be identical (zero side effects)");
    CHECK(hk_results[i].accuracy.precision == base.precision,
          "H1-H9 Precision must be identical (zero side effects)");
    CHECK(hk_results[i].accuracy.are == base.are,
          "H1-H9 ARE must be identical (zero side effects)");
  }

  PrintExperimentTable("HeavyKeeper H1-H9 (64 KiB, 100k Zipf)", hk_results);

  // 同预算 CC M1–M9 横向对照输出
  CCParams cc_params;
  cc_params.k = 100;
  cc_params.w = 4096;  // 2 * 4096 * 8 B = 65536 B
  cc_params.epsilon = 0.01;
  cc_params.delta = 10;
  cc_params.maxloop = 0;
  cc_params.page_size = 2048;
  const Geometry cc_geo = cc_params.ToGeometry();

  std::vector<ExperimentResult> cc_results;
  cc_results.reserve(9);
  auto run_cc = [&]<CellLayout BL, SlotLayout HL, bool UseIndex>(
                    const char *id, BL bl, HL hl) {
    stream.Reset();
    cc_results.push_back(RunStream<CuckooCounter, BL, HL, UseIndex>(
        id, stream, cc_geo, cc_params, bl, hl, kSeed));
  };
  run_cc.template operator()<BucketPageLayout, HeapBlobLayout, false>(
      "M1", BucketPageLayout{512}, HeapBlobLayout{});
  run_cc.template operator()<BucketPageLayout, HeapSlotLayout, false>(
      "M2", BucketPageLayout{512}, HeapSlotLayout{});
  run_cc.template operator()<BucketPageLayout, HeapSlotLayout, true>(
      "M3", BucketPageLayout{512}, HeapSlotLayout{});
  run_cc.template operator()<BucketPageLayout, HeapBlobLayout, false>(
      "M4", BucketPageLayout{2048}, HeapBlobLayout{});
  run_cc.template operator()<BucketPageLayout, HeapSlotLayout, false>(
      "M5", BucketPageLayout{2048}, HeapSlotLayout{});
  run_cc.template operator()<BucketPageLayout, HeapSlotLayout, true>(
      "M6", BucketPageLayout{2048}, HeapSlotLayout{});
  run_cc.template operator()<BucketBlobLayout, HeapBlobLayout, false>(
      "M7", BucketBlobLayout{}, HeapBlobLayout{});
  run_cc.template operator()<BucketBlobLayout, HeapSlotLayout, false>(
      "M8", BucketBlobLayout{}, HeapSlotLayout{});
  run_cc.template operator()<BucketBlobLayout, HeapSlotLayout, true>(
      "M9", BucketBlobLayout{}, HeapSlotLayout{});

  PrintExperimentTable("CuckooCounter M1-M9 (64 KiB, 100k Zipf)", cc_results);
}

void TestH1HandDerivedKVExpectation() {
  HKParams params;
  params.k = 10;
  params.width = 1170;
  params.depth = 7;
  params.decay = 0.9;
  params.page_size = 512;
  const Geometry geo = params.ToGeometry();

  KvrocksKV kv("h1_hand_check", 1);
  Rng rng(42);
  using StoreT = TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false>;
  StoreT store(&kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
  HeavyKeeper<StoreT> algo(&store, params, &rng);
  TopKCommand cmd;
  cmd.type = CommandType::kAdd;
  cmd.items = {"alpha"};
  CommandReply reply;
  auto s = ExecuteTopK(cmd, kv, store, algo, &reply);
  CHECK(s.ok(), "H1 single ADD must succeed");
  // 手算期望：预取 7 行桶页 (1 次 MultiGet, 7 keys) + 1 次 Get 读 Heap-Blob；
  // 7 行全空写入 (7 个脏 Bucket 页) + 1 个 Heap-Blob = 8 次 Put, 0 次 Delete。
  CHECK(kv.stats().multiget_calls == 1, "H1 single ADD expected 1 MultiGet");
  CHECK(kv.stats().multiget_keys == 7, "H1 single ADD expected 7 MultiGet keys");
  CHECK(kv.stats().get_count == 1, "H1 single ADD expected 1 Get (Heap-Blob)");
  CHECK(kv.stats().put_count == 8, "H1 single ADD expected 8 Puts (7 bucket pages + 1 heap blob)");
  CHECK(kv.stats().delete_count == 0, "H1 single ADD expected 0 Deletes");
}

/**
 * @brief 验收 7（HK-4 确定性测试）：验证优化 II 选择性加计数与堆内更新仅在 max_count > entry.count 时写回。
 */
void TestHK4OptIIAndHeapUpdateSemantics() {
  // 1. 优化 II：width=64, depth=1, k=1，保证 "a" 与 "b" 落在不同桶（无碰撞）
  {
    HKParams params;
    params.k = 1;
    params.width = 64;
    params.depth = 1;
    params.decay = 0.9;
    params.page_size = 512;
    const Geometry geo = params.ToGeometry();

    const uint64_t cell_a = HKCellIndex("a", 0, params.width);
    std::string item_b = "b";
    for (int i = 0; HKCellIndex(item_b, 0, params.width) == cell_a; ++i) {
      item_b = "b_" + std::to_string(i);
    }

    KvrocksKV kv("test_hk4_opt2", 1);
    Rng rng(101);
    auto exec_incr = [&](const std::string &item, uint32_t n) -> std::optional<std::string> {
      TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false> store(
          &kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
      HeavyKeeper hk(&store, params, &rng);
      std::optional<std::string> exp;
      CHECK(hk.IncrBy(item, n, &exp).ok(), "IncrBy failed");
      auto batch = kv.NewBatch();
      CHECK(store.FlushTo(batch).ok(), "FlushTo failed");
      CHECK(kv.Write(batch).ok(), "Write failed");
      return exp;
    };

    // "a" 入堆，heap_min = 10
    CHECK(!exec_incr("a", 10).has_value(), "a enters empty heap");
    // item_b 落入空桶 count=20；20 - 10 != 1，优化 I 下不入堆
    CHECK(!exec_incr(item_b, 20).has_value(), "item_b(20) must not expel a(10)");
    // item_b 不在堆中且桶计数 20 > heap_min(10)，优化 II 下不加、不衰减、不写回（0 Put）
    const uint64_t puts_before = kv.stats().put_count;
    CHECK(!exec_incr(item_b, 1).has_value(), "opt II: item_b must not expel");
    CHECK(kv.stats().put_count == puts_before,
          "opt II: out-of-heap bucket with count > heap_min must emit 0 Puts");
  }

  // 1b. 优化 II + max_count（RedisBloom 第 317–320 行）：
  //     满堆 heap_min=10，元素 "b" 不在堆中，row 0 桶为 (fp(b), 20)（> heap_min，不加但计入 max_count），
  //     row 1 桶为 (fp(b), 10)（<= heap_min，加 1 变为 11 == heap_min + 1）。
  //     因 row 0 贡献 max_count=20，20 - 10 != 1，故 "b" 不得挤出堆顶 "a"。
  {
    HKParams params;
    params.k = 1;
    params.width = 64;
    params.depth = 2;
    params.decay = 0.9;
    params.page_size = 512;
    const Geometry geo = params.ToGeometry();

    const uint64_t a0 = HKCellIndex("a", 0, params.width);
    const uint64_t a1 = HKCellIndex("a", 1, params.width);
    std::string item_b = "b";
    for (int i = 0; HKCellIndex(item_b, 0, params.width) == a0 ||
                    HKCellIndex(item_b, 1, params.width) == a1;
         ++i) {
      item_b = "b_m_" + std::to_string(i);
    }

    KvrocksKV kv("test_hk4_opt2_max_count", 1);
    Rng rng(102);

    // "a"(10) 入堆，heap_min = 10
    {
      TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false> store(
          &kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
      HeavyKeeper hk(&store, params, &rng);
      std::optional<std::string> exp;
      CHECK(hk.IncrBy("a", 10, &exp).ok() && !exp.has_value(), "seed a(10)");
      auto batch = kv.NewBatch();
      CHECK(store.FlushTo(batch).ok() && kv.Write(batch).ok(), "commit a(10)");
    }

    // 预置 item_b 两行桶：row 0 count=20，row 1 count=10
    {
      TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false> store(
          &kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
      const uint32_t fp_b = HKFingerprint(item_b);
      const uint64_t b0 = HKCellIndex(item_b, 0, params.width);
      const uint64_t b1 = HKCellIndex(item_b, 1, params.width);
      CHECK(store.Prefetch({b0, b1}).ok(), "prefetch b0/b1");
      uint8_t raw0[8], raw1[8];
      EncodeHKBucket(HKBucket{fp_b, 20}, raw0);
      EncodeHKBucket(HKBucket{fp_b, 10}, raw1);
      CHECK(store.WriteCell(b0, raw0).ok() && store.WriteCell(b1, raw1).ok(), "write b0/b1");
      auto batch = kv.NewBatch();
      CHECK(store.FlushTo(batch).ok() && kv.Write(batch).ok(), "commit b0/b1");
    }

    // Add(item_b)：row 0 保持 20、row 1 增至 11；max_count 应为 20，不满足 20 - 10 == 1，不得挤出 "a"
    {
      TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false> store(
          &kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
      HeavyKeeper hk(&store, params, &rng);
      std::optional<std::string> exp;
      CHECK(hk.Add(item_b, &exp).ok(), "Add(item_b)");
      CHECK(!exp.has_value(), "row 0 unincremented count=20 must contribute to max_count and prevent expel");
      auto batch = kv.NewBatch();
      CHECK(store.FlushTo(batch).ok() && kv.Write(batch).ok(), "commit Add(item_b)");
    }
  }

  // 2. 堆内更新仅在 max_count > entry.count 时写回（不降低堆计数、不 SiftUp）
  {
    HKParams params;
    params.k = 1;
    params.width = 1;
    params.depth = 1;
    params.decay = 1.0;  // 1.0^count == 1.0，冲突必衰减，行为完全确定
    params.page_size = 512;
    const Geometry geo = params.ToGeometry();

    KvrocksKV kv("test_hk4_heap_no_shrink", 1);
    Rng rng(202);
    auto exec_incr = [&](const std::string &item, uint32_t n) {
      TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false> store(
          &kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
      HeavyKeeper hk(&store, params, &rng);
      std::optional<std::string> exp;
      CHECK(hk.IncrBy(item, n, &exp).ok(), "IncrBy failed");
      auto batch = kv.NewBatch();
      CHECK(store.FlushTo(batch).ok(), "FlushTo failed");
      CHECK(kv.Write(batch).ok(), "Write failed");
    };

    exec_incr("a", 5);  // a 入堆，entry.count = 5，唯一桶为 (fp(a), 5)
    exec_incr("b", 5);  // 5 次必衰减归 0，唯一桶替换为 (fp(b), 1)，b 不入堆
    exec_incr("a", 1);  // a 已在堆中，唯一桶衰减归 0 替换为 (fp(a), 1)，max_count = 1 <= 5

    TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false> store(
        &kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
    HeavyKeeper hk(&store, params, &rng);
    uint32_t cnt = 0;
    CHECK(hk.Count("a", &cnt).ok() && cnt == 5,
          "in-heap count must remain 5 when max_count(1) <= entry.count(5)");
  }
}

}  // namespace

int main() {
  TestMetadataEncodeDecode();
  TestBucketCodecAndNoDirtyOnNonDecay();
  TestMinHeapInvariantAndIndexSync();
  TestPr3242Calibration();
  TestH1HandDerivedKVExpectation();
  TestHK4OptIIAndHeapUpdateSemantics();
  TestH1ToH9ZeroSideEffectAndCCComparison();
  std::cout << "\nStage 3 HK tests: ALL 7 PASSED\n";
  return 0;
}
