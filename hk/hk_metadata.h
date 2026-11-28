/**
 * @file hk_metadata.h
 * @brief HeavyKeeper (HK) parameters (HKParams) and metadata codec (HKMetadata).
 *
 * Metadata is stored in RocksDB metadata CF; heap_size is derived on read rather than persisted.
 * HK-specific module; kept separate from CC metadata.
 */
#pragma once

#include <bit>
#include <cmath>
#include <cstdint>
#include <string>

#include "common/layouts.h"
#include "common/rocksdb_stub.h"

namespace topk_sim {

namespace hk_meta_detail {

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

}  // namespace hk_meta_detail

/**
 * @brief HeavyKeeper algorithm and physical paging parameters (aligned with RedisBloom TopK semantics).
 */
struct HKParams {
  uint32_t k = 100;           ///< Top-K list size (min-heap slots, no redundant slots).
  uint32_t width = 2000;      ///< Number of buckets per row (no power-of-two constraint).
  uint32_t depth = 7;         ///< Number of rows (each ADD touches depth buckets).
  double decay = 0.9;         ///< Exponential decay base on hash collision (probability = decay^count).
  uint32_t page_size = 2048;  ///< Bucket-Page max page size in bytes, persisted in metadata.

  /**
   * @brief Validate parameter invariants.
   * @return True if k/width/depth > 0, decay in (0, 1], and page_size <= kRocksDBDefaultBlockSize.
   */
  bool IsValid() const {
    return k > 0 && width > 0 && depth > 0 && std::isfinite(decay) && decay > 0.0 && decay <= 1.0 &&
           page_size <= kRocksDBDefaultBlockSize;
  }

  /**
   * @brief Export counter-matrix geometry for the store layer (width * depth 8-byte buckets).
   * @return Corresponding Geometry instance.
   */
  Geometry ToGeometry() const {
    return Geometry{static_cast<uint64_t>(width) * depth, /*cell_bytes=*/8, page_size};
  }
};

/**
 * @brief HK instance metadata persisted in RocksDB metadata CF.
 *
 * Fixed 32-byte big-endian layout:
 * [version:8][k:4][width:4][depth:4][decay_ieee754:8][page_size:4].
 * Excludes heap_size; derived on read from occupied heap slots.
 */
struct HKMetadata {
  static constexpr size_t kEncodedSize = 32;

  uint64_t version = 1;  ///< MVCC version for subkey isolation and async cleanup.
  HKParams params;       ///< HK instance configuration parameters.

  /**
   * @brief Serialize metadata into fixed-length big-endian bytes for the metadata CF value.
   * @param[out] dst Output buffer.
   */
  void Encode(std::string *dst) const {
    if (dst == nullptr) return;
    dst->clear();
    dst->reserve(kEncodedSize);
    hk_meta_detail::AppendBE64(dst, version);
    hk_meta_detail::AppendBE32(dst, params.k);
    hk_meta_detail::AppendBE32(dst, params.width);
    hk_meta_detail::AppendBE32(dst, params.depth);
    hk_meta_detail::AppendBE64(dst, std::bit_cast<uint64_t>(params.decay));
    hk_meta_detail::AppendBE32(dst, params.page_size);
  }

  /**
   * @brief Deserialize metadata from the metadata CF value bytes.
   * @param input Raw byte slice.
   * @return Status::OK on success, or Status::Corruption on invalid length or parameters.
   */
  rocksdb::Status Decode(rocksdb::Slice input) {
    if (input.size() != kEncodedSize) {
      return rocksdb::Status::Corruption("invalid HKMetadata byte length");
    }
    const char *p = input.data();
    HKMetadata tmp;
    tmp.version = hk_meta_detail::DecodeBE64(p);
    p += 8;
    tmp.params.k = hk_meta_detail::DecodeBE32(p);
    p += 4;
    tmp.params.width = hk_meta_detail::DecodeBE32(p);
    p += 4;
    tmp.params.depth = hk_meta_detail::DecodeBE32(p);
    p += 4;
    uint64_t decay_bits = hk_meta_detail::DecodeBE64(p);
    tmp.params.decay = std::bit_cast<double>(decay_bits);
    p += 8;
    tmp.params.page_size = hk_meta_detail::DecodeBE32(p);

    if (!tmp.params.IsValid()) {
      return rocksdb::Status::Corruption("invalid HKParams in HKMetadata");
    }
    *this = tmp;
    return rocksdb::Status::OK();
  }
};

}  // namespace topk_sim
