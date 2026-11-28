/**
 * @file heavy_keeper.h
 * @brief HeavyKeeper（HK）算法层实现。
 *
 * 语义基准：以 RedisBloom 现行 `src/topk.c` 的 `TopK_Add`（第 295–405 行）为基准，
 * 采用按行独立哈希与 k 槽最小堆，已实现论文优化 I（满堆仅在 `max_count - heap_min == 1 || heap_min == 0` 时替换堆顶）
 * 与论文优化 II（指纹命中时仅在 `in_heap || count <= heap_min` 时加计数）。
 * 计数桶中 fp 与 count 各占 32 bit；depth、decay、width 由 `HKParams` 传入
 * （bench 默认在 `bench_main.cc` 的 `MakeHKParams` 中设定：depth = 7，decay = 0.9，
 * width = max(1, memory_budget / (depth × 8))）。
 *
 * 读路径顺序（为支持优化 II，在 bucket 循环前取得 `in_heap` 与 `heap_min`）：
 * - 索引路径（`Store::kUseIndex == true`）：先调用 `ReadIndex` 判 `in_heap`；
 *   已在堆中时不读末槽与堆顶；不在堆中时读槽 `k - 1` 判满堆，满堆时读槽 `0` 取 `heap_min`。
 * - 非索引路径（`Store::kUseIndex == false`）：先 `ScanHeap` 一次扫描取得 `in_heap`、
 *   堆大小与槽 `0`（`Heap-Blob` 布局下全堆仅 1 次 Get）。
 * - 随后 `Prefetch` 并遍历 `depth` 行计数桶，最后按优化 I / 堆内更新规则写回最小堆。
 * - 逐槽堆布局（`HeapSlotLayout`）因前置查堆，满堆低计数路径不再提前返回，Get 次数与旧版 CSV 不可直接比较。
 *
 * 与 RedisBloom 的差异：
 * - 堆内元素更新与 RedisBloom 一致：仅在 `max_count > entry.count` 时写回 `max_count` 并调用 `SiftDown`，
 *   不调用 `SiftUp`（`SiftUp` 仅用于未满堆插入新元素）。
 * - 衰减概率按 `pow(decay, count)` 计算，与 PR #3242 `src/types/topk.cc` 第 207–209 行数学等价
 *   （仅差浮点误差）；该等价依赖 `count / 255` 为整数除法且 255 = `TOPK_DECAY_LOOKUP_TABLE - 1`
 *   （写成浮点除法或改成 256 即不成立）。RedisBloom `src/topk.c` 在 `count >= 256` 时使用 256，
 *   并把 `table[count % 256]` 作为指数相乘：`pow(table[255], (count / 256) * table[count % 256])`，
 *   不与 `decay^count` 等价（`decay = 0.9` 时，`count` 为 256 的倍数时接近 0，如 256、512；
 *   `count = 300` 时约 0.77；`count % 256` 约 100 以上时接近 1.0）；本实现不复现该行为。
 * - `IncrBy(item, n)` 在指纹命中且满足优化 II 条件时按 `SaturatingAdd(count, n)` 累加，
 *   而 RedisBloom `topk.c` 第 319 行固定写 `*countPtr += 1`（`n == 1` 的 `Add` 路径两者一致）。
 * - 堆未满时，本实现将新元素追加到 `heap_size` 槽；RedisBloom 在 `heapMin == 0` 时总是替换 `heap[0]`。
 *   两者仅在堆未满且堆内已存在计数为 0 的真实元素、且新元素全行冲突未衰减（`max_count == 0`）时不同。
 *
 * 与 PR #3242 的差异（CA-2 校准对照说明，参照 `kvrocks-topk-pr3242/src/types/topk.cc`）：
 * - 优化 II 判定（第 195 行）：本实现按 RedisBloom 用 `in_heap || count <= heap_min`（不满足时不加、不衰减、不写回）；
 *   PR #3242 用 `bucket.fp == fp && location != -1`，元素不在堆中且指纹命中时会落入 else 分支，衰减本元素自己的桶。
 * - 优化 I 判定（第 232 行）：本实现按 RedisBloom 仅在 `max_count - heap_min == 1 || heap_min == 0` 时替换堆顶；
 *   PR #3242 用 `heap[0].count == max_count || heap[0].count + 1 == max_count`，相等时也替换堆顶。
 * - 堆内更新：本实现按 RedisBloom 设为 `max_count`；PR #3242 写 `heap[location].count += increment`。
 *
 * 未实现的论文设计（优化 I 与优化 II 已实现）：
 * - 论文参数：d = 2，fp 与 count 各 16 bit。
 *
 * 存储解耦：不引入任何 RocksDB DB 句柄或 engine::Storage，仅通过模板参数 Store
 * 调用 Prefetch / ReadCell / WriteCell / ReadSlot / WriteSlot（及 Index 接口）。
 */
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/heap_fixed.h"
#include "common/rocksdb_stub.h"
#include "hk/hk_metadata.h"

