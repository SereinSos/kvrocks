/**
 * @file cc_metadata.h
 * @brief Cuckoo Counter (CC) parameters (CCParams) and metadata codec (CCMetadata).
 *
 * Metadata is stored in RocksDB metadata CF, with expiration and MVCC version managed by Kvrocks.
 * CC-specific module; kept separate from HK metadata.
 */
#pragma once

#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>

#include "common/layouts.h"
#include "common/rocksdb_stub.h"

namespace topk_sim {

namespace cc_meta_detail {

inline void AppendBigEndian32(std::string *dst, uint32_t value) {
  for (int shift = 24; shift >= 0; shift -= 8) {
    dst->push_back(static_cast<char>((value >> shift) & 0xFFU));
  }
}

inline uint32_t DecodeBigEndian32(const char *src) {
  uint32_t value = 0;
  for (int i = 0; i < 4; ++i) {
    value = (value << 8) | static_cast<uint8_t>(src[i]);
  }
  return value;
}

inline uint64_t DecodeBigEndian64(const char *src) {
  uint64_t value = 0;
  for (int i = 0; i < 8; ++i) {
    value = (value << 8) | static_cast<uint8_t>(src[i]);
  }
  return value;
}

}  // namespace cc_meta_detail

/**
 * @brief Per-bucket internal encoding variants for Cuckoo Counter.
 */
enum class CCBucketEncoding : uint8_t {
  k8B_4Entries = 0,          ///< 8 B, 4 tiered entries (8-bit fp + 4/4/8/16-bit counters).
  k16B_3Entries = 1,         ///< 16 B, 3 tiered entries (16-bit fp + 16/32/32-bit counters).
  k16B_3Entries_Narrow = 2,  ///< 16 B, 3 tiered entries (16-bit fp + 8/32/32-bit counters + 1 B reserved).
  k16B_4Entries_12b = 3,     ///< 16 B, 4 tiered entries (12-bit fp + 8/8/32/32-bit counters).
  k16B_4Entries_16b = 4,     ///< 16 B, 4 naturally byte-aligned entries (16-bit fp + 8/8/16/32-bit counters).
  k16B_4Entries_16b24 = 5,   ///< 16 B, 4 entries (16-bit fp + 8/8/24/24-bit counters).
};

inline bool IsValidCCBucketEncoding(CCBucketEncoding enc) {
  return enc == CCBucketEncoding::k8B_4Entries ||
         enc == CCBucketEncoding::k16B_3Entries ||
         enc == CCBucketEncoding::k16B_3Entries_Narrow ||
         enc == CCBucketEncoding::k16B_4Entries_12b ||
         enc == CCBucketEncoding::k16B_4Entries_16b ||
         enc == CCBucketEncoding::k16B_4Entries_16b24;
}

inline uint32_t CCBucketEncodedBytes(CCBucketEncoding enc) {
  return (enc == CCBucketEncoding::k8B_4Entries) ? 8U : 16U;
}

/**
 * @brief Cuckoo Counter algorithm and physical paging parameters.
 */
struct CCParams {
  uint32_t k = 100;                                                // 4B (32b) | Top-K list size.
  uint32_t w = 16384;                                              // 4B (32b) | Buckets per array (must be a power of two).
  double epsilon = 0.01;                                           // 8B (64b, IEEE-754) | Heap redundant slot ratio; total slots = (1 + epsilon) * k.
  uint32_t delta = 0;                                              // 4B (32b) | Algorithm 4 false-positive filter threshold delta.
  uint32_t maxloop = 0;                                            // 4B (32b) | Max kickout loop count per insert (default 0).
  CCBucketEncoding bucket_encoding = CCBucketEncoding::k8B_4Entries;  // 1B (8b) | Internal bucket encoding format.
  uint32_t page_size = 2048;                                       // 4B (32b) | Bucket-Page max page size in bytes, persisted in metadata.

