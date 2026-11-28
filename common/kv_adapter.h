/**
 * @file kv_adapter.h
 * @brief KV 适配层契约（KVBackend concept）、统计口径（KVStats）、每组隔离存储会话与嵌入式 KvrocksKV。
 *
 * - 未定义 TOPK_SIM_USE_ROCKSDB 时：KvrocksKV 使用进程内有序映射模拟读写并记录操作日志，供阶段 1–3 逻辑验证。
 * - 定义 TOPK_SIM_USE_ROCKSDB 时：通过 IsolatedStorageSession 为每组配型独立创建空 db_dir 并按 kvrocks.conf
 *   打开 engine::Storage，KvrocksKV 直接经 InternalKey 转发至真实 RocksDB，退出时关闭并清理目录。
 */
#pragma once

#include <chrono>
#include <concepts>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/rocksdb_stub.h"

#ifdef TOPK_SIM_USE_ROCKSDB
#include <rocksdb/statistics.h>

#include "config/config.h"
#include "storage/redis_metadata.h"
#include "storage/storage.h"
#endif

namespace topk_sim {

/// @brief Kvrocks InternalKey 固定头部字节数（1 Byte ns_len + 11 Byte "__namespace" + 4 Byte key_len + 8 Byte version = 24 Byte）。
/// 用于进程内内存桩与真实 RocksDB InternalKey 长度严格对齐，确保双轨 write_bytes 逐字节一致。
inline constexpr uint64_t kRocksDBInternalKeyFixedOverhead = 24;

/**
 * @brief KV 适配层采集的逻辑操作统计，仅覆盖当前 TopK 实例发出的操作。
 */
struct KVStats {
  uint64_t get_count = 0;       ///< 单点 Get 调用次数。
  uint64_t multiget_calls = 0;  ///< MultiGet 批量调用次数。
  uint64_t multiget_keys = 0;   ///< MultiGet 请求的键总数。
  uint64_t put_count = 0;       ///< WriteBatch 中 Put 记录条数。
  uint64_t delete_count = 0;    ///< WriteBatch 中 Delete 记录条数。
  uint64_t write_bytes = 0;     ///< 累计提交给 RocksDB WriteBatch 的真实字节数（Put: internal_key + value；Delete: internal_key）。

  bool operator==(const KVStats &) const = default;
};

/**
 * @brief 单次 KV 操作日志条目，用于前置校准（R13）逐条核对操作序列。
 */
struct KVOpRecord {
  enum class Type { kGet, kMultiGet, kPut, kDelete };

  Type type = Type::kGet;
  std::vector<std::string> keys;  ///< Get/Put/Delete 为单元素，MultiGet 为批量键列表。
  std::string value;              ///< 仅 kPut 记录写入的完整字节值。