namespace topk_sim {

class Rng;

/// @brief HeavyKeeper 指纹哈希固定 seed（与 RedisBloom 及 PR #3242 一致）。
inline constexpr uint32_t kHKFingerprintSeed = 1919U;

/// @brief HeavyKeeper 8 B 定长计数桶（大端：4 B fp + 4 B count，count == 0 表示空桶）。
struct HKBucket {
  uint32_t fp = 0;
  uint32_t count = 0;

  bool operator==(const HKBucket &) const = default;
};

/// @brief 将 HKBucket 编码为 8 字节大端数组。
inline void EncodeHKBucket(const HKBucket &bucket, uint8_t out[8]) {
  out[0] = static_cast<uint8_t>((bucket.fp >> 24) & 0xFFU);
  out[1] = static_cast<uint8_t>((bucket.fp >> 16) & 0xFFU);
  out[2] = static_cast<uint8_t>((bucket.fp >> 8) & 0xFFU);
  out[3] = static_cast<uint8_t>(bucket.fp & 0xFFU);
  out[4] = static_cast<uint8_t>((bucket.count >> 24) & 0xFFU);
  out[5] = static_cast<uint8_t>((bucket.count >> 16) & 0xFFU);
  out[6] = static_cast<uint8_t>((bucket.count >> 8) & 0xFFU);
  out[7] = static_cast<uint8_t>(bucket.count & 0xFFU);
}

/// @brief 从 8 字节大端数组解码 HKBucket。
inline HKBucket DecodeHKBucket(const uint8_t in[8]) {
  HKBucket b;
  b.fp = (static_cast<uint32_t>(in[0]) << 24) |
         (static_cast<uint32_t>(in[1]) << 16) |
         (static_cast<uint32_t>(in[2]) << 8) |
         static_cast<uint32_t>(in[3]);
  b.count = (static_cast<uint32_t>(in[4]) << 24) |
            (static_cast<uint32_t>(in[5]) << 16) |
            (static_cast<uint32_t>(in[6]) << 8) |
            static_cast<uint32_t>(in[7]);
  return b;
}

/// @brief HeavyKeeper 最小堆单槽记录（item 原文 + 估算计数，不存 f_start）。
struct HKHeapEntry {
  std::string item;
  uint32_t count = 0;

