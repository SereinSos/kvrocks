/**
 * @file topk_store.h
 * @brief 包装层 TopKStore<KV, BL, HL, UseIndex> 实现。
 *
 * 职责：将算法层的逻辑读写（cell / slot / index）翻译为底层 KV 记录操作，
 * 并维护单条命令生命周期内的页缓存、槽缓存与二级索引缓存。
 * 包装层不解析指纹、频次或 item 语义。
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

/// @brief 将 32 位无符号整数按大端字节序追加到字符串。
inline void AppendBigEndian32(std::string *dst, uint32_t value) {
  for (int shift = 24; shift >= 0; shift -= 8) {
    dst->push_back(static_cast<char>((value >> shift) & 0xFFU));
  }
}

/// @brief 从 4 字节大端缓冲区解码 32 位无符号整数。
inline uint32_t DecodeBigEndian32(const char *src) {
  uint32_t value = 0;
  for (int i = 0; i < 4; ++i) {
    value = (value << 8) | static_cast<uint8_t>(src[i]);
  }
  return value;
}

/// @brief 构造前缀为 'I' 的二级索引 subkey（'I' + item）。
inline std::string MakeIndexSubKey(std::string_view item) {
  std::string key;
  key.reserve(1 + item.size());
  key.push_back(kIndexSubKeyPrefix);
  key.append(item.data(), item.size());
  return key;
}

}  // namespace store_detail

/**
 * @brief TopK 通用存储包装层（编译期绑定存储布局与索引开关）。
 *
 * @tparam KV 满足 KVBackend 的存储适配器。
 * @tparam BL 满足 CellLayout 的 Bucket 布局策略。
 * @tparam HL 满足 SlotLayout 的 Heap 布局策略。
 * @tparam UseIndex 是否启用 'I' 前缀二级索引（item -> slot_index）；按约束 R2 不得与 HeapBlobLayout 组合。
 *
 * @note 所有写操作必须经 FlushTo(batch) 放入调用方传入的 WriteBatch，不得在包装层直接调用 kv_->Write。
 */
template <KVBackend KV, CellLayout BL, SlotLayout HL, bool UseIndex = false>
class TopKStore {
  static_assert(!(std::same_as<HL, HeapBlobLayout> && UseIndex),
                "R2: Heap-Blob does not combine with Index");
  static_assert(!(std::same_as<HL, HeapFixedLayout> && UseIndex),
                "Heap-Fixed does not combine with Index");

 public:
  /// @brief 供算法层在编译期判断二级索引是否启用的常量标志。
  static constexpr bool kUseIndex = UseIndex;
  /// @brief 供算法层在编译期判断是否为 Heap-Fixed 布局的常量标志。
  static constexpr bool kHeapFixed = std::same_as<HL, HeapFixedLayout>;

  /**
   * @brief 构造单条命令级存储包装实例，命令结束时随析构释放全部命令级缓存。
   * @param kv 外部持有的 KV 适配器指针（生命周期长于本对象）。
   * @param geo 计数数组几何参数。
   * @param bl Bucket 布局策略实例。
   * @param hl Heap 布局策略实例。
   */
  TopKStore(KV *kv, Geometry geo, BL bl, HL hl)
      : kv_(kv), geo_(geo), bl_(bl), hl_(hl) {}

