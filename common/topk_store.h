/**
 * @file topk_store.h
 * @brief Storage wrapper layer TopKStore<KV, BL, HL, UseIndex>.
 *
 * Translates logical algorithm reads/writes (cell / slot / index) into KV operations
 * and maintains per-command page, slot, and secondary-index caches.
 * Agnostic to fingerprints, counts, and item semantics.
 */
#pragma once

#include <algorithm>
#include <concepts>
#include <cstdint>
#include <cstring>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "common/heap_fixed.h"
#include "common/kv_adapter.h"
#include "common/layouts.h"
#include "common/rocksdb_stub.h"

namespace topk_sim {

namespace store_detail {

/// @brief Append a 32-bit unsigned integer in big-endian order.
inline void AppendBigEndian32(std::string *dst, uint32_t value) {
  for (int shift = 24; shift >= 0; shift -= 8) {
    dst->push_back(static_cast<char>((value >> shift) & 0xFFU));
  }
}

/// @brief Decode a 32-bit unsigned integer from a 4-byte big-endian buffer.
inline uint32_t DecodeBigEndian32(const char *src) {
  uint32_t value = 0;
  for (int i = 0; i < 4; ++i) {
    value = (value << 8) | static_cast<uint8_t>(src[i]);
  }
  return value;
}

/// @brief Build 'I'-prefixed secondary index subkey ('I' + item).
inline std::string MakeIndexSubKey(std::string_view item) {
  std::string key;
  key.reserve(1 + item.size());
  key.push_back(kIndexSubKeyPrefix);
  key.append(item.data(), item.size());
  return key;
}

}  // namespace store_detail

/**
 * @brief Generic TopK storage wrapper with compile-time layout and index policies.
 *
 * @tparam KV Storage adapter satisfying KVBackend.
 * @tparam BL Bucket layout policy satisfying CellLayout.
 * @tparam HL Heap layout policy satisfying SlotLayout.
 * @tparam UseIndex Enable 'I' secondary index (item -> slot_index); disallowed with HeapBlobLayout.
 *
 * @note All writes must be staged into the caller WriteBatch via FlushTo(batch); never calls kv_->Write directly.
 */
template <KVBackend KV, CellLayout BL, SlotLayout HL, bool UseIndex = false>
class TopKStore {
  static_assert(!(std::same_as<HL, HeapBlobLayout> && UseIndex),
                "R2: Heap-Blob does not combine with Index");
  static_assert(!(std::same_as<HL, HeapFixedLayout> && UseIndex),
                "Heap-Fixed does not combine with Index");

 public:
  /// @brief Compile-time flag indicating whether secondary index is enabled.
  static constexpr bool kUseIndex = UseIndex;
  /// @brief Compile-time flag indicating whether Heap-Fixed layout is active.
  static constexpr bool kHeapFixed = std::same_as<HL, HeapFixedLayout>;

  /**
   * @brief Construct a per-command store wrapper; caches are released on destruction.
   * @param kv Non-owning pointer to KV adapter.
   * @param geo Counter-array geometry.
   * @param bl Bucket layout policy instance.
   * @param hl Heap layout policy instance.
   */
  TopKStore(KV *kv, Geometry geo, BL bl, HL hl)
      : kv_(kv), geo_(geo), bl_(bl), hl_(hl) {}