  bool operator==(const HKHeapEntry &) const = default;
};

/// @brief 将最小堆单槽编码为变长字节：[uint32_t item_len][item][uint32_t count]（大端）。
inline void EncodeHKHeapSlot(const HKHeapEntry &entry, std::string *dst) {
  if (dst == nullptr) return;
  dst->clear();
  dst->reserve(sizeof(uint32_t) + entry.item.size() + sizeof(uint32_t));
  hk_meta_detail::AppendBE32(dst, static_cast<uint32_t>(entry.item.size()));
  dst->append(entry.item);
  hk_meta_detail::AppendBE32(dst, entry.count);
}

/// @brief 从变长字节解码最小堆单槽；格式损坏返回 Status::Corruption。
inline rocksdb::Status DecodeHKHeapSlot(std::string_view raw, HKHeapEntry *out) {
  if (raw.size() < 2 * sizeof(uint32_t)) {
    return rocksdb::Status::Corruption("truncated HK heap slot");
  }
  uint32_t item_len = hk_meta_detail::DecodeBE32(raw.data());
  if (raw.size() != 2 * sizeof(uint32_t) + static_cast<size_t>(item_len)) {
    return rocksdb::Status::Corruption("HK heap slot length mismatch");
  }
  if (out != nullptr) {
    out->item.assign(raw.data() + sizeof(uint32_t), item_len);
    out->count = hk_meta_detail::DecodeBE32(raw.data() + sizeof(uint32_t) + item_len);
  }
  return rocksdb::Status::OK();
}

/// @brief 编码 HK 的 Heap-Fixed 定长 tail（count: 4 B 大端）。
inline std::string EncodeHKTail(uint32_t count) {
  std::string tail;
  tail.reserve(sizeof(uint32_t));
  hk_meta_detail::AppendBE32(&tail, count);
  return tail;
}

/// @brief 解码 HK 的 Heap-Fixed 定长 tail（4 B 大端）。
inline rocksdb::Status DecodeHKTail(std::string_view tail, uint32_t *count) {
  if (tail.size() != sizeof(uint32_t)) {
    return rocksdb::Status::Corruption("invalid HK heap-fixed tail size");
  }
  if (count != nullptr) {
    *count = hk_meta_detail::DecodeBE32(tail.data());
  }
  return rocksdb::Status::OK();
}

/**
 * @brief 固定小端读取的 MurmurHash2（与 x86_64 RedisBloom / PR #3242 输出逐位一致，无未对齐 UB）。
 */
inline uint32_t HKMurmurHash2(const void *key, size_t len, uint32_t seed) {
  constexpr uint32_t m = 0x5bd1e995U;
  constexpr int r = 24;

  uint32_t h = seed ^ static_cast<uint32_t>(len);
  const auto *data = reinterpret_cast<const uint8_t *>(key);

  while (len >= 4) {
    uint32_t k = static_cast<uint32_t>(data[0]) |
                 (static_cast<uint32_t>(data[1]) << 8) |
                 (static_cast<uint32_t>(data[2]) << 16) |
                 (static_cast<uint32_t>(data[3]) << 24);

    k *= m;
    k ^= k >> r;
    k *= m;

    h *= m;
    h ^= k;

    data += 4;
    len -= 4;
  }

  switch (len) {
    case 3:
      h ^= static_cast<uint32_t>(data[2]) << 16;
      [[fallthrough]];
    case 2:
      h ^= static_cast<uint32_t>(data[1]) << 8;
      [[fallthrough]];
    case 1:
      h ^= static_cast<uint32_t>(data[0]);
      h *= m;
      break;
    default:
      break;
  }

  h ^= h >> 13;
  h *= m;
  h ^= h >> 15;
  return h;
}

/// @brief 计算元素的 32 位指纹（seed = 1919）。
inline uint32_t HKFingerprint(rocksdb::Slice item) {
  return HKMurmurHash2(item.data(), item.size(), kHKFingerprintSeed);
}

/// @brief 计算元素在第 row 行的逻辑 bucket 编号（row * width + col）。
inline uint64_t HKCellIndex(rocksdb::Slice item, uint32_t row, uint32_t width) {
  uint32_t col = HKMurmurHash2(item.data(), item.size(), row) % width;
  return static_cast<uint64_t>(row) * width + col;
}

/**
 * @brief HeavyKeeper Top-K 算法实现（按行独立 hash + k 槽最小堆，按 RedisBloom 现行 TopK_Add 语义实现）。
 *
 * @tparam Store 包装层类型（如 TopKStore<KvrocksKV, BL, HL, UseIndex>）。
 *
 * @warning 标脏红线：发生指纹冲突且按 decay^count 概率判定未触发衰减时，bucket 内容未变，
 *          不得调用 WriteCell 或将对应页标脏（参照 kvrocks HllSegmentCache）。
 * @warning 索引红线：当 Store::kUseIndex == true 时，最小堆 SiftUp / SiftDown 每交换 1 对父子槽，
 *          必须同步调用 WriteIndex 更新这 2 个被交换 item 的新 slot_index（最多 O(log k) 条写入）。
 */
template <class Store>
class HeavyKeeper {
  static constexpr bool kStoreHeapFixed = requires { requires Store::kHeapFixed; };

 public:
  /**
   * @brief 构造单条命令级 HK 算法实例。
   * @param store 本条命令对应的包装层指针。
   * @param params HK 算法配置参数。
   * @param rng 外部注入的固定种子随机数源（R8），替代 PR #3242 的 std::random_device。
   */
  HeavyKeeper(Store *store, const HKParams &params, Rng *rng)
      : store_(store), params_(params), rng_(rng) {}

  /**
   * @brief 插入 1 个元素并更新 depth 行计数矩阵与 k 槽最小堆。
   * @param item 待统计的元素原文。
   * @param[out] expelled 若发生挤出，写入被挤出最小堆的元素原文；否则置空。
   * @return 执行状态；全部 depth 个 bucket 由 1 次 Prefetch 全量预取，最坏标脏 depth 页。
   */
  rocksdb::Status Add(rocksdb::Slice item, std::optional<std::string> *expelled) {
    return IncrBy(item, 1, expelled);
  }