  bool operator==(const KVOpRecord &) const = default;
};

/**
 * @brief RocksDB 底层计数器快照，用于在预热结束后按差值计算稳态 block cache 命中率与物理写字节。
 */
struct RocksDBStatsSnapshot {
  bool valid = false;
  uint64_t block_cache_hit = 0;
  uint64_t block_cache_miss = 0;
  uint64_t compact_write_bytes = 0;
  uint64_t wal_file_bytes = 0;
  uint64_t flush_write_bytes = 0;
};

/**
 * @brief RocksDB 空间统计快照（Flush 后、可选全量 CompactRange 后与 PrimarySubkey CF 逻辑数据量）。
 */
struct SpaceMetricsSnapshot {
  bool valid = false;
  uint64_t logical_data_bytes = 0;
  uint64_t sst_bytes_after_flush = 0;
  uint64_t live_bytes_after_flush = 0;
  bool has_compact_space = false;
  uint64_t sst_bytes_after_compact = 0;
  uint64_t live_bytes_after_compact = 0;
  bool has_bucket_util = false;
  uint64_t allocated_bucket_pages = 0;
  uint64_t nonempty_buckets = 0;
  uint64_t allocated_bucket_value_bytes = 0;
  uint64_t allocated_bucket_kv_bytes = 0;
};

/**
 * @brief 按定长桶字节数切片统计单个 'B' 记录中非全 0 桶的数量（仅处理完整桶）。
 */
inline uint64_t CountNonEmptyBuckets(std::string_view value, uint32_t cell_bytes) {
  if (cell_bytes == 0) return 0;
  const size_t stride = static_cast<size_t>(cell_bytes);
  const size_t num_buckets = value.size() / stride;
  uint64_t nonempty = 0;
  for (size_t i = 0; i < num_buckets; ++i) {
    const size_t base = i * stride;
    for (size_t j = 0; j < stride; ++j) {
      if (value[base + j] != '\0') {
        nonempty += 1;
        break;
      }
    }
  }
  return nonempty;
}

/**
 * @brief KV 后端 concept：包装层 TopKStore 仅允许依赖以下 6 个读写接口与 stats()。
 * @tparam KV 具体的 KV 适配器类型。
 */
template <class KV>
concept KVBackend = requires(KV &kv,
                             typename KV::Batch &batch,
                             const std::string &subkey,
                             const std::string &value,
                             std::string *out_value,
                             const std::vector<std::string> &subkeys,
                             std::vector<std::string> *values,
                             std::vector<rocksdb::Status> *statuses) {
  typename KV::Batch;
  { kv.Get(subkey, out_value) } -> std::same_as<rocksdb::Status>;
  { kv.MultiGet(subkeys, values, statuses) } -> std::same_as<void>;
  { kv.NewBatch() } -> std::same_as<typename KV::Batch>;
  { kv.Put(batch, subkey, value) } -> std::same_as<rocksdb::Status>;
  { kv.Delete(batch, subkey) } -> std::same_as<rocksdb::Status>;
  { kv.Write(batch) } -> std::same_as<rocksdb::Status>;
  { kv.ReserveMetadata() } -> std::same_as<rocksdb::Status>;
  { kv.stats() } -> std::same_as<const KVStats &>;
};

#ifdef TOPK_SIM_USE_ROCKSDB

/**
 * @brief 每组实验独立的嵌入式 kvrocks 存储会话（RAII）。
 *
 * 消除跨组暖 key、block cache 残留与后台 compaction 串扰：
 * - 构造前清空并新建独立 db_dir；
 * - 加载真实 kvrocks.conf 并仅改写 db_dir（不沿用 test_base.h 测试选项）；
 * - 析构时先释放 Context 与 Storage（CloseDB），再删除临时 db_dir。
 */
class IsolatedStorageSession {
 public:
  /**
   * @brief 打开独立的嵌入式 engine::Storage 实例。
   * @param conf_path kvrocks.conf 文件路径。
   * @param db_dir 本组实验专属的数据库目录。
   * @param keep_db_dir 为 true 时析构保留目录便于排查，默认 false 自动清理。
   */
  IsolatedStorageSession(const std::string &conf_path,
                         std::string db_dir,
                         bool keep_db_dir = false)
      : db_dir_(std::move(db_dir)), keep_db_dir_(keep_db_dir) {
    std::error_code ec;
    std::filesystem::remove_all(db_dir_, ec);
    std::filesystem::create_directories(db_dir_, ec);
    if (ec) {
      throw std::runtime_error("Failed to prepare db_dir " + db_dir_ + ": " + ec.message());
    }

    auto load_s = config_.Load(CLIOptions(conf_path));
    if (!load_s.IsOK()) {
      throw std::runtime_error("Failed to load kvrocks.conf (" + conf_path + "): " + load_s.Msg());
    }
    config_.db_dir = db_dir_;
    config_.dir = db_dir_;

    storage_ = std::make_unique<engine::Storage>(&config_);
    auto open_s = storage_->Open();
    if (!open_s.IsOK()) {
      throw std::runtime_error("Failed to open engine::Storage at " + db_dir_ + ": " + open_s.Msg());
    }
    ctx_ = std::make_unique<engine::Context>(storage_.get());
  }

