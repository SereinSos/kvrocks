/**
 * @file cf_calibration.h
 * @brief CC page storage calibration (CA-1) against Kvrocks `redis::CuckooPageCache` (filter_index = 0).
 *
 * Goal: drive `TopKStore + BucketPageLayout` and `CuckooPageCache` (filter_index = 0, bypassing
 * `CuckooChain`/`CuckooSubFilter`) with the same bucket read/write sequence (single/dual-page Prefetch,
 * short last page, cache hits, no-op zero pages, existing zero-page Delete, same-value write, and random ops):
 * - In-memory mode: right side runs a line-by-line reference model of `CuckooPageCache` to check Get, MultiGet,
 *   Put, Delete, write_bytes (exact 3 B delta per record), and readback bytes.
 * - RocksDB mode (TOPK_SIM_USE_ROCKSDB=1): right side instantiates real `redis::CuckooPageCache` in an
 *   `IsolatedStorageSession`, collecting Get/MultiGet counts via RocksDB Statistics tickers
 *   (`NUMBER_KEYS_READ`, `NUMBER_MULTIGET_CALLS`, `NUMBER_MULTIGET_KEYS_READ`) and verifying Put/Delete/write_bytes
 *   (exact 3 B delta per record) via `rocksdb::WriteBatch::Handler` and persisted readback;
 *   falls back to the reference model for read counts if Statistics is unavailable (`verified_real_cf_reads = false`).
 *
 * Conventions and known differences (aligned with `common/topk_store.h` and `common/layouts.h`):
 * 1. 3 B subkey length delta: CF page subkey is 6 B (2 B filter_index + 4 B page_index);
 *    simulator `BucketPageLayout::SubKey` is 9 B (1 B 'B' prefix + 8 B big-endian page_index).
 * 2. Dirty-page marking: `TopKStore::WriteCell` marks a page dirty only when bytes actually change
 *    (following Kvrocks `HllSegmentCache` to avoid redundant Puts), whereas `CuckooPageCache::setBucketRefSlot`
 *    unconditionally sets `is_dirty = true`. On the same-value write case, this calibration explicitly asserts
 *    0 Puts on the left (simulator) and 1 Put on the right (CF).
 */
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <random>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/kv_adapter.h"
#include "common/layouts.h"
#include "common/rocksdb_stub.h"
#include "common/topk_store.h"

#ifdef TOPK_SIM_USE_ROCKSDB
#include <rocksdb/write_batch.h>

#include "storage/redis_metadata.h"
#include "types/cuckoo_filter_page.h"
#endif

