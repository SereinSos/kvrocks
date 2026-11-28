/**
 * @file layouts.h
 * @brief C++20 concept constraints and storage layout policies for Bucket and Heap segments.
 *
 * Layout policies are injected at compile time via templates with zero virtual dispatch on the command path.
 * Defines Bucket-Page, Bucket-Blob, Heap-Blob, Heap-Slot, and Heap-Fixed policies.
 */
#pragma once

#include <algorithm>
#include <concepts>
#include <cstdint>
#include <string>

namespace topk_sim {

/// @brief Default RocksDB data block size in kvrocks.conf (bytes), used as page and Heap-Blob reference ceiling.
inline constexpr uint32_t kRocksDBDefaultBlockSize = 16384;

/// @brief Single-record value size guard (1 MiB) recommended by Kvrocks maintainers.
inline constexpr uint64_t kMaxSingleRecordBytes = 1ULL << 20;

/// @brief 1-byte subkey prefix for Bucket Segment records.
inline constexpr char kBucketSubKeyPrefix = 'B';
/// @brief 1-byte subkey prefix for Heap Segment records.
inline constexpr char kHeapSubKeyPrefix = 'H';
/// @brief 1-byte subkey prefix for Heap secondary index records (disjoint from 'B'/'H').
inline constexpr char kIndexSubKeyPrefix = 'I';
/// @brief 1-byte subkey prefix for Heap-Fixed raw item value records (disjoint from 'B'/'H'/'I').
inline constexpr char kValueSubKeyPrefix = 'V';

/**
 * @brief Append a 64-bit unsigned integer in big-endian order so RocksDB lexicographical order matches numeric order.
 * @param[in,out] dst Destination string.
 * @param value 64-bit unsigned integer to encode.
 */
inline void AppendBigEndian64(std::string *dst, uint64_t value) {
  for (int shift = 56; shift >= 0; shift -= 8) {
    dst->push_back(static_cast<char>((value >> shift) & 0xFFU));
  }
}

/**
 * @brief Counter-array geometry derived from algorithm parameters (CCParams / HKParams).
 */
struct Geometry {
  uint64_t total_cells = 0;   ///< Total logical buckets (2 * w for CC, depth * width for HK).
  uint32_t cell_bytes = 8;    ///< Fixed byte width of a single bucket (8 B or 16 B).
  uint32_t page_size = 2048;  ///< Bucket-Page max page size in bytes (<= kRocksDBDefaultBlockSize).
};

/**
 * @brief Bucket Segment (fixed-size counter array) layout concept.
 * @tparam L Concrete Bucket layout type.
 */
template <class L>
concept CellLayout = requires(const L l, uint64_t cell, uint64_t rec, const Geometry &g) {
  { l.RecordOf(cell, g) } -> std::same_as<uint64_t>;
  { l.OffsetOf(cell, g) } -> std::same_as<uint64_t>;
  { l.RecordSize(rec, g) } -> std::same_as<uint64_t>;
  { l.SubKey(rec) } -> std::same_as<std::string>;
};

/**
 * @brief Heap Segment (variable-length top-k slots) layout concept.
 * @tparam L Concrete Heap layout type.
 * @note Because slots hold variable-length item strings, fixed-offset paging is not used.
 */
template <class L>
concept SlotLayout = requires(const L l, uint32_t slot, uint64_t rec) {
  { l.RecordOf(slot) } -> std::same_as<uint64_t>;
  { l.SubKey(rec) } -> std::same_as<std::string>;
};

/**
 * @brief Bucket-Page{page_size} layout policy (primary candidate).
 *
 * Packs contiguous fixed-size buckets into a single RocksDB record to amortize InternalKey overhead;
 * write_bytes counts InternalKey + value for Put and InternalKey for Delete;
 * the last page uses its exact valid byte length from GetExpectedPageSize (may be shorter than page_size).
 */
struct BucketPageLayout {
  uint32_t page_size = 2048;  ///< Max page size in bytes (e.g., 512 B, 1024 B, 2048 B).

  /**
   * @brief Compute buckets per page (matches Kvrocks CuckooPageCache::GetBucketsPerPage).
   * @note BucketPageLayout::SubKey is 9 B ('B' + 8 B BE page_id), 3 B longer than CF's 6 B subkey;
   *       see TopKStore::WriteCell and cc/cf_calibration.h for dirty-marking semantics.
   * @param g Counter-array geometry.
   * @return Buckets per page (at least 1).
   */
  uint64_t BucketsPerPage(const Geometry &g) const {
    return std::max<uint64_t>(1, page_size / g.cell_bytes);
  }

