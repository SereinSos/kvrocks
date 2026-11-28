/**
 * @file heavy_keeper.h
 * @brief HeavyKeeper (HK) algorithm implementation.
 *
 * Semantics follow RedisBloom `src/topk.c` `TopK_Add` (lines 295-405),
 * using per-row independent hashing and a k-slot min-heap with Optimization I (replace full-heap root only
 * when `max_count - heap_min == 1 || heap_min == 0`) and Optimization II (increment on fp hit only if `in_heap || count <= heap_min`).
 * Each bucket holds a 32-bit fp and 32-bit count; depth, decay, and width come from `HKParams`
 * (defaults in `bench_main.cc` `MakeHKParams`: depth = 7, decay = 0.9,
 * width = max(1, memory_budget / (depth * 8))).
 *
 * Read path (obtains `in_heap` and `heap_min` before the bucket loop to support Optimization II):
 * - Indexed path (`Store::kUseIndex == true`): checks `ReadIndex` for `in_heap`;
 *   if absent, probes slot `k - 1` for fullness and reads slot `0` for `heap_min`.
 * - Non-indexed path (`Store::kUseIndex == false`): runs `ScanHeap` once for `in_heap`,
 *   heap size, and slot `0` (1 Get under `Heap-Blob` / `Heap-Fixed`).
 * - Then prefetches and updates all `depth` rows, and updates the min-heap per Optimization I.
 * - Under `HeapSlotLayout`, upfront heap lookup always inspects the heap before bucket updates.
 *
 * Differences vs. RedisBloom:
 * - In-heap updates match RedisBloom: write `max_count` and `SiftDown` only when `max_count > entry.count`,
 *   never calling `SiftUp` (`SiftUp` is only for non-full inserts).
 * - Decay probability uses exact `pow(decay, count)` rather than RedisBloom lookup-table approximation
 *   for `count >= 256`.
 *
 *
 *
 *
 * - `IncrBy(item, n)` adds `n` via `SaturatingAdd(count, n)` when Optimization II holds (Add uses n=1).
 *
 * - When heap is not full, appends new items to `heap_size`.
 *
 *
 * Differences vs. PR #3242:
 * - Opt II uses `in_heap || count <= heap_min` (no increment/decay/write when false).
 *
 * - Opt I replaces full-heap root only when `max_count - heap_min == 1 || heap_min == 0`.
 *
 * - In-heap update sets count to `max_count` rather than adding increment.
 *
 * Paper parameters not used (uses RedisBloom 32-bit fp/count):
 * - Original paper used d = 2 with 16-bit fp and count.
 *
 * Storage-decoupled: interacts only through Store template parameter.
 *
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

/// @brief Fixed fingerprint hash seed for HeavyKeeper (matches RedisBloom and PR #3242).
inline constexpr uint32_t kHKFingerprintSeed = 1919U;

/// @brief HeavyKeeper 8 B fixed-size bucket (BE: 4 B fp + 4 B count; count == 0 means empty).
struct HKBucket {
  uint32_t fp = 0;
  uint32_t count = 0;

  bool operator==(const HKBucket &) const = default;
};

/// @brief Encode HKBucket into 8 big-endian bytes.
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

/// @brief Decode HKBucket from 8 big-endian bytes.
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

/// @brief HeavyKeeper min-heap slot entry (raw item + estimated count).
struct HKHeapEntry {
  std::string item;
  uint32_t count = 0;

  bool operator==(const HKHeapEntry &) const = default;
};

/// @brief Encode variable-length min-heap slot: [uint32_t item_len][item][uint32_t count] (BE).
inline void EncodeHKHeapSlot(const HKHeapEntry &entry, std::string *dst) {
  if (dst == nullptr) return;
  dst->clear();
  dst->reserve(sizeof(uint32_t) + entry.item.size() + sizeof(uint32_t));
  hk_meta_detail::AppendBE32(dst, static_cast<uint32_t>(entry.item.size()));
  dst->append(entry.item);
  hk_meta_detail::AppendBE32(dst, entry.count);
}

/// @brief Decode variable-length min-heap slot; returns Status::Corruption on malformed input.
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

/// @brief Encode HK Heap-Fixed 4 B tail (count, BE).
inline std::string EncodeHKTail(uint32_t count) {
  std::string tail;
  tail.reserve(sizeof(uint32_t));
  hk_meta_detail::AppendBE32(&tail, count);
  return tail;
}

/// @brief Decode HK Heap-Fixed 4 B tail (BE).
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
 * @brief Little-endian MurmurHash2 bit-identical to x86_64 RedisBloom / PR #3242 without unaligned UB.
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

/// @brief Compute 32-bit item fingerprint (seed = 1919).
inline uint32_t HKFingerprint(rocksdb::Slice item) {
  return HKMurmurHash2(item.data(), item.size(), kHKFingerprintSeed);
}

/// @brief Compute logical bucket index in row (row * width + col).
inline uint64_t HKCellIndex(rocksdb::Slice item, uint32_t row, uint32_t width) {
  uint32_t col = HKMurmurHash2(item.data(), item.size(), row) % width;
  return static_cast<uint64_t>(row) * width + col;
}

/**
 * @brief HeavyKeeper Top-K algorithm (per-row independent hashing + k-slot min-heap).
 *
 * @tparam Store Storage wrapper type (e.g., TopKStore<KvrocksKV, BL, HL, UseIndex>).
 *
 * @warning Do not call WriteCell or dirty the page when a collision does not trigger decay.
 *
 * @warning When Store::kUseIndex == true, every SiftUp/SiftDown swap must update both secondary index entries.
 *
 */
