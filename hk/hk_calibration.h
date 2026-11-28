/**
 * @file hk_calibration.h
 * @brief HK 模拟器前置校准入口（CA-2 / C0）：以 PR #3242 `src/types/redis_topk.cc` 为对照基准。
 *
 * 校准目标：在相同测试序列（1 条 RESERVE + 空结构上 1 条 ADD）与参数（width=8, depth=7, k=100）下，
 * 验证模拟器套用 `BucketPr3242Layout` + `HeapPr3242Layout` 与 `Pr3242CalibrationStore` 后的 3 项指标：
 * 1. Get 次数：1 metadata + 2 × width × depth (112) + 3 × k (300) + 1 heap_size = 414 次 Get
 *    （源码推导自 `kvrocks-topk-pr3242/src/types/redis_topk.cc` `getTopKMetadata` + `getTopKData`，
 *    并于 2026-11-25 在 `kvrocks-topk-pr3242/build/kvrocks` 实测确认：`TOPK.RESERVE cal_k 100 8 7 0.9` 后
 *    执行 `TOPK.ADD cal_k item_1`，RocksDB Statistics `rocksdb.number.keys.read` 增量 = 414；
 *    注：Get 次数由 `Pr3242CalibrationStore::LoadAll` 的循环结构决定，只检验它是否按 PR #3242
 *    源码的读法实现，不检验 HK 算法；对算法有约束力的是 Put 次数和逐字段内容）；
 * 2. Put 次数：空结构首条 ADD 写回 7 个脏 bucket × 2 字段 (14) + heap 槽 0 × 3 字段 (3) + 1 heap_size = 18 次 Put
 *    （同次实测 `rocksdb.number.keys.written` 增量 = 18）；
 * 3. 逐字段落盘内容：从底层 KV 逐字段读回全部 width × depth 个 bucket（fp、count）、全部 k 个 heap 槽
 *    （count、fp、item）及 heap_size，核对每条字段与预期值逐字节一致。
 */
#pragma once

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "common/kv_adapter.h"
#include "common/rocksdb_stub.h"
#include "common/trace_runner.h"
#include "hk/heavy_keeper.h"
#include "hk/hk_metadata.h"
#include "hk/pr3242_layouts.h"

namespace topk_sim {

/// @brief PR #3242 实测确认 Get 次数（单条 ADD，width=8, depth=7, k=100；2026-11-25 实测 rocksdb.number.keys.read 增量=414）。
inline constexpr uint64_t kPr3242ExpectedGetCount = 414;
/// @brief PR #3242 实测确认 Put 次数（空结构首条 ADD：7×2 bucket + 1×3 heap + 1 heap_size = 18；2026-11-25 实测 keys.written 增量=18）。
inline constexpr uint64_t kPr3242ExpectedAddPutCount = 18;

/**
 * @brief 返回与 PR #3242 414 次 Get 基准对应的默认参数（width=8, depth=7, k=100）。
 */
inline HKParams MakePr3242CalibrationParams() {
  HKParams params;
  params.k = 100;
  params.width = 8;
  params.depth = 7;
  params.decay = 0.9;
  params.page_size = 2048;
  return params;
}

/**
 * @brief 返回 PR #3242 C0 校准序列（1 条 RESERVE + 1 条 ADD）。
 */
inline Trace MakePr3242CalibrationTrace() {
  Trace trace;
  trace.commands.push_back(TopKCommand{CommandType::kReserve, {}, {}});
  trace.commands.push_back(TopKCommand{CommandType::kAdd, {"item_1"}, {}});
  return trace;
}

/**
 * @brief HK C0 前置校准比对报告（CA-2）。
 */
struct HKCalibrationReport {
  bool passed = false;                                  ///< Get 次数、Put 次数与逐字段内容是否全部通过。
  uint64_t expected_gets = kPr3242ExpectedGetCount;     ///< 期望 ADD 阶段 Get 次数（默认参数 414，源码推导）。
  uint64_t actual_gets = 0;                             ///< 模拟器 ADD 阶段实际 Get 次数。
  uint64_t expected_puts = kPr3242ExpectedAddPutCount;  ///< 期望 ADD 阶段 Put 次数（默认参数 18，源码推导）。
  uint64_t actual_puts = 0;                             ///< 模拟器 ADD 阶段实际 Put 次数（不含 RESERVE）。
  bool fields_matched = false;                          ///< 底层 KV 逐字段读回是否与预期逐字节一致。
  std::string first_mismatch;                           ///< 首次不匹配项说明；通过时为空。
  KVStats stats;                                        ///< ADD 阶段的完整 KV 统计。
};

/**
 * @brief PR #3242 字段级独立 subkey + 全量读校准包装层（仅 C0 校准使用）。
 *
 * 实现与 TopKStore 一致的算法层接口，使 HeavyKeeper<Pr3242CalibrationStore<KV>>
 * 无需修改即可在 PR #3242 存储模型下运行。
 */
template <KVBackend KV>
class Pr3242CalibrationStore {
 public:
  static constexpr bool kUseIndex = false;

