/**
 * @file sg_bench_rocksdb.cc
 * @brief Reproducible 7-suite head-to-head benchmark comparing SG-TopK against M10 (CC 16b4), M1, and H10 (HK d=7).
 *
 * Usage:
 *   ./sg_bench_rocksdb [--suite=all|1|2|3|4|5|6|7|3,4,5,7] [--exp=legacy|b1|b2|b3|b4]
 *                      [--db-dir=<tmp_dir>] [--out-csv=<file.csv>] [--seed=<u64>] [--print-env]
 */
#include <rocksdb/cache.h>
#include <rocksdb/db.h>
#include <rocksdb/filter_policy.h>
#include <rocksdb/options.h>
#include <rocksdb/slice.h>
#include <rocksdb/statistics.h>
#include <rocksdb/status.h>
#include <rocksdb/table.h>
#include <rocksdb/version.h>
#include <rocksdb/write_batch.h>

#include <sys/resource.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <thread>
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
#include "sg/sg_topk.h"

namespace sg_bench {

using namespace topk_sim;

struct BenchCLI {
  std::string exp = "legacy";
  std::string suite = "all";
  std::string db_dir_root = "./run_rdb_tmp";
  std::string out_csv;
  std::string only_case;
  std::string only_algo;
  uint64_t seed = 42;
  bool print_env_only = false;
};

std::string RocksDBVersionStr() {
  return std::to_string(ROCKSDB_MAJOR) + "." + std::to_string(ROCKSDB_MINOR) + "." +
         std::to_string(ROCKSDB_PATCH);
}

bool IsSafeDbDirRoot(const std::string &dir) {
  if (dir.empty() || dir == "/" || dir == "." || dir == "..") return false;
  std::filesystem::path p(dir);
  auto norm = p.lexically_normal();
  if (norm.empty() || norm == "/" || norm == "." || norm == "..") return false;
  return true;
}

std::string MakeRunDbDir(const std::string &root, const std::string &tag) {
  std::filesystem::path p(root);
  p /= tag;
  return p.string();
}

double GetCpuSec() {
  struct rusage ru {};
  getrusage(RUSAGE_SELF, &ru);
  return static_cast<double>(ru.ru_utime.tv_sec) + ru.ru_utime.tv_usec * 1e-6 +
         static_cast<double>(ru.ru_stime.tv_sec) + ru.ru_stime.tv_usec * 1e-6;
}

uint64_t DirSizeBytes(const std::string &dir) {
  uint64_t total = 0;
  std::error_code ec;
  for (const auto &entry : std::filesystem::recursive_directory_iterator(dir, ec)) {
    if (entry.is_regular_file(ec)) {
      total += entry.file_size(ec);
    }
  }
  return total;
}

std::string MakePaddedKey(const char *prefix, uint64_t idx, size_t total_len) {
  std::string s = std::string(prefix) + std::to_string(idx);
  if (s.size() < total_len) s.append(total_len - s.size(), '_');
  return s;
}

void PrintEnvBanner(std::ostream &os, const BenchCLI &cli) {
  os << "=== SG-TopK Benchmark Environment ===\n"
     << "RocksDB Version : " << RocksDBVersionStr() << "\n"
     << "Experiment      : " << cli.exp << " (suite=" << cli.suite << ")\n"
     << "Seed            : " << cli.seed << "\n"
     << "Temp DB Root    : " << cli.db_dir_root << "\n"
     << "Output CSV      : " << (cli.out_csv.empty() ? "(none)" : cli.out_csv) << "\n"
     << "RocksDB Config  : L0-L1=NoCompression, L2+=Snappy, Bloom=10b/key, PartitionFilters=true, BlockSize=16KiB\n";
}

class CsvWriter {
 public:
  explicit CsvWriter(const std::string &path) {
    if (!path.empty()) {
      std::filesystem::path p(path);
      if (p.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(p.parent_path(), ec);
      }
      ofs_.open(path, std::ios::out | std::ios::trunc);
      if (!ofs_.is_open()) {
        throw std::runtime_error("Failed to open output CSV: " + path);
      }
      ofs_ << "rocksdb_version,exp,suite,algorithm,case,k,item_bytes,batch,alpha,seed,passed,total,"
              "recall,are,logical_MiB,wal_MiB,flush_MiB,compact_MiB,write_amp,cache_hit_pct,"
              "sst_KiB,compacted_sst_MiB,cold_pages,p50_us,p99_us,p999_us,list_p50_us,list_p99_us,"
              "cold_query_p50_us,cold_query_p99_us,cpu_pct,db_dir_KiB,batch_write_B,"
              "repl_amp,window_min,throughput_Kps,budget_bytes\n";
      ofs_.flush();
    }
  }

  bool enabled() const { return ofs_.is_open(); }

  struct Row {
    std::string exp;
    std::string suite;
    std::string algorithm;
    std::string case_name;
    std::string k;
    std::string item_bytes;
    std::string batch;
    std::string alpha;
    uint64_t seed = 42;
    std::string passed;
    std::string total;
    std::string recall;
    std::string are;
    std::string logical_mib;
    std::string wal_mib;
    std::string flush_mib;
    std::string compact_mib;
    std::string write_amp;
    std::string cache_hit_pct;
    std::string sst_kib;
    std::string compacted_sst_mib;
    std::string cold_pages;
    std::string p50_us;
    std::string p99_us;
    std::string p999_us;
    std::string list_p50_us;
    std::string list_p99_us;
    std::string cold_query_p50_us;
    std::string cold_query_p99_us;
    std::string cpu_pct;
    std::string db_dir_kib;
    std::string batch_write_b;
    std::string repl_amp;
    std::string window_min;
    std::string throughput_kps;
    std::string budget_bytes;
  };

  static std::string Fmt(double v, int prec = 2) {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(prec) << v;
    return oss.str();
  }

  void WriteRow(const Row &r) {
    if (!ofs_.is_open()) return;
    ofs_ << RocksDBVersionStr() << "," << r.exp << "," << r.suite << "," << r.algorithm << ","
         << r.case_name << "," << r.k << "," << r.item_bytes << "," << r.batch << "," << r.alpha
         << "," << r.seed << "," << r.passed << "," << r.total << "," << r.recall << "," << r.are
         << "," << r.logical_mib << "," << r.wal_mib << "," << r.flush_mib << "," << r.compact_mib
         << "," << r.write_amp << "," << r.cache_hit_pct << "," << r.sst_kib << ","
         << r.compacted_sst_mib << "," << r.cold_pages << "," << r.p50_us << "," << r.p99_us << ","
         << r.p999_us << "," << r.list_p50_us << "," << r.list_p99_us << "," << r.cold_query_p50_us
         << "," << r.cold_query_p99_us << "," << r.cpu_pct << "," << r.db_dir_kib << ","
         << r.batch_write_b << "," << r.repl_amp << "," << r.window_min << "," << r.throughput_kps
         << "," << r.budget_bytes << "\n";
    ofs_.flush();
  }