  /**
   * @brief 将指定元素的计数增加 n 并更新最小堆。
   * @param item 待统计的元素原文。
   * @param n 增量值。
   * @param[out] expelled 若发生挤出，写入被挤出最小堆的元素原文；否则置空。
   * @return 执行状态。
   */
  rocksdb::Status IncrBy(rocksdb::Slice item,
                         uint32_t n,
                         std::optional<std::string> *expelled) {
    if (expelled != nullptr) expelled->reset();
    if (store_ == nullptr || rng_ == nullptr) {
      return rocksdb::Status::InvalidArgument("null store or rng");
    }
    if (!params_.IsValid()) {
      return rocksdb::Status::InvalidArgument("invalid HKParams");
    }
    if (n == 0) {
      return rocksdb::Status::OK();
    }

    const std::string_view item_sv(item.data(), item.size());
    std::optional<uint32_t> existing_slot;
    HKHeapEntry existing_entry;
    bool has_existing_entry = false;
    uint32_t heap_size = 0;
    bool heap_full = false;
    HKHeapEntry top;
    uint32_t top_item_index = 0;
    uint32_t heap_min = 0;

    // 1. 前置获取 in_heap（flag）与 heap_min（供优化 II 判定使用）。
    rocksdb::Status s = rocksdb::Status::OK();
    if constexpr (Store::kUseIndex) {
      s = store_->ReadIndex(item_sv, &existing_slot);
      if (!s.ok()) return s;
      if (!existing_slot.has_value()) {
        s = IsHeapFull(&heap_full);
        if (!s.ok()) return s;
        if (heap_full) {
          bool top_present = false;
          s = ReadHeapEntry(0, &top, &top_present);
          if (!s.ok()) return s;
          if (!top_present) {
            return rocksdb::Status::Corruption("full heap has empty root slot");
          }
          heap_min = top.count;
        }
      }
    } else if constexpr (kStoreHeapFixed) {
      const uint64_t target_fp = HeapItemFingerprint(item);
      bool top_present = false;
      for (uint32_t i = 0; i < params_.k; ++i) {
        HeapMetaSlot meta;
        s = store_->ReadMetaSlot(i, &meta);
        if (!s.ok()) return s;
        if (!meta.present) break;
        uint32_t cnt = 0;
        s = DecodeHKTail(meta.tail, &cnt);
        if (!s.ok()) return s;
        if (i == 0) {
          top.count = cnt;
          top_item_index = meta.item_index;
          top_present = true;
        }
        heap_size = i + 1;
        if (meta.fp == target_fp) {
          existing_slot = i;
          existing_entry.count = cnt;
          has_existing_entry = true;
          break;
        }
      }
      if (!existing_slot.has_value()) {
        heap_full = (heap_size == params_.k);
        if (heap_full) {
          if (!top_present) {
            return rocksdb::Status::Corruption("full heap has empty root slot");
          }
          heap_min = top.count;
        }
      }
    } else {
      bool top_present = false;
      s = ScanHeap(item_sv, &existing_slot, &heap_size, &existing_entry, &top, &top_present);
      if (!s.ok()) return s;
      has_existing_entry = existing_slot.has_value();
      if (!existing_slot.has_value()) {
        heap_full = (heap_size == params_.k);
        if (heap_full) {
          if (!top_present) {
            return rocksdb::Status::Corruption("full heap has empty root slot");
          }
          heap_min = top.count;
        }
      }
    }
    const bool in_heap = existing_slot.has_value();

    // 2. 预取并更新 depth 行计数矩阵（含论文优化 II）。
    const uint32_t fp = HKFingerprint(item);
    std::vector<uint64_t> cells(params_.depth);
    for (uint32_t row = 0; row < params_.depth; ++row) {
      cells[row] = HKCellIndex(item, row, params_.width);
    }

    s = store_->Prefetch(cells);
    if (!s.ok()) return s;

    uint32_t max_count = 0;
    uint8_t raw_bucket[8];

    for (uint32_t row = 0; row < params_.depth; ++row) {
      s = store_->ReadCell(cells[row], raw_bucket);
      if (!s.ok()) return s;

      HKBucket b = DecodeHKBucket(raw_bucket);
      if (b.count == 0) {
        b.fp = fp;
        b.count = n;
        EncodeHKBucket(b, raw_bucket);
        s = store_->WriteCell(cells[row], raw_bucket);
        if (!s.ok()) return s;
        max_count = std::max(max_count, b.count);
      } else if (b.fp == fp) {
        // 论文优化 II（RedisBloom src/topk.c 第 317–320 行）：
        // 仅当元素已在堆中或桶计数 <= heap_min 时累加计数并写回。
        if (in_heap || b.count <= heap_min) {
          b.count = SaturatingAdd(b.count, n);
          EncodeHKBucket(b, raw_bucket);
          s = store_->WriteCell(cells[row], raw_bucket);
          if (!s.ok()) return s;
        }
        // max_count 必须留在内层 if 外：无论该桶是否加计数都参与 max_count。
        // 原因：优化 I 拿 max_count 与 heap_min + 1 比较，若漏掉已有计数 > heap_min + 1 的未加桶，
        // 另一行加到 heap_min + 1 时会把后者误判为入堆依据。
        max_count = std::max(max_count, b.count);
      } else {
        // 发生冲突，先衰减原位置主人，伺机替换
        bool modified = false;
        for (uint32_t rem = n; rem > 0; --rem) {
          if (NextUnitDouble() < DecayProb(b.count)) {
            --b.count;
            modified = true;
            if (b.count == 0) {
              b.fp = fp;
              b.count = rem;
              max_count = std::max(max_count, b.count);
              break;
            }
          }
        }
        if (modified) {
          EncodeHKBucket(b, raw_bucket);
          s = store_->WriteCell(cells[row], raw_bucket);
          if (!s.ok()) return s;
        }
      }
    }

    // 3. 更新 k 槽最小堆（含论文优化 I 与堆内仅下沉更新）。
    if (in_heap) {
      if constexpr (kStoreHeapFixed) {
        // 与 HK-4 定稿一致：仅 max_count > 堆计数时写新计数并 SiftDown，不上浮。
        if (max_count > existing_entry.count) {
          s = store_->WriteSlotTail(*existing_slot, EncodeHKTail(max_count));
          if (!s.ok()) return s;
          return SiftDown(*existing_slot);
        }
        return rocksdb::Status::OK();
      } else {
        if (!has_existing_entry) {
          bool present = false;
          s = ReadHeapEntry(*existing_slot, &existing_entry, &present);
          if (!s.ok()) return s;
          if (!present || existing_entry.item != item_sv) {
            return rocksdb::Status::Corruption("indexed heap slot mismatch");
          }
        }
        // 与 RedisBloom src/topk.c 第 398–402 行一致：仅 max_count > entry.count 时写回并 SiftDown。
        if (max_count > existing_entry.count) {
          existing_entry.count = max_count;
          s = WriteHeapEntry(*existing_slot, existing_entry);
          if (!s.ok()) return s;
          return SiftDown(*existing_slot);
        }
        return rocksdb::Status::OK();
      }
    }

    if (!heap_full) {
      if constexpr (kStoreHeapFixed) {
        s = store_->WriteSlotFull(heap_size, item, EncodeHKTail(max_count), heap_size);
        if (!s.ok()) return s;
        return SiftUp(heap_size);
      } else {
        if constexpr (Store::kUseIndex) {
          s = FindHeapSizeBinarySearch(0, &heap_size);
          if (!s.ok()) return s;
        }
        HKHeapEntry new_entry{std::string(item_sv), max_count};
        s = WriteHeapEntry(heap_size, new_entry);
        if (!s.ok()) return s;
        if constexpr (Store::kUseIndex) {
          s = store_->WriteIndex(item_sv, heap_size);
          if (!s.ok()) return s;
        }
        return SiftUp(heap_size);
      }
    }

    // 论文优化 I（RedisBloom src/topk.c 第 383 行）：
    // 满堆时仅在 max_count == top.count + 1 或 top.count == 0 时替换堆顶（避免无符号下溢与上溢）。
    if (top.count == 0 || (max_count > top.count && max_count - top.count == 1)) {
      if constexpr (kStoreHeapFixed) {
        if (expelled != nullptr) {
          std::string expelled_item;
          s = store_->ReadSlotItem(0, &expelled_item);
          if (!s.ok()) return s;
          *expelled = std::move(expelled_item);
        }
        s = store_->WriteSlotFull(0, item, EncodeHKTail(max_count), top_item_index);
        if (!s.ok()) return s;
        return SiftDown(0);
      } else {
        if (expelled != nullptr) {
          *expelled = top.item;
        }
        if constexpr (Store::kUseIndex) {
          s = store_->DeleteIndex(top.item);
          if (!s.ok()) return s;
        }
        HKHeapEntry replacement{std::string(item_sv), max_count};
        s = WriteHeapEntry(0, replacement);
        if (!s.ok()) return s;
        if constexpr (Store::kUseIndex) {
          s = store_->WriteIndex(item_sv, 0);
          if (!s.ok()) return s;
        }
        return SiftDown(0);
      }
    }
    return rocksdb::Status::OK();
  }

