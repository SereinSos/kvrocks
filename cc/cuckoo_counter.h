/**
 * @file cuckoo_counter.h
 * @brief Cuckoo Counter（CC）算法层实现（论文算法 1–4，8 B Bucket 编码与 (1+ε)k 槽表）。
 *
 * 严格与存储层解耦：不引入任何 RocksDB DB 句柄或 engine::Storage，仅通过模板参数 Store
 * 调用 Prefetch / ReadCell / WriteCell / ReadSlot / WriteSlot（及 Index 接口）。
 */
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "cc/cc_metadata.h"
#include "common/heap_fixed.h"
#include "common/rocksdb_stub.h"

namespace topk_sim {

class Rng;

namespace cc_detail {

inline constexpr uint64_t kFingerprintModulus = 255ULL;
inline constexpr uint64_t kFingerprint12Modulus = 4095ULL;
inline constexpr uint64_t kFingerprint16Modulus = 65535ULL;
inline constexpr uint64_t kAltHashMultiplier = 0x5bd1e995ULL;

/**
 * @brief 与 kvrocks vendor/murmurhash2.h 中 HllMurMurHash64A 逐位一致的 64 位 MurmurHash2（端序无关）。
 */
inline uint64_t HllMurMurHash64A(const void *key, size_t len, uint32_t seed) {
  constexpr uint64_t m = 0xc6a4a7935bd1e995ULL;
  constexpr int r = 47;
  uint64_t h = static_cast<uint64_t>(seed) ^ (static_cast<uint64_t>(len) * m);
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

}  // namespace cc_detail

/// @brief 复用 kvrocks CuckooFilterHelper 规范计算 item 主哈希 h1（seed = 0）。
inline uint64_t CCHashItem(rocksdb::Slice item) {
  return cc_detail::HllMurMurHash64A(item.data(), item.size(), 0);
}

/// @brief 由主哈希生成非 0 的 8 Bit 指纹（取值 1..255，0 保留表示空槽）。
inline uint8_t CCFingerprint(uint64_t h1) {
  return static_cast<uint8_t>(h1 % cc_detail::kFingerprintModulus + 1ULL);
}

/// @brief 由主哈希生成非 0 的 12 Bit 指纹（取值 1..4095，0 保留表示空槽）。
inline uint16_t CCFingerprint12(uint64_t h1) {
  return static_cast<uint16_t>(h1 % cc_detail::kFingerprint12Modulus + 1ULL);
}

/// @brief 由主哈希生成非 0 的 16 Bit 指纹（取值 1..65535，0 保留表示空槽）。
inline uint16_t CCFingerprint16(uint64_t h1) {
  return static_cast<uint16_t>(h1 % cc_detail::kFingerprint16Modulus + 1ULL);
}

/// @brief 按异或部分键布谷鸟哈希计算备用哈希 h2 = h1 ^ (fp * 0x5bd1e995)，支持 8 Bit 与 16 Bit 指纹。
inline uint64_t CCAltHash(uint16_t fp, uint64_t h1) {
  return h1 ^ (static_cast<uint64_t>(fp) * cc_detail::kAltHashMultiplier);
}

/// @brief 在数组长度 w（2 的幂）下计算备用桶下标，满足对合对称性 alt(alt(b, fp), fp) == b。
inline uint32_t CCAltBucketIndex(uint32_t bucket_idx, uint16_t fp, uint32_t w) {
  return static_cast<uint32_t>(CCAltHash(fp, static_cast<uint64_t>(bucket_idx)) % w);
}

/**
 * @brief Bucket 中的单个分层 entry（同时服务 8 Byte / 16 Byte 两种编码）。
 */
struct CCEntry {
  uint16_t fp = 0;     // 内存 2 Byte (16 Bit)，落盘 8 Bit (k8B_4Entries) 或 16 Bit (k16B_3Entries) | 0 表示空槽。
  uint32_t count = 0;  // 内存 4 Byte (32 Bit)，落盘按档位压缩为 4/4/8/16 Bit 或 16/32/32 Bit | 计数值。

  bool Empty() const { return fp == 0; }
  bool operator==(const CCEntry &) const = default;
};

/**
 * @brief Cuckoo Counter 压缩 bucket 的内存视图（k8B_4Entries 用前 4 槽，k16B_3Entries 用前 3 槽）。
 */
struct CCBucket {
  static constexpr size_t kNumEntries = 4;
  static constexpr size_t kEncodedBytes = 8;
  static constexpr std::array<uint32_t, kNumEntries> kMaxCount = {15U, 15U, 255U, 65535U};

  static constexpr size_t k16BNumEntries = 3;
  static constexpr size_t k16BEncodedBytes = 16;
  static constexpr std::array<uint32_t, k16BNumEntries> k16BMaxCount = {
      65535U,
      std::numeric_limits<uint32_t>::max(),
      std::numeric_limits<uint32_t>::max(),
  };
  static constexpr std::array<uint32_t, k16BNumEntries> k16BNarrowMaxCount = {
      255U,
      std::numeric_limits<uint32_t>::max(),
      std::numeric_limits<uint32_t>::max(),
  };
  static constexpr std::array<uint32_t, kNumEntries> k12B4MaxCount = {
      255U,
      255U,
      std::numeric_limits<uint32_t>::max(),
      std::numeric_limits<uint32_t>::max(),
  };
  static constexpr std::array<uint32_t, kNumEntries> k16B4MaxCount = {
      255U,
      255U,
      65535U,
      std::numeric_limits<uint32_t>::max(),
  };
  static constexpr std::array<uint32_t, kNumEntries> k16B4_24MaxCount = {
      255U,
      255U,
      16777215U,
      16777215U,
  };

  std::array<CCEntry, kNumEntries> entries{};  // k8B_4Entries 落盘 8 Byte (64 Bit)；k16B_3Entries 落盘 16 Byte (128 Bit)。

