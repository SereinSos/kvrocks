# Kvrocks 与 RocksDB 存储语义及 KV 概念 QA 记录

日期：2026-11-27
范围：记录 TopK 命令经由 Kvrocks 落盘到 RocksDB 过程中的语义转换、KV 分类、`subkey`/`Page`/`Blob` 粒度差异及“记录”与键组成部分的概念区分。

---

## Q1：TopK 命令到 RocksDB 过程中的语义擦除与语义补充

> 提问：我关注到从一条TopK command 到 打到rocksdb，这里在kv rocks 发生了一次语义的擦除，在kv rocks 2 rocksdb的时候发生了一次语义补充（即添加rocksdb的信息）和语义擦除。你如何理解和评价我所述的这部分过程

### 结论

从一条 `TOPK.*` 命令到落盘，确实经历了**一次面向 KV 的语义擦除**，以及**一次面向存储引擎的语义补充与第二次语义擦除**。这是一笔“用分层解耦换通用能力，用读写放大付性能代价”的架构取舍。

### 两层转换机制

1. **第一层（TopK 命令 → Kvrocks 类型层）：语义擦除**
   上层命令带有完整的算法语义（入榜、递增、衰变、踢出、堆维护）。进入类型实现层（如 `CuckooCounter`、`HeavyKeeper` 与 `TopKStore`）后，这些语义被降维成扁平的 `Get`、`MultiGet`、`Put`、`Delete` 和 `WriteBatch`。下层不再感知“只将某个 4 字节计数器加 1”或“只交换堆中两个槽”，只能看到“读写某个 `subkey` 对应的整段字节”。

2. **第二层（Kvrocks → RocksDB）：语义补充 + 第二次语义擦除**
   - **语义补充**：Kvrocks 为每个 `subkey` 附加多租户与生命周期信息——拼装 `InternalKey`（`namespace` + `user_key` + `version`，在 `common/kv_adapter.h` 第 34 行体现为 24 字节固定头部），并按列族将元数据与子键数据分开。进入 RocksDB 后，引擎再附加序列号、墓碑标记（Put/Delete）、WAL 与 SST 归属等持久化及并发控制信息。
   - **第二次语义擦除**：上述所有结构进入 RocksDB 内部后，全部退化为不透明的有序字节串 `Slice(key) -> Slice(value)`。除 Kvrocks 注册的 `CompactionFilter`（用于按 `version` 清理过期或已删数据）外，RocksDB 不理解 `'B'`、`'H'`、`'V'` 的含义，只按字节序排序、缓存和合并。

### 架构评价

**正面价值：**

- **复用存储底座**：擦除上层数据结构语义、补充统一的 `namespace + key + version` 后，TopK 无需自建持久化、崩溃恢复、`DEL` 异步清理、TTL 过期与主从复制。
- **算法与引擎解耦**：替换 CC 或 HK、调整编码或布局时，无需修改 RocksDB 行为。

**负面代价：**

- **增量语义丢失导致写放大**：算法只想改 4 字节计数，但语义擦除后只能 `Put` 整条记录。`Bucket-Blob` 或 `Heap-Blob` 会把未改动的字节反复写进 WAL 与 Compaction。
- **拓扑语义丢失导致读放大与缓存失配**：RocksDB 不理解 TopK 的访问局部性（堆高频更新、桶随机点查），只能按 `key` 字节序组织块缓存。布局拆得过散（如 `Heap-Slot + Scan`）会把单条命令放大成多次点查。
- **语义补充带来固定开销**：每拆出一条独立记录，就要多承担一份 `InternalKey` 头部与 LSM 索引开销。拆分过细时，头部成本会抵消减小 `value` 带来的收益。

### 对当前布局设计的启发

由于语义向下传递后已被擦除，RocksDB 无法替上层优化 TopK 读写模式，只能由 Kvrocks 布局层反向适配 LSM-Tree 的物理特性：

- `Bucket-Page{512/2048}`：在“单次覆写过大”与“subkey 过多”之间取折中粒度。
- `Heap-Fixed`：将高频改动的定长堆元数据（`'H'`）与低频改动的变长原文（`'V'`）拆分存储，减少无谓覆写。
- 1 MiB 单条记录上限：避免大 value 击穿 LSM-Tree 的写缓冲与 Compaction 效率。

---

## Q2：Kvrocks 与 RocksDB 体系下的 KV 分类与关联

> 提问：在kvrocks和rocksdb体系下的kv到底有几种分类呢。它们之间又是如何关联的呢。

### 结论

在 Kvrocks 与 RocksDB 体系下，KV 按层次可分为 **3 层、4 类**；对象内部的全部子记录通过 Metadata 记录中的 **`version`** 字段关联。