  /**
   * @brief 判断指定元素是否在最小堆中（无算法 4 过滤）。
   * @param item 待查询的元素原文。
   * @param[out] in_topk 命中置 true，否则置 false。
   * @return 执行状态；Store::kUseIndex 为 true 时走 ReadIndex，否则扫描 k 个槽。
   */
  rocksdb::Status Query(rocksdb::Slice item, bool *in_topk) {
    if (in_topk != nullptr) *in_topk = false;
    if (store_ == nullptr) {
      return rocksdb::Status::InvalidArgument("null store");
    }
    if (!params_.IsValid()) {
      return rocksdb::Status::InvalidArgument("invalid HKParams");
    }

    const std::string_view item_sv(item.data(), item.size());
    if constexpr (Store::kUseIndex) {
      std::optional<uint32_t> slot;
      auto s = store_->ReadIndex(item_sv, &slot);
      if (!s.ok()) return s;
      if (in_topk != nullptr) *in_topk = slot.has_value();
      return rocksdb::Status::OK();
    } else if constexpr (kStoreHeapFixed) {
      const uint64_t target_fp = HeapItemFingerprint(item);
      for (uint32_t i = 0; i < params_.k; ++i) {
        HeapMetaSlot meta;
        auto s = store_->ReadMetaSlot(i, &meta);
        if (!s.ok()) return s;
        if (!meta.present) break;
        if (meta.fp == target_fp) {
          if (in_topk != nullptr) *in_topk = true;
          return rocksdb::Status::OK();
        }
      }
      return rocksdb::Status::OK();
    } else {
      for (uint32_t i = 0; i < params_.k; ++i) {
        HKHeapEntry entry;
        bool present = false;
        auto s = ReadHeapEntry(i, &entry, &present);
        if (!s.ok()) return s;
        if (!present) break;
        if (entry.item == item_sv) {
          if (in_topk != nullptr) *in_topk = true;
          return rocksdb::Status::OK();
        }
      }
      return rocksdb::Status::OK();
    }
  }

