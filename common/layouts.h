/**
 * @file layouts.h
 * @brief Segment Layout 的 C++20 concept 约束与 v1 布局策略定义。
 *
 * 布局策略在编译期通过模板注入，不在单条命令路径上做虚函数分派。
 * v1 已移除 SubkeyLayout，仅保留 Bucket-Page / Bucket-Blob 与 Heap-Blob / Heap-Slot。
 */
#pragma once

#include <algorithm>
#include <concepts>
#include <cstdint>
#include <string>

namespace topk_sim {

/// @brief kvrocks.conf:934 默认 RocksDB data block 大小（字节），作为单页与 Heap-Blob 上限参考。
inline constexpr uint32_t kRocksDBDefaultBlockSize = 16384;

/// @brief Kvrocks 维护者在 PR #2524 评审中提出的单条 value 上限（1 MiB）。
inline constexpr uint64_t kMaxSingleRecordBytes = 1ULL << 20;

/// @brief Bucket Segment 记录的 1 字节 subkey 类型前缀。
inline constexpr char kBucketSubKeyPrefix = 'B';
/// @brief Heap Segment 记录的 1 字节 subkey 类型前缀。
inline constexpr char kHeapSubKeyPrefix = 'H';
/// @brief Heap 二级索引记录的 1 字节 subkey 类型前缀（防止与 'B'/'H' 键空间冲突，R18）。
inline constexpr char kIndexSubKeyPrefix = 'I';
/// @brief Heap-Fixed item 原文记录的 1 字节 subkey 类型前缀（防止与 'B'/'H'/'I' 键空间冲突）。
inline constexpr char kValueSubKeyPrefix = 'V';

/**
 * @brief 将 64 位无符号整数按大端字节序追加到字符串，保证 RocksDB 字典序与数值序一致。
 * @param[in,out] dst 目标字符串。
 * @param value 待编码的 64 位整数。
 */
inline void AppendBigEndian64(std::string *dst, uint64_t value) {
  for (int shift = 56; shift >= 0; shift -= 8) {
    dst->push_back(static_cast<char>((value >> shift) & 0xFFU));
  }
}

/**
 * @brief 计数数组的几何描述，由各算法参数（CCParams / HKParams）转换得到。
 */
struct Geometry {
  uint64_t total_cells = 0;   ///< 逻辑 bucket 总数（CC 为 2 * w，HK 为 depth * width）。
  uint32_t cell_bytes = 8;    ///< 单个 bucket 的定长字节数（v1 固定为 8 B）。
  uint32_t page_size = 2048;  ///< Bucket-Page 单页字节上限，不得超过 kRocksDBDefaultBlockSize。
};

/**
 * @brief Bucket Segment（定长计数数组）布局策略 concept。
 * @tparam L 具体的 Bucket 布局类型。
 */
template <class L>
concept CellLayout = requires(const L l, uint64_t cell, uint64_t rec, const Geometry &g) {
  { l.RecordOf(cell, g) } -> std::same_as<uint64_t>;
  { l.OffsetOf(cell, g) } -> std::same_as<uint64_t>;
  { l.RecordSize(rec, g) } -> std::same_as<uint64_t>;
  { l.SubKey(rec) } -> std::same_as<std::string>;
};

/**
 * @brief Heap Segment（变长 top-k 槽表）布局策略 concept。
 * @tparam L 具体的 Heap 布局类型。
 * @note 因槽内包含变长 item 字符串，不提供定长偏移分页（R5）。
 */
template <class L>
concept SlotLayout = requires(const L l, uint32_t slot, uint64_t rec) {
  { l.RecordOf(slot) } -> std::same_as<uint64_t>;
  { l.SubKey(rec) } -> std::same_as<std::string>;
};

/**
 * @brief Bucket-Page{page_size} 布局策略（主力候选）。
 *
 * 将多个连续定长 bucket 合并进同一条 RocksDB 记录，摊薄每条记录的 InternalKey 头部与元数据开销
 * （现行 write_bytes 按 Put 的 InternalKey + value 与 Delete 的 InternalKey 字节数计算）；
 * 末页按 GetExpectedPageSize 取实际有效字节数，允许短于 page_size（F15）。
 */
struct BucketPageLayout {
  uint32_t page_size = 2048;  ///< 单页字节上限（v1 测 512 B 与 2048 B）。

  /**
   * @brief 计算每页容纳的逻辑 bucket 数量，公式与 kvrocks CuckooPageCache::GetBucketsPerPage 一致。
   * @note BucketPageLayout::SubKey 长 9 B（'B' + 8 B 大端页号），比 CF 的 6 B（2 B filter_index + 4 B page_index）
   *       多 3 B；页标脏口径见 TopKStore::WriteCell 与 cc/cf_calibration.h。
   * @param g 计数数组几何参数。
   * @return 每页 bucket 数（至少为 1）。
   */
  uint64_t BucketsPerPage(const Geometry &g) const {
    return std::max<uint64_t>(1, page_size / g.cell_bytes);
  }

  /**
   * @brief 计算逻辑 bucket 所属的页号。
   * @param cell 逻辑 bucket 编号。
   * @param g 计数数组几何参数。
   * @return 所在页的记录编号。
   */
  uint64_t RecordOf(uint64_t cell, const Geometry &g) const {
    return cell / BucketsPerPage(g);
  }

