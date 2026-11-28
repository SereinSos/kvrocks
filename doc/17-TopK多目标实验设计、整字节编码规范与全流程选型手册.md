# TopK 多目标实验设计、整字节编码规范与全流程选型手册

日期：2026-11-28  
适用范围：`topk-simulator/mvp/`（含 `bench_main.cc`、`M1`–`M13`、`H1`–`H13`、6 种 Cuckoo Counter 桶编码、分页规格扫描与内存桩/嵌入式 RocksDB 双轨后端）  
数据归档目录：[current-data/](../current-data/)

---

## 1 核心结论与最终选型裁定

TopK 选型是多工况下的多目标离散方案选型与边界标定问题。本手册整合“顺序实验策略（SCOR）+ 多保真度（Multi-fidelity）+ 帕累托（Pareto）约束判据”实验框架、6 种 Cuckoo Counter（简称 `CC`）桶编码规范及全阶段实测裁定，结论如下：

1. **最终推荐方案**：
   - **CC 组优胜方案**：**`M10`（`Bucket-Page{512} + Heap-Fixed`）+ `16b4` 编码（`cc-maxloop = 0`）**。单桶 `16 B` 全自然对齐（4 × `16 bit` 指纹 + `8 / 8 / 16 / 32 bit` 计数），最高档支持 `2^32 - 1`（约 42.9 亿）。
   - **HeavyKeeper（简称 `HK`）组优胜方案**：**`H10`（`Bucket-Page{512} + Heap-Fixed`）+ 固定 `8 B` 桶编码（`32 bit` 指纹 + `32 bit` 计数）**。
   - **跨组最终裁定**：采用 **`M10 + 16b4`** 作为默认生产方案，`H10` 作为 HK 算法对照基准。
2. **核心指标胜出幅度**：
   - **精度**：按 `Recall ≥ 0.98` 且 `ARE ≤ 0.05` 判定，`16b4` 在 `budget × universe` 主网格达标 **15 / 20**（高于 `H1` 的 `11 / 20` 与 `12b4` 的 `9 / 20`）；在 `alpha ∈ {0.6, 1.0, 1.4}` 偏斜度网格中是 `ml = 0` 下仅有的 **6 / 6** 全达标编码；在 `5,000,000` 条高计数压力测试中 **4 / 4** 全达标（`Recall = 1.0000`、`ARE ≤ 0.000372`）。
   - **多实例穿盘（`instances = 2000, 64 B, write-heavy`）**：`M10` 的 Compaction 写入仅为 `H10` 的 `1/5.8`（`8.05 GiB` 对 `46.46 GiB`），Block Cache 命中率高 `+32.6 pp`（`82.6%` 对 `50.0%`），`P99` 延迟低 `30.5%`（`619.6 us` 对 `891.1 us`）；`16b4` 与 `12b4` 的逻辑写入（`puts`、WAL）差值不超过 `0.25%`。
   - **稀疏多 Key（`instances = 2000, 100K` 命令）**：`512 B` 页在稠密、穿盘与稀疏三态均优于 `1024 B` 与 `2048 B`；同为 `512 B` 页时，`M10` 相对 `H10` 的 WAL 少 `3.85×`、压缩后 SST 少 `3.26×`、`P99` 快 `2.06×`。
   - **单实例高计数背靠背落盘（`5M, alpha = 1.2`）**：`16b4` 与 `12b4` 的 `Flush`、`Compaction`、`write_amp` 与压缩后 SST 逐字节相等，`P50` 与 `P99` 差值分别为 `+1.63%` 与 `+2.18%`（均低于 `5%` 门槛）。
3. **方法论原则**：
   - 参数水平由源码公式纸面推导确定，不从极小截断值起扫。
   - 先验证不变性再拆分精度子空间与存储成本子空间，把候选空间从乘法降为加法，精度扫描留在内存桩，RocksDB 算力集中用于真实物理指标。
   - 全流程按 5 个顺序阶段推进，每个淘汰或留存决策均登记在选型台账中，支持按重开条件局部复验。

---

## 2 CC 桶编码体系与整字节 4 槽布局规范

`CC` 支持 6 种单桶编码，覆盖 `8 B` 与 `16 B` 两种单桶规格、3 槽与 4 槽两种冷热隔离结构，以及 `8 / 12 / 16 bit` 三档指纹位宽。

### 2.1 6 种 CC 编码参数对照

| 编码参数 | 枚举值 | 单桶字节 | 槽数 | 指纹位宽 | 计数档位（bit） | 字节排布 | 机制特征 |
| --- | --- | ---: | ---: | ---: | --- | --- | --- |
| `8b` | `k8B_4Entries = 0` | 8 B | 4 | 8 bit | `4 / 4 / 8 / 16` | 含半字节打包 | 8 bit 指纹冲突高，16 bit 计数易封顶 |
| `16b` | `k16B_3Entries = 1` | 16 B | 3 | 16 bit | `16 / 32 / 32` | 全整字节 | 仅 1 个最低档槽，满桶易挤出温热元素 |
| `16b-narrow` | `k16B_3Entries_Narrow = 2` | 16 B | 3 | 16 bit | `8 / 32 / 32`（+ 1 B 保留） | 全整字节 | 仅 1 个最低档槽，`ml = 0` 下 Recall 低 |
| `12b4` | `k16B_4Entries_12b = 3` | 16 B | 4 | 12 bit | `8 / 8 / 32 / 32` | 前 6 B 跨半字节打包 | 双最低档 + 双 32 bit 高档；`16 KiB` 与低偏斜大基数下存在 12 bit 指纹冲突 |
| **`16b4`** | `k16B_4Entries_16b = 4` | 16 B | 4 | 16 bit | `8 / 8 / 16 / 32` | 全 `1 / 2 / 4 B` 原生对齐 | 双最低档 + 16 bit 指纹 + 32 bit 顶档；双热元素同桶超 `65,535` 时触发一次 `KickOverflow` |
| `16b4-24` | `k16B_4Entries_16b24 = 5` | 16 B | 4 | 16 bit | `8 / 8 / 24 / 24` | 全整字节（含 3 B 大端） | 双最低档 + 双 24 bit 高档；单元素计数上限封顶于 `16,777,215` |

### 2.2 `16b4` 与 `16b4-24` 大端字节布局

两种整字节 4 槽编码均采用大端序（Big-Endian，简称 `BE`），单桶定长 `16 B`（`128 bit`），前 `8 B` 存放 4 个 `16 bit` 指纹，后 `8 B` 顺序存放 4 个分级计数器。

**`16b4`（`k16B_4Entries_16b`，全 1 / 2 / 4 字节原生对齐）**：