  /**
   * @brief Batch prefetch pages containing multiple logical buckets.
   *
   * Read path matches Kvrocks CuckooPageCache::loadPages:
   * - Deduplicates and skips already-cached pages;
   * - 0 missing pages -> no KV call;
   * - 1 missing page -> point kv_->Get;
   * - >= 2 missing pages -> single kv_->MultiGet.
   * Note: see WriteCell and cc/cf_calibration.h for dirty-marking and subkey-length differences vs CuckooPageCache.
   *
   * @param cells Precomputed candidate bucket indices.
   * @return Status::OK on success, or Status::Corruption if an existing page length mismatches RecordSize.
   */
  rocksdb::Status Prefetch(const std::vector<uint64_t> &cells) {
    std::vector<uint64_t> missing_recs;
    std::unordered_set<uint64_t> seen;
    missing_recs.reserve(cells.size());

    for (uint64_t cell : cells) {
      if (cell >= geo_.total_cells) {
        return rocksdb::Status::Corruption("cell index out of range");
      }
      uint64_t rec = bl_.RecordOf(cell, geo_);
      if (page_cache_.find(rec) != page_cache_.end()) continue;
      if (seen.insert(rec).second) {
        missing_recs.push_back(rec);
      }
    }

    if (missing_recs.empty()) return rocksdb::Status::OK();
    if (missing_recs.size() == 1) {
      PageEntry *entry = nullptr;
      return LoadPage(missing_recs[0], &entry);
    }

    std::vector<std::string> subkeys;
    subkeys.reserve(missing_recs.size());
    for (uint64_t rec : missing_recs) {
      subkeys.push_back(bl_.SubKey(rec));
    }

    std::vector<std::string> values;
    std::vector<rocksdb::Status> statuses;
    kv_->MultiGet(subkeys, &values, &statuses);

    for (size_t i = 0; i < missing_recs.size(); ++i) {
      uint64_t rec = missing_recs[i];
      uint64_t expected_size = bl_.RecordSize(rec, geo_);
      PageEntry entry;
      auto s = NormalizePage(statuses[i], std::move(values[i]), expected_size, &entry);
      if (!s.ok()) return s;
      page_cache_.emplace(rec, std::move(entry));
    }
    return rocksdb::Status::OK();
  }

  /**
   * @brief Read raw bytes of a single fixed-size bucket.
   * @param cell Logical bucket index.
   * @param[out] out Caller buffer (>= geo_.cell_bytes).
   * @return Copies from page cache on hit; falls back to point kv_->Get on miss (e.g., CC kickout chain).
   */
  rocksdb::Status ReadCell(uint64_t cell, uint8_t *out) {
    if (cell >= geo_.total_cells) {
      return rocksdb::Status::Corruption("cell index out of range");
    }
    uint64_t rec = bl_.RecordOf(cell, geo_);
    uint64_t offset = bl_.OffsetOf(cell, geo_);
    PageEntry *entry = nullptr;
    auto s = LoadPage(rec, &entry);
    if (!s.ok()) return s;
    if (offset + geo_.cell_bytes > entry->data.size()) {
      return rocksdb::Status::Corruption("cell offset out of page bounds");
    }
    std::memcpy(out, entry->data.data() + offset, geo_.cell_bytes);
    return rocksdb::Status::OK();
  }

  /**
   * @brief Write raw bytes of a single fixed-size bucket.
   * @param cell Logical bucket index.
   * @param in Source buffer of size geo_.cell_bytes.
   * @return Status::OK; marks the page dirty only when bytes actually change
   *         (unlike CuckooPageCache::setBucketRefSlot, identical writes do not emit redundant Puts).
   */
  rocksdb::Status WriteCell(uint64_t cell, const uint8_t *in) {
    if (cell >= geo_.total_cells) {
      return rocksdb::Status::Corruption("cell index out of range");
    }
    uint64_t rec = bl_.RecordOf(cell, geo_);
    uint64_t offset = bl_.OffsetOf(cell, geo_);
    PageEntry *entry = nullptr;
    auto s = LoadPage(rec, &entry);
    if (!s.ok()) return s;
    if (offset + geo_.cell_bytes > entry->data.size()) {
      return rocksdb::Status::Corruption("cell offset out of page bounds");
    }
    if (std::memcmp(entry->data.data() + offset, in, geo_.cell_bytes) != 0) {
      std::memcpy(entry->data.data() + offset, in, geo_.cell_bytes);
      entry->dirty = true;
    }
    return rocksdb::Status::OK();
  }

