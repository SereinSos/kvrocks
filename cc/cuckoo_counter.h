/**
 * @file cuckoo_counter.h
 * @brief Cuckoo Counter (CC) algorithm implementation (Algorithms 1-4, bucket codecs, and (1+epsilon)k slot table).
 *
 * Decoupled from storage: holds no RocksDB handle or engine::Storage; interacts only through Store
 * via Prefetch / ReadCell / WriteCell / ReadSlot / WriteSlot (and Index / Heap-Fixed APIs).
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
 * @brief Endian-independent 64-bit MurmurHash2 bit-identical to HllMurMurHash64A in Kvrocks vendor/murmurhash2.h.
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

/// @brief Compute primary hash h1 (seed = 0) matching Kvrocks CuckooFilterHelper.
inline uint64_t CCHashItem(rocksdb::Slice item) {
  return cc_detail::HllMurMurHash64A(item.data(), item.size(), 0);
}

/// @brief Derive non-zero 8-bit fingerprint in [1..255] (0 reserved for empty slot).
inline uint8_t CCFingerprint(uint64_t h1) {
  return static_cast<uint8_t>(h1 % cc_detail::kFingerprintModulus + 1ULL);
}

/// @brief Derive non-zero 12-bit fingerprint in [1..4095] (0 reserved for empty slot).
inline uint16_t CCFingerprint12(uint64_t h1) {
  return static_cast<uint16_t>(h1 % cc_detail::kFingerprint12Modulus + 1ULL);
}

/// @brief Derive non-zero 16-bit fingerprint in [1..65535] (0 reserved for empty slot).
inline uint16_t CCFingerprint16(uint64_t h1) {
  return static_cast<uint16_t>(h1 % cc_detail::kFingerprint16Modulus + 1ULL);
}

/// @brief Partial-key cuckoo alternate hash h2 = h1 ^ (fp * 0x5bd1e995) for 8/12/16-bit fingerprints.
inline uint64_t CCAltHash(uint16_t fp, uint64_t h1) {
  return h1 ^ (static_cast<uint64_t>(fp) * cc_detail::kAltHashMultiplier);
}

/// @brief Compute alternate bucket index for power-of-two w, preserving involution alt(alt(b, fp), fp) == b.
inline uint32_t CCAltBucketIndex(uint32_t bucket_idx, uint16_t fp, uint32_t w) {
  return static_cast<uint32_t>(CCAltHash(fp, static_cast<uint64_t>(bucket_idx)) % w);
}

/**
 * @brief Single tiered entry in a CC bucket (shared across 8 B and 16 B encodings).
 */
struct CCEntry {
  uint16_t fp = 0;     // In-memory 16-bit fp (persisted as 8/12/16-bit) | 0 means empty slot.
  uint32_t count = 0;  // In-memory 32-bit count (persisted per tier width).

  bool Empty() const { return fp == 0; }
  bool operator==(const CCEntry &) const = default;
};