  IsolatedStorageSession(const IsolatedStorageSession &) = delete;
  IsolatedStorageSession &operator=(const IsolatedStorageSession &) = delete;

  ~IsolatedStorageSession() {
    ctx_.reset();
    if (storage_) {
      storage_->CloseDB();
      storage_.reset();
    }
    if (!keep_db_dir_ && !db_dir_.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(db_dir_, ec);
    }
  }

  engine::Storage *storage() { return storage_.get(); }
  engine::Context *ctx() { return ctx_.get(); }
  const std::string &db_dir() const { return db_dir_; }

  /**
   * @brief 采集当前 RocksDB Statistics 累计计数快照（供预热前后做差）。
   */
  RocksDBStatsSnapshot SnapshotRocksDBStats() const {
    RocksDBStatsSnapshot snap;
    if (!storage_ || !storage_->GetDB()) return snap;
    auto stats = storage_->GetDB()->GetDBOptions().statistics;
    if (!stats) return snap;
    snap.valid = true;
    snap.block_cache_hit = stats->getTickerCount(rocksdb::Tickers::BLOCK_CACHE_HIT);
    snap.block_cache_miss = stats->getTickerCount(rocksdb::Tickers::BLOCK_CACHE_MISS);
    snap.compact_write_bytes = stats->getTickerCount(rocksdb::Tickers::COMPACT_WRITE_BYTES);
    snap.wal_file_bytes = stats->getTickerCount(rocksdb::Tickers::WAL_FILE_BYTES);
    snap.flush_write_bytes = stats->getTickerCount(rocksdb::Tickers::FLUSH_WRITE_BYTES);
    return snap;
  }

  /**
   * @brief 调用 RocksDB WaitForCompact 等待运行中及已排队的后台 compaction / flush 结束。
   * @param timeout 最长等待时间，防止异常情况下无限阻塞。
   * @return 后台任务全部完成返回 true，超时或异常返回 false。
   */
  bool WaitForBackgroundCompactions(
      std::chrono::milliseconds timeout = std::chrono::seconds(60)) const {
    if (!storage_ || !storage_->GetDB()) return true;
    rocksdb::WaitForCompactOptions wait_opts;
    wait_opts.abort_on_pause = true;
    wait_opts.flush = false;
    wait_opts.wait_for_purge = false;
    wait_opts.close_db = false;
    wait_opts.timeout = std::chrono::duration_cast<std::chrono::microseconds>(timeout);
    auto s = storage_->GetDB()->WaitForCompact(wait_opts);
    return s.ok();
  }

  /**
   * @brief 读取 PrimarySubkey CF 当前的 SST 总字节数（用于运行期峰值采样）。
   */
  bool QueryCurrentSstBytes(uint64_t *out_bytes) const {
    if (out_bytes == nullptr || !storage_ || !storage_->GetDB()) return false;
    auto *primary_cf = storage_->GetCFHandle(ColumnFamilyID::PrimarySubkey);
    if (primary_cf == nullptr) return false;
    return storage_->GetDB()->GetIntProperty(
        primary_cf, rocksdb::DB::Properties::kTotalSstFilesSize, out_bytes);
  }