```text
前 8 Byte（指纹区，4 × 16 bit = 64 bit，均 2 字节对齐）:
Byte:   [   0..1   ] [   2..3   ] [   4..5   ] [   6..7   ]
        +------------+------------+------------+------------+
        | e[0].fp    | e[1].fp    | e[2].fp    | e[3].fp    |
        +------------+------------+------------+------------+
Bits:   | 16b (2B)   | 16b (2B)   | 16b (2B)   | 16b (2B)   |
Range:    1..65535     1..65535     1..65535     1..65535

后 8 Byte（计数区，8 + 8 + 16 + 32 = 64 bit，全自然对齐）:
Byte:   [   8    ] [   9    ] [  10..11   ] [     12..15      ]
        +----------+----------+-------------+-------------------+
        | e[0].c   | e[1].c   | e[2].c (BE) | e[3].c (BE)       |
        +----------+----------+-------------+-------------------+
Bits:   | 8b (1B)  | 8b (1B)  | 16b (2B)    | 32b (4B)          |
Max:      0..255     0..255     0..65535      0..4294967295
```

**`16b4-24`（`k16B_4Entries_16b24`，双 24 bit 高档槽）**：

```text
前 8 Byte（指纹区，4 × 16 bit = 64 bit，均 2 字节对齐）:
Byte:   [   0..1   ] [   2..3   ] [   4..5   ] [   6..7   ]
        +------------+------------+------------+------------+
        | e[0].fp    | e[1].fp    | e[2].fp    | e[3].fp    |
        +------------+------------+------------+------------+
Bits:   | 16b (2B)   | 16b (2B)   | 16b (2B)   | 16b (2B)   |
Range:    1..65535     1..65535     1..65535     1..65535

后 8 Byte（计数区，8 + 8 + 24 + 24 = 64 bit，全整字节）:
Byte:   [   8    ] [   9    ] [    10..12     ] [    13..15     ]
        +----------+----------+-----------------+-----------------+
        | e[0].c   | e[1].c   | e[2].c (3B BE)  | e[3].c (3B BE)  |
        +----------+----------+-----------------+-----------------+
Bits:   | 8b (1B)  | 8b (1B)  | 24b (3B)        | 24b (3B)        |
Max:      0..255     0..255     0..16777215       0..16777215
```

### 2.3 编码不变量与代码校验要点

1. **空槽与全 0 桶约定**：`fp == 0` 表示空槽。编码时若 `entry.Empty()` 则计数写 `0`，解码时若 `fp == 0` 则强制 `count = 0`。全空桶编码为 16 个 `0x00` 字节，保持 `Bucket-Page` 的全 0 页懒分配跳过逻辑与 `CountNonEmptyBuckets` 一致。
2. **饱和裁剪约定**：编码前各档计数按上限裁剪：`16b4` 为 `{255, 255, 65535, 4294967295}`，`16b4-24` 为 `{255, 255, 16777215, 16777215}`。
3. **哈希与指纹复用**：复用 `CCHashItem`、`CCFingerprint16`（取值 `1..65535`）与 `CCAltHash(fp, h1)`，保持备用桶对合对称性 `alt(alt(b, fp), fp) == b`。
4. **元数据向前兼容**：[cc_metadata.h](../cc/cc_metadata.h) 中 `CCMetadata` 长度固定为 `37 B`，编码枚举值 `0..5` 写入现有 `1 B` `bucket_encoding` 字段；每个 Key 按创建时持久化的 `bucket_encoding` 读写，非法枚举值（如 `6`）返回 `Status::Corruption`。
5. **单元测试覆盖**：[stage2_cc_test.cc](../tests/stage2_cc_test.cc) 覆盖全部 6 种编码的全空/边界/饱和裁剪/解码守卫/固定种子随机往返、元数据编解码、双最低档热点保护（`entry[0] = 200` 与 `entry[1] = 1` 满桶挤入淘汰冷槽），以及 `16b4` 同桶双热元素跨 `65,535` 触发 `KickOverflow` 迁移验证。

---

## 3 参数水平与纸面定界方法

参数水平必须依据源码公式推导出“有效下界、机制拐点、有效上界”，不得从触发下限截断的无效值起扫。

### 3.1 `budget` 的有效区间推导

依据 [bench_main.cc](../bench_main.cc) 中的 `MakeCCParams` 与 `MakeHKParams`，`--budget` 按以下公式换算为实际计数区字节数：

- **CC**：每个数组桶数 $w = \text{bit\_floor}\left(\max\left(1, \lfloor \text{budget} / (2 \times \text{cell\_bytes}) \rfloor\right)\right)$，实际字节数为 $2 \times w \times \text{cell\_bytes}$。`8b` 的 `cell_bytes` 为 `8 B`，其余 5 种编码为 `16 B`。
- **HK**：每行宽度 $\text{width} = \max\left(1, \lfloor \text{budget} / (\text{depth} \times 8) \rfloor\right)$，固定 `depth = 7`，实际字节数为 $56 \times \text{width}$。

不同 `--budget` 下的实际内存与分页形态（CC 以 `16 B` 单桶编码为例，分页以 `512 B` 为例）：

| `--budget` | CC 实际 `w` / 字节 | HK 实际 `width` / 字节 | 两侧内存差 | `512 B` 页数 | 机制状态 |
| ---: | --- | --- | ---: | ---: | --- |
| `1 B` | `w = 1` / `32 B` | `width = 1` / `56 B` | `42.9%` | 1 | 无效点：两侧触发下限截断，输入不起作用 |
| `448 B` | `w = 8` / `256 B` | `width = 8` / `448 B` | `42.9%` | 1 | 不公平点：CC 向下取 2 的幂损失 `192 B` |
| `512 B` | `w = 16` / `512 B` | `width = 9` / `504 B` | `1.6%` | 1 | 精度实验最小公平下界，但分页退化为单页 |
| `4 KiB` | `w = 128` / `4,096 B` | `width = 73` / `4,088 B` | `0.2%` | 8 | 布局与分页实验最小有效下界 |
| `16 KiB` | `w = 512` / `16,384 B` | `width = 292` / `16,352 B` | `0.2%` | 32 | 精度过渡区：检验指纹位宽抗冲突能力 |
| `64 KiB` | `w = 2,048` / `65,536 B` | `width = 1,170` / `65,520 B` | `0.02%` | 128 | 生产标准基准点 |
| `256 KiB` | `w = 8,192` / `262,144 B` | `width = 4,681` / `262,136 B` | `< 0.01%` | 512 | 大预算对照点，覆盖百万级元素唯一数 |
| `1 MiB` | `w = 32,768` / `1,048,576 B` | `width = 18,724` / `1,048,544 B` | `< 0.01%` | 2,048 | `Bucket-Blob` 单记录 `1 MiB` 硬上限 |

结论：`budget` 必须取 2 的幂。精度扫描下界为 `512 B`，布局成本扫描下界为 `4 KiB`，常规上界取 `256 KiB`。

### 3.2 纸面定界三步法与全部工况水平

正式运行命令前，针对每个外部工况变量执行 3 步纸面计算：