  Pr3242CalibrationStore(KV *kv,
                         const HKParams &params,
                         BucketPr3242Layout bl = {},
                         HeapPr3242Layout hl = {})
      : kv_(kv),
        params_(params),
        bl_(bl),
        hl_(hl),
        buckets_(static_cast<size_t>(params.width) * params.depth),
        dirty_buckets_(static_cast<size_t>(params.width) * params.depth, false),
        heap_(params.k),
        dirty_heaps_(params.k, false) {}

  /**
   * @brief 复现 PR #3242 createTopK：预写 metadata、全部 bucket 字段、全部 heap 字段与 heap_size。
   */
  rocksdb::Status InitReserve(typename KV::Batch &batch) {
    HKMetadata meta;
    meta.version = 1;
    meta.params = params_;
    std::string meta_bytes;
    meta.Encode(&meta_bytes);
    auto s = kv_->Put(batch, hl_.MetadataSubKey(), meta_bytes);
    if (!s.ok()) return s;

    const uint32_t total_buckets = params_.width * params_.depth;
    for (uint32_t j = 0; j < total_buckets; ++j) {
      s = kv_->Put(batch, bl_.FieldSubKey(j, BucketPr3242Layout::kFieldFp), "0");
      if (!s.ok()) return s;
      s = kv_->Put(batch, bl_.FieldSubKey(j, BucketPr3242Layout::kFieldCount), "0");
      if (!s.ok()) return s;
    }
    for (uint32_t j = 0; j < params_.k; ++j) {
      s = kv_->Put(batch, hl_.FieldSubKey(j, HeapPr3242Layout::kFieldCount), "0");
      if (!s.ok()) return s;
      s = kv_->Put(batch, hl_.FieldSubKey(j, HeapPr3242Layout::kFieldFp), "0");
      if (!s.ok()) return s;
      s = kv_->Put(batch, hl_.FieldSubKey(j, HeapPr3242Layout::kFieldItem), "");
      if (!s.ok()) return s;
    }
    return kv_->Put(batch, hl_.HeapSizeSubKey(), "0");
  }

  /**
   * @brief 复现 PR #3242 getTopKMetadata + getTopKData 全量逐字段单点 Get。
   */
  rocksdb::Status LoadAll() {
    std::string raw;
    // 1. metadata: 1 次 Get
    auto s = kv_->Get(hl_.MetadataSubKey(), &raw);
    if (!s.ok() && !s.IsNotFound()) return s;

    // 2. buckets: 2 * width * depth 次 Get
    const uint32_t total_buckets = params_.width * params_.depth;
    for (uint32_t j = 0; j < total_buckets; ++j) {
      s = kv_->Get(bl_.FieldSubKey(j, BucketPr3242Layout::kFieldFp), &raw);
      if (!s.ok() && !s.IsNotFound()) return s;
      buckets_[j].fp = s.ok() ? ParseU32(raw) : 0;

      s = kv_->Get(bl_.FieldSubKey(j, BucketPr3242Layout::kFieldCount), &raw);
      if (!s.ok() && !s.IsNotFound()) return s;
      buckets_[j].count = s.ok() ? ParseU32(raw) : 0;
    }

    // 3. heap: 3 * k 次 Get
    for (uint32_t j = 0; j < params_.k; ++j) {
      s = kv_->Get(hl_.FieldSubKey(j, HeapPr3242Layout::kFieldCount), &raw);
      if (!s.ok() && !s.IsNotFound()) return s;
      heap_[j].count = s.ok() ? ParseU32(raw) : 0;

      s = kv_->Get(hl_.FieldSubKey(j, HeapPr3242Layout::kFieldFp), &raw);
      if (!s.ok() && !s.IsNotFound()) return s;
      heap_[j].fp = s.ok() ? ParseU32(raw) : 0;

      s = kv_->Get(hl_.FieldSubKey(j, HeapPr3242Layout::kFieldItem), &raw);
      if (!s.ok() && !s.IsNotFound()) return s;
      heap_[j].item = s.ok() ? raw : std::string{};
    }

    // 4. heap_size: 1 次 Get
    s = kv_->Get(hl_.HeapSizeSubKey(), &raw);
    if (!s.ok() && !s.IsNotFound()) return s;
    heap_size_ = s.ok() ? ParseU32(raw) : 0;
    if (heap_size_ > params_.k) {
      return rocksdb::Status::Corruption("invalid PR3242 heap_size");
    }
    return rocksdb::Status::OK();
  }