namespace topk_sim {

/**
 * @brief Cuckoo Filter page-storage calibration report (CA-1).
 */
struct CFCalibrationReport {
  bool passed = false;               ///< True if all commands (including known-difference check) passed.
  uint64_t commands_checked = 0;     ///< Total commands checked (> 0 for a valid run).
  bool verified_real_cf = false;          ///< True if verified against real `redis::CuckooPageCache`.
  bool verified_real_cf_reads = false;    ///< True if read counts came directly from RocksDB Statistics tickers.
  bool verified_same_value_diff = false;  ///< True if the same-value write check (0 vs 1 Put) passed.
  KVStats simulator_stats;           ///< Cumulative KV stats for the left side (TopKStore + BucketPageLayout).
  KVStats kvrocks_stats;             ///< Cumulative KV stats for the right side (CuckooPageCache / reference).
  std::string first_mismatch;        ///< First mismatch index and details; empty on pass.
};

namespace cf_cal_detail {

constexpr uint16_t kFilterIndex = 0;
constexpr uint32_t kNumBuckets = 130;  // Not a multiple of 64: pages 0/1 are 512 B, last page 2 has 2 buckets = 16 B (tests short tail page)
constexpr uint8_t kBucketBytes = 8;
constexpr uint32_t kPageSize = 512;
constexpr uint64_t kSubKeyLenDiffBytes = 3;  // Simulator 9 B ('B' + BE64) - CF 6 B (BE16 + BE32)

struct CFCalOp {
  std::string label;
  std::vector<uint32_t> prefetch_buckets;  // 0 or 2 bucket indices to prefetch
  std::vector<std::pair<uint32_t, std::array<uint8_t, kBucketBytes>>> writes;
  std::vector<uint32_t> reads;
  bool expect_same_value_diff = false;  // Same-value write: left 0 Puts, right 1 Put
};

inline std::vector<CFCalOp> BuildCalibrationOps(uint64_t seed) {
  std::vector<CFCalOp> ops;

  // 1. Same-page dual-bucket Prefetch (dedup -> 1 Get, 0 MultiGet) + write bucket 0
  ops.push_back(CFCalOp{
      "single_page_prefetch_and_write",
      {0, 5},
      {{0, {1, 2, 3, 4, 5, 6, 7, 8}}},
      {0, 5},
      false,
  });

  // 2. Cross-page dual-bucket Prefetch (2 missing pages -> 0 Get, 1 MultiGet 2 keys) + write bucket 70 (page 1)
  ops.push_back(CFCalOp{
      "cross_page_multiget_and_write",
      {0, 70},
      {{70, {11, 22, 33, 44, 55, 66, 77, 88}}},
      {0, 70},
      false,
  });

  // 3. Short last page (page 2, 2 buckets = 16 B): dedup 1 Get + write bucket 129
  ops.push_back(CFCalOp{
      "tail_short_page_write",
      {128, 129},
      {{129, {9, 8, 7, 6, 5, 4, 3, 2}}},
      {128, 129},
      false,
  });

  // 4. Multiple cached reads/writes (no extra Gets after Prefetch in the same command)
  ops.push_back(CFCalOp{
      "cached_multi_rw",
      {0, 129},
      {{0, {10, 20, 30, 40, 50, 60, 70, 80}}, {129, {90, 80, 70, 60, 50, 40, 30, 20}}},
      {0, 129},
      false,
  });

  // 5. Clearing existing non-empty page -> Delete: zeroing bucket 129 makes page 2 all-zero with exists=true -> 0 Put, 1 Delete
  ops.push_back(CFCalOp{
      "existing_page_zeroed_delete",
      {128, 129},
      {{129, {0, 0, 0, 0, 0, 0, 0, 0}}},
      {128, 129},
      false,
  });

  // 6. New all-zero page not written: page 2 deleted (absent), writing zeros -> 0 Put, 0 Delete
  ops.push_back(CFCalOp{
      "new_all_zero_page_no_write",
      {128, 129},
      {{128, {0, 0, 0, 0, 0, 0, 0, 0}}},
      {128, 129},
      false,
  });

  // 7. Known-difference case: writing identical bytes to bucket 0 ({10,20,30,40,50,60,70,80})
  //    TopKStore::WriteCell marks dirty only on change -> 0 Puts; CuckooPageCache::setBucketRefSlot always marks dirty -> 1 Put
  ops.push_back(CFCalOp{
      "write_same_value_known_diff",
      {0, 5},
      {{0, {10, 20, 30, 40, 50, 60, 70, 80}}},
      {0},
      true,
  });

  // 8. 20 seeded random read/write commands (distinct values to verify Get/MultiGet/Put/Delete and 3 B delta)
  std::mt19937_64 rng(seed ^ 0xC0C0CAFEULL);
  std::vector<std::array<uint8_t, kBucketBytes>> shadow(kNumBuckets);
  shadow[0] = {10, 20, 30, 40, 50, 60, 70, 80};
  shadow[70] = {11, 22, 33, 44, 55, 66, 77, 88};

  for (uint32_t i = 0; i < 20; ++i) {
    uint32_t b1 = static_cast<uint32_t>(rng() % kNumBuckets);
    uint32_t b2 = static_cast<uint32_t>(rng() % kNumBuckets);
    CFCalOp op;
    op.label = "rand_" + std::to_string(i);
    if ((rng() & 3ULL) != 0ULL) {
      op.prefetch_buckets = {b1, b2};
    }
    op.reads = {b1, b2};
    if ((rng() & 1ULL) == 0ULL) {
      std::array<uint8_t, kBucketBytes> val{};
      for (uint8_t &byte : val) {
        byte = static_cast<uint8_t>((rng() % 255ULL) + 1ULL);
      }
      if (val == shadow[b1]) {
        val[0] = static_cast<uint8_t>((val[0] % 255U) + 1U);
      }
      shadow[b1] = val;
      op.writes.emplace_back(b1, val);
    }
    ops.push_back(std::move(op));
  }

  return ops;
}

/**
 * @brief Lightweight in-memory KV stub (used in stub mode and as read-count cross-check in RocksDB mode).
 */
class RefMemKV {
 public:
  explicit RefMemKV(std::string ns_key) : ns_key_(std::move(ns_key)) {}

  rocksdb::Status Get(const std::string &subkey, std::string *value) {
    stats_.get_count += 1;
    auto it = store_.find(subkey);
    if (it == store_.end()) return rocksdb::Status::NotFound();
    if (value != nullptr) *value = it->second;
    return rocksdb::Status::OK();
  }