  bool operator==(const CCBucket &) const = default;
};

/**
 * @brief 纯函数：将 CCBucket 编码为 8 Byte 紧凑格式（全空 bucket 编码为全 0）。
 *
 * 字节布局（共 64 Bit）：
 * - byte 0: entry[0].fp (8 Bit)
 * - byte 1: entry[1].fp (8 Bit)
 * - byte 2: entry[0].count (高 4 Bit) | entry[1].count (低 4 Bit)
 * - byte 3: entry[2].fp (8 Bit)
 * - byte 4: entry[2].count (8 Bit)
 * - byte 5: entry[3].fp (8 Bit)
 * - byte 6..7: entry[3].count (16 Bit 大端)
 */
inline void EncodeBucket(const CCBucket &bucket, uint8_t out[CCBucket::kEncodedBytes]) {
  const uint32_t c0 = bucket.entries[0].Empty() ? 0U : std::min(bucket.entries[0].count, CCBucket::kMaxCount[0]);
  const uint32_t c1 = bucket.entries[1].Empty() ? 0U : std::min(bucket.entries[1].count, CCBucket::kMaxCount[1]);
  const uint32_t c2 = bucket.entries[2].Empty() ? 0U : std::min(bucket.entries[2].count, CCBucket::kMaxCount[2]);
  const uint32_t c3 = bucket.entries[3].Empty() ? 0U : std::min(bucket.entries[3].count, CCBucket::kMaxCount[3]);

  out[0] = static_cast<uint8_t>(bucket.entries[0].fp & 0xFFU);
  out[1] = static_cast<uint8_t>(bucket.entries[1].fp & 0xFFU);
  out[2] = static_cast<uint8_t>(((c0 & 0x0FU) << 4) | (c1 & 0x0FU));
  out[3] = static_cast<uint8_t>(bucket.entries[2].fp & 0xFFU);
  out[4] = static_cast<uint8_t>(c2 & 0xFFU);
  out[5] = static_cast<uint8_t>(bucket.entries[3].fp & 0xFFU);
  out[6] = static_cast<uint8_t>((c3 >> 8) & 0xFFU);
  out[7] = static_cast<uint8_t>(c3 & 0xFFU);
}

/**
 * @brief 纯函数：从 8 Byte 紧凑格式解码 CCBucket。
 */
inline CCBucket DecodeBucket(const uint8_t in[CCBucket::kEncodedBytes]) {
  CCBucket bucket;
  bucket.entries[0].fp = in[0];
  bucket.entries[0].count = (in[0] == 0) ? 0U : static_cast<uint32_t>((in[2] >> 4) & 0x0FU);
  bucket.entries[1].fp = in[1];
  bucket.entries[1].count = (in[1] == 0) ? 0U : static_cast<uint32_t>(in[2] & 0x0FU);
  bucket.entries[2].fp = in[3];
  bucket.entries[2].count = (in[3] == 0) ? 0U : static_cast<uint32_t>(in[4]);
  bucket.entries[3].fp = in[5];
  bucket.entries[3].count =
      (in[5] == 0) ? 0U : static_cast<uint32_t>((static_cast<uint32_t>(in[6]) << 8) | in[7]);
  return bucket;
}

/**
 * @brief 纯函数：将 CCBucket 编码为 16 Byte 格式（方案 B：16 Bit 指纹 × 3 + 16/32/32 Bit 计数，大端）。
 *
 * 字节布局（共 128 Bit）：
 * - byte 0..1:   entry[0].fp (16 Bit)
 * - byte 2..3:   entry[0].count (16 Bit)
 * - byte 4..5:   entry[1].fp (16 Bit)
 * - byte 6..9:   entry[1].count (32 Bit)
 * - byte 10..11: entry[2].fp (16 Bit)
 * - byte 12..15: entry[2].count (32 Bit)
 */
inline void EncodeBucket16(const CCBucket &bucket, uint8_t out[CCBucket::k16BEncodedBytes]) {
  const uint16_t fp0 = bucket.entries[0].fp;
  const uint32_t c0 = bucket.entries[0].Empty() ? 0U : std::min(bucket.entries[0].count, CCBucket::k16BMaxCount[0]);
  const uint16_t fp1 = bucket.entries[1].fp;
  const uint32_t c1 = bucket.entries[1].Empty() ? 0U : bucket.entries[1].count;
  const uint16_t fp2 = bucket.entries[2].fp;
  const uint32_t c2 = bucket.entries[2].Empty() ? 0U : bucket.entries[2].count;

  out[0] = static_cast<uint8_t>((fp0 >> 8) & 0xFFU);
  out[1] = static_cast<uint8_t>(fp0 & 0xFFU);
  out[2] = static_cast<uint8_t>((c0 >> 8) & 0xFFU);
  out[3] = static_cast<uint8_t>(c0 & 0xFFU);

  out[4] = static_cast<uint8_t>((fp1 >> 8) & 0xFFU);
  out[5] = static_cast<uint8_t>(fp1 & 0xFFU);
  out[6] = static_cast<uint8_t>((c1 >> 24) & 0xFFU);
  out[7] = static_cast<uint8_t>((c1 >> 16) & 0xFFU);
  out[8] = static_cast<uint8_t>((c1 >> 8) & 0xFFU);
  out[9] = static_cast<uint8_t>(c1 & 0xFFU);

  out[10] = static_cast<uint8_t>((fp2 >> 8) & 0xFFU);
  out[11] = static_cast<uint8_t>(fp2 & 0xFFU);
  out[12] = static_cast<uint8_t>((c2 >> 24) & 0xFFU);
  out[13] = static_cast<uint8_t>((c2 >> 16) & 0xFFU);
  out[14] = static_cast<uint8_t>((c2 >> 8) & 0xFFU);
  out[15] = static_cast<uint8_t>(c2 & 0xFFU);
}

/**
 * @brief 纯函数：从 16 Byte 格式（方案 B）解码 CCBucket。
 */
inline CCBucket DecodeBucket16(const uint8_t in[CCBucket::k16BEncodedBytes]) {
  CCBucket bucket;
  auto u16 = [](uint8_t hi, uint8_t lo) -> uint16_t {
    return static_cast<uint16_t>((static_cast<uint16_t>(hi) << 8) | lo);
  };
  auto u32 = [](uint8_t b0, uint8_t b1, uint8_t b2, uint8_t b3) -> uint32_t {
    return (static_cast<uint32_t>(b0) << 24) |
           (static_cast<uint32_t>(b1) << 16) |
           (static_cast<uint32_t>(b2) << 8) |
           static_cast<uint32_t>(b3);
  };

  bucket.entries[0].fp = u16(in[0], in[1]);
  bucket.entries[0].count = bucket.entries[0].Empty() ? 0U : static_cast<uint32_t>(u16(in[2], in[3]));
  bucket.entries[1].fp = u16(in[4], in[5]);
  bucket.entries[1].count = bucket.entries[1].Empty() ? 0U : u32(in[6], in[7], in[8], in[9]);
  bucket.entries[2].fp = u16(in[10], in[11]);
  bucket.entries[2].count = bucket.entries[2].Empty() ? 0U : u32(in[12], in[13], in[14], in[15]);
  return bucket;
}

/**
 * @brief 纯函数：将 CCBucket 编码为 16 Byte 窄低档格式（16 Bit 指纹 × 3 + 8/32/32 Bit 计数 + 1 Byte 保留，大端）。
 *
 * 字节布局（共 128 Bit）：
 * - byte 0..1:   entry[0].fp (16 Bit)
 * - byte 2:      entry[0].count (8 Bit, 上限 255)
 * - byte 3:      reserved (0)
 * - byte 4..5:   entry[1].fp (16 Bit)
 * - byte 6..9:   entry[1].count (32 Bit)
 * - byte 10..11: entry[2].fp (16 Bit)
 * - byte 12..15: entry[2].count (32 Bit)
 */
inline void EncodeBucket16Narrow(const CCBucket &bucket, uint8_t out[CCBucket::k16BEncodedBytes]) {
  const uint16_t fp0 = bucket.entries[0].fp;
  const uint32_t c0 = bucket.entries[0].Empty() ? 0U : std::min(bucket.entries[0].count, CCBucket::k16BNarrowMaxCount[0]);
  const uint16_t fp1 = bucket.entries[1].fp;
  const uint32_t c1 = bucket.entries[1].Empty() ? 0U : bucket.entries[1].count;
  const uint16_t fp2 = bucket.entries[2].fp;
  const uint32_t c2 = bucket.entries[2].Empty() ? 0U : bucket.entries[2].count;

  out[0] = static_cast<uint8_t>((fp0 >> 8) & 0xFFU);
  out[1] = static_cast<uint8_t>(fp0 & 0xFFU);
  out[2] = static_cast<uint8_t>(c0 & 0xFFU);
  out[3] = 0U;

  out[4] = static_cast<uint8_t>((fp1 >> 8) & 0xFFU);
  out[5] = static_cast<uint8_t>(fp1 & 0xFFU);
  out[6] = static_cast<uint8_t>((c1 >> 24) & 0xFFU);
  out[7] = static_cast<uint8_t>((c1 >> 16) & 0xFFU);
  out[8] = static_cast<uint8_t>((c1 >> 8) & 0xFFU);
  out[9] = static_cast<uint8_t>(c1 & 0xFFU);

  out[10] = static_cast<uint8_t>((fp2 >> 8) & 0xFFU);
  out[11] = static_cast<uint8_t>(fp2 & 0xFFU);
  out[12] = static_cast<uint8_t>((c2 >> 24) & 0xFFU);
  out[13] = static_cast<uint8_t>((c2 >> 16) & 0xFFU);
  out[14] = static_cast<uint8_t>((c2 >> 8) & 0xFFU);
  out[15] = static_cast<uint8_t>(c2 & 0xFFU);
}

/**
 * @brief 纯函数：从 16 Byte 窄低档格式解码 CCBucket。
 */
inline CCBucket DecodeBucket16Narrow(const uint8_t in[CCBucket::k16BEncodedBytes]) {
  CCBucket bucket;
  auto u16 = [](uint8_t hi, uint8_t lo) -> uint16_t {
    return static_cast<uint16_t>((static_cast<uint16_t>(hi) << 8) | lo);
  };
  auto u32 = [](uint8_t b0, uint8_t b1, uint8_t b2, uint8_t b3) -> uint32_t {
    return (static_cast<uint32_t>(b0) << 24) |
           (static_cast<uint32_t>(b1) << 16) |
           (static_cast<uint32_t>(b2) << 8) |
           static_cast<uint32_t>(b3);
  };

  bucket.entries[0].fp = u16(in[0], in[1]);
  bucket.entries[0].count = bucket.entries[0].Empty() ? 0U : static_cast<uint32_t>(in[2]);
  bucket.entries[1].fp = u16(in[4], in[5]);
  bucket.entries[1].count = bucket.entries[1].Empty() ? 0U : u32(in[6], in[7], in[8], in[9]);
  bucket.entries[2].fp = u16(in[10], in[11]);
  bucket.entries[2].count = bucket.entries[2].Empty() ? 0U : u32(in[12], in[13], in[14], in[15]);
  return bucket;
}

/**
 * @brief 纯函数：将 CCBucket 编码为 16 Byte 12 Bit 4 槽格式（12 Bit 指纹 × 4 + 8/8/32/32 Bit 计数，零浪费）。
 *
 * 字节布局（共 128 Bit）：
 * - byte 0..2:   entry[0].fp (12 Bit) | entry[1].fp (12 Bit)
 * - byte 3..5:   entry[2].fp (12 Bit) | entry[3].fp (12 Bit)
 * - byte 6:      entry[0].count (8 Bit, 上限 255)
 * - byte 7:      entry[1].count (8 Bit, 上限 255)
 * - byte 8..11:  entry[2].count (32 Bit 大端)
 * - byte 12..15: entry[3].count (32 Bit 大端)
 */
inline void EncodeBucket12b4(const CCBucket &bucket, uint8_t out[CCBucket::k16BEncodedBytes]) {
  const uint16_t fp0 = static_cast<uint16_t>(bucket.entries[0].fp & 0x0FFFU);
  const uint16_t fp1 = static_cast<uint16_t>(bucket.entries[1].fp & 0x0FFFU);
  const uint16_t fp2 = static_cast<uint16_t>(bucket.entries[2].fp & 0x0FFFU);
  const uint16_t fp3 = static_cast<uint16_t>(bucket.entries[3].fp & 0x0FFFU);

  const uint32_t c0 = bucket.entries[0].Empty() ? 0U : std::min(bucket.entries[0].count, CCBucket::k12B4MaxCount[0]);
  const uint32_t c1 = bucket.entries[1].Empty() ? 0U : std::min(bucket.entries[1].count, CCBucket::k12B4MaxCount[1]);
  const uint32_t c2 = bucket.entries[2].Empty() ? 0U : bucket.entries[2].count;
  const uint32_t c3 = bucket.entries[3].Empty() ? 0U : bucket.entries[3].count;

  out[0] = static_cast<uint8_t>((fp0 >> 4) & 0xFFU);
  out[1] = static_cast<uint8_t>(((fp0 & 0x0FU) << 4) | ((fp1 >> 8) & 0x0FU));
  out[2] = static_cast<uint8_t>(fp1 & 0xFFU);

  out[3] = static_cast<uint8_t>((fp2 >> 4) & 0xFFU);
  out[4] = static_cast<uint8_t>(((fp2 & 0x0FU) << 4) | ((fp3 >> 8) & 0x0FU));
  out[5] = static_cast<uint8_t>(fp3 & 0xFFU);

  out[6] = static_cast<uint8_t>(c0 & 0xFFU);
  out[7] = static_cast<uint8_t>(c1 & 0xFFU);

  out[8] = static_cast<uint8_t>((c2 >> 24) & 0xFFU);
  out[9] = static_cast<uint8_t>((c2 >> 16) & 0xFFU);
  out[10] = static_cast<uint8_t>((c2 >> 8) & 0xFFU);
  out[11] = static_cast<uint8_t>(c2 & 0xFFU);

  out[12] = static_cast<uint8_t>((c3 >> 24) & 0xFFU);
  out[13] = static_cast<uint8_t>((c3 >> 16) & 0xFFU);
  out[14] = static_cast<uint8_t>((c3 >> 8) & 0xFFU);
  out[15] = static_cast<uint8_t>(c3 & 0xFFU);
}

/**
 * @brief 纯函数：从 16 Byte 12 Bit 4 槽格式解码 CCBucket。
 */
inline CCBucket DecodeBucket12b4(const uint8_t in[CCBucket::k16BEncodedBytes]) {
  CCBucket bucket;
  auto u32 = [](uint8_t b0, uint8_t b1, uint8_t b2, uint8_t b3) -> uint32_t {
    return (static_cast<uint32_t>(b0) << 24) |
           (static_cast<uint32_t>(b1) << 16) |
           (static_cast<uint32_t>(b2) << 8) |
           static_cast<uint32_t>(b3);
  };

  bucket.entries[0].fp = static_cast<uint16_t>((static_cast<uint16_t>(in[0]) << 4) | ((in[1] >> 4) & 0x0FU));
  bucket.entries[1].fp = static_cast<uint16_t>((static_cast<uint16_t>(in[1] & 0x0FU) << 8) | in[2]);
  bucket.entries[2].fp = static_cast<uint16_t>((static_cast<uint16_t>(in[3]) << 4) | ((in[4] >> 4) & 0x0FU));
  bucket.entries[3].fp = static_cast<uint16_t>((static_cast<uint16_t>(in[4] & 0x0FU) << 8) | in[5]);

  bucket.entries[0].count = bucket.entries[0].Empty() ? 0U : static_cast<uint32_t>(in[6]);
  bucket.entries[1].count = bucket.entries[1].Empty() ? 0U : static_cast<uint32_t>(in[7]);
  bucket.entries[2].count = bucket.entries[2].Empty() ? 0U : u32(in[8], in[9], in[10], in[11]);
  bucket.entries[3].count = bucket.entries[3].Empty() ? 0U : u32(in[12], in[13], in[14], in[15]);
  return bucket;
}

/**
 * @brief 纯函数：将 CCBucket 编码为 16 Byte 整字节 4 槽格式（16 Bit 指纹 × 4 + 8/8/16/32 Bit 计数，大端）。
 *
 * 字节布局（共 128 Bit，全 1/2/4 字节自然对齐）：
 * - byte 0..1:   entry[0].fp (16 Bit BE)
 * - byte 2..3:   entry[1].fp (16 Bit BE)
 * - byte 4..5:   entry[2].fp (16 Bit BE)
 * - byte 6..7:   entry[3].fp (16 Bit BE)
 * - byte 8:      entry[0].count (8 Bit, 上限 255)
 * - byte 9:      entry[1].count (8 Bit, 上限 255)
 * - byte 10..11: entry[2].count (16 Bit BE, 上限 65535)
 * - byte 12..15: entry[3].count (32 Bit BE)
 */
inline void EncodeBucket16b4(const CCBucket &bucket, uint8_t out[CCBucket::k16BEncodedBytes]) {
  const uint16_t fp0 = bucket.entries[0].fp;
  const uint16_t fp1 = bucket.entries[1].fp;
  const uint16_t fp2 = bucket.entries[2].fp;
  const uint16_t fp3 = bucket.entries[3].fp;

  const uint32_t c0 = bucket.entries[0].Empty() ? 0U : std::min(bucket.entries[0].count, CCBucket::k16B4MaxCount[0]);
  const uint32_t c1 = bucket.entries[1].Empty() ? 0U : std::min(bucket.entries[1].count, CCBucket::k16B4MaxCount[1]);
  const uint32_t c2 = bucket.entries[2].Empty() ? 0U : std::min(bucket.entries[2].count, CCBucket::k16B4MaxCount[2]);
  const uint32_t c3 = bucket.entries[3].Empty() ? 0U : std::min(bucket.entries[3].count, CCBucket::k16B4MaxCount[3]);

  out[0] = static_cast<uint8_t>((fp0 >> 8) & 0xFFU);
  out[1] = static_cast<uint8_t>(fp0 & 0xFFU);
  out[2] = static_cast<uint8_t>((fp1 >> 8) & 0xFFU);
  out[3] = static_cast<uint8_t>(fp1 & 0xFFU);
  out[4] = static_cast<uint8_t>((fp2 >> 8) & 0xFFU);
  out[5] = static_cast<uint8_t>(fp2 & 0xFFU);
  out[6] = static_cast<uint8_t>((fp3 >> 8) & 0xFFU);
  out[7] = static_cast<uint8_t>(fp3 & 0xFFU);

  out[8] = static_cast<uint8_t>(c0 & 0xFFU);
  out[9] = static_cast<uint8_t>(c1 & 0xFFU);

  out[10] = static_cast<uint8_t>((c2 >> 8) & 0xFFU);
  out[11] = static_cast<uint8_t>(c2 & 0xFFU);

  out[12] = static_cast<uint8_t>((c3 >> 24) & 0xFFU);
  out[13] = static_cast<uint8_t>((c3 >> 16) & 0xFFU);
  out[14] = static_cast<uint8_t>((c3 >> 8) & 0xFFU);
  out[15] = static_cast<uint8_t>(c3 & 0xFFU);
}

/**
 * @brief 纯函数：从 16 Byte 整字节 4 槽格式（16b4）解码 CCBucket。
 */
inline CCBucket DecodeBucket16b4(const uint8_t in[CCBucket::k16BEncodedBytes]) {
  CCBucket bucket;
  auto u16 = [](uint8_t hi, uint8_t lo) -> uint16_t {
    return static_cast<uint16_t>((static_cast<uint16_t>(hi) << 8) | lo);
  };
  auto u32 = [](uint8_t b0, uint8_t b1, uint8_t b2, uint8_t b3) -> uint32_t {
    return (static_cast<uint32_t>(b0) << 24) |
           (static_cast<uint32_t>(b1) << 16) |
           (static_cast<uint32_t>(b2) << 8) |
           static_cast<uint32_t>(b3);
  };

  bucket.entries[0].fp = u16(in[0], in[1]);
  bucket.entries[1].fp = u16(in[2], in[3]);
  bucket.entries[2].fp = u16(in[4], in[5]);
  bucket.entries[3].fp = u16(in[6], in[7]);

  bucket.entries[0].count = bucket.entries[0].Empty() ? 0U : static_cast<uint32_t>(in[8]);
  bucket.entries[1].count = bucket.entries[1].Empty() ? 0U : static_cast<uint32_t>(in[9]);
  bucket.entries[2].count = bucket.entries[2].Empty() ? 0U : static_cast<uint32_t>(u16(in[10], in[11]));
  bucket.entries[3].count = bucket.entries[3].Empty() ? 0U : u32(in[12], in[13], in[14], in[15]);
  return bucket;
}

/**
 * @brief 纯函数：将 CCBucket 编码为 16 Byte 双 24 Bit 4 槽格式（16 Bit 指纹 × 4 + 8/8/24/24 Bit 计数，大端）。
 *
 * 字节布局（共 128 Bit，全整字节）：
 * - byte 0..1:   entry[0].fp (16 Bit BE)
 * - byte 2..3:   entry[1].fp (16 Bit BE)
 * - byte 4..5:   entry[2].fp (16 Bit BE)
 * - byte 6..7:   entry[3].fp (16 Bit BE)
 * - byte 8:      entry[0].count (8 Bit, 上限 255)
 * - byte 9:      entry[1].count (8 Bit, 上限 255)
 * - byte 10..12: entry[2].count (24 Bit 3B BE, 上限 16777215)
 * - byte 13..15: entry[3].count (24 Bit 3B BE, 上限 16777215)
 */
inline void EncodeBucket16b4_24(const CCBucket &bucket, uint8_t out[CCBucket::k16BEncodedBytes]) {
  const uint16_t fp0 = bucket.entries[0].fp;
  const uint16_t fp1 = bucket.entries[1].fp;
  const uint16_t fp2 = bucket.entries[2].fp;
  const uint16_t fp3 = bucket.entries[3].fp;

  const uint32_t c0 = bucket.entries[0].Empty() ? 0U : std::min(bucket.entries[0].count, CCBucket::k16B4_24MaxCount[0]);
  const uint32_t c1 = bucket.entries[1].Empty() ? 0U : std::min(bucket.entries[1].count, CCBucket::k16B4_24MaxCount[1]);
  const uint32_t c2 = bucket.entries[2].Empty() ? 0U : std::min(bucket.entries[2].count, CCBucket::k16B4_24MaxCount[2]);
  const uint32_t c3 = bucket.entries[3].Empty() ? 0U : std::min(bucket.entries[3].count, CCBucket::k16B4_24MaxCount[3]);

  out[0] = static_cast<uint8_t>((fp0 >> 8) & 0xFFU);
  out[1] = static_cast<uint8_t>(fp0 & 0xFFU);
  out[2] = static_cast<uint8_t>((fp1 >> 8) & 0xFFU);
  out[3] = static_cast<uint8_t>(fp1 & 0xFFU);
  out[4] = static_cast<uint8_t>((fp2 >> 8) & 0xFFU);
  out[5] = static_cast<uint8_t>(fp2 & 0xFFU);
  out[6] = static_cast<uint8_t>((fp3 >> 8) & 0xFFU);
  out[7] = static_cast<uint8_t>(fp3 & 0xFFU);

  out[8] = static_cast<uint8_t>(c0 & 0xFFU);
  out[9] = static_cast<uint8_t>(c1 & 0xFFU);

  out[10] = static_cast<uint8_t>((c2 >> 16) & 0xFFU);
  out[11] = static_cast<uint8_t>((c2 >> 8) & 0xFFU);
  out[12] = static_cast<uint8_t>(c2 & 0xFFU);

  out[13] = static_cast<uint8_t>((c3 >> 16) & 0xFFU);
  out[14] = static_cast<uint8_t>((c3 >> 8) & 0xFFU);
  out[15] = static_cast<uint8_t>(c3 & 0xFFU);
}

/**
 * @brief 纯函数：从 16 Byte 双 24 Bit 4 槽格式（16b4-24）解码 CCBucket。
 */
inline CCBucket DecodeBucket16b4_24(const uint8_t in[CCBucket::k16BEncodedBytes]) {
  CCBucket bucket;
  auto u16 = [](uint8_t hi, uint8_t lo) -> uint16_t {
    return static_cast<uint16_t>((static_cast<uint16_t>(hi) << 8) | lo);
  };
  auto u24 = [](uint8_t b0, uint8_t b1, uint8_t b2) -> uint32_t {
    return (static_cast<uint32_t>(b0) << 16) |
           (static_cast<uint32_t>(b1) << 8) |
           static_cast<uint32_t>(b2);
  };

  bucket.entries[0].fp = u16(in[0], in[1]);
  bucket.entries[1].fp = u16(in[2], in[3]);
  bucket.entries[2].fp = u16(in[4], in[5]);
  bucket.entries[3].fp = u16(in[6], in[7]);

  bucket.entries[0].count = bucket.entries[0].Empty() ? 0U : static_cast<uint32_t>(in[8]);
  bucket.entries[1].count = bucket.entries[1].Empty() ? 0U : static_cast<uint32_t>(in[9]);
  bucket.entries[2].count = bucket.entries[2].Empty() ? 0U : u24(in[10], in[11], in[12]);
  bucket.entries[3].count = bucket.entries[3].Empty() ? 0U : u24(in[13], in[14], in[15]);
  return bucket;
}

/**
 * @brief (1+ε)k 无序槽表的单槽内存表示。
 */
struct CCSlot {
  std::string item;    // 落盘 4B item_len + NB item | 元素原文。
  uint32_t f_now = 0;  // 4B (32b, BE) | 当前估算频次。
  uint32_t f_start = 0;  // 4B (32b, BE) | 入榜时的初始估算频次（算法 4 过滤用）。

