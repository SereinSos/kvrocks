/**
 * @file rocksdb_stub.h
 * @brief RocksDB 公开基础类型（Status、Slice、WriteBatchBase）的条件接入头文件。
 *
 * 骨架阶段默认提供与 RocksDB API 同名的最小占位类型，确保 MVP 不依赖外部构建目录即可通过静态检查；
 * 接入 kvrocks CMake 工程时定义 `TOPK_SIM_USE_ROCKSDB=1`，零签名改动切换为真实 RocksDB 公开头文件。
 */
#pragma once

#ifdef TOPK_SIM_USE_ROCKSDB

#include <rocksdb/slice.h>
#include <rocksdb/status.h>
#include <rocksdb/write_batch_base.h>

#else

#include <cstddef>
#include <string>
#include <string_view>

namespace rocksdb {

/**
 * @brief RocksDB Slice 的轻量占位实现，仅用于在骨架阶段保持二进制切片接口签名一致。
 */
class Slice {
 public:
  Slice() = default;
  Slice(const char *d, size_t n) : data_(d), size_(n) {}
  Slice(const std::string &s) : data_(s.data()), size_(s.size()) {}
  Slice(std::string_view sv) : data_(sv.data()), size_(sv.size()) {}
  Slice(const char *s) : data_(s), size_(std::string_view(s).size()) {}

  /// @return 指向字节缓冲区的指针。
  const char *data() const { return data_; }
  /// @return 切片字节长度。
  size_t size() const { return size_; }
  /// @return 长度是否为 0。
  bool empty() const { return size_ == 0; }
  /// @return 拷贝构造的 std::string。
  std::string ToString() const { return {data_, size_}; }

 private:
  const char *data_ = "";
  size_t size_ = 0;
};

/**
 * @brief RocksDB Status 的轻量占位实现，覆盖模拟器所需的 5 种状态码。
 */
class Status {
 public:
  enum class Code { kOk, kNotFound, kCorruption, kNotSupported, kInvalidArgument };

  static Status OK() { return Status(Code::kOk); }
  static Status NotFound(std::string_view msg = {}) { return Status(Code::kNotFound, msg); }
  static Status Corruption(std::string_view msg = {}) { return Status(Code::kCorruption, msg); }
  static Status NotSupported(std::string_view msg = {}) { return Status(Code::kNotSupported, msg); }
  static Status InvalidArgument(std::string_view msg = {}) { return Status(Code::kInvalidArgument, msg); }

  bool ok() const { return code_ == Code::kOk; }
  bool IsNotFound() const { return code_ == Code::kNotFound; }
  bool IsCorruption() const { return code_ == Code::kCorruption; }
  bool IsNotSupported() const { return code_ == Code::kNotSupported; }
  const std::string &msg() const { return msg_; }
  std::string ToString() const {
    const char *prefix = "OK";
    switch (code_) {
      case Code::kOk:
        return "OK";
      case Code::kNotFound:
        prefix = "NotFound";
        break;
      case Code::kCorruption:
        prefix = "Corruption";
        break;
      case Code::kNotSupported:
        prefix = "NotSupported";
        break;
      case Code::kInvalidArgument:
        prefix = "InvalidArgument";
        break;
    }
    return msg_.empty() ? std::string(prefix) : (std::string(prefix) + ": " + msg_);
  }

 private:
  explicit Status(Code c, std::string_view m = {}) : code_(c), msg_(m) {}
  Code code_ = Code::kOk;
  std::string msg_;
};

/**
 * @brief RocksDB WriteBatchBase 的轻量占位基类，用于统一各层原子提交的 batch 参数类型。
 */
class WriteBatchBase {
 public:
  virtual ~WriteBatchBase() = default;
};

}  // namespace rocksdb

#endif