  /**
   * @brief 查询指定元素的估算频次。
   *
   * 若元素在最小堆中则返回堆内计数；否则预取并读取 depth 个 bucket，返回匹配 fp 的最大计数。
   *
   * @param item 待查询的元素原文。
   * @param[out] count 输出估算频次。
   * @return 执行状态。
   */
  rocksdb::Status Count(rocksdb::Slice item, uint32_t *count) {
    if (count != nullptr) *count = 0;
    if (store_ == nullptr) {
      return rocksdb::Status::InvalidArgument("null store");
    }
    if (!params_.IsValid()) {
      return rocksdb::Status::InvalidArgument("invalid HKParams");
    }

    const std::string_view item_sv(item.data(), item.size());
    if constexpr (Store::kUseIndex) {
      std::optional<uint32_t> slot;
      auto s = store_->ReadIndex(item_sv, &slot);
      if (!s.ok()) return s;
      if (slot.has_value()) {
        HKHeapEntry entry;
        bool present = false;
        s = ReadHeapEntry(*slot, &entry, &present);
        if (!s.ok()) return s;
        if (!present || entry.item != item_sv) {
          return rocksdb::Status::Corruption("indexed heap slot mismatch");
        }
        if (count != nullptr) *count = entry.count;
        return rocksdb::Status::OK();
      }
    } else if constexpr (kStoreHeapFixed) {
      const uint64_t target_fp = HeapItemFingerprint(item);
      for (uint32_t i = 0; i < params_.k; ++i) {
        HeapMetaSlot meta;
        auto s = store_->ReadMetaSlot(i, &meta);
        if (!s.ok()) return s;
        if (!meta.present) break;
        if (meta.fp == target_fp) {
          uint32_t cnt = 0;
          s = DecodeHKTail(meta.tail, &cnt);
          if (!s.ok()) return s;
          if (count != nullptr) *count = cnt;
          return rocksdb::Status::OK();
        }
      }
    } else {
      for (uint32_t i = 0; i < params_.k; ++i) {
        HKHeapEntry entry;
        bool present = false;
        auto s = ReadHeapEntry(i, &entry, &present);
        if (!s.ok()) return s;
        if (!present) break;
        if (entry.item == item_sv) {
          if (count != nullptr) *count = entry.count;
          return rocksdb::Status::OK();
        }
      }
    }

    const uint32_t fp = HKFingerprint(item);
    std::vector<uint64_t> cells(params_.depth);
    for (uint32_t row = 0; row < params_.depth; ++row) {
      cells[row] = HKCellIndex(item, row, params_.width);
    }

    auto s = store_->Prefetch(cells);
    if (!s.ok()) return s;

    uint32_t max_count = 0;
    uint8_t raw_bucket[8];
    for (uint32_t row = 0; row < params_.depth; ++row) {
      s = store_->ReadCell(cells[row], raw_bucket);
      if (!s.ok()) return s;
      HKBucket b = DecodeHKBucket(raw_bucket);
      if (b.count > 0 && b.fp == fp) {
        max_count = std::max(max_count, b.count);
      }
    }
    if (count != nullptr) *count = max_count;
    return rocksdb::Status::OK();
  }

  /**
   * @brief 输出当前最小堆中的前 k 名榜单，按 count 降序排列（无算法 4 过滤）。
   * @param[out] out 输出 (item, count) 列表。
   * @return 执行状态。
   */
  rocksdb::Status List(std::vector<std::pair<std::string, uint32_t>> *out) {
    if (out != nullptr) out->clear();
    if (store_ == nullptr) {
      return rocksdb::Status::InvalidArgument("null store");
    }
    if (!params_.IsValid()) {
      return rocksdb::Status::InvalidArgument("invalid HKParams");
    }

    std::vector<std::pair<std::string, uint32_t>> items;
    items.reserve(params_.k);
    if constexpr (kStoreHeapFixed) {
      std::vector<std::string> raw_items;
      auto s = store_->ReadAllSlotItems(&raw_items);
      if (!s.ok()) return s;
      const uint32_t limit = std::min<uint32_t>(params_.k, store_->NumMetaSlots());
      for (uint32_t i = 0; i < limit; ++i) {
        HeapMetaSlot meta;
        s = store_->ReadMetaSlot(i, &meta);
        if (!s.ok()) return s;
        if (!meta.present) break;
        uint32_t cnt = 0;
        s = DecodeHKTail(meta.tail, &cnt);
        if (!s.ok()) return s;
        items.emplace_back(std::move(raw_items[i]), cnt);
      }
    } else {
      for (uint32_t i = 0; i < params_.k; ++i) {
        HKHeapEntry entry;
        bool present = false;
        auto s = ReadHeapEntry(i, &entry, &present);
        if (!s.ok()) return s;
        if (!present) break;
        items.emplace_back(std::move(entry.item), entry.count);
      }
    }

    std::sort(items.begin(), items.end(), [](const auto &a, const auto &b) {
      if (a.second != b.second) return a.second > b.second;
      return a.first < b.first;
    });

    if (out != nullptr) {
      *out = std::move(items);
    }
    return rocksdb::Status::OK();
  }