  /**
   * @brief Read variable-length bytes of a heap slot.
   *
   * - HeapBlobLayout: first call loads and decodes the full blob in 1 Get; subsequent reads hit cache;
   * - HeapSlotLayout: point-reads and caches per slot in slot_cache_.
   *
   * @param slot Slot index.
   * @param[out] out Encoded slot bytes (empty if absent).
   * @return Status::OK, or Status::Corruption on malformed Heap-Blob.
   */
  rocksdb::Status ReadSlot(uint32_t slot, std::string *out)
      requires (!kHeapFixed) {
    if constexpr (std::same_as<HL, HeapBlobLayout>) {
      auto s = EnsureHeapBlobLoaded();
      if (!s.ok()) return s;
      if (out != nullptr) {
        *out = (slot < heap_blob_slots_.size()) ? heap_blob_slots_[slot] : std::string{};
      }
      return rocksdb::Status::OK();
    } else {
      SlotEntry *entry = nullptr;
      auto s = LoadSlot(slot, &entry);
      if (!s.ok()) return s;
      if (out != nullptr) {
        *out = entry->data;
      }
      return rocksdb::Status::OK();
    }
  }

  /**
   * @brief Write variable-length bytes of a heap slot; marks dirty only on change.
   * @param slot Slot index.
   * @param in Encoded slot slice (empty clears the slot).
   * @return Write status.
   */
  rocksdb::Status WriteSlot(uint32_t slot, rocksdb::Slice in)
      requires (!kHeapFixed) {
    if constexpr (std::same_as<HL, HeapBlobLayout>) {
      auto s = EnsureHeapBlobLoaded();
      if (!s.ok()) return s;
      if (slot >= heap_blob_slots_.size()) {
        if (in.empty()) return rocksdb::Status::OK();
        heap_blob_slots_.resize(static_cast<size_t>(slot) + 1);
      }
      std::string next = in.ToString();
      if (heap_blob_slots_[slot] != next) {
        heap_blob_slots_[slot] = std::move(next);
        heap_blob_dirty_ = true;
      }
      return rocksdb::Status::OK();
    } else {
      auto it = slot_cache_.find(slot);
      std::string next = in.ToString();
      if (it == slot_cache_.end()) {
        if (next.empty()) {
          SlotEntry *entry = nullptr;
          auto s = LoadSlot(slot, &entry);
          if (!s.ok()) return s;
          if (!entry->data.empty()) {
            entry->data.clear();
            entry->dirty = true;
          }
          return rocksdb::Status::OK();
        }
        slot_cache_.emplace(slot, SlotEntry{std::move(next), /*exists=*/false, /*dirty=*/true});
        return rocksdb::Status::OK();
      }
      if (it->second.data != next) {
        it->second.data = std::move(next);
        it->second.dirty = true;
      }
      return rocksdb::Status::OK();
    }
  }

  /**
   * @brief Read a single fixed-size slot from HeapMeta (Heap-Fixed only).
   *
   * First call per command loads the full 'H' record in 1 Get; subsequent reads hit cache.
   */
  rocksdb::Status ReadMetaSlot(uint32_t slot, HeapMetaSlot *out)
      requires kHeapFixed {
    auto s = EnsureHeapMetaLoaded();
    if (!s.ok()) return s;
    if (out != nullptr) {
      *out = (slot < meta_slots_.size()) ? meta_slots_[slot] : MakeEmptyMetaSlot();
    }
    return rocksdb::Status::OK();
  }

  /// @brief Return current slot count of loaded HeapMeta (Heap-Fixed only, no KV call).
  uint32_t NumMetaSlots() const
      requires kHeapFixed {
    return static_cast<uint32_t>(meta_slots_.size());
  }

  /**
   * @brief Read raw item string for a slot (Heap-Fixed only).
   *
   * At most 1 kv_->Get per item_index per command for 'V' records; empty slot returns empty string.
   */
  rocksdb::Status ReadSlotItem(uint32_t slot, std::string *item)
      requires kHeapFixed {
    auto s = EnsureHeapMetaLoaded();
    if (!s.ok()) return s;
    if (slot >= meta_slots_.size() || !meta_slots_[slot].present) {
      if (item != nullptr) item->clear();
      return rocksdb::Status::OK();
    }
    const uint32_t item_idx = meta_slots_[slot].item_index;
    auto it = item_cache_.find(item_idx);
    if (it != item_cache_.end()) {
      if (item != nullptr) *item = it->second.data;
      return rocksdb::Status::OK();
    }
    std::string raw;
    s = kv_->Get(hl_.ValueSubKey(item_idx), &raw);
    if (s.IsNotFound()) {
      return rocksdb::Status::Corruption("missing heap-fixed item value record");
    }
    if (!s.ok()) return s;
    auto [inserted_it, _] = item_cache_.emplace(
        item_idx, ItemEntry{std::move(raw), /*exists=*/true, /*dirty=*/false});
    if (item != nullptr) *item = inserted_it->second.data;
    return rocksdb::Status::OK();
  }