/**
 * @brief In-memory view of a Cuckoo Counter bucket (uses 3 or 4 entries depending on encoding).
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

  std::array<CCEntry, kNumEntries> entries{};  // Persisted as 8 B (k8B_4Entries) or 16 B (16 B encodings).

  bool operator==(const CCBucket &) const = default;
};

/**
 * @brief Pure encoder: pack CCBucket into compact 8 B format (empty bucket -> all zeros).
 *
 * Byte layout (64 bits total):
 * - byte 0: entry[0].fp (8 Bit)
 * - byte 1: entry[1].fp (8 Bit)
 * - byte 2: entry[0].count (high 4 bits) | entry[1].count (low 4 bits)
 * - byte 3: entry[2].fp (8 Bit)
 * - byte 4: entry[2].count (8 Bit)
 * - byte 5: entry[3].fp (8 Bit)
 * - byte 6..7: entry[3].count (16-bit big-endian)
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
 * @brief Pure decoder: unpack CCBucket from compact 8 B format.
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
 * @brief Pure encoder: pack CCBucket into 16 B 3-slot format (16-bit fp x 3 + 16/32/32-bit counts, BE).
 *
 * Byte layout (128 bits total):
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
 * @brief Pure decoder: unpack CCBucket from 16 B 3-slot format.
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
 * @brief Pure encoder: pack CCBucket into 16 B narrow-low format (16-bit fp x 3 + 8/32/32-bit counts + 1 B reserved, BE).
 *
 * Byte layout (128 bits total):
 * - byte 0..1:   entry[0].fp (16 Bit)
 * - byte 2:      entry[0].count (8-bit, max 255)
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
 * @brief Pure decoder: unpack CCBucket from 16 B narrow-low format.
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
 * @brief Pure encoder: pack CCBucket into 16 B 12b4 format (12-bit fp x 4 + 8/8/32/32-bit counts).
 *
 * Byte layout (128 bits total):
 * - byte 0..2:   entry[0].fp (12 Bit) | entry[1].fp (12 Bit)
 * - byte 3..5:   entry[2].fp (12 Bit) | entry[3].fp (12 Bit)
 * - byte 6:      entry[0].count (8-bit, max 255)
 * - byte 7:      entry[1].count (8-bit, max 255)
 * - byte 8..11:  entry[2].count (32-bit BE)
 * - byte 12..15: entry[3].count (32-bit BE)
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
 * @brief Pure decoder: unpack CCBucket from 16 B 12b4 format.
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
 * @brief Pure encoder: pack CCBucket into 16 B naturally byte-aligned 16b4 format (16-bit fp x 4 + 8/8/16/32-bit counts, BE).
 *
 * Byte layout (128 bits, 1/2/4-byte naturally aligned):
 * - byte 0..1:   entry[0].fp (16 Bit BE)
 * - byte 2..3:   entry[1].fp (16 Bit BE)
 * - byte 4..5:   entry[2].fp (16 Bit BE)
 * - byte 6..7:   entry[3].fp (16 Bit BE)
 * - byte 8:      entry[0].count (8-bit, max 255)
 * - byte 9:      entry[1].count (8-bit, max 255)
 * - byte 10..11: entry[2].count (16-bit BE, max 65535)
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
 * @brief Pure decoder: unpack CCBucket from 16 B 16b4 format.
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
 * @brief Pure encoder: pack CCBucket into 16 B 16b4-24 format (16-bit fp x 4 + 8/8/24/24-bit counts, BE).
 *
 * Byte layout (128 bits, whole-byte fields):
 * - byte 0..1:   entry[0].fp (16 Bit BE)
 * - byte 2..3:   entry[1].fp (16 Bit BE)
 * - byte 4..5:   entry[2].fp (16 Bit BE)
 * - byte 6..7:   entry[3].fp (16 Bit BE)
 * - byte 8:      entry[0].count (8-bit, max 255)
 * - byte 9:      entry[1].count (8-bit, max 255)
 * - byte 10..12: entry[2].count (24-bit 3B BE, max 16777215)
 * - byte 13..15: entry[3].count (24-bit 3B BE, max 16777215)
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
 * @brief Pure decoder: unpack CCBucket from 16 B 16b4-24 format.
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
 * @brief Single slot in the (1+epsilon)k unordered heap table.
 */
struct CCSlot {
  std::string item;    // Persisted as 4 B item_len + item bytes.
  uint32_t f_now = 0;  // 4B (32b, BE) | Current estimated count.
  uint32_t f_start = 0;  // 4B (32b, BE) | Initial count at insertion (for Algorithm 4 filtering).

  bool operator==(const CCSlot &) const = default;
};

/**
 * @brief Encode variable-length slot: [uint32_t item_len][item][uint32_t f_now][uint32_t f_start] (BE).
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

/// @brief Encode CC Heap-Fixed 8 B tail (f_now: 4 B + f_start: 4 B, BE).
inline std::string EncodeCCTail(uint32_t f_now, uint32_t f_start) {
  std::string tail;
  tail.reserve(2 * sizeof(uint32_t));
  cc_meta_detail::AppendBigEndian32(&tail, f_now);
  cc_meta_detail::AppendBigEndian32(&tail, f_start);
  return tail;
}

/// @brief Decode CC Heap-Fixed 8 B tail (BE).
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
 * @brief Decode variable-length CCSlot; returns Status::Corruption on malformed input.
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
 * @brief Cuckoo Counter Top-K algorithm (Algorithms 1-4, configurable bucket encoding and maxloop).
 *
 * @tparam Store Storage wrapper type (e.g., TopKStore<KvrocksKV, BL, HL, UseIndex>).
 *
 * @note Read boundary: only the 2 candidate buckets (A1[h1], A2[h2]) are prefetched;
 *       subsequent kickout hops read alternate buckets via point ReadCell.
 * @note Filter boundary: Query checks only the Heap; List applies Algorithm 4 false-positive filtering
 *       capped at floor(epsilon * k) filtered entries.
 */
template <class Store>
class CuckooCounter {
 public:
  /**
   * @brief Construct a per-command CC algorithm instance.
   * @param store Per-command store wrapper pointer.
   * @param params CC configuration parameters.
   * @param rng Seeded RNG used to choose between A1 and A2 on full-bucket eviction.
   */
  CuckooCounter(Store *store, const CCParams &params, Rng *rng)
      : store_(store), params_(params), rng_(rng) {}

  /**
   * @brief Insert one item and update both counter arrays and the (1+epsilon)k slot table.
   * @param item Raw item string.
   * @param[out] expelled Set to the expelled item if eviction occurs; std::nullopt otherwise.
   * @return Execution status.
   */
  rocksdb::Status Add(rocksdb::Slice item, std::optional<std::string> *expelled) {
    return IncrBy(item, 1U, expelled);
  }