 private:
  static constexpr size_t kDecayTableSize = 256;

  template <class RngT = Rng>
  double NextUnitDouble() {
    return static_cast<RngT *>(rng_)->NextUnitDouble();
  }

  static uint32_t SaturatingAdd(uint32_t a, uint32_t b) {
    uint64_t sum = static_cast<uint64_t>(a) + static_cast<uint64_t>(b);
    return sum > std::numeric_limits<uint32_t>::max()
               ? std::numeric_limits<uint32_t>::max()
               : static_cast<uint32_t>(sum);
  }

  double DecayProb(uint32_t count) const {
    if (count >= kDecayTableSize) {
      return std::pow(params_.decay, static_cast<double>(count));
    }
    thread_local double cached_decay = -1.0;
    thread_local std::array<double, kDecayTableSize> table{};
    if (cached_decay != params_.decay) {
      for (size_t i = 0; i < kDecayTableSize; ++i) {
        table[i] = std::pow(params_.decay, static_cast<double>(i));
      }
      cached_decay = params_.decay;
    }
    return table[count];
  }

  rocksdb::Status ReadHeapEntry(uint32_t slot, HKHeapEntry *out, bool *present) {
    std::string raw;
    auto s = store_->ReadSlot(slot, &raw);
    if (!s.ok()) return s;
    if (raw.empty()) {
      if (present != nullptr) *present = false;
      return rocksdb::Status::OK();
    }
    s = DecodeHKHeapSlot(raw, out);
    if (!s.ok()) return s;
    if (present != nullptr) *present = true;
    return rocksdb::Status::OK();
  }

  rocksdb::Status WriteHeapEntry(uint32_t slot, const HKHeapEntry &entry) {
    std::string encoded;
    EncodeHKHeapSlot(entry, &encoded);
    return store_->WriteSlot(slot, encoded);
  }

  rocksdb::Status SwapSlots(uint32_t a,
                            const HKHeapEntry &ea,
                            uint32_t b,
                            const HKHeapEntry &eb) {
    auto s = WriteHeapEntry(a, eb);
    if (!s.ok()) return s;
    s = WriteHeapEntry(b, ea);
    if (!s.ok()) return s;
    if constexpr (Store::kUseIndex) {
      s = store_->WriteIndex(eb.item, a);
      if (!s.ok()) return s;
      s = store_->WriteIndex(ea.item, b);
      if (!s.ok()) return s;
    }
    return rocksdb::Status::OK();
  }

  rocksdb::Status SiftUp(uint32_t idx) {
    if constexpr (kStoreHeapFixed) {
      while (idx > 0) {
        uint32_t parent = (idx - 1) / 2;
        HeapMetaSlot cur;
        HeapMetaSlot par;
        auto s = store_->ReadMetaSlot(idx, &cur);
        if (!s.ok()) return s;
        s = store_->ReadMetaSlot(parent, &par);
        if (!s.ok()) return s;
        if (!cur.present || !par.present) {
          return rocksdb::Status::Corruption("empty slot encountered during SiftUp");
        }
        uint32_t cur_cnt = 0;
        uint32_t par_cnt = 0;
        s = DecodeHKTail(cur.tail, &cur_cnt);
        if (!s.ok()) return s;
        s = DecodeHKTail(par.tail, &par_cnt);
        if (!s.ok()) return s;
        if (cur_cnt < par_cnt) {
          s = store_->SwapMetaSlots(idx, parent);
          if (!s.ok()) return s;
          idx = parent;
        } else {
          break;
        }
      }
      return rocksdb::Status::OK();
    } else {
      while (idx > 0) {
        uint32_t parent = (idx - 1) / 2;
        HKHeapEntry cur;
        HKHeapEntry par;
        bool cur_present = false;
        bool par_present = false;
        auto s = ReadHeapEntry(idx, &cur, &cur_present);
        if (!s.ok()) return s;
        s = ReadHeapEntry(parent, &par, &par_present);
        if (!s.ok()) return s;
        if (!cur_present || !par_present) {
          return rocksdb::Status::Corruption("empty slot encountered during SiftUp");
        }
        if (cur.count < par.count) {
          s = SwapSlots(idx, cur, parent, par);
          if (!s.ok()) return s;
          idx = parent;
        } else {
          break;
        }
      }
      return rocksdb::Status::OK();
    }
  }