  /// @brief 全量读模式下 Prefetch 忽略候选集合，全部数据已在 LoadAll 载入内存。
  rocksdb::Status Prefetch(const std::vector<uint64_t> & /*cells*/) {
    return rocksdb::Status::OK();
  }

  rocksdb::Status ReadCell(uint64_t cell, uint8_t *out) {
    if (cell >= buckets_.size()) {
      return rocksdb::Status::Corruption("PR3242 cell index out of range");
    }
    EncodeHKBucket(buckets_[static_cast<size_t>(cell)], out);
    return rocksdb::Status::OK();
  }

  rocksdb::Status WriteCell(uint64_t cell, const uint8_t *in) {
    if (cell >= buckets_.size()) {
      return rocksdb::Status::Corruption("PR3242 cell index out of range");
    }
    HKBucket next = DecodeHKBucket(in);
    auto idx = static_cast<size_t>(cell);
    if (!(buckets_[idx] == next)) {
      buckets_[idx] = next;
      dirty_buckets_[idx] = true;
    }
    return rocksdb::Status::OK();
  }

  rocksdb::Status ReadSlot(uint32_t slot, std::string *out) {
    if (slot >= params_.k) {
      if (out != nullptr) out->clear();
      return rocksdb::Status::OK();
    }
    if (slot >= heap_size_) {
      if (out != nullptr) out->clear();
      return rocksdb::Status::OK();
    }
    HKHeapEntry entry{heap_[slot].item, heap_[slot].count};
    EncodeHKHeapSlot(entry, out);
    return rocksdb::Status::OK();
  }

  rocksdb::Status WriteSlot(uint32_t slot, rocksdb::Slice in) {
    if (slot >= params_.k) {
      return rocksdb::Status::Corruption("PR3242 heap slot out of range");
    }
    if (in.empty()) {
      heap_[slot] = {};
      dirty_heaps_[slot] = true;
      return rocksdb::Status::OK();
    }
    HKHeapEntry entry;
    auto s = DecodeHKHeapSlot(std::string_view(in.data(), in.size()), &entry);
    if (!s.ok()) return s;
    uint32_t fp = HKFingerprint(entry.item);
    heap_[slot].item = std::move(entry.item);
    heap_[slot].count = entry.count;
    heap_[slot].fp = fp;
    dirty_heaps_[slot] = true;
    if (slot + 1 > heap_size_) {
      heap_size_ = slot + 1;
    }
    return rocksdb::Status::OK();
  }

  /**
   * @brief 复现 PR #3242 setTopkData：写回全部脏 bucket 字段、脏 heap 字段与 heap_size。
   */
  rocksdb::Status FlushTo(typename KV::Batch &batch) {
    const uint32_t total_buckets = params_.width * params_.depth;
    for (uint32_t j = 0; j < total_buckets; ++j) {
      if (!dirty_buckets_[j]) continue;
      auto s = kv_->Put(batch,
                        bl_.FieldSubKey(j, BucketPr3242Layout::kFieldFp),
                        std::to_string(buckets_[j].fp));
      if (!s.ok()) return s;
      s = kv_->Put(batch,
                   bl_.FieldSubKey(j, BucketPr3242Layout::kFieldCount),
                   std::to_string(buckets_[j].count));
      if (!s.ok()) return s;
    }

    for (uint32_t j = 0; j < params_.k; ++j) {
      if (!dirty_heaps_[j]) continue;
      auto s = kv_->Put(batch,
                        hl_.FieldSubKey(j, HeapPr3242Layout::kFieldCount),
                        std::to_string(heap_[j].count));
      if (!s.ok()) return s;
      s = kv_->Put(batch,
                   hl_.FieldSubKey(j, HeapPr3242Layout::kFieldFp),
                   std::to_string(heap_[j].fp));
      if (!s.ok()) return s;
      s = kv_->Put(batch,
                   hl_.FieldSubKey(j, HeapPr3242Layout::kFieldItem),
                   heap_[j].item);
      if (!s.ok()) return s;
    }

    return kv_->Put(batch, hl_.HeapSizeSubKey(), std::to_string(heap_size_));
  }

