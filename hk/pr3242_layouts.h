/**
 * @file pr3242_layouts.h
 * @brief PR #3242 compatibility layout policies (Bucket-Pr3242 / Heap-Pr3242).
 *
 * @note These two layouts are used only for HK C0 pre-calibration (414-Get baseline verification)
 *       paired with full-load HeavyKeeper; excluded from formal benchmark layouts (H1-H13).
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
 * @brief PR #3242-style Bucket layout (calibration only).
 *
 * Reproduces PR #3242 (redis_topk.cc:getSubKey) field-level subkeys:
 * each bucket is split into 2 records (field 0 = fp, field 1 = count).
 */
struct BucketPr3242Layout {
  static constexpr uint8_t kTopKIndexBucket = 0;
  static constexpr uint8_t kFieldFp = 0;
  static constexpr uint8_t kFieldCount = 1;
  static constexpr uint32_t kFieldsPerBucket = 2;

  /// @return Maps logical bucket index to record ID.
  uint64_t RecordOf(uint64_t cell, const Geometry & /*g*/) const { return cell; }

  /// @return Intra-record offset is always 0.
  uint64_t OffsetOf(uint64_t /*cell*/, const Geometry & /*g*/) const { return 0; }

  /// @return Expected single-record size in bytes.
  uint64_t RecordSize(uint64_t /*rec*/, const Geometry &g) const { return g.cell_bytes; }

  /// @return Bucket subkey satisfying CellLayout ('B' + 8 B big-endian record ID).
  std::string SubKey(uint64_t rec) const {
    std::string key;
    key.reserve(1 + sizeof(uint64_t));
    key.push_back(kBucketSubKeyPrefix);
    AppendBigEndian64(&key, rec);
    return key;
  }

  /// @brief Build PR #3242 field-level bucket subkey: [topk_index=0][bucket_index:4][field:1].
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
 * @brief PR #3242-style Heap layout (calibration only).
 *
 * Reproduces PR #3242 (redis_topk.cc:getSubKey / getTKKey) field-level subkeys:
 * each heap slot is split into 3 records (field 0 = count, field 1 = fp, field 2 = item),
 * plus 1 heap_size record and 1 metadata record.
 */
struct HeapPr3242Layout {
  static constexpr uint8_t kTopKIndexHeap = 1;
  static constexpr uint8_t kTopKIndexHeapSize = 2;
  static constexpr uint8_t kFieldCount = 0;
  static constexpr uint8_t kFieldFp = 1;
  static constexpr uint8_t kFieldItem = 2;
  static constexpr uint32_t kFieldsPerHeapSlot = 3;

  /// @return Returns slot index directly as record ID.
  uint64_t RecordOf(uint32_t slot) const { return slot; }

  /// @return Heap subkey satisfying SlotLayout ('H' + 8 B big-endian slot index).
  std::string SubKey(uint64_t rec) const {
    std::string key;
    key.reserve(1 + sizeof(uint64_t));
    key.push_back(kHeapSubKeyPrefix);
    AppendBigEndian64(&key, rec);
    return key;
  }

  /// @brief Build PR #3242 field-level heap subkey: [topk_index=1][slot_index:4][field:1].
  std::string FieldSubKey(uint32_t slot_index, uint8_t field) const {
    std::string key;
    key.reserve(1 + sizeof(uint32_t) + 1);
    key.push_back(static_cast<char>(kTopKIndexHeap));
    pr3242_detail::AppendBE32(&key, slot_index);
    key.push_back(static_cast<char>(field));
    return key;
  }

  /// @brief Build PR #3242 heap_size subkey: [topk_index=2].
  std::string HeapSizeSubKey() const {
    return std::string(1, static_cast<char>(kTopKIndexHeapSize));
  }

  /// @brief Build PR #3242 metadata key.
  std::string MetadataSubKey() const { return std::string(1, 'M'); }
};

static_assert(CellLayout<BucketPr3242Layout>);
static_assert(SlotLayout<HeapPr3242Layout>);

}  // namespace topk_sim
