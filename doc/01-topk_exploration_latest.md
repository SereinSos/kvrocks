# Apache Kvrocks 支持 TopK 数据类型的探索方案与实验报告

## 摘要

本文介绍 Apache Kvrocks 引入 TopK 数据类型的联合优化思路、双轨模拟器设计、22 组存储布局编码以及多目标顺序实验标准，并作为后续正式实验数据的汇总报告骨架。

核心设计要点如下：

1. **联合选型视角**：Kvrocks 以 RocksDB 为底层持久化存储引擎，TopK 选型必须把“算法”与“RocksDB 物理布局”作为联合变量，同时考察算法精度、写放大、空间放大、命令延迟与缓存命中率。
2. **双轨验证架构**：模拟器支持进程内内存桩与嵌入式 RocksDB 双轨后端，内置 22 组布局矩阵（`M1`–`M11`、`H1`–`H11`，包含 `Heap-Fixed` 冷热分离布局）、33 列指标体系、单记录 `1 MiB` 硬上限守卫以及前置校准门禁（CA-1 与 CA-2）。
3. **SCOR 五步实验标准**：采用顺序实验策略（Sequential Strategy of Experimentation，简称 `SCOR`），通过两项前置不变性将选型拆分为精度子空间与存储成本子空间，依次完成纸面定界、结构筛选、分轨表征、约束选型与多种子确认。

说明：本文为基于最新模拟器架构与实验标准的完整报告骨架。正式实验结果将在 SCOR 第 1–4 步全部执行完毕后填入对应章节表格。命令规范、元数据合入方案与服务端接口定义见正式 Proposal。

---

## 一、背景与问题界定

社区围绕 TopK 数据类型的技术讨论，核心关注点集中在 RocksDB 持久化存储成本与多租户缓存压力。

### 1.1 社区技术脉络

- **HeavyKeeper（简称 `HK`）提案（PR `#3242`）**：社区提出参照 RedisBloom 的 `HK` 算法实现 TopK 类型。原设计按字段拆分独立子键并在每次写入时全量读取结构，导致高读放大与高写放大，PR 未通过审查。
- **Count-Min Sketch（简称 `CMS`）独立推进**：有贡献者提议将 `CMS` 与 TopK 合并提案。维护者明确两者数据结构与命令语义独立，社区优先推进 `CMS` 实现。
- **Cuckoo Filter 工程参考（提案 `#3079`、PR `#3567`）**：社区通过基于布谷鸟哈希的 Cuckoo Filter 方案，验证了按定长页切分桶数组的子键布局（`Bucket-Page`）、`vendor/murmurhash2.h` 中的 `HllMurMurHash64A` 哈希函数以及 `InternalKey` 元数据管理模式。

### 1.2 问题界定

TopK 数据类型用于在流式数据中以固定空间预算识别频次最高的 `k` 个元素。`Cuckoo Counter`（简称 `CC`）与 `HK` 均能在纯内存场景中完成流式高频计数，但 Kvrocks 的运行约束与纯内存系统存在本质差异：

- **纯内存系统**：主要权衡 CPU 耗时与算法精度，随机访问单桶的内存代价极低。
- **Kvrocks（RocksDB 持久化引擎）**：每次逻辑更新都触发键值编码、预写日志（Write-Ahead Log，简称 `WAL`）写入、MemTable 刷盘（Flush）与后台排序字符串表（Sorted String Table，简称 `SST`）合并（Compaction）；每次读取都受 RocksDB Block Cache 命中率影响。

`CC` 每次 `TOPK.ADD` 最多访问 2 个候选桶，且可直接复用 Cuckoo Filter 已验证的 `Bucket-Page` 分页范式与 `HllMurMurHash64A` 哈希函数。因此，选型必须采用“算法 × 编码 × 存储布局”联合评估框架，以真实存储引擎实测数据为准。

---

## 二、联合优化思路与双轨模拟器架构

模拟器（目录：`topk-simulator/mvp/`）通过编译期模板将算法层、存储包装层与 KV 后端解耦。同一套算法代码可直接运行在低保真内存桩和高保真嵌入式 RocksDB 上。

### 2.1 存储成本拆解

TopK 数据结构在 RocksDB 中的访问成本来自两个独立区域：

1. **元素计数区（Bucket Segment，子键前缀 `'B'`）**：每条 `TOPK.ADD`、`TOPK.INCRBY` 与 `TOPK.COUNT` 均需访问该区域，决定基础的批量页读放大、逻辑写入量与缓存占用。
2. **榜单检索区（Heap Segment，子键前缀 `'H'` / `'I'` / `'V'`）**：维护当前排名前 `k` 的候选元素及其估计频次，决定 `TOPK.LIST`、`TOPK.QUERY` 开销，以及热点更新与元素替换时的写入量。

两区域的读写特征不同，分别选择物理布局策略后再组合成完整方案。

### 2.2 双轨后端与会话隔离

模拟器支持两种编译模式，通过统一接口 `KVBackend`（见 `common/kv_adapter.h`）隔离底层实现：

| 后端模式 | 编译宏与程序入口 | 核心用途 | 保真度保证 |
| --- | --- | --- | --- |
| 内存桩（低保真） | `TOPK_SIM_USE_ROCKSDB=OFF`<br/>`topk-simulator/mvp/build/topk_sim_bench` | 不变性校验、极角结构筛选、精度子空间全网格扫描、逻辑成本与 `1 MiB` 边界粗扫 | 执行完全相同的算法与 `TopKStore` 代码，按固定 24 B `InternalKey` 头部开销计入 `write_bytes`，与真实 RocksDB 逐字节一致 |
| 嵌入式 RocksDB（高保真） | `TOPK_SIM_USE_ROCKSDB=1`<br/>`kvrocks-cuckoo-pr3567/build/topk_sim_bench` | 单实例写放大/空间放大拐点定界、多实例并发穿盘压测、多种子与千万级确认 | 直接链接 `kvrocks_objs`，通过 `IsolatedStorageSession` 为每组方案新建独立 `db_dir` 并加载 `kvrocks.conf` 打开 `engine::Storage`，结束时关闭并清理目录 |

每组实验开始前执行独立预热（`--warmup`），预热结束后重置 `KVStats`、延迟样本与 RocksDB 统计计数器基线，保证实测阶段反映稳态表现。

### 2.3 候选算法与语义基准

模拟器同时内置 `CC` 与 `HK` 两套算法，均严格依赖模板参数 `Store` 访问存储，不直接持有 RocksDB 句柄：

- **Cuckoo Counter（`cc/cuckoo_counter.h`）**：
  - 使用两个定长桶数组（各 `w` 桶，总计 `2 * w` 桶，`w` 为 2 的幂），通过 `HllMurMurHash64A`（种子 `0`）计算主哈希，并用异或部分键布谷鸟哈希定位备用桶。
  - 支持 4 种单桶编码：`8b`（8 B / 4 槽）、`16b`（16 B / 3 槽）、`16b-narrow`（16 B / 3 槽窄低档）与 `12b4`（16 B / 4 槽 × 12 bit 指纹）。
  - 榜单维护 `ceil((1 + epsilon) * k)` 个冗余槽位（默认 `epsilon = 0.01`），并按论文算法 4 使用阈值 `delta = 10` 过滤假 Top-K；默认 `maxloop = 0`（满桶时不循环踢出）。
- **HeavyKeeper（`hk/heavy_keeper.h`）**：
  - 参照 RedisBloom 现行 `src/topk.c` 的 `TopK_Add` 语义实现，固定 `depth = 7`、`decay = 0.9`、单桶 8 B（32 bit 指纹 + 32 bit 计数），`width` 由内存预算换算。
  - 完整实现论文优化 I（满堆仅在 `max_count - heap_min == 1 || heap_min == 0` 时替换堆顶）与论文优化 II（指纹命中时仅在 `in_heap || count <= heap_min` 时递增计数）。
  - 衰减概率按 `pow(decay, count)` 计算，不复现 RedisBloom 在 `count >= 256` 时的分段查找表近似；堆内已有元素仅在 `max_count > entry.count` 时更新并执行 `SiftDown`。