  /**
   * @brief Batch-read raw item strings for all occupied slots, used by LIST (Heap-Fixed only).
   *
   * Output vector aligns with slot indices (size == NumMetaSlots(), empty slots are empty strings);
   * uncached item_indices are fetched in a single kv_->MultiGet.
   */
  rocksdb::Status ReadAllSlotItems(std::vector<std::string> *items)
      requires kHeapFixed {
    if (items == nullptr) {
      return rocksdb::Status::InvalidArgument("null output vector for ReadAllSlotItems");
    }
    auto s = EnsureHeapMetaLoaded();
    if (!s.ok()) return s;

    std::vector<uint32_t> missing_indices;
    std::unordered_set<uint32_t> seen;
    missing_indices.reserve(meta_slots_.size());
    for (const auto &slot : meta_slots_) {
      if (!slot.present) continue;
      if (item_cache_.find(slot.item_index) != item_cache_.end()) continue;
      if (seen.insert(slot.item_index).second) {
        missing_indices.push_back(slot.item_index);
      }
    }

    if (!missing_indices.empty()) {
      std::vector<std::string> subkeys;
      subkeys.reserve(missing_indices.size());
      for (uint32_t idx : missing_indices) {
        subkeys.push_back(hl_.ValueSubKey(idx));
      }
      std::vector<std::string> values;
      std::vector<rocksdb::Status> statuses;
      kv_->MultiGet(subkeys, &values, &statuses);

      if (values.size() != missing_indices.size() || statuses.size() != missing_indices.size()) {
        return rocksdb::Status::Corruption("MultiGet result size mismatch");
      }
      for (size_t i = 0; i < missing_indices.size(); ++i) {
        if (statuses[i].IsNotFound()) {
          return rocksdb::Status::Corruption("missing heap-fixed item value record");
        }
        if (!statuses[i].ok()) return statuses[i];
        item_cache_.emplace(
            missing_indices[i],
            ItemEntry{std::move(values[i]), /*exists=*/true, /*dirty=*/false});
      }
    }

    items->assign(meta_slots_.size(), std::string{});
    for (size_t i = 0; i < meta_slots_.size(); ++i) {
      if (!meta_slots_[i].present) continue;
      (*items)[i] = item_cache_.at(meta_slots_[i].item_index).data;
    }
    return rocksdb::Status::OK();
  }

  /**
   * @brief Update only the fixed-size tail of an occupied slot; marks HeapMeta dirty on change (Heap-Fixed only).
   */
  rocksdb::Status WriteSlotTail(uint32_t slot, rocksdb::Slice tail)
      requires kHeapFixed {
    auto s = EnsureHeapMetaLoaded();
    if (!s.ok()) return s;
    if (tail.size() != hl_.tail_bytes) {
      return rocksdb::Status::InvalidArgument("heap-fixed tail length mismatch");
    }
    if (slot >= meta_slots_.size() || !meta_slots_[slot].present) {
      return rocksdb::Status::InvalidArgument("cannot write tail to empty meta slot");
    }
    if (meta_slots_[slot].tail.size() != tail.size() ||
        std::memcmp(meta_slots_[slot].tail.data(), tail.data(), tail.size()) != 0) {
      meta_slots_[slot].tail.assign(tail.data(), tail.size());
      meta_dirty_ = true;
    }
    return rocksdb::Status::OK();
  }