### 三层四类 KV 总览

| 层次 | 类别 | Key | Value | 存放位置 |
|---|---|---|---|---|
| 1. Redis 命令层 | 用户逻辑 KV | `user_key`（如 `hot_items`） | 整个逻辑对象（String、Hash 或 TopK） | 概念层，不直接落盘 |
| 2. Kvrocks 模型层 | Metadata KV（每个对象 1 条） | `[namespace][user_key]` | 类型、TTL、**`version`**、结构参数（如 TopK 的 `k`、`w`、`page_size`） | RocksDB `metadata` 列族 |
| 2. Kvrocks 模型层 | Subkey KV（每个对象 0 到 N 条） | **`InternalKey`**：`[namespace][user_key][version][subkey]` | 该子项的实际数据字节 | RocksDB `default`（子键）列族 |
| 3. RocksDB 引擎层 | 物理有序 KV | 上述整段字节串 + 引擎内部序列号与操作类型 | 上述整段 Value 字节串 | MemTable / SST 文件 |

说明：

- **String 类型是特例**：String 只有 1 条 Metadata KV，值直接跟在元数据后，没有 Subkey KV。复杂类型（Hash、List、Set、TopK）采用“1 条 Metadata + N 条 Subkey”结构。
- **`subkey` 是 Key 的后缀，不是独立记录**：它代表大对象内部的局部地址，前置拼接 `namespace + user_key + version`（`common/kv_adapter.h` 第 34 行固定 24 字节头部）后构成 `InternalKey`，再交给 RocksDB 作为 Key。
- **需要按内容点查的上层数据会进入 `subkey`（RocksDB 的 Key）**：在 `common/layouts.h` 中，桶页使用 `subkey = 'B' + page_id`、堆元数据使用 `'H'`、原文使用 `'V' + item_index`、倒排索引使用 `'I' + item 原文`（Value 为 4 字节槽号）。

### 关联方式

```text
用户命令: TOPK.ADD hot_items "apple"
                 │
                 ▼ (1) 用 [ns][hot_items] 查 metadata 列族
┌──────────────────────────────────────────────────────────┐
│ Metadata KV (metadata CF, 每个 user_key 只有 1 条)         │
│   Key:   [ns][hot_items]                                 │
│   Value: type=TopK | ttl | version=42 | k, w, page_size  │
└───────────────────────────────┬──────────────────────────┘
                                │ 取出 version = 42
                                ▼ (2) 拼上不同 subkey，读写 default 列族
┌──────────────────────────────────────────────────────────┐
│ Subkey KV (default CF, 一个 user_key 对应多条)             │
│   Key: [ns][hot_items][42]['B' + page_3]  ──► 桶页字节    │
│   Key: [ns][hot_items][42]['H']           ──► 堆元数据    │
│   Key: [ns][hot_items][42]['V' + 0]       ──► "apple"    │
└──────────────────────────────────────────────────────────┘
```

关联规则有 3 条：

1. **先查 Metadata，再拼 Subkey**：所有读写操作先用 `[ns][user_key]` 查 Metadata，取出当前有效的 `version` 与几何参数（见 `cc/cc_metadata.h` 第 111 行），再把 `version` 拼到每个 `subkey` 前访问 RocksDB。
2. **同一对象的子记录物理相邻**：同一对象的全部 Subkey KV 共享前缀 `[ns][user_key][version]`，按 RocksDB 字节序排列时会聚集在一起。
3. **通过 `version` 实现 O(1) 删除与重建**：执行 `DEL hot_items` 时，Kvrocks 只删除 Metadata 那 1 条记录；后续重建同名对象时分配新 `version`（如 43）。旧 `version`（42）下的子记录立刻对上层失效，由 RocksDB 后台 Compaction 通过 `CompactionFilter` 清理。

### 推荐叙述口径

讨论或编写文档时，将“K”与“V”拆为 4 个固定词：

- **`user_key`**：用户命令中写的对象名（如 `hot_items`）。
- **`subkey`**：对象内部的局部地址（如 `'B' + page_id`、`'H'`、`'V' + item_index`、Hash 的 `field`）。
- **`InternalKey`**：实际写入 RocksDB 的完整 Key，等于 `[ns][user_key][version][subkey]`。
- **`subkey value`**：该 `InternalKey` 对应的 RocksDB Value 字节。

---

## Q3：`subkey`、`Page` 与 `Blob` 的区别

> 提问：哦对了，我还容易搞混subkey，和page，和blob。尤其是page和blob这里——我总是认为它们是一样的，不都是一块空间吗。

### 结论

