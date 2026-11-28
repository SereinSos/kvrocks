/**
 * @file bench_main.cc
 * @brief TopK 模拟器正式实测入口（支持 CLI 参数与 scripts/topk_bench.sh 生成的 run_plan_full.env）。
 *
 * - 默认模式（未定义 TOPK_SIM_USE_ROCKSDB）：进程内模拟 KV，快速验证逻辑统计与精度；
 * - 嵌入式 RocksDB 模式（TOPK_SIM_USE_ROCKSDB=1，链接 kvrocks_objs）：每组配型独立创建空 db_dir，
 *   按 kvrocks.conf 打开 engine::Storage，采集真实 P50/P99 延迟、block cache 命中率与 compaction 写字节。
 */
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>

#include "cc/cc_metadata.h"
#include "cc/cf_calibration.h"
#include "cc/cuckoo_counter.h"
#include "common/heap_fixed.h"
#include "common/layouts.h"
#include "common/trace_runner.h"
#include "hk/heavy_keeper.h"
#include "hk/hk_calibration.h"
#include "hk/hk_metadata.h"

namespace {

using namespace topk_sim;

struct BenchConfig {
  std::string cases_csv = "M1,M4,M6,H1,H4,H6";
  uint64_t total_commands = 100000;
  uint64_t warmup_commands = 0;
  uint32_t universe_size = 100000;
  double zipf_alpha = 1.0;
  uint32_t item_len = 13;
  uint64_t memory_budget = 65536;
  uint32_t k = 100;
  uint64_t seed = 42;
  uint32_t num_instances = 1;
  uint32_t num_threads = 1;
  std::string workload = "write-heavy";
  CCBucketEncoding cc_encoding = CCBucketEncoding::k16B_3Entries;
  uint32_t cc_maxloop = 0;
  bool collect_latency = true;
  bool run_calibration = true;
  std::string kvrocks_conf;
  std::string base_db_dir = "./run_db";
  bool keep_db_dir = false;
  bool full_compact = false;
  uint32_t page_size_override = 0;
  std::string out_csv = "results.csv";
};

std::string StripQuotes(std::string s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) s.erase(s.begin());
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.pop_back();
  if (s.size() >= 2 && ((s.front() == '"' && s.back() == '"') || (s.front() == '\'' && s.back() == '\''))) {
    return s.substr(1, s.size() - 2);
  }
  return s;
}

void ApplyKeyValue(const std::string &key, const std::string &raw_val, BenchConfig *cfg) {
  std::string val = StripQuotes(raw_val);
  if (key == "cases" || key == "ALL_CASES") {
    cfg->cases_csv = val;
  } else if (key == "commands" || key == "TOTAL_COMMANDS") {
    cfg->total_commands = std::stoull(val);
  } else if (key == "warmup" || key == "WARMUP_COMMANDS") {
    cfg->warmup_commands = std::stoull(val);
  } else if (key == "universe" || key == "UNIVERSE_SIZE") {
    cfg->universe_size = static_cast<uint32_t>(std::stoul(val));
  } else if (key == "alpha" || key == "ZIPF_ALPHA") {
    cfg->zipf_alpha = std::stod(val);
  } else if (key == "item-len" || key == "ITEM_LEN") {
    uint32_t len = static_cast<uint32_t>(std::stoul(val));
    if (len == 0) {
      throw std::invalid_argument("item-len must be >= 1");
    }
    cfg->item_len = len;
  } else if (key == "budget" || key == "MEMORY_BUDGET") {
    cfg->memory_budget = std::stoull(val);
  } else if (key == "k" || key == "TOPK_K") {
    cfg->k = static_cast<uint32_t>(std::stoul(val));
  } else if (key == "seed" || key == "SEED") {
    cfg->seed = std::stoull(val);
  } else if (key == "instances" || key == "NUM_INSTANCES") {
    cfg->num_instances = static_cast<uint32_t>(std::stoul(val));
  } else if (key == "threads" || key == "NUM_THREADS") {
    cfg->num_threads = static_cast<uint32_t>(std::stoul(val));
  } else if (key == "workload" || key == "WORKLOAD") {
    if (val == "write-heavy" || val == "read-heavy") {
      cfg->workload = val;
    } else {
      throw std::invalid_argument("Unsupported workload: " + val +
                                  " (expected write-heavy or read-heavy)");
    }
  } else if (key == "cc-encoding" || key == "CC_ENCODING") {
    if (val == "8b" || val == "8B" || val == "k8B_4Entries" || val == "0") {
      cfg->cc_encoding = CCBucketEncoding::k8B_4Entries;
    } else if (val == "16b" || val == "16B" || val == "k16B_3Entries" || val == "1") {
      cfg->cc_encoding = CCBucketEncoding::k16B_3Entries;
    } else if (val == "16b-narrow" || val == "16B-narrow" || val == "narrow" ||
               val == "k16B_3Entries_Narrow" || val == "2") {
      cfg->cc_encoding = CCBucketEncoding::k16B_3Entries_Narrow;
    } else if (val == "12b4" || val == "12b" || val == "12B4" ||
               val == "k16B_4Entries_12b" || val == "3") {
      cfg->cc_encoding = CCBucketEncoding::k16B_4Entries_12b;
    } else if (val == "16b4" || val == "16B4" ||
               val == "k16B_4Entries_16b" || val == "4") {
      cfg->cc_encoding = CCBucketEncoding::k16B_4Entries_16b;
    } else if (val == "16b4-24" || val == "16B4-24" ||
               val == "k16B_4Entries_16b24" || val == "5") {
      cfg->cc_encoding = CCBucketEncoding::k16B_4Entries_16b24;
    } else {
      throw std::invalid_argument("Unsupported cc-encoding: " + val +
                                  " (expected 8b, 16b, 16b-narrow, 12b4, 16b4, or 16b4-24)");
    }
  } else if (key == "cc-maxloop" || key == "CC_MAXLOOP") {
    cfg->cc_maxloop = static_cast<uint32_t>(std::stoul(val));
  } else if (key == "latency" || key == "COLLECT_LATENCY") {
    cfg->collect_latency = (val == "1" || val == "true" || val == "yes");
  } else if (key == "calibrate" || key == "RUN_CALIBRATION") {
    cfg->run_calibration = (val == "1" || val == "true" || val == "yes");
  } else if (key == "conf" || key == "KVROCKS_CONF") {
    cfg->kvrocks_conf = val;
  } else if (key == "db-dir" || key == "BASE_DB_DIR") {
    cfg->base_db_dir = val;
  } else if (key == "keep-db" || key == "KEEP_DB_DIR") {
    cfg->keep_db_dir = (val == "1" || val == "true" || val == "yes");
  } else if (key == "full-compact" || key == "FULL_COMPACT") {
    cfg->full_compact = (val == "1" || val == "true" || val == "yes");
  } else if (key == "page-size" || key == "PAGE_SIZE") {
    size_t pos = 0;
    long long parsed = 0;
    try {
      parsed = std::stoll(val, &pos);
    } catch (const std::out_of_range &) {
      throw std::invalid_argument(
          "page-size must be 0 or a multiple of 16 in [16, " +
          std::to_string(kRocksDBDefaultBlockSize) + "]: " + val);
    }
    if (pos != val.size() || parsed < 0 ||
        parsed > static_cast<long long>(kRocksDBDefaultBlockSize)) {
      throw std::invalid_argument(
          "page-size must be 0 or a multiple of 16 in [16, " +
          std::to_string(kRocksDBDefaultBlockSize) + "]: " + val);
    }
    uint32_t ps = static_cast<uint32_t>(parsed);
    if (ps != 0 && (ps < 16 || ps > kRocksDBDefaultBlockSize || (ps % 16) != 0)) {
      throw std::invalid_argument(
          "page-size must be 0 or a multiple of 16 in [16, " +
          std::to_string(kRocksDBDefaultBlockSize) + "]: " + val);
    }
    cfg->page_size_override = ps;
  } else if (key == "out" || key == "OUT_CSV") {
    cfg->out_csv = val;
  }
}

