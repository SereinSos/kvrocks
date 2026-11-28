/**
 * @file hk_calibration.h
 * @brief HK pre-calibration entry (CA-2 / C0) against PR #3242 `src/types/redis_topk.cc`.
 *
 * Goal: under 1 RESERVE + 1 ADD on an empty structure (width=8, depth=7, k=100),
 * verify 3 metrics using `BucketPr3242Layout` + `HeapPr3242Layout` + `Pr3242CalibrationStore`:
 * 1. Get count: 1 metadata + 2 * width * depth (112) + 3 * k (300) + 1 heap_size = 414 Gets
 *    (derived from `getTopKMetadata` + `getTopKData` and verified against PR #3242 RocksDB Statistics
 *    where `TOPK.RESERVE cal_k 100 8 7 0.9` followed by `TOPK.ADD cal_k item_1` increments
 *    `rocksdb.number.keys.read` by 414; Get count validates the PR #3242 full-load pattern,
 *    while Put count and field-by-field persistence validate the HK algorithm);
 *    (see Put and field checks below);
 * 2. Put count: first ADD writes 7 dirty buckets * 2 fields (14) + heap slot 0 * 3 fields (3) + 1 heap_size = 18 Puts
 *    (matching `rocksdb.number.keys.written` delta = 18);
 * 3. Persisted field contents: read back every bucket (fp, count), heap slot (count, fp, item),
 *    and heap_size from the underlying KV store and verify byte-exact equality.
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

/// @brief Expected Get count matching PR #3242 (single ADD, width=8, depth=7, k=100 -> 414).
inline constexpr uint64_t kPr3242ExpectedGetCount = 414;
/// @brief Expected Put count matching PR #3242 (first ADD: 7*2 bucket + 1*3 heap + 1 heap_size = 18).
inline constexpr uint64_t kPr3242ExpectedAddPutCount = 18;

/**
 * @brief Return default HKParams matching the PR #3242 414-Get baseline (width=8, depth=7, k=100).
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
 * @brief Return PR #3242 C0 calibration command sequence (1 RESERVE + 1 ADD).
 */
inline Trace MakePr3242CalibrationTrace() {
  Trace trace;
  trace.commands.push_back(TopKCommand{CommandType::kReserve, {}, {}});
  trace.commands.push_back(TopKCommand{CommandType::kAdd, {"item_1"}, {}});
  return trace;
}

/**
 * @brief HK C0 pre-calibration report (CA-2).
 */
struct HKCalibrationReport {
  bool passed = false;                                  ///< True if Get count, Put count, and all fields match.
  uint64_t expected_gets = kPr3242ExpectedGetCount;     ///< Expected ADD Get count (414 for default params).
  uint64_t actual_gets = 0;                             ///< Actual ADD Get count in simulator.
  uint64_t expected_puts = kPr3242ExpectedAddPutCount;  ///< Expected ADD Put count (18 for default params).
  uint64_t actual_puts = 0;                             ///< Actual ADD Put count (excluding RESERVE).
  bool fields_matched = false;                          ///< True if all persisted fields match byte-for-byte.
  std::string first_mismatch;                           ///< Description of first mismatch; empty on pass.
  KVStats stats;                                        ///< Full KV stats for the ADD phase.
};

/**
 * @brief PR #3242 field-level subkey + full-load calibration store (C0 calibration only).
 *
 * Exposes the same store interface as TopKStore so HeavyKeeper<Pr3242CalibrationStore<KV>>
 * runs unmodified under the PR #3242 storage model.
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
   * @brief Reproduce PR #3242 createTopK: pre-write metadata, all bucket/heap fields, and heap_size.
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
   * @brief Reproduce PR #3242 getTopKMetadata + getTopKData full field-by-field point Gets.
   */
  rocksdb::Status LoadAll() {
    std::string raw;
    // 1. metadata: 1 Get
    auto s = kv_->Get(hl_.MetadataSubKey(), &raw);
    if (!s.ok() && !s.IsNotFound()) return s;

    // 2. buckets: 2 * width * depth Gets
    const uint32_t total_buckets = params_.width * params_.depth;
    for (uint32_t j = 0; j < total_buckets; ++j) {
      s = kv_->Get(bl_.FieldSubKey(j, BucketPr3242Layout::kFieldFp), &raw);
      if (!s.ok() && !s.IsNotFound()) return s;
      buckets_[j].fp = s.ok() ? ParseU32(raw) : 0;

      s = kv_->Get(bl_.FieldSubKey(j, BucketPr3242Layout::kFieldCount), &raw);
      if (!s.ok() && !s.IsNotFound()) return s;
      buckets_[j].count = s.ok() ? ParseU32(raw) : 0;
    }

    // 3. heap: 3 * k Gets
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

    // 4. heap_size: 1 Get
    s = kv_->Get(hl_.HeapSizeSubKey(), &raw);
    if (!s.ok() && !s.IsNotFound()) return s;
    heap_size_ = s.ok() ? ParseU32(raw) : 0;
    if (heap_size_ > params_.k) {
      return rocksdb::Status::Corruption("invalid PR3242 heap_size");
    }
    return rocksdb::Status::OK();
  }

  /// @brief Prefetch is a no-op under full-load mode since LoadAll already loaded all data.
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
   * @brief Reproduce PR #3242 setTopkData: write back dirty bucket fields, dirty heap fields, and heap_size.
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
 * @brief Run HK C0 pre-calibration.
 * @param trace PR #3242 calibration command trace.
 * @param params HK parameters matching PR #3242.
 * @param seed Fixed random seed.
 * @param[out] report Output calibration report.
 * @return Execution status.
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
      // Count only ADD commands after RESERVE so initialization Puts are excluded from actual_puts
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

  // Snapshot ADD-phase KVStats before field readback verification to avoid polluting actual_gets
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