1. **算有效下界 `low`**：检查代码截断条件、公平对比条件（CC 与 HK 内存差 `≤ 2%`）及结构不退化条件（至少包含 2 页、元素唯一数不低于榜单长度的 10 倍）。
2. **算机制拐点 `mid`**：用复合量公式算出性能或精度预计反转的位置，作为加密采样中心。
3. **算有效上界 `high`**：检查硬限制（如 [common/layouts.h](../common/layouts.h) 中 `kMaxSingleRecordBytes = 1 MiB`）与业务边界。

全部工况变量的复合量与扫描水平（源码依据：[bench_main.cc](../bench_main.cc)、[common/layouts.h](../common/layouts.h)、[common/heap_fixed.h](../common/heap_fixed.h)）：

| 工况变量（CLI 参数） | 合并复合量与公式 | 有效下界 `low` | 纸面拐点 `mid` | 有效上界 `high` | 扫描水平 |
| --- | --- | --- | --- | --- | --- |
| 计数区预算 `--budget` | `Q_fp = U / (w × F)`（`12b4` 中 `F = 4095`，`16b4` 中 `F = 65535`）；`Q_dirty ≈ min(1, t × S / B)` | 精度 `512 B`；成本 `4 KiB` | `16–64 KiB` | `256 KiB`（单记录硬限 `1 MiB`） | `512 B, 4 KiB, 16 KiB, 64 KiB, 256 KiB` |
| 榜单长度 `--k` 与元素长 `--item-len` | `Q_heap`（`Heap-Blob` 字节）：CC 为 `4 + ceil(1.01k) × (L + 16)`；HK 为 `4 + k × (L + 12)`。`Heap-Fixed` 的 `'H'` 键与 `L` 无关：CC 为 `4 + ceil(1.01k) × 21`，HK 为 `4 + k × 17` | `k = 10, L = 13 B`（`323 B`） | `Q_heap ≈ 16 KiB`（RocksDB 数据块大小）：`L = 13 B` 时 `k ≈ 559`；`L = 128 B` 时 `k ≈ 112` | `k = 1000, L = 256 B`（CC `275 KiB < 1 MiB`） | 沿 `Q_heap` 取 `P1`–`P6`（`323 B` 至 `275 KiB`） |
| 元素唯一数 `--universe` | `Q_fp = U / (w × F)`；`Q_cap = U / 总槽数` | `10^4` | `10^5–10^6` | `10^6` | `10K, 100K, 500K, 1M` |
| Zipf 偏斜度 `--alpha` | `Q_sat = 第 1 名计数 / 档位上限`；`Q_hold = HK 改写行数 / 7` | `0.6`（低偏斜重尾） | `1.0`（标准长尾） | `1.4`（高集中头部） | `0.6, 1.0, 1.2, 1.4` |
| 读写比例 `--workload` | 写放大权重与 `LIST`/`QUERY` 读放大权重 | `read-heavy`（`10/40/40/10`） | 无中间值 | `write-heavy`（`90/5/4/1`） | `write-heavy`, `read-heavy` |
| 多实例与缓存 `--instances`, `--block-cache-mb`, `--write-buffer-mb` | `Q_cache = instances × (counter + heap) / block_cache` | 单实例 `1` | `Q_cache = 1` | 穿盘 `instances = 2000, bc = 64 MiB, wb = 16 MiB`（`Q_cache ≥ 2.0`） | 单实例 `1` 与穿盘 `2000, t=8, bc=64M` |
| 页规格 `--page-size` | 满载利用率 `S / (S + O)`（`O ≈ 77 B`）；单次改 1 桶写放大 `S + O` | `512 B`（`86.9%`） | `1024 B`（`93.0%`） | `2048 B`（`96.4%`） | `512 B, 1024 B, 2048 B` |
| 稀疏写入量（每 Key 唯一写入数） | 懒分配页分配率与页内桶利用率 `bucket_page_util` | `10` 条 | `50–200` 条 | `≥ 10^5` 条 | 单 Key `10, 50, 200, 1000`；多 Key `2000 × 50` |
| 命令量 `--commands` 与预热 `--warmup` | 高计数阈值跨越数（`5M, alpha = 1.2` 使前 9 名超 `65,535`） | `200K`（筛选） | `1M`（网格）；`5M`（高计数与穿盘） | `10M`（压轴确认） | `200K, 1M, 5M, 10M` |

### 3.3 `Page` 规格与稀疏页利用率纸面定界

TopK 是高频原地覆写负载，每条 `ADD` 改写 1 个桶都会整页覆写。按单条 RocksDB 记录估算 `77 B` 固定开销计算各页规格权衡：

| `page_size` | 满载利用率 | 较上一档提升 | 单次改 1 桶写入字节 | 写入倍率（相对 `512 B`） | 定位 |
| ---: | ---: | ---: | ---: | ---: | --- |
| `512 B` | `86.9%` | — | 约 `589 B` | `1.00×` | 写放大最低，页键数最多 |
| `1024 B` | `93.0%` | `+6.1%` | 约 `1,101 B` | `1.87×` | 满载利用率拐点，写入约为 `2048 B` 的一半 |
| `2048 B` | `96.4%` | `+3.4%` | 约 `2,125 B` | `3.61×` | 满载开销低，但单次覆写与稀疏浪费高 |
| `4096 B` | `98.2%` | `+1.8%` | 约 `4,173 B` | `7.08×` | 收益递减，默认不扫 |

说明：[kvrocks_stats.conf](../kvrocks_stats.conf) 关闭 WAL 压缩（`rocksdb.wal_compression no`），且 L0/L1 层默认不启用 SST 压缩（`rocksdb.compression_start_level 2`）。稀疏大页的全 0 字节在 WAL、MemTable 与 L1 SST 中真实计费，因此实验必须同时采集 `bucket_page_util`、`wal_bytes` 与 `sst_bytes_after_compact`。

---

## 4 双子空间拆解原则与前置不变性

将高维乘法搜索（`6 种 CC 编码 × 13 种 CC 布局 + 13 种 HK 布局 = 91 组`）拆分为“精度子空间 A”与“存储成本子空间 B”两项低维独立扫描，需要检验 2 条前置不变性：

| 前置不变性 | 检验方法 | 实测结论与处理策略 |
| --- | --- | --- |
| **不变性 1：布局不影响精度** | 在 `B0`（`64 KiB, k = 100, u = 100K`）用内存桩运行全量 `M1`–`M11` 与 `H1`–`H11`，核对三项精度指标。 | **通过**（[S1/README.md](../current-data/S1/README.md)）：`M1`–`M11` 的 `Recall`、`ARE` 逐位一致；`H1`–`H11` 逐位一致。子空间 A 固定采用 `M1` 与 `H1` 在内存桩全扫。 |
| **不变性 2：编码不影响页访问次数** | 固定 `M1`，用内存桩对比不同 CC 编码的 `mget_keys`、`puts`、`write_bytes` 极差是否 `≤ 5%`。 | **未通过**（[S1/README.md](../current-data/S1/README.md)）：`mget_keys` 极差 `0.00%`，但 `puts` 极差达 `8.31%`、`write_bytes` 极差达 `27.76%`。因此子空间 A 同步采集逻辑写入指标（`puts`、`write_bytes`），且精度胜出编码必须在子空间 B 中补跑嵌入式 RocksDB 对照。 |