bool LoadPlanFile(const std::string &path, BenchConfig *cfg) {
  std::ifstream ifs(path);
  if (!ifs.is_open()) {
    std::cerr << "Failed to open plan file: " << path << "\n";
    return false;
  }
  std::string line;
  while (std::getline(ifs, line)) {
    std::string trimmed = StripQuotes(line);
    if (trimmed.empty() || trimmed[0] == '#') continue;
    auto eq = line.find('=');
    if (eq == std::string::npos) continue;
    std::string key = StripQuotes(line.substr(0, eq));
    std::string val = line.substr(eq + 1);
    ApplyKeyValue(key, val, cfg);
  }
  return true;
}

std::vector<std::string> SplitCsv(const std::string &csv) {
  std::vector<std::string> out;
  std::stringstream ss(csv);
  std::string item;
  while (std::getline(ss, item, ',')) {
    std::string cleaned = StripQuotes(item);
    if (!cleaned.empty()) out.push_back(cleaned);
  }
  return out;
}

CCParams MakeCCParams(const BenchConfig &cfg) {
  CCParams p;
  p.k = cfg.k;
  p.bucket_encoding = cfg.cc_encoding;
  const uint64_t cell_bytes = CCBucketEncodedBytes(p.bucket_encoding);
  // R14: w 取不超过预算的最大 2 的幂（2 个数组 × w × cell_bytes <= memory_budget）
  uint64_t max_w = cfg.memory_budget / (2ULL * cell_bytes);
  if (max_w < 1) max_w = 1;
  uint64_t pow2_w = std::bit_floor(max_w);
  p.w = static_cast<uint32_t>(pow2_w);
  p.epsilon = 0.01;
  p.delta = 10;
  p.maxloop = cfg.cc_maxloop;
  p.page_size = 2048;
  return p;
}

const char *CCEncodingName(CCBucketEncoding enc) {
  switch (enc) {
    case CCBucketEncoding::k8B_4Entries:
      return "8Byte";
    case CCBucketEncoding::k16B_3Entries:
      return "16Byte";
    case CCBucketEncoding::k16B_3Entries_Narrow:
      return "16Byte-narrow";
    case CCBucketEncoding::k16B_4Entries_12b:
      return "16Byte-12b4";
    case CCBucketEncoding::k16B_4Entries_16b:
      return "16Byte-16b4";
    case CCBucketEncoding::k16B_4Entries_16b24:
      return "16Byte-16b4-24";
  }
  return "unknown";
}

HKParams MakeHKParams(const BenchConfig &cfg) {
  HKParams p;
  p.k = cfg.k;
  p.depth = 7;
  uint64_t w = cfg.memory_budget / (static_cast<uint64_t>(p.depth) * 8ULL);
  p.width = static_cast<uint32_t>(w > 0 ? w : 1);
  p.decay = 0.9;
  p.page_size = 2048;
  return p;
}