  void MultiGet(const std::vector<std::string> &subkeys,
                std::vector<std::string> *values,
                std::vector<rocksdb::Status> *statuses) {
    stats_.multiget_calls += 1;
    stats_.multiget_keys += subkeys.size();
    values->assign(subkeys.size(), {});
    statuses->assign(subkeys.size(), rocksdb::Status::NotFound());
    for (size_t i = 0; i < subkeys.size(); ++i) {
      auto it = store_.find(subkeys[i]);
      if (it != store_.end()) {
        (*values)[i] = it->second;
        (*statuses)[i] = rocksdb::Status::OK();
      }
    }
  }

  void Put(const std::string &subkey, const std::string &value) {
    stats_.put_count += 1;
    stats_.write_bytes += kRocksDBInternalKeyFixedOverhead + ns_key_.size() + subkey.size() + value.size();
    store_[subkey] = value;
  }

  void Delete(const std::string &subkey) {
    stats_.delete_count += 1;
    stats_.write_bytes += kRocksDBInternalKeyFixedOverhead + ns_key_.size() + subkey.size();
    store_.erase(subkey);
  }

  const KVStats &stats() const { return stats_; }

 private:
  std::string ns_key_;
  KVStats stats_;
  std::map<std::string, std::string> store_;
};

/**
 * @brief Reference model mirroring Kvrocks `redis::CuckooPageCache` (filter_index=0, 6 B subkey, unconditional dirty).
 */
class CFPageCacheRef {
 public:
  CFPageCacheRef(RefMemKV *kv, uint8_t bucket_size, uint32_t page_size)
      : kv_(kv), bucket_size_(bucket_size), page_size_(page_size) {}

  rocksdb::Status PrefetchBuckets(uint16_t filter_index, uint32_t num_buckets,
                                  uint32_t bucket1_index, uint32_t bucket2_index) {
    BucketLocation loc1, loc2;
    auto s = Resolve(filter_index, num_buckets, bucket1_index, &loc1);
    if (!s.ok()) return s;
    s = Resolve(filter_index, num_buckets, bucket2_index, &loc2);
    if (!s.ok()) return s;

    std::vector<BucketLocation> missing;
    if (pages_.find(loc1.subkey) == pages_.end()) missing.push_back(loc1);
    if (loc2.subkey != loc1.subkey && pages_.find(loc2.subkey) == pages_.end()) {
      missing.push_back(loc2);
    }
    return LoadPages(missing);
  }

  rocksdb::Status GetBucketSlot(uint16_t filter_index, uint32_t num_buckets,
                                uint32_t bucket_index, uint32_t slot_idx, uint8_t *out) {
    BucketLocation loc;
    auto s = Resolve(filter_index, num_buckets, bucket_index, &loc);
    if (!s.ok()) return s;
    PageEntry *page = nullptr;
    s = LoadPage(loc, &page);
    if (!s.ok()) return s;
    *out = static_cast<uint8_t>(page->data[loc.offset + slot_idx]);
    return rocksdb::Status::OK();
  }

  rocksdb::Status SetBucketSlot(uint16_t filter_index, uint32_t num_buckets,
                                uint32_t bucket_index, uint32_t slot_idx, uint8_t val) {
    BucketLocation loc;
    auto s = Resolve(filter_index, num_buckets, bucket_index, &loc);
    if (!s.ok()) return s;
    PageEntry *page = nullptr;
    s = LoadPage(loc, &page);
    if (!s.ok()) return s;
    // Matches Kvrocks CuckooPageCache::setBucketRefSlot: unconditionally mark dirty
    page->data[loc.offset + slot_idx] = static_cast<char>(val);
    page->is_dirty = true;
    return rocksdb::Status::OK();
  }

  rocksdb::Status WriteBackDirtyPages() {
    for (const auto &[subkey, entry] : pages_) {
      if (!entry.is_dirty) continue;
      bool all_zero = std::all_of(entry.data.begin(), entry.data.end(), [](char c) { return c == 0; });
      if (all_zero) {
        if (entry.exists) kv_->Delete(subkey);
        continue;
      }
      kv_->Put(subkey, entry.data);
    }
    return rocksdb::Status::OK();
  }

 private:
  struct PageEntry {
    std::string data;
    bool exists = false;
    bool is_dirty = false;
  };
  struct BucketLocation {
    std::string subkey;
    uint32_t offset = 0;
    uint32_t expected_size = 0;
  };