拆解带来 4 项收益：

1. **候选组合从乘法降为加法**：子空间 A 仅扫 `6 种 CC 编码 + 1 种 HK = 7` 组；子空间 B 仅扫留存的非支配布局。
2. **多保真度算力分流**：子空间 A 全程使用内存桩（`TOPK_SIM_USE_ROCKSDB=OFF`），数分钟完成全网格扫描；嵌入式 RocksDB 仅用于真实写放大、缓存命中与尾延迟测量。
3. **工况按目标隔离**：子空间 A 固定 `instances = 1, threads = 1, item-len = 13`，专注 `(budget, universe, alpha, commands)`；子空间 B 固定 `universe = 100000, alpha = 1.0`（高计数专项用 `1.2`），专注 `(Q_heap, workload, page_size, Q_cache, 稀疏度)`。
4. **选型配对可追溯**：第 3 步将子空间 A 达标的 `(算法, 编码)` 与子空间 B 优胜的 `(Bucket 布局, Heap 布局)` 配对，再送入第 4 步做多种子高保真确认。

---

## 5 五阶段全流程实验操作手册

```mermaid
flowchart TD
    S0["第 0 步：纸面定界与前置门禁\n定硬约束、锁定超参、核对双轨程序与校准"]
    S1["第 1 步（S 筛选）：不变性验证 + 极角结构淘汰\n内存桩验解耦，淘汰 Bucket-Blob 与无索引扫描"]
    S2A["第 2 步轨道 A（C 表征）：精度与高计数筛选\n内存桩扫 6 种 CC 编码 + HK（网格 / alpha / 5M 高计数）"]
    S2B1["第 2 步轨道 B1（C 表征）：逻辑存储粗扫\n内存桩扫 P1–P6（Q_heap）× 读写比例与 1 MiB 线"]
    S2B2["第 2 步轨道 B2（C 表征）：RocksDB 单实例拐点与高计数\n测 P1–P6 拐点、1024 B 页及 5M 高计数落盘"]
    S2B3["第 2 步轨道 B3（C 表征）：RocksDB 多实例并发穿盘\ninstances=2000 测 64B/128B、读多、1024B 与编码穿盘"]
    S2B4["第 2 步轨道 B4（C 表征）：Page 规格与稀疏写入\n对比 512/1024/2048 B 页利用率与 WAL/SST 空间"]
    S3["第 3 步（O 选型）：子空间合并 + 门槛裁定\n按 4 条硬门槛选出默认算法、编码与布局"]
    S4["第 4 步（C 确认）：多种子 + 10M 压轴复核\n3 种子验极差，10M 穿盘验证并归档"]

    S0 --> S1
    S1 --> S2A
    S1 --> S2B1
    S2B1 --> S2B2
    S2B2 --> S2B3
    S2B1 --> S2B4
    S2A --> S3
    S2B3 --> S3
    S2B4 --> S3
    S3 --> S4
```

### 第 0 步：前置门禁

1. **锁定硬约束与优先级**：
   - 无 `INVALID_1MiB`（单条记录 `≤ 1 MiB`）。
   - 常规生产点（`budget ∈ {64 KiB, 256 KiB}`、`universe ∈ {10K, 100K, 500K, 1M}`、`alpha = 1.0`）满足 `Recall ≥ 0.98` 且 `ARE ≤ 0.05`。
   - 成本目标优先级：`write_amp` / `compaction_write_bytes` > `p99_us` / `p50_us` > `space_amp_after_flush` / `bucket_page_util`。
2. **锁定固定超参**：CC `epsilon = 0.01`、`delta = 10`、`cc_maxloop = 0`（仅偏斜度专项对照 `1`）；HK `depth = 7`、`decay = 0.9`。
3. **核对双轨程序与 37 列 CSV**：内存桩位于 `topk-simulator/mvp/build/topk_sim_bench`；嵌入式 RocksDB 程序由 [topk_bench.sh](../scripts/ch/topk_bench.sh) 调用。正式实验必须保持前置校准开启（不得传 `--calibrate=0`）。

注意：执行任何 `cmake`、`make` 或 `ninja` 编译命令前，必须先征得项目负责人同意；获批后采用 8–10 线程编译，若已有编译任务在运行则必须等待结束。

---

### 第 1 步（S 筛选）：不变性验证与结构淘汰

全部使用内存桩执行：

1. **验证不变性 1（布局不影响精度）**：

   ```bash
   ./topk-simulator/mvp/build/topk_sim_bench \
     --cases=M1,M2,M3,M4,M5,M6,M7,M8,M9,M10,M11,H1,H2,H3,H4,H5,H6,H7,H8,H9,H10,H11 \
     --commands=200000 --warmup=20000 --universe=100000 --alpha=1.0 --item-len=13 \
     --workload=write-heavy --budget=65536 --k=100 --cc-encoding=16b4 --cc-maxloop=0 \
     --seed=42 --latency=0 --out=topk-simulator/mvp/current-data/S1/01_inv_layout/S1_inv_layout.csv
   ```

2. **验证不变性 2（编码对页写入的影响）**：

   ```bash
   for enc in 8b 16b 16b-narrow 12b4 16b4 16b4-24; do
     ./topk-simulator/mvp/build/topk_sim_bench \
       --cases=M1 --commands=200000 --warmup=20000 --universe=100000 --alpha=1.0 \
       --item-len=13 --workload=write-heavy --budget=65536 --k=100 \
       --cc-encoding="${enc}" --cc-maxloop=0 --seed=42 --latency=0 \
       --out="topk-simulator/mvp/current-data/S1/02_inv_enc/S1_inv_enc_${enc}.csv"
   done
   ```

3. **执行极角结构淘汰**：
   - 检验 `Bucket-Blob`（`4 KiB` 极小预算角点）：对比 `M1,M7,H1,H7`。
   - 检验 `Heap-Slot + Scan`（`read-heavy, k = 10` 与 `write-heavy, k = 1000` 双极角）：对比 `M2,M3,M10,M5,M6,M11,H2,H3,H10,H5,H6,H11`。

---

### 第 2 步（C 表征）：双子空间分轨扫描

#### 轨道 A：精度子空间与高计数压力（全程内存桩）

同步采集精度指标（`recall`、`precision`、`are`）与逻辑写入指标（`gets`、`mget_keys`、`puts`、`write_bytes`）：

