# 阶段 2 需求与实现规范：Cuckoo Counter 算法层

日期：2026-11-22
范围：`topk-simulator/mvp/cc/cc_metadata.h`、`topk-simulator/mvp/cc/cuckoo_counter.h` 及阶段 2 单元测试。
依据：`../../current/TODO-特化模拟器v1设计稿-CC.md`、`../../current/CC与HK模拟器设计共识与分歧-v1.md`、`../../material/algo/CuckooCounter/CC_R2_Final/Top-k/CuckooCounter.h`。

## 1 结论

阶段 2 实现 Cuckoo Counter（CC）算法层与元数据编解码，接入阶段 1 完成的 `TopKStore` 与 `ZipfCommandStream`，跑通 `M1`–`M9` 共 9 组布局组合的逻辑成本（`KVStats`）与精度验证。实现严格遵守论文算法 1–4（`maxloop = 0`），修复论文开源代码中的 3 处缺陷，并在第 3 节给出与论文源码的逐项对比表。

## 2 模块实现要求

### 2.1 元数据编解码（`cc/cc_metadata.h`）

- 实现 `CCMetadata::Encode` 与 `Decode`，按大端定长序列化 `version`、`k`、`w`、`epsilon`、`delta`、`maxloop`、`bucket_encoding`、`page_size`。
- `Decode` 必须校验字节总长度与 `CCParams::IsValid()`（`w` 必须为 2 的幂，R14；`page_size <= 16384`）；不合法时返回 `rocksdb::Status::Corruption`。
- 派生量（如当前槽位元素个数、总 `ADD` 次数）不写入 metadata，读时推算（F28）。

### 2.2 8 B Bucket 编码与桶内升级（`cc/cuckoo_counter.h`）

- v1 固定采用论文 8 B 编码（`CCBucketEncoding::k8B_4Entries`），单个 bucket 占 64 位，内含 4 个分层 entry：
  - Entry 0：8 位指纹 + 4 位计数（上限 `15`）
  - Entry 1：8 位指纹 + 4 位计数（上限 `15`）
  - Entry 2：8 位指纹 + 8 位计数（上限 `255`）
  - Entry 3：8 位指纹 + 16 位计数（上限 `65535`）
- 编码必须提供独立纯函数 `EncodeBucket` / `DecodeBucket`，保证往返逐字节一致。
- 计数递增与升级规则：
  - 命中某 entry 后计数加增量，未超当前档位上限时原地更新。
  - 超过当前档位上限时，向更高容量档位升级：若高档位有空槽直接搬入并清空原槽；若高档位已满且存在计数更小的 entry，桶内交换；若高档位所有 entry 计数均更大，触发向另一数组的溢出踢出（`Kick_overflow`），并将原 entry 置 0。
  - 达到最大档位（Entry 3）上限 `65535` 时饱和封顶，不再溢出。

### 2.3 Hash、指纹与读写集合

- Hash 与指纹复用 kvrocks `CuckooFilterHelper`（与 `cf_calibration.h` 同源）：
  - `h1 = HllMurMurHash64A(item.data(), item.size(), 0)`
  - `fp = h1 % 255 + 1`（取值 `1..255`，`0` 保留表示空槽）
  - `h2 = h1 ^ (fp * 0x5bd1e995ULL)`
  - 数组 `A1` 逻辑编号 `cell1 = h1 % w`（范围 `0..w-1`）；数组 `A2` 逻辑编号 `cell2 = w + (h2 % w)`（范围 `w..2w-1`）。
- 读集合规则（R10）：
  - `Add` / `IncrBy` / `Count` 执行前先调 `store_->Prefetch({cell1, cell2})` 批量预取 2 个候选 bucket。
  - 发生踢出时（即使 `maxloop = 0`，仍需读 1 次被踢 entry 在另一数组的备用 bucket），通过 `store_->ReadCell(alt_cell, buf)` 按需单点读取，最多读 `3 + maxloop` 个 bucket。
- 写标脏规则：仅在 bucket 内容实际变化时调用 `store_->WriteCell`；多数 `Add` 仅标脏 1 页，触发溢出踢出最坏标脏 3 页。

### 2.4 命令语义（`Add`、`IncrBy`、`Query`、`Count`、`List`）