  /**
   * @brief 运行结束后采集 PrimarySubkey CF 的空间大小与逻辑数据量。
   *
   * 调用时机必须在 SnapshotRocksDBStats() 之后，避免人为 Flush 与 CompactRange 污染实测写入统计。
   * @param run_full_compact 为 true 时在 Flush 后再执行全量 CompactRange 并复测 SST 与有效数据量。
   */
  SpaceMetricsSnapshot CollectSpaceMetrics(bool run_full_compact, uint32_t cell_bytes = 0) const {
    SpaceMetricsSnapshot snap;
    if (!storage_ || !storage_->GetDB()) return snap;
    auto *db = storage_->GetDB();
    auto *primary_cf = storage_->GetCFHandle(ColumnFamilyID::PrimarySubkey);
    if (primary_cf == nullptr) return snap;

    rocksdb::FlushOptions flush_opts;
    flush_opts.wait = true;
    auto fs = storage_->FlushMemTable(primary_cf, flush_opts);
    if (!fs.ok()) return snap;

    (void)db->GetIntProperty(primary_cf, rocksdb::DB::Properties::kTotalSstFilesSize,
                             &snap.sst_bytes_after_flush);
    (void)db->GetIntProperty(primary_cf, rocksdb::DB::Properties::kEstimateLiveDataSize,
                             &snap.live_bytes_after_flush);

    if (run_full_compact) {
      auto cs = storage_->Compact(primary_cf, nullptr, nullptr);
      if (cs.ok()) {
        (void)WaitForBackgroundCompactions();
        (void)db->GetIntProperty(primary_cf, rocksdb::DB::Properties::kTotalSstFilesSize,
                                 &snap.sst_bytes_after_compact);
        (void)db->GetIntProperty(primary_cf, rocksdb::DB::Properties::kEstimateLiveDataSize,
                                 &snap.live_bytes_after_compact);
        snap.has_compact_space = true;
      }
    }

    engine::Context scan_ctx(storage_.get());
    auto read_opts = scan_ctx.DefaultScanOptions();
    std::unique_ptr<rocksdb::Iterator> it(storage_->NewIterator(scan_ctx, read_opts, primary_cf));
    uint64_t logical_bytes = 0;
    uint64_t bucket_pages = 0;
    uint64_t nonempty_buckets = 0;
    uint64_t bucket_value_bytes = 0;
    uint64_t bucket_kv_bytes = 0;
    const bool slot_id_encoded = storage_->IsSlotIdEncoded();
    for (it->SeekToFirst(); it->Valid(); it->Next()) {
      const uint64_t key_bytes = it->key().size();
      const uint64_t val_bytes = it->value().size();
      logical_bytes += key_bytes + val_bytes;
      if (cell_bytes > 0) {
        auto subkey = InternalKey(it->key(), slot_id_encoded).GetSubKey();
        if (!subkey.empty() && subkey[0] == 'B') {
          bucket_pages += 1;
          bucket_value_bytes += val_bytes;
          bucket_kv_bytes += key_bytes + val_bytes;
          nonempty_buckets += CountNonEmptyBuckets(it->value().ToStringView(), cell_bytes);
        }
      }
    }
    if (it->status().ok()) {
      snap.logical_data_bytes = logical_bytes;
      snap.valid = true;
      if (cell_bytes > 0) {
        snap.has_bucket_util = true;
        snap.allocated_bucket_pages = bucket_pages;
        snap.nonempty_buckets = nonempty_buckets;
        snap.allocated_bucket_value_bytes = bucket_value_bytes;
        snap.allocated_bucket_kv_bytes = bucket_kv_bytes;
      }
    }
    return snap;
  }

  /**
   * @brief 将完整的 RocksDB Statistics（全部 ticker 与 histogram 明细）导出到指定文件。
   * @param out_path 输出文件路径（通常为 db_dir/rocksdb_stats.txt）。
   * @return 写入成功返回 true。
   */
  bool DumpRocksDBStats(const std::string &out_path) const {
    if (!storage_ || !storage_->GetDB()) return false;
    auto stats = storage_->GetDB()->GetDBOptions().statistics;
    if (!stats) return false;
    std::ofstream ofs(out_path);
    if (!ofs.is_open()) return false;
    ofs << stats->ToString();
    return true;
  }