1. **`C2A_grid` 主网格（5 档 `budget` × 4 档 `universe` × 7 种方案 = 140 次）**：

   ```bash
   OUT_DIR="topk-simulator/mvp/current-data/C2A_grid"
   mkdir -p "${OUT_DIR}"

   for budget in 512 4096 16384 65536 262144; do
     for universe in 10000 100000 500000 1000000; do
       ./topk-simulator/mvp/build/topk_sim_bench \
         --cases=H1 --commands=1000000 --warmup=100000 \
         --universe="${universe}" --alpha=1.0 --item-len=13 \
         --workload=write-heavy --budget="${budget}" --k=100 \
         --seed=42 --latency=0 \
         --out="${OUT_DIR}/C2A_grid_b${budget}_u${universe}_H1.csv"

       for enc in 8b 16b 16b-narrow 12b4 16b4 16b4-24; do
         ./topk-simulator/mvp/build/topk_sim_bench \
           --cases=M1 --commands=1000000 --warmup=100000 \
           --universe="${universe}" --alpha=1.0 --item-len=13 \
           --workload=write-heavy --budget="${budget}" --k=100 \
           --cc-encoding="${enc}" --cc-maxloop=0 --seed=42 --latency=0 \
           --out="${OUT_DIR}/C2A_grid_b${budget}_u${universe}_M1_${enc}.csv"
       done
     done
   done
   ```

2. **`C2A_alpha` 偏斜度与 `maxloop` 扫描（`budget = 65536`，78 次）**：

   ```bash
   OUT_DIR="topk-simulator/mvp/current-data/C2A_alpha"
   mkdir -p "${OUT_DIR}"

   for universe in 100000 1000000; do
     for alpha in 0.6 1.0 1.4; do
       ./topk-simulator/mvp/build/topk_sim_bench \
         --cases=H1 --commands=1000000 --warmup=100000 \
         --universe="${universe}" --alpha="${alpha}" --item-len=13 \
         --workload=write-heavy --budget=65536 --k=100 \
         --seed=42 --latency=0 \
         --out="${OUT_DIR}/C2A_alpha_u${universe}_a${alpha}_H1.csv"

       for enc in 8b 16b 16b-narrow 12b4 16b4 16b4-24; do
         for ml in 0 1; do
           ./topk-simulator/mvp/build/topk_sim_bench \
             --cases=M1 --commands=1000000 --warmup=100000 \
             --universe="${universe}" --alpha="${alpha}" --item-len=13 \
             --workload=write-heavy --budget=65536 --k=100 \
             --cc-encoding="${enc}" --cc-maxloop="${ml}" --seed=42 --latency=0 \
             --out="${OUT_DIR}/C2A_alpha_u${universe}_a${alpha}_M1_${enc}_ml${ml}.csv"
         done
       done
     done
   done
   ```

3. **`C2A_highcount` 高计数双热碰撞压力（`commands = 5,000,000`，12 次）**：验证 `16b4` 单 32 bit 槽在多个头部元素跨越 `65,535` 阈值时是否引发额外写入或精度下降：

   ```bash
   OUT_DIR="topk-simulator/mvp/current-data/C2A_highcount"
   mkdir -p "${OUT_DIR}"

   for budget in 16384 65536; do
     for alpha in 1.0 1.2; do
       for enc in 12b4 16b4 16b4-24; do
         ./topk-simulator/mvp/build/topk_sim_bench \
           --cases=M1 --commands=5000000 --warmup=500000 \
           --universe=100000 --alpha="${alpha}" --item-len=13 \
           --workload=write-heavy --budget="${budget}" --k=100 \
           --cc-encoding="${enc}" --cc-maxloop=0 --seed=42 --latency=0 \
           --out="${OUT_DIR}/C2A_hc_b${budget}_a${alpha}_M1_${enc}.csv"
       done
     done
   done
   ```

4. **生成轨道 A 离线交互报告**：

   ```bash
   python3 topk-simulator/mvp/scripts/ch/plot_c2a_grid_html.py --input-dir topk-simulator/mvp/current-data/C2A_grid
   python3 topk-simulator/mvp/scripts/ch/plot_c2a_alpha_html.py --input-dir topk-simulator/mvp/current-data/C2A_alpha
   python3 topk-simulator/mvp/scripts/ch/plot_c2a_highcount_html.py --input-dir topk-simulator/mvp/current-data/C2A_highcount
   ```

#### 轨道 B1：逻辑存储与 1 MiB 边界粗扫（内存桩）

沿 `Q_heap` 取 `P1`（`k=10, 13B`）、`P2`（`k=100, 13B`）、`P3`（`k=100, 128B`）、`P4`（`k=500, 13B`）、`P5`（`k=1000, 13B`）、`P6`（`k=1000, 256B`）共 6 个点位，在 `write-heavy` 与 `read-heavy` 下扫描留存布局（`M1,M3,M4,M6,M10,M11,H1,H3,H4,H6,H10,H11`），由 [plot_c2b1_qheap_html.py](../scripts/ch/plot_c2b1_qheap_html.py) 输出帕累托前沿报告。

#### 轨道 B2：单实例 RocksDB 拐点与高计数落盘（高保真）

1. **主扫与 `1024 B` 页规格对照**：对 `P1`–`P6` × 两种读写比执行主扫（`M1,M10,M4,M11,H1,H3,H10`，`P5` 附 `M3` 抽测），在 `P2`、`P3`、`P5` 补测 `--page-size=1024`（开启 `--full-compact=1` 获取压缩后空间下界），由 [plot_c2b2_rocksdb_html.py](../scripts/ch/plot_c2b2_rocksdb_html.py) 出图。
2. **单实例高计数压力对照（`C2B2_highcount`）**：在 `instances = 1`、`commands = 5,000,000`、`alpha = 1.2`、`item-len = 64` 下同场背靠背对比 `12b4` 与 `16b4`，由 [plot_e2b_highcount_html.py](../scripts/ch/plot_e2b_highcount_html.py) 合并出图：

   ```bash
   for enc in 12b4 16b4; do
     ./topk-simulator/mvp/scripts/ch/topk_bench.sh topk-simulator/mvp/run_plan_stats.env \
       --exp="C2B2_highcount_a1.2_${enc}" \
       --cases=M10 \
       --commands=5000000 --warmup=500000 --universe=100000 --alpha=1.2 \
       --k=100 --item-len=64 --workload=write-heavy --budget=65536 \
       --cc-encoding="${enc}" --cc-maxloop=0 \
       --instances=1 --threads=1 --full-compact=1 \
       --no-wal-archive --no-drop-caches --fresh --no-smoke -y
   done
   python3 topk-simulator/mvp/scripts/ch/plot_e2b_highcount_html.py --data-dir topk-simulator/mvp/current-data
   ```

注意：单实例模式下 CSV 末列 `notes` 标记 `single_instance_cache_hit_uncomparable`，不得用单实例 `block_cache_hit_ratio` 横向比较。