uint64_t SaturatingAddU64(uint64_t a, uint64_t b) {
  constexpr uint64_t kMax = std::numeric_limits<uint64_t>::max();
  return (a > kMax - b) ? kMax : (a + b);
}

uint64_t SaturatingMulU64(uint64_t a, uint64_t b) {
  constexpr uint64_t kMax = std::numeric_limits<uint64_t>::max();
  if (a == 0 || b == 0) return 0;
  return (a > kMax / b) ? kMax : (a * b);
}

uint64_t CCCounterBytes(const CCParams &p) {
  return SaturatingMulU64(
      SaturatingMulU64(2ULL, static_cast<uint64_t>(p.w)),
      static_cast<uint64_t>(CCBucketEncodedBytes(p.bucket_encoding)));
}

uint64_t CCHeapSlots(const CCParams &p) {
  const double extra_d = std::ceil(p.epsilon * static_cast<double>(p.k));
  if (!std::isfinite(extra_d) || extra_d < 0.0 ||
      extra_d >= static_cast<double>(std::numeric_limits<uint64_t>::max())) {
    return std::numeric_limits<uint64_t>::max();
  }
  return SaturatingAddU64(static_cast<uint64_t>(p.k), static_cast<uint64_t>(extra_d));
}

uint64_t CCHeapBytes(const CCParams &p, uint32_t item_len) {
  const uint64_t slots = CCHeapSlots(p);
  // CCSlot 编码：4 B item_len + item_len + 4 B f_now + 4 B f_start
  return SaturatingMulU64(slots, SaturatingAddU64(static_cast<uint64_t>(item_len), 12ULL));
}

uint64_t CCHeapFixedBytes(const CCParams &p, uint32_t item_len) {
  const uint64_t slots = CCHeapSlots(p);
  // HeapMeta（4 + slots * (13 + 8)）+ item 原文（slots * item_len）
  const uint64_t meta_bytes = SaturatingAddU64(
      4ULL, SaturatingMulU64(slots, static_cast<uint64_t>(kHeapMetaSlotFixedBytes) + 8ULL));
  return SaturatingAddU64(meta_bytes, SaturatingMulU64(slots, static_cast<uint64_t>(item_len)));
}

uint64_t HKCounterBytes(const HKParams &p) {
  return SaturatingMulU64(
      SaturatingMulU64(static_cast<uint64_t>(p.depth), static_cast<uint64_t>(p.width)), 8ULL);
}

uint64_t HKHeapBytes(const HKParams &p, uint32_t item_len) {
  // HKHeapEntry 编码：4 B item_len + item_len + 4 B count
  return SaturatingMulU64(
      static_cast<uint64_t>(p.k), SaturatingAddU64(static_cast<uint64_t>(item_len), 8ULL));
}

uint64_t HKHeapFixedBytes(const HKParams &p, uint32_t item_len) {
  const uint64_t slots = static_cast<uint64_t>(p.k);
  // HeapMeta（4 + slots * (13 + 4)）+ item 原文（slots * item_len）
  const uint64_t meta_bytes = SaturatingAddU64(
      4ULL, SaturatingMulU64(slots, static_cast<uint64_t>(kHeapMetaSlotFixedBytes) + 4ULL));
  return SaturatingAddU64(meta_bytes, SaturatingMulU64(slots, static_cast<uint64_t>(item_len)));
}

template <CellLayout BL, SlotLayout HL>
uint64_t MaxSingleRecordBytes(const Geometry &geo, uint64_t slots, uint64_t slot_encoded_bytes,
                              uint32_t item_len, BL bl, HL hl) {
  uint64_t max_bucket = 0;
  if constexpr (std::same_as<BL, BucketBlobLayout>) {
    max_bucket = SaturatingMulU64(geo.total_cells, static_cast<uint64_t>(geo.cell_bytes));
  } else {
    max_bucket = bl.RecordSize(0, geo);
  }
  uint64_t max_heap = 0;
  if constexpr (std::same_as<HL, HeapBlobLayout>) {
    // EncodeHeapBlob: 4 B num_slots + slots * (4 B len + slot_encoded_bytes)
    const uint64_t per_slot = SaturatingAddU64(4ULL, slot_encoded_bytes);
    max_heap = SaturatingAddU64(4ULL, SaturatingMulU64(slots, per_slot));
  } else if constexpr (std::same_as<HL, HeapFixedLayout>) {
    // 'H' HeapMeta 与 'V' item 原文两条路径取较大值
    const uint64_t per_slot = SaturatingAddU64(
        static_cast<uint64_t>(kHeapMetaSlotFixedBytes), static_cast<uint64_t>(hl.tail_bytes));
    const uint64_t meta_bytes = SaturatingAddU64(4ULL, SaturatingMulU64(slots, per_slot));
    max_heap = std::max<uint64_t>(meta_bytes, static_cast<uint64_t>(item_len));
  } else {
    // HeapSlotLayout: 单槽记录为 slot_encoded_bytes（二级索引 'I' 的 value 为 4 B，不大于单槽）
    max_heap = slot_encoded_bytes;
  }
  return std::max(max_bucket, max_heap);
}