  /**
   * @brief 计算逻辑 bucket 在页内的字节偏移。
   * @param cell 逻辑 bucket 编号。
   * @param g 计数数组几何参数。
   * @return 页内起始偏移（字节）。
   */
  uint64_t OffsetOf(uint64_t cell, const Geometry &g) const {
    return (cell % BucketsPerPage(g)) * g.cell_bytes;
  }

  /**
   * @brief 计算指定页的预期字节长度（对应 Cuckoo Filter 的 GetExpectedPageSize）。
   * @param rec 页编号。
   * @param g 计数数组几何参数。
   * @return 该页的预期字节数，用于校验已存在记录是否损坏（F25）。
   */
  uint64_t RecordSize(uint64_t rec, const Geometry &g) const {
    uint64_t bpp = BucketsPerPage(g);
    uint64_t first = rec * bpp;
    if (first >= g.total_cells) return 0;
    uint64_t count = std::min<uint64_t>(bpp, g.total_cells - first);
    return count * g.cell_bytes;
  }

  /**
   * @brief 生成带 'B' 前缀的页 subkey。
   * @param rec 页编号。
   * @return 编码后的 subkey 字符串（'B' + 8 字节大端页号）。
   */
  std::string SubKey(uint64_t rec) const {
    std::string key;
    key.reserve(1 + sizeof(uint64_t)); // 前缀
    key.push_back(kBucketSubKeyPrefix);
    AppendBigEndian64(&key, rec);
    return key;
  }
};

/**
 * @brief Bucket-Blob 布局策略（全计数数组合并为 1 条记录）。
 *
 * 在 CC 大预算（256 KiB）下仅作记录数最少一端的对照组；在 HK 小预算（<= 100 KiB）下作主力候选。
 */
struct BucketBlobLayout {
  /// @return 恒为 0（全部 bucket 落在同一条记录）。
  uint64_t RecordOf(uint64_t /*cell*/, const Geometry & /*g*/) const { return 0; }

  /// @return bucket 在整块 Blob 内的字节偏移（cell * cell_bytes）。
  uint64_t OffsetOf(uint64_t cell, const Geometry &g) const { return cell * g.cell_bytes; }

  /// @return 整块 Blob 的预期总字节数（total_cells * cell_bytes）。
  uint64_t RecordSize(uint64_t /*rec*/, const Geometry &g) const {
    return g.total_cells * g.cell_bytes;
  }

  /// @return 带 'B' 前缀的单记录 subkey。
  std::string SubKey(uint64_t /*rec*/) const { return {kBucketSubKeyPrefix}; }
};

/**
 * @brief Heap-Blob 布局策略（整个 top-k 结构合并为 1 条记录）。
 *
 * 1 次 Get 即可读完全榜并在内存扫描，但不应超过 block_size（16384 B，R7）。
 */
struct HeapBlobLayout {
  /// @return 恒为 0（所有槽落在同一条记录）。
  uint64_t RecordOf(uint32_t /*slot*/) const { return 0; }

  /// @return 带 'H' 前缀的单记录 subkey。
  std::string SubKey(uint64_t /*rec*/) const { return {kHeapSubKeyPrefix}; }
};

/**
 * @brief Heap-Slot 布局策略（每个 top-k 槽独立存 1 条记录，参照 kvrocks List 按序号存变长元素）。
 *
 * 修改单个槽仅重写 1 条记录；可配 Scan 或 'I' 前缀二级索引使用。
 */
struct HeapSlotLayout {
  /// @param slot 槽位下标。
  /// @return 直接返回槽位下标作为记录号。
  uint64_t RecordOf(uint32_t slot) const { return slot; }

  /// @param rec 槽位下标。
  /// @return 带 'H' 前缀的槽 subkey（'H' + 8 字节大端槽号）。
  std::string SubKey(uint64_t rec) const {
    std::string key;
    key.reserve(1 + sizeof(uint64_t));
    key.push_back(kHeapSubKeyPrefix);
    AppendBigEndian64(&key, rec);
    return key;
  }
};

/**
 * @brief Heap-Fixed 布局策略（定长元数据与 item 原文分离）。
 *
 * 所有槽的 fp、定长 tail 与 item_index 合并为 1 条 'H' 记录（HeapMeta）；
 * 每个槽的 item 原文独立存为 1 条 'V' + 4 B 大端 item_index 记录。
 */
struct HeapFixedLayout {
  uint32_t tail_bytes = 0;  ///< 算法定长字段字节数：CC 为 8，HK 为 4。

  /// @return 恒为 0（所有槽的元数据落在同一条 'H' 记录）。
  uint64_t RecordOf(uint32_t /*slot*/) const { return 0; }

  /// @return 带 'H' 前缀的 HeapMeta 单记录 subkey。
  std::string SubKey(uint64_t /*rec*/) const { return {kHeapSubKeyPrefix}; }

  /// @brief 生成带 'V' 前缀的 item 原文 subkey（'V' + 4 B 大端 item_index）。
  std::string ValueSubKey(uint32_t item_index) const {
    std::string key;
    key.reserve(1 + sizeof(uint32_t));
    key.push_back(kValueSubKeyPrefix);
    for (int shift = 24; shift >= 0; shift -= 8) {
      key.push_back(static_cast<char>((item_index >> shift) & 0xFFU));
    }
    return key;
  }
};

static_assert(CellLayout<BucketPageLayout>);
static_assert(CellLayout<BucketBlobLayout>);
static_assert(SlotLayout<HeapBlobLayout>);
static_assert(SlotLayout<HeapSlotLayout>);
static_assert(SlotLayout<HeapFixedLayout>);

}  // namespace topk_sim
