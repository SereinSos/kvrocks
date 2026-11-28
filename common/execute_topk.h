/**
 * @file execute_topk.h
 * @brief Unified execution template (ExecuteTopK) for 7 TopK commands and algorithm concept constraints.
 *
 * Shared by the simulator and Kvrocks redis::TopK to guarantee consistent behavior and zero KV side effects.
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

/// @brief The 7 standard TopK command types supported by the simulator.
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
 * @brief Single input command descriptor fed by the driver into ExecuteTopK.
 */
struct TopKCommand {
  CommandType type = CommandType::kAdd;
  std::vector<std::string> items;       ///< Item list carried by the command (ADD / INCRBY / QUERY / COUNT).
  std::vector<uint32_t> increments;     ///< Per-item increments matching items, used only by kIncrBy.
};

/**
 * @brief Logical reply of a single command used by the driver to verify accuracy and outputs.
 */
struct CommandReply {
  std::vector<std::optional<std::string>> expelled;           ///< Items expelled from the heap by ADD / INCRBY.
  std::vector<bool> query_results;                            ///< Membership booleans returned by QUERY.
  std::vector<uint32_t> count_results;                        ///< Estimated counts returned by COUNT.
  std::vector<std::pair<std::string, uint32_t>> list_results; ///< (item, count) pairs returned by LIST.
};

/**
 * @brief Algorithm concept constraining CuckooCounter and HeavyKeeper to expose 5 unified command methods.
 * @tparam Algo Concrete TopK algorithm class.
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
 * @brief Unified template function executing a single TopK command.
 *
 * Write commands (ADD / INCRBY) commit atomically via store.FlushTo(batch) and kv.Write(batch) after processing all items;
 * read commands (QUERY / COUNT / LIST / INFO) neither create a batch nor trigger writes.
 *
 * @tparam KV Storage adapter satisfying KVBackend.
 * @tparam BL Bucket layout policy.
 * @tparam HL Heap layout policy.
 * @tparam UseIndex Whether secondary index is enabled.
 * @tparam Algo Algorithm implementation satisfying TopKAlgorithm.
 * @param cmd Command to execute.
 * @param[in,out] kv KV backend adapter.
 * @param[in,out] store Per-command TopKStore instance.
 * @param[in,out] algo Algorithm instance.
 * @param[out] reply Optional reply container (ignored if nullptr).
 * @return Execution status.
 */
template <KVBackend KV, CellLayout BL, SlotLayout HL, bool UseIndex, TopKAlgorithm Algo>
rocksdb::Status ExecuteTopK(const TopKCommand &cmd,
                            KV &kv,
                            TopKStore<KV, BL, HL, UseIndex> &store,
                            Algo &algo,
                            CommandReply *reply) {
  switch (cmd.type) {
    case CommandType::kReserve:
      // Write valid metadata aligned with the current version to the metadata CF so SubKeyFilter does not drop subkeys during compaction
      return kv.ReserveMetadata();
    case CommandType::kInfo:
      // stub: INFO reads only the metadata CF without invoking algorithm or store layers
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