  /**
   * @brief Insert or replace a slot: updates HeapMeta and marks the corresponding 'V' record dirty (Heap-Fixed only).
   */
  rocksdb::Status WriteSlotFull(uint32_t slot, rocksdb::Slice item, rocksdb::Slice tail, uint32_t item_index)
      requires kHeapFixed {
    auto s = EnsureHeapMetaLoaded();
    if (!s.ok()) return s;
    if (tail.size() != hl_.tail_bytes) {
      return rocksdb::Status::InvalidArgument("heap-fixed tail length mismatch");
    }
    if (slot >= meta_slots_.size()) {
      meta_slots_.resize(static_cast<size_t>(slot) + 1, MakeEmptyMetaSlot());
    }

    HeapMetaSlot next;
    next.present = true;
    next.fp = HeapItemFingerprint(item);
    next.tail.assign(tail.data(), tail.size());
    next.item_index = item_index;

    if (meta_slots_[slot] != next) {
      meta_slots_[slot] = std::move(next);
      meta_dirty_ = true;
    }

    std::string item_str = item.ToString();
    auto it = item_cache_.find(item_index);
    if (it == item_cache_.end()) {
      item_cache_.emplace(item_index, ItemEntry{std::move(item_str), /*exists=*/false, /*dirty=*/true});
    } else if (it->second.data != item_str) {
      it->second.data = std::move(item_str);
      it->second.dirty = true;
    }
    return rocksdb::Status::OK();
  }

  /**
   * @brief Swap two slots in HeapMeta (item_index moves with slot; no 'V' I/O; Heap-Fixed only).
   */
  rocksdb::Status SwapMetaSlots(uint32_t a, uint32_t b)
      requires kHeapFixed {
    auto s = EnsureHeapMetaLoaded();
    if (!s.ok()) return s;
    if (a == b) return rocksdb::Status::OK();
    if (a >= meta_slots_.size() || b >= meta_slots_.size()) {
      return rocksdb::Status::InvalidArgument("meta slot index out of range");
    }
    if (meta_slots_[a] != meta_slots_[b]) {
      std::swap(meta_slots_[a], meta_slots_[b]);
      meta_dirty_ = true;
    }
    return rocksdb::Status::OK();
  }

  /**
   * @brief Clear a slot (sets present=0, keeps 'V' record; Heap-Fixed only).
   */
  rocksdb::Status ClearMetaSlot(uint32_t slot)
      requires kHeapFixed {
    auto s = EnsureHeapMetaLoaded();
    if (!s.ok()) return s;
    if (slot >= meta_slots_.size()) return rocksdb::Status::OK();
    if (meta_slots_[slot].present) {
      meta_slots_[slot].present = false;
      meta_dirty_ = true;
    }
    return rocksdb::Status::OK();
  }

  /**
   * @brief Look up slot index for an item via secondary index (UseIndex == true only).
   * @param item Item string to look up.
   * @param[out] slot Output slot index on hit, std::nullopt on miss.
   * @return Status::OK, or Status::Corruption if index value size != 4 bytes.
   */
  rocksdb::Status ReadIndex(std::string_view item, std::optional<uint32_t> *slot)
      requires UseIndex {
    std::string key(item);
    auto it = index_cache_.find(key);
    if (it != index_cache_.end()) {
      if (slot != nullptr) *slot = it->second.slot;
      return rocksdb::Status::OK();
    }

    std::string raw;
    auto s = kv_->Get(store_detail::MakeIndexSubKey(item), &raw);
    if (s.IsNotFound()) {
      index_cache_.emplace(std::move(key), IndexEntry{std::nullopt, /*exists=*/false, /*dirty=*/false});
      if (slot != nullptr) slot->reset();
      return rocksdb::Status::OK();
    }
    if (!s.ok()) return s;
    if (raw.size() != sizeof(uint32_t)) {
      return rocksdb::Status::Corruption("invalid heap index value size");
    }

    uint32_t idx = store_detail::DecodeBigEndian32(raw.data());
    index_cache_.emplace(std::move(key), IndexEntry{idx, /*exists=*/true, /*dirty=*/false});
    if (slot != nullptr) *slot = idx;
    return rocksdb::Status::OK();
  }

  /**
   * @brief Write or update secondary index mapping (UseIndex == true only).
   * @param item Raw item string.
   * @param slot New slot index.
   * @return Status.
   */
  rocksdb::Status WriteIndex(std::string_view item, uint32_t slot)
      requires UseIndex {
    std::string key(item);
    auto it = index_cache_.find(key);
    if (it != index_cache_.end()) {
      if (it->second.slot != slot) {
        it->second.slot = slot;
        it->second.dirty = true;
      }
      return rocksdb::Status::OK();
    }
    index_cache_.emplace(std::move(key), IndexEntry{slot, /*exists=*/false, /*dirty=*/true});
    return rocksdb::Status::OK();
  }

