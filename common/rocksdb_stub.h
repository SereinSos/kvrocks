/**
 * @file rocksdb_stub.h
 * @brief Conditional include header for public RocksDB base types (Status, Slice, WriteBatchBase).
 *
 * Provides minimal stub types matching RocksDB API signatures by default so the standalone in-memory MVP builds without external RocksDB dependencies;
 * define `TOPK_SIM_USE_ROCKSDB=1` when integrating with Kvrocks CMake to switch to real RocksDB public headers with zero signature changes.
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
 * @brief Lightweight stub for rocksdb::Slice to keep binary slice signatures identical in stub mode.
 */
class Slice {
 public:
  Slice() = default;
  Slice(const char *d, size_t n) : data_(d), size_(n) {}
  Slice(const std::string &s) : data_(s.data()), size_(s.size()) {}
  Slice(std::string_view sv) : data_(sv.data()), size_(sv.size()) {}
  Slice(const char *s) : data_(s), size_(std::string_view(s).size()) {}

  /// @return Pointer to the byte buffer.
  const char *data() const { return data_; }
  /// @return Byte length of the slice.
  size_t size() const { return size_; }
  /// @return True if the slice length is 0.
  bool empty() const { return size_ == 0; }
  /// @return Copy-constructed std::string.
  std::string ToString() const { return {data_, size_}; }

 private:
  const char *data_ = "";
  size_t size_ = 0;
};

/**
 * @brief Lightweight stub for rocksdb::Status covering the 5 status codes used by the simulator.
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
 * @brief Lightweight stub base class for rocksdb::WriteBatchBase used for atomic batch commits across layers.
 */
class WriteBatchBase {
 public:
  virtual ~WriteBatchBase() = default;
};

}  // namespace rocksdb

#endif