- **`Add(item, expelled)`**：执行论文算法 1，取插入/更新后的频次 `est` 更新 `(1+ε)k` 无序槽表；若挤出旧元素，通过 `*expelled` 返回旧元素原文。
- **`IncrBy(item, n, expelled)`**：计数一次加 `n`，按累加后的最终值处理 1 次溢出（开发步骤 P5），不得循环执行 `n` 次算法 1。
- **`Query(item, in_topk)`**：只查 `(1+ε)k` 槽表（开发步骤 P6），不做算法 4 过滤。`Store::kUseIndex` 为 `true` 时调 `store_->ReadIndex`，否则遍历槽表。
- **`Count(item, count)`**：预取并读取 2 个候选 bucket 取匹配指纹的最大计数；若槽表中有该 `item` 则与 `f_now` 对照返回估算频次。
- **`List(out)`**：读出全部非空槽，按论文算法 4 过滤假 top-k 流：
  1. 按 8 位指纹统计槽表内的指纹出现次数。
  2. 按 `f_now` 降序遍历槽表；若某项指纹出现次数大于 1 且 `f_now - f_start < delta`，且已过滤数量小于 `floor(epsilon * k)`，跳过该项。
  3. 输出前 `k` 项 `(item, f_now)`。

### 2.5 `(1+ε)k` 槽表编码与 `Index` 维护

- 总槽数：`total_slots = k + static_cast<uint32_t>(std::ceil(epsilon * k))`。
- 单槽变长字节编码：`[uint32_t item_len][item_len 字节 item 原文][uint32_t f_now][uint32_t f_start]`（整数均用大端编码）。
- 槽表更新与二级索引（`if constexpr (Store::kUseIndex)`）：
  - `item` 已在槽内：更新 `f_now`（保留原 `f_start`），写回对应槽，无需改索引。
  - `item` 不在槽内且有空槽：写入首个空槽（`f_now = est`，`f_start = est`），调用 `WriteIndex(item, slot)`。
  - `item` 不在槽内且槽满、且 `est > min_f_now`：替换 `f_now` 最小的槽，调用 `DeleteIndex(old_item)` 与 `WriteIndex(item, min_slot)`，返回 `old_item` 作为 `*expelled`。

### 2.6 代码纠察红线

1. `cc/cuckoo_counter.h` 与 `cc/cc_metadata.h` 不得出现 `#include <rocksdb/db.h>` 或 `engine::Storage`。
2. 算法层不得调用 `kv.Write` 或 `std::random_device`，随机数必须来自外部注入的 `Rng`。
3. 严禁把过滤上限写死为 `20`（必须用 `epsilon * k`），严禁出现论文源码第 166/173 行的 map 键不一致错误。

---

## 3 MVP 实现与论文源码对比表

对比对象：论文开源实现 `topk-simulator/material/algo/CuckooCounter/CC_R2_Final/Top-k/CuckooCounter.h`（下文简称“论文源码”）。