 private:
  std::ofstream ofs_;
};

struct RocksEnvConfig {
  std::string db_dir;
  size_t block_cache_mb = 512;
  size_t write_buffer_mb = 32;
};

class RealRocksSession {
 public:
  explicit RealRocksSession(const RocksEnvConfig &cfg) : db_dir_(cfg.db_dir) {
    std::error_code ec;
    std::filesystem::remove_all(db_dir_, ec);
    std::filesystem::create_directories(db_dir_, ec);

    stats_ = rocksdb::CreateDBStatistics();

    rocksdb::BlockBasedTableOptions table_opts;
    block_cache_ = rocksdb::NewLRUCache(cfg.block_cache_mb * 1024ULL * 1024ULL);
    table_opts.block_cache = block_cache_;
    table_opts.block_size = 16384;
    table_opts.cache_index_and_filter_blocks = true;
    table_opts.partition_filters = true;
    table_opts.index_type = rocksdb::BlockBasedTableOptions::IndexType::kTwoLevelIndexSearch;
    table_opts.filter_policy.reset(rocksdb::NewBloomFilterPolicy(10, false));

    rocksdb::ColumnFamilyOptions cf_opts;
    cf_opts.table_factory.reset(rocksdb::NewBlockBasedTableFactory(table_opts));
    cf_opts.write_buffer_size = cfg.write_buffer_mb * 1024ULL * 1024ULL;
    cf_opts.max_write_buffer_number = 4;
    cf_opts.min_write_buffer_number_to_merge = 1;
    cf_opts.target_file_size_base = 128ULL * 1024ULL * 1024ULL;
    cf_opts.level_compaction_dynamic_level_bytes = true;
    cf_opts.max_bytes_for_level_base = 256ULL * 1024ULL * 1024ULL;
    cf_opts.level0_file_num_compaction_trigger = 4;
    cf_opts.level0_slowdown_writes_trigger = 20;
    cf_opts.level0_stop_writes_trigger = 40;
    cf_opts.compression_per_level = {
        rocksdb::kNoCompression,
        rocksdb::kNoCompression,
        rocksdb::kSnappyCompression,
        rocksdb::kSnappyCompression,
        rocksdb::kSnappyCompression,
        rocksdb::kSnappyCompression,
        rocksdb::kSnappyCompression,
    };

    rocksdb::DBOptions db_opts;
    db_opts.create_if_missing = true;
    db_opts.create_missing_column_families = true;
    db_opts.statistics = stats_;
    db_opts.max_background_jobs = 4;
    db_opts.max_subcompactions = 2;
    db_opts.max_open_files = 8096;
    db_opts.max_total_wal_size = 512ULL * 1024ULL * 1024ULL;
    db_opts.WAL_ttl_seconds = 0;
    db_opts.WAL_size_limit_MB = 0;
    db_opts.wal_compression = rocksdb::CompressionType::kNoCompression;
    db_opts.compaction_readahead_size = 2ULL * 1024ULL * 1024ULL;

    std::vector<rocksdb::ColumnFamilyDescriptor> cf_descs = {
        {rocksdb::kDefaultColumnFamilyName, cf_opts},
        {"metadata", cf_opts},
    };
#if ROCKSDB_MAJOR >= 11
    auto s = rocksdb::DB::Open(db_opts, db_dir_, cf_descs, &handles_, &db_);
    if (!s.ok()) {
      throw std::runtime_error("Failed to open RocksDB: " + s.ToString());
    }
#else
    rocksdb::DB *raw_db = nullptr;
    auto s = rocksdb::DB::Open(db_opts, db_dir_, cf_descs, &handles_, &raw_db);
    if (!s.ok()) {
      throw std::runtime_error("Failed to open RocksDB: " + s.ToString());
    }
    db_.reset(raw_db);
#endif
  }

  ~RealRocksSession() {
    for (auto *h : handles_) {
      if (h != nullptr) db_->DestroyColumnFamilyHandle(h);
    }
    handles_.clear();
    db_.reset();
    std::error_code ec;
    std::filesystem::remove_all(db_dir_, ec);
  }

  rocksdb::DB *db() { return db_.get(); }
  rocksdb::ColumnFamilyHandle *subkey_cf() { return handles_[0]; }
  rocksdb::ColumnFamilyHandle *meta_cf() { return handles_[1]; }

  struct TickerSnap {
    uint64_t wal_bytes = 0;
    uint64_t flush_bytes = 0;
    uint64_t compact_bytes = 0;
    uint64_t cache_hit = 0;
    uint64_t cache_miss = 0;
  };

  TickerSnap Snapshot() const {
    TickerSnap t;
    t.wal_bytes = stats_->getTickerCount(rocksdb::Tickers::WAL_FILE_BYTES);
    t.flush_bytes = stats_->getTickerCount(rocksdb::Tickers::FLUSH_WRITE_BYTES);
    t.compact_bytes = stats_->getTickerCount(rocksdb::Tickers::COMPACT_WRITE_BYTES);
    t.cache_hit = stats_->getTickerCount(rocksdb::Tickers::BLOCK_CACHE_HIT);
    t.cache_miss = stats_->getTickerCount(rocksdb::Tickers::BLOCK_CACHE_MISS);
    return t;
  }

  void DrainCompactions() {
    for (int iter = 0; iter < 2000; ++iter) {
      uint64_t rc = 0, rf = 0, cp = 0;
      db_->GetIntProperty(subkey_cf(), "rocksdb.num-running-compactions", &rc);
      db_->GetIntProperty(subkey_cf(), "rocksdb.num-running-flushes", &rf);
      db_->GetIntProperty(subkey_cf(), "rocksdb.compaction-pending", &cp);
      if (rc == 0 && rf == 0 && cp == 0) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  }

  struct SpaceSnap {
    uint64_t sst_compact_bytes = 0;
    uint64_t allocated_b_pages = 0;
  };

  SpaceSnap FlushAndCompact() {
    rocksdb::FlushOptions fopts;
    fopts.wait = true;
    db_->Flush(fopts, subkey_cf());
    db_->Flush(fopts, meta_cf());
    rocksdb::CompactRangeOptions copts;
    db_->CompactRange(copts, subkey_cf(), nullptr, nullptr);
    DrainCompactions();

    SpaceSnap sp;
    db_->GetIntProperty(subkey_cf(), "rocksdb.total-sst-files-size", &sp.sst_compact_bytes);

    std::unique_ptr<rocksdb::Iterator> it(db_->NewIterator(rocksdb::ReadOptions(), subkey_cf()));
    for (it->SeekToFirst(); it->Valid(); it->Next()) {
      rocksdb::Slice k = it->key();
      if (k.size() > 16) {
        uint32_t klen = (uint32_t(uint8_t(k[12])) << 24) | (uint32_t(uint8_t(k[13])) << 16) |
                        (uint32_t(uint8_t(k[14])) << 8) | uint32_t(uint8_t(k[15]));
        size_t sub_off = 16 + klen + 8;
        if (sub_off < k.size() && k[sub_off] == 'B') {
          sp.allocated_b_pages += 1;
        }
      }
    }
    return sp;
  }

 private:
  std::string db_dir_;
  std::shared_ptr<rocksdb::Statistics> stats_;
  std::shared_ptr<rocksdb::Cache> block_cache_;
  std::vector<rocksdb::ColumnFamilyHandle *> handles_;
  std::unique_ptr<rocksdb::DB> db_;
};

class RealRocksKV {
 public:
  struct RBatch {
    rocksdb::WriteBatch wb;
    uint64_t puts = 0;
    uint64_t dels = 0;
    uint64_t wbytes = 0;
  };
  using Batch = std::unique_ptr<RBatch>;

  RealRocksKV(RealRocksSession *sess, std::string user_key, uint64_t version)
      : sess_(sess), user_key_(std::move(user_key)), version_(version) {
    ikey_prefix_.reserve(24 + user_key_.size());
    ikey_prefix_.push_back(static_cast<char>(11));
    ikey_prefix_.append("__namespace", 11);
    uint32_t klen = static_cast<uint32_t>(user_key_.size());
    for (int s = 24; s >= 0; s -= 8) ikey_prefix_.push_back(static_cast<char>((klen >> s) & 0xFF));
    ikey_prefix_.append(user_key_);
    for (int s = 56; s >= 0; s -= 8) ikey_prefix_.push_back(static_cast<char>((version_ >> s) & 0xFF));

    mkey_.reserve(12 + user_key_.size());
    mkey_.push_back(static_cast<char>(11));
    mkey_.append("__namespace", 11);
    mkey_.append(user_key_);
  }

  rocksdb::Status ReserveMetadata() {
    std::string meta_val(SGMetadata::kEncodedSize, '\x01');
    return sess_->db()->Put(rocksdb::WriteOptions(), sess_->meta_cf(), mkey_, meta_val);
  }

  rocksdb::Status Get(const std::string &subkey, std::string *value) {
    stats_.get_count += 1;
    return sess_->db()->Get(rocksdb::ReadOptions(), sess_->subkey_cf(), EncodeSubKey(subkey), value);
  }

  void MultiGet(const std::vector<std::string> &subkeys,
                std::vector<std::string> *values,
                std::vector<rocksdb::Status> *statuses) {
    stats_.multiget_calls += 1;
    stats_.multiget_keys += subkeys.size();
    const size_t n = subkeys.size();
    std::vector<std::string> ikeys(n);
    std::vector<rocksdb::Slice> slices(n);
    for (size_t i = 0; i < n; ++i) {
      ikeys[i] = EncodeSubKey(subkeys[i]);
      slices[i] = rocksdb::Slice(ikeys[i]);
    }
    std::vector<rocksdb::PinnableSlice> pinned(n);
    statuses->assign(n, rocksdb::Status::OK());
    sess_->db()->MultiGet(rocksdb::ReadOptions(), sess_->subkey_cf(), n,
                          slices.data(), pinned.data(), statuses->data());
    values->resize(n);
    for (size_t i = 0; i < n; ++i) {
      if ((*statuses)[i].ok()) (*values)[i].assign(pinned[i].data(), pinned[i].size());
      else (*values)[i].clear();
    }
  }

  Batch NewBatch() { return std::make_unique<RBatch>(); }

  rocksdb::Status Put(Batch &batch, const std::string &subkey, const std::string &value) {
    std::string ikey = EncodeSubKey(subkey);
    auto s = batch->wb.Put(sess_->subkey_cf(), ikey, value);
    if (!s.ok()) return s;
    batch->puts += 1;
    batch->wbytes += ikey.size() + value.size();
    return rocksdb::Status::OK();
  }