 private:
  std::string db_dir_;
  bool keep_db_dir_ = false;
  Config config_;
  std::unique_ptr<engine::Storage> storage_;
  std::unique_ptr<engine::Context> ctx_;
};

/**
 * @brief 嵌入式 kvrocks 存储适配器（真实 engine::Storage 后端）。
 *
 * @warning 点查 Get 使用 ctx_->GetReadOptions()，MultiGet 使用 ctx_->DefaultMultiGetOptions()，
 *          不得使用 DefaultScanOptions()（PR #3481 Copilot 评论 r3186173635）。
 */
class KvrocksKV {
 public:
  struct BatchWrapper {
    explicit BatchWrapper(ObserverOrUniquePtr<rocksdb::WriteBatchBase> r) : raw(std::move(r)) {}
    ObserverOrUniquePtr<rocksdb::WriteBatchBase> raw;
    uint64_t pending_puts = 0;
    uint64_t pending_deletes = 0;
    uint64_t pending_write_bytes = 0;
    std::vector<KVOpRecord> pending_ops;
  };

  using Batch = std::unique_ptr<BatchWrapper>;

  KvrocksKV(engine::Storage *storage,
            engine::Context *ctx,
            std::string user_key,
            uint64_t version)
      : storage_(storage),
        ctx_(ctx),
        version_(version),
        slot_id_encoded_(storage != nullptr ? storage->IsSlotIdEncoded() : false),
        ns_key_(ComposeNamespaceKey(kDefaultNamespace, user_key, slot_id_encoded_)),
        default_cf_(storage != nullptr ? storage->GetCFHandle(ColumnFamilyID::PrimarySubkey) : nullptr) {}

  /**
   * @brief 向 metadata 列族写入与当前 version_ 对齐的合法 Metadata。
   *
   * 防止 RocksDB compaction 时 Kvrocks SubKeyFilter 将全部 subkey 判定为无主孤儿键并删除。
   */
  rocksdb::Status ReserveMetadata() {
    if (storage_ == nullptr || ctx_ == nullptr) {
      return rocksdb::Status::InvalidArgument("null storage or ctx");
    }
    auto *meta_cf = storage_->GetCFHandle(ColumnFamilyID::Metadata);
    if (meta_cf == nullptr) {
      return rocksdb::Status::InvalidArgument("null metadata cf");
    }
    Metadata meta(kRedisCuckooFilter, /*generate_version=*/false);
    meta.expire = 0;
    meta.version = version_;
    meta.size = 1;
    std::string encoded;
    meta.Encode(&encoded);

    auto batch = storage_->GetWriteBatchBase();
    auto s = batch->Put(meta_cf, ns_key_, encoded);
    if (!s.ok()) return s;
    return storage_->Write(*ctx_, storage_->DefaultWriteOptions(), batch->GetWriteBatch());
  }

  rocksdb::Status Get(const std::string &subkey, std::string *value) {
    stats_.get_count += 1;
    if (record_ops_) {
      op_log_.push_back(KVOpRecord{KVOpRecord::Type::kGet, {subkey}, {}});
    }
    std::string internal_key = EncodeSubKey(subkey);
    return storage_->Get(*ctx_, ctx_->GetReadOptions(), default_cf_, internal_key, value);
  }

  void MultiGet(const std::vector<std::string> &subkeys,
                std::vector<std::string> *values,
                std::vector<rocksdb::Status> *statuses) {
    stats_.multiget_calls += 1;
    stats_.multiget_keys += subkeys.size();
    if (record_ops_) {
      op_log_.push_back(KVOpRecord{KVOpRecord::Type::kMultiGet, subkeys, {}});
    }

    std::vector<std::string> encoded_keys;
    std::vector<rocksdb::Slice> slices;
    encoded_keys.reserve(subkeys.size());
    slices.reserve(subkeys.size());
    for (const auto &sk : subkeys) {
      encoded_keys.push_back(EncodeSubKey(sk));
      slices.emplace_back(encoded_keys.back());
    }

    std::vector<rocksdb::PinnableSlice> pinned(subkeys.size());
    statuses->assign(subkeys.size(), rocksdb::Status::OK());
    storage_->MultiGet(*ctx_, ctx_->DefaultMultiGetOptions(), default_cf_, slices.size(),
                       slices.data(), pinned.data(), statuses->data());

    values->resize(subkeys.size());
    for (size_t i = 0; i < subkeys.size(); ++i) {
      if ((*statuses)[i].ok()) {
        (*values)[i].assign(pinned[i].data(), pinned[i].size());
      } else {
        (*values)[i].clear();
      }
    }
  }