void PrintUsage(const char *prog) {
  std::cout << "Usage: " << prog << " [options]\n"
            << "  --plan=<run_plan_full.env> Load options generated by scripts/topk_bench.sh\n"
            << "  --cases=<M1,M4,H1,...>   Comma-separated case IDs (M1-M13, H1-H13)\n"
            << "  --commands=<N>           Total main workload commands (default 100000)\n"
            << "  --warmup=<N>             Warmup commands before measuring (default 0)\n"
            << "  --universe=<N>           Distinct item universe size (default 100000)\n"
            << "  --alpha=<double>         Zipf alpha skew (default 1.0)\n"
            << "  --item-len=<bytes>       Fixed generated item byte length (default 13)\n"
            << "  --workload=<mode>        Workload mix: write-heavy (90/5/4/1) | read-heavy (10/40/40/10)\n"
            << "  --budget=<bytes>         Counter memory budget in bytes (default 65536)\n"
            << "  --k=<N>                  Top-K size (default 100)\n"
            << "  --cc-encoding=<mode>     CC bucket encoding: 8b | 16b | 16b-narrow | 12b4 | 16b4 | 16b4-24 (default 16b)\n"
            << "  --cc-maxloop=<N>         CC Kickout maxloop (default 0)\n"
            << "  --instances=<N>          Number of TopK keys on one Kvrocks storage (default 1)\n"
            << "  --threads=<N>            Concurrent worker threads (default 1; >1 shards keys across threads)\n"
            << "  --seed=<N>               Fixed RNG seed (default 42)\n"
            << "  --latency=<0|1>          Collect P50/P99 latency (default 1)\n"
            << "  --calibrate=<0|1>        Run pre-benchmark calibration (default 1)\n"
            << "  --conf=<kvrocks.conf>    kvrocks.conf path (required when TOPK_SIM_USE_ROCKSDB=1)\n"
            << "  --db-dir=<path>          Base directory for per-case isolated DB dirs\n"
            << "  --keep-db=<0|1>          Keep per-case DB dirs after run (default 0)\n"
            << "  --full-compact=<0|1>     Run full CompactRange after Flush for space-amp lower bound (default 0)\n"
            << "  --page-size=<bytes>      Override Bucket-Page size in bytes (default 0 = keep case default; 16.."
            << kRocksDBDefaultBlockSize << ", multiple of 16)\n"
            << "  --out=<results.csv>      Output CSV path (default results.csv)\n";
}

struct BenchRow {
  std::string algo;
  uint64_t counter_bytes = 0;
  uint64_t heap_bytes = 0;
  ExperimentResult result;
  bool invalid_1mib = false;
  uint64_t max_record_bytes = 0;
};

void PrintTable(const BenchConfig &cfg, const std::vector<BenchRow> &rows) {
  const bool multi_inst = (cfg.num_instances > 1);
  int case_w = 6;
  for (const auto &row : rows) {
    case_w = std::max(case_w, static_cast<int>(row.result.case_id.size()) + 2);
  }
  const int line_w = case_w + 112;
  std::cout << "\n"
            << std::left << std::setw(case_w) << "Case"
            << std::setw(6) << "Algo"
            << std::right << std::setw(10) << "Gets"
            << std::setw(10) << "MGetKeys"
            << std::setw(10) << "Puts"
            << std::setw(14) << "WriteBytes"
            << std::setw(10) << "P50(us)"
            << std::setw(10) << "P99(us)"
            << std::setw(10) << "CacheHit"
            << std::setw(14) << "CompactBytes"
            << std::setw(9) << "Recall"
            << std::setw(9) << "ARE" << "\n";
  std::cout << std::string(static_cast<size_t>(line_w), '-') << "\n";
  for (const auto &row : rows) {
    const auto &r = row.result;
    if (row.invalid_1mib) {
      std::cout << std::left << std::setw(case_w) << r.case_id
                << std::setw(6) << row.algo
                << std::right << std::setw(10) << "NA"
                << std::setw(10) << "NA"
                << std::setw(10) << "NA"
                << std::setw(14) << "NA"
                << std::setw(10) << "NA"
                << std::setw(10) << "NA"
                << std::setw(10) << "NA"
                << std::setw(14) << "NA"
                << std::setw(9) << "NA"
                << std::setw(9) << "NA" << "\n";
      continue;
    }
    std::cout << std::left << std::setw(case_w) << r.case_id
              << std::setw(6) << row.algo
              << std::right << std::setw(10) << r.kv_stats.get_count
              << std::setw(10) << r.kv_stats.multiget_keys
              << std::setw(10) << r.kv_stats.put_count
              << std::setw(14) << r.kv_stats.write_bytes
              << std::fixed << std::setprecision(2)
              << std::setw(10) << r.storage_metrics.p50_latency_us
              << std::setw(10) << r.storage_metrics.p99_latency_us
              << std::setprecision(4)
              << std::setw(10) << r.storage_metrics.block_cache_hit_ratio
              << std::setw(14) << r.storage_metrics.compaction_write_bytes;
    if (multi_inst) {
      std::cout << std::setw(9) << "NA" << std::setw(9) << "NA" << "\n";
    } else {
      std::cout << std::setw(9) << r.accuracy.recall
                << std::setw(9) << r.accuracy.are << "\n";
    }
  }
  if (multi_inst) {
    std::cout << "Note: instances=" << cfg.num_instances
              << " (>1), recall/precision/are are NA (only instance 0 is tracked).\n";
  } else {
    std::cout << "Note: instances=1, block_cache_hit_ratio is not comparable across layouts "
                 "(small dataset; reads mostly hit memtable).\n";
  }
}

