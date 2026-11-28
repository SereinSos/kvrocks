# 阶段 3 需求与实现规范：HeavyKeeper 算法层

日期：2026-11-22
范围：`topk-simulator/mvp/hk/hk_metadata.h`、`topk-simulator/mvp/hk/heavy_keeper.h`、`topk-simulator/mvp/hk/pr3242_layouts.h`、`topk-simulator/mvp/hk/hk_calibration.h` 及阶段 3 单元测试。
依据：`../../current/TODO-特化模拟器v1设计稿-HK.md`、`../../current/CC与HK模拟器设计共识与分歧-v1.md`、`../../material/algo/HeavyKeeper/heavy-keeper-project/heavykeeper.h`、`../../../kvrocks-topk-pr3242/src/types/topk.cc`。

## 1 结论

阶段 3 实现 HeavyKeeper（HK）算法层、元数据编解码与 PR #3242 前置校准组 `C0`，接入阶段 1 完成的 `TopKStore` 与 `ZipfCommandStream`，在通过 `C0`（414 次 `Get`）校准后跑通 `H1`–`H9` 共 9 组布局组合的逻辑成本（`KVStats`）与精度验证。第 3 节列出 MVP 实现、论文开源源码与 PR #3242 三方逐项对比表。

## 2 模块实现要求

### 2.1 元数据编解码（`hk/hk_metadata.h`）

- 实现 `HKMetadata::Encode` 与 `Decode`，按大端定长序列化 `version`、`k`、`width`、`depth`、`decay`（IEEE 754 `uint64_t` 位表示）、`page_size`。
- `Decode` 必须校验字节总长度与 `HKParams::IsValid()`（`k > 0`、`width > 0`、`depth > 0`、`0 < decay <= 1.0`、`page_size <= 16384`）；不合法时返回 `rocksdb::Status::Corruption`。
- `heap_size` 不写入 metadata，也不单独 `Put` subkey，读时按非空槽数推算（F28）。

### 2.2 8 B Bucket 编码与条件标脏（`hk/heavy_keeper.h`）

- 每个 bucket 固定占 8 B（大端编码）：
  - 前 4 B：`uint32_t fp`（指纹）
  - 后 4 B：`uint32_t count`（计数，0 表示空桶）
- 提供独立纯函数 `EncodeHKBucket` / `DecodeHKBucket`，保证往返逐字节一致。
- 标脏红线（参照 kvrocks `HllSegmentCache`）：
  - 空桶写入、指纹命中累加、或概率衰减触发（`count` 减 1 或替换新指纹）时，调用 `store_->WriteCell` 写回并标脏。
  - 指纹冲突且按 `decay^count` 判定**未触发衰减**时，bucket 字节未变，**不得调用 `store_->WriteCell`**，也不得把对应页标脏。

### 2.3 Hash、指纹、衰减与读写集合

- Hash 与指纹（按行独立 seed，与 RedisBloom 及 PR #3242 一致）：
  - 指纹：`fp = MurmurHash2(item.data(), item.size(), 1919)`（32 位无符号整数）。
  - 第 `row` 行（`0 <= row < depth`）的列下标：`col = MurmurHash2(item.data(), item.size(), row) % width`。
  - 逻辑 bucket 编号：`cell = static_cast<uint64_t>(row) * width + col`（范围 `0 .. depth * width - 1`）。
- 概率衰减：
  - 预计算前 256 项 `decay^c` 查找表（超过 255 时用 `std::pow(decay, count)`），消除热路径浮点幂运算。
  - 使用外部注入的固定种子 `Rng::NextUnitDouble()`（R8）判定 `u < decay_prob`，不得调用 `rand()` 或 `std::random_device`。
- 读集合规则：
  - HK 无踢出链，`Add` / `IncrBy` / `Count` 执行前一次性算出全部 `depth` 个逻辑 `cell`，调用 1 次 `store_->Prefetch(cells)` 全量预取。
  - 单条 `Add` 最坏标脏 `depth` 个页。

### 2.4 命令语义（`Add`、`IncrBy`、`Query`、`Count`、`List`）

- **`Add(item, expelled)`**：等价于 `IncrBy(item, 1, expelled)`。
- **`IncrBy(item, n, expelled)`**：
  1. 预取并逐行更新 `depth` 个 bucket：空桶置 `(fp, n)`；指纹命中加 `n`；冲突时循环最多 `n` 次按 `decay^count` 衰减，若减至 0 则替换为 `(fp, remaining)`。记录 `depth` 行中匹配 `fp` 的最大计数 `max_count`。
  2. 更新 `k` 槽最小堆：
     - `item` 已在堆中：将对应槽频次更新为 `max(old_count + n, max_count)`，向下调整（`SiftDown`）。
     - `item` 不在堆中且堆未满（`heap_size < k`）：写入新槽 `heap_size`，向上调整（`SiftUp`）。
     - `item` 不在堆中且堆已满、且 `max_count > heap[0].count`：记录旧堆顶 `heap[0].item` 到 `*expelled`，用 `(item, max_count)` 覆盖槽 0，向下调整（`SiftDown`）。