  bool operator==(const CCSlot &) const = default;
};

/**
 * @brief 单槽变长字节编码：[uint32_t item_len][item][uint32_t f_now][uint32_t f_start]（大端）。
 */
inline std::string EncodeSlot(const CCSlot &slot) {
  std::string out;
  out.reserve(sizeof(uint32_t) * 3 + slot.item.size());
  cc_meta_detail::AppendBigEndian32(&out, static_cast<uint32_t>(slot.item.size()));
  out.append(slot.item);
  cc_meta_detail::AppendBigEndian32(&out, slot.f_now);
  cc_meta_detail::AppendBigEndian32(&out, slot.f_start);
  return out;
}

/// @brief 编码 CC 的 Heap-Fixed 定长 tail（f_now: 4 B + f_start: 4 B，大端）。
inline std::string EncodeCCTail(uint32_t f_now, uint32_t f_start) {
  std::string tail;
  tail.reserve(2 * sizeof(uint32_t));
  cc_meta_detail::AppendBigEndian32(&tail, f_now);
  cc_meta_detail::AppendBigEndian32(&tail, f_start);
  return tail;
}

/// @brief 解码 CC 的 Heap-Fixed 定长 tail（8 B 大端）。
inline rocksdb::Status DecodeCCTail(std::string_view tail, uint32_t *f_now, uint32_t *f_start) {
  if (tail.size() != 2 * sizeof(uint32_t)) {
    return rocksdb::Status::Corruption("invalid CC heap-fixed tail size");
  }
  if (f_now != nullptr) *f_now = cc_meta_detail::DecodeBigEndian32(tail.data());
  if (f_start != nullptr) {
    *f_start = cc_meta_detail::DecodeBigEndian32(tail.data() + sizeof(uint32_t));
  }
  return rocksdb::Status::OK();
}

/**
 * @brief 从单槽变长字节解码 CCSlot；格式损坏返回 Status::Corruption。
 */
inline rocksdb::Status DecodeSlot(std::string_view raw, CCSlot *out) {
  constexpr size_t kFixedBytes = sizeof(uint32_t) * 3;
  if (raw.size() < kFixedBytes) {
    return rocksdb::Status::Corruption("truncated CC slot");
  }
  uint32_t item_len = cc_meta_detail::DecodeBigEndian32(raw.data());
  if (raw.size() != kFixedBytes + static_cast<size_t>(item_len)) {
    return rocksdb::Status::Corruption("invalid CC slot length");
  }
  if (out != nullptr) {
    out->item.assign(raw.data() + sizeof(uint32_t), item_len);
    const char *tail = raw.data() + sizeof(uint32_t) + item_len;
    out->f_now = cc_meta_detail::DecodeBigEndian32(tail);
    out->f_start = cc_meta_detail::DecodeBigEndian32(tail + sizeof(uint32_t));
  }
  return rocksdb::Status::OK();
}

/**
 * @brief Cuckoo Counter Top-K 算法实现（论文算法 1–4，v1 固定 8 B 编码与可配 maxloop）。
 *
 * @tparam Store 包装层类型（如 TopKStore<KvrocksKV, BL, HL, UseIndex>）。
 *
 * @note 读边界（R10）：仅前 2 个候选 bucket（A1[h1]、A2[h2]）可预取；发生溢出踢出时，
 *       第 3 个及后续 L 个备用 bucket 通过 ReadCell 逐条点查。
 * @note 过滤边界（P6）：Query 只查 Heap，List 按论文算法 4 过滤假 top-k（按 8 位指纹统计冲突，
 *       过滤上限取 floor(epsilon * k)）。
 */
template <class Store>
class CuckooCounter {
 public:
  /**
   * @brief 构造单条命令级 CC 算法实例。
   * @param store 本条命令对应的包装层指针。
   * @param params CC 算法配置参数。
   * @param rng 外部注入的固定种子随机数源（R8），用于满桶踢出时在 A1/A2 间随机选择。
   */
  CuckooCounter(Store *store, const CCParams &params, Rng *rng)
      : store_(store), params_(params), rng_(rng) {}