  /**
   * @brief 批量预取多个逻辑 bucket 所在的页。
   *
   * 读路径行为与 kvrocks CuckooPageCache::loadPages 一致：
   * - 去重并跳过已缓存页；
   * - 缺失页数为 0 时不发 KV 请求；
   * - 缺失页数为 1 时调用单点 kv_->Get；
   * - 缺失页数 >= 2 时调用 kv_->MultiGet。
   * 说明：写标脏口径与 subkey 长度和 CuckooPageCache 存在已知差异，见 WriteCell 与 cc/cf_calibration.h。
   *
   * @param cells 预先算出的候选 bucket 编号列表。
   * @return 读取状态；若已存在页长度与 RecordSize 不符，返回 Status::Corruption。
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
   * @brief 读取单个定长 bucket 的原始字节。
   * @param cell 逻辑 bucket 编号。
   * @param[out] out 调用方缓冲区，大小须至少为 geo_.cell_bytes。
   * @return 命中页缓存直接拷贝；未命中时退化为单条 kv_->Get（如 CC 踢出链，R10）。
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
   * @brief 写入单个定长 bucket 的原始字节。
   * @param cell 逻辑 bucket 编号。
   * @param in 源字节缓冲区，大小须为 geo_.cell_bytes。
   * @return 写入状态；仅当目标字节确实发生变化时才将对应页标脏（与 kvrocks
   *         CuckooPageCache::setBucketRefSlot 无条件标脏不同：写入与原值相同时本实现不标脏、不产生冗余 Put）。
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
   * @brief 读取指定槽位的变长字节。
   *
   * - HeapBlobLayout：首次调用时 1 次 kv_->Get 读入整块记录并解码到内存槽数组，后续槽读全部命中缓存；
   * - HeapSlotLayout / 其他逐槽布局：按槽号点查并缓存在 slot_cache_ 中。
   *
   * @param slot 槽位下标。
   * @param[out] out 输出槽位原始编码字节；缺记录时返回空串。
   * @return 读取状态；若 Heap-Blob 序列化格式损坏，返回 Status::Corruption。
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
   * @brief 写入指定槽位的变长字节，仅在内容变化时标脏。
   * @param slot 槽位下标。
   * @param in 编码后的槽位字节切片；空切片表示清空该槽。
   * @return 写入状态。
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
   * @brief 读取 HeapMeta 中的单个定长槽（仅 Heap-Fixed 可用）。
   *
   * 每条命令首次调用时执行 1 次 kv_->Get 读入整条 'H' 记录，后续读取命中内存缓存。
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

  /// @brief 返回已加载 HeapMeta 的当前槽数（仅 Heap-Fixed 可用，不发 KV 请求）。
  uint32_t NumMetaSlots() const
      requires kHeapFixed {
    return static_cast<uint32_t>(meta_slots_.size());
  }

  /**
   * @brief 读取指定槽对应的 item 原文（仅 Heap-Fixed 可用）。
   *
   * 每个 item_index 每条命令最多发 1 次 kv_->Get 读 'V' 记录；空槽返回空串。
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
   * @brief 批量读取全部有元素槽的 item 原文，供 LIST 使用（仅 Heap-Fixed 可用）。
   *
   * 输出 vector 按槽位下标对齐（长度等于 NumMetaSlots()，空槽为空串）；
   * 未命中的 item_index 合并为 1 次 kv_->MultiGet。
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
   * @brief 仅修改指定已有槽的定长 tail 字段，字节变化时标脏 HeapMeta（仅 Heap-Fixed 可用）。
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
   * @brief 写入新元素或替换槽位：更新 HeapMeta 槽并标记对应 'V' 记录为脏（仅 Heap-Fixed 可用）。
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
   * @brief 交换 HeapMeta 中的两个槽位（item_index 随槽移动，不读写 'V' 记录；仅 Heap-Fixed 可用）。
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
   * @brief 清空指定槽位（仅将 present 置 0，保留 'V' 记录；仅 Heap-Fixed 可用）。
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
   * @brief 通过二级索引点查 item 对应的槽位下标（仅 UseIndex == true 时可用）。
   * @param item 待查询的元素原文。
   * @param[out] slot 命中时写入槽位下标，未命中时置为 std::nullopt。
   * @return 查询状态；若索引 value 长度不等于 4 字节，返回 Status::Corruption。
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
   * @brief 写入或更新二级索引映射（仅 UseIndex == true 时可用）。
   * @param item 元素原文。
   * @param slot 新的槽位下标。
   * @return 写入缓存的状态。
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
   * @brief 删除已挤出榜单元素的二级索引记录（仅 UseIndex == true 时可用）。
   * @param item 被挤出的元素原文。
   * @return 标记删除的状态。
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
    // 未读入缓存但需要删除时，标记 exists=true 以确保 FlushTo 发出 Delete。
    index_cache_.emplace(std::move(key), IndexEntry{std::nullopt, /*exists=*/true, /*dirty=*/true});
    return rocksdb::Status::OK();
  }

  /**
   * @brief 将本条命令期间产生的所有脏页、脏槽与脏索引写入调用方提供的 WriteBatch。
   *
   * 语义：
   * - Bucket 脏页：落盘规则与 kvrocks CuckooPageCache::WriteBackDirtyPages 一致（新全 0 不写，已有全 0 改 Delete）；
   *   但标脏条件仅在字节变化时触发（见 WriteCell），且 subkey 长 9 B（CF 为 6 B），详见 cc/cf_calibration.h；
   * - Heap 脏记录：Heap-Blob 整体序列化写回（全空且已存在则 Delete）；Heap-Slot 逐脏槽写回（空且已存在则 Delete）；
   * - Index 脏记录（仅 UseIndex == true）：有值 Put 4 B 大端下标，无值且已存在则 Delete。
   *
   * @param[in,out] batch 调用方创建的原子写入批次。
   * @return 写入批次的状态。
   */
  rocksdb::Status FlushTo(typename KV::Batch &batch) {
    // 1. 提交 Bucket 脏页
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

    // 2. 提交 Heap 脏记录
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

    // 3. 提交 Heap 二级索引脏记录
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
  /// @brief 命令级 Bucket 页缓存条目，exists 用于区分新页与已有页（F22、F25）。
  struct PageEntry {
    std::string data;
    bool exists = false;
    bool dirty = false;
  };

  /// @brief 命令级逐槽 Heap 缓存条目。
  struct SlotEntry {
    std::string data;
    bool exists = false;
    bool dirty = false;
  };

  /// @brief 命令级二级索引缓存条目。
  struct IndexEntry {
    std::optional<uint32_t> slot;
    bool exists = false;
    bool dirty = false;
  };

  /// @brief 命令级 Heap-Fixed item 原文缓存条目。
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

  /// @brief Heap-Blob 序列化格式：[uint32_t num_slots] + num_slots × ([uint32_t len] + bytes)。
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