  rocksdb::Status Delete(Batch &batch, const std::string &subkey) {
    std::string ikey = EncodeSubKey(subkey);
    auto s = batch->wb.Delete(sess_->subkey_cf(), ikey);
    if (!s.ok()) return s;
    batch->dels += 1;
    batch->wbytes += ikey.size();
    return rocksdb::Status::OK();
  }

  rocksdb::Status Write(Batch &batch) {
    if (!batch) return rocksdb::Status::InvalidArgument("null batch");
    if (batch->wb.Count() == 0) return rocksdb::Status::OK();
    auto s = sess_->db()->Write(rocksdb::WriteOptions(), &batch->wb);
    if (!s.ok()) return s;
    stats_.put_count += batch->puts;
    stats_.delete_count += batch->dels;
    stats_.write_bytes += batch->wbytes;
    batch->wb.Clear();
    batch->puts = 0;
    batch->dels = 0;
    batch->wbytes = 0;
    return rocksdb::Status::OK();
  }

  const KVStats &stats() const { return stats_; }
  void ResetStats() { stats_ = {}; }

 private:
  std::string EncodeSubKey(const std::string &subkey) const {
    std::string out;
    out.reserve(ikey_prefix_.size() + subkey.size());
    out.append(ikey_prefix_);
    out.append(subkey);
    return out;
  }