`Page` 和 `Blob` 在物理上都是 RocksDB 里的一块连续字节（一条 Value），但切分粒度不同：`Blob` 将整个逻辑结构塞进 **1 条** 记录，`Page` 将整个逻辑结构按固定字节上限切成 **N 条** 记录。`subkey` 属于地址机制维度，所有布局落盘后都以 Subkey KV 形式存在。

### 粒度对比

以 `common/layouts.h` 中的实现为例，假设计数数组总计 **64 KiB**（4096 个 16 B 的 bucket），现仅修改其中 **1 个 bucket**：

| 切分策略 | 切分出的 Subkey KV 数量 | `subkey` 格式（`common/layouts.h`） | 改 1 个 bucket 的读写量 | 特征 |
|---|---|---|---|---|
| **Blob**（整块） | 1 条（恒不切分） | `'B'`（第 161 行）或 `'H'`（第 176 行） | 读 64 KiB，写 64 KiB | 记录数最少，总数据越大时单次改动的写放大越严重。 |
| **Page**（定长分页） | N 条（如 `page_size=2048` 切 32 条） | `'B' + 8 B 页号`（第 134 行） | 读 2 KiB，写 2 KiB | 单块大小封顶，改动仅波及所在页，不影响其余 31 页。 |
| **Slot / 逐项 Subkey** | M 条（每项 1 条） | `'H' + 8 B 槽号`（第 193 行）或 `'V' + 4 B 序号`（第 215 行） | 读 1 项，写 1 项 | 单条最轻，但每条均承担 24 B `InternalKey` 头部，全表扫描需多次 Get。 |

---

## Q4：记录、`subkey` 与“不 sub 的 key”的区别

> 提问：记录，和 subkey， 和“不sub的key”有啥区别？

### 结论

三者分别指代**一整行数据（Key + Value）**、**行地址的后半段**和**对象名（行地址的前半段）**。

```text
一整条记录（Record） =  [ 完整 Key (InternalKey) ]                 ──►  [ Value ]
                        ├── [ns][hot_items][version=42] ──┤             └─ 2048 B 桶页字节
                                 ▲                ▲
                           “不 sub 的 key”      版本号
                           (user_key)                     ├── ['B' + 3] ──┤
                                                                 ▲
                                                               subkey
```

| 术语 | 含义 | 是否包含 Value | 在 RocksDB 中的角色 | TopK 示例 |
|---|---|---|---|---|
| **记录（Record）** | 完整的一对 `Key -> Value` | 包含 | 单次 `Get` / `Put` / `Delete` 操作的最小物理单位 | `([ns][hot_items][42]['B'+3] -> 2048 B 桶页)`，或 `([ns][hot_items] -> 元数据)` |
| **“不 sub 的 key”**（`user_key`） | 用户命令中的对象名 | 不包含 | 在 `metadata` 列族中拼 `namespace` 当 Key；在 `default` 列族中仅是 Key 的前半段前缀 | `hot_items` |
| **`subkey`** | 对象内部局部区域的地址后缀 | 不包含 | 不能单独作为 RocksDB 的 Key，必须接在 `[ns][user_key][version]` 后组成 `InternalKey` | `'B' + 3`、`'H'`、`'V' + 0` |

说明：口语中常说“写了 1 条 subkey”，省略了“记录”二字，完整含义是“以该 `subkey` 定位的 1 条完整记录（`InternalKey -> Value`）”。

---

## Q5：为何称 `user_key` 与 `subkey`“不包含 Value”

> 提问：那rocksdb不是kv存储吗。那你写的“subkey”和“不sub的key”不包含value又是几个意思？rocksdb存储层他俩就是个半拉子？

### 结论

RocksDB 中存储的每一条数据都是完整的 `(K, V)` 记录，不存在“半拉子”存储。称 `user_key` 和 `subkey`“不包含 Value”，是因为这两个词本身只指代 `K`（地址）的组成部分，不指代 `V`（内容）。

### 存储等式

1. **`metadata` 列族中的完整 KV 记录**：
   - `K` = `[namespace][user_key]`
   - `V` = 元数据字节（类型、TTL、`version`、参数等）
   - 整条记录 = `(K, V)`

2. **`default` 列族中的完整 KV 记录**：
   - `K` = `[namespace][user_key][version][subkey]`
   - `V` = 该页或该槽的数据字节
   - 整条记录 = `(K, V)`

在 `default` 列族中，单独的 `user_key` 和单独的 `subkey` 各自都只是拼装 `K` 的零件。二者加上 `namespace` 与 `version` 拼成 `InternalKey` 后形成完整的 `K`，再与对应的 `V` 配对，构成 RocksDB 实际读写的一条完整记录。