  static std::string EncodeCFSubKey(uint16_t filter_index, uint32_t page_index) {
    // 6 B: 2 B filter_index + 4 B page_index (matches Kvrocks GetCuckooPageKey sub_key length)
    std::string key(6, '\0');
    key[0] = static_cast<char>((filter_index >> 8) & 0xFFU);
    key[1] = static_cast<char>(filter_index & 0xFFU);
    key[2] = static_cast<char>((page_index >> 24) & 0xFFU);
    key[3] = static_cast<char>((page_index >> 16) & 0xFFU);
    key[4] = static_cast<char>((page_index >> 8) & 0xFFU);
    key[5] = static_cast<char>(page_index & 0xFFU);
    return key;
  }

  rocksdb::Status Resolve(uint16_t filter_index, uint32_t num_buckets,
                          uint32_t bucket_index, BucketLocation *loc) const {
    if (bucket_size_ == 0 || num_buckets == 0 || bucket_index >= num_buckets) {
      return rocksdb::Status::Corruption("invalid bucket location");
    }
    uint32_t bpp = std::max<uint32_t>(1, page_size_ / bucket_size_);
    uint32_t page_idx = bucket_index / bpp;
    loc->subkey = EncodeCFSubKey(filter_index, page_idx);
    loc->offset = (bucket_index % bpp) * bucket_size_;
    uint32_t first = page_idx * bpp;
    loc->expected_size = std::min(bpp, num_buckets - first) * bucket_size_;
    return rocksdb::Status::OK();
  }

  rocksdb::Status LoadPage(const BucketLocation &loc, PageEntry **page) {
    auto it = pages_.find(loc.subkey);
    if (it != pages_.end()) {
      *page = &it->second;
      return rocksdb::Status::OK();
    }
    PageEntry entry;
    auto s = kv_->Get(loc.subkey, &entry.data);
    if (!s.ok() && !s.IsNotFound()) return s;
    if (s.IsNotFound()) {
      entry.data.assign(loc.expected_size, '\0');
      entry.exists = false;
    } else {
      if (entry.data.size() != loc.expected_size) {
        return rocksdb::Status::Corruption("invalid CF page size");
      }
      entry.exists = true;
    }
    auto res = pages_.emplace(loc.subkey, std::move(entry));
    *page = &res.first->second;
    return rocksdb::Status::OK();
  }

  rocksdb::Status LoadPages(const std::vector<BucketLocation> &locs) {
    if (locs.empty()) return rocksdb::Status::OK();
    if (locs.size() == 1) {
      PageEntry *page = nullptr;
      return LoadPage(locs[0], &page);
    }
    std::vector<std::string> keys;
    keys.reserve(locs.size());
    for (const auto &l : locs) keys.push_back(l.subkey);
    std::vector<std::string> values;
    std::vector<rocksdb::Status> statuses;
    kv_->MultiGet(keys, &values, &statuses);
    for (size_t i = 0; i < locs.size(); ++i) {
      PageEntry entry;
      if (statuses[i].IsNotFound()) {
        entry.data.assign(locs[i].expected_size, '\0');
        entry.exists = false;
      } else if (statuses[i].ok()) {
        if (values[i].size() != locs[i].expected_size) {
          return rocksdb::Status::Corruption("invalid CF page size");
        }
        entry.data = std::move(values[i]);
        entry.exists = true;
      } else {
        return statuses[i];
      }
      pages_.emplace(locs[i].subkey, std::move(entry));
    }
    return rocksdb::Status::OK();
  }

  RefMemKV *kv_;
  uint8_t bucket_size_;
  uint32_t page_size_;
  std::unordered_map<std::string, PageEntry> pages_;
};

inline KVStats DiffStats(const KVStats &after, const KVStats &before) {
  KVStats d;
  d.get_count = after.get_count - before.get_count;
  d.multiget_calls = after.multiget_calls - before.multiget_calls;
  d.multiget_keys = after.multiget_keys - before.multiget_keys;
  d.put_count = after.put_count - before.put_count;
  d.delete_count = after.delete_count - before.delete_count;
  d.write_bytes = after.write_bytes - before.write_bytes;
  return d;
}

#ifdef TOPK_SIM_USE_ROCKSDB
class CFBatchCounter : public rocksdb::WriteBatch::Handler {
 public:
  rocksdb::Status PutCF(uint32_t /*column_family_id*/, const rocksdb::Slice &key,
                        const rocksdb::Slice &value) override {
    puts += 1;
    write_bytes += key.size() + value.size();
    return rocksdb::Status::OK();
  }
  rocksdb::Status DeleteCF(uint32_t /*column_family_id*/, const rocksdb::Slice &key) override {
    deletes += 1;
    write_bytes += key.size();
    return rocksdb::Status::OK();
  }