  RealRocksSession *sess_;
  std::string user_key_;
  uint64_t version_;
  std::string ikey_prefix_;
  std::string mkey_;
  KVStats stats_;
};

static_assert(KVBackend<RealRocksKV>);

enum class AlgoKind { kSGTopK, kM10_16b4, kM1_16b4, kH10 };

const char *AlgoName(AlgoKind k) {
  switch (k) {
    case AlgoKind::kSGTopK: return "SG-TopK";
    case AlgoKind::kM10_16b4: return "M10(CC-16b4)";
    case AlgoKind::kM1_16b4: return "M1(CC-Blob)";
    case AlgoKind::kH10: return "H10(HK-d7)";
  }
  return "?";
}

CCParams BuildCC(uint32_t k, uint64_t budget) {
  CCParams p;
  p.k = k;
  p.bucket_encoding = CCBucketEncoding::k16B_4Entries_16b;
  uint64_t max_w = budget / 32ULL;
  if (max_w < 1) max_w = 1;
  p.w = static_cast<uint32_t>(std::bit_floor(max_w));
  p.epsilon = 0.01;
  p.delta = 10;
  p.maxloop = 0;
  p.page_size = 512;
  return p;
}

HKParams BuildHK(uint32_t k, uint64_t budget) {
  HKParams p;
  p.k = k;
  p.depth = 7;
  uint64_t w = budget / 56ULL;
  p.width = static_cast<uint32_t>(w > 0 ? w : 1);
  p.decay = 0.9;
  p.page_size = 512;
  return p;
}

template <KVBackend KV>
void DispatchCmd(AlgoKind kind, const TopKCommand &cmd, KV &kv,
                 const CCParams &ccp, const HKParams &hkp, const SGParams &sgp,
                 const SGDecayTable &lut, Rng &rng, CommandReply *reply) {
  switch (kind) {
    case AlgoKind::kSGTopK: {
      SGTopK<KV> sg(&kv, sgp, &rng, &lut);
      sg.ExecuteCommand(cmd, reply);
      break;
    }
    case AlgoKind::kM10_16b4: {
      TopKStore<KV, BucketPageLayout, HeapFixedLayout, false> store(
          &kv, ccp.ToGeometry(), BucketPageLayout{512}, HeapFixedLayout{8});
      CuckooCounter<decltype(store)> algo(&store, ccp, &rng);
      ExecuteTopK(cmd, kv, store, algo, reply);
      break;
    }
    case AlgoKind::kM1_16b4: {
      TopKStore<KV, BucketPageLayout, HeapBlobLayout, false> store(
          &kv, ccp.ToGeometry(), BucketPageLayout{512}, HeapBlobLayout{});
      CuckooCounter<decltype(store)> algo(&store, ccp, &rng);
      ExecuteTopK(cmd, kv, store, algo, reply);
      break;
    }
    case AlgoKind::kH10: {
      TopKStore<KV, BucketPageLayout, HeapFixedLayout, false> store(
          &kv, hkp.ToGeometry(), BucketPageLayout{512}, HeapFixedLayout{4});
      HeavyKeeper<decltype(store)> algo(&store, hkp, &rng);
      ExecuteTopK(cmd, kv, store, algo, reply);
      break;
    }
  }
}

double Percentile(std::vector<double> &v, double p) {
  if (v.empty()) return 0.0;
  size_t idx = static_cast<size_t>(std::ceil(p * static_cast<double>(v.size()))) - 1;
  if (idx >= v.size()) idx = v.size() - 1;
  std::nth_element(v.begin(), v.begin() + static_cast<ptrdiff_t>(idx), v.end());
  return v[idx];
}

struct MemMetrics {
  double recall = 0;
  double are = 0;
  double write_mib = 0;
};

MemMetrics RunMemCase(AlgoKind kind, uint64_t cmds, uint32_t univ, double alpha,
                      uint32_t ilen, uint64_t budget, uint32_t k, bool rh, uint64_t seed = 42) {
  WorkloadConfig wcfg;
  wcfg.total_commands = cmds;
  wcfg.universe_size = univ;
  wcfg.zipf_alpha = alpha;
  wcfg.item_len = ilen;
  wcfg.workload_seed = seed;
  if (rh) {
    wcfg.add_ratio = 0.10; wcfg.query_ratio = 0.40; wcfg.count_ratio = 0.10; wcfg.list_ratio = 0.40;
  } else {
    wcfg.add_ratio = 0.90; wcfg.query_ratio = 0.05; wcfg.count_ratio = 0.04; wcfg.list_ratio = 0.01;
  }

  ZipfCommandStream stream(wcfg);
  ExactTopKOracle oracle;
  KvrocksKV kv("bench_key", 1);
  Rng rng(seed);
  auto ccp = BuildCC(k, budget);
  auto hkp = BuildHK(k, budget);
  auto sgp = SGParams::FromExactBudget(k, budget, 0.9, 0x243F6A8885A308D3ULL);
  SGDecayTable lut(sgp.decay);

  DispatchCmd(kind, TopKCommand{CommandType::kReserve, {}, {}}, kv, ccp, hkp, sgp, lut, rng, nullptr);
  TopKCommand cmd;
  while (stream.Next(&cmd)) {
    oracle.Observe(cmd);
    DispatchCmd(kind, cmd, kv, ccp, hkp, sgp, lut, rng, nullptr);
  }
  CommandReply lrep;
  DispatchCmd(kind, TopKCommand{CommandType::kList, {}, {}}, kv, ccp, hkp, sgp, lut, rng, &lrep);
  auto acc = oracle.Evaluate(k, lrep.list_results);
  return MemMetrics{acc.recall, acc.are, kv.stats().write_bytes / (1024.0 * 1024.0)};
}

struct RocksMetrics {
  double logical_mib = 0;
  double wal_mib = 0;
  double flush_mib = 0;
  double compact_mib = 0;
  double write_amp = 0;
  double cache_hit_pct = 0;
  double sst_kib = 0;
  uint64_t b_pages = 0;
  double p50_us = 0;
  double p99_us = 0;
  double list_p50_us = 0;
  double list_p99_us = 0;
  double cold_query_p50_us = 0;
  double cold_query_p99_us = 0;
  double recall = 0;
  double are = 0;
  uint64_t sketch_budget = 0;
};

uint64_t ComputeEqualSketchBudget(AlgoKind kind, uint32_t k, uint32_t ilen, uint64_t total_budget) {
  // Unified raw-string + hot-structure accounting:
  // Every scheme stores k raw item strings + ~32 B per-item key/slot metadata.
  // SG-TopK additionally maintains compact 'H' (16 B/slot) + 'D' (~0.25 B/slot).
  uint64_t str_and_heap = static_cast<uint64_t>(k) * (static_cast<uint64_t>(ilen) + 32ULL);
  uint64_t extra_hot = (kind == AlgoKind::kSGTopK) ? (static_cast<uint64_t>(k) * 17ULL) : 0ULL;
  uint64_t fixed_cost = str_and_heap + extra_hot;
  if (total_budget <= fixed_cost + 4096ULL) return 4096ULL;
  return total_budget - fixed_cost;
}

MemMetrics RunMemCaseEqualBudget(AlgoKind kind, uint64_t cmds, uint32_t univ, double alpha,
                                 uint32_t ilen, uint64_t total_budget, uint32_t k, bool rh,
                                 uint64_t seed = 42, uint64_t *out_sketch_budget = nullptr) {
  uint64_t sb = ComputeEqualSketchBudget(kind, k, ilen, total_budget);
  if (out_sketch_budget) *out_sketch_budget = sb;
  return RunMemCase(kind, cmds, univ, alpha, ilen, sb, k, rh, seed);
}

RocksMetrics RunRocksSingle(AlgoKind kind, uint64_t cmds, uint64_t warmup,
                            uint32_t univ, double alpha, uint32_t ilen,
                            uint64_t budget, uint32_t k, bool rh,
                            bool full_compact, uint64_t seed = 42,
                            const std::string &db_dir_root = "./run_rdb_tmp",
                            bool equal_total_budget = false) {
  RocksEnvConfig ecfg{MakeRunDbDir(db_dir_root, "single_" + std::to_string(int(kind))), 512, 32};
  RealRocksSession sess(ecfg);
  RealRocksKV kv(&sess, "topk_single", 1);

  WorkloadConfig wcfg;
  wcfg.total_commands = warmup + cmds;
  wcfg.universe_size = univ;
  wcfg.zipf_alpha = alpha;
  wcfg.item_len = ilen;
  wcfg.workload_seed = seed;
  if (rh) {
    wcfg.add_ratio = 0.10; wcfg.query_ratio = 0.40; wcfg.count_ratio = 0.10; wcfg.list_ratio = 0.40;
  } else {
    wcfg.add_ratio = 0.90; wcfg.query_ratio = 0.05; wcfg.count_ratio = 0.04; wcfg.list_ratio = 0.01;
  }

  ZipfCommandStream stream(wcfg);
  ExactTopKOracle oracle;
  Rng rng(seed);
  uint64_t sketch_budget = equal_total_budget ? ComputeEqualSketchBudget(kind, k, ilen, budget) : budget;
  auto ccp = BuildCC(k, sketch_budget);
  auto hkp = BuildHK(k, sketch_budget);
  auto sgp = SGParams::FromExactBudget(k, sketch_budget, 0.9, 0x243F6A8885A308D3ULL);
  SGDecayTable lut(sgp.decay);

  DispatchCmd(kind, TopKCommand{CommandType::kReserve, {}, {}}, kv, ccp, hkp, sgp, lut, rng, nullptr);
  TopKCommand cmd;
  uint64_t idx = 0;
  RealRocksSession::TickerSnap snap0;
  std::vector<double> lats;
  std::vector<double> list_lats;
  std::vector<double> cold_query_lats;
  lats.reserve(cmds);
  if (rh) {
    list_lats.reserve(cmds / 2);
    cold_query_lats.reserve(cmds / 2);
  }

  while (stream.Next(&cmd)) {
    oracle.Observe(cmd);
    if (idx == warmup) {
      sess.DrainCompactions();
      snap0 = sess.Snapshot();
      kv.ResetStats();
    }
    if (idx >= warmup) {
      CommandReply rep;
      CommandReply *rep_ptr = (rh && cmd.type == CommandType::kQuery) ? &rep : nullptr;
      auto c0 = std::chrono::steady_clock::now();
      DispatchCmd(kind, cmd, kv, ccp, hkp, sgp, lut, rng, rep_ptr);
      auto c1 = std::chrono::steady_clock::now();
      double us = std::chrono::duration<double, std::micro>(c1 - c0).count();
      lats.push_back(us);
      if (rh) {
        if (cmd.type == CommandType::kList) {
          list_lats.push_back(us);
        } else if (cmd.type == CommandType::kQuery) {
          bool is_cold = rep.query_results.empty() || !rep.query_results[0];
          if (is_cold) cold_query_lats.push_back(us);
        }
      }
    } else {
      DispatchCmd(kind, cmd, kv, ccp, hkp, sgp, lut, rng, nullptr);
    }
    ++idx;
  }
  sess.DrainCompactions();
  auto snap1 = sess.Snapshot();

  CommandReply lrep;
  DispatchCmd(kind, TopKCommand{CommandType::kList, {}, {}}, kv, ccp, hkp, sgp, lut, rng, &lrep);
  auto acc = oracle.Evaluate(k, lrep.list_results);

  RocksMetrics rm;
  uint64_t d_wal = snap1.wal_bytes - snap0.wal_bytes;
  uint64_t d_fl = snap1.flush_bytes - snap0.flush_bytes;
  uint64_t d_cp = snap1.compact_bytes - snap0.compact_bytes;
  rm.logical_mib = kv.stats().write_bytes / (1024.0 * 1024.0);
  rm.wal_mib = d_wal / (1024.0 * 1024.0);
  rm.flush_mib = d_fl / (1024.0 * 1024.0);
  rm.compact_mib = d_cp / (1024.0 * 1024.0);
  rm.write_amp = d_wal > 0 ? double(d_wal + d_fl + d_cp) / double(d_wal) : 1.0;
  rm.p50_us = Percentile(lats, 0.50);
  rm.p99_us = Percentile(lats, 0.99);
  rm.list_p50_us = Percentile(list_lats, 0.50);
  rm.list_p99_us = Percentile(list_lats, 0.99);
  rm.cold_query_p50_us = Percentile(cold_query_lats, 0.50);
  rm.cold_query_p99_us = Percentile(cold_query_lats, 0.99);
  rm.recall = acc.recall;
  rm.are = acc.are;
  rm.sketch_budget = sketch_budget;
  if (full_compact) {
    auto sp = sess.FlushAndCompact();
    rm.sst_kib = sp.sst_compact_bytes / 1024.0;
    rm.b_pages = sp.allocated_b_pages;
  }
  return rm;
}

RocksMetrics RunRocksMulti(AlgoKind kind, uint32_t instances, uint32_t threads,
                           size_t cache_mb, size_t wb_mb,
                           uint64_t total_cmds, uint64_t warmup_cmds,
                           uint32_t univ, double alpha, uint32_t ilen,
                           uint64_t budget, uint32_t k, bool full_compact, uint64_t seed = 42,
                           const std::string &db_dir_root = "./run_rdb_tmp") {
  RocksEnvConfig ecfg{MakeRunDbDir(db_dir_root, "multi_" + std::to_string(int(kind))), cache_mb, wb_mb};
  RealRocksSession sess(ecfg);

  auto ccp = BuildCC(k, budget);
  auto hkp = BuildHK(k, budget);
  auto sgp = SGParams::FromExactBudget(k, budget, 0.9, 0x243F6A8885A308D3ULL);
  SGDecayTable lut(sgp.decay);

  struct InstState {
    std::mutex mu;
    std::unique_ptr<RealRocksKV> kv;
    Rng rng;
    InstState(RealRocksSession *s, const std::string &name, uint64_t v, uint64_t sd)
        : kv(std::make_unique<RealRocksKV>(s, name, v)), rng(sd) {}
  };

  std::vector<std::unique_ptr<InstState>> insts;
  insts.reserve(instances);
  TopKCommand rsv{CommandType::kReserve, {}, {}};
  for (uint32_t i = 0; i < instances; ++i) {
    insts.push_back(std::make_unique<InstState>(
        &sess, "topk_inst_" + std::to_string(i), i + 1, seed + i * 1315423911ULL));
    DispatchCmd(kind, rsv, *insts[i]->kv, ccp, hkp, sgp, lut, insts[i]->rng, nullptr);
  }

  WorkloadConfig wcfg;
  wcfg.universe_size = univ;
  wcfg.zipf_alpha = alpha;
  wcfg.item_len = ilen;
  wcfg.add_ratio = 0.90; wcfg.query_ratio = 0.05; wcfg.count_ratio = 0.04; wcfg.list_ratio = 0.01;

  if (warmup_cmds > 0) {
    std::vector<std::thread> wthreads;
    uint64_t per_t = warmup_cmds / threads;
    for (uint32_t t = 0; t < threads; ++t) {
      wthreads.emplace_back([&, t]() {
        WorkloadConfig lw = wcfg;
        lw.total_commands = per_t;
        lw.workload_seed = seed + 1000 + t;
        ZipfCommandStream st(lw);
        std::mt19937_64 krng(seed + 777 + t);
        TopKCommand cmd;
        while (st.Next(&cmd)) {
          uint32_t id = static_cast<uint32_t>(krng() % instances);
          std::lock_guard<std::mutex> lk(insts[id]->mu);
          DispatchCmd(kind, cmd, *insts[id]->kv, ccp, hkp, sgp, lut, insts[id]->rng, nullptr);
        }
      });
    }
    for (auto &th : wthreads) th.join();
    sess.DrainCompactions();
  }

  auto snap0 = sess.Snapshot();
  std::vector<std::vector<double>> thread_lats(threads);
  std::vector<std::thread> mthreads;
  uint64_t per_t = total_cmds / threads;
  for (uint32_t t = 0; t < threads; ++t) {
    thread_lats[t].reserve(per_t);
    mthreads.emplace_back([&, t]() {
      WorkloadConfig lw = wcfg;
      lw.total_commands = per_t;
      lw.workload_seed = seed + 5000 + t;
      ZipfCommandStream st(lw);
      std::mt19937_64 krng(seed + 9999 + t);
      TopKCommand cmd;
      while (st.Next(&cmd)) {
        uint32_t id = static_cast<uint32_t>(krng() % instances);
        auto c0 = std::chrono::steady_clock::now();
        {
          std::lock_guard<std::mutex> lk(insts[id]->mu);
          DispatchCmd(kind, cmd, *insts[id]->kv, ccp, hkp, sgp, lut, insts[id]->rng, nullptr);
        }
        auto c1 = std::chrono::steady_clock::now();
        thread_lats[t].push_back(std::chrono::duration<double, std::micro>(c1 - c0).count());
      }
    });
  }
  for (auto &th : mthreads) th.join();
  sess.DrainCompactions();
  auto snap1 = sess.Snapshot();

  std::vector<double> all_lats;
  for (auto &tl : thread_lats) all_lats.insert(all_lats.end(), tl.begin(), tl.end());

  RocksMetrics rm;
  uint64_t d_wal = snap1.wal_bytes - snap0.wal_bytes;
  uint64_t d_fl = snap1.flush_bytes - snap0.flush_bytes;
  uint64_t d_cp = snap1.compact_bytes - snap0.compact_bytes;
  rm.wal_mib = d_wal / (1024.0 * 1024.0);
  rm.flush_mib = d_fl / (1024.0 * 1024.0);
  rm.compact_mib = d_cp / (1024.0 * 1024.0);
  rm.write_amp = d_wal > 0 ? double(d_wal + d_fl + d_cp) / double(d_wal) : 1.0;
  uint64_t hits = snap1.cache_hit - snap0.cache_hit;
  uint64_t misses = snap1.cache_miss - snap0.cache_miss;
  rm.cache_hit_pct = (hits + misses) > 0 ? 100.0 * double(hits) / double(hits + misses) : 100.0;
  rm.p50_us = Percentile(all_lats, 0.50);
  rm.p99_us = Percentile(all_lats, 0.99);
  if (full_compact) {
    auto sp = sess.FlushAndCompact();
    rm.sst_kib = sp.sst_compact_bytes / 1024.0;
    rm.b_pages = sp.allocated_b_pages;
  }
  return rm;
}

}  // namespace sg_bench

int main(int argc, char **argv) {
  using namespace sg_bench;
  using namespace topk_sim;
  std::cout << std::unitbuf;

  BenchCLI cli;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a.rfind("--suite=", 0) == 0) cli.suite = a.substr(8);
    else if (a.rfind("--exp=", 0) == 0) cli.exp = a.substr(6);
    else if (a.rfind("--db-dir=", 0) == 0) cli.db_dir_root = a.substr(9);
    else if (a.rfind("--out-csv=", 0) == 0) cli.out_csv = a.substr(10);
    else if (a.rfind("--only-case=", 0) == 0) cli.only_case = a.substr(12);
    else if (a.rfind("--only-algo=", 0) == 0) cli.only_algo = a.substr(12);
    else if (a.rfind("--seed=", 0) == 0) cli.seed = std::stoull(a.substr(7));
    else if (a == "--print-env") cli.print_env_only = true;
    else {
      std::cerr << "Unknown argument: " << a << "\n";
      return 2;
    }
  }
  if (!IsSafeDbDirRoot(cli.db_dir_root)) {
    std::cerr << "Refusing unsafe --db-dir=" << cli.db_dir_root << "\n";
    return 2;
  }

  PrintEnvBanner(std::cout, cli);
  if (cli.print_env_only) return 0;

  CsvWriter csv(cli.out_csv);

  std::set<std::string> suite_set;
  if (cli.suite != "all") {
    std::stringstream ss(cli.suite);
    std::string tok;
    while (std::getline(ss, tok, ',')) {
      if (!tok.empty()) suite_set.insert(tok);
    }
  }
  auto want = [&](const char *id) { return cli.suite == "all" || suite_set.count(id) > 0; };

  const std::string exp_tag = (cli.exp == "legacy") ? "b1" : cli.exp;

  if (cli.exp == "legacy" || cli.exp == "b1" || cli.exp == "b4") {
  if (want("1")) {
    std::cout << "=== SUITE 1: 20-Point Accuracy Grid (SipHash-2-4 + Compact 'D') ===\n";
    int psg = 0, pm10 = 0, ph10 = 0;
    for (uint64_t b : {512ULL, 4096ULL, 16384ULL, 65536ULL, 262144ULL}) {
      for (uint32_t u : {10000U, 100000U, 500000U, 1000000U}) {
        auto rsg = RunMemCase(AlgoKind::kSGTopK, 200000, u, 1.0, 13, b, 100, false, cli.seed);
        auto rm10 = RunMemCase(AlgoKind::kM10_16b4, 200000, u, 1.0, 13, b, 100, false, cli.seed);
        auto rh10 = RunMemCase(AlgoKind::kH10, 200000, u, 1.0, 13, b, 100, false, cli.seed);
        if (rsg.recall >= 0.98 && rsg.are <= 0.05) ++psg;
        if (rm10.recall >= 0.98 && rm10.are <= 0.05) ++pm10;
        if (rh10.recall >= 0.98 && rh10.are <= 0.05) ++ph10;
      }
    }
    std::cout << "Pass count: SG-TopK=" << psg << "/20 | M10=" << pm10 << "/20 | H10=" << ph10 << "/20\n";
    for (auto [name, p] : std::vector<std::pair<const char *, int>>{{"SG-TopK", psg}, {"M10(CC-16b4)", pm10}, {"H10(HK-d7)", ph10}}) {
      CsvWriter::Row row;
      row.exp = exp_tag; row.suite = "1"; row.algorithm = name; row.case_name = "grid20";
      row.k = "100"; row.item_bytes = "13"; row.alpha = "1.0"; row.seed = cli.seed;
      row.passed = std::to_string(p); row.total = "20";
      csv.WriteRow(row);
    }
  }

  if (want("2")) {
    std::cout << "=== SUITE 2: Skewness & 2M High-Count Stress (SG-TopK / M10 / H10) ===\n";
    for (double a : {0.6, 1.0, 1.4}) {
      for (AlgoKind ak : {AlgoKind::kSGTopK, AlgoKind::kM10_16b4, AlgoKind::kH10}) {
        auto r = RunMemCase(ak, 200000, 1000000, a, 13, 65536, 100, false, cli.seed);
        std::cout << "U=1M cmds=200K a=" << a << " " << AlgoName(ak)
                  << " | Rec=" << r.recall << " ARE=" << r.are << " Logical=" << r.write_mib << "MiB\n";
        CsvWriter::Row row;
        row.exp = exp_tag; row.suite = "2"; row.algorithm = AlgoName(ak); row.case_name = "skew_200k";
        row.k = "100"; row.item_bytes = "13"; row.alpha = CsvWriter::Fmt(a, 1); row.seed = cli.seed;
        row.recall = CsvWriter::Fmt(r.recall, 4); row.are = CsvWriter::Fmt(r.are, 6);
        row.logical_mib = CsvWriter::Fmt(r.write_mib, 2); row.budget_bytes = "65536";
        csv.WriteRow(row);
      }
    }
    for (AlgoKind ak : {AlgoKind::kSGTopK, AlgoKind::kM10_16b4, AlgoKind::kH10}) {
      auto r = RunMemCase(ak, 2000000, 1000000, 1.0, 13, 65536, 100, false, cli.seed);
      std::cout << "U=1M cmds=2M a=1.0 " << AlgoName(ak)
                << " | Rec=" << r.recall << " ARE=" << r.are << " Logical=" << r.write_mib << "MiB\n";
      CsvWriter::Row row;
      row.exp = exp_tag; row.suite = "2"; row.algorithm = AlgoName(ak); row.case_name = "high_count_2m";
      row.k = "100"; row.item_bytes = "13"; row.alpha = "1.0"; row.seed = cli.seed;
      row.recall = CsvWriter::Fmt(r.recall, 4); row.are = CsvWriter::Fmt(r.are, 6);
      row.logical_mib = CsvWriter::Fmt(r.write_mib, 2); row.budget_bytes = "65536";
      csv.WriteRow(row);
    }
  }

  if (want("3")) {
    std::cout << "=== SUITE 3: Single-Instance Real RocksDB P1..P6 (All Baselines) ===\n";
    std::vector<std::tuple<const char *, uint32_t, uint32_t>> s3_cases = {
        {"P1_wh", 10, 13}, {"P2_wh", 100, 13}, {"P3_wh", 100, 128},
        {"P4_wh", 500, 13}, {"P5_wh", 1000, 13}, {"P6_wh", 1000, 256}};
    std::vector<AlgoKind> s3_algos = {AlgoKind::kSGTopK, AlgoKind::kM10_16b4, AlgoKind::kM1_16b4, AlgoKind::kH10};
    if (cli.exp == "b4") {
      s3_cases = {{"P2_wh", 100, 13}, {"P6_wh", 1000, 256}};
      s3_algos = {AlgoKind::kSGTopK, AlgoKind::kM10_16b4};
    }
    for (auto [name, k, ilen] : s3_cases) {
      if (!cli.only_case.empty() && cli.only_case != name) continue;
      for (AlgoKind ak : s3_algos) {
        if (!cli.only_algo.empty() && cli.only_algo != AlgoName(ak)) continue;
        auto r = RunRocksSingle(ak, 200000, 20000, 100000, 1.0, ilen, 65536, k, false, true, cli.seed, cli.db_dir_root);
        std::cout << name << " " << AlgoName(ak) << ": Logical=" << r.logical_mib << "MiB WAL=" << r.wal_mib
                  << "MiB SST=" << r.sst_kib << "KiB P50=" << r.p50_us << "us P99=" << r.p99_us
                  << "us Rec=" << r.recall << " ARE=" << r.are << "\n";
        CsvWriter::Row row;
        row.exp = exp_tag; row.suite = "3"; row.algorithm = AlgoName(ak); row.case_name = name;
        row.k = std::to_string(k); row.item_bytes = std::to_string(ilen); row.alpha = "1.0"; row.seed = cli.seed;
        row.recall = CsvWriter::Fmt(r.recall, 4); row.are = CsvWriter::Fmt(r.are, 6);
        row.logical_mib = CsvWriter::Fmt(r.logical_mib, 2); row.wal_mib = CsvWriter::Fmt(r.wal_mib, 2);
        row.flush_mib = CsvWriter::Fmt(r.flush_mib, 2); row.compact_mib = CsvWriter::Fmt(r.compact_mib, 2);
        row.write_amp = CsvWriter::Fmt(r.write_amp, 3); row.sst_kib = CsvWriter::Fmt(r.sst_kib, 2);
        row.p50_us = CsvWriter::Fmt(r.p50_us, 2); row.p99_us = CsvWriter::Fmt(r.p99_us, 2);
        row.budget_bytes = "65536";
        csv.WriteRow(row);
      }
    }
  }

  if (want("4")) {
    std::cout << "=== SUITE 4: Multi-Instance Deep Cache Penetration (Q_cache=4.0) ===\n";
    for (AlgoKind ak : {AlgoKind::kSGTopK, AlgoKind::kM10_16b4, AlgoKind::kM1_16b4, AlgoKind::kH10}) {
      auto rm = RunRocksMulti(ak, 500, 2, 8, 2, 250000, 25000, 100000, 1.0, 64, 65536, 100, false, cli.seed, cli.db_dir_root);
      std::cout << AlgoName(ak) << ": WAL=" << rm.wal_mib << "MiB Flush=" << rm.flush_mib
                << "MiB Compact=" << rm.compact_mib << "MiB CacheHit=" << rm.cache_hit_pct
                << "% P50=" << rm.p50_us << "us P99=" << rm.p99_us << "us\n";
      CsvWriter::Row row;
      row.exp = exp_tag; row.suite = "4"; row.algorithm = AlgoName(ak); row.case_name = "cache_penetration";
      row.k = "100"; row.item_bytes = "64"; row.alpha = "1.0"; row.seed = cli.seed;
      row.wal_mib = CsvWriter::Fmt(rm.wal_mib, 2); row.flush_mib = CsvWriter::Fmt(rm.flush_mib, 2);
      row.compact_mib = CsvWriter::Fmt(rm.compact_mib, 2); row.write_amp = CsvWriter::Fmt(rm.write_amp, 3);
      row.cache_hit_pct = CsvWriter::Fmt(rm.cache_hit_pct, 2);
      row.p50_us = CsvWriter::Fmt(rm.p50_us, 2); row.p99_us = CsvWriter::Fmt(rm.p99_us, 2);
      row.budget_bytes = "65536";
      csv.WriteRow(row);
    }
  }

  if (want("5")) {
    std::cout << "=== SUITE 5: 2,000 Sparse Cold Keys (Compact 'D' + Cold-Start Short-Circuit) ===\n";
    for (AlgoKind ak : {AlgoKind::kSGTopK, AlgoKind::kM10_16b4, AlgoKind::kM1_16b4, AlgoKind::kH10}) {
      auto rm = RunRocksMulti(ak, 2000, 2, 64, 16, 100000, 0, 100000, 1.0, 64, 65536, 100, true, cli.seed, cli.db_dir_root);
      std::cout << std::left << std::setw(13) << AlgoName(ak)
                << " | WAL=" << std::fixed << std::setprecision(2) << rm.wal_mib << "MiB"
                << " Flush=" << rm.flush_mib << "MiB"
                << " SST_cp=" << (rm.sst_kib / 1024.0) << "MiB"
                << " BPages=" << rm.b_pages
                << " P50=" << std::setprecision(1) << rm.p50_us << "us P99=" << rm.p99_us << "us\n";
      CsvWriter::Row row;
      row.exp = exp_tag; row.suite = "5"; row.algorithm = AlgoName(ak); row.case_name = "sparse_2000";
      row.k = "100"; row.item_bytes = "64"; row.alpha = "1.0"; row.seed = cli.seed;
      row.wal_mib = CsvWriter::Fmt(rm.wal_mib, 2); row.flush_mib = CsvWriter::Fmt(rm.flush_mib, 2);
      row.compact_mib = CsvWriter::Fmt(rm.compact_mib, 2);
      row.compacted_sst_mib = CsvWriter::Fmt(rm.sst_kib / 1024.0, 2);
      row.cold_pages = std::to_string(rm.b_pages);
      row.p50_us = CsvWriter::Fmt(rm.p50_us, 2); row.p99_us = CsvWriter::Fmt(rm.p99_us, 2);
      row.budget_bytes = "65536";
      csv.WriteRow(row);
    }
  }

  if (want("6")) {
    std::cout << "=== SUITE 6: Hotspot Drift (Single-Key vs Window-Rotation, Logical & Real RocksDB WAL) ===\n";
    WorkloadConfig wc1; wc1.total_commands = 200000; wc1.universe_size = 50000; wc1.zipf_alpha = 1.1;
    wc1.item_len = 24; wc1.add_ratio = 1.0; wc1.query_ratio = 0; wc1.count_ratio = 0; wc1.list_ratio = 0; wc1.workload_seed = 111;
    WorkloadConfig wc2 = wc1; wc2.workload_seed = 222;
    for (bool rotate : {false, true}) {
      const char *mode = rotate ? "window_rotation" : "single_key";
      for (AlgoKind ak : {AlgoKind::kSGTopK, AlgoKind::kM10_16b4, AlgoKind::kH10}) {
        RocksEnvConfig ecfg{MakeRunDbDir(cli.db_dir_root, std::string("drift_") + mode + "_" + std::to_string(int(ak))), 256, 32};
        RealRocksSession sess(ecfg);
        RealRocksKV kv1(&sess, "w1", 1);
        RealRocksKV kv2(&sess, rotate ? "w2" : "w1", rotate ? 2 : 1);
        Rng rng(cli.seed);
        auto ccp = BuildCC(100, 65536); auto hkp = BuildHK(100, 65536);
        auto sgp = SGParams::FromExactBudget(100, 65536); SGDecayTable lut(0.9);
        auto snap0 = sess.Snapshot();
        DispatchCmd(ak, TopKCommand{CommandType::kReserve, {}, {}}, kv1, ccp, hkp, sgp, lut, rng, nullptr);
        if (rotate) {
          DispatchCmd(ak, TopKCommand{CommandType::kReserve, {}, {}}, kv2, ccp, hkp, sgp, lut, rng, nullptr);
        }
        ZipfCommandStream s1(wc1), s2(wc2);
        ExactTopKOracle orc;
        TopKCommand cmd;
        while (s1.Next(&cmd)) {
          for (auto &it : cmd.items) it = "E1_" + it;
          DispatchCmd(ak, cmd, kv1, ccp, hkp, sgp, lut, rng, nullptr);
        }
        while (s2.Next(&cmd)) {
          for (auto &it : cmd.items) it = "E2_" + it;
          orc.Observe(cmd);
          DispatchCmd(ak, cmd, rotate ? kv2 : kv1, ccp, hkp, sgp, lut, rng, nullptr);
        }
        sess.DrainCompactions();
        auto snap1 = sess.Snapshot();
        CommandReply lrep;
        DispatchCmd(ak, TopKCommand{CommandType::kList, {}, {}}, rotate ? kv2 : kv1, ccp, hkp, sgp, lut, rng, &lrep);
        auto acc = orc.Evaluate(100, lrep.list_results);
        double logical_mib = (kv1.stats().write_bytes + (rotate ? kv2.stats().write_bytes : 0ULL)) / (1024.0 * 1024.0);
        double wal_mib = (snap1.wal_bytes - snap0.wal_bytes) / (1024.0 * 1024.0);
        std::cout << AlgoName(ak) << " " << mode << ": E2_Recall=" << acc.recall
                  << " E2_ARE=" << acc.are << " Logical=" << logical_mib
                  << "MiB PhysicalWAL=" << wal_mib << "MiB\n";
        CsvWriter::Row row;
        row.exp = exp_tag; row.suite = "6"; row.algorithm = AlgoName(ak); row.case_name = mode;
        row.k = "100"; row.item_bytes = "24"; row.alpha = "1.1"; row.seed = cli.seed;
        row.recall = CsvWriter::Fmt(acc.recall, 4); row.are = CsvWriter::Fmt(acc.are, 6);
        row.logical_mib = CsvWriter::Fmt(logical_mib, 2); row.wal_mib = CsvWriter::Fmt(wal_mib, 2);
        row.budget_bytes = "65536";
        csv.WriteRow(row);
      }
    }
  }

  if (want("7")) {
    std::cout << "=== SUITE 7: Variadic Batch ADD/INCRBY & 16GiB WAL Survival ===\n";
    std::vector<uint32_t> s7_ks = (cli.exp == "b4") ? std::vector<uint32_t>{1000U} : std::vector<uint32_t>{100U, 1000U};
    for (uint32_t k : s7_ks) {
      for (uint32_t bsz : {1U, 50U}) {
        WorkloadConfig wc; wc.total_commands = 150000; wc.universe_size = 100000; wc.zipf_alpha = 1.0;
        wc.item_len = 64; wc.add_ratio = 0.85; wc.incrby_ratio = 0.15; wc.incrby_max = 100;
        wc.query_ratio = 0; wc.count_ratio = 0; wc.list_ratio = 0; wc.workload_seed = cli.seed;
        for (AlgoKind ak : {AlgoKind::kSGTopK, AlgoKind::kM10_16b4, AlgoKind::kH10}) {
          RocksEnvConfig ecfg{MakeRunDbDir(cli.db_dir_root, "batch_" + std::to_string(int(ak))), 256, 32};
          RealRocksSession sess(ecfg);
          RealRocksKV kv(&sess, "batch_topk", 1);
          Rng rng(cli.seed);
          auto ccp = BuildCC(k, 65536); auto hkp = BuildHK(k, 65536);
          auto sgp = SGParams::FromExactBudget(k, 65536); SGDecayTable lut(0.9);
          DispatchCmd(ak, TopKCommand{CommandType::kReserve, {}, {}}, kv, ccp, hkp, sgp, lut, rng, nullptr);
          ZipfCommandStream stream(wc);
          auto snap0 = sess.Snapshot();
          auto t0 = std::chrono::steady_clock::now();
          uint64_t wire = 0, fed = 0;
          TopKCommand sc, bc; bc.type = CommandType::kIncrBy;
          while (stream.Next(&sc)) {
            if ((sc.type != CommandType::kAdd && sc.type != CommandType::kIncrBy) || sc.items.empty()) continue;
            uint32_t inc = (sc.type == CommandType::kIncrBy && !sc.increments.empty()) ? sc.increments[0] : 1U;
            bc.items.push_back(std::move(sc.items[0])); bc.increments.push_back(inc); ++fed;
            if (bc.items.size() == bsz) {
              wire += 36 + bsz * 76;
              DispatchCmd(ak, bc, kv, ccp, hkp, sgp, lut, rng, nullptr);
              bc.items.clear(); bc.increments.clear();
            }
          }
          if (!bc.items.empty()) {
            wire += 36 + bc.items.size() * 76;
            DispatchCmd(ak, bc, kv, ccp, hkp, sgp, lut, rng, nullptr);
          }
          sess.DrainCompactions();
          auto t1 = std::chrono::steady_clock::now();
          auto snap1 = sess.Snapshot();
          uint64_t wb = snap1.wal_bytes - snap0.wal_bytes;
          double mins = (16384.0 / ((double(wb) / double(fed) * 20000.0) / (1024.0 * 1024.0))) / 60.0;
          double kops = (double(fed) / std::chrono::duration<double>(t1 - t0).count()) / 1000.0;
          double repl_amp = double(wb) / double(wire);
          std::cout << "k=" << k << " B=" << bsz << " " << AlgoName(ak)
                    << ": WAL=" << (wb / 1048576.0) << "MiB ReplAmp=" << repl_amp
                    << "x Window=" << mins << "min Tput=" << kops << "K/s\n";
          CsvWriter::Row row;
          row.exp = exp_tag; row.suite = "7"; row.algorithm = AlgoName(ak); row.case_name = "batch_wal";
          row.k = std::to_string(k); row.item_bytes = "64"; row.batch = std::to_string(bsz);
          row.alpha = "1.0"; row.seed = cli.seed;
          row.logical_mib = CsvWriter::Fmt(kv.stats().write_bytes / 1048576.0, 2);
          row.wal_mib = CsvWriter::Fmt(wb / 1048576.0, 2);
          row.repl_amp = CsvWriter::Fmt(repl_amp, 2);
          row.window_min = CsvWriter::Fmt(mins, 2);
          row.throughput_kps = CsvWriter::Fmt(kops, 2);
          row.budget_bytes = "65536";
          csv.WriteRow(row);
        }
      }
    }
  }
  }  // end legacy/b1/b4

  if (cli.exp == "b2") {
    std::cout << "=== EXP-B2: Equal Total Budget (incl. Raw Strings) & Read-Heavy (1:4:1:4) ===\n";
    struct B2Profile {
      const char *name;
      uint32_t k;
      uint32_t ilen;
      uint64_t total_budget;
    };
    const std::vector<B2Profile> profiles = {
        {"P2", 100, 13, 65536},
        {"P3", 100, 128, 65536},
        {"P5", 1000, 13, 131072},
        {"P6", 1000, 256, 393216},
    };

    std::cout << "--- Part A: In-Memory Equal-Total-Budget Accuracy (200K cmds, U=100K, a=1.0) ---\n";
    for (const auto &p : profiles) {
      for (AlgoKind ak : {AlgoKind::kSGTopK, AlgoKind::kM10_16b4, AlgoKind::kH10}) {
        uint64_t sb = 0;
        auto m = RunMemCaseEqualBudget(ak, 200000, 100000, 1.0, p.ilen, p.total_budget, p.k, false, cli.seed, &sb);
        std::cout << p.name << "_mem_eq " << AlgoName(ak) << " (Total=" << p.total_budget
                  << "B Sketch=" << sb << "B): Rec=" << m.recall << " ARE=" << m.are
                  << " Logical=" << m.write_mib << "MiB\n";
        CsvWriter::Row row;
        row.exp = "b2"; row.suite = "b2_mem"; row.algorithm = AlgoName(ak);
        row.case_name = std::string(p.name) + "_eq_mem";
        row.k = std::to_string(p.k); row.item_bytes = std::to_string(p.ilen);
        row.alpha = "1.0"; row.seed = cli.seed;
        row.recall = CsvWriter::Fmt(m.recall, 4); row.are = CsvWriter::Fmt(m.are, 6);
        row.logical_mib = CsvWriter::Fmt(m.write_mib, 2);
        row.budget_bytes = std::to_string(p.total_budget);
        csv.WriteRow(row);
      }
    }

    std::cout << "--- Part B: Real RocksDB Read-Heavy (ADD:QUERY:COUNT:LIST = 1:4:1:4) ---\n";
    for (const auto &p : profiles) {
      const uint64_t rh_cmds = (p.k >= 1000) ? 10000ULL : 50000ULL;
      const uint64_t rh_warmup = 10000ULL;
      for (AlgoKind ak : {AlgoKind::kSGTopK, AlgoKind::kM10_16b4, AlgoKind::kH10}) {
        auto r = RunRocksSingle(ak, rh_cmds, rh_warmup, 100000, 1.0, p.ilen, p.total_budget, p.k,
                                true, true, cli.seed, cli.db_dir_root, true);
        std::cout << p.name << "_rh " << AlgoName(ak)
                  << " (cmds=" << rh_cmds << " Total=" << p.total_budget << "B Sketch=" << r.sketch_budget << "B)"
                  << ": WAL=" << r.wal_mib << "MiB SST=" << r.sst_kib << "KiB"
                  << " All(P50=" << r.p50_us << ",P99=" << r.p99_us << ")us"
                  << " LIST(P50=" << r.list_p50_us << ",P99=" << r.list_p99_us << ")us"
                  << " ColdQ(P50=" << r.cold_query_p50_us << ",P99=" << r.cold_query_p99_us << ")us"
                  << " Rec=" << r.recall << " ARE=" << r.are << "\n";
        CsvWriter::Row row;
        row.exp = "b2"; row.suite = "b2_rh"; row.algorithm = AlgoName(ak);
        row.case_name = std::string(p.name) + "_rh";
        row.k = std::to_string(p.k); row.item_bytes = std::to_string(p.ilen);
        row.alpha = "1.0"; row.seed = cli.seed;
        row.recall = CsvWriter::Fmt(r.recall, 4); row.are = CsvWriter::Fmt(r.are, 6);
        row.logical_mib = CsvWriter::Fmt(r.logical_mib, 2); row.wal_mib = CsvWriter::Fmt(r.wal_mib, 2);
        row.flush_mib = CsvWriter::Fmt(r.flush_mib, 2); row.compact_mib = CsvWriter::Fmt(r.compact_mib, 2);
        row.write_amp = CsvWriter::Fmt(r.write_amp, 3); row.sst_kib = CsvWriter::Fmt(r.sst_kib, 2);
        row.p50_us = CsvWriter::Fmt(r.p50_us, 2); row.p99_us = CsvWriter::Fmt(r.p99_us, 2);
        row.list_p50_us = CsvWriter::Fmt(r.list_p50_us, 2); row.list_p99_us = CsvWriter::Fmt(r.list_p99_us, 2);
        row.cold_query_p50_us = CsvWriter::Fmt(r.cold_query_p50_us, 2);
        row.cold_query_p99_us = CsvWriter::Fmt(r.cold_query_p99_us, 2);
        row.budget_bytes = std::to_string(p.total_budget);
        csv.WriteRow(row);
      }
    }
  }
  if (cli.exp == "b3") {
    std::cout << "=== EXP-B3: Capacity Scaling (k=1000,5000,10000 x 3 Paths x B=1,50, SG-TopK) ===\n";
    const uint32_t ilen = 64;
    const uint64_t budget = 65536;
    const uint64_t total_ops = 10000;

    for (uint32_t k : {1000U, 5000U, 10000U}) {
      const size_t dir_bytes = ((k + 31U) / 32U) * 8ULL + 8ULL;
      for (const char *path_name : {"hot_hit", "tail_update", "cold_promote"}) {
        for (uint32_t bsz : {1U, 50U}) {
          std::string tag = "b3_k" + std::to_string(k) + "_" + path_name + "_b" + std::to_string(bsz);
          std::string run_dir = MakeRunDbDir(cli.db_dir_root, tag);
          RocksEnvConfig ecfg{run_dir, 512, 32};
          RealRocksSession sess(ecfg);
          RealRocksKV kv(&sess, "b3_topk", 1);
          Rng rng(cli.seed);
          auto sgp = SGParams::FromExactBudget(k, budget, 0.9, 0x243F6A8885A308D3ULL);
          SGDecayTable lut(sgp.decay);
          auto ccp = BuildCC(k, budget);
          auto hkp = BuildHK(k, budget);

          DispatchCmd(AlgoKind::kSGTopK, TopKCommand{CommandType::kReserve, {}, {}}, kv, ccp, hkp, sgp, lut, rng, nullptr);

          // Pre-fill top-k: first half high-count hot items (100000), second half tail items (100).
          const uint32_t half = k / 2;
          for (uint32_t i = 0; i < k; i += 100) {
            TopKCommand pre;
            pre.type = CommandType::kIncrBy;
            for (uint32_t j = i; j < std::min(k, i + 100U); ++j) {
              pre.items.push_back(MakePaddedKey("H_", j, ilen));
              pre.increments.push_back(j < half ? 100000U : 100U);
            }
            DispatchCmd(AlgoKind::kSGTopK, pre, kv, ccp, hkp, sgp, lut, rng, nullptr);
          }
          sess.DrainCompactions();
          kv.ResetStats();
          auto snap0 = sess.Snapshot();
          double cpu0 = GetCpuSec();
          auto t0 = std::chrono::steady_clock::now();

          std::vector<double> lats;
          const uint64_t num_batches = (total_ops + bsz - 1) / bsz;
          lats.reserve(num_batches);

          uint64_t op_idx = 0;
          for (uint64_t b = 0; b < num_batches; ++b) {
            TopKCommand cmd;
            cmd.type = CommandType::kIncrBy;
            uint64_t cur_bsz = std::min<uint64_t>(bsz, total_ops - op_idx);
            cmd.items.reserve(cur_bsz);
            cmd.increments.reserve(cur_bsz);
            for (uint64_t j = 0; j < cur_bsz; ++j, ++op_idx) {
              if (std::strcmp(path_name, "hot_hit") == 0) {
                cmd.items.push_back(MakePaddedKey("H_", op_idx % half, ilen));
                cmd.increments.push_back(1U);
              } else if (std::strcmp(path_name, "tail_update") == 0) {
                cmd.items.push_back(MakePaddedKey("H_", half + (op_idx % (k - half)), ilen));
                cmd.increments.push_back(1U);
              } else {
                cmd.items.push_back(MakePaddedKey("C_", op_idx, ilen));
                cmd.increments.push_back(50000U);
              }
            }
            auto c0 = std::chrono::steady_clock::now();
            DispatchCmd(AlgoKind::kSGTopK, cmd, kv, ccp, hkp, sgp, lut, rng, nullptr);
            auto c1 = std::chrono::steady_clock::now();
            lats.push_back(std::chrono::duration<double, std::micro>(c1 - c0).count());
          }

          sess.DrainCompactions();
          auto t1 = std::chrono::steady_clock::now();
          double cpu1 = GetCpuSec();
          auto snap1 = sess.Snapshot();

          double wall_sec = std::chrono::duration<double>(t1 - t0).count();
          double cpu_pct = wall_sec > 0.0 ? 100.0 * (cpu1 - cpu0) / wall_sec : 0.0;
          double p50 = Percentile(lats, 0.50);
          double p99 = Percentile(lats, 0.99);
          double p999 = Percentile(lats, 0.999);
          uint64_t d_wal = snap1.wal_bytes - snap0.wal_bytes;
          double wal_mib = d_wal / 1048576.0;
          double logical_mib = kv.stats().write_bytes / 1048576.0;
          double batch_write_b = double(kv.stats().write_bytes) / double(num_batches);
          double db_dir_kib = DirSizeBytes(run_dir) / 1024.0;
          double tput_kps = (double(total_ops) / wall_sec) / 1000.0;
          auto sp = sess.FlushAndCompact();
          double sst_kib = sp.sst_compact_bytes / 1024.0;

          std::cout << "k=" << k << " (D=" << dir_bytes << "B) " << std::left << std::setw(12) << path_name
                    << " B=" << std::setw(2) << bsz
                    << " | P50=" << std::fixed << std::setprecision(1) << p50
                    << "us P99=" << p99 << "us P99.9=" << p999 << "us"
                    << " | CPU=" << cpu_pct << "% DBDir=" << db_dir_kib << "KiB SST=" << sst_kib << "KiB"
                    << " | BatchW=" << batch_write_b << "B WAL=" << std::setprecision(2) << wal_mib
                    << "MiB Tput=" << tput_kps << "K/s\n";

          CsvWriter::Row row;
          row.exp = "b3"; row.suite = "b3_cap"; row.algorithm = "SG-TopK"; row.case_name = path_name;
          row.k = std::to_string(k); row.item_bytes = std::to_string(ilen); row.batch = std::to_string(bsz);
          row.seed = cli.seed;
          row.logical_mib = CsvWriter::Fmt(logical_mib, 2);
          row.wal_mib = CsvWriter::Fmt(wal_mib, 2);
          row.sst_kib = CsvWriter::Fmt(sst_kib, 2);
          row.p50_us = CsvWriter::Fmt(p50, 2);
          row.p99_us = CsvWriter::Fmt(p99, 2);
          row.p999_us = CsvWriter::Fmt(p999, 2);
          row.cpu_pct = CsvWriter::Fmt(cpu_pct, 1);
          row.db_dir_kib = CsvWriter::Fmt(db_dir_kib, 2);
          row.batch_write_b = CsvWriter::Fmt(batch_write_b, 1);
          row.throughput_kps = CsvWriter::Fmt(tput_kps, 2);
          row.budget_bytes = std::to_string(budget);
          csv.WriteRow(row);
        }
      }
    }
  }

  return 0;
}
