/**
 * @file hk_metadata.h
 * @brief HeavyKeeper（HK）算法参数（HKParams）与元数据编解码（HKMetadata）。
 *
 * 元数据独立存放在 RocksDB 的 metadata 列族；不单独存放 heap_size，读时推算（F28）。
 * 本文件仅属于 HK 独有模块，不得与 CC 元数据强行合并。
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
 * @brief HeavyKeeper 算法与物理分页参数（对齐 RedisBloom TopK 语义）。
 */
struct HKParams {
  uint32_t k = 100;           ///< Top-K 榜单长度（最小堆槽数，无冗余槽）。
  uint32_t width = 2000;      ///< 计数矩阵每行的 bucket 数（无 2 的幂限制）。
  uint32_t depth = 7;         ///< 计数矩阵行数（每条 ADD 访问 depth 个 bucket）。
  double decay = 0.9;         ///< 哈希冲突时的指数衰减底数，衰减概率为 decay^count。
  uint32_t page_size = 2048;  ///< Bucket-Page 单页上限（字节），写入 metadata。

  /**
   * @brief 校验参数合法性。
   * @return 当 k/width/depth > 0、decay ∈ (0, 1] 且 page_size <= kRocksDBDefaultBlockSize 时返回 true。
   */
  bool IsValid() const {
    return k > 0 && width > 0 && depth > 0 && std::isfinite(decay) && decay > 0.0 && decay <= 1.0 &&
           page_size <= kRocksDBDefaultBlockSize;
  }

  /**
   * @brief 导出包装层所需的计数矩阵几何参数（共 width * depth 个 8 B bucket）。
   * @return 对应的 Geometry 实例。
   */
  Geometry ToGeometry() const {
    return Geometry{static_cast<uint64_t>(width) * depth, /*cell_bytes=*/8, page_size};
  }
};

/**
 * @brief 存在 RocksDB metadata 列族中的 HK 实例元数据。
 *
 * 定长 32 字节大端布局：
 * [version:8][k:4][width:4][depth:4][decay_ieee754:8][page_size:4]。
 * 不包含 heap_size，读时按非空堆槽数推算（F28）。
 */
struct HKMetadata {
  static constexpr size_t kEncodedSize = 32;

  uint64_t version = 1;  ///< MVCC 版本号，用于按版本隔离并异步清理旧 subkey。
  HKParams params;       ///< HK 实例配置参数。

  /**
   * @brief 将元数据按大端定长序列化为 metadata 列族的 value 字节。
   * @param[out] dst 输出缓冲区。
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
   * @brief 从 metadata 列族的 value 字节反序列化元数据。
   * @param input 原始字节切片。
   * @return 解码成功返回 OK，长度或参数非法返回 Status::Corruption。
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