  /**
   * @brief Delete secondary index entry for an expelled item (UseIndex == true only).
   * @param item Expelled item string.
   * @return Status.
   */
  rocksdb::Status DeleteIndex(std::string_view item)
      requires UseIndex {
    std::string key(item);
    auto it = index_cache_.find(key);
    if (it != index_cache_.end()) {
      if (it->second.slot.has_value()) {
        it->second.slot.reset();
        it->second.dirty = true;
      }
      return rocksdb::Status::OK();
    }
    // If not cached yet, mark exists=true so FlushTo emits a Delete.
    index_cache_.emplace(std::move(key), IndexEntry{std::nullopt, /*exists=*/true, /*dirty=*/true});
    return rocksdb::Status::OK();
  }

  /**
   * @brief Stage all dirty pages, slots, and secondary index entries into the caller WriteBatch.
   *
   * Semantics:
   * - Dirty Bucket pages: matches CuckooPageCache::WriteBackDirtyPages (skip new all-zero, Delete existing all-zero);
   *   dirty marking triggers only on byte change and subkey is 9 B (vs 6 B in CF); see cc/cf_calibration.h;
   * - Dirty Heap records: Heap-Blob writes full blob (Delete if all-empty and existed); Heap-Slot writes dirty slots;
   * - Dirty Index records (UseIndex == true): Put 4 B big-endian slot_index, or Delete if cleared and existed.
   *
   * @param[in,out] batch Caller-owned atomic WriteBatch.
   * @return Batch status.
   */
  rocksdb::Status FlushTo(typename KV::Batch &batch) {
    // 1. Flush dirty Bucket pages
    for (const auto &[rec, entry] : page_cache_) {
      if (!entry.dirty) continue;
      std::string subkey = bl_.SubKey(rec);
      bool all_zero = std::all_of(entry.data.begin(), entry.data.end(), [](char c) { return c == 0; });
      if (all_zero) {
        if (entry.exists) {
          auto s = kv_->Delete(batch, subkey);
          if (!s.ok()) return s;
        }
        continue;
      }
      auto s = PutChecked(batch, subkey, entry.data);
      if (!s.ok()) return s;
    }

    // 2. Flush dirty Heap records
    if constexpr (std::same_as<HL, HeapBlobLayout>) {
      if (heap_blob_dirty_) {
        std::string subkey = hl_.SubKey(0);
        bool all_empty = std::all_of(heap_blob_slots_.begin(), heap_blob_slots_.end(),
                                     [](const std::string &s) { return s.empty(); });
        if (all_empty) {
          if (heap_blob_exists_) {
            auto s = kv_->Delete(batch, subkey);
            if (!s.ok()) return s;
          }
        } else {
          std::string encoded = EncodeHeapBlob(heap_blob_slots_);
          auto s = PutChecked(batch, subkey, encoded);
          if (!s.ok()) return s;
        }
      }
    } else if constexpr (kHeapFixed) {
      if (meta_dirty_) {
        std::string subkey = hl_.SubKey(0);
        bool all_empty = std::all_of(meta_slots_.begin(), meta_slots_.end(),
                                     [](const HeapMetaSlot &slot) { return !slot.present; });
        if (all_empty) {
          if (meta_exists_) {
            auto s = kv_->Delete(batch, subkey);
            if (!s.ok()) return s;
          }
        } else {
          std::string encoded;
          auto s = EncodeHeapMeta(meta_slots_, hl_.tail_bytes, &encoded);
          if (!s.ok()) return s;
          s = PutChecked(batch, subkey, encoded);
          if (!s.ok()) return s;
        }
      }
      for (const auto &[item_idx, entry] : item_cache_) {
        if (!entry.dirty) continue;
        auto s = PutChecked(batch, hl_.ValueSubKey(item_idx), entry.data);
        if (!s.ok()) return s;
      }
    } else {
      for (const auto &[slot, entry] : slot_cache_) {
        if (!entry.dirty) continue;
        std::string subkey = hl_.SubKey(hl_.RecordOf(slot));
        if (entry.data.empty()) {
          if (entry.exists) {
            auto s = kv_->Delete(batch, subkey);
            if (!s.ok()) return s;
          }
          continue;
        }
        auto s = PutChecked(batch, subkey, entry.data);
        if (!s.ok()) return s;
      }
    }

    // 3. Flush dirty Heap secondary index entries
    if constexpr (UseIndex) {
      for (const auto &[item, entry] : index_cache_) {
        if (!entry.dirty) continue;
        std::string subkey = store_detail::MakeIndexSubKey(item);
        if (entry.slot.has_value()) {
          std::string val;
          val.reserve(sizeof(uint32_t));
          store_detail::AppendBigEndian32(&val, *entry.slot);
          auto s = PutChecked(batch, subkey, val);
          if (!s.ok()) return s;
        } else if (entry.exists) {
          auto s = kv_->Delete(batch, subkey);
          if (!s.ok()) return s;
        }
      }
    }

    return rocksdb::Status::OK();
  }