| 对比维度 | 论文源码（`Top-k/CuckooCounter.h`） | MVP 阶段 2 实现（`cc/cuckoo_counter.h`） | 差异原因与影响 |
|---|---|---|---|
| **1. 内存与存储模型** | 三维常驻内存数组 `node HK[2][MAX_MEM+10][4]`（`:23`），每 entry 用 2 个 `int`（8 B，单桶 32 B） | 通过 `TopKStore<KV, BL, HL, UseIndex>` 落盘到 RocksDB，支持 `Bucket-Page{512/2048}` 与 `Bucket-Blob` | 论文源码只测纯内存精度，无 RocksDB 分页与 I/O 成本模型 |
| **2. 单个 bucket 字节编码** | 未做位压缩，4 个 entry 均用 `int C, FP`（无 4/4/8/16 位分档限制） | 严格按论文第 V.A.3.ii 节 8 B 压缩编码（4 个 entry：8 位指纹 + 4/4/8/16 位计数，含桶内升档与 65535 封顶） | MVP 需按论文真实内存预算（`2 × w × 8 B`）与每页 bucket 密度换算 |
| **3. 数组长度 `w` 与取模** | 2 个数组分别对 `M2 - 1` 与 `M2 + 1` 取模（`:83–84`），非 2 的幂 | `w` 必须为不超过内存预算的最大 2 的幂（R14），两数组均对 `w` 取模 | 保证异或备用桶对称性 `alt(alt(b, fp), fp) == b`（与 Cuckoo Filter 一致） |
| **4. Hash 与指纹函数** | `BOBHash64(1005)`；`FP = H1 >> 56`（可能为 0）；`H2 = H1 ^ FP`（`:80–81`） | 复用 kvrocks `HllMurMurHash64A(seed=0)`；`fp = hash % 255 + 1`（恒非 0）；`h2 = h1 ^ (fp * 0x5bd1e995)` | 复用 kvrocks 已有组件且杜绝指纹为 0 与空槽混淆 |
| **5. 踢出机制与 `maxloop`** | `rehash` 调用被注释（`:119`），2 个候选桶满时直接覆盖计数最小的 entry，无踢出链 | 实现论文算法 1 的踢出逻辑，`maxloop` 可配（v1 取 `0`，溢出/满桶时读第 3 个备用桶） | 还原论文算法 1 完整语义；无踢出版本列为 v2 对照分支（F4） |
| **6. 双数组循环 `break` 行为** | 内层 `break` 只跳出 `j` 循环（`:91–113`），外层 `i` 继续扫 A2，导致新元素可能插 2 次、双命中加 2 次 | 命中或空槽插入成功后立即结束本次插入，单次 `Add` 只写 1 个目标桶（溢出踢出除外） | 修复论文源码意外双写导致的额外脏页与频次翻倍偏差 |
| **7. 计数递增前置条件** | 仅当 `item` 在 `ssummary` 中或计数 `<= ss->getmin()` 时才 `C++`（`:99`） | 按论文算法 1 正常累加计数，不耦合 heap 最小值裁剪计数数组 | 保持计数层与 top-k 槽表解耦，满足 `TOPK.COUNT` 独立查询语义 |
| **8. top-k 结构** | `ssummary` 双向链表结构（`:22`、`ssummary.h`） | `(1+ε)k` 变长槽数组（论文第 III.B 节），支持 `Heap-Blob` 与 `Heap-Slot` | 链表指针无法直接映射 RocksDB 记录；Stream-Summary 格子版留作 v2 |
| **9. Heap 查找方式** | `ss->find(x)` 内存哈希链表查找（`:75`） | 编译期支持 `Scan`（全槽遍历）与 `Index`（`'I' + item => 4 B slot_index` 二级索引） | 量化大 `k` 场景下 `Scan` 与 `Index` 的 RocksDB 读写放大拐点 |
| **10. `TOPK.INCRBY n`** | 无 `IncrBy` 接口，只支持单次 `Insert(x)` 加 1 | 一次加 `n`，按累加后的最终值处理 1 次溢出（P5） | 满足 RedisBloom `TOPK.INCRBY` 命令且避免 CPU 随 `n` 线性增长 |
| **11. 算法 4 假 top-k 过滤** | 存在 3 处 bug 导致过滤实际不生效：`:165` 在 `CNT++` 后写 `q[CNT].thre` 错位 1 格；`:166` 用 `Hash >> 56` 作 map 键而 `:173` 用完整 `Hash` 查找；`:173` 过滤上限写死为 `20` | 全部修复：写同下标 `f_now - f_start`；统一以 8 位指纹作冲突统计键；过滤上限为 `floor(epsilon * k)` | 使论文算法 4 真正生效；因源码过滤失效，精度对照以论文图表为准 |

---

## 4 阶段 2 验收标准

### 4.1 单元测试（新增 `tests/stage2_cc_test.cc`）

1. **Metadata 往返与校验**：`CCMetadata::Encode` / `Decode` 往返一致；非 2 的幂 `w` 返回 `Status::Corruption`。
2. **8 B Bucket 编码往返与升档**：覆盖 4 个 entry 的上限边界（`15`、`15`、`255`、`65535`）、桶内升档交换、65535 饱和封顶与溢出踢出触发。
3. **`TOPK.INCRBY n` 与 `ADD` 语义**：验证一次加 `n` 跨档位升级正确；验证挤出旧元素时 `*expelled` 与 `DeleteIndex` 均正确触发。
4. **算法 4 假 top-k 过滤**：构造 2 个 8 位指纹相同的 item，其中 1 个满足 `f_now - f_start < delta`，验证该项在 `QUERY` 返回 `true` 而在 `LIST` 中被过滤，且过滤总数不超过 `floor(epsilon * k)`。
5. **M1–M9 零副作用验收**：在同一份 10 万条 Zipf 流（`zipf_alpha = 1.0`、`universe_size = 100000`、固定 `seed = 42`）下跑完 `M1`–`M9`：
   - 9 组布局输出的 `Recall`、`Precision`、`ARE` 必须逐项完全一致；
   - 正常输出 9 组的 `KVStats` 对比表（`get_count`、`multiget_calls`、`multiget_keys`、`put_count`、`delete_count`、`write_bytes`）。

### 4.2 阶段 2 默认验证参数

| 参数 | 小预算对照档 | 大预算论文档 |
|---|---|---|
| 内存预算（计数数组） | 64 KiB（`w = 4096`） | 256 KiB（论文 500 KB 预算下最大 2 的幂 `w = 16384`） |
| `k` / `epsilon` / `delta` | `k = 100`、`epsilon = 0.01`、`delta = 10` | `k = 1000`、`epsilon = 0.01`、`delta = 10` |
| `maxloop` / `bucket_encoding` | `0` / 8 B（4 entry） | `0` / 8 B（4 entry） |
| 负载（验证档） | 100000 条 Zipf（`α = 1.0`，`universe = 100000`，`item_len = 13`） | 同左 |