bool WriteCsv(const std::string &path, const BenchConfig &cfg, const std::vector<BenchRow> &rows) {
  std::ofstream ofs(path);
  if (!ofs.is_open()) {
    std::cerr << "Failed to open output CSV: " << path << "\n";
    return false;
  }
  const bool multi_inst = (cfg.num_instances > 1);
  const std::string note_str =
      multi_inst ? "multi_instance_accuracy_na" : "single_instance_cache_hit_uncomparable";

  // 保留前 19 列顺序与语义不变，新增 ST-1 / ST-2 / ST-4 / ST-5 列一律追加在末尾
  ofs << "case_id,algo,budget_bytes,k,commands,measured,gets,mget_calls,mget_keys,puts,deletes,"
         "write_bytes,p50_us,p99_us,block_cache_hit_ratio,compaction_write_bytes,recall,precision,are,"
         "wal_bytes,flush_bytes,write_amp,"
         "logical_data_bytes,sst_bytes_after_flush,live_bytes_after_flush,space_amp_after_flush,"
         "sst_bytes_after_compact,live_bytes_after_compact,space_amp_after_compact,peak_sst_bytes,"
         "counter_bytes,heap_bytes,notes,"
         "allocated_bucket_pages,nonempty_buckets,bucket_page_util,bucket_payload_ratio\n";
  for (const auto &row : rows) {
    const auto &r = row.result;
    const auto &sm = r.storage_metrics;
    if (row.invalid_1mib) {
      std::string row_notes = note_str;
      if (!cfg.run_calibration) {
        row_notes += ";calibration_skipped";
      }
      row_notes += ";INVALID_1MiB";
      ofs << r.case_id << "," << row.algo << "," << cfg.memory_budget << "," << cfg.k << ","
          << "NA,NA,NA,NA,NA,NA,NA,NA,NA,NA,NA,NA,NA,NA,NA,"
          << "NA,NA,NA,NA,NA,NA,NA,NA,NA,NA,NA,"
          << row.counter_bytes << "," << row.heap_bytes << "," << row_notes << ",NA,NA,NA,NA\n";
      continue;
    }
    ofs << r.case_id << "," << row.algo << "," << cfg.memory_budget << "," << cfg.k << ","
        << r.commands_executed << "," << r.measured_commands << ","
        << r.kv_stats.get_count << "," << r.kv_stats.multiget_calls << "," << r.kv_stats.multiget_keys << ","
        << r.kv_stats.put_count << "," << r.kv_stats.delete_count << "," << r.kv_stats.write_bytes << ","
        << std::fixed << std::setprecision(3)
        << sm.p50_latency_us << "," << sm.p99_latency_us << ","
        << std::setprecision(6)
        << sm.block_cache_hit_ratio << "," << sm.compaction_write_bytes << ",";

    if (multi_inst) {
      ofs << "NA,NA,NA,";
    } else {
      ofs << r.accuracy.recall << "," << r.accuracy.precision << "," << r.accuracy.are << ",";
    }

    // ST-1: wal_bytes, flush_bytes, write_amp
    if (sm.has_rocksdb_stats) {
      ofs << sm.wal_bytes << "," << sm.flush_bytes << ",";
      if (r.kv_stats.write_bytes > 0) {
        ofs << sm.write_amp << ",";
      } else {
        ofs << "NA,";
      }
    } else {
      ofs << "NA,NA,NA,";
    }

    // ST-2: logical_data_bytes, sst/live/space_amp after flush & optional compact, peak_sst_bytes
    if (sm.has_space_metrics) {
      ofs << sm.logical_data_bytes << "," << sm.sst_bytes_after_flush << "," << sm.live_bytes_after_flush << ",";
      if (sm.logical_data_bytes > 0) {
        ofs << sm.space_amp_after_flush << ",";
      } else {
        ofs << "NA,";
      }
      if (sm.has_compact_space) {
        ofs << sm.sst_bytes_after_compact << "," << sm.live_bytes_after_compact << ",";
        if (sm.logical_data_bytes > 0) {
          ofs << sm.space_amp_after_compact << ",";
        } else {
          ofs << "NA,";
        }
      } else {
        ofs << "NA,NA,NA,";
      }
      ofs << sm.peak_sst_bytes << ",";
    } else {
      ofs << "NA,NA,NA,NA,NA,NA,NA,NA,";
    }

    // ST-4 & ST-5 & CA-3: counter_bytes, heap_bytes, notes
    std::string row_notes = note_str;
    if (sm.bg_wait_timed_out) {
      row_notes += ";bg_wait_timeout";
    }
    if (!cfg.run_calibration) {
      row_notes += ";calibration_skipped";
    }
    ofs << row.counter_bytes << "," << row.heap_bytes << "," << row_notes;
    if (sm.has_bucket_util) {
      ofs << "," << sm.allocated_bucket_pages << "," << sm.nonempty_buckets << ",";
      if (std::isfinite(sm.bucket_page_util)) {
        ofs << std::fixed << std::setprecision(6) << sm.bucket_page_util << ",";
      } else {
        ofs << "NA,";
      }
      if (std::isfinite(sm.bucket_payload_ratio)) {
        ofs << std::fixed << std::setprecision(6) << sm.bucket_payload_ratio << "\n";
      } else {
        ofs << "NA\n";
      }
    } else {
      ofs << ",NA,NA,NA,NA\n";
    }
  }
  return true;
}

}  // namespace