 private:
  /// @brief Per-command Bucket page cache entry (exists distinguishes new vs existing pages).
  struct PageEntry {
    std::string data;
    bool exists = false;
    bool dirty = false;
  };

  /// @brief Per-command per-slot Heap cache entry.
  struct SlotEntry {
    std::string data;
    bool exists = false;
    bool dirty = false;
  };

  /// @brief Per-command secondary index cache entry.
  struct IndexEntry {
    std::optional<uint32_t> slot;
    bool exists = false;
    bool dirty = false;
  };

  /// @brief Per-command Heap-Fixed raw item cache entry.
  struct ItemEntry {
    std::string data;
    bool exists = false;
    bool dirty = false;
  };

  rocksdb::Status PutChecked(typename KV::Batch &batch, const std::string &subkey, const std::string &value) {
    if (value.size() > kMaxSingleRecordBytes) {
      return rocksdb::Status::NotSupported("record exceeds 1 MiB");
    }
    return kv_->Put(batch, subkey, value);
  }

  HeapMetaSlot MakeEmptyMetaSlot() const
      requires kHeapFixed {
    HeapMetaSlot empty;
    empty.tail.assign(hl_.tail_bytes, '\0');
    return empty;
  }

  rocksdb::Status EnsureHeapMetaLoaded()
      requires kHeapFixed {
    if (hl_.tail_bytes == 0) {
      return rocksdb::Status::InvalidArgument("HeapFixedLayout::tail_bytes must be > 0");
    }
    if (meta_loaded_) return rocksdb::Status::OK();
    std::string raw;
    auto s = kv_->Get(hl_.SubKey(0), &raw);
    if (s.IsNotFound()) {
      meta_slots_.clear();
      meta_exists_ = false;
      meta_loaded_ = true;
      return rocksdb::Status::OK();
    }
    if (!s.ok()) return s;
    s = DecodeHeapMeta(raw, hl_.tail_bytes, &meta_slots_);
    if (!s.ok()) return s;
    meta_exists_ = true;
    meta_loaded_ = true;
    return rocksdb::Status::OK();
  }

  static rocksdb::Status NormalizePage(const rocksdb::Status &status,
                                       std::string &&raw,
                                       uint64_t expected_size,
                                       PageEntry *entry) {
    if (!status.ok() && !status.IsNotFound()) return status;
    if (status.IsNotFound()) {
      entry->data.assign(expected_size, '\0');
      entry->exists = false;
      return rocksdb::Status::OK();
    }
    if (raw.size() != expected_size) {
      return rocksdb::Status::Corruption("invalid page size");
    }
    entry->data = std::move(raw);
    entry->exists = true;
    return rocksdb::Status::OK();
  }

  rocksdb::Status LoadPage(uint64_t rec, PageEntry **out_entry) {
    auto it = page_cache_.find(rec);
    if (it != page_cache_.end()) {
      *out_entry = &it->second;
      return rocksdb::Status::OK();
    }
    std::string raw;
    auto s = kv_->Get(bl_.SubKey(rec), &raw);
    PageEntry entry;
    s = NormalizePage(s, std::move(raw), bl_.RecordSize(rec, geo_), &entry);
    if (!s.ok()) return s;
    auto [inserted_it, _] = page_cache_.emplace(rec, std::move(entry));
    *out_entry = &inserted_it->second;
    return rocksdb::Status::OK();
  }