  /**
   * @brief 插入 1 个元素并更新计数数组与 (1 + epsilon) * k 无序槽表。
   * @param item 待统计的元素原文。
   * @param[out] expelled 若发生挤出，写入被挤出榜单的元素原文；否则置空。
   * @return 执行状态；多数仅标脏 1 页，触发溢出踢出最坏标脏 3 页。
   */
  rocksdb::Status Add(rocksdb::Slice item, std::optional<std::string> *expelled) {
    return IncrBy(item, 1U, expelled);
  }

  /**
   * @brief 将指定元素的计数一次增加 n，按累加后的最终值处理 1 次溢出（P5）。
   * @param item 待统计的元素原文。
   * @param n 增量值。
   * @param[out] expelled 若发生挤出，写入被挤出榜单的元素原文；否则置空。
   * @return 执行状态。
   */
  rocksdb::Status IncrBy(rocksdb::Slice item,
                         uint32_t n,
                         std::optional<std::string> *expelled) {
    if (expelled != nullptr) expelled->reset();
    auto check = ValidateReady();
    if (!check.ok()) return check;
    if (n == 0) return rocksdb::Status::OK();

    uint32_t est = 0;
    auto s = InsertCounter(item, n, &est);
    if (!s.ok()) return s;

    return UpdateHeap(item, est, expelled);
  }