### 2.4 存储布局矩阵（`M1`–`M11`、`H1`–`H11`）

计数区支持 3 种布局，榜单检索区支持 4 种布局，两类算法合计构成 22 组候选方案：

| 方案编号 | 算法 | 计数区布局（`'B'`） | 检索区布局（`'H'` / `'I'` / `'V'`） | 二级索引（`'I'`） |
| --- | --- | --- | --- | --- |
| `M1` / `H1` | `CC` / `HK` | `Bucket-Page{512}` | `Heap-Blob`（整榜 1 条 KV） | 无 |
| `M2` / `H2` | `CC` / `HK` | `Bucket-Page{512}` | `Heap-Slot`（每槽 1 条 KV，线性扫描） | 无 |
| `M3` / `H3` | `CC` / `HK` | `Bucket-Page{512}` | `Heap-Slot`（每槽 1 条 KV） | 启用 |
| `M4` / `H4` | `CC` / `HK` | `Bucket-Page{2048}` | `Heap-Blob`（整榜 1 条 KV） | 无 |
| `M5` / `H5` | `CC` / `HK` | `Bucket-Page{2048}` | `Heap-Slot`（每槽 1 条 KV，线性扫描） | 无 |
| `M6` / `H6` | `CC` / `HK` | `Bucket-Page{2048}` | `Heap-Slot`（每槽 1 条 KV） | 启用 |
| `M7` / `H7` | `CC` / `HK` | `Bucket-Blob`（整表 1 条 KV） | `Heap-Blob`（整榜 1 条 KV） | 无 |
| `M8` / `H8` | `CC` / `HK` | `Bucket-Blob`（整表 1 条 KV） | `Heap-Slot`（每槽 1 条 KV，线性扫描） | 无 |
| `M9` / `H9` | `CC` / `HK` | `Bucket-Blob`（整表 1 条 KV） | `Heap-Slot`（每槽 1 条 KV） | 启用 |
| `M10` / `H10` | `CC` / `HK` | `Bucket-Page{512}` | `Heap-Fixed`（热元数据 `'H'` + 原文 `'V'` 分离） | 无 |
| `M11` / `H11` | `CC` / `HK` | `Bucket-Page{2048}` | `Heap-Fixed`（热元数据 `'H'` + 原文 `'V'` 分离） | 无 |

#### 检索区 4 种布局的读写特征

- **`Heap-Blob`**：全部槽位打包为 1 条 `'H'` 记录。读取全榜仅需 1 次 `Get`，但更新任一元素均需整块重写；随着 `k` 或 `item_len` 增大，单记录体积会逼近并超过 RocksDB 默认 `16 KiB` 的 `block_size`。
- **`Heap-Slot + Scan`**：每个槽独立存为 `'H' + 8 B slot_id` 记录。写入只改单槽，但查找元素与求最小频次槽需扫描全槽，带来高单键 `Gets`。
- **`Heap-Slot + Index`**：在 `Heap-Slot` 基础上增加 `'I' + item => 4 B slot_id` 二级索引。命中元素时可按索引直达槽位；替换或堆调整时需同步更新或删除 `'I'` 记录。
- **`Heap-Fixed`**：按冷热字段拆分榜单。所有槽的 `present` 标志、64 bit 独立元素指纹 `fp`、算法定长计数字段与 `item_index` 打包为定长 `HeapMeta` 存入 1 条 `'H'` 记录；各槽 `item` 原文单独存入 `'V' + 4 B item_index` 记录。
  - `'H'` 记录体积与 `item_len` 无关（`k = 100` 时 CC 约 `2.1 KiB`，HK 约 `1.7 KiB`），长元素高频更新只写 `'H'`，不重写原文。
  - 查找阶段通过独立种子 `0x243F6A8885A308D3ULL` 计算的 64 bit `fp` 比对，单次 10⁶ 命令误判期望约 `5 × 10⁻¹²`。
  - 仅在元素替换（需读回被挤出元素原文）与 `TOPK.LIST`（需批量 `MultiGet` 原文）时访问 `'V'` 记录。

单元素命令在堆层的 KV 操作预期对比如下：

| 命令 | 触发场景 | `Heap-Blob` | `Heap-Fixed` |
| --- | --- | --- | --- |
| `ADD` | 元素在堆中，仅更新计数 | 1 `Get` + 1 `Put` | 1 `Get` + 1 `Put` |
| `ADD` | 触发榜单元素替换 | 1 `Get` + 1 `Put` | 2 `Get` + 2 `Put` |
| `ADD` | 元素不在堆中，未替换 | 1 `Get` | 1 `Get` |
| `QUERY` | 任意 | 1 `Get` | 1 `Get` |
| `LIST` | 任意 | 1 `Get` | 1 `Get` + 1 `MultiGet` |

#### `MultiGet` 批量页读与 `1 MiB` 单记录守卫

- **计数区 `MultiGet`**：`TopKStore::Prefetch` 对候选桶所在页去重。缺失 1 页时发单键 `Get`，缺失 2 页及以上时发 `MultiGet`。同命令流下，`CC` 每次最多读 2 页，`HK`（`depth = 7`）最多读 7 页。
- **`1 MiB` 单记录守卫**：参照 Kvrocks 维护者对单条记录 `1 MiB` 上限的约束（`common/layouts.h` 中 `kMaxSingleRecordBytes = 1 MiB`），运行前由 `MaxSingleRecordBytes` 预检全部布局。超限方案自动跳过，CSV 输出 `<case_id>_INVALID_1MiB` 并在 `notes` 列标注 `INVALID_1MiB`。

### 2.5 前置校准门禁（CA-1 与 CA-2）

正式实验默认开启前置校准（`--calibrate=1`），任一校准未通过则中止运行，防止存储统计口径偏差污染实验结论：

1. **CA-1（Cuckoo Filter 页存储校准，`cc/cf_calibration.h`）**：使用相同读写序列驱动模拟器 `TopKStore + BucketPageLayout` 与 `redis::CuckooPageCache`（`filter_index = 0`），覆盖单页/双页 `Prefetch`、末页短页、缓存命中、已存在全 0 页转 `Delete`、新建全 0 页不写以及随机序列，核对读写次数、每记录精确 `3 B` 的 subkey 长度差（模拟器 `9 B` 对 CF `6 B`）以及“写入相同值不标脏”专项差异。
2. **CA-2（HeavyKeeper C0 校准，`hk/hk_calibration.h`）**：在 `width = 8`、`depth = 7`、`k = 100` 下套用 PR `#3242` 字段级布局执行 1 条 `RESERVE` 与 1 条 `ADD`，断言 `Get = 414`、`Put = 18` 且底层逐字段读回内容逐字节匹配。

注意：正式报告数据不得使用 `--calibrate=0`。跳过校准的运行结果会在 CSV `notes` 列写入 `calibration_skipped`。

### 2.6 33 列评估指标体系与因果关系

模拟器每组运行输出 33 列 CSV 记录，覆盖逻辑操作、算法精度与 RocksDB 物理代价。各层指标之间的因果传导关系如下：

```mermaid
flowchart LR
  L["逻辑 KV 层<br/>gets / mget_keys / puts / write_bytes"]
  WAL["WAL 写入<br/>wal_bytes"]
  FL["MemTable 刷盘<br/>flush_bytes"]
  CMP["后台合并<br/>compaction_write_bytes"]
  WA["写放大比<br/>write_amp"]
  SST["SST 堆积与峰值<br/>sst_bytes_after_flush / peak_sst_bytes"]
  SA["空间放大比<br/>space_amp_after_flush / after_compact"]
  BC["缓存命中率<br/>block_cache_hit_ratio"]
  LAT["命令延迟<br/>p50_us / p99_us"]

  L --> WAL
  L --> FL
  FL --> CMP
  WAL --> WA
  FL --> WA
  CMP --> WA
  FL --> SST
  CMP --> SST
  SST --> SA
  L --> BC
  BC --> LAT
  L --> LAT
  CMP -->|"后台 I/O 与锁竞争"| LAT
```

