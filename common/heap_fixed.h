/**
 * @file heap_fixed.h
 * @brief Heap-Fixed 布局的 HeapMeta 格式定义、编解码与 64 bit 元素指纹函数。
 *
 * 格式规范（全部大端）：
 * - HeapMeta = [槽数: 4 B][槽 × 槽数]
 * - 单槽     = [present: 1 B][fp: 8 B][tail: T B][item_index: 4 B]
 *
 * 本文件仅定义存储格式与独立指纹函数，不依赖具体 Top-K 算法。
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "common/rocksdb_stub.h"

namespace topk_sim {

/// @brief HeapMeta 单槽除 tail 外的定长字节数（1 B present + 8 B fp + 4 B item_index）。
inline constexpr size_t kHeapMetaSlotFixedBytes = 1 + sizeof(uint64_t) + sizeof(uint32_t);

/// @brief HeapItemFingerprint 使用的独立固定 64 bit 种子（与 CC/HK 计数层哈希种子无关）。
inline constexpr uint64_t kHeapItemFingerprintSeed = 0x243F6A8885A308D3ULL;

/**
 * @brief HeapMeta 中的单个定长槽位。
 */
struct HeapMetaSlot {
  bool present = false;    ///< 1 表示有元素，0 表示空槽。
  uint64_t fp = 0;         ///< item 原文的 64 bit 指纹。
  std::string tail;        ///< 算法定长字段（CC 为 8 B，HK 为 4 B）。
  uint32_t item_index = 0; ///< 对应 'V' 记录的 item_index。

  bool operator==(const HeapMetaSlot &) const = default;
};

namespace heap_fixed_detail {

inline void AppendBE32(std::string *dst, uint32_t value) {
  for (int shift = 24; shift >= 0; shift -= 8) {
    dst->push_back(static_cast<char>((value >> shift) & 0xFFU));
  }
}

inline void AppendBE64(std::string *dst, uint64_t value) {
  for (int shift = 56; shift >= 0; shift -= 8) {
    dst->push_back(static_cast<char>((value >> shift) & 0xFFU));
  }
}

inline uint32_t DecodeBE32(const char *src) {
  uint32_t value = 0;
  for (int i = 0; i < 4; ++i) {
    value = (value << 8) | static_cast<uint8_t>(src[i]);
  }
  return value;
}

inline uint64_t DecodeBE64(const char *src) {
  uint64_t value = 0;
  for (int i = 0; i < 8; ++i) {
    value = (value << 8) | static_cast<uint8_t>(src[i]);
  }
  return value;
}

/**
 * @brief 端序无关的 64 位 MurmurHash2，使用 64 位种子（与 cc_detail::HllMurMurHash64A 同算法，种子不同）。
 */
inline uint64_t MurmurHash64A(const void *key, size_t len, uint64_t seed) {
  constexpr uint64_t m = 0xc6a4a7935bd1e995ULL;
  constexpr int r = 47;
  uint64_t h = seed ^ (static_cast<uint64_t>(len) * m);
  if (len == 0) {
    h ^= h >> r;
    h *= m;
    h ^= h >> r;
    return h;
  }

  const auto *data = static_cast<const uint8_t *>(key);
  const uint8_t *end = data + (len - (len & 7U));

  while (data != end) {
    uint64_t k = static_cast<uint64_t>(data[0]) |
                 (static_cast<uint64_t>(data[1]) << 8) |
                 (static_cast<uint64_t>(data[2]) << 16) |
                 (static_cast<uint64_t>(data[3]) << 24) |
                 (static_cast<uint64_t>(data[4]) << 32) |
                 (static_cast<uint64_t>(data[5]) << 40) |
                 (static_cast<uint64_t>(data[6]) << 48) |
                 (static_cast<uint64_t>(data[7]) << 56);
    k *= m;
    k ^= k >> r;
    k *= m;
    h ^= k;
    h *= m;
    data += 8;
  }

  switch (len & 7U) {
    case 7:
      h ^= static_cast<uint64_t>(data[6]) << 48;
      [[fallthrough]];
    case 6:
      h ^= static_cast<uint64_t>(data[5]) << 40;
      [[fallthrough]];
    case 5:
      h ^= static_cast<uint64_t>(data[4]) << 32;
      [[fallthrough]];
    case 4:
      h ^= static_cast<uint64_t>(data[3]) << 24;
      [[fallthrough]];
    case 3:
      h ^= static_cast<uint64_t>(data[2]) << 16;
      [[fallthrough]];
    case 2:
      h ^= static_cast<uint64_t>(data[1]) << 8;
      [[fallthrough]];
    case 1:
      h ^= static_cast<uint64_t>(data[0]);
      h *= m;
      break;
    default:
      break;
  }

  h ^= h >> r;
  h *= m;
  h ^= h >> r;
  return h;
}

}  // namespace heap_fixed_detail