  /**
   * @brief 判断指定元素当前是否在 top-k 槽表中（只看 Heap，不做算法 4 过滤，P6）。
   * @param item 待查询的元素原文。
   * @param[out] in_topk 命中置 true，否则置 false。
   * @return 执行状态；Store::kUseIndex 为 true 时走 ReadIndex，否则扫描槽表。
   */
  rocksdb::Status Query(rocksdb::Slice item, bool *in_topk) {
    if (in_topk != nullptr) *in_topk = false;
    auto check = ValidateReady();
    if (!check.ok()) return check;

    std::string_view item_sv(item.data(), item.size());
    if constexpr (Store::kUseIndex) {
      std::optional<uint32_t> slot;
      auto s = store_->ReadIndex(item_sv, &slot);
      if (!s.ok()) return s;
      if (in_topk != nullptr) *in_topk = slot.has_value();
      return rocksdb::Status::OK();
    } else if constexpr (Store::kHeapFixed) {
      const uint64_t target_fp = HeapItemFingerprint(item);
      const uint32_t total_slots = TotalSlots();
      for (uint32_t slot = 0; slot < total_slots; ++slot) {
        HeapMetaSlot meta;
        auto s = store_->ReadMetaSlot(slot, &meta);
        if (!s.ok()) return s;
        if (!meta.present) continue;
        if (meta.fp == target_fp) {
          if (in_topk != nullptr) *in_topk = true;
          return rocksdb::Status::OK();
        }
      }
      return rocksdb::Status::OK();
    } else {
      const uint32_t total_slots = TotalSlots();
      for (uint32_t slot = 0; slot < total_slots; ++slot) {
        std::string raw;
        auto s = store_->ReadSlot(slot, &raw);
        if (!s.ok()) return s;
        if (raw.empty()) continue;
        CCSlot decoded;
        s = DecodeSlot(raw, &decoded);
        if (!s.ok()) return s;
        if (decoded.item == item_sv) {
          if (in_topk != nullptr) *in_topk = true;
          return rocksdb::Status::OK();
        }
      }
      return rocksdb::Status::OK();
    }
  }

  /**
   * @brief 查询指定元素的估算频次。
   * @param item 待查询的元素原文。
   * @param[out] count 输出估算频次。
   * @return 执行状态。
   */
  rocksdb::Status Count(rocksdb::Slice item, uint32_t *count) {
    if (count != nullptr) *count = 0;
    auto check = ValidateReady();
    if (!check.ok()) return check;

    const uint64_t h1 = CCHashItem(item);
    const uint16_t fp = ComputeFingerprint(h1);
    const uint64_t h2 = CCAltHash(fp, h1);
    const uint32_t b1 = static_cast<uint32_t>(h1 % params_.w);
    const uint32_t b2 = static_cast<uint32_t>(h2 % params_.w);
    const uint64_t cell1 = CellOf(0, b1);
    const uint64_t cell2 = CellOf(1, b2);

    auto s = store_->Prefetch({cell1, cell2});
    if (!s.ok()) return s;

    CCBucket buckets[2];
    s = ReadBucket(cell1, &buckets[0]);
    if (!s.ok()) return s;
    s = ReadBucket(cell2, &buckets[1]);
    if (!s.ok()) return s;

    const size_t num_entries = NumEntries();
    bool matched = false;
    bool has_empty = false;
    uint32_t max_match = 0;
    for (int i = 0; i < 2; ++i) {
      for (size_t j = 0; j < num_entries; ++j) {
        const CCEntry &e = buckets[i].entries[j];
        if (e.Empty()) {
          has_empty = true;
        } else if (e.fp == fp) {
          matched = true;
          max_match = std::max(max_match, e.count);
        }
      }
    }

    uint32_t est = 0;
    if (matched) {
      est = max_match;
    } else if (!has_empty) {
      // 论文算法 2 第 8 行：无空位时取两候选桶最低容量档位的最小计数
      const uint32_t lowest_cap = TierMaxCount(0);
      uint32_t min_low = std::numeric_limits<uint32_t>::max();
      for (int i = 0; i < 2; ++i) {
        for (size_t j = 0; j < num_entries; ++j) {
          if (TierMaxCount(j) == lowest_cap) {
            min_low = std::min(min_low, buckets[i].entries[j].count);
          }
        }
      }
      est = min_low;
    }

    // 若槽表中有该 item，则与 f_now 对照返回估算频次
    std::string_view item_sv(item.data(), item.size());
    if constexpr (Store::kUseIndex) {
      std::optional<uint32_t> slot;
      s = store_->ReadIndex(item_sv, &slot);
      if (!s.ok()) return s;
      if (slot.has_value()) {
        std::string raw;
        s = store_->ReadSlot(*slot, &raw);
        if (!s.ok()) return s;
        if (raw.empty()) {
          return rocksdb::Status::Corruption("CC index points to empty slot");
        }
        CCSlot decoded;
        s = DecodeSlot(raw, &decoded);
        if (!s.ok()) return s;
        if (decoded.item != item_sv) {
          return rocksdb::Status::Corruption("CC index item mismatch");
        }
        est = std::max(est, decoded.f_now);
      }
    } else if constexpr (Store::kHeapFixed) {
      const uint64_t target_fp = HeapItemFingerprint(item);
      const uint32_t total_slots = TotalSlots();
      for (uint32_t slot = 0; slot < total_slots; ++slot) {
        HeapMetaSlot meta;
        s = store_->ReadMetaSlot(slot, &meta);
        if (!s.ok()) return s;
        if (!meta.present) continue;
        if (meta.fp == target_fp) {
          uint32_t f_now = 0;
          s = DecodeCCTail(meta.tail, &f_now, nullptr);
          if (!s.ok()) return s;
          est = std::max(est, f_now);
          break;
        }
      }
    } else {
      const uint32_t total_slots = TotalSlots();
      for (uint32_t slot = 0; slot < total_slots; ++slot) {
        std::string raw;
        s = store_->ReadSlot(slot, &raw);
        if (!s.ok()) return s;
        if (raw.empty()) continue;
        CCSlot decoded;
        s = DecodeSlot(raw, &decoded);
        if (!s.ok()) return s;
        if (decoded.item == item_sv) {
          est = std::max(est, decoded.f_now);
          break;
        }
      }
    }

    if (count != nullptr) *count = est;
    return rocksdb::Status::OK();
  }