#### 轨道 B3：多实例并发穿盘表征（高保真，面向标题场景）

固定 `instances = 2000`、`threads = 8`、`block-cache-mb = 64`、`write-buffer-mb = 16`、`commands = 5,000,000`、`warmup = 500,000`、`universe = 100,000`、`k = 100`，调用一键脚本 [run_c2b3_penetration.sh](../scripts/ch/run_c2b3_penetration.sh) 执行 6 组穿盘测试并自动解析 RocksDB LOG 与生成报告（支持 `--only=<组号>` 单跑指定分组）：

- **组 1**：中位标题 `64 B · write-heavy`（`M1,M10,M4,H1,H3,H10`）。
- **组 2**：`1024 B` 页规格穿盘对照（`M1,M10`）。
- **组 3**：`16b-narrow (ml = 1)` 穿盘延迟对照（`M10`）。
- **组 4**：长标题上界 `128 B · write-heavy`（`M1,M10,H1,H3,H10`）。
- **组 5**：中位标题 `64 B · read-heavy`（`M1,M10,H1,H3,H10`）。
- **组 6**：`16b4 (ml = 0)` 穿盘主点对照（`M10`，可单跑 `./scripts/ch/run_c2b3_penetration.sh --only=6`）。

穿盘有效性核对标准：`block_cache_hit_ratio < 0.90` 且 `flush_bytes > 0`、`compaction_write_bytes > 0`。

#### 轨道 B4：Page 规格与稀疏写入表征（双保真）

调用一键脚本 [run_c2b4_sparse.sh](../scripts/ch/run_c2b4_sparse.sh) 执行两组实验并生成 `current-data/C2B4_sparse_report.html`：

- **组 1（内存桩单 Key 稀疏梯度）**：`commands = universe ∈ {10, 50, 200, 1000}` × `page-size ∈ {512, 1024, 2048}`。
- **组 2（RocksDB 稀疏多 Key 落盘）**：`instances = 2000`、`commands = 100,000`、`warmup = 0`、`item-len = 64`、`--full-compact=1`，跑 `M1,M10,H1,H10` × `page-size ∈ {512, 1024, 2048}`。

---

### 第 3 步（O 选型）：子空间合并与硬门槛裁定

默认主力编码必须同时满足以下 4 条硬门槛：

1. **常规生产精度达标**：`budget ∈ {64 KiB, 256 KiB}`、`universe ∈ {10K, 100K, 500K, 1M}`、`alpha = 1.0` 全部 8 个点位上，`Recall ≥ 0.98` 且 `ARE ≤ 0.05`。
2. **过渡预算抗冲突达标**：`budget = 16 KiB`、`universe ∈ {100K, 500K}` 上，`Recall ≥ 0.98` 且 `ARE ≤ 0.05`。
3. **高计数逻辑写入受控**：`C2A_highcount`（`5M` 命令）中，`Recall ≥ 0.98`、`ARE ≤ 0.05`，且 `puts` 与 `write_bytes` 相对 `12b4` 增幅均 `≤ 5%`。
4. **RocksDB 物理代价无回退**：多实例穿盘与单实例高计数落盘中，`compaction_write_bytes`、`write_amp`、`p50_us`、`p99_us` 相对 `12b4` 劣化幅度均 `≤ 5%`（跨时段运行出现宿主 I/O 漂移时，以同场背靠背实测与确定性写入字节联合判定）。

当 `16b4` 与 `16b4-24` 均满足 4 条门槛时，优先选 `16b4`（最高档支持 `2^32 - 1` 且全原生对齐）。布局选型遵循同一原则：若单一布局在常规生产与长标题区间的核心指标上全面占优或落后不超过 `15%`，选单一默认布局以降低工程复杂度。

---

### 第 4 步（C 确认）：多种子与 `10M` 压轴复核

单次随机种子同时驱动 4 处随机源（源码位置）：

1. **命令流与 Zipf 抽样序列**：[bench_main.cc](../bench_main.cc) 设置 `wcfg.workload_seed = cfg.seed`；多线程按 [common/trace_runner.h](../common/trace_runner.h) 派生 `seed + 100003 * (tid + 1)`。
2. **多实例 Key 路由顺序**：[common/trace_runner.h](../common/trace_runner.h) 用 `seed` 派生 `route_rng`，决定每条命令落入 2,000 个实例中的哪一个。
3. **CC 满桶踢出选桶**：[cc/cuckoo_counter.h](../cc/cuckoo_counter.h) 用 `NextRandU64() & 1ULL` 在 `A1` 与 `A2` 间二选一。
4. **HK 冲突概率衰减**：HK 用同一 `rng` 比较 `NextUnitDouble()` 与 `decay^count`。

调用 [run_c4_confirm.sh](../scripts/ch/run_c4_confirm.sh) 对 `M10`、`M1`、`H10` 执行 3 种子复核（`--seeds=42,101,202`，`5M` 命令）与 `10M` 压轴对照（预热 `1M`）。有效差异判据：计数与字节指标差距 `> 5%`；延迟指标均值差距 `> 10%` 且超过种子间极差。

警告：[topk_bench.sh](../scripts/ch/topk_bench.sh) 启用 `--fresh` 时会清空同标签旧目录。每次补测必须指定唯一 `--exp=<编号>`，防止覆盖已有结果。

---

## 6 全阶段实测结果汇总与剪枝选型台账

### 6.1 轨道 A（精度与高计数压力）实测汇总

#### 6.1.1 `C2A_grid` 与 `C2A_alpha` 达标率总览

| 方案 | `C2A_grid`（20 点） | `C2A_alpha (ml = 0)`（6 点） | `C2A_alpha (ml = 1)`（6 点） | 关键短板或优势 |
| --- | ---: | ---: | ---: | --- |
| **`M1_16b4`** | **`15 / 20`** | **`6 / 6`** | **`6 / 6`** | `16 KiB` 全达标、`4 KiB` 3 / 4 达标、`ml = 0` 全满贯 |
| `M1_16b4-24` | `15 / 20` | `6 / 6` | `6 / 6` | 轨道 A 数值与 `16b4` 完全一致；最高档封顶 `16,777,215` |
| `H1`（HK） | `11 / 20` | `4 / 6` | — | `4 KiB` 0 / 4；`alpha = 0.6` 两个点位未达标 |
| `M1_12b4` | `9 / 20` | `5 / 6` | `5 / 6` | `16 KiB`（`100K/500K/1M`）与 `u = 1M, a = 0.6` 冲突高 |
| `M1_8b` | `4 / 20` | `2 / 6` | `2 / 6` | 8 bit 指纹冲突高且 16 bit 封顶 |
| `M1_16b-narrow` | `2 / 20` | `0 / 6` | `6 / 6` | 单最低档槽，必须开 `ml = 1` 才能达标 |
| `M1_16b` | `2 / 20` | `0 / 6` | `6 / 6` | 单最低档槽，必须开 `ml = 1` 才能达标 |