核心选型指标与口径边界如下（完整 33 列定义见[附录 2.4](#24-33-列-csv-字段完整字典)）：

| 指标分层 | 核心指标 | 计算口径 | 解读边界 |
| --- | --- | --- | --- |
| 算法精度 | `recall`、`precision`、`are` | 末条 `LIST` 与精确基准对比 | 仅 `instances = 1` 时有效；多实例时记为 `NA` 并标注 `multi_instance_accuracy_na` |
| 逻辑 KV | `gets`、`mget_keys`、`puts`、`write_bytes` | 实测阶段累计操作与 `InternalKey + value` 写入字节 | 内存桩与嵌入式 RocksDB 双轨逐字节一致 |
| RocksDB 延迟与缓存 | `p50_us`、`p99_us`、`block_cache_hit_ratio` | 命令耗时分位数与 `HIT / (HIT + MISS)` | `instances = 1` 时数据常驻 MemTable，`block_cache_hit_ratio` 不可横向比较（标注 `single_instance_cache_hit_uncomparable`） |
| RocksDB 写放大 | `compaction_write_bytes`、`write_amp` | `write_amp = (wal + flush + compact) / write_bytes` | 不得脱离绝对 `write_bytes` 单独比较 `write_amp` 比值 |
| RocksDB 空间放大 | `space_amp_after_flush`、`space_amp_after_compact`、`peak_sst_bytes` | Flush 后 / 全量 Compact 后 SST 字节除以 `PrimarySubkey` 逻辑数据字节；`peak_sst_bytes` 取每 10% 采样与 Flush 后最大值 | `space_amp_after_compact` 仅在开启 `--full-compact=1` 时采样，否则为 `NA` |
| 内存预算分解 | `counter_bytes`、`heap_bytes` | 计数区与榜单区理论占用字节 | 同预算跨算法对比时，两者总内存差超过 1% 触发告警 |

---

## 三、实验方法论：SCOR 五步顺序策略与纸面定界

为避免高维笛卡尔积带来的组合爆炸，实验遵循 `doc/14-多目标实验设计与纸面定界操作手册.md` 定义的“SCOR 顺序实验 + 多保真度漏斗 + 帕累托约束决策”标准。

### 3.1 双子空间解耦依据

直接对 `(4 种 CC 编码 × 11 种布局) + (1 种 HK × 11 种布局)` 做全因子实验会产生 55 组方案。利用以下两项前置不变性，可将问题拆分为精度子空间（5 组）与存储成本子空间（22 组）：

1. **不变性 1（布局不影响精度）**：相同算法、命令流与随机种子下，仅改变计数区分页或榜单键值布局不改变算法内部计数与淘汰状态。`M1`–`M11` 应输出完全一致的 `recall`、`precision`、`are`；`H1`–`H11` 同理。
2. **不变性 2（同预算下 CC 编码不影响页访问次数）**：固定 `budget` 与 `page_size` 时，`8b` 与 `12b4`/`16b`/`16b-narrow` 的总字节数与总页数相同，逻辑读写放大可由单一代表编码（`12b4`）测出。

拆分后带来三项收益：

- 候选方案从乘法组合（55 组）降为加法组合（5 组精度 + 22 组存储，经第 1 步筛选后仅留约 4–6 组进入 RocksDB）。
- 精度扫描（轨道 A）全程留在内存桩执行，速度比嵌入式 RocksDB 快 10 倍以上且精度逐位等价。
- 工况变量按目标隔离：精度轨道只扫 `budget`、`universe`、`alpha`、`k`；存储轨道只扫 `Q_heap`（`k × item_len`）、`workload`、`Q_dirty`（`budget`）与 `Q_cache`（多实例穿盘）。

### 3.2 参数纸面定界与全工况水平表

所有扫描水平必须先按源码公式推导出有效下界 `low`、机制拐点 `mid` 与有效上界 `high`，不得从触发下限截断或预算失衡的无效点起扫。

以计数区预算 `--budget` 为例，依据 `bench_main.cc` 中的 `MakeCCParams` 与 `MakeHKParams`：
- CC 实际字节为 `2 × bit_floor(max(1, floor(budget / (2 × cell_bytes)))) × cell_bytes`。
- HK 实际字节为 `56 × max(1, floor(budget / 56))`（固定 `depth = 7`）。

若取非 2 的幂（例如 `448 B`），CC 会因向下取 2 的幂损失 `192 B`（两侧内存差 `42.9%`），导致对比失真。因此 `--budget` 必须取 2 的幂：精度实验有效下界为 `512 B`（两侧内存差 `1.6%`），分页成本实验有效下界为 `4 KiB`（`512 B` 页有 8 页、`2048 B` 页有 2 页）。

全部外部工况变量的纸面定界与推荐扫描水平如下：

| 工况变量（CLI 参数） | 关键复合量与公式 | 有效下界 `low` | 机制拐点 `mid` | 有效上界 `high` | 推荐扫描水平 |
| --- | --- | --- | --- | --- | --- |
| `--budget` | `Q_fp = U / (w × F)`；`Q_dirty ≈ min(1, t × S / B)` | 精度：`512 B`；成本：`4 KiB` | `U = 10⁵, k = 100` 下 `16–64 KiB` | `256 KiB`（上限 `1 MiB`） | `512 B, 4 KiB, 16 KiB, 64 KiB, 256 KiB` |
| `--k` 与 `--item-len` | CC `Heap-Blob`：`4 + ceil(1.01k) × (L + 16)`；CC `Heap-Fixed` `'H'`：`4 + ceil(1.01k) × 21` | `k = 10, L = 13 B`（`Q_heap = 323 B`） | `Q_heap ≈ 16 KiB`（`L = 13 B` 时 `k ≈ 559`；`L = 128 B` 时 `k ≈ 112`） | `k = 1000, L = 256 B`（`Q_heap ≈ 275 KiB < 1 MiB`） | 沿 `Q_heap` 取 `P1`–`P6`（见第 5.2 节） |
| `--universe` | `Q_fp = U / (w × F)`；`Q_cap = U / 总槽数` | `10⁴`（远大于最大 `k = 1000`） | `64 KiB` + `12b4` 下 `U ≈ 10⁵–10⁶` | `10⁷` | `10⁴, 10⁵, 10⁶, 10⁷` |
| `--alpha` | 头部计数饱和度与 HK 改写行数比例 | `0.6`（尾部平缓） | `1.0`（标准长尾） | `1.4`（高集中度热点） | `0.6, 1.0, 1.4` |
| `--workload` | `write-heavy`（90/5/4/1）与 `read-heavy`（10/40/40/10） | `read-heavy` | 无中间档 | `write-heavy` | `write-heavy`, `read-heavy` |
| `--instances`、`--block-cache-mb`、`--write-buffer-mb` | `Q_cache = instances × (counter + heap) / block_cache` | 单实例 `instances = 1` | `Q_cache = 1` | 穿盘压测 `instances = 2000, threads = 8, bc = 64 MiB, wb = 16 MiB`（`Q_cache ≥ 2.0`） | 单实例与穿盘档两级 |
| `--commands`、`--warmup` | 稳态有效 `ADD` 样本数 | `200K` / `20K`（筛选） | `1M` / `100K`（表征，`read-heavy` 可设 `200K` 预热） | `10M` / `1M`（压轴确认） | `200K`、`1M`、`10M` |

### 3.3 SCOR 五步顺序实验总览

```mermaid
flowchart TD
    S0["第 0 步：纸面定界与前置门禁<br/>定约束、算边界、开启 CA-1 与 CA-2 校准"]
    S1["第 1 步（S 筛选）：不变性验证 + 极角结构淘汰<br/>内存桩验解耦，极角筛选 22 组布局"]
    S2A["第 2 步轨道 A（C 表征）：精度子空间<br/>全程内存桩，扫 budget × universe × alpha"]
    S2B1["第 2 步轨道 B1（C 表征）：逻辑成本粗扫<br/>内存桩扫 P1–P6 × workload 与 1 MiB 边界"]
    S2B2["第 2 步轨道 B2（C 表征）：RocksDB 单实例拐点<br/>高保真精扫 write_amp / space_amp / P50 / P99"]
    S2B3["第 2 步轨道 B3（C 表征）：RocksDB 多实例穿盘<br/>Q_cache > 1 测真实缓存命中、Compaction 与尾延迟"]
    S3["第 3 步（O 选型）：子空间合并与约束决策<br/>拼接达标算法编码与优胜布局，定切换线"]
    S4["第 4 步（C 确认）：多种子 + 10M 压轴复核<br/>3–5 种子验稳定性，解析 LOG 统计并归档"]

    S0 --> S1
    S1 --> S2A
    S1 --> S2B1
    S2B1 --> S2B2
    S2B2 --> S2B3
    S2A --> S3
    S2B3 --> S3
    S3 --> S4
```

第 0 步前置门禁统一锁定以下硬约束与固定超参：

- **硬约束**：不得触发 `INVALID_1MiB`；生产标准工况（`budget = 64 KiB`、`universe = 10⁵`、`alpha = 1.0`）下满足 `Recall ≥ 0.98`、`ARE ≤ 0.05`。
- **目标优先级**：`write_amp` 与 `compaction_write_bytes` > `p99_us` 与 `p50_us` > `space_amp_after_flush` 与 `peak_sst_bytes`。
- **固定超参**：CC `epsilon = 0.01`、`delta = 10`、`cc_maxloop = 0`（编码专项对照补测 `1`）；HK `depth = 7`、`decay = 0.9`；随机种子默认 `seed = 42`。

---

## 四、第 1 步（S 筛选）：不变性验证与极角结构淘汰

本阶段全部在**内存桩**上执行，目的是验证两项解耦不变性成立，并在“对潜在输方最有利的极角工况”中区分**结构淘汰**（永久剪枝）与**条件淘汰**（保留至第 2 步标定拐点）。

### 4.1 实验设计

| 实验项 | 目标 | 方案范围 | 关键参数 | 通过与剪枝标准 |
| --- | --- | --- | --- | --- |
| `S1-inv-layout` | 验证不变性 1（布局不影响精度） | `M1`–`M11`、`H1`–`H11` | 基准点 `B0`（`budget=64 KiB, k=100, U=10⁵, alpha=1.0, L=13 B, 200K/20K`） | `M1`–`M11` 精度完全一致；`H1`–`H11` 精度完全一致 |
| `S1-inv-enc` | 验证不变性 2（编码不影响页访问次数） | `M1`（4 种 CC 编码） | `B0` 下分别运行 `8b`、`16b`、`16b-narrow`、`12b4` | 4 组 `mget_keys`、`puts`、`write_bytes` 差异均 ≤ 5% |
| `S1-prune-bblob` | 极角检验 `Bucket-Blob` | `M7`–`M9` 对 `M1`–`M3`；`H7`–`H9` 对 `H1`–`H3` | 极小分页成本角：`budget = 4 KiB`（仅 8 个 512 B 页） | 若 `4 KiB` 下 `Bucket-Blob` 逻辑读写仍劣于 `Bucket-Page{512}`，判为结构淘汰 |
| `S1-prune-scan` | 极角检验 `Heap-Slot + Scan` | `M2`/`M5`、`H2`/`H5` 对 `Index` 与 `Heap-Fixed` | 极角 1：`read-heavy, k=10`；极角 2：`write-heavy, k=1000` | 仅在所有逻辑目标上均被同一方案支配时永久淘汰，否则保留 |

### 4.2 实测结果与筛选台账（待填入）

| 实验编号 | 验证或对比对象 | 实测关键指标（`recall` / `are` / `gets` / `mget_keys` / `write_bytes`） | 判定结果（通过 / 结构淘汰 / 条件保留） | 依据与备注 |
| --- | --- | --- | --- | --- |
| `S1-inv-layout` | `M1`–`M11` / `H1`–`H11` | 待实测 | 待判定 | — |
| `S1-inv-enc` | `M1`（4 种 CC 编码） | 待实测 | 待判定 | — |
| `S1-prune-bblob` | `M7`–`M9`、`H7`–`H9` | 待实测 | 待判定 | — |
| `S1-prune-scan` | `M2`/`M5`、`H2`/`H5` | 待实测 | 待判定 | — |

---

## 五、第 2 步（C 表征）：双子空间分轨实验

第 1 步通过后，精度子空间（轨道 A）与存储成本子空间（轨道 B1 → B2 → B3）并行推进，精确定位每一类条件翻盘拐点。

### 5.1 轨道 A：精度子空间（全程内存桩）

固定布局 `M1`（CC）与 `H1`（HK），在内存桩上完成全网格精度表征（`commands = 1,000,000`、`warmup = 100,000`、`k = 100`、`item_len = 13 B`、`write-heavy`）：

1. **`budget × universe` 主网格**：`budget` 取 `512 B`、`4 KiB`、`16 KiB`、`64 KiB`、`256 KiB`（5 档），`universe` 取 `10⁴`、`10⁵`、`10⁶`、`10⁷`（4 档），`alpha = 1.0`。每个网格点跑 `H1` 与 `M1` 的 4 种编码（`8b`、`16b`、`16b-narrow`、`12b4`），共 100 组运行。
2. **偏斜度与踢出循环边界**：固定 `budget = 64 KiB`，在 `universe = 10⁵` 与 `10⁶` 下扫描 `alpha = 0.6, 1.0, 1.4`，并对比 `cc_maxloop = 0` 与 `1`。

#### 轨道 A 达标边界汇总表（待填入）

| `budget` | `universe` | `alpha` | 达标方案集合（`Recall ≥ 0.98` 且 `ARE ≤ 0.05`） | CC 最优编码（`Recall` / `ARE`） | `HK` 表现（`Recall` / `ARE`） | 精度胜出边界说明 |
| ---: | ---: | ---: | --- | --- | --- | --- |
| `512 B` | `10⁴`–`10⁷` | `1.0` | 待实测 | 待实测 | 待实测 | — |
| `4 KiB` | `10⁴`–`10⁷` | `1.0` | 待实测 | 待实测 | 待实测 | — |
| `16 KiB` | `10⁴`–`10⁷` | `1.0` | 待实测 | 待实测 | 待实测 | — |
| `64 KiB` | `10⁴`–`10⁷` | `0.6 / 1.0 / 1.4` | 待实测 | 待实测 | 待实测 | — |
| `256 KiB` | `10⁴`–`10⁷` | `1.0` | 待实测 | 待实测 | 待实测 | — |

### 5.2 轨道 B1：逻辑存储与 `1 MiB` 边界粗扫（内存桩）

沿复合量 `Q_heap` 选取 6 个代表点（覆盖 `323 B` 至 `275 KiB`），在 `write-heavy` 与 `read-heavy` 两种负载下粗扫第 1 步留存布局的全部逻辑读写（固定 `budget = 64 KiB`、`universe = 10⁵`、`alpha = 1.0`、`cc_encoding = 12b4`）：

| 点号 | `k` | `item_len` | CC `Heap-Blob` 约值 | CC `Heap-Fixed` `'H'` 约值 | 考察机制 |
| --- | ---: | ---: | ---: | ---: | --- |
| `P1` | `10` | `13 B` | `0.3 KiB` | `0.2 KiB` | 极小堆下界 |
| `P2` | `100` | `13 B` | `2.9 KiB` | `2.1 KiB` | 标准短元素基准 |
| `P3` | `100` | `128 B` | `14.5 KiB` | `2.1 KiB` | 逼近 `16 KiB` 数据块拐点（长元素） |
| `P4` | `500` | `13 B` | `14.6 KiB` | `10.6 KiB` | 逼近 `16 KiB` 数据块拐点（大 `k`） |
| `P5` | `1000` | `13 B` | `29.3 KiB` | `21.2 KiB` | 越过 `16 KiB` 拐点，对比 `Heap-Fixed` 与 `Heap-Slot` |
| `P6` | `1000` | `256 B` | `275.0 KiB` | `21.2 KiB` | 极端大 `Q_heap` 上界与 `1 MiB` 边界安全裕度 |

#### 轨道 B1 帕累托筛选表（待填入）

| 负载点 | `workload` | 进入帕累托前沿的留存方案 | `gets` / `mget_keys` 最优方案 | `write_bytes` 最优方案 | 本点淘汰方案与原因 |
| --- | --- | --- | --- | --- | --- |
| `P1`–`P6` | `write-heavy` | 待实测 | 待实测 | 待实测 | — |
| `P1`–`P6` | `read-heavy` | 待实测 | 待实测 | 待实测 | — |

### 5.3 轨道 B2：单实例 RocksDB 拐点定界（高保真）

将轨道 B1 留存的 4–6 组非支配方案（预计覆盖 `M1`、`M3`、`M4`、`M10`、`M11` 及 `H1`、`H10`）送入嵌入式 RocksDB，沿 `P1`–`P6` 在 `write-heavy` 与 `read-heavy` 下实测真实物理写放大、空间放大与单实例延迟。

说明：开启 `FULL_COMPACT=1`（通过 `.env` 计划文件或直接向 `topk_sim_bench` 传 `--full-compact=1`）采集全量压缩后的 `space_amp_after_compact`。本阶段仅使用写放大、空间放大与延迟指标，不得比较单实例 `block_cache_hit_ratio`。

#### 轨道 B2 单实例 RocksDB 实测汇总表（待填入）

| 负载点 / `workload` | 方案 | `write_bytes` | `compaction_write_bytes` | `write_amp` | `space_amp_after_flush` | `space_amp_after_compact` | `peak_sst_bytes` | `p50_us` | `p99_us` |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `P1`–`P6` | 待填入留存方案 | 待实测 | 待实测 | 待实测 | 待实测 | 待实测 | 待实测 | 待实测 | 待实测 |

### 5.4 轨道 B3：多实例并发穿盘表征（高保真）

在标准点（`P2`）与长元素点（`P3` 或 `P5`）上构造多租户穿盘工况，验证工作集超过 RocksDB Block Cache（`Q_cache > 1`）时的真实缓存命中率、后台 Compaction 写入、并发吞吐与尾延迟：

- **穿盘参数**：`instances = 2,000`、`threads = 8`、`block_cache = 64 MiB`、`write_buffer = 16 MiB`、`commands = 1,000,000`、`warmup = 100,000`、`budget = 64 KiB`、`write-heavy`，关闭历史 WAL 归档。
- **统计日志校验**：使用 `topk-simulator/mvp/run_plan_stats.env` 运行，并通过 `python3 topk-simulator/mvp/scripts/ch/parse_rocksdb_log.py <结果目录>` 核对 `block_cache_hit_ratio < 0.90`、`flush_bytes > 0`、`compaction_write_bytes > 0`，确认已有效打穿缓存。

#### 轨道 B3 多实例穿盘实测汇总表（待填入）

| 负载点 | 方案 | `write_bytes` | `compaction_write_bytes` | `write_amp` | `block_cache_hit_ratio` | `space_amp_after_flush` | `peak_sst_bytes` | `p50_us` | `p99_us` | 吞吐（`ops/sec`） |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `P2`（`k=100, L=13 B`） | 待填入留存方案 | 待实测 | 待实测 | 待实测 | 待实测 | 待实测 | 待实测 | 待实测 | 待实测 | 待实测 |
| `P3` / `P5`（长元素或大 `k`） | 待填入留存方案 | 待实测 | 待实测 | 待实测 | 待实测 | 待实测 | 待实测 | 待实测 | 待实测 | 待实测 |

---

## 六、第 3 步（O 选型）与第 4 步（C 确认）：合并决策与压轴复核

本阶段先按 $\varepsilon$-约束合并轨道 A 与轨道 B 的结论，确定工程推荐方案与切换规则，再通过多种子与千万级穿盘压测验证结论稳定性。

### 6.1 子空间合并与 $\varepsilon$-约束决策

按业务负载划定 3 个决策区间，逐区间先用轨道 A 做精度硬约束过滤，再用轨道 B 在帕累托前沿上选定存储布局：

| 业务区间 | 区间定义 | 精度达标 `(算法, 编码)` | 成本前沿最优布局 | 是否需要布局切换规则 |
| --- | --- | --- | --- | --- |
| 区间 1（常规生产） | `budget ≥ 64 KiB`、`U ≤ 10⁶`、`k ≤ 100`、`item_len ≤ 64 B` | 待合并 | 待合并 | 待判定 |
| 区间 2（大榜单或长元素） | `budget ≥ 64 KiB`、`Q_heap > 16 KiB`（如 `k ≥ 500` 或 `item_len ≥ 128 B`） | 待合并 | 待合并 | 待判定 |
| 区间 3（极小预算或超大基数） | `budget ≤ 16 KiB` 或 `U ≥ 10⁶` | 待合并 | 待合并 | 待判定 |

切换策略判据：若单一布局（例如 `Heap-Fixed`）在区间 1 与区间 2 全部核心指标上落后幅度均不超过 15%，采用单一布局以降低服务端实现复杂度；若 `Heap-Blob` 在短元素读多场景优势超过 15% 且 `Heap-Fixed` 或 `Heap-Slot` 在大 `Q_heap` 场景优势超过 30%，则按 `Q_heap` 阈值定义切换规则。

### 6.2 多种子复跑与 10M 穿盘压轴复核

1. **边界两侧多种子复跑**：针对关键拐点两侧（如 `P2`、`P3` 及穿盘点），对终选方案与亚军方案各运行 3–5 个随机种子（`--seed=42,101,202,303,404`），统计均值与极差。有效差异门槛：计数与字节差距 > 5%；延迟均值差距 > 10% 且超过种子间极差。
2. **10M 穿盘压轴对照**：在穿盘配置（`instances = 2,000`、`threads = 8`、`block_cache = 64 MiB`、`write_buffer = 16 MiB`）下将命令数提升至 `10,000,000`（预热 `1,000,000`），对比终选方案与基线方案。
3. **异常标记与图表归档**：检查 CSV `notes` 列不含 `bg_wait_timeout` 与 `calibration_skipped`，用 `parse_rocksdb_log.py` 核对 MemTable 与 SST 分层命中分布，并执行 `topk_bench.sh plot` 生成离线交互式 HTML 报告。

警告：`scripts/ch/topk_bench.sh` 在 `--fresh` 模式下会清理同标签旧目录。每组确认实验必须通过 `--exp=<唯一编号>` 指定独立目录，避免覆盖已有结果。

#### 第 4 步压轴复核汇总表（待填入）

| 复核项 | 对比方案 | 种子集合或命令规模 | `write_bytes`（均值 / 极差） | `compaction_write_bytes` | `write_amp` | `block_cache_hit_ratio` | `p50_us` / `p99_us` | `notes` 校验 |
| --- | --- | --- | --- | ---: | ---: | ---: | --- | --- |
| 边界多种子复跑 | 终选 vs 亚军 | `42,101,202,303,404` | 待实测 | 待实测 | 待实测 | 待实测 | 待实测 | 待核对 |
| 10M 穿盘压轴 | 终选 vs 基线 | `10M / 1M` | 待实测 | 待实测 | 待实测 | 待实测 | 待实测 | 待核对 |

---

## 七、总结论与适用边界（待定稿）

完成第 1–4 步全部正式实验后，本节按以下 4 项结构填入最终工程选型结论：

1. **推荐算法与桶编码**：给出生产预算区间内选定的算法、编码格式与超参默认值。
2. **推荐存储布局与切换策略**：明确计数区分页尺寸（`512 B` 或 `2048 B`）与榜单检索区方案（单一布局或按 `Q_heap` 阈值切换）。
3. **适用边界**：明确极小预算、超大唯一元素数（`U ≥ 10⁶`）及超长元素的精度与单记录限制。
4. **后续服务端验证项**：合入 Kvrocks Server 后需补充突发热点漂移（非平稳流）、多元素批量 `TOPK.ADD` 与穿透 OS Page Cache 的裸盘直读 I/O 压测。

---

## 附录

### 附录 1：存储编码与字段字节布局

以下全部字节布局采用大端序（Big-Endian，简称 `BE`），源码依据为 `common/layouts.h`、`common/heap_fixed.h`、`common/topk_store.h`、`common/kv_adapter.h`、`cc/cc_metadata.h`、`cc/cuckoo_counter.h`、`hk/hk_metadata.h` 与 `hk/heavy_keeper.h`。

#### 1.1 `Metadata` 列族

##### Kvrocks 公共 Metadata 头

```text
              +------+--------+---------+------+
              | type | expire | version | size |
ns_key =>     +------+--------+---------+------+
              | 1B   | 8B     | 8B      | 8B   |
              +------+--------+---------+------+
```

##### CC 元数据 `CCMetadata`（定长 37 B；复用公共头 `version` 后合计 54 B）

```text
              +---------+----+----+---------+-------+---------+-----------------+-----------+
              | version | k  | w  | epsilon | delta | maxloop | bucket_encoding | page_size |
ns_key =>     +---------+----+----+---------+-------+---------+-----------------+-----------+
              | 8B      | 4B | 4B | 8B      | 4B    | 4B      | 1B              | 4B        |
              +---------+----+----+---------+-------+---------+-----------------+-----------+
```

##### HK 元数据 `HKMetadata`（定长 32 B；复用公共头 `version` 后合计 49 B）

```text
              +---------+----+-------+-------+-------+-----------+
              | version | k  | width | depth | decay | page_size |
ns_key =>     +---------+----+-------+-------+-------+-----------+
              | 8B      | 4B | 4B    | 4B    | 8B    | 4B        |
              +---------+----+-------+-------+-------+-----------+
```

说明：将 `page_size` 持久化在每个 Key 的元数据中，使读取始终按创建时锁定的分页尺寸计算页号与页内偏移。后续调整默认 `page_size` 时，已落盘旧 Key 仍能正确解码。

#### 1.2 `PrimarySubkey` 列族通用 `InternalKey` 外框与子键前缀

计数层（`'B'`）、榜单元数据或槽层（`'H'`）、二级索引层（`'I'`）与 `Heap-Fixed` 原文层（`'V'`）记录均存于 `ColumnFamilyID::PrimarySubkey`：

```text
+-----------------------------------+---------+------------------------+
| ns_key (ns_len + ns + [slot] + k) | version | subkey                 |
+-----------------------------------+---------+------------------------+
| var                               | 8B (BE) | prefix(1B) + payload   |
+-----------------------------------+---------+------------------------+
```

说明：Kvrocks `InternalKey` 在默认命名空间 `"__namespace"` 下的固定头部为 `24 B`（`1 B ns_len + 11 B "__namespace" + 4 B key_len + 8 B version`）。内存桩与嵌入式 RocksDB 均按 `24 + user_key.size() + subkey.size()` 计入键长度。

#### 1.3 计数区（Bucket Segment，`'B'` 前缀）

##### `Bucket-Page{512}` 与 `Bucket-Page{2048}` 记录布局

```text
Key (subkey = 9B):
+--------+-------------+
| 'B'    | page_id     |
+--------+-------------+
| 1B     | 8B (BE)     |
+--------+-------------+

Value (Bucket-Page{512}, 每页上限 512 B):
+----------+----------+-----+------------+
| bucket_0 | bucket_1 | ... | bucket_n-1 |   8b 编码：n = 64 桶/页
+----------+----------+-----+------------+   16b / 16b-narrow / 12b4：n = 32 桶/页
| cell_B   | cell_B   | ... | cell_B     |   （末页按实际桶数截断；全 0 页删除不落盘）
+----------+----------+-----+------------+

Value (Bucket-Page{2048}, 每页上限 2048 B):
+----------+----------+-----+------------+
| bucket_0 | bucket_1 | ... | bucket_n-1 |   8b 编码：n = 256 桶/页
+----------+----------+-----+------------+   16b / 16b-narrow / 12b4：n = 128 桶/页
| cell_B   | cell_B   | ... | cell_B     |
+----------+----------+-----+------------+
```

##### `Bucket-Blob` 记录布局（`M7`–`M9`、`H7`–`H9`）

```text
Key (subkey = 1B):
+--------+
| 'B'    |
+--------+
| 1B     |
+--------+

Value (定长 total_cells × cell_bytes，受 1 MiB 单记录上限约束):
+----------+----------+-----+-------------------+
| bucket_0 | bucket_1 | ... | bucket_{total-1}  |
+----------+----------+-----+-------------------+
```

##### CC 单桶 4 种编码格式（`fp == 0` 表示空槽）

1. **`8b`（`k8B_4Entries`，8 B = 64 bit，4 槽）**

```text
Byte:   [   0    ] [   1    ] [        2        ] [   3    ] [   4    ] [   5    ] [    6..7     ]
        +----------+----------+---------+---------+----------+----------+----------+---------------+
        | e[0].fp  | e[1].fp  | e[0].c  | e[1].c  | e[2].fp  | e[2].c   | e[3].fp  | e[3].c (BE)   |
        +----------+----------+---------+---------+----------+----------+----------+---------------+
Bits:   | 8b (1B)  | 8b (1B)  | 4b (hi) | 4b (lo) | 8b (1B)  | 8b (1B)  | 8b (1B)  | 16b (2B)      |
        +----------+----------+---------+---------+----------+----------+----------+---------------+
Max:      1..255     1..255     0..15     0..15     1..255     0..255     1..255     0..65535
```

2. **`16b`（`k16B_3Entries`，16 B = 128 bit，3 槽）**

```text
Byte:   [   0..1   ] [   2..3   ] [   4..5   ] [    6..9     ] [  10..11  ] [    12..15    ]
        +------------+------------+------------+---------------+------------+----------------+
        | e[0].fp    | e[0].c     | e[1].fp    | e[1].c (BE)   | e[2].fp    | e[2].c (BE)    |
        +------------+------------+------------+---------------+------------+----------------+
Bits:   | 16b (2B)   | 16b (2B)   | 16b (2B)   | 32b (4B)      | 16b (2B)   | 32b (4B)       |
        +------------+------------+------------+---------------+------------+----------------+
Max:      1..65535     0..65535     1..65535     0..2^32-1       1..65535     0..2^32-1
```

3. **`16b-narrow`（`k16B_3Entries_Narrow`，16 B = 128 bit，3 槽窄低档 + 1 B 保留 0）**

```text
Byte:   [   0..1   ] [   2    ] [   3    ] [   4..5   ] [    6..9     ] [  10..11  ] [    12..15    ]
        +------------+----------+----------+------------+---------------+------------+----------------+
        | e[0].fp    | e[0].c   | reserved | e[1].fp    | e[1].c (BE)   | e[2].fp    | e[2].c (BE)    |
        +------------+----------+----------+------------+---------------+------------+----------------+
Bits:   | 16b (2B)   | 8b (1B)  | 8b (0)   | 16b (2B)   | 32b (4B)      | 16b (2B)   | 32b (4B)       |
        +------------+----------+----------+------------+---------------+------------+----------------+
Max:      1..65535     0..255       0        1..65535     0..2^32-1       1..65535     0..2^32-1
```

4. **`12b4`（`k16B_4Entries_12b`，16 B = 128 bit，4 槽，零位宽浪费）**

```text
前 6 Byte（指纹区，4 × 12 = 48 bit）:
Byte:   [    0     ] [        1        ] [    2     ] [    3     ] [        4        ] [    5     ]
        +------------+---------+---------+------------+------------+---------+---------+------------+
        | fp0[11:4]  |fp0[3:0] |fp1[11:8]| fp1[7:0]   | fp2[11:4]  |fp2[3:0] |fp3[11:8]| fp3[7:0]   |
        +------------+---------+---------+------------+------------+---------+---------+------------+
Max:    |<--- fp0: 1..4095 --->|<--- fp1: 1..4095 --->|<--- fp2: 1..4095 --->|<--- fp3: 1..4095 --->|

后 10 Byte（计数区，8 + 8 + 32 + 32 = 80 bit）:
Byte:   [   6    ] [   7    ] [     8..11     ] [    12..15     ]
        +----------+----------+-----------------+-----------------+
        | e[0].c   | e[1].c   | e[2].c (BE)     | e[3].c (BE)     |
        +----------+----------+-----------------+-----------------+
Bits:   | 8b (1B)  | 8b (1B)  | 32b (4B)        | 32b (4B)        |
        +----------+----------+-----------------+-----------------+
Max:      0..255     0..255     0..2^32-1         0..2^32-1
```

##### HK 单桶编码 `HKBucket`（8 B = 64 bit，大端）

```text
Byte:   [     0..3     ] [      4..7      ]
        +----------------+----------------+
        | fp (BE)        | count (BE)     |
        +----------------+----------------+
Bits:   | 32b (4B)       | 32b (4B)       |
        +----------------+----------------+
```

说明：`count == 0` 表示空桶；逻辑桶编号为 `row * width + col`。

#### 1.4 榜单检索区（`'H'` 与 `'V'` 前缀）

##### 单槽载荷格式（`Heap-Blob` 与 `Heap-Slot` 共用）

```text
CC 单槽 CCSlot（12 + N 字节，BE）:
+---------------+------------+------------+--------------+
| item_len (BE) | item       | f_now (BE) | f_start (BE) |
+---------------+------------+------------+--------------+
| 4B            | NB         | 4B         | 4B           |
+---------------+------------+------------+--------------+

HK 单槽 HKHeapEntry（8 + N 字节，BE）:
+---------------+------------+------------+
| item_len (BE) | item       | count (BE) |
+---------------+------------+------------+
| 4B            | NB         | 4B         |
+---------------+------------+------------+
```

##### `Heap-Blob` 布局（`M1`、`M4`、`M7`、`H1`、`H4`、`H7`）

```text
Key (subkey = 1B):   'H'
Value:
+----------------+--------------+--------------+-----+------------------+------------------+
| num_slots (BE) | s0_len (BE)  | slot_0_bytes | ... | s_{m-1}_len (BE) | slot_{m-1}_bytes |
+----------------+--------------+--------------+-----+------------------+------------------+
| 4B             | 4B           | var          | ... | 4B               | var              |
+----------------+--------------+--------------+-----+------------------+------------------+
```

##### `Heap-Slot` 布局（`M2`/`M3`/`M5`/`M6`/`M8`/`M9`、`H2`/`H3`/`H5`/`H6`/`H8`/`H9`）

```text
Key (subkey = 9B):
+--------+-------------+
| 'H'    | slot_id     |
+--------+-------------+
| 1B     | 8B (BE)     |
+--------+-------------+

Value: CC 存 CCSlot（12 + N B）；HK 存 HKHeapEntry（8 + N B）
```

##### `Heap-Fixed` 布局（`M10`、`M11`、`H10`、`H11`）

```text
1. 热元数据记录 HeapMeta（Key subkey = 1B: 'H'）
Value:
+----------------+-------------+-----+-----------------+
| num_slots (BE) | meta_slot_0 | ... | meta_slot_{m-1} |
+----------------+-------------+-----+-----------------+
| 4B             | (13 + T) B  | ... | (13 + T) B      |
+----------------+-------------+-----+-----------------+

单个 meta_slot（定长 13 + T 字节，BE；CC 中 T = 8 B，HK 中 T = 4 B）:
+---------+---------+--------------------+-----------------+
| present | fp (BE) | tail (T B, BE)     | item_index (BE) |
+---------+---------+--------------------+-----------------+
| 1B      | 8B      | 8B (CC) / 4B (HK)  | 4B              |
+---------+---------+--------------------+-----------------+
说明：
- present：1 表示有效槽，0 表示空槽；
- fp：HeapItemFingerprint(item)，64 bit 独立 MurmurHash64A（种子 0x243F6A8885A308D3ULL）；
- tail：CC 存 f_now(4B) + f_start(4B)；HK 存 count(4B)。

2. 冷原文记录（Key subkey = 5B）:
+--------+-----------------+
| 'V'    | item_index (BE) |
+--------+-----------------+
| 1B     | 4B              |
+--------+-----------------+
Value: item 原始字节（NB，无长度前缀）
```

#### 1.5 二级索引区（`'I'` 前缀，仅 `M3`/`M6`/`M9`、`H3`/`H6`/`H9`）

```text
Key (subkey = 1 + N B):
+--------+------------+
| 'I'    | item       |
+--------+------------+
| 1B     | NB         |
+--------+------------+

Value (4B):
+--------------+
| slot_id (BE) |
+--------------+
| 4B           |
+--------------+
```

---

### 附录 2：实验方案参数、预算换算与 33 列 CSV 字段字典

#### 2.1 算法超参数与编码参数

| 算法 | 参数名 | 源码默认值 / 换算公式 | 含义与作用 |
| --- | --- | --- | --- |
| `CC` | `epsilon` | `0.01`（固定） | 榜单冗余槽比例，总槽数 `ceil((1 + epsilon) * k)` |
| `CC` | `delta` | `10`（固定） | 假 Top-K 过滤阈值 |
| `CC` | `w` | `bit_floor(max(1, budget / (2 * cell_bytes)))` | 单半区桶数（2 的幂），总桶数 `2 * w` |
| `CC` | `bucket_encoding` | `8b` / `16b` / `16b-narrow` / `12b4` | 单桶字节数、槽数、指纹位宽与分层计数位宽组合 |
| `CC` | `maxloop` | `0`（编码对照补测 `1`） | 满桶踢出循环上限，`0` 表示不循环踢出 |
| `HK` | `depth` | `7`（固定） | 计数矩阵行数（参照 RedisBloom 默认值） |
| `HK` | `width` | `max(1, budget / (depth * 8))` | 每行桶数，单桶固定 `8 B` |
| `HK` | `decay` | `0.9`（固定） | 哈希冲突指数衰减底数 |

#### 2.2 公平预算换算表（2 的幂档位）

以 CC `12b4`（16 B/桶）与 HK `depth = 7`（8 B/桶）对照为例：

| `--budget` | CC `w` / 实际字节 | HK `width` / 实际字节 | 两侧内存差 | `512 B` 页数 | 适用实验定位 |
| ---: | --- | --- | ---: | ---: | --- |
| `512 B` | `16` / `512 B` | `9` / `504 B` | `1.6%` | `1` | 精度扫描最小公平下界（单页退化） |
| `4 KiB` | `128` / `4,096 B` | `73` / `4,088 B` | `0.2%` | `8` | 分页与成本扫描最小有效下界 |
| `16 KiB` | `512` / `16,384 B` | `292` / `16,352 B` | `0.2%` | `32` | 生产小规格档与精度过渡区 |
| `64 KiB` | `2,048` / `65,536 B` | `1,170` / `65,520 B` | `0.02%` | `128` | 生产标准基准档 |
| `256 KiB` | `8,192` / `262,144 B` | `4,681` / `262,136 B` | `< 0.01%` | `512` | 生产大规格与百万唯一数对照档 |
| `1 MiB` | `32,768` / `1,048,576 B` | `18,724` / `1,048,544 B` | `< 0.01%` | `2,048` | `Bucket-Blob` 单记录硬上限 |

#### 2.3 Zipf 数据流模型与运行入口参数

模拟器使用流式 `ZipfCommandStream`（见 `common/trace_runner.h`），按独立同分布 Zipf 分布从 `1..universe` 抽取元素，第 `r` 名出现概率满足 `P(r) ∝ 1 / r^alpha`。所有运行入口分为直接调用 `topk_sim_bench`（内存桩或 RocksDB）与通过封装脚本 `scripts/ch/topk_bench.sh` 执行两类：

| 参数（CLI） | `bench_main.cc` 默认值 | 脚本与计划文件常用值 | 作用说明 |
| --- | --- | --- | --- |
| `--cases` | `M1,M4,M6,H1,H4,H6` | `M1`–`M11`、`H1`–`H11` 按步选取 | 指定待运行的布局方案编号 |
| `--commands` | `100,000` | `200K` / `1M` / `10M` | 主命令流条数（不含首条 `RESERVE` 与末条 `LIST`） |
| `--warmup` | `0` | `20K` / `100K` / `200K` / `1M` | 预热命令数；预热结束重置统计与延迟基线 |
| `--universe` | `100,000` | `10⁴` / `10⁵` / `10⁶` / `10⁷` | 唯一元素总数 |
| `--alpha` | `1.0` | `0.6` / `1.0` / `1.4` | Zipf 频率分布偏斜度 |
| `--item-len` | `13` | `13` / `64` / `128` / `256` | 生成元素的固定字节长度 |
| `--workload` | `write-heavy` | `write-heavy` / `read-heavy` | 命令配比：`write-heavy` 为 90/5/4/1；`read-heavy` 为 10/40/40/10 |
| `--budget` | `65,536` | `512`–`262,144`（2 的幂） | 计数区字节预算 |
| `--k` | `100` | `10` / `100` / `500` / `1,000` | Top-K 榜单长度 |
| `--cc-encoding` | `16b` | `8b` / `16b` / `16b-narrow` / `12b4`（计划文件默认 `12b4`） | CC 单桶编码格式 |
| `--cc-maxloop` | `0` | `0` / `1` | CC 满桶踢出循环上限 |
| `--instances` / `--threads` | `1` / `1` | `1` / `1` 或 `2,000` / `8` | 同一 `engine::Storage` 上的 TopK Key 数与并发线程数 |
| `--seed` | `42` | `42`（确认阶段增测 `101,202,303,404`） | 固定随机数种子 |
| `--calibrate` | `1` | `1`（正式实验必开） | 启用 CA-1 与 CA-2 前置校准 |
| `--full-compact` | `0` | `0` 或 `1`（轨道 B2 通过 `.env` `FULL_COMPACT=1` 或直接传参开启） | 运行后执行全量 `CompactRange` 采样空间放大下界 |
| `--block-cache-mb` / `--write-buffer-mb` | `kvrocks.conf` 默认值 | 穿盘档 `64` / `16`（脚本选项） | 通过 `topk_bench.sh` 生成临时配置覆盖 RocksDB 缓存与写缓冲 |
| `--exp` | 无（脚本选项） | 唯一实验编号（如 `C2B2_P3_wh`） | 控制结果目录为 `current-data/<时间戳>_<exp>_<参数标签>/` |

#### 2.4 33 列 CSV 字段完整字典

依据 `bench_main.cc` 中的 `WriteCsv`，全部 33 列按输出顺序定义如下：

| 序号 | 列名 | 单位 / 格式 | 统计口径与说明 |
| ---: | --- | --- | --- |
| 1 | `case_id` | 字符串 | 方案编号（`M1`–`M11`、`H1`–`H11`；超 1 MiB 时为 `<id>_INVALID_1MiB`） |
| 2 | `algo` | 字符串 | 算法标识（`CC` 或 `HK`） |
| 3 | `budget_bytes` | Byte | 输入计数区内存预算 |
| 4 | `k` | 个 | Top-K 榜单长度 |
| 5 | `commands` | 条 | 执行总命令数（含预热、首条 `RESERVE` 与末条 `LIST`） |
| 6 | `measured` | 条 | 预热结束后纳入统计的命令数 |
| 7 | `gets` | 次 | 实测阶段单键 `Get` 累计次数 |
| 8 | `mget_calls` | 次 | 实测阶段 `MultiGet` 累计调用次数 |
| 9 | `mget_keys` | 个 | 实测阶段 `MultiGet` 累计读取键总数 |
| 10 | `puts` | 次 | 实测阶段 `WriteBatch` 内 `Put` 累计次数 |
| 11 | `deletes` | 次 | 实测阶段 `WriteBatch` 内 `Delete` 累计次数 |
| 12 | `write_bytes` | Byte | 逻辑写入总字节（`Put` 计 `InternalKey + value`，`Delete` 计 `InternalKey`） |
| 13 | `p50_us` | `us` | 实测阶段命令耗时中位数 |
| 14 | `p99_us` | `us` | 实测阶段命令耗时 99 分位数 |
| 15 | `block_cache_hit_ratio` | `0`–`1` | RocksDB Block Cache 命中率（仅多实例穿盘工况可横向比较） |
| 16 | `compaction_write_bytes` | Byte | 实测阶段 `COMPACT_WRITE_BYTES` 增量 |
| 17 | `recall` | `0`–`1` | Top-K 召回率（多实例为 `NA`） |
| 18 | `precision` | `0`–`1` | Top-K 精确率（多实例为 `NA`） |
| 19 | `are` | `>= 0` | 命中元素估计频次的平均相对误差（多实例为 `NA`） |
| 20 | `wal_bytes` | Byte | 实测阶段 `WAL_FILE_BYTES` 增量（内存桩为 `NA`） |
| 21 | `flush_bytes` | Byte | 实测阶段 `FLUSH_WRITE_BYTES` 增量（内存桩为 `NA`） |
| 22 | `write_amp` | 倍数 | `(wal_bytes + flush_bytes + compaction_write_bytes) / write_bytes` |
| 23 | `logical_data_bytes` | Byte | 遍历 `PrimarySubkey` 列族得到的全库 `key + value` 逻辑数据总量 |
| 24 | `sst_bytes_after_flush` | Byte | 运行结束 Flush 后的 SST 总字节数 |
| 25 | `live_bytes_after_flush` | Byte | 运行结束 Flush 后的估算有效数据字节数 |
| 26 | `space_amp_after_flush` | 倍数 | `sst_bytes_after_flush / logical_data_bytes` |
| 27 | `sst_bytes_after_compact` | Byte | 全量 `CompactRange` 后的 SST 总字节数（未开启 `--full-compact` 为 `NA`） |
| 28 | `live_bytes_after_compact` | Byte | 全量 `CompactRange` 后的估算有效数据字节数 |
| 29 | `space_amp_after_compact` | 倍数 | `sst_bytes_after_compact / logical_data_bytes` |
| 30 | `peak_sst_bytes` | Byte | 运行期每 10% 采样与 Flush 后 SST 总字节数的最大值 |
| 31 | `counter_bytes` | Byte | 计数区理论占用字节数 |
| 32 | `heap_bytes` | Byte | 榜单区理论占用字节数（`Heap-Fixed` 含 `HeapMeta` 与原文总和） |
| 33 | `notes` | 分号分隔标签 | 口径与异常标记（`single_instance_cache_hit_uncomparable`、`multi_instance_accuracy_na`、`bg_wait_timeout`、`calibration_skipped`、`INVALID_1MiB`） |

---

### 附录 3：参考资料

- **仓库内操作手册与源码**：
  - [多目标实验设计与纸面定界操作手册](14-多目标实验设计与纸面定界操作手册.md)
  - [bench_main.cc](../bench_main.cc)、[common/layouts.h](../common/layouts.h)、[common/heap_fixed.h](../common/heap_fixed.h)、[common/kv_adapter.h](../common/kv_adapter.h)、[common/topk_store.h](../common/topk_store.h)、[common/trace_runner.h](../common/trace_runner.h)
  - [cc/cc_metadata.h](../cc/cc_metadata.h)、[cc/cuckoo_counter.h](../cc/cuckoo_counter.h)、[cc/cf_calibration.h](../cc/cf_calibration.h)
  - [hk/hk_metadata.h](../hk/hk_metadata.h)、[hk/heavy_keeper.h](../hk/heavy_keeper.h)、[hk/hk_calibration.h](../hk/hk_calibration.h)
  - [scripts/ch/topk_bench.sh](../scripts/ch/topk_bench.sh)、[scripts/ch/parse_rocksdb_log.py](../scripts/ch/parse_rocksdb_log.py)、[scripts/ch/plot_bench_csv.py](../scripts/ch/plot_bench_csv.py)
- **社区实现与外部参考**：
  - Apache Kvrocks PR `#3242`（HeavyKeeper TopK 初版讨论）、提案 `#3079` 与 PR `#3567`（Cuckoo Filter 分页实现）
  - RedisBloom `TOPK.RESERVE` 与 `src/topk.c`（https://github.com/RedisBloom/RedisBloom/blob/master/src/topk.c）
  - Dragonfly `TOPK.RESERVE`（https://www.dragonflydb.io/docs/command-reference/top-k/topk.reserve）
  - Cuckoo Counter 论文：*Cuckoo Counter: Adaptive Structure of Counters for Accurate Frequency and Top-k Estimation*（IEEE/ACM ToN）
  - HeavyKeeper 论文：*HeavyKeeper: An Accurate Algorithm for Finding Top-k Elephant Flows*（USENIX ATC 2018）