  Batch NewBatch() {
    return std::make_unique<BatchWrapper>(storage_->GetWriteBatchBase());
  }

  rocksdb::Status Put(Batch &batch, const std::string &subkey, const std::string &value) {
    if (!batch) return rocksdb::Status::InvalidArgument("null batch");
    std::string internal_key = EncodeSubKey(subkey);
    auto s = batch->raw->Put(default_cf_, internal_key, value);
    if (!s.ok()) return s;
    batch->pending_puts += 1;
    batch->pending_write_bytes += internal_key.size() + value.size();
    if (record_ops_) {
      batch->pending_ops.push_back(KVOpRecord{KVOpRecord::Type::kPut, {subkey}, value});
    }
    return rocksdb::Status::OK();
  }

  rocksdb::Status Delete(Batch &batch, const std::string &subkey) {
    if (!batch) return rocksdb::Status::InvalidArgument("null batch");
    std::string internal_key = EncodeSubKey(subkey);
    auto s = batch->raw->Delete(default_cf_, internal_key);
    if (!s.ok()) return s;
    batch->pending_deletes += 1;
    batch->pending_write_bytes += internal_key.size();
    if (record_ops_) {
      batch->pending_ops.push_back(KVOpRecord{KVOpRecord::Type::kDelete, {subkey}, {}});
    }
    return rocksdb::Status::OK();
  }

  rocksdb::Status Write(Batch &batch) {
    if (!batch) return rocksdb::Status::InvalidArgument("null batch");
    auto s = storage_->Write(*ctx_, storage_->DefaultWriteOptions(), batch->raw->GetWriteBatch());
    if (!s.ok()) return s;
    stats_.put_count += batch->pending_puts;
    stats_.delete_count += batch->pending_deletes;
    stats_.write_bytes += batch->pending_write_bytes;
    if (record_ops_) {
      op_log_.insert(op_log_.end(),
                     std::make_move_iterator(batch->pending_ops.begin()),
                     std::make_move_iterator(batch->pending_ops.end()));
    }
    batch->pending_puts = 0;
    batch->pending_deletes = 0;
    batch->pending_write_bytes = 0;
    batch->pending_ops.clear();
    return rocksdb::Status::OK();
  }

  const KVStats &stats() const { return stats_; }
  void ResetStats() { stats_ = {}; }
  void SetRecordOps(bool enable) { record_ops_ = enable; }
  const std::vector<KVOpRecord> &op_log() const { return op_log_; }
  void ClearOpLog() { op_log_.clear(); }

 private:
  std::string EncodeSubKey(const std::string &subkey) const {
    return InternalKey(ns_key_, subkey, version_, slot_id_encoded_).Encode();
  }

  engine::Storage *storage_ = nullptr;
  engine::Context *ctx_ = nullptr;
  uint64_t version_ = 0;
  bool slot_id_encoded_ = false;
  std::string ns_key_;
  rocksdb::ColumnFamilyHandle *default_cf_ = nullptr;
  KVStats stats_;
  bool record_ops_ = false;
  std::vector<KVOpRecord> op_log_;
};

#else

/**
 * @brief 非 RocksDB 模式下的空会话占位（保持 RunStream 隔离代码路径统一）。
 */
class IsolatedStorageSession {
 public:
  IsolatedStorageSession(const std::string & /*conf_path*/,
                         std::string /*db_dir*/,
                         bool /*keep_db_dir*/ = false) {}