  rocksdb::Status LoadSlot(uint32_t slot, SlotEntry **out_entry) {
    auto it = slot_cache_.find(slot);
    if (it != slot_cache_.end()) {
      *out_entry = &it->second;
      return rocksdb::Status::OK();
    }
    std::string raw;
    auto s = kv_->Get(hl_.SubKey(hl_.RecordOf(slot)), &raw);
    if (!s.ok() && !s.IsNotFound()) return s;
    SlotEntry entry;
    if (s.ok()) {
      entry.data = std::move(raw);
      entry.exists = true;
    }
    auto [inserted_it, _] = slot_cache_.emplace(slot, std::move(entry));
    *out_entry = &inserted_it->second;
    return rocksdb::Status::OK();
  }

  /// @brief Heap-Blob format: [uint32_t num_slots] + num_slots * ([uint32_t len] + bytes).
  static std::string EncodeHeapBlob(const std::vector<std::string> &slots) {
    size_t total = sizeof(uint32_t);
    for (const auto &s : slots) total += sizeof(uint32_t) + s.size();
    std::string out;
    out.reserve(total);
    store_detail::AppendBigEndian32(&out, static_cast<uint32_t>(slots.size()));
    for (const auto &s : slots) {
      store_detail::AppendBigEndian32(&out, static_cast<uint32_t>(s.size()));
      out.append(s);
    }
    return out;
  }

  static rocksdb::Status DecodeHeapBlob(const std::string &raw, std::vector<std::string> *slots) {
    slots->clear();
    if (raw.empty()) return rocksdb::Status::OK();
    if (raw.size() < sizeof(uint32_t)) {
      return rocksdb::Status::Corruption("truncated heap blob header");
    }
    uint32_t count = store_detail::DecodeBigEndian32(raw.data());
    size_t pos = sizeof(uint32_t);
    slots->reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
      if (pos + sizeof(uint32_t) > raw.size()) {
        return rocksdb::Status::Corruption("truncated heap blob slot length");
      }
      uint32_t len = store_detail::DecodeBigEndian32(raw.data() + pos);
      pos += sizeof(uint32_t);
      if (pos + len > raw.size()) {
        return rocksdb::Status::Corruption("truncated heap blob slot payload");
      }
      slots->emplace_back(raw.data() + pos, len);
      pos += len;
    }
    if (pos != raw.size()) {
      return rocksdb::Status::Corruption("trailing bytes in heap blob");
    }
    return rocksdb::Status::OK();
  }

  rocksdb::Status EnsureHeapBlobLoaded() {
    if (heap_blob_loaded_) return rocksdb::Status::OK();
    std::string raw;
    auto s = kv_->Get(hl_.SubKey(0), &raw);
    if (s.IsNotFound()) {
      heap_blob_slots_.clear();
      heap_blob_exists_ = false;
      heap_blob_loaded_ = true;
      return rocksdb::Status::OK();
    }
    if (!s.ok()) return s;
    s = DecodeHeapBlob(raw, &heap_blob_slots_);
    if (!s.ok()) return s;
    heap_blob_exists_ = true;
    heap_blob_loaded_ = true;
    return rocksdb::Status::OK();
  }

  KV *kv_;
  Geometry geo_;
  BL bl_;
  HL hl_;
  std::map<uint64_t, PageEntry> page_cache_;
  std::map<uint32_t, SlotEntry> slot_cache_;
  std::map<std::string, IndexEntry> index_cache_;

  bool heap_blob_loaded_ = false;
  bool heap_blob_exists_ = false;
  bool heap_blob_dirty_ = false;
  std::vector<std::string> heap_blob_slots_;

  bool meta_loaded_ = false;
  bool meta_exists_ = false;
  bool meta_dirty_ = false;
  std::vector<HeapMetaSlot> meta_slots_;
  std::map<uint32_t, ItemEntry> item_cache_;
};

}  // namespace topk_sim