  /**
   * @brief 输出当前前 k 名榜单，按论文算法 4 过滤假 top-k 流。
   * @param[out] out 输出 (item, count) 列表（过滤 f_now - f_start < delta 且指纹冲突的项）。
   * @return 执行状态。
   */
  rocksdb::Status List(std::vector<std::pair<std::string, uint32_t>> *out) {
    if (out != nullptr) out->clear();
    auto check = ValidateReady();
    if (!check.ok()) return check;

    struct Candidate {
      CCSlot slot;
      uint16_t fp = 0;
    };

    const uint32_t total_slots = TotalSlots();
    std::vector<Candidate> candidates;
    candidates.reserve(total_slots);
    std::unordered_map<uint16_t, uint32_t> fp_counts;
    fp_counts.reserve(total_slots * 2);

    if constexpr (Store::kHeapFixed) {
      std::vector<std::string> items;
      auto s = store_->ReadAllSlotItems(&items);
      if (!s.ok()) return s;
      const uint32_t limit = std::min<uint32_t>(total_slots, store_->NumMetaSlots());
      for (uint32_t slot = 0; slot < limit; ++slot) {
        HeapMetaSlot meta;
        s = store_->ReadMetaSlot(slot, &meta);
        if (!s.ok()) return s;
        if (!meta.present) continue;
        uint32_t f_now = 0;
        uint32_t f_start = 0;
        s = DecodeCCTail(meta.tail, &f_now, &f_start);
        if (!s.ok()) return s;
        CCSlot decoded{items[slot], f_now, f_start};
        uint16_t fp = ComputeFingerprint(CCHashItem(decoded.item));
        fp_counts[fp] += 1;
        candidates.push_back(Candidate{std::move(decoded), fp});
      }
    } else {
      for (uint32_t slot = 0; slot < total_slots; ++slot) {
        std::string raw;
        auto s = store_->ReadSlot(slot, &raw);
        if (!s.ok()) return s;
        if (raw.empty()) continue;
        CCSlot decoded;
        s = DecodeSlot(raw, &decoded);
        if (!s.ok()) return s;
        uint16_t fp = ComputeFingerprint(CCHashItem(decoded.item));
        fp_counts[fp] += 1;
        candidates.push_back(Candidate{std::move(decoded), fp});
      }
    }

    std::sort(candidates.begin(), candidates.end(), [](const Candidate &a, const Candidate &b) {
      if (a.slot.f_now != b.slot.f_now) return a.slot.f_now > b.slot.f_now;
      return a.slot.item < b.slot.item;
    });

    const uint32_t max_filter = static_cast<uint32_t>(std::floor(params_.epsilon * params_.k));
    uint32_t filtered = 0;
    if (out != nullptr) out->reserve(std::min<size_t>(params_.k, candidates.size()));

    for (const auto &cand : candidates) {
      if (out != nullptr && out->size() >= params_.k) break;
      uint32_t growth =
          (cand.slot.f_now >= cand.slot.f_start) ? (cand.slot.f_now - cand.slot.f_start) : 0U;
      if (fp_counts[cand.fp] > 1 && growth < params_.delta && filtered < max_filter) {
        filtered += 1;
        continue;
      }
      if (out != nullptr) {
        out->emplace_back(cand.slot.item, cand.slot.f_now);
      }
    }
    return rocksdb::Status::OK();
  }

 private:
  rocksdb::Status ValidateReady() const {
    if (store_ == nullptr) {
      return rocksdb::Status::InvalidArgument("null TopKStore");
    }
    if (!params_.IsValid()) {
      return rocksdb::Status::InvalidArgument("invalid CCParams");
    }
    if (!IsValidCCBucketEncoding(params_.bucket_encoding)) {
      return rocksdb::Status::NotSupported("unsupported CCBucketEncoding");
    }
    return rocksdb::Status::OK();
  }

  size_t NumEntries() const {
    switch (params_.bucket_encoding) {
      case CCBucketEncoding::k16B_3Entries:
      case CCBucketEncoding::k16B_3Entries_Narrow:
        return CCBucket::k16BNumEntries;
      case CCBucketEncoding::k8B_4Entries:
      case CCBucketEncoding::k16B_4Entries_12b:
      case CCBucketEncoding::k16B_4Entries_16b:
      case CCBucketEncoding::k16B_4Entries_16b24:
        return CCBucket::kNumEntries;
    }
    return CCBucket::kNumEntries;
  }

  uint32_t TierMaxCount(size_t tier) const {
    switch (params_.bucket_encoding) {
      case CCBucketEncoding::k8B_4Entries:
        return CCBucket::kMaxCount[tier];
      case CCBucketEncoding::k16B_3Entries:
        return CCBucket::k16BMaxCount[tier];
      case CCBucketEncoding::k16B_3Entries_Narrow:
        return CCBucket::k16BNarrowMaxCount[tier];
      case CCBucketEncoding::k16B_4Entries_12b:
        return CCBucket::k12B4MaxCount[tier];
      case CCBucketEncoding::k16B_4Entries_16b:
        return CCBucket::k16B4MaxCount[tier];
      case CCBucketEncoding::k16B_4Entries_16b24:
        return CCBucket::k16B4_24MaxCount[tier];
    }
    return CCBucket::kMaxCount[tier];
  }

  uint32_t TopTierMaxCount() const { return TierMaxCount(NumEntries() - 1); }

  uint16_t ComputeFingerprint(uint64_t h1) const {
    switch (params_.bucket_encoding) {
      case CCBucketEncoding::k8B_4Entries:
        return static_cast<uint16_t>(CCFingerprint(h1));
      case CCBucketEncoding::k16B_3Entries:
      case CCBucketEncoding::k16B_3Entries_Narrow:
      case CCBucketEncoding::k16B_4Entries_16b:
      case CCBucketEncoding::k16B_4Entries_16b24:
        return CCFingerprint16(h1);
      case CCBucketEncoding::k16B_4Entries_12b:
        return CCFingerprint12(h1);
    }
    return static_cast<uint16_t>(CCFingerprint(h1));
  }

  uint32_t TotalSlots() const {
    uint32_t extra = static_cast<uint32_t>(std::ceil(params_.epsilon * params_.k));
    return params_.k + extra;
  }

  uint64_t CellOf(uint32_t arr, uint32_t bucket_idx) const {
    return static_cast<uint64_t>(arr) * params_.w + bucket_idx;
  }

  rocksdb::Status ReadBucket(uint64_t cell, CCBucket *out) {
    if (params_.bucket_encoding == CCBucketEncoding::k8B_4Entries) {
      uint8_t buf[CCBucket::kEncodedBytes];
      auto s = store_->ReadCell(cell, buf);
      if (!s.ok()) return s;
      *out = DecodeBucket(buf);
      return rocksdb::Status::OK();
    }
    uint8_t buf[CCBucket::k16BEncodedBytes];
    auto s = store_->ReadCell(cell, buf);
    if (!s.ok()) return s;
    switch (params_.bucket_encoding) {
      case CCBucketEncoding::k16B_3Entries:
        *out = DecodeBucket16(buf);
        break;
      case CCBucketEncoding::k16B_3Entries_Narrow:
        *out = DecodeBucket16Narrow(buf);
        break;
      case CCBucketEncoding::k16B_4Entries_12b:
        *out = DecodeBucket12b4(buf);
        break;
      case CCBucketEncoding::k16B_4Entries_16b:
        *out = DecodeBucket16b4(buf);
        break;
      case CCBucketEncoding::k16B_4Entries_16b24:
        *out = DecodeBucket16b4_24(buf);
        break;
      default:
        return rocksdb::Status::NotSupported("unsupported CCBucketEncoding");
    }
    return rocksdb::Status::OK();
  }