  /**
   * @brief Increment item count by n and handle overflow once on the resulting value.
   * @param item Raw item string.
   * @param n Increment value.
   * @param[out] expelled Set to the expelled item if eviction occurs; std::nullopt otherwise.
   * @return Execution status.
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
   * @brief Check whether item is in the top-k slot table (Heap only, no Algorithm 4 filtering).
   * @param item Item string to query.
   * @param[out] in_topk Output membership flag.
   * @return Execution status (uses ReadIndex if Store::kUseIndex, otherwise scans slots).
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
   * @brief Query estimated frequency of an item.
   * @param item Item string to query.
   * @param[out] count Output estimated count.
   * @return Execution status.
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
      // Algorithm 2 line 8: when full, return min count among lowest-capacity tier across both buckets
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

    // If item is in the slot table, reconcile with f_now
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
   * @brief Return top-k list with Algorithm 4 false-positive filtering.
   * @param[out] out Output (item, count) list (filters fp-colliding items with f_now - f_start < delta).
   * @return Execution status.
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
   * @brief Iterative implementation of Algorithm 1 Kickout(maxloop, entry).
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

      // 1. Prefer an empty entry with sufficient capacity in the alternate bucket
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

      // 2. Otherwise pick the minimum-count entry with sufficient capacity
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
   * @brief Algorithm 1 Kick_overflow: relocate overflowing entry to alternate bucket in the other array.
   */
  rocksdb::Status KickOverflow(uint32_t src_arr, uint32_t src_b, CCEntry entry) {
    const uint32_t alt_arr = 1U - src_arr;
    const uint32_t alt_b = CCAltBucketIndex(src_b, entry.fp, params_.w);
    const uint64_t alt_cell = CellOf(alt_arr, alt_b);

    CCBucket alt_bucket;
    auto s = ReadBucket(alt_cell, &alt_bucket);
    if (!s.ok()) return s;

    // 1. Prefer an empty entry with sufficient capacity
    const size_t num_entries = NumEntries();
    for (size_t k = 0; k < num_entries; ++k) {
      if (alt_bucket.entries[k].Empty() && TierMaxCount(k) >= entry.count) {
        alt_bucket.entries[k] = entry;
        return WriteBucket(alt_cell, alt_bucket);
      }
    }

    // 2. Pick min-count victim with sufficient capacity, Kickout victim, and place overflowing entry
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
   * @brief Algorithm 1 counter-array insert/update (increment by n, single overflow check).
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

    // 1. Check fingerprint hit across both candidate buckets first
    for (uint32_t i = 0; i < 2; ++i) {
      for (size_t j = 0; j < num_entries; ++j) {
        if (buckets[i].entries[j].fp != fp) continue;

        const uint64_t raw_new = static_cast<uint64_t>(buckets[i].entries[j].count) + delta_n;
        const uint32_t new_cnt = static_cast<uint32_t>(std::min<uint64_t>(raw_new, top_cap));
        *est_out = new_cnt;

        // Fits within current tier ceiling (or saturates at top tier)
        if (new_cnt <= TierMaxCount(j)) {
          buckets[i].entries[j].count = new_cnt;
          return WriteBucket(cells[i], buckets[i]);
        }

        // Stay_overflow (in-bucket promotion): move into an empty higher-tier slot
        for (size_t k = j + 1; k < num_entries; ++k) {
          if (buckets[i].entries[k].Empty() && TierMaxCount(k) >= new_cnt) {
            buckets[i].entries[k] = CCEntry{fp, new_cnt};
            buckets[i].entries[j] = CCEntry{};
            return WriteBucket(cells[i], buckets[i]);
          }
        }

        // Stay_overflow: swap with a smaller higher-tier entry that fits back into the lower tier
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

        // Stay_overflow failed -> clear original entry and Kick_overflow to the other array
        buckets[i].entries[j] = CCEntry{};
        s = WriteBucket(cells[i], buckets[i]);
        if (!s.ok()) return s;
        return KickOverflow(i, bucket_idx[i], CCEntry{fp, new_cnt});
      }
    }

    // 2. New fingerprint: find first empty entry with sufficient capacity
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

    // 3. Both buckets full: randomly pick A1 or A2 and evict min-count entry from lowest sufficient tier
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
   * @brief Update the (1+epsilon)k slot table and maintain secondary index when kUseIndex == true.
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
        // Keep f_now monotonic (f_now >= f_start) and avoid dirtying on no-op
        if (est > slot.f_now) {
          slot.f_now = est;
          return store_->WriteSlot(*indexed_slot, EncodeSlot(slot));
        }
        return rocksdb::Status::OK();
      }

      // Item not in table: scan for first empty slot or minimum f_now slot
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
          // Keep f_now monotonic (f_now >= f_start) and avoid dirtying on no-op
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
          // Keep f_now monotonic (f_now >= f_start) and avoid dirtying on no-op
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

  Store *store_;    // Non-owning pointer (in-memory only)
  CCParams params_; // Copy of CC instance parameters
  Rng *rng_;        // Non-owning pointer (in-memory only)
};

}  // namespace topk_sim
