/**
 * @file execute_topk.h
 * @brief 7 条 TopK 命令的统一执行模板（ExecuteTopK）与算法层 concept 约束。
 *
 * 模拟器和未来 kvrocks 的 redis::TopK 共用此单份流程模板，保证 KV 零副作用与行为一致。
 */
#pragma once

#include <concepts>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "common/kv_adapter.h"
#include "common/layouts.h"
#include "common/rocksdb_stub.h"
#include "common/topk_store.h"

namespace topk_sim {

/// @brief 模拟器支持的 7 条标准 TopK 命令类型。
enum class CommandType {
  kReserve,
  kAdd,
  kIncrBy,
  kQuery,
  kCount,
  kList,
  kInfo,
};

/**
 * @brief 单条输入命令描述，用于驱动层向 ExecuteTopK 喂入负载。
 */
struct TopKCommand {
  CommandType type = CommandType::kAdd;
  std::vector<std::string> items;       ///< 命令携带的元素列表（ADD / INCRBY / QUERY / COUNT）。
  std::vector<uint32_t> increments;     ///< 与 items 一一对应的增量，仅 kIncrBy 使用。
};

/**
 * @brief 单条命令的逻辑返回值，供驱动层核对算法精度与输出。
 */
struct CommandReply {
  std::vector<std::optional<std::string>> expelled;           ///< ADD / INCRBY 被挤出榜单的元素。
  std::vector<bool> query_results;                            ///< QUERY 返回是否在榜内。
  std::vector<uint32_t> count_results;                        ///< COUNT 返回的估算频次。
  std::vector<std::pair<std::string, uint32_t>> list_results; ///< LIST 返回的 (item, count) 榜单。
};

/**
 * @brief 算法层 concept：约束 CuckooCounter 与 HeavyKeeper 对外暴露统一的 5 个命令方法。
 * @tparam Algo 具体的 TopK 算法类。
 */
template <class Algo>
concept TopKAlgorithm = requires(Algo &algo,
                                 rocksdb::Slice item,
                                 uint32_t n,
                                 std::optional<std::string> *expelled,
                                 bool *in_topk,
                                 uint32_t *count,
                                 std::vector<std::pair<std::string, uint32_t>> *list_out) {
  { algo.Add(item, expelled) } -> std::same_as<rocksdb::Status>;
  { algo.IncrBy(item, n, expelled) } -> std::same_as<rocksdb::Status>;
  { algo.Query(item, in_topk) } -> std::same_as<rocksdb::Status>;
  { algo.Count(item, count) } -> std::same_as<rocksdb::Status>;
  { algo.List(list_out) } -> std::same_as<rocksdb::Status>;
};

/**
 * @brief 执行单条 TopK 命令的统一模板函数。
 *
 * 写命令（ADD / INCRBY）在全部 item 执行完毕后，经 store.FlushTo(batch) 与 kv.Write(batch)
 * 一次性原子提交；读命令（QUERY / COUNT / LIST / INFO）不创建批次、不触发写入。
 *
 * @tparam KV 满足 KVBackend 的存储适配器。
 * @tparam BL Bucket 布局策略。
 * @tparam HL Heap 布局策略。
 * @tparam UseIndex 是否启用二级索引。
 * @tparam Algo 满足 TopKAlgorithm 的算法实现。
 * @param cmd 待执行命令。
 * @param[in,out] kv KV 适配器。
 * @param[in,out] store 本条命令专属的 TopKStore 实例。
 * @param[in,out] algo 算法实例。
 * @param[out] reply 可选返回值容器，传 nullptr 时忽略。
 * @return 命令执行状态。
 */
template <KVBackend KV, CellLayout BL, SlotLayout HL, bool UseIndex, TopKAlgorithm Algo>
rocksdb::Status ExecuteTopK(const TopKCommand &cmd,
                            KV &kv,
                            TopKStore<KV, BL, HL, UseIndex> &store,
                            Algo &algo,
                            CommandReply *reply) {
  switch (cmd.type) {
    case CommandType::kReserve:
      // 向 metadata 列族写入与当前 version 对齐的合法元数据，避免 SubKeyFilter 在 compaction 时删除全部 subkey
      return kv.ReserveMetadata();
    case CommandType::kInfo:
      // stub: INFO 只读 metadata 列族，不经过算法层与包装层
      return rocksdb::Status::OK();
    case CommandType::kAdd: {
      for (const auto &item : cmd.items) {
        std::optional<std::string> expelled;
        auto s = algo.Add(item, &expelled);
        if (!s.ok()) return s;
        if (reply != nullptr) reply->expelled.push_back(std::move(expelled));
      }
      auto batch = kv.NewBatch();
      auto s = store.FlushTo(batch);
      if (!s.ok()) return s;
      return kv.Write(batch);
    }
    case CommandType::kIncrBy: {
      for (size_t i = 0; i < cmd.items.size(); ++i) {
        uint32_t inc = (i < cmd.increments.size()) ? cmd.increments[i] : 1;
        std::optional<std::string> expelled;
        auto s = algo.IncrBy(cmd.items[i], inc, &expelled);
        if (!s.ok()) return s;
        if (reply != nullptr) reply->expelled.push_back(std::move(expelled));
      }
      auto batch = kv.NewBatch();
      auto s = store.FlushTo(batch);
      if (!s.ok()) return s;
      return kv.Write(batch);
    }
    case CommandType::kQuery: {
      for (const auto &item : cmd.items) {
        bool in_topk = false;
        auto s = algo.Query(item, &in_topk);
        if (!s.ok()) return s;
        if (reply != nullptr) reply->query_results.push_back(in_topk);
      }
      return rocksdb::Status::OK();
    }
    case CommandType::kCount: {
      for (const auto &item : cmd.items) {
        uint32_t cnt = 0;
        auto s = algo.Count(item, &cnt);
        if (!s.ok()) return s;
        if (reply != nullptr) reply->count_results.push_back(cnt);
      }
      return rocksdb::Status::OK();
    }
    case CommandType::kList: {
      std::vector<std::pair<std::string, uint32_t>> out;
      auto s = algo.List(&out);
      if (!s.ok()) return s;
      if (reply != nullptr) reply->list_results = std::move(out);
      return rocksdb::Status::OK();
    }
  }
  return rocksdb::Status::InvalidArgument("unknown command");
}

}  // namespace topk_sim