#### 6.1.2 轨道 A 关键点位明细（含 `C2A_highcount`）

数据来源：[C2A_grid_e1a_report.md](../current-data/C2A_grid_e1a_report.md)、[C2A_alpha_e1b_report.md](../current-data/C2A_alpha_e1b_report.md)、[C2A_highcount_e1c_report.md](../current-data/C2A_highcount_e1c_report.md)。

| 实验项 | 关键点位 | `12b4`（基线） | `16b4` | `16b4-24` | 门槛判定 |
| --- | --- | --- | --- | --- | --- |
| `C2A_grid` 过渡点 | `b = 16 KiB, u = 100K` | `R = 0.98, ARE = 82.00` | `R = 1.00, ARE = 0.00051` | `R = 1.00, ARE = 0.00051` | 通过（门槛 2） |
| `C2A_grid` 过渡点 | `b = 16 KiB, u = 500K` | `R = 0.98, ARE = 7.68` | `R = 1.00, ARE = 0.00045` | `R = 1.00, ARE = 0.00045` | 通过（门槛 2） |
| `C2A_grid` 标准点 | `b = 64 KiB, u = 100K` | `R = 1.00, ARE = 0.00129` | `R = 1.00, ARE = 0.00077` | `R = 1.00, ARE = 0.00077` | 通过（门槛 1） |
| `C2A_grid` 标准点 | `b = 64 KiB, u = 1M` | `R = 1.00, ARE = 0.00040` | `R = 1.00, ARE = 0.00057` | `R = 1.00, ARE = 0.00057` | 通过（门槛 1） |
| `C2A_alpha` 低偏斜 | `u = 1M, a = 0.6, ml = 0` | `R = 0.99, ARE = 2.8647` | `R = 0.99, ARE = 0.00287` | `R = 0.99, ARE = 0.00287` | 领先 `12b4` 约 998× |
| `C2A_highcount` | `5M, b = 16 KiB, a = 1.2` | `R = 0.97, ARE = 3,517.95` | `R = 1.00, ARE = 0.000247`（`puts +0.091%`, `wb +0.223%`） | 与 `16b4` 逐项一致 | 通过（门槛 3） |
| `C2A_highcount` | `5M, b = 64 KiB, a = 1.2` | `R = 1.00, ARE = 0.000372` | `R = 1.00, ARE = 0.000372`（`puts +0.003%`, `wb +0.001%`） | 与 `16b4` 逐项一致 | 通过（门槛 3） |

### 6.2 轨道 B 与第 4 步确认（RocksDB 物理指标）实测汇总

数据来源：[C2B3_analysis.md](../current-data/C2B3_analysis.md)、[C2B3_e2a_16b4_report.md](../current-data/C2B3_e2a_16b4_report.md)、[C2B2_e2b_highcount_report.html](../current-data/C2B2_e2b_highcount_report.html)、[C2B4_analysis.md](../current-data/C2B4_analysis.md)、[C4_confirm_report.html](../current-data/C4_confirm_report.html)。

#### 6.2.1 多实例穿盘与高计数落盘对照（`M10` 编码对照 + `M1`/`H10` 主力对照）

| 实验项 | 用例 / 编码 | `write_amp` | `CacheHit` | `P50 (us)` | `P99 (us)` | `WAL (MiB)` | `Compact (MiB)` | 结论 |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| B3 `title64_wh` | `M10 (12b4, ml=0)` | `3.00` | `82.6%` | `295.4` | `619.6` | `5,769.8` | `8,051.3` | CC 基线 |
| B3 `title64_wh` | **`M10 (16b4, ml=0)`** | **`2.68`** | `77.6%` | **`69.7`** | `654.1` | `5,784.0` | **`6,186.6`** | `puts -0.001%`, `WAL +0.25%`（宿主机吞吐 `93.6` 对 `34.8 MB/s`） |
| B3 `title64_wh` | `M10 (16b-narrow, ml=1)` | `3.03` | `82.0%` | `313.7` | `710.9` | `5,769.8` | `8,256.2` | `P99 +14.7%`，淘汰 |
| B3 `title64_wh` | `M1 (12b4, ml=0)` | `3.19` | `75.4%` | `302.9` | `737.2` | `15,506.8` | `22,519.6` | 写入与延迟均劣于 `M10` |
| B3 `title64_wh` | `H10`（HK 最优） | `4.54` | `50.0%` | `380.6` | `891.1` | `17,587.9` | `46,464.2` | HK 对照基准 |
| B2 `highcount 5M` | `M10 (12b4, a=1.2)` | `1.0104` | — | `17.31` | `148.80` | `8,264.26` | `2.53` | 同场基线（`Flush = 9.04 MiB`, `SST = 80,326 B`） |
| B2 `highcount 5M` | **`M10 (16b4, a=1.2)`** | **`1.0104`** | — | **`17.59`** | **`152.05`** | `8,264.31` | **`2.53`** | **通过门槛 4**（`Flush`/`Compact`/`SST` 逐字节相等，`P50 +1.63%`, `P99 +2.18%`） |

#### 6.2.2 稀疏多 Key（B4）与多种子 / `10M` 压轴复核（C4）

| 实验项 | 用例 | `write_amp` | `CacheHit` | `P50 (us)` | `P99 (us)` | `WAL (MiB)` | `Compact / SST_cp (MiB)` | 结论 |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| B4 稀疏（`512 B`） | **`M10`** | — | — | **`218.1`** | **`436.6`** | **`99.2`** | `SST_cp 37.6` | 稀疏态综合最优 |
| B4 稀疏（`1024 B`） | `M10` | — | — | `262.8` | `574.7` | `143.1` | `SST_cp 53.2` | WAL `+44.3%`、SST `+41.5%` |
| B4 稀疏（`512 B`） | `H10` | — | — | `334.0` | `900.0` | `381.6` | `SST_cp 122.4` | WAL 为 `M10` 的 `3.85×` |
| C4 3 种子均值（`5M`） | **`M10`** | **`3.00`** | **`82.7%`** | **`286.5`** | **`531.4`** | **`5,771.9`** | `Compact 8,106.9` | 3 种子极差稳定 |
| C4 3 种子均值（`5M`） | `M1` | `3.19` | `75.5%` | `334.3` | `726.4` | `15,514.8` | `Compact 22,510.2` | Compaction 为 `M10` 的 `2.78×` |
| C4 3 种子均值（`5M`） | `H10` | `4.43` | `50.0%` | `430.9` | `1,281.6` | `17,590.5` | `Compact 44,445.4` | Compaction 为 `M10` 的 `5.48×` |
| C4 压轴（`10M`） | **`M10`** | **`3.18`** | **`81.6%`** | **`317.7`** | `902.5` | **`11,627.1`** | `Compact 18,188.3` | Compaction 为 `M1` 的 `38.4%`、`H10` 的 `19.8%` |
| C4 压轴（`10M`） | `M1` | `3.25` | `74.5%` | `325.2` | `627.3` | `31,393.8` | `Compact 47,369.5` | WAL 为 `M10` 的 `2.70×` |
| C4 压轴（`10M`） | `H10` | `4.55` | `49.8%` | `407.7` | `1,026.0` | `34,737.2` | `Compact 91,926.7` | Compaction 为 `M10` 的 `5.05×` |