template <class Store>
class HeavyKeeper {
  static constexpr bool kStoreHeapFixed = requires { requires Store::kHeapFixed; };

 public:
  /**
   * @brief Construct a per-command HK algorithm instance.
   * @param store Per-command store wrapper pointer.
   * @param params HK configuration parameters.
   * @param rng Seeded RNG replacing std::random_device.
   */
  HeavyKeeper(Store *store, const HKParams &params, Rng *rng)
      : store_(store), params_(params), rng_(rng) {}

  /**
   * @brief Insert one item and update depth counter rows and k-slot min-heap.
   * @param item Raw item string.
   * @param[out] expelled Set to expelled item on eviction; std::nullopt otherwise.
   * @return Execution status.
   */
  rocksdb::Status Add(rocksdb::Slice item, std::optional<std::string> *expelled) {
    return IncrBy(item, 1, expelled);
  }

  /**
   * @brief Increment item count by n and update the min-heap.
   * @param item Raw item string.
   * @param n Increment value.
   * @param[out] expelled Set to expelled item on eviction; std::nullopt otherwise.
   * @return Execution status.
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

    // 1. Obtain in_heap and heap_min upfront for Optimization II.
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

    // 2. Prefetch and update depth counter rows (with Optimization II).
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
        // Optimization II (RedisBloom src/topk.c lines 317-320):
        // Increment and write back only if item is in heap or bucket.count <= heap_min.
        if (in_heap || b.count <= heap_min) {
          b.count = SaturatingAdd(b.count, n);
          EncodeHKBucket(b, raw_bucket);
          s = store_->WriteCell(cells[row], raw_bucket);
          if (!s.ok()) return s;
        }
        // Keep max_count outside the inner if so non-incremented rows still contribute to max_count.
        // Otherwise a row reaching heap_min + 1 could falsely satisfy Opt I when another row already exceeds it.
        //
        max_count = std::max(max_count, b.count);
      } else {
        // Fingerprint collision: probabilistically decay incumbent and replace if count reaches 0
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

    // 3. Update k-slot min-heap (Optimization I and sift-down-only in-heap update).
    if (in_heap) {
      if constexpr (kStoreHeapFixed) {
        // Update in-heap count and SiftDown only when max_count > current count.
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
        // Matches RedisBloom src/topk.c lines 398-402: write back and SiftDown only when max_count > entry.count.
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

    // Optimization I (RedisBloom src/topk.c line 383):
    // Replace full-heap root only when max_count == top.count + 1 or top.count == 0 (avoids unsigned overflow).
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
   * @brief Check whether item is in the min-heap.
   * @param item Item string to query.
   * @param[out] in_topk Output membership flag.
   * @return Execution status (uses ReadIndex if Store::kUseIndex, otherwise scans k slots).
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
   * @brief Query estimated frequency of an item.
   *
   * Returns heap count if present; otherwise prefetches depth buckets and returns max matching fp count.
   *
   * @param item Item string to query.
   * @param[out] count Output estimated count.
   * @return Execution status.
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
   * @brief Return top-k list from the min-heap sorted by count descending.
   * @param[out] out Output (item, count) list.
   * @return Execution status.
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
    // Steady-state fast path: probe last slot k - 1 first (1 Get when full).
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