  rocksdb::Status SiftDown(uint32_t idx) {
    if constexpr (kStoreHeapFixed) {
      while (true) {
        uint32_t left = 2 * idx + 1;
        if (left >= params_.k) break;

        HeapMetaSlot left_meta;
        auto s = store_->ReadMetaSlot(left, &left_meta);
        if (!s.ok()) return s;
        if (!left_meta.present) break;

        uint32_t smallest = left;
        uint32_t smallest_cnt = 0;
        s = DecodeHKTail(left_meta.tail, &smallest_cnt);
        if (!s.ok()) return s;

        uint32_t right = left + 1;
        if (right < params_.k) {
          HeapMetaSlot right_meta;
          s = store_->ReadMetaSlot(right, &right_meta);
          if (!s.ok()) return s;
          if (right_meta.present) {
            uint32_t right_cnt = 0;
            s = DecodeHKTail(right_meta.tail, &right_cnt);
            if (!s.ok()) return s;
            if (right_cnt < smallest_cnt) {
              smallest = right;
              smallest_cnt = right_cnt;
            }
          }
        }

        HeapMetaSlot cur;
        s = store_->ReadMetaSlot(idx, &cur);
        if (!s.ok()) return s;
        if (!cur.present) {
          return rocksdb::Status::Corruption("empty parent during SiftDown");
        }
        uint32_t cur_cnt = 0;
        s = DecodeHKTail(cur.tail, &cur_cnt);
        if (!s.ok()) return s;

        if (smallest_cnt < cur_cnt) {
          s = store_->SwapMetaSlots(idx, smallest);
          if (!s.ok()) return s;
          idx = smallest;
        } else {
          break;
        }
      }
      return rocksdb::Status::OK();
    } else {
      while (true) {
        uint32_t left = 2 * idx + 1;
        if (left >= params_.k) break;

        HKHeapEntry smallest_entry;
        bool left_present = false;
        auto s = ReadHeapEntry(left, &smallest_entry, &left_present);
        if (!s.ok()) return s;
        if (!left_present) break;

        uint32_t smallest = left;
        uint32_t right = left + 1;
        if (right < params_.k) {
          HKHeapEntry right_entry;
          bool right_present = false;
          s = ReadHeapEntry(right, &right_entry, &right_present);
          if (!s.ok()) return s;
          if (right_present && right_entry.count < smallest_entry.count) {
            smallest = right;
            smallest_entry = std::move(right_entry);
          }
        }

        HKHeapEntry cur;
        bool cur_present = false;
        s = ReadHeapEntry(idx, &cur, &cur_present);
        if (!s.ok()) return s;
        if (!cur_present) {
          return rocksdb::Status::Corruption("empty parent during SiftDown");
        }

        if (smallest_entry.count < cur.count) {
          s = SwapSlots(idx, cur, smallest, smallest_entry);
          if (!s.ok()) return s;
          idx = smallest;
        } else {
          break;
        }
      }
      return rocksdb::Status::OK();
    }
  }

  rocksdb::Status ScanHeap(std::string_view item_sv,
                           std::optional<uint32_t> *found_slot,
                           uint32_t *heap_size,
                           HKHeapEntry *found_entry = nullptr,
                           HKHeapEntry *top_entry = nullptr,
                           bool *top_present = nullptr) {
    found_slot->reset();
    *heap_size = 0;
    if (top_present != nullptr) *top_present = false;
    for (uint32_t i = 0; i < params_.k; ++i) {
      HKHeapEntry entry;
      bool present = false;
      auto s = ReadHeapEntry(i, &entry, &present);
      if (!s.ok()) return s;
      if (!present) break;
      if (i == 0) {
        if (top_entry != nullptr) *top_entry = entry;
        if (top_present != nullptr) *top_present = true;
      }
      *heap_size = i + 1;
      if (entry.item == item_sv) {
        *found_slot = i;
        if (found_entry != nullptr) *found_entry = std::move(entry);
        break;
      }
    }
    return rocksdb::Status::OK();
  }

  rocksdb::Status IsHeapFull(bool *full) {
    std::string raw;
    auto s = store_->ReadSlot(params_.k - 1, &raw);
    if (!s.ok()) return s;
    *full = !raw.empty();
    return rocksdb::Status::OK();
  }

  rocksdb::Status FindHeapSizeBinarySearch(uint32_t lo, uint32_t *heap_size) {
    // 稳态快速路径：先探测末槽 k - 1，满堆只需 1 次 Get。
    std::string raw;
    auto s = store_->ReadSlot(params_.k - 1, &raw);
    if (!s.ok()) return s;
    if (!raw.empty()) {
      *heap_size = params_.k;
      return rocksdb::Status::OK();
    }

    uint32_t hi = params_.k - 1;
    while (lo < hi) {
      uint32_t mid = lo + (hi - lo) / 2;
      s = store_->ReadSlot(mid, &raw);
      if (!s.ok()) return s;
      if (raw.empty()) {
        hi = mid;
      } else {
        lo = mid + 1;
      }
    }
    *heap_size = lo;
    return rocksdb::Status::OK();
  }

  Store *store_;
  HKParams params_;
  Rng *rng_;
};

}  // namespace topk_sim