### 6.3 剪枝与选型总台账

| 比较对 | 决定指标 | 结论类型 | 机制说明 | 边界与翻盘条件 | 证据报告 | 重开条件 |
| --- | --- | --- | --- | --- | --- | --- |
| `M7`–`M9`、`H7`–`H9` 对 `M1`/`H1` | `write_bytes`、`mget_keys` | 结构淘汰 | 整块 Blob 每次读写整个计数区；`4 KiB` 极角下写入仍高 `1.43×–2.60×` | 仅在 `Q_dirty ≈ 1` 时接近 | [S1/README.md](../current-data/S1/README.md) | 接入大批量多元素 `ADD`（`m ≥ 16`） |
| `M2`/`M5`/`H2`/`H5` 对 `M3`/`M6`/`H3`/`H6` | `gets`、`write_bytes` | 结构淘汰 | 无索引全槽扫描使 `gets` 增 `1.47×–63.6×`，写入仅省 `≤ 0.11%` | `k = 10` 与 `k = 1000` 双极角均被压制 | [S1/README.md](../current-data/S1/README.md) | 改为内存常驻堆 |
| `M3` 对 `M1`/`M10` | `p99_us`、`gets` | 结构淘汰 | CC 未入堆元素触发全槽扫描，`P5`（`k = 1000`）单实例 `P99` 达 `2,223.6 us`（`M1` 的 `10.2×`） | `k ≥ 100` 起读放大失控 | [C2B2_analysis.md](../current-data/C2B2_analysis.md) | 重构 CC 堆淘汰逻辑 |
| `M1` 对 `M10` | `compaction_write_bytes`、`wal_bytes`、`p99_us` | 条件淘汰（默认 `M10`） | `Heap-Fixed` 拆分 `'H'`/`'V'` 键；穿盘 `64 B / 128 B` 下 `M10` Compaction 为 `M1` 的 `25%–36%`，长元素单实例 WAL 降至 `1/12.3` | 极短元素（`13 B`）或高 `LIST` 占比 `read-heavy`（`k ≥ 500`）下 `M1` 尾延迟更低 | [C2B2_analysis.md](../current-data/C2B2_analysis.md)、[C2B3_analysis.md](../current-data/C2B3_analysis.md) | `item_len ≤ 16 B` 且 `LIST` 占比 `> 20%` |
| `Bucket-Page{512}` 对 `1024` / `2048` | `compaction_write_bytes`、`wal_bytes`、`sst_bytes_after_compact`、`p99_us` | 淘汰 `1024` / `2048`（默认 `512 B`） | 穿盘下 `1024 B` 使 `M10` Compaction `+42.7%`、`CacheHit -3.0 pp`；稀疏态因 L0/L1 不压缩，`1024/2048 B` 使 WAL 增 `+44%/+133%`、SST 增 `+42%/+75%` | 稠密、穿盘、稀疏三态均由 `512 B` 胜出 | [C2B2_p1024_report.md](../current-data/C2B2_p1024_report.md)、[C2B3_analysis.md](../current-data/C2B3_analysis.md)、[C2B4_analysis.md](../current-data/C2B4_analysis.md) | 开启 WAL 压缩及 L0/L1 压缩 |
| `16b4` 对 `16b4-24` | 最高档计数上限、字节对齐、`puts`、`ARE` | 选 `16b4`（淘汰 `16b4-24`） | 全部精度与 `5M` 高计数压力点（`E1-A/B/C`）逐项数值完全一致；`16b4` 保留 `2^32 - 1` 上限与全 `1/2/4 B` 原生对齐 | 仅当极端单桶双热频繁跨 `65,535` 且单元素永不超 `1.67×10^7` 时考虑 `16b4-24` | [C2A_highcount_e1c_report.md](../current-data/C2A_highcount_e1c_report.md) | 出现单 Key 超高并发双热碰撞导致 `16b4` 写入增幅 `> 5%` |
| `16b4 (ml=0)` 对 `12b4` / `16b-narrow` / `16b` / `8b` | `Recall`、`ARE`、`write_amp`、`P99` | 选 `16b4 (ml=0)` | 消除 `12b4` 在 `16 KiB`（`ARE 82.0 → 0.0005`）与 `u = 1M, a = 0.6`（`ARE 2.86 → 0.0029`）的指纹冲突；高计数落盘 `Flush`/`Compact`/`write_amp` 与 `12b4` 逐字节相等，`P50/P99` 差值 `< 2.2%`；且无需开 `ml = 1` | 全工况占优 | [C2A_grid_e1a_report.md](../current-data/C2A_grid_e1a_report.md)、[C2A_alpha_e1b_report.md](../current-data/C2A_alpha_e1b_report.md)、[C2B3_e2a_16b4_report.md](../current-data/C2B3_e2a_16b4_report.md)、[C2B2_e2b_highcount_report.html](../current-data/C2B2_e2b_highcount_report.html) | 需新增热点漂移负载复验 |
| `H10` 对 `H1` / `H3` | `p99_us`、`PeakSST`、`wal_bytes` | HK 内部选 `H10` | 多实例穿盘（`64 B / 128 B`）与稀疏态下，`H10` 延迟与峰值 SST 均优于 `H1` 与 `H3` | 单实例大 `k` 写多（`P5`–`P6`）下 `H3` 写入更低；纯读多下 `H1` `P99` 更低 | [C2B2_analysis.md](../current-data/C2B2_analysis.md)、[C2B3_analysis.md](../current-data/C2B3_analysis.md)、[C2B4_analysis.md](../current-data/C2B4_analysis.md) | 仅部署单实例大 `k` 写多负载 |
| **`CC (M10 + 16b4)` 对 `HK (H10)`** | `Recall`、`ARE`、`compaction_write_bytes`、`wal_bytes`、`p99_us` | **总选型：`M10 + 16b4`** | 精度上 `16b4` 在 `4 KiB`、`16 KiB` 与 `alpha = 0.6` 全面反超 HK（`15/20` 对 `11/20`，`6/6` 对 `4/6`）；存储与延迟上 `M10` 穿盘 Compaction 仅为 `H10` 的 `17%–20%`，稀疏 WAL 少 `3.85×`，`P99` 快 `1.44×–2.06×` | 极小 `512 B` 预算下两者均不达标（HK 误差上界更温和）；单实例 `k = 1000` 写多落后于 `H3` | 全部 A / B / C4 报告 | 新增热点漂移（非平稳流）或大批量 `ADD` 负载 |