  rocksdb::Status WriteBucket(uint64_t cell, const CCBucket &bucket) {
    if (params_.bucket_encoding == CCBucketEncoding::k8B_4Entries) {
      uint8_t buf[CCBucket::kEncodedBytes];
      EncodeBucket(bucket, buf);
      return store_->WriteCell(cell, buf);
    }
    uint8_t buf[CCBucket::k16BEncodedBytes];
    switch (params_.bucket_encoding) {
      case CCBucketEncoding::k16B_3Entries:
        EncodeBucket16(bucket, buf);
        break;
      case CCBucketEncoding::k16B_3Entries_Narrow:
        EncodeBucket16Narrow(bucket, buf);
        break;
      case CCBucketEncoding::k16B_4Entries_12b:
        EncodeBucket12b4(bucket, buf);
        break;
      case CCBucketEncoding::k16B_4Entries_16b:
        EncodeBucket16b4(bucket, buf);
        break;
      case CCBucketEncoding::k16B_4Entries_16b24:
        EncodeBucket16b4_24(bucket, buf);
        break;
      default:
        return rocksdb::Status::NotSupported("unsupported CCBucketEncoding");
    }
    return store_->WriteCell(cell, buf);
  }

  template <class R = Rng>
  uint64_t NextRandU64() {
    if (rng_ == nullptr) return 0;
    return static_cast<R *>(rng_)->NextU64();
  }

  /**
   * @brief 论文算法 1 的 Kickout(maxloop, entry) 迭代实现。
   */
  rocksdb::Status Kickout(uint32_t max_loops,
                          uint32_t src_arr,
                          uint32_t src_b,
                          CCEntry entry) {
    uint32_t cur_arr = src_arr;
    uint32_t cur_b = src_b;
    CCEntry cur = entry;
    uint32_t loops = max_loops;

    while (true) {
      const uint32_t alt_arr = 1U - cur_arr;
      const uint32_t alt_b = CCAltBucketIndex(cur_b, cur.fp, params_.w);
      const uint64_t alt_cell = CellOf(alt_arr, alt_b);

      CCBucket alt_bucket;
      auto s = ReadBucket(alt_cell, &alt_bucket);
      if (!s.ok()) return s;

      // 1. 优先寻找备用桶中容量足够的空条目
      const size_t num_entries = NumEntries();
      int empty_idx = -1;
      for (size_t k = 0; k < num_entries; ++k) {
        if (alt_bucket.entries[k].Empty() && TierMaxCount(k) >= cur.count) {
          empty_idx = static_cast<int>(k);
          break;
        }
      }
      if (empty_idx >= 0) {
        alt_bucket.entries[static_cast<size_t>(empty_idx)] = cur;
        return WriteBucket(alt_cell, alt_bucket);
      }

      // 2. 无空位时，选择容量足够且计数最小的条目
      size_t victim_idx = num_entries - 1;
      uint32_t min_cnt = std::numeric_limits<uint32_t>::max();
      for (size_t k = 0; k < num_entries; ++k) {
        if (TierMaxCount(k) >= cur.count && alt_bucket.entries[k].count < min_cnt) {
          min_cnt = alt_bucket.entries[k].count;
          victim_idx = k;
        }
      }

      if (loops == 0) {
        alt_bucket.entries[victim_idx].fp = cur.fp;
        alt_bucket.entries[victim_idx].count =
            std::min(cur.count, alt_bucket.entries[victim_idx].count);
        return WriteBucket(alt_cell, alt_bucket);
      }

      CCEntry next_victim = alt_bucket.entries[victim_idx];
      alt_bucket.entries[victim_idx] = cur;
      s = WriteBucket(alt_cell, alt_bucket);
      if (!s.ok()) return s;

      cur = next_victim;
      cur_arr = alt_arr;
      cur_b = alt_b;
      loops -= 1;
    }
  }

  /**
   * @brief 论文算法 1 的 Kick_overflow：将溢出 entry 迁移到另一数组的备用桶，原槽已置 0。
   */
  rocksdb::Status KickOverflow(uint32_t src_arr, uint32_t src_b, CCEntry entry) {
    const uint32_t alt_arr = 1U - src_arr;
    const uint32_t alt_b = CCAltBucketIndex(src_b, entry.fp, params_.w);
    const uint64_t alt_cell = CellOf(alt_arr, alt_b);

    CCBucket alt_bucket;
    auto s = ReadBucket(alt_cell, &alt_bucket);
    if (!s.ok()) return s;

    // 1. 优先放入容量足够的空条目
    const size_t num_entries = NumEntries();
    for (size_t k = 0; k < num_entries; ++k) {
      if (alt_bucket.entries[k].Empty() && TierMaxCount(k) >= entry.count) {
        alt_bucket.entries[k] = entry;
        return WriteBucket(alt_cell, alt_bucket);
      }
    }

    // 2. 选择容量足够且计数最小的受害条目，将其 Kickout，再放入溢出 entry
    size_t victim_idx = num_entries - 1;
    uint32_t min_cnt = std::numeric_limits<uint32_t>::max();
    for (size_t k = 0; k < num_entries; ++k) {
      if (TierMaxCount(k) >= entry.count && alt_bucket.entries[k].count < min_cnt) {
        min_cnt = alt_bucket.entries[k].count;
        victim_idx = k;
      }
    }

    CCEntry victim = alt_bucket.entries[victim_idx];
    alt_bucket.entries[victim_idx] = entry;
    s = WriteBucket(alt_cell, alt_bucket);
    if (!s.ok()) return s;

    return Kickout(params_.maxloop, alt_arr, alt_b, victim);
  }

  /**
   * @brief 论文算法 1 计数数组插入/更新（单次增量 n，按最终值处理 1 次溢出）。
   */
  rocksdb::Status InsertCounter(rocksdb::Slice item, uint32_t delta_n, uint32_t *est_out) {
    const uint64_t h1 = CCHashItem(item);
    const uint16_t fp = ComputeFingerprint(h1);
    const uint64_t h2 = CCAltHash(fp, h1);
    const uint32_t bucket_idx[2] = {
        static_cast<uint32_t>(h1 % params_.w),
        static_cast<uint32_t>(h2 % params_.w),
    };
    const uint64_t cells[2] = {
        CellOf(0, bucket_idx[0]),
        CellOf(1, bucket_idx[1]),
    };

    auto s = store_->Prefetch({cells[0], cells[1]});
    if (!s.ok()) return s;

    CCBucket buckets[2];
    s = ReadBucket(cells[0], &buckets[0]);
    if (!s.ok()) return s;
    s = ReadBucket(cells[1], &buckets[1]);
    if (!s.ok()) return s;

    const size_t num_entries = NumEntries();
    const uint32_t top_cap = TopTierMaxCount();

    // 1. 优先检查双桶指纹命中（命中后立即结束，不重复写入另一数组）
    for (uint32_t i = 0; i < 2; ++i) {
      for (size_t j = 0; j < num_entries; ++j) {
        if (buckets[i].entries[j].fp != fp) continue;

        const uint64_t raw_new = static_cast<uint64_t>(buckets[i].entries[j].count) + delta_n;
        const uint32_t new_cnt = static_cast<uint32_t>(std::min<uint64_t>(raw_new, top_cap));
        *est_out = new_cnt;

        // 未超当前档位上限（含最高档饱和封顶）
        if (new_cnt <= TierMaxCount(j)) {
          buckets[i].entries[j].count = new_cnt;
          return WriteBucket(cells[i], buckets[i]);
        }

        // Stay_overflow（桶内升档）：优先搬入高档位空槽
        for (size_t k = j + 1; k < num_entries; ++k) {
          if (buckets[i].entries[k].Empty() && TierMaxCount(k) >= new_cnt) {
            buckets[i].entries[k] = CCEntry{fp, new_cnt};
            buckets[i].entries[j] = CCEntry{};
            return WriteBucket(cells[i], buckets[i]);
          }
        }

        // Stay_overflow（桶内升档）：无空槽时，与高档位中计数更小且可放回原档位的条目交换
        int swap_idx = -1;
        uint32_t min_swap_cnt = std::numeric_limits<uint32_t>::max();
        for (size_t k = j + 1; k < num_entries; ++k) {
          if (TierMaxCount(k) >= new_cnt &&
              buckets[i].entries[k].count < new_cnt &&
              buckets[i].entries[k].count <= TierMaxCount(j) &&
              buckets[i].entries[k].count < min_swap_cnt) {
            min_swap_cnt = buckets[i].entries[k].count;
            swap_idx = static_cast<int>(k);
          }
        }
        if (swap_idx >= 0) {
          buckets[i].entries[j] = buckets[i].entries[static_cast<size_t>(swap_idx)];
          buckets[i].entries[static_cast<size_t>(swap_idx)] = CCEntry{fp, new_cnt};
          return WriteBucket(cells[i], buckets[i]);
        }

        // Stay_overflow 失败 -> 清空原条目并触发 Kick_overflow 迁移到另一数组
        buckets[i].entries[j] = CCEntry{};
        s = WriteBucket(cells[i], buckets[i]);
        if (!s.ok()) return s;
        return KickOverflow(i, bucket_idx[i], CCEntry{fp, new_cnt});
      }
    }

    // 2. 新指纹：寻找首个容量足够的空条目
    const uint32_t init_cnt = static_cast<uint32_t>(std::min<uint64_t>(delta_n, top_cap));
    for (uint32_t i = 0; i < 2; ++i) {
      for (size_t j = 0; j < num_entries; ++j) {
        if (buckets[i].entries[j].Empty() && TierMaxCount(j) >= init_cnt) {
          buckets[i].entries[j] = CCEntry{fp, init_cnt};
          *est_out = init_cnt;
          return WriteBucket(cells[i], buckets[i]);
        }
      }
    }

    // 3. 双桶均无合适空位：随机选择 A1 或 A2，在最低足够容量档位中选计数最小者踢出
    const uint32_t pick_arr = static_cast<uint32_t>(NextRandU64() & 1ULL);
    size_t target_entry = 0;
    uint32_t target_cap = top_cap;
    for (size_t j = 0; j < num_entries; ++j) {
      if (TierMaxCount(j) >= init_cnt) {
        target_entry = j;
        target_cap = TierMaxCount(j);
        break;
      }
    }
    for (size_t j = target_entry + 1; j < num_entries; ++j) {
      if (TierMaxCount(j) == target_cap &&
          buckets[pick_arr].entries[j].count < buckets[pick_arr].entries[target_entry].count) {
        target_entry = j;
      }
    }

    CCEntry victim = buckets[pick_arr].entries[target_entry];
    buckets[pick_arr].entries[target_entry] = CCEntry{fp, init_cnt};
    *est_out = init_cnt;
    s = WriteBucket(cells[pick_arr], buckets[pick_arr]);
    if (!s.ok()) return s;

    return Kickout(params_.maxloop, pick_arr, bucket_idx[pick_arr], victim);
  }