  uint64_t puts = 0;
  uint64_t deletes = 0;
  uint64_t write_bytes = 0;
};
#endif

}  // namespace cf_cal_detail

/**
 * @brief Run CF page-storage calibration (CA-1).
 *
 * @param seed Fixed random seed driving random read/write ops.
 * @param[out] report Output calibration report.
 * @param kvrocks_conf Path to kvrocks.conf in RocksDB mode (ignored in stub mode).
 * @param base_db_dir Temp DB root directory in RocksDB mode (uses system temp dir if empty; auto-cleaned).
 * @return Execution status; returns OK with report->passed == false on comparison mismatch.
 */
inline rocksdb::Status RunCuckooFilterCalibration(uint64_t seed,
                                                  CFCalibrationReport *report,
                                                  const std::string &kvrocks_conf = {},
                                                  const std::string &base_db_dir = {}) {
  if (report == nullptr) {
    return rocksdb::Status::InvalidArgument("null CFCalibrationReport");
  }
  *report = CFCalibrationReport{};

  const Geometry geo{cf_cal_detail::kNumBuckets, cf_cal_detail::kBucketBytes, cf_cal_detail::kPageSize};
  const BucketPageLayout bl{cf_cal_detail::kPageSize};
  const HeapBlobLayout hl{};
  const auto ops = cf_cal_detail::BuildCalibrationOps(seed);

  auto fail_at = [&](size_t idx, const std::string &label, const std::string &detail) -> rocksdb::Status {
    std::ostringstream oss;
    oss << "op#" << idx << " (" << label << "): " << detail;
    report->first_mismatch = oss.str();
    report->passed = false;
    return rocksdb::Status::OK();
  };

#ifdef TOPK_SIM_USE_ROCKSDB
  if (kvrocks_conf.empty()) {
    return rocksdb::Status::InvalidArgument("kvrocks_conf is required for RocksDB CF calibration");
  }
  std::filesystem::path cal_dir =
      base_db_dir.empty() ? (std::filesystem::temp_directory_path() / "topk_sim_cf_cal")
                          : (std::filesystem::path(base_db_dir) / "_cf_cal");
  IsolatedStorageSession session(kvrocks_conf, cal_dir.string(), /*keep_db_dir=*/false);

  const std::string sim_user_key = "cf_cal_key";
  const std::string ref_user_key = "cf_cal_ref";  // Same length as sim_user_key (10 B) so ns_key lengths match
  KvrocksKV sim_kv(session.storage(), session.ctx(), sim_user_key, /*version=*/1);
  auto ms = sim_kv.ReserveMetadata();
  if (!ms.ok()) return ms;
  KvrocksKV ref_meta_kv(session.storage(), session.ctx(), ref_user_key, /*version=*/1);
  ms = ref_meta_kv.ReserveMetadata();
  if (!ms.ok()) return ms;

  const bool slot_id_encoded = session.storage()->IsSlotIdEncoded();
  const std::string ref_ns_key = ComposeNamespaceKey(kDefaultNamespace, ref_user_key, slot_id_encoded);

  // Reference model used for cross-checking or read-count fallback when Statistics is unavailable
  cf_cal_detail::RefMemKV ref_mem_kv(ref_user_key);
  auto db_stats = session.storage()->GetDB()->GetDBOptions().statistics;
  const bool has_db_stats = (db_stats != nullptr);
  KVStats real_cf_stats;

  for (size_t idx = 0; idx < ops.size(); ++idx) {
    const auto &op = ops[idx];
    const KVStats sim_before = sim_kv.stats();
    const KVStats ref_mem_before = ref_mem_kv.stats();

    // Left side: simulator TopKStore + BucketPageLayout (real RocksDB)
    std::vector<std::array<uint8_t, cf_cal_detail::kBucketBytes>> sim_reads;
    {
      TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false> store(&sim_kv, geo, bl, hl);
      if (!op.prefetch_buckets.empty()) {
        std::vector<uint64_t> cells(op.prefetch_buckets.begin(), op.prefetch_buckets.end());
        auto s = store.Prefetch(cells);
        if (!s.ok()) return s;
      }
      for (const auto &[b_idx, bytes] : op.writes) {
        auto s = store.WriteCell(b_idx, bytes.data());
        if (!s.ok()) return s;
      }
      for (uint32_t b_idx : op.reads) {
        std::array<uint8_t, cf_cal_detail::kBucketBytes> out{};
        auto s = store.ReadCell(b_idx, out.data());
        if (!s.ok()) return s;
        sim_reads.push_back(out);
      }
      auto batch = sim_kv.NewBatch();
      auto s = store.FlushTo(batch);
      if (!s.ok()) return s;
      s = sim_kv.Write(batch);
      if (!s.ok()) return s;
    }

    // Right side: real Kvrocks redis::CuckooPageCache (filter_index = 0)
    // Snapshot RocksDB Statistics Get/MultiGet tickers around the right-side execution
    uint64_t cf_stat_gets_before = 0;
    uint64_t cf_stat_mget_calls_before = 0;
    uint64_t cf_stat_mget_keys_before = 0;
    if (has_db_stats) {
      cf_stat_gets_before = db_stats->getTickerCount(rocksdb::Tickers::NUMBER_KEYS_READ);
      cf_stat_mget_calls_before = db_stats->getTickerCount(rocksdb::Tickers::NUMBER_MULTIGET_CALLS);
      cf_stat_mget_keys_before = db_stats->getTickerCount(rocksdb::Tickers::NUMBER_MULTIGET_KEYS_READ);
    }


    // Run Kvrocks CuckooPageCache
    std::vector<std::array<uint8_t, cf_cal_detail::kBucketBytes>> cf_reads;
    cf_cal_detail::CFBatchCounter cf_batch_counter;
    {
      redis::CuckooPageCache cf_cache(session.storage(), *session.ctx(), rocksdb::Slice(ref_ns_key),
                                      slot_id_encoded, /*version=*/1,
                                      cf_cal_detail::kBucketBytes, cf_cal_detail::kPageSize);
      if (op.prefetch_buckets.size() == 2) {
        auto s = cf_cache.PrefetchBuckets(cf_cal_detail::kFilterIndex, cf_cal_detail::kNumBuckets,
                                          op.prefetch_buckets[0], op.prefetch_buckets[1]);
        if (!s.ok()) return s;
      }
      for (const auto &[b_idx, bytes] : op.writes) {
        for (uint32_t slot = 0; slot < cf_cal_detail::kBucketBytes; ++slot) {
          auto s = cf_cache.SetBucketSlot(cf_cal_detail::kFilterIndex, cf_cal_detail::kNumBuckets,
                                          b_idx, slot, bytes[slot]);
          if (!s.ok()) return s;
        }
      }
      for (uint32_t b_idx : op.reads) {
        std::array<uint8_t, cf_cal_detail::kBucketBytes> out{};
        for (uint32_t slot = 0; slot < cf_cal_detail::kBucketBytes; ++slot) {
          auto s = cf_cache.GetBucketSlot(cf_cal_detail::kFilterIndex, cf_cal_detail::kNumBuckets,
                                          b_idx, slot, &out[slot]);
          if (!s.ok()) return s;
        }
        cf_reads.push_back(out);
      }
      auto batch = session.storage()->GetWriteBatchBase();
      auto s = cf_cache.WriteBackDirtyPages(batch.Get());
      if (!s.ok()) return s;
      s = batch->GetWriteBatch()->Iterate(&cf_batch_counter);
      if (!s.ok()) return s;
      s = session.storage()->Write(*session.ctx(), session.storage()->DefaultWriteOptions(),
                                   batch->GetWriteBatch());
      if (!s.ok()) return s;
    }

    uint64_t cf_real_gets = 0;
    uint64_t cf_real_mget_calls = 0;
    uint64_t cf_real_mget_keys = 0;
    if (has_db_stats) {
      cf_real_gets = db_stats->getTickerCount(rocksdb::Tickers::NUMBER_KEYS_READ) - cf_stat_gets_before;
      cf_real_mget_calls =
          db_stats->getTickerCount(rocksdb::Tickers::NUMBER_MULTIGET_CALLS) - cf_stat_mget_calls_before;
      cf_real_mget_keys =
          db_stats->getTickerCount(rocksdb::Tickers::NUMBER_MULTIGET_KEYS_READ) - cf_stat_mget_keys_before;
    }

    // Run reference model in parallel for cross-checking (and fallback if Statistics is unavailable)
    // Run reference model
    {
      cf_cal_detail::CFPageCacheRef ref_cache(&ref_mem_kv, cf_cal_detail::kBucketBytes, cf_cal_detail::kPageSize);
      if (op.prefetch_buckets.size() == 2) {
        auto s = ref_cache.PrefetchBuckets(cf_cal_detail::kFilterIndex, cf_cal_detail::kNumBuckets,
                                           op.prefetch_buckets[0], op.prefetch_buckets[1]);
        if (!s.ok()) return s;
      }
      for (const auto &[b_idx, bytes] : op.writes) {
        for (uint32_t slot = 0; slot < cf_cal_detail::kBucketBytes; ++slot) {
          auto s = ref_cache.SetBucketSlot(cf_cal_detail::kFilterIndex, cf_cal_detail::kNumBuckets,
                                           b_idx, slot, bytes[slot]);
          if (!s.ok()) return s;
        }
      }
      for (uint32_t b_idx : op.reads) {
        for (uint32_t slot = 0; slot < cf_cal_detail::kBucketBytes; ++slot) {
          uint8_t dummy = 0;
          auto s = ref_cache.GetBucketSlot(cf_cal_detail::kFilterIndex, cf_cal_detail::kNumBuckets,
                                           b_idx, slot, &dummy);
          if (!s.ok()) return s;
        }
      }
      auto s = ref_cache.WriteBackDirtyPages();
      if (!s.ok()) return s;
    }

    const KVStats d_sim = cf_cal_detail::DiffStats(sim_kv.stats(), sim_before);
    const KVStats d_ref_mem = cf_cal_detail::DiffStats(ref_mem_kv.stats(), ref_mem_before);
    const uint64_t rhs_gets = has_db_stats ? cf_real_gets : d_ref_mem.get_count;
    const uint64_t rhs_mget_calls = has_db_stats ? cf_real_mget_calls : d_ref_mem.multiget_calls;
    const uint64_t rhs_mget_keys = has_db_stats ? cf_real_mget_keys : d_ref_mem.multiget_keys;

    real_cf_stats.get_count += rhs_gets;
    real_cf_stats.multiget_calls += rhs_mget_calls;
    real_cf_stats.multiget_keys += rhs_mget_keys;
    real_cf_stats.put_count += cf_batch_counter.puts;
    real_cf_stats.delete_count += cf_batch_counter.deletes;
    real_cf_stats.write_bytes += cf_batch_counter.write_bytes;

    if (sim_reads != cf_reads) {
      return fail_at(idx, op.label, "bucket read bytes mismatch between TopKStore and redis::CuckooPageCache");
    }
    if (d_sim.get_count != rhs_gets ||
        d_sim.multiget_calls != rhs_mget_calls ||
        d_sim.multiget_keys != rhs_mget_keys) {
      return fail_at(idx, op.label, "Get/MultiGet count mismatch against real CuckooPageCache");
    }
    if (has_db_stats && (rhs_gets != d_ref_mem.get_count ||
                         rhs_mget_calls != d_ref_mem.multiget_calls ||
                         rhs_mget_keys != d_ref_mem.multiget_keys)) {
      return fail_at(idx, op.label, "real CuckooPageCache read stats diverged from reference model");
    }
    if (op.expect_same_value_diff) {
      if (d_sim.put_count != 0 || d_sim.delete_count != 0 ||
          cf_batch_counter.puts != 1 || cf_batch_counter.deletes != 0) {
        return fail_at(idx, op.label,
                       "same-value write expected sim(0 put, 0 del) vs real CF(1 put, 0 del)");
      }
      report->verified_same_value_diff = true;
    } else {
      if (d_sim.put_count != cf_batch_counter.puts || d_sim.delete_count != cf_batch_counter.deletes) {
        return fail_at(idx, op.label, "Put/Delete count mismatch between TopKStore and redis::CuckooPageCache");
      }
      const uint64_t expected_diff =
          (cf_batch_counter.puts + cf_batch_counter.deletes) * cf_cal_detail::kSubKeyLenDiffBytes;
      if (d_sim.write_bytes != cf_batch_counter.write_bytes + expected_diff) {
        return fail_at(idx, op.label,
                       "write_bytes diff mismatch (expected exactly +3 B per record for 9 B vs 6 B subkey)");
      }
    }
    report->commands_checked += 1;
  }

  report->verified_real_cf = true;
  report->verified_real_cf_reads = has_db_stats;
  report->simulator_stats = sim_kv.stats();
  report->kvrocks_stats = real_cf_stats;
  report->passed = (report->commands_checked == ops.size() && report->verified_same_value_diff);
  return rocksdb::Status::OK();

#else
  (void)kvrocks_conf;
  (void)base_db_dir;
  const std::string user_key = "cf_cal_key";
  KvrocksKV sim_kv(user_key, /*version=*/1);
  cf_cal_detail::RefMemKV ref_kv(user_key);

  for (size_t idx = 0; idx < ops.size(); ++idx) {
    const auto &op = ops[idx];
    const KVStats sim_before = sim_kv.stats();
    const KVStats ref_before = ref_kv.stats();

    std::vector<std::array<uint8_t, cf_cal_detail::kBucketBytes>> sim_reads;
    {
      TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false> store(&sim_kv, geo, bl, hl);
      if (!op.prefetch_buckets.empty()) {
        std::vector<uint64_t> cells(op.prefetch_buckets.begin(), op.prefetch_buckets.end());
        auto s = store.Prefetch(cells);
        if (!s.ok()) return s;
      }
      for (const auto &[b_idx, bytes] : op.writes) {
        auto s = store.WriteCell(b_idx, bytes.data());
        if (!s.ok()) return s;
      }
      for (uint32_t b_idx : op.reads) {
        std::array<uint8_t, cf_cal_detail::kBucketBytes> out{};
        auto s = store.ReadCell(b_idx, out.data());
        if (!s.ok()) return s;
        sim_reads.push_back(out);
      }
      auto batch = sim_kv.NewBatch();
      auto s = store.FlushTo(batch);
      if (!s.ok()) return s;
      s = sim_kv.Write(batch);
      if (!s.ok()) return s;
    }

    std::vector<std::array<uint8_t, cf_cal_detail::kBucketBytes>> ref_reads;
    {
      cf_cal_detail::CFPageCacheRef ref_cache(&ref_kv, cf_cal_detail::kBucketBytes, cf_cal_detail::kPageSize);
      if (op.prefetch_buckets.size() == 2) {
        auto s = ref_cache.PrefetchBuckets(cf_cal_detail::kFilterIndex, cf_cal_detail::kNumBuckets,
                                           op.prefetch_buckets[0], op.prefetch_buckets[1]);
        if (!s.ok()) return s;
      }
      for (const auto &[b_idx, bytes] : op.writes) {
        for (uint32_t slot = 0; slot < cf_cal_detail::kBucketBytes; ++slot) {
          auto s = ref_cache.SetBucketSlot(cf_cal_detail::kFilterIndex, cf_cal_detail::kNumBuckets,
                                           b_idx, slot, bytes[slot]);
          if (!s.ok()) return s;
        }
      }
      for (uint32_t b_idx : op.reads) {
        std::array<uint8_t, cf_cal_detail::kBucketBytes> out{};
        for (uint32_t slot = 0; slot < cf_cal_detail::kBucketBytes; ++slot) {
          auto s = ref_cache.GetBucketSlot(cf_cal_detail::kFilterIndex, cf_cal_detail::kNumBuckets,
                                           b_idx, slot, &out[slot]);
          if (!s.ok()) return s;
        }
        ref_reads.push_back(out);
      }
      auto s = ref_cache.WriteBackDirtyPages();
      if (!s.ok()) return s;
    }

    const KVStats d_sim = cf_cal_detail::DiffStats(sim_kv.stats(), sim_before);
    const KVStats d_ref = cf_cal_detail::DiffStats(ref_kv.stats(), ref_before);

    if (sim_reads != ref_reads) {
      return fail_at(idx, op.label, "bucket read bytes mismatch");
    }
    if (d_sim.get_count != d_ref.get_count ||
        d_sim.multiget_calls != d_ref.multiget_calls ||
        d_sim.multiget_keys != d_ref.multiget_keys) {
      return fail_at(idx, op.label, "Get/MultiGet count mismatch");
    }
    if (op.expect_same_value_diff) {
      if (d_sim.put_count != 0 || d_sim.delete_count != 0 ||
          d_ref.put_count != 1 || d_ref.delete_count != 0) {
        return fail_at(idx, op.label,
                       "same-value write expected sim(0 put, 0 del) vs CF ref(1 put, 0 del)");
      }
      report->verified_same_value_diff = true;
    } else {
      if (d_sim.put_count != d_ref.put_count || d_sim.delete_count != d_ref.delete_count) {
        return fail_at(idx, op.label, "Put/Delete count mismatch");
      }
      const uint64_t expected_diff =
          (d_ref.put_count + d_ref.delete_count) * cf_cal_detail::kSubKeyLenDiffBytes;
      if (d_sim.write_bytes != d_ref.write_bytes + expected_diff) {
        return fail_at(idx, op.label,
                       "write_bytes diff mismatch (expected exactly +3 B per record for 9 B vs 6 B subkey)");
      }
    }
    report->commands_checked += 1;
  }

  report->verified_real_cf = false;
  report->simulator_stats = sim_kv.stats();
  report->kvrocks_stats = ref_kv.stats();
  report->passed = (report->commands_checked == ops.size() && report->verified_same_value_diff);
  return rocksdb::Status::OK();
#endif
}

}  // namespace topk_sim