  /**
   * @brief Compute the page ID containing a logical bucket.
   * @param cell Logical bucket index.
   * @param g Counter-array geometry.
   * @return Page record ID.
   */
  uint64_t RecordOf(uint64_t cell, const Geometry &g) const {
    return cell / BucketsPerPage(g);
  }

  /**
   * @brief Compute the intra-page byte offset of a logical bucket.
   * @param cell Logical bucket index.
   * @param g Counter-array geometry.
   * @return Byte offset within the page.
   */
  uint64_t OffsetOf(uint64_t cell, const Geometry &g) const {
    return (cell % BucketsPerPage(g)) * g.cell_bytes;
  }

  /**
   * @brief Compute expected byte length of a page (matches Cuckoo Filter GetExpectedPageSize).
   * @param rec Page ID.
   * @param g Counter-array geometry.
   * @return Expected byte length for corruption validation.
   */
  uint64_t RecordSize(uint64_t rec, const Geometry &g) const {
    uint64_t bpp = BucketsPerPage(g);
    uint64_t first = rec * bpp;
    if (first >= g.total_cells) return 0;
    uint64_t count = std::min<uint64_t>(bpp, g.total_cells - first);
    return count * g.cell_bytes;
  }

  /**
   * @brief Build 'B'-prefixed page subkey.
   * @param rec Page ID.
   * @return Encoded subkey ('B' + 8 B big-endian page ID).
   */
  std::string SubKey(uint64_t rec) const {
    std::string key;
    key.reserve(1 + sizeof(uint64_t)); // prefix
    key.push_back(kBucketSubKeyPrefix);
    AppendBigEndian64(&key, rec);
    return key;
  }
};

/**
 * @brief Bucket-Blob layout policy (entire counter array in 1 record).
 *
 * Baseline with minimum record count (1 KV for the whole counter array).
 */
struct BucketBlobLayout {
  /// @return Always 0 (all buckets in one record).
  uint64_t RecordOf(uint64_t /*cell*/, const Geometry & /*g*/) const { return 0; }

  /// @return Byte offset inside the blob (cell * cell_bytes).
  uint64_t OffsetOf(uint64_t cell, const Geometry &g) const { return cell * g.cell_bytes; }

  /// @return Total expected blob size (total_cells * cell_bytes).
  uint64_t RecordSize(uint64_t /*rec*/, const Geometry &g) const {
    return g.total_cells * g.cell_bytes;
  }

  /// @return Single-record subkey prefixed with 'B'.
  std::string SubKey(uint64_t /*rec*/) const { return {kBucketSubKeyPrefix}; }
};

/**
 * @brief Heap-Blob layout policy (entire top-k heap in 1 record).
 *
 * Reads the full heap in 1 Get, but degrades once serialized size exceeds RocksDB block_size (16384 B).
 */
struct HeapBlobLayout {
  /// @return Always 0 (all slots in one record).
  uint64_t RecordOf(uint32_t /*slot*/) const { return 0; }

  /// @return Single-record subkey prefixed with 'H'.
  std::string SubKey(uint64_t /*rec*/) const { return {kHeapSubKeyPrefix}; }
};

/**
 * @brief Heap-Slot layout policy (1 independent record per heap slot).
 *
 * Updating one slot rewrites 1 record; pairs with linear scan or 'I' secondary index.
 */
struct HeapSlotLayout {
  /// @param slot Slot index.
  /// @return Returns slot index directly as record ID.
  uint64_t RecordOf(uint32_t slot) const { return slot; }

  /// @param rec Slot index.
  /// @return Slot subkey ('H' + 8 B big-endian slot index).
  std::string SubKey(uint64_t rec) const {
    std::string key;
    key.reserve(1 + sizeof(uint64_t));
    key.push_back(kHeapSubKeyPrefix);
    AppendBigEndian64(&key, rec);
    return key;
  }
};

/**
 * @brief Heap-Fixed layout policy (hot fixed-size metadata separated from raw item strings).
 *
 * Packs all slots' fp, fixed-size tail, and item_index into 1 'H' record (HeapMeta);
 * stores each raw item string separately as 'V' + 4 B big-endian item_index.
 */
struct HeapFixedLayout {
  uint32_t tail_bytes = 0;  ///< Fixed tail size in bytes: 8 for CC, 4 for HK.

  /// @return Always 0 (all slot metadata in 1 'H' record).
  uint64_t RecordOf(uint32_t /*slot*/) const { return 0; }

  /// @return Single-record 'H' subkey for HeapMeta.
  std::string SubKey(uint64_t /*rec*/) const { return {kHeapSubKeyPrefix}; }

  /// @brief Build 'V'-prefixed raw item subkey ('V' + 4 B big-endian item_index).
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