int main(int argc, char **argv) {
  BenchConfig cfg;
  for (int i = 1; i < argc; ++i) {
    std::string arg(argv[i]);
    if (arg == "-h" || arg == "--help") {
      PrintUsage(argv[0]);
      return 0;
    }
    if (arg.rfind("--plan=", 0) == 0) {
      if (!LoadPlanFile(arg.substr(7), &cfg)) return 1;
    } else if (arg.rfind("--", 0) == 0) {
      auto eq = arg.find('=');
      if (eq == std::string::npos) {
        std::cerr << "Invalid flag (expected --key=value): " << arg << "\n";
        return 1;
      }
      ApplyKeyValue(arg.substr(2, eq - 2), arg.substr(eq + 1), &cfg);
    } else {
      std::cerr << "Unexpected argument: " << arg << "\n";
      return 1;
    }
  }

#ifdef TOPK_SIM_USE_ROCKSDB
  if (cfg.kvrocks_conf.empty()) {
    std::cerr << "Error: --conf=<kvrocks.conf> is required in TOPK_SIM_USE_ROCKSDB mode.\n";
    return 1;
  }
#endif

  auto selected_list = SplitCsv(cfg.cases_csv);
  if (selected_list.empty()) {
    std::cerr << "Error: no cases selected (--cases is empty).\n";
    return 1;
  }
  std::unordered_set<std::string> selected(selected_list.begin(), selected_list.end());

  if (cfg.run_calibration) {
    try {
      const auto cf_t0 = std::chrono::steady_clock::now();
      CFCalibrationReport cf_rep;
      auto s1 = RunCuckooFilterCalibration(cfg.seed, &cf_rep, cfg.kvrocks_conf, cfg.base_db_dir);
      const double cf_ms =
          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - cf_t0).count();
      bool cf_ok = s1.ok() && cf_rep.passed && cf_rep.commands_checked > 0 && cf_rep.verified_same_value_diff;
#ifdef TOPK_SIM_USE_ROCKSDB
      cf_ok = cf_ok && cf_rep.verified_real_cf;
#endif
      if (!cf_ok) {
        std::cerr << "[CALIBRATION FAILED] CF: status=" << s1.ToString()
                  << " passed=" << (cf_rep.passed ? 1 : 0)
                  << " cmds=" << cf_rep.commands_checked
                  << " real_cf=" << (cf_rep.verified_real_cf ? 1 : 0)
                  << " same_val_diff=" << (cf_rep.verified_same_value_diff ? 1 : 0)
                  << " detail=" << cf_rep.first_mismatch << "\n";
        return 1;
      }
      std::cout << "[CALIBRATION PASSED] CF cmds=" << cf_rep.commands_checked
                << " real_cf=" << (cf_rep.verified_real_cf ? 1 : 0)
                << " real_cf_reads=" << (cf_rep.verified_real_cf_reads ? 1 : 0)
                << " elapsed_ms=" << std::fixed << std::setprecision(1) << cf_ms << "\n";

      const auto hk_t0 = std::chrono::steady_clock::now();
      HKCalibrationReport hk_rep;
      auto s2 = RunPr3242Calibration(MakePr3242CalibrationTrace(), MakePr3242CalibrationParams(),
                                     cfg.seed, &hk_rep, cfg.kvrocks_conf, cfg.base_db_dir);
      const double hk_ms =
          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - hk_t0).count();
      const bool hk_ok = s2.ok() && hk_rep.passed &&
                         hk_rep.actual_gets == hk_rep.expected_gets &&
                         hk_rep.actual_puts == hk_rep.expected_puts &&
                         hk_rep.fields_matched;
      if (!hk_ok) {
        std::cerr << "[CALIBRATION FAILED] HK C0: status=" << s2.ToString()
                  << " gets=" << hk_rep.actual_gets << "/" << hk_rep.expected_gets
                  << " puts=" << hk_rep.actual_puts << "/" << hk_rep.expected_puts
                  << " fields=" << (hk_rep.fields_matched ? 1 : 0)
                  << " detail=" << hk_rep.first_mismatch << "\n";
        return 1;
      }
      std::cout << "[CALIBRATION PASSED] HK C0 gets=" << hk_rep.actual_gets
                << " puts=" << hk_rep.actual_puts
                << " fields_matched=1"
                << " elapsed_ms=" << std::fixed << std::setprecision(1) << hk_ms << "\n";
    } catch (const std::exception &e) {
      std::cerr << "[CALIBRATION FAILED] exception: " << e.what() << "\n";
      return 1;
    }
  } else {
    std::cerr << "[WARNING] Calibration explicitly skipped (--calibrate=0); "
                 "results are UNCALIBRATED and must NOT be used for formal reporting.\n";
  }

  WorkloadConfig wcfg;
  wcfg.total_commands = cfg.total_commands;
  wcfg.universe_size = cfg.universe_size;
  wcfg.zipf_alpha = cfg.zipf_alpha;
  wcfg.item_len = cfg.item_len;
  wcfg.workload_seed = cfg.seed;
  if (cfg.workload == "read-heavy") {
    wcfg.add_ratio = 0.10;
    wcfg.query_ratio = 0.40;
    wcfg.count_ratio = 0.40;
    wcfg.list_ratio = 0.10;
  }

  RunOptions run_opts;
  run_opts.warmup_commands = cfg.warmup_commands;
  run_opts.collect_latency = cfg.collect_latency;
  run_opts.kvrocks_conf_path = cfg.kvrocks_conf;
  run_opts.base_db_dir = cfg.base_db_dir;
  run_opts.keep_db_dir = cfg.keep_db_dir;
  run_opts.num_instances = cfg.num_instances;
  run_opts.num_threads = cfg.num_threads;
  run_opts.full_compact_for_space = cfg.full_compact;

  CCParams cc_params = MakeCCParams(cfg);
  HKParams hk_params = MakeHKParams(cfg);
  const uint64_t cc_counter_bytes = CCCounterBytes(cc_params);
  const uint64_t cc_heap_bytes = CCHeapBytes(cc_params, cfg.item_len);
  const uint64_t hk_counter_bytes = HKCounterBytes(hk_params);
  const uint64_t hk_heap_bytes = HKHeapBytes(hk_params, cfg.item_len);

  bool has_cc_selected = false;
  bool has_hk_selected = false;
  for (const auto &id : selected) {
    if (!id.empty() && id[0] == 'M') has_cc_selected = true;
    if (!id.empty() && id[0] == 'H') has_hk_selected = true;
  }
  if (has_cc_selected && has_hk_selected) {
    const uint64_t cc_total = SaturatingAddU64(cc_counter_bytes, cc_heap_bytes);
    const uint64_t hk_total = SaturatingAddU64(hk_counter_bytes, hk_heap_bytes);
    const uint64_t max_total = std::max(cc_total, hk_total);
    const uint64_t diff_total = (cc_total >= hk_total) ? (cc_total - hk_total) : (hk_total - cc_total);
    if (max_total > 0 && static_cast<double>(diff_total) / static_cast<double>(max_total) > 0.01) {
      const double diff_pct = 100.0 * static_cast<double>(diff_total) / static_cast<double>(max_total);
      std::cerr << "[WARNING] CC and HK total memory usage differ by " << std::fixed << std::setprecision(2)
                << diff_pct << "% (>1%): CC=" << cc_total << " B (counter=" << cc_counter_bytes
                << " B, heap=" << cc_heap_bytes << " B), HK=" << hk_total
                << " B (counter=" << hk_counter_bytes << " B, heap=" << hk_heap_bytes << " B).\n";
    }
  }

  ZipfCommandStream stream(wcfg);
  std::vector<BenchRow> rows;

  auto run_cc = [&]<CellLayout BL, SlotLayout HL, bool UseIndex>(const std::string &id, BL bl, HL hl) {
    if (selected.find(id) == selected.end()) return;
    Geometry geo = cc_params.ToGeometry();
    if constexpr (std::same_as<BL, BucketPageLayout>) {
      if (cfg.page_size_override > 0) {
        bl.page_size = cfg.page_size_override;
      }
      geo.page_size = bl.page_size;
    }
    const uint64_t row_heap_bytes = [&]() {
      if constexpr (std::same_as<HL, HeapFixedLayout>) {
        return CCHeapFixedBytes(cc_params, cfg.item_len);
      } else {
        return cc_heap_bytes;
      }
    }();
    const uint64_t max_record = MaxSingleRecordBytes(
        geo, CCHeapSlots(cc_params), static_cast<uint64_t>(cfg.item_len) + 12ULL, cfg.item_len, bl, hl);
    if (max_record > kMaxSingleRecordBytes) {
      std::cout << "Skipping " << id << " (CC): max single record " << max_record
                << " B exceeds 1 MiB (" << kMaxSingleRecordBytes << " B) -> " << id << "_INVALID_1MiB\n";
      ExperimentResult skipped;
      skipped.case_id = id + "_INVALID_1MiB";
      rows.push_back(BenchRow{"CC", cc_counter_bytes, row_heap_bytes, std::move(skipped), true, max_record});
      return;
    }
    stream.Reset();
    std::cout << "Running " << id << " (CC, enc=" << CCEncodingName(cc_params.bucket_encoding)
              << ", maxloop=" << cc_params.maxloop << ", w=" << cc_params.w
              << ", k=" << cc_params.k << ", keys=" << cfg.num_instances
              << ", threads=" << cfg.num_threads << ")...\n";
    auto res = RunStream<CuckooCounter, BL, HL, UseIndex>(id, stream, geo, cc_params, bl, hl, cfg.seed, run_opts);
    if (res.storage_metrics.throughput_ops_sec > 0.0) {
      std::cout << "  -> Throughput (" << cfg.num_threads << " threads): " << std::fixed << std::setprecision(1)
                << res.storage_metrics.throughput_ops_sec << " ops/sec\n";
    }
    rows.push_back(BenchRow{"CC", cc_counter_bytes, row_heap_bytes, std::move(res)});
  };

  auto run_hk = [&]<CellLayout BL, SlotLayout HL, bool UseIndex>(const std::string &id, BL bl, HL hl) {
    if (selected.find(id) == selected.end()) return;
    Geometry geo = hk_params.ToGeometry();
    if constexpr (std::same_as<BL, BucketPageLayout>) {
      if (cfg.page_size_override > 0) {
        bl.page_size = cfg.page_size_override;
      }
      geo.page_size = bl.page_size;
    }
    const uint64_t row_heap_bytes = [&]() {
      if constexpr (std::same_as<HL, HeapFixedLayout>) {
        return HKHeapFixedBytes(hk_params, cfg.item_len);
      } else {
        return hk_heap_bytes;
      }
    }();
    const uint64_t max_record = MaxSingleRecordBytes(
        geo, static_cast<uint64_t>(hk_params.k), static_cast<uint64_t>(cfg.item_len) + 8ULL, cfg.item_len, bl, hl);
    if (max_record > kMaxSingleRecordBytes) {
      std::cout << "Skipping " << id << " (HK): max single record " << max_record
                << " B exceeds 1 MiB (" << kMaxSingleRecordBytes << " B) -> " << id << "_INVALID_1MiB\n";
      ExperimentResult skipped;
      skipped.case_id = id + "_INVALID_1MiB";
      rows.push_back(BenchRow{"HK", hk_counter_bytes, row_heap_bytes, std::move(skipped), true, max_record});
      return;
    }
    stream.Reset();
    std::cout << "Running " << id << " (HK, width=" << hk_params.width << ", depth=" << hk_params.depth
              << ", k=" << hk_params.k << ", keys=" << cfg.num_instances
              << ", threads=" << cfg.num_threads << ")...\n";
    auto res = RunStream<HeavyKeeper, BL, HL, UseIndex>(id, stream, geo, hk_params, bl, hl, cfg.seed, run_opts);
    if (res.storage_metrics.throughput_ops_sec > 0.0) {
      std::cout << "  -> Throughput (" << cfg.num_threads << " threads): " << std::fixed << std::setprecision(1)
                << res.storage_metrics.throughput_ops_sec << " ops/sec\n";
    }
    rows.push_back(BenchRow{"HK", hk_counter_bytes, row_heap_bytes, std::move(res)});
  };

  // CC matrix: M1-M13 (M10-M11: Heap-Fixed 512/2048B; M12-M13: 1024B Page + Heap-Blob/Heap-Fixed)
  run_cc.template operator()<BucketPageLayout, HeapBlobLayout, false>("M1", BucketPageLayout{512}, HeapBlobLayout{});
  run_cc.template operator()<BucketPageLayout, HeapSlotLayout, false>("M2", BucketPageLayout{512}, HeapSlotLayout{});
  run_cc.template operator()<BucketPageLayout, HeapSlotLayout, true>("M3", BucketPageLayout{512}, HeapSlotLayout{});
  run_cc.template operator()<BucketPageLayout, HeapBlobLayout, false>("M4", BucketPageLayout{2048}, HeapBlobLayout{});
  run_cc.template operator()<BucketPageLayout, HeapSlotLayout, false>("M5", BucketPageLayout{2048}, HeapSlotLayout{});
  run_cc.template operator()<BucketPageLayout, HeapSlotLayout, true>("M6", BucketPageLayout{2048}, HeapSlotLayout{});
  run_cc.template operator()<BucketBlobLayout, HeapBlobLayout, false>("M7", BucketBlobLayout{}, HeapBlobLayout{});
  run_cc.template operator()<BucketBlobLayout, HeapSlotLayout, false>("M8", BucketBlobLayout{}, HeapSlotLayout{});
  run_cc.template operator()<BucketBlobLayout, HeapSlotLayout, true>("M9", BucketBlobLayout{}, HeapSlotLayout{});
  run_cc.template operator()<BucketPageLayout, HeapFixedLayout, false>("M10", BucketPageLayout{512}, HeapFixedLayout{8});
  run_cc.template operator()<BucketPageLayout, HeapFixedLayout, false>("M11", BucketPageLayout{2048}, HeapFixedLayout{8});
  run_cc.template operator()<BucketPageLayout, HeapBlobLayout, false>("M12", BucketPageLayout{1024}, HeapBlobLayout{});
  run_cc.template operator()<BucketPageLayout, HeapFixedLayout, false>("M13", BucketPageLayout{1024}, HeapFixedLayout{8});

  // HK matrix: H1-H13 (H10-H11: Heap-Fixed 512/2048B; H12-H13: 1024B Page + Heap-Blob/Heap-Fixed)
  run_hk.template operator()<BucketPageLayout, HeapBlobLayout, false>("H1", BucketPageLayout{512}, HeapBlobLayout{});
  run_hk.template operator()<BucketPageLayout, HeapSlotLayout, false>("H2", BucketPageLayout{512}, HeapSlotLayout{});
  run_hk.template operator()<BucketPageLayout, HeapSlotLayout, true>("H3", BucketPageLayout{512}, HeapSlotLayout{});
  run_hk.template operator()<BucketPageLayout, HeapBlobLayout, false>("H4", BucketPageLayout{2048}, HeapBlobLayout{});
  run_hk.template operator()<BucketPageLayout, HeapSlotLayout, false>("H5", BucketPageLayout{2048}, HeapSlotLayout{});
  run_hk.template operator()<BucketPageLayout, HeapSlotLayout, true>("H6", BucketPageLayout{2048}, HeapSlotLayout{});
  run_hk.template operator()<BucketBlobLayout, HeapBlobLayout, false>("H7", BucketBlobLayout{}, HeapBlobLayout{});
  run_hk.template operator()<BucketBlobLayout, HeapSlotLayout, false>("H8", BucketBlobLayout{}, HeapSlotLayout{});
  run_hk.template operator()<BucketBlobLayout, HeapSlotLayout, true>("H9", BucketBlobLayout{}, HeapSlotLayout{});
  run_hk.template operator()<BucketPageLayout, HeapFixedLayout, false>("H10", BucketPageLayout{512}, HeapFixedLayout{4});
  run_hk.template operator()<BucketPageLayout, HeapFixedLayout, false>("H11", BucketPageLayout{2048}, HeapFixedLayout{4});
  run_hk.template operator()<BucketPageLayout, HeapBlobLayout, false>("H12", BucketPageLayout{1024}, HeapBlobLayout{});
  run_hk.template operator()<BucketPageLayout, HeapFixedLayout, false>("H13", BucketPageLayout{1024}, HeapFixedLayout{4});

  PrintTable(cfg, rows);
  if (!cfg.run_calibration) {
    std::cout << "[WARNING] CALIBRATION SKIPPED\n";
  }
  if (!cfg.out_csv.empty() && WriteCsv(cfg.out_csv, cfg, rows)) {
    std::cout << "\nSaved CSV to: " << cfg.out_csv << "\n";
  }
  return 0;
}
