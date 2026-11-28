/**
 * @file pr3242_layouts.h
 * @brief PR #3242 兼容布局策略（Bucket-Pr3242 / Heap-Pr3242）。
 *
 * @note 依据组合树约束 R3，本文件中的 2 个布局仅用于 HK 前置校准组 C0（核对 414 次 Get 基准），
 *       必须与 HeavyKeeper 按行 hash、全量读配对使用，不得进入正式实验矩阵（H1–H9）。
 */
#pragma once

#include <cstdint>
#include <string>

#include "common/layouts.h"

namespace topk_sim {

namespace pr3242_detail {

inline void AppendBE32(std::string *dst, uint32_t value) {
  for (int shift = 24; shift >= 0; shift -= 8) {
    dst->push_back(static_cast<char>((value >> shift) & 0xFFU));
  }
}

}  // namespace pr3242_detail

/**
 * @brief PR #3242 风格的 Bucket 布局（仅校准用）。
 *
 * 复现 PR #3242（redis_topk.cc:getSubKey）的字段级独立 subkey：
 * 每个 bucket 拆为 2 条独立记录（field 0 = fp，field 1 = count）。
 */
struct BucketPr3242Layout {
  static constexpr uint8_t kTopKIndexBucket = 0;
  static constexpr uint8_t kFieldFp = 0;
  static constexpr uint8_t kFieldCount = 1;
  static constexpr uint32_t kFieldsPerBucket = 2;

  /// @return 将逻辑 bucket 映射为独立记录编号。
  uint64_t RecordOf(uint64_t cell, const Geometry & /*g*/) const { return cell; }

  /// @return 记录内偏移恒为 0。
  uint64_t OffsetOf(uint64_t /*cell*/, const Geometry & /*g*/) const { return 0; }

  /// @return 单条记录预期字节数。
  uint64_t RecordSize(uint64_t /*rec*/, const Geometry &g) const { return g.cell_bytes; }

  /// @return 满足 CellLayout concept 的 bucket subkey（'B' + 8 B 大端记录号）。
  std::string SubKey(uint64_t rec) const {
    std::string key;
    key.reserve(1 + sizeof(uint64_t));
    key.push_back(kBucketSubKeyPrefix);
    AppendBigEndian64(&key, rec);
    return key;
  }

  /// @brief 生成 PR #3242 字段级独立 bucket subkey：[topk_index=0][bucket_index:4][field:1]。
  std::string FieldSubKey(uint32_t bucket_index, uint8_t field) const {
    std::string key;
    key.reserve(1 + sizeof(uint32_t) + 1);
    key.push_back(static_cast<char>(kTopKIndexBucket));
    pr3242_detail::AppendBE32(&key, bucket_index);
    key.push_back(static_cast<char>(field));
    return key;
  }
};

/**
 * @brief PR #3242 风格的 Heap 布局（仅校准用）。
 *
 * 复现 PR #3242（redis_topk.cc:getSubKey / getTKKey）的字段级独立 subkey：
 * 每个 heap 槽拆为 3 条独立记录（field 0 = count，field 1 = fp，field 2 = item），
 * 外加 1 条独立 heap_size 记录与 1 条 metadata 记录。
 */
struct HeapPr3242Layout {
  static constexpr uint8_t kTopKIndexHeap = 1;
  static constexpr uint8_t kTopKIndexHeapSize = 2;
  static constexpr uint8_t kFieldCount = 0;
  static constexpr uint8_t kFieldFp = 1;
  static constexpr uint8_t kFieldItem = 2;
  static constexpr uint32_t kFieldsPerHeapSlot = 3;

  /// @return 直接返回槽号作为记录编号。
  uint64_t RecordOf(uint32_t slot) const { return slot; }

  /// @return 满足 SlotLayout concept 的 heap subkey（'H' + 8 B 大端槽号）。
  std::string SubKey(uint64_t rec) const {
    std::string key;
    key.reserve(1 + sizeof(uint64_t));
    key.push_back(kHeapSubKeyPrefix);
    AppendBigEndian64(&key, rec);
    return key;
  }

  /// @brief 生成 PR #3242 字段级独立 heap subkey：[topk_index=1][slot_index:4][field:1]。
  std::string FieldSubKey(uint32_t slot_index, uint8_t field) const {
    std::string key;
    key.reserve(1 + sizeof(uint32_t) + 1);
    key.push_back(static_cast<char>(kTopKIndexHeap));
    pr3242_detail::AppendBE32(&key, slot_index);
    key.push_back(static_cast<char>(field));
    return key;
  }

  /// @brief 生成 PR #3242 独立 heap_size subkey：[topk_index=2]。
  std::string HeapSizeSubKey() const {
    return std::string(1, static_cast<char>(kTopKIndexHeapSize));
  }

  /// @brief 生成 PR #3242 metadata 读取键。
  std::string MetadataSubKey() const { return std::string(1, 'M'); }
};

static_assert(CellLayout<BucketPr3242Layout>);
static_assert(SlotLayout<HeapPr3242Layout>);

}  // namespace topk_sim