/**
 * @brief 计算 item 原文的 64 bit 指纹（CC 与 HK 共用，使用独立固定种子）。
 */
inline uint64_t HeapItemFingerprint(rocksdb::Slice item) {
  return heap_fixed_detail::MurmurHash64A(item.data(), item.size(), kHeapItemFingerprintSeed);
}

/**
 * @brief 将 HeapMeta 槽数组编码为二进制字节串。
 *
 * 所有槽（含空槽）的 tail 长度均必须等于 tail_bytes；长度不符时返回 Status::Corruption。
 */
inline rocksdb::Status EncodeHeapMeta(const std::vector<HeapMetaSlot> &slots,
                                      uint32_t tail_bytes,
                                      std::string *out) {
  if (out == nullptr) {
    return rocksdb::Status::InvalidArgument("null output buffer for EncodeHeapMeta");
  }
  if (slots.size() > std::numeric_limits<uint32_t>::max()) {
    return rocksdb::Status::InvalidArgument("heap meta slot count exceeds uint32_t");
  }
  const uint64_t slot_bytes = kHeapMetaSlotFixedBytes + static_cast<uint64_t>(tail_bytes);
  std::string buf;
  buf.reserve(sizeof(uint32_t) + slots.size() * slot_bytes);
  heap_fixed_detail::AppendBE32(&buf, static_cast<uint32_t>(slots.size()));

  for (const auto &slot : slots) {
    if (slot.tail.size() != tail_bytes) {
      return rocksdb::Status::Corruption("heap meta slot tail length mismatch");
    }

    buf.push_back(slot.present ? static_cast<char>(1) : static_cast<char>(0));
    heap_fixed_detail::AppendBE64(&buf, slot.fp);
    buf.append(slot.tail);
    heap_fixed_detail::AppendBE32(&buf, slot.item_index);
  }

  *out = std::move(buf);
  return rocksdb::Status::OK();
}

/**
 * @brief 将二进制字节串解码为 HeapMeta 槽数组。
 *
 * 字节串被截断、存在多余字节或 present 标志非法时返回 Status::Corruption。
 */
inline rocksdb::Status DecodeHeapMeta(rocksdb::Slice raw,
                                      uint32_t tail_bytes,
                                      std::vector<HeapMetaSlot> *slots) {
  if (slots == nullptr) {
    return rocksdb::Status::InvalidArgument("null output vector for DecodeHeapMeta");
  }
  if (raw.size() < sizeof(uint32_t)) {
    return rocksdb::Status::Corruption("truncated heap meta header");
  }

  const uint32_t count = heap_fixed_detail::DecodeBE32(raw.data());
  const uint64_t slot_bytes = kHeapMetaSlotFixedBytes + static_cast<uint64_t>(tail_bytes);
  const uint64_t payload_bytes = raw.size() - sizeof(uint32_t);
  if (payload_bytes % slot_bytes != 0 || payload_bytes / slot_bytes != count) {
    return rocksdb::Status::Corruption("heap meta payload size mismatch");
  }

  std::vector<HeapMetaSlot> decoded;
  decoded.reserve(count);
  const char *p = raw.data() + sizeof(uint32_t);

  for (uint32_t i = 0; i < count; ++i) {
    const uint8_t flag = static_cast<uint8_t>(p[0]);
    if (flag != 0 && flag != 1) {
      return rocksdb::Status::Corruption("invalid heap meta present flag");
    }
    HeapMetaSlot slot;
    slot.present = (flag == 1);
    slot.fp = heap_fixed_detail::DecodeBE64(p + 1);
    slot.tail.assign(p + 1 + sizeof(uint64_t), tail_bytes);
    slot.item_index = heap_fixed_detail::DecodeBE32(p + 1 + sizeof(uint64_t) + tail_bytes);
    decoded.push_back(std::move(slot));
    p += slot_bytes;
  }

  *slots = std::move(decoded);
  return rocksdb::Status::OK();
}

}  // namespace topk_sim