- **`Query(item, in_topk)`**：只查 `k` 槽最小堆（无算法 4 过滤）。`Store::kUseIndex` 为 `true` 时调 `store_->ReadIndex`，否则扫描 `k` 个槽。
- **`Count(item, count)`**：若 `item` 在最小堆中则返回堆内计数；否则预取并读取 `depth` 个 bucket，返回匹配 `fp` 的最大计数（未命中返回 0）。
- **`List(out)`**：读取全部非空堆槽，按 `count` 降序排序后返回 `(item, count)`（无算法 4 过滤）。

### 2.5 `k` 槽最小堆编码与 `Index` 同步维护

- 单槽变长字节编码：`[uint32_t item_len][item_len 字节 item 原文][uint32_t count]`（大端编码，不存 `f_start`）。
- `Index` 维护红线（`if constexpr (Store::kUseIndex)`）：
  - 新入堆（堆未满）：调用 `WriteIndex(item, new_slot)`。
  - 替换堆顶（堆已满）：调用 `DeleteIndex(old_top_item)` 与 `WriteIndex(item, 0)`。
  - **`SiftUp` / `SiftDown` 槽位交换**：每当槽 `a` 与槽 `b` 交换内容，必须同步调用 `WriteIndex(item_at_a, a)` 与 `WriteIndex(item_at_b, b)`（单次调整最多 `O(log k)` 条索引写入），保证索引与堆槽下标严格一致。

### 2.6 PR #3242 前置校准（`hk/pr3242_layouts.h`、`hk/hk_calibration.h`）

- 实现 `BucketPr3242Layout` 与 `HeapPr3242Layout`，复现 PR #3242 的字段级独立 subkey 与全量读行为（R3）。
- 用 PR #3242 的校准序列运行 `C0`，核对统计得到的总 `Get` 次数等于 `414`。
- `C0` 校准未通过前，不得采信 `H1`–`H9` 的实验数据。

### 2.7 代码纠察红线

1. `hk/heavy_keeper.h` 与 `hk/hk_metadata.h` 不得出现 `#include <rocksdb/db.h>` 或 `engine::Storage`。
2. 算法层不得调用 `kv.Write`、`rand()` 或 `std::random_device`。
3. 冲突未触发衰减时不得调用 `WriteCell` 或把页标脏。
4. `SiftUp` / `SiftDown` 的每次槽位移动必须同步更新 `Index`，不得遗漏任何被移动元素的槽号。

---

## 3 MVP 实现与论文源码、PR #3242 对比表

对比对象：
- 论文开源源码：`topk-simulator/material/algo/HeavyKeeper/heavy-keeper-project/heavykeeper.h`
- kvrocks 历史实现：`kvrocks-topk-pr3242/src/types/topk.cc`

