/**
 * @file cc_metadata.h
 * @brief Cuckoo Counter（CC）算法参数（CCParams）与元数据编解码骨架（CCMetadata）。
 *
 * 元数据独立存放在 RocksDB 的 metadata 列族，由 kvrocks 统一管理过期与 MVCC 版本号。
 * 本文件仅属于 CC 独有模块，不得与 HK 元数据强行合并。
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
 * @brief CC 单个 bucket 的内部编码方案（对应组合树 F6）。
 */
enum class CCBucketEncoding : uint8_t {
  k8B_4Entries = 0,          ///< v1 默认：8 Byte，含 4 个分层 entry（8 Bit 指纹 + 4/4/8/16 Bit 计数）。
  k16B_3Entries = 1,         ///< v2 方案 B：16 Byte，含 3 个分层 entry（16 Bit 指纹 + 16/32/32 Bit 计数）。
  k16B_3Entries_Narrow = 2,  ///< 旁支（窄低档）：16 Byte，含 3 个分层 entry（16 Bit 指纹 + 8/32/32 Bit 计数 + 1 Byte 保留）。
  k16B_4Entries_12b = 3,     ///< 旁支（12 Bit 4 槽）：16 Byte，含 4 个分层 entry（12 Bit 指纹 + 8/8/32/32 Bit 计数）。
  k16B_4Entries_16b = 4,     ///< 增补（16 Bit 4 槽原生对齐）：16 Byte，含 4 个分层 entry（16 Bit 指纹 + 8/8/16/32 Bit 计数）。
  k16B_4Entries_16b24 = 5,   ///< 增补（16 Bit 4 槽双 24 Bit）：16 Byte，含 4 个分层 entry（16 Bit 指纹 + 8/8/24/24 Bit 计数）。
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
 * @brief Cuckoo Counter 算法与物理分页参数。
 */
struct CCParams {
  uint32_t k = 100;                                                // 4B (32b) | Top-K 榜单长度。
  uint32_t w = 16384;                                              // 4B (32b) | 每个数组的 bucket 数量，必须为 2 的幂（R14）。
  double epsilon = 0.01;                                           // 8B (64b, IEEE-754) | Heap 冗余槽比例，总槽数为 (1 + epsilon) * k。
  uint32_t delta = 0;                                              // 4B (32b) | 论文算法 4 假 top-k 过滤阈值 Δ。
  uint32_t maxloop = 0;                                            // 4B (32b) | 单次插入允许的最大踢出循环次数 L（v1 固定 0）。
  CCBucketEncoding bucket_encoding = CCBucketEncoding::k8B_4Entries;  // 1B (8b) | bucket 内部编码格式。
  uint32_t page_size = 2048;                                       // 4B (32b) | Bucket-Page 单页上限（字节），写入 metadata（F26）。

  /**
   * @brief 校验参数合法性。
   * @return 当 k > 0、w 为 2 的幂且 page_size 不超过 kRocksDBDefaultBlockSize 时返回 true。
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
   * @brief 导出包装层所需的计数数组几何参数（A1、A2 共 2 * w 个 bucket）。
   * @return 对应的 Geometry 实例。
   */
  Geometry ToGeometry() const {
    uint32_t cell_bytes = CCBucketEncodedBytes(bucket_encoding);
    return Geometry{static_cast<uint64_t>(2) * w, cell_bytes, page_size};
  }
};

/**
 * @brief 存在 RocksDB metadata 列族中的 CC 实例元数据。
 * @note 派生量（如 heap 元素个数、ADD 总次数）不落盘，读时推算（F28）。
 */
struct CCMetadata {
  /// @brief 固定大端编码字节数：version(8) + k(4) + w(4) + epsilon(8) + delta(4) + maxloop(4) + enc(1) + page_size(4)。
  static constexpr size_t kEncodedSize = 37;

  uint64_t version = 1;  // 8B (64b) | MVCC 版本号，用于按版本隔离并异步清理旧 subkey。
  CCParams params;       // 编码后 29B (232b)，含 version 共 37B | CC 实例配置参数。

  /**
   * @brief 将元数据按大端定长序列化为 metadata 列族的 value 字节。
   * @param[out] dst 输出缓冲区。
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
   * @brief 从 metadata 列族的 value 字节反序列化元数据并校验合法性。
   * @param input 原始字节切片。
   * @return 解码成功返回 OK，长度不符或参数非法返回 Status::Corruption。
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