  RocksDBStatsSnapshot SnapshotRocksDBStats() const { return {}; }
  bool WaitForBackgroundCompactions(
      std::chrono::milliseconds /*timeout*/ = std::chrono::seconds(60)) const {
    return true;
  }
  bool QueryCurrentSstBytes(uint64_t * /*out_bytes*/) const { return false; }
  SpaceMetricsSnapshot CollectSpaceMetrics(bool /*run_full_compact*/, uint32_t /*cell_bytes*/ = 0) const {
    return {};
  }
  bool DumpRocksDBStats(const std::string & /*out_path*/) const { return false; }
};

/**
 * @brief 进程内键值存储适配器（阶段 1–3 逻辑验证与校准用）。
 */
class KvrocksKV {
 public:
  struct PendingWrite {
    bool is_delete = false;
    std::string subkey;
    std::string value;
  };

  class LocalBatch : public rocksdb::WriteBatchBase {
   public:
    std::vector<PendingWrite> ops;
  };

  /// @brief 与 kvrocks 写入路径对齐的 WriteBatch 句柄类型。
  using Batch = std::unique_ptr<LocalBatch>;

  KvrocksKV() = default;

  /**
   * @brief 绑定单个 TopK 实例的命名空间键与 MVCC 版本号。
   * @param ns_key 经 ComposeNamespaceKey 编码后的顶层键。
   * @param version 从 metadata 列族读出的当前版本号，用于按版本隔离旧数据。
   */
  KvrocksKV(std::string ns_key, uint64_t version)
      : ns_key_(std::move(ns_key)), version_(version) {}

  /// @brief 内存模式下无需向 RocksDB metadata 列族写持久化元数据，直接返回 OK。
  rocksdb::Status ReserveMetadata() { return rocksdb::Status::OK(); }

  /**
   * @brief 点查单条 subkey 记录。
   * @param subkey 带类型前缀（'B' / 'H' / 'I'）的子键。
   * @param[out] value 命中时写入对应的原始字节。
   * @return 命中返回 OK，缺记录返回 NotFound（由上层按全 0 解释）。
   */
  rocksdb::Status Get(const std::string &subkey, std::string *value) {
    stats_.get_count += 1;
    if (record_ops_) {
      op_log_.push_back(KVOpRecord{KVOpRecord::Type::kGet, {subkey}, {}});
    }
    auto it = store_.find(subkey);
    if (it == store_.end()) {
      return rocksdb::Status::NotFound();
    }
    if (value != nullptr) {
      *value = it->second;
    }
    return rocksdb::Status::OK();
  }