  /**
   * @brief Validate parameter invariants.
   * @return True if k > 0, w is a power of two, and page_size <= kRocksDBDefaultBlockSize.
   */
  bool IsValid() const {
    if (k == 0 || w == 0 || !std::has_single_bit(w)) return false;
    if (!IsValidCCBucketEncoding(bucket_encoding)) {
      return false;
    }
    const uint32_t cell_bytes = CCBucketEncodedBytes(bucket_encoding);
    if (page_size < cell_bytes || page_size > kRocksDBDefaultBlockSize) return false;
    if (!std::isfinite(epsilon) || epsilon < 0.0) return false;
    const double extra = std::ceil(epsilon * static_cast<double>(k));
    if (!std::isfinite(extra) ||
        extra > static_cast<double>(std::numeric_limits<uint32_t>::max() - k)) {
      return false;
    }
    return true;
  }

  /**
   * @brief Export counter-array geometry for the store layer (2 * w buckets across A1 and A2).
   * @return Corresponding Geometry instance.
   */
  Geometry ToGeometry() const {
    uint32_t cell_bytes = CCBucketEncodedBytes(bucket_encoding);
    return Geometry{static_cast<uint64_t>(2) * w, cell_bytes, page_size};
  }
};

/**
 * @brief CC instance metadata persisted in RocksDB metadata CF.
 * @note Derived quantities (e.g., heap occupancy, total ADDs) are not persisted.
 */
struct CCMetadata {
  /// @brief Fixed big-endian encoded size: version(8) + k(4) + w(4) + epsilon(8) + delta(4) + maxloop(4) + enc(1) + page_size(4).
  static constexpr size_t kEncodedSize = 37;

  uint64_t version = 1;  // 8B (64b) | MVCC version for subkey isolation and async cleanup.
  CCParams params;       // 29B encoded (37B with version) | CC instance configuration parameters.

  /**
   * @brief Serialize metadata into fixed-length big-endian bytes for the metadata CF value.
   * @param[out] dst Output buffer.
   */
  void Encode(std::string *dst) const {
    if (dst == nullptr) return;
    dst->clear();
    dst->reserve(kEncodedSize);
    AppendBigEndian64(dst, version);
    cc_meta_detail::AppendBigEndian32(dst, params.k);
    cc_meta_detail::AppendBigEndian32(dst, params.w);
    AppendBigEndian64(dst, std::bit_cast<uint64_t>(params.epsilon));
    cc_meta_detail::AppendBigEndian32(dst, params.delta);
    cc_meta_detail::AppendBigEndian32(dst, params.maxloop);
    dst->push_back(static_cast<char>(static_cast<uint8_t>(params.bucket_encoding)));
    cc_meta_detail::AppendBigEndian32(dst, params.page_size);
  }

  /**
   * @brief Deserialize and validate metadata from the metadata CF value bytes.
   * @param input Raw byte slice.
   * @return Status::OK on success, or Status::Corruption on invalid length or parameters.
   */
  rocksdb::Status Decode(rocksdb::Slice input) {
    if (input.size() != kEncodedSize) {
      return rocksdb::Status::Corruption("invalid CCMetadata length");
    }
    const char *p = input.data();

    CCMetadata decoded;
    decoded.version = cc_meta_detail::DecodeBigEndian64(p);
    p += 8;
    decoded.params.k = cc_meta_detail::DecodeBigEndian32(p);
    p += 4;
    decoded.params.w = cc_meta_detail::DecodeBigEndian32(p);
    p += 4;
    uint64_t eps_bits = cc_meta_detail::DecodeBigEndian64(p);
    p += 8;
    decoded.params.epsilon = std::bit_cast<double>(eps_bits);
    decoded.params.delta = cc_meta_detail::DecodeBigEndian32(p);
    p += 4;
    decoded.params.maxloop = cc_meta_detail::DecodeBigEndian32(p);
    p += 4;

    uint8_t raw_encoding = static_cast<uint8_t>(*p);
    p += 1;
    auto parsed_enc = static_cast<CCBucketEncoding>(raw_encoding);
    if (!IsValidCCBucketEncoding(parsed_enc)) {
      return rocksdb::Status::Corruption("invalid CCBucketEncoding value");
    }
    decoded.params.bucket_encoding = parsed_enc;
    decoded.params.page_size = cc_meta_detail::DecodeBigEndian32(p);

    if (!decoded.params.IsValid()) {
      return rocksdb::Status::Corruption("invalid CCParams in CCMetadata");
    }
    *this = decoded;
    return rocksdb::Status::OK();
  }
};

}  // namespace topk_sim