  /**
   * @brief 更新 (1+ε)k 无序槽表，并在 kUseIndex == true 时同步维护二级索引。
   */
  rocksdb::Status UpdateHeap(rocksdb::Slice item,
                             uint32_t est,
                             std::optional<std::string> *expelled) {
    const std::string_view item_sv(item.data(), item.size());
    const uint32_t total_slots = TotalSlots();

    if constexpr (Store::kUseIndex) {
      std::optional<uint32_t> indexed_slot;
      auto s = store_->ReadIndex(item_sv, &indexed_slot);
      if (!s.ok()) return s;

      if (indexed_slot.has_value()) {
        std::string raw;
        s = store_->ReadSlot(*indexed_slot, &raw);
        if (!s.ok()) return s;
        if (raw.empty()) {
          return rocksdb::Status::Corruption("CC index points to empty slot");
        }
        CCSlot slot;
        s = DecodeSlot(raw, &slot);
        if (!s.ok()) return s;
        if (slot.item != item_sv) {
          return rocksdb::Status::Corruption("CC index item mismatch");
        }
        // f_now 单调不减（保证 f_now >= f_start，且避免无变化时写盘标脏）
        if (est > slot.f_now) {
          slot.f_now = est;
          return store_->WriteSlot(*indexed_slot, EncodeSlot(slot));
        }
        return rocksdb::Status::OK();
      }

      // item 不在槽表内：扫描找首个空槽或最小 f_now 槽
      uint32_t min_slot = 0;
      uint32_t min_f_now = std::numeric_limits<uint32_t>::max();
      std::string min_item;
      for (uint32_t slot = 0; slot < total_slots; ++slot) {
        std::string raw;
        s = store_->ReadSlot(slot, &raw);
        if (!s.ok()) return s;
        if (raw.empty()) {
          CCSlot fresh{std::string(item_sv), est, est};
          s = store_->WriteSlot(slot, EncodeSlot(fresh));
          if (!s.ok()) return s;
          return store_->WriteIndex(item_sv, slot);
        }
        CCSlot cur;
        s = DecodeSlot(raw, &cur);
        if (!s.ok()) return s;
        if (cur.f_now < min_f_now) {
          min_f_now = cur.f_now;
          min_slot = slot;
          min_item = std::move(cur.item);
        }
      }

      if (est > min_f_now) {
        CCSlot fresh{std::string(item_sv), est, est};
        s = store_->WriteSlot(min_slot, EncodeSlot(fresh));
        if (!s.ok()) return s;
        s = store_->DeleteIndex(min_item);
        if (!s.ok()) return s;
        s = store_->WriteIndex(item_sv, min_slot);
        if (!s.ok()) return s;
        if (expelled != nullptr) *expelled = std::move(min_item);
      }
      return rocksdb::Status::OK();
    } else if constexpr (Store::kHeapFixed) {
      const uint64_t target_fp = HeapItemFingerprint(item);
      std::optional<uint32_t> first_empty;
      uint32_t min_slot = 0;
      uint32_t min_f_now = std::numeric_limits<uint32_t>::max();
      uint32_t min_item_index = 0;

      for (uint32_t slot = 0; slot < total_slots; ++slot) {
        HeapMetaSlot cur;
        auto s = store_->ReadMetaSlot(slot, &cur);
        if (!s.ok()) return s;
        if (!cur.present) {
          if (!first_empty.has_value()) first_empty = slot;
          continue;
        }
        uint32_t f_now = 0;
        uint32_t f_start = 0;
        s = DecodeCCTail(cur.tail, &f_now, &f_start);
        if (!s.ok()) return s;
        if (cur.fp == target_fp) {
          // f_now 单调不减（保证 f_now >= f_start，且避免无变化时写盘标脏）
          if (est > f_now) {
            return store_->WriteSlotTail(slot, EncodeCCTail(est, f_start));
          }
          return rocksdb::Status::OK();
        }
        if (f_now < min_f_now) {
          min_f_now = f_now;
          min_slot = slot;
          min_item_index = cur.item_index;
        }
      }

      if (first_empty.has_value()) {
        return store_->WriteSlotFull(*first_empty, item, EncodeCCTail(est, est), *first_empty);
      }
      if (est > min_f_now) {
        if (expelled != nullptr) {
          std::string expelled_item;
          auto s = store_->ReadSlotItem(min_slot, &expelled_item);
          if (!s.ok()) return s;
          *expelled = std::move(expelled_item);
        }
        return store_->WriteSlotFull(min_slot, item, EncodeCCTail(est, est), min_item_index);
      }
      return rocksdb::Status::OK();
    } else {
      std::optional<uint32_t> first_empty;
      uint32_t min_slot = 0;
      uint32_t min_f_now = std::numeric_limits<uint32_t>::max();
      std::string min_item;

      for (uint32_t slot = 0; slot < total_slots; ++slot) {
        std::string raw;
        auto s = store_->ReadSlot(slot, &raw);
        if (!s.ok()) return s;
        if (raw.empty()) {
          if (!first_empty.has_value()) first_empty = slot;
          continue;
        }
        CCSlot cur;
        s = DecodeSlot(raw, &cur);
        if (!s.ok()) return s;
        if (cur.item == item_sv) {
          // f_now 单调不减（保证 f_now >= f_start，且避免无变化时写盘标脏）
          if (est > cur.f_now) {
            cur.f_now = est;
            return store_->WriteSlot(slot, EncodeSlot(cur));
          }
          return rocksdb::Status::OK();
        }
        if (cur.f_now < min_f_now) {
          min_f_now = cur.f_now;
          min_slot = slot;
          min_item = std::move(cur.item);
        }
      }

      if (first_empty.has_value()) {
        CCSlot fresh{std::string(item_sv), est, est};
        return store_->WriteSlot(*first_empty, EncodeSlot(fresh));
      }
      if (est > min_f_now) {
        CCSlot fresh{std::string(item_sv), est, est};
        auto s = store_->WriteSlot(min_slot, EncodeSlot(fresh));
        if (!s.ok()) return s;
        if (expelled != nullptr) *expelled = std::move(min_item);
      }
      return rocksdb::Status::OK();
    }
  }

  Store *store_;    // 8B (64b 指针，仅内存态，不落盘)
  CCParams params_; // 编码后 29B (232b) | CC 实例参数副本
  Rng *rng_;        // 8B (64b 指针，仅内存态，不落盘)
};

}  // namespace topk_sim