  /**
   * @brief 批量点查多条 subkey 记录，用于候选页预取。
   * @param subkeys 待查询的子键列表（调用方应先去重）。
   * @param[out] values 与 subkeys 一一对应的结果字节。
   * @param[out] statuses 与 subkeys 一一对应的状态码。
   */
  void MultiGet(const std::vector<std::string> &subkeys,
                std::vector<std::string> *values,
                std::vector<rocksdb::Status> *statuses) {
    stats_.multiget_calls += 1;
    stats_.multiget_keys += subkeys.size();
    if (record_ops_) {
      op_log_.push_back(KVOpRecord{KVOpRecord::Type::kMultiGet, subkeys, {}});
    }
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

  /**
   * @brief 创建单条命令共享的原子写入批次。
   * @return 新建的 WriteBatch 句柄。
   */
  Batch NewBatch() { return std::make_unique<LocalBatch>(); }

  /**
   * @brief 向批次追加一条 Put 记录，并按 InternalKey + value 累计 write_bytes（与 RocksDB 版逐字节一致）。
   * @param[in,out] batch 目标写入批次。
   * @param subkey 带类型前缀的子键。
   * @param value 完整记录字节。
   * @return 写入批次的状态码。
   */
  rocksdb::Status Put(Batch &batch, const std::string &subkey, const std::string &value) {
    if (!batch) return rocksdb::Status::InvalidArgument("null batch");
    batch->ops.push_back(PendingWrite{false, subkey, value});
    return rocksdb::Status::OK();
  }

  /**
   * @brief 向批次追加一条 Delete 记录，用于已有分片变全 0 或删除过期索引。
   * @param[in,out] batch 目标写入批次。
   * @param subkey 带类型前缀的子键。
   * @return 写入批次的状态码。
   */
  rocksdb::Status Delete(Batch &batch, const std::string &subkey) {
    if (!batch) return rocksdb::Status::InvalidArgument("null batch");
    batch->ops.push_back(PendingWrite{true, subkey, {}});
    return rocksdb::Status::OK();
  }

  /**
   * @brief 将整条命令的脏记录一次性原子提交到底层存储，并更新统计与操作日志。
   * @param[in,out] batch 待提交的写入批次。
   * @return 提交状态。
   */
  rocksdb::Status Write(Batch &batch) {
    if (!batch) return rocksdb::Status::InvalidArgument("null batch");
    for (const auto &op : batch->ops) {
      if (op.is_delete) {
        stats_.delete_count += 1;
        stats_.write_bytes += kRocksDBInternalKeyFixedOverhead + ns_key_.size() + op.subkey.size();
        if (record_ops_) {
          op_log_.push_back(KVOpRecord{KVOpRecord::Type::kDelete, {op.subkey}, {}});
        }
        store_.erase(op.subkey);
      } else {
        stats_.put_count += 1;
        stats_.write_bytes += kRocksDBInternalKeyFixedOverhead + ns_key_.size() + op.subkey.size() + op.value.size();
        if (record_ops_) {
          op_log_.push_back(KVOpRecord{KVOpRecord::Type::kPut, {op.subkey}, op.value});
        }
        store_[op.subkey] = op.value;
      }
    }
    batch->ops.clear();
    return rocksdb::Status::OK();
  }

  /// @return 当前累计的 KV 操作统计。
  const KVStats &stats() const { return stats_; }

  /// @brief 清零统计计数器，供下一轮实验或预热后重置使用。
  void ResetStats() { stats_ = {}; }

  /// @brief 开启或关闭操作日志记录（校准阶段开启，压测阶段关闭）。
  void SetRecordOps(bool enable) { record_ops_ = enable; }

  /// @return 当前已记录的操作日志序列。
  const std::vector<KVOpRecord> &op_log() const { return op_log_; }

  /// @brief 清空已记录的操作日志。
  void ClearOpLog() { op_log_.clear(); }

  /// @return 进程内存储快照（供校准逐字节比对所有页内容）。
  const std::map<std::string, std::string> &snapshot() const { return store_; }

  /**
   * @brief 压测结束后只读统计内存桩中所有 'B' 前缀记录的 Page 利用率基础计数（与 RocksDB 分支同口径）。
   */
  void AccumulateBucketUtil(uint32_t cell_bytes, SpaceMetricsSnapshot *out) const {
    if (out == nullptr || cell_bytes == 0) return;
    out->has_bucket_util = true;
    for (const auto &[subkey, value] : store_) {
      if (!subkey.empty() && subkey[0] == 'B') {
        const uint64_t key_bytes = kRocksDBInternalKeyFixedOverhead + ns_key_.size() + subkey.size();
        const uint64_t val_bytes = value.size();
        out->allocated_bucket_pages += 1;
        out->nonempty_buckets += CountNonEmptyBuckets(value, cell_bytes);
        out->allocated_bucket_value_bytes += val_bytes;
        out->allocated_bucket_kv_bytes += key_bytes + val_bytes;
      }
    }
  }

 private:
  std::string ns_key_;
  uint64_t version_ = 0;
  KVStats stats_;
  bool record_ops_ = false;
  std::vector<KVOpRecord> op_log_;
  std::map<std::string, std::string> store_;
};

#endif

static_assert(KVBackend<KvrocksKV>);

}  // namespace topk_sim