 private:
  struct Pr3242HeapSlot {
    uint32_t count = 0;
    uint32_t fp = 0;
    std::string item;
  };

  static uint32_t ParseU32(const std::string &s) {
    if (s.empty()) return 0;
    return static_cast<uint32_t>(std::stoul(s));
  }

  KV *kv_;
  HKParams params_;
  BucketPr3242Layout bl_;
  HeapPr3242Layout hl_;
  std::vector<HKBucket> buckets_;
  std::vector<bool> dirty_buckets_;
  std::vector<Pr3242HeapSlot> heap_;
  std::vector<bool> dirty_heaps_;
  uint32_t heap_size_ = 0;
};

/**
 * @brief 运行 HK C0 前置校准。
 * @param trace PR #3242 校准专用命令序列。
 * @param params 与 PR #3242 一致的 HK 参数。
 * @param seed 固定随机种子。
 * @param[out] report 输出校准报告。
 * @return 执行状态。
 */
inline rocksdb::Status RunPr3242Calibration(const Trace &trace,
                                            const HKParams &params,
                                            uint64_t seed,
                                            HKCalibrationReport *report,
                                            const std::string &kvrocks_conf = {},
                                            const std::string &base_db_dir = {}) {
  if (!params.IsValid()) {
    return rocksdb::Status::InvalidArgument("invalid HKParams for C0 calibration");
  }

#ifdef TOPK_SIM_USE_ROCKSDB
  if (kvrocks_conf.empty()) {
    return rocksdb::Status::InvalidArgument("kvrocks_conf is required for RocksDB HK C0 calibration");
  }
  std::filesystem::path cal_dir =
      base_db_dir.empty() ? (std::filesystem::temp_directory_path() / "topk_sim_hk_c0_cal")
                          : (std::filesystem::path(base_db_dir) / "_hk_c0_cal");
  IsolatedStorageSession session(kvrocks_conf, cal_dir.string(), /*keep_db_dir=*/false);
  KvrocksKV kv(session.storage(), session.ctx(), "pr3242_calibration_key", /*version=*/1);
  auto ms = kv.ReserveMetadata();
  if (!ms.ok()) return ms;
#else
  (void)kvrocks_conf;
  (void)base_db_dir;
  KvrocksKV kv("pr3242_calibration_key", /*version=*/1);
#endif
  Rng rng(seed);

  if (report != nullptr) {
    *report = HKCalibrationReport{};
    report->expected_gets =
        1ULL + 2ULL * static_cast<uint64_t>(params.width) * params.depth + 3ULL * params.k + 1ULL;
    report->expected_puts = 2ULL * static_cast<uint64_t>(params.depth) + 3ULL + 1ULL;
  }

  std::string added_item;
  uint64_t add_cmd_count = 0;

  for (const auto &cmd : trace.commands) {
    Pr3242CalibrationStore<KvrocksKV> store(&kv, params);
    if (cmd.type == CommandType::kReserve) {
      auto batch = kv.NewBatch();
      auto s = store.InitReserve(batch);
      if (!s.ok()) return s;
      s = kv.Write(batch);
      if (!s.ok()) return s;
      // 仅统计 RESERVE 之后的 ADD 命令开销，避免 RESERVE 的全量初始化 Put 混入 actual_puts
      kv.ResetStats();
      continue;
    }
    if (cmd.type == CommandType::kInfo) {
      std::string raw;
      HeapPr3242Layout hl;
      auto s = kv.Get(hl.MetadataSubKey(), &raw);
      if (!s.ok() && !s.IsNotFound()) return s;
      continue;
    }

    auto s = store.LoadAll();
    if (!s.ok()) return s;

    HeavyKeeper<Pr3242CalibrationStore<KvrocksKV>> hk(&store, params, &rng);
    switch (cmd.type) {
      case CommandType::kAdd: {
        for (const auto &item : cmd.items) {
          added_item = item;
          add_cmd_count += 1;
          std::optional<std::string> expelled;
          s = hk.Add(item, &expelled);
          if (!s.ok()) return s;
        }
        auto batch = kv.NewBatch();
        s = store.FlushTo(batch);
        if (!s.ok()) return s;
        s = kv.Write(batch);
        if (!s.ok()) return s;
        break;
      }
      case CommandType::kIncrBy: {
        for (size_t i = 0; i < cmd.items.size(); ++i) {
          uint32_t inc = (i < cmd.increments.size()) ? cmd.increments[i] : 1;
          std::optional<std::string> expelled;
          s = hk.IncrBy(cmd.items[i], inc, &expelled);
          if (!s.ok()) return s;
        }
        auto batch = kv.NewBatch();
        s = store.FlushTo(batch);
        if (!s.ok()) return s;
        s = kv.Write(batch);
        if (!s.ok()) return s;
        break;
      }
      case CommandType::kQuery: {
        for (const auto &item : cmd.items) {
          bool in_topk = false;
          s = hk.Query(item, &in_topk);
          if (!s.ok()) return s;
        }
        break;
      }
      case CommandType::kCount: {
        for (const auto &item : cmd.items) {
          uint32_t cnt = 0;
          s = hk.Count(item, &cnt);
          if (!s.ok()) return s;
        }
        break;
      }
      case CommandType::kList: {
        std::vector<std::pair<std::string, uint32_t>> out;
        s = hk.List(&out);
        if (!s.ok()) return s;
        break;
      }
      case CommandType::kReserve:
      case CommandType::kInfo:
        break;
    }
  }

  // 在逐字段读回校验前先冻结 ADD 阶段的 KVStats，避免校验读取污染 actual_gets
  const KVStats add_stats = kv.stats();

  bool fields_ok = false;
  std::string mismatch;
  if (add_cmd_count == 1 && !added_item.empty()) {
    const uint32_t expected_fp = HKFingerprint(added_item);
    const std::string expected_fp_str = std::to_string(expected_fp);
    std::unordered_set<uint32_t> hit_cells;
    for (uint32_t row = 0; row < params.depth; ++row) {
      hit_cells.insert(static_cast<uint32_t>(HKCellIndex(added_item, row, params.width)));
    }

    BucketPr3242Layout bl;
    HeapPr3242Layout hl;
    fields_ok = true;

    auto check_field = [&](const std::string &subkey, const std::string &desc,
                           const std::string &expected) -> rocksdb::Status {
      std::string actual;
      auto gs = kv.Get(subkey, &actual);
      if (!gs.ok()) return gs;
      if (actual != expected && fields_ok) {
        fields_ok = false;
        std::ostringstream oss;
        oss << desc << ": expected=\"" << expected << "\" actual=\"" << actual << "\"";
        mismatch = oss.str();
      }
      return rocksdb::Status::OK();
    };

    const uint32_t total_buckets = params.width * params.depth;
    for (uint32_t j = 0; j < total_buckets && fields_ok; ++j) {
      const bool hit = (hit_cells.find(j) != hit_cells.end());
      auto s1 = check_field(bl.FieldSubKey(j, BucketPr3242Layout::kFieldFp),
                            "bucket[" + std::to_string(j) + "].fp", hit ? expected_fp_str : "0");
      if (!s1.ok()) return s1;
      auto s2 = check_field(bl.FieldSubKey(j, BucketPr3242Layout::kFieldCount),
                            "bucket[" + std::to_string(j) + "].count", hit ? "1" : "0");
      if (!s2.ok()) return s2;
    }

    for (uint32_t j = 0; j < params.k && fields_ok; ++j) {
      const bool is_slot0 = (j == 0);
      auto s1 = check_field(hl.FieldSubKey(j, HeapPr3242Layout::kFieldCount),
                            "heap[" + std::to_string(j) + "].count", is_slot0 ? "1" : "0");
      if (!s1.ok()) return s1;
      auto s2 = check_field(hl.FieldSubKey(j, HeapPr3242Layout::kFieldFp),
                            "heap[" + std::to_string(j) + "].fp", is_slot0 ? expected_fp_str : "0");
      if (!s2.ok()) return s2;
      auto s3 = check_field(hl.FieldSubKey(j, HeapPr3242Layout::kFieldItem),
                            "heap[" + std::to_string(j) + "].item", is_slot0 ? added_item : "");
      if (!s3.ok()) return s3;
    }

    if (fields_ok) {
      auto sh = check_field(hl.HeapSizeSubKey(), "heap_size", "1");
      if (!sh.ok()) return sh;
    }
  } else {
    mismatch = "CA-2 field check requires exactly 1 single-item ADD after RESERVE";
  }

  if (report != nullptr) {
    report->actual_gets = add_stats.get_count;
    report->actual_puts = add_stats.put_count;
    report->fields_matched = fields_ok;
    report->first_mismatch = mismatch;
    report->stats = add_stats;
    report->passed = (report->actual_gets == report->expected_gets) &&
                     (report->actual_puts == report->expected_puts) &&
                     report->fields_matched;
  }
  return rocksdb::Status::OK();
}

}  // namespace topk_sim