| 对比维度 | 论文源码（`heavykeeper.h`） | PR #3242（`src/types/topk.cc`） | MVP 阶段 3 实现（`hk/heavy_keeper.h`） | 差异原因与影响 |
|---|---|---|---|---|
| **1. 存储模型** | 纯内存二维数组 `HK[2][MAX_MEM+10]`（`:22`） | 每字段 1 条 subkey，建 key 全量预写，每次 `ADD` 全量读出全量标脏检查 | 经 `TopKStore<KV, BL, HL, UseIndex>` 落盘，支持 `Bucket-Page{512/2048}`、`Bucket-Blob` 与缺页全 0 | 避免 PR #3242 全量读写与小记录开销，量化不同布局成本 |
| **2. 计数矩阵维度** | 写死 `HK_d = 2`（`:15`），每行取模 `M2 - 2*d + 2*j + 3`（`:42`） | 参数化 `width`、`depth`，每行独立对 `width` 取模（`:186`） | 参数化 `width`、`depth`，按内存预算 `width × depth × 8 B` 反推（R9） | 支持与 CC 在相同内存预算下横向对比 |
| **3. Hash 与指纹** | `BOBHash64(1005)`，`FP = H >> 48`（16 位，`:25`、`:39`） | 每行 `MurmurHash2(item, len, row)`；指纹 `MurmurHash2(item, len, 1919)`（32 位，`:94–95`、`:182`） | 沿用 PR #3242 的按行 `MurmurHash2` 与 32 位指纹（固定端序读取） | 与 RedisBloom 及 PR #3242 保持同构，便于 `C0` 校准 |
| **4. 衰减公式** | `HK_b = 1.08`，概率 `1 / floor(1.08^C)`（`:16`、`:51`） | `decay^count` 查找表（`:204–210`，如 `decay = 0.9`） | `decay^count` 查找表 + 溢出回退 `std::pow` | 与 RedisBloom `TOPK.RESERVE` 参数 `decay` 一致 |
| **5. 随机数源** | 全局 `rand()`（`:51`），不可复现 | 冲突内层循环每次新建 `std::random_device` + `std::mt19937`（`:212–214`），不可复现且开销大 | 外部注入固定种子 `Rng`（R8） | 消除内层构造随机设备开销，保证 9 组布局零副作用可复现 |
| **6. 指纹命中递增条件** | 仅当 `mon \|\| c <= ss->getmin()` 时才 `C++`（`:46`） | `:192` 要求 `fp == fp && location != -1`，未入堆元素命中指纹反而误入 decay 分支（bug） | 指纹命中即累加计数，不耦合堆存在状态 | 修复 PR #3242 逻辑缺陷，保证计数数组独立准确 |
| **7. 冲突衰减标脏** | 纯内存直接改数组，无脏页概念 | `:218` 仅 `count--` 到 0 时才置 `is_dirty_buckets = true`，减 1 未归 0 时漏标脏（bug） | 只要 `count` 发生变化就调 `WriteCell` 标脏；未触发衰减时不调 `WriteCell` | 修复漏标脏缺陷，同时保留未衰减不标脏的写优化 |
| **8. top-k 结构与堆维护** | `ssummary` 双向链表（`:21`） | `k` 槽最小堆，但存在 2 处 bug：`:142` `HeapifyUp` 比较号反了；`:240` 堆未满时已存在元素重复插入 | 修正后的 `k` 槽最小堆（`SiftUp` / `SiftDown`），支持 `Heap-Blob` 与 `Heap-Slot` | 修复堆不变量缺陷；`heap_size` 读时推算，省去单独 `Put` |
| **9. Heap 查找方式** | `ss->find(x)` 内存哈希链表（`:36`） | `CheckExistInHeap` 线性扫描（`:164`） | 编译期支持 `Scan` 与 `Index`（`'I' + item => 4 B slot_index`，堆交换同步更新 2 条索引） | 量化 HK 下最小堆交换带来的索引写代价与 `k` 拐点 |
| **10. `TOPK.INCRBY n`** | 无 `IncrBy`，只支持单次 `Insert(x)` | 支持 `increment` 参数（`:178`） | 支持 `IncrBy(item, n, expelled)` | 完整覆盖 RedisBloom 7 条命令 |
| **11. `QUERY` 与 `LIST`** | `work()` 排序全部节点，`Query(k)` 返回第 `k` 名 | `Query` 查堆，`List` 返回按 `count` 降序排列的堆元素 | 同 PR #3242 语义，无 CC 算法 4 过滤 | 与 RedisBloom 标准语义一致 |

---

## 4 阶段 3 验收标准

### 4.1 单元测试（新增 `tests/stage3_hk_test.cc`）

1. **Metadata 往返与校验**：`HKMetadata::Encode` / `Decode` 往返一致；非法 `decay`（`<= 0` 或 `> 1`）返回 `Status::Corruption`。
2. **8 B Bucket 编码与未衰减不标脏**：构造指纹冲突且固定种子下不触发衰减的场景，断言 `FlushTo` 输出 `0` 次 `Put`。
3. **最小堆不变量与 `Index` 同步**：连续执行入堆（未满）、重复元素更新、满堆挤出堆顶与多次 `SiftUp` / `SiftDown` 交换，每步后断言堆顶最小、且全部 `k` 个元素的 `ReadIndex(item)` 与实际槽下标完全一致。
4. **`C0` 前置校准通过**：运行 `RunPr3242Calibration`，断言 `actual_gets == 414`。
5. **H1–H9 零副作用验收与 CC 横向对比**：在与阶段 2 完全相同的 10 万条 Zipf 流和相同内存预算（R9）下跑完 `H1`–`H9`：
   - 9 组布局输出的 `Recall`、`Precision`、`ARE` 逐项完全一致（触发 R6 时跳过与 `Bucket-Blob` 等价的 `Bucket-Page` 组）；
   - 输出 `H1`–`H9` 的 `KVStats` 对比表，并与 CC 的 `M1`–`M9` 并列输出“逻辑 I/O / 写入字节 × 精度”对照数据。

### 4.2 阶段 3 默认验证参数（与阶段 2 同内存预算）

| 参数 | 极小预算档（触发 Blob 优势） | 小预算对照档（同 CC 64 KiB） | 大预算论文档（同 CC 256 KiB） |
|---|---|---|---|
| 内存预算（计数矩阵） | 896 B（`width = 16, depth = 7`） | 64 KiB（`width = 1170, depth = 7`，约 65520 B） | 256 KiB（`width = 4681, depth = 7`，约 262136 B） |
| `k` / `decay` | `k = 10` / `0.9` | `k = 100` / `0.9` | `k = 1000` / `0.9` |
| 负载（验证档） | 100000 条 Zipf（`α = 1.0`，`universe = 100000`，`item_len = 13`） | 同左 | 同左 |
