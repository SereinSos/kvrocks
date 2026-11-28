# MVP 测试数据 CSV 指标解读与历史归档对比报告

日期：2026-11-26  
适用范围：`topk-simulator/mvp` 压测程序（`bench_main.cc`）、当前实测数据（`current-data/`）与历史归档数据（`archive/2026年11月24日/`）。

## 1 核心结论

当前最小可行版本（MVP）压测输出的逗号分隔值（CSV）文件包含 33 列指标，比 `archive/2026年11月24日/` 中 85 份历史归档 CSV 的 19 列增加了 14 列。

新增的 14 列全部追加在原有 19 列之后，覆盖 4 类信息：

- 物理写入与写放大（3 列）：`wal_bytes`、`flush_bytes`、`write_amp`。
- 磁盘空间与空间放大（8 列）：`logical_data_bytes`、`sst_bytes_after_flush`、`live_bytes_after_flush`、`space_amp_after_flush`、`sst_bytes_after_compact`、`live_bytes_after_compact`、`space_amp_after_compact`、`peak_sst_bytes`。
- 算法理论内存分解（2 列）：`counter_bytes`、`heap_bytes`。
- 运行口径与异常标记（1 列）：`notes`。

原有 19 列保持列名与顺序不变，但在多实例精度输出与后台任务同步上存在 3 项口径差异（详见第 2 节）。

---

## 2 与历史归档 CSV 的差异

当前 MVP 与 `archive/2026年11月24日/` 的差异分为字段结构差异与采集口径差异两类。

### 2.1 字段结构差异

| 对比维度 | 历史归档（`archive/2026年11月24日/`） | 当前 MVP（`current-data/` 与 `bench_main.cc`） |
|---|---|---|
| CSV 文件数量（核对样本） | 85 份 | 3 份（`run_staged_1M_100_12b4/`） |
| 总列数 | 19 列 | 33 列 |
| 第 1–19 列 | `case_id` 至 `are` | 列名与顺序完全一致 |
| 第 20–22 列 | 无 | `wal_bytes`、`flush_bytes`、`write_amp` |
| 第 23–30 列 | 无 | 8 个空间大小与空间放大列 |
| 第 31–32 列 | 无 | `counter_bytes`、`heap_bytes` |
| 第 33 列 | 无 | `notes` |

### 2.2 采集与输出口径差异

1. **多实例模式下的精度列（`recall`、`precision`、`are`）**：历史归档中的多实例实验（如 `S2-4` 与 `S4-1`，`num_instances = 2000`）直接输出 0 号样本实例的精度数值。当前 MVP 在 `num_instances > 1` 时将这 3 列统一输出为 `NA`，并在 `notes` 写入 `multi_instance_accuracy_na`。原因：多实例模式下仅有 0 号实例接入精确基准，单个实例分摊的命令数较少，不能代表全局精度。
2. **后台任务等待时机**：当前 MVP 在读取 RocksDB Statistics 结束快照前调用 `WaitForBackgroundCompactions()`（默认超时 60 秒），等待运行中和已排队的后台 Flush 与 Compaction 结束；若超时，在 `notes` 追加 `;bg_wait_timeout`。历史归档在采样前未执行该等待，可能漏计尚未完成的后台 Compaction 写字节。
3. **单实例缓存命中率提示**：历史归档与当前 MVP 使用相同的 `block_cache_hit_ratio` 公式。当前 MVP 在 `num_instances == 1` 时通过 `notes` 标记 `single_instance_cache_hit_uncomparable`，提示单实例工作集较小且读请求主要命中 MemTable，该列不宜用于跨布局横向比较。

说明：关于 `write_bytes` 口径，`archive/2026年11月24日/` 与当前 MVP 的 `current-data/` 计算方式一致，均按实际提交给 RocksDB WriteBatch 的 `InternalKey` 与 `value` 字节数累计。以相同参数的 `S1-1` 与 `run_staged_1M_100_12b4` 为例，`M1` 的 `write_bytes` 均为 `1574485072` 字节，`H1` 均为 `3436791087` 字节。更早的 Git 基线版本（`20261123` 批次）曾对每条记录额外加 77 字节固定常数（`kRocksDBRecordFixedOverhead`），当前 MVP 已取消该常数，内存桩模式改用 24 字节 `kRocksDBInternalKeyFixedOverhead` 与真实 RocksDB 逐字节对齐。

注意：离线绘图脚本 `scripts/ch/plot_bench_csv.py`（及英文版 `scripts/en/plot_bench_csv_en.py`）目前仅读取前 19 列，已兼容 `recall`、`precision`、`are` 为 `NA` 的情况，尚未展示新增的 14 列。

---

## 3 33 列指标含义与公式说明

本节按功能将 33 列分为 8 组，表格列出字段含义与边界条件，数学公式统一列于各表格下方。所有源码依据来自 `bench_main.cc`、`common/kv_adapter.h`、`common/trace_runner.h`、`cc/cc_metadata.h` 与 `hk/hk_metadata.h`。

### 3.1 实验标识与参数（第 1–4 列）

这 4 列记录单行实验的配型与静态输入参数，不随运行时变化。

| 列号 | 列名 | 含义 | 取值说明 |
| --- | --- | --- | --- |
| 1 | `case_id` | 实验配型编号 | Cuckoo Counter（CC）为 `M1`–`M9`，HeavyKeeper（HK）为 `H1`–`H9` |
| 2 | `algo` | 算法简称 | `CC` 或 `HK` |
| 3 | `budget_bytes` | 计数结构目标内存预算（字节） | 输入参数 `--budget`（默认 `65536`） |
| 4 | `k` | Top-K 目标榜单长度 | 输入参数 `--k`（默认 `100`） |

### 3.2 命令执行规模（第 5–6 列）

这 2 列区分全流执行命令数与剔除预热段后的正式统计命令数。

| 列号 | 列名 | 含义 | 对应公式 |
|---|---|---|---|
| 5 | `commands` | 实际执行命令总数（含预热） | 见式 (1) |
| 6 | `measured` | 进入正式统计的命令数 | 见式 (2) |

设主命令数为 $N_{\text{main}}$（`--commands`），预热命令数为 $N_{\text{warmup}}$（`--warmup`），并发线程数为 $T$（`--threads`）：

- **式 (1)**（单线程含首条 `RESERVE` 与末条 `LIST`；多线程含初始化阶段计 1 且无末条 `LIST`）：

$$
N_{\text{exec}} = \begin{cases} N_{\text{main}} + 2, & T = 1 \\ N_{\text{main}} + 1, & T > 1 \end{cases}
$$

- **式 (2)**：

$$
N_{\text{meas}} = \begin{cases} N_{\text{main}} - N_{\text{warmup}} + 1, & T = 1 \\ N_{\text{main}} - N_{\text{warmup}}, & T > 1 \end{cases}
$$

### 3.3 KV 逻辑操作与逻辑写字节（第 7–12 列）

这 6 列来自 `KVStats`，仅统计预热结束后、所有 TopK 实例（共 $I$ 个，即 `num_instances`）发出的键值（KV）操作总和。

| 列号 | 列名 | 含义 | 对应公式 |
|---|---|---|---|
| 7 | `gets` | 单点 `Get` 调用次数 | 见式 (3) |
| 8 | `mget_calls` | 批量 `MultiGet` 调用次数 | 见式 (3) |
| 9 | `mget_keys` | `MultiGet` 请求的子键总数 | 见式 (4) |
| 10 | `puts` | 成功提交的 `Put` 记录条数 | 见式 (3) |
| 11 | `deletes` | 成功提交的 `Delete` 记录条数 | 见式 (3) |
| 12 | `write_bytes` | 逻辑写字节总量（字节） | 见式 (5) |

记第 $i$ 个实例的统计计数为 $\mathrm{Get}_i$、$\mathrm{MGet}_i$、$\mathrm{Put}_i$、$\mathrm{Del}_i$，$S_c$ 为第 $c$ 次 `MultiGet` 请求的子键列表，$\mathcal{P}$ 与 $\mathcal{D}$ 分别为实测阶段成功提交的所有 `Put` 与 `Delete` 操作集合：

- **式 (3)**：

$$
N_{\text{get}} = \sum_{i=0}^{I-1} \mathrm{Get}_i, \quad
N_{\text{mget}} = \sum_{i=0}^{I-1} \mathrm{MGet}_i, \quad
N_{\text{put}} = \sum_{i=0}^{I-1} \mathrm{Put}_i, \quad
N_{\text{del}} = \sum_{i=0}^{I-1} \mathrm{Del}_i
$$

- **式 (4)**：

$$
K_{\text{mget}} = \sum_{c=1}^{N_{\text{mget}}} |S_c|
$$

- **式 (5)**：

$$
W_{\text{logical}} = \sum_{p \in \mathcal{P}} \bigl(|k_{\text{int}}(p)| + |v(p)|\bigr) + \sum_{d \in \mathcal{D}} |k_{\text{int}}(d)|
$$

说明：在 RocksDB 模式下，$|k_{\text{int}}|$ 取 `InternalKey(ns_key, subkey, version, slot_id_encoded).Encode()` 的实际字节长度。在内存桩模式下，$|k_{\text{int}}| = 24 + |k_{\text{ns}}| + |k_{\text{sub}}|$，其中 24 字节对应 Kvrocks `InternalKey` 的固定头部（1 字节 `ns_len` + 11 字节 `"__namespace"` + 4 字节 `key_len` + 8 字节 `version`）。`puts`、`deletes`、`write_bytes` 均在 `Write(batch)` 返回成功后累计。

### 3.4 命令延迟（第 13–14 列）

这 2 列统计预热后每条实测命令的端到端执行耗时（包含算法逻辑、包装层缓存与 KV 读写），单位为微秒，保留 3 位小数。

| 列号 | 列名 | 含义 | 边界条件与公式 |
|---|---|---|---|
| 13 | `p50_us` | 命令中位延迟（P50，微秒） | 见式 (6)，取 0.50 分位；`--latency=0` 或无样本时为 `0.000` |
| 14 | `p99_us` | 命令 99 分位延迟（P99，微秒） | 见式 (6)，取 0.99 分位；`--latency=0` 或无样本时为 `0.000` |

设实测阶段采集到的 $n$ 个耗时样本按升序排列为 $t_{(0)} \le t_{(1)} \le \dots \le t_{(n-1)}$。函数 `PercentileUs(samples, p)` 采用最近秩法计算分位数：

- **式 (6)**：

$$
\mathrm{idx}(p, n) = \min\!\Bigl(\max\!\bigl(\lceil p \cdot n \rceil - 1,\; 0\bigr),\; n - 1\Bigr), \quad P_p = t_{(\mathrm{idx}(p, n))}
$$

### 3.5 RocksDB 缓存命中与物理写放大（第 15–16、20–22 列）

这 5 列由 RocksDB Statistics 计数器在“实测结束并等待后台任务完成”与“预热结束基线”两处快照做饱和差值得到。

| 列号 | 列名 | 含义 | 对应 Ticker、公式与 `NA` 条件 |
|---|---|---|---|
| 15 | `block_cache_hit_ratio` | Block Cache 命中率 | `BLOCK_CACHE_HIT` / `BLOCK_CACHE_MISS`，见式 (8)；分母为 0 时输出 `0.000000` |
| 16 | `compaction_write_bytes` | 后台 Compaction 写入字节（字节） | `COMPACT_WRITE_BYTES`，见式 (9) |
| 20 | `wal_bytes` | 预写日志（WAL）写入字节（字节） | `WAL_FILE_BYTES`，见式 (9)；无 RocksDB Statistics 时输出 `NA` |
| 21 | `flush_bytes` | MemTable Flush 写入字节（字节） | `FLUSH_WRITE_BYTES`，见式 (9)；无 RocksDB Statistics 时输出 `NA` |
| 22 | `write_amp` | 综合写放大倍数 | 见式 (10)；无 Statistics 或 `write_bytes = 0` 时输出 `NA` |

- **式 (7)**（饱和差值定义）：

$$
\Delta(X) = \max(X_{\text{end}} - X_{\text{base}},\; 0)
$$

- **式 (8)**（Block Cache 命中率）：

$$
R_{\text{cache}} = \frac{\Delta(\mathrm{Hit})}{\Delta(\mathrm{Hit}) + \Delta(\mathrm{Miss})}
$$

- **式 (9)**（3 类物理写字节）：

$$
W_{\text{compact}} = \Delta(\mathrm{CompactWrite}), \quad
W_{\text{wal}} = \Delta(\mathrm{WalBytes}), \quad
W_{\text{flush}} = \Delta(\mathrm{FlushWrite})
$$

- **式 (10)**（综合写放大倍数）：

$$
\mathrm{WA} = \frac{W_{\text{wal}} + W_{\text{flush}} + W_{\text{compact}}}{W_{\text{logical}}}
$$

说明：`stats_end` 快照在人为触发空间采集（`FlushMemTable` 与可选 `CompactRange`）之前获取，因此上述 5 列不含人为空间探测产生的额外写入。

### 3.6 算法精度（第 17–19 列）

这 3 列由 `ExactTopKOracle` 计算，覆盖全流（含预热段）累计的真实频次，保留 6 位小数。

| 列号 | 列名 | 含义 | 对应公式与 `NA` 条件 |
|---|---|---|---|
| 17 | `recall` | 召回率 | 见式 (12)；当 `num_instances > 1` 时输出 `NA` |
| 18 | `precision` | 精确率 | 见式 (12)；榜单为空时为 `0`，`num_instances > 1` 时输出 `NA` |
| 19 | `are` | 平均相对误差（ARE） | 见式 (12)；榜单为空时为 `0`，`num_instances > 1` 时输出 `NA` |

记全流中所有 `ADD` 与 `INCRBY` 出现过的不同元素集合为 $U$，元素 $x \in U$ 的真实累计频次为 $f(x)$，有效 Top-K 规模为 $k' = \min(k, |U|)$，将 $f(x)$ 降序排列后第 $k'$ 位的频次为 $\tau_{k'}$，算法最终 `LIST` 返回的预测榜单为 $P = \{(x_1, \hat{f}_1), \dots, (x_m, \hat{f}_m)\}$：

- **式 (11)**（真实 Top-K 集合（含并列）与命中数）：

$$
T = \{x \in U \mid f(x) \ge \tau_{k'}\}, \quad
H = \bigl|\{(x, \hat{f}) \in P \mid x \in T\}\bigr|
$$

- **式 (12)**（召回率、精确率与平均相对误差）：

$$
\mathrm{Recall} = \frac{H}{k'}, \quad
\mathrm{Precision} = \frac{H}{|P|}, \quad
\mathrm{ARE} = \frac{1}{|P|} \sum_{\substack{(x, \hat{f}) \in P \\ f(x) > 0}} \frac{|\hat{f} - f(x)|}{f(x)}
$$

### 3.7 磁盘空间与空间放大（第 23–30 列）

这 8 列仅在 RocksDB 模式下采集，统计范围限定为 Kvrocks 的 `PrimarySubkey` 列族（CF）；在内存桩模式下全部输出 `NA`。

采集顺序为：等待后台任务结束 -> 采集 `stats_end` -> 执行同步 `FlushMemTable` 并读取 Flush 后指标 -> 若开启 `--full-compact=1` 则执行全量 `CompactRange` 并读取 Compact 后指标 -> 使用迭代器全表扫描计算 `logical_data_bytes`。

| 列号 | 列名 | 含义 | 来源与 `NA` 条件 |
|---|---|---|---|
| 23 | `logical_data_bytes` | `PrimarySubkey` 列族活跃逻辑数据量（字节） | 迭代器全表扫描，见式 (13) |
| 24 | `sst_bytes_after_flush` | Flush 后有序字符串表（SST）总字节数（字节） | Flush 后 `GetIntProperty(kTotalSstFilesSize)` |
| 25 | `live_bytes_after_flush` | Flush 后估算有效数据字节数（字节） | Flush 后 `GetIntProperty(kEstimateLiveDataSize)` |
| 26 | `space_amp_after_flush` | Flush 后空间放大倍数 | 见式 (14)；`logical_data_bytes = 0` 时输出 `NA` |
| 27 | `sst_bytes_after_compact` | 全量 Compaction 后 SST 总字节数（字节） | Compact 后 `kTotalSstFilesSize`；未开启 `--full-compact=1` 时输出 `NA` |
| 28 | `live_bytes_after_compact` | 全量 Compaction 后估算有效数据字节数（字节） | Compact 后 `kEstimateLiveDataSize`；未开启 `--full-compact=1` 时输出 `NA` |
| 29 | `space_amp_after_compact` | 全量 Compaction 后空间放大下界 | 见式 (14)；未开启 `--full-compact=1` 或 `logical_data_bytes = 0` 时输出 `NA` |
| 30 | `peak_sst_bytes` | 运行期与 Flush 后的 SST 峰值字节数（字节） | 见式 (15) |

- **式 (13)**（活跃逻辑数据量）：

$$
S_{\text{logical}} = \sum_{(k, v) \in \text{PrimarySubkey}} (|k| + |v|)
$$

- **式 (14)**（Flush 后与全量 Compaction 后的空间放大倍数）：

$$
\mathrm{SA}_{\text{flush}} = \frac{S_{\text{sst,flush}}}{S_{\text{logical}}}, \quad
\mathrm{SA}_{\text{compact}} = \frac{S_{\text{sst,compact}}}{S_{\text{logical}}}
$$

- **式 (15)**（运行期与 Flush 后的 SST 峰值）：

$$
S_{\text{sst,peak}} = \max\!\left(\max_{j \in \mathcal{J}} S_{\text{sst}}(t_j),\; S_{\text{sst,flush}}\right)
$$

说明：式 (15) 中的采样点集合 $\mathcal{J}$ 为实测阶段每完成 $\lfloor N_{\text{meas,target}} / 10 \rfloor$ 条命令时读取的 `kTotalSstFilesSize`（多线程模式下仅由 0 号工作线程按自身目标命令数的 10% 步长触发采样）。

### 3.8 算法理论内存分解与运行标记（第 31–33 列）

这 3 列记录算法的静态理论内存占用（用于核对 CC 与 HK 的内存公平性）以及运行口径标记。

| 列号 | 列名 | 含义 | 取值说明与公式 |
|---|---|---|---|
| 31 | `counter_bytes` | 计数数组理论内存占用（字节） | CC 见式 (16)，HK 见式 (17) |
| 32 | `heap_bytes` | 堆结构理论内存占用（字节） | CC 见式 (16)，HK 见式 (17) |
| 33 | `notes` | 口径说明与异常告警标记 | 以 `;` 拼接标签：`single_instance_cache_hit_uncomparable`（`num_instances == 1`）、`multi_instance_accuracy_na`（`num_instances > 1`）、`bg_wait_timeout`（后台等待超时）、`calibration_skipped`（`--calibrate=0`） |

设目标内存预算为 $B_{\text{budget}}$（`--budget`），生成元素定长字节数为 $L_{\text{item}}$（`--item-len`，默认 13），CC 单桶字节数为 $c_{\text{cell}} \in \{8, 16\}$、堆冗余系数默认 $\varepsilon = 0.01$，HK 计数矩阵深度固定 $d = 7$：

- **式 (16)**（CC 理论内存分解）：

$$
w = 2^{\left\lfloor \log_2 \max\left(1,\; \lfloor B_{\text{budget}} / (2 c_{\text{cell}}) \rfloor\right) \right\rfloor}, \quad
M_{\text{counter}}^{\text{CC}} = 2 \cdot w \cdot c_{\text{cell}}, \quad
M_{\text{heap}}^{\text{CC}} = (k + \lceil \varepsilon \cdot k \rceil) \cdot (L_{\text{item}} + 12)
$$

- **式 (17)**（HK 理论内存分解）：

$$
W = \max\!\bigl(1,\; \lfloor B_{\text{budget}} / (7 \times 8) \rfloor\bigr), \quad
M_{\text{counter}}^{\text{HK}} = d \cdot W \cdot 8, \quad
M_{\text{heap}}^{\text{HK}} = k \cdot (L_{\text{item}} + 8)
$$

说明：CC 单个堆槽（`CCSlot`）编码开销为 4 字节 `item_len` + $L_{\text{item}}$ + 4 字节 `f_now` + 4 字节 `f_start`（共 $L_{\text{item}} + 12$ 字节）；HK 单个堆槽（`HKHeapEntry`）编码开销为 4 字节 `item_len` + $L_{\text{item}}$ + 4 字节 `count`（共 $L_{\text{item}} + 8$ 字节）。

---

## 4 输入与输出的三层公式对应关系

全部 33 列 CSV 输出均可由“第 1 层：实验配置输入 -> 第 2 层：运行期原始采样 -> 第 3 层：CSV 输出列”三层因果链唯一确定。其中 4 列为配置直出，2 列为静态公式派生，18 列由运行期原始采样直接聚合或做差得到，8 列为二次比值/极值派生，1 列为条件标签拼接。

### 4.1 三层数据流总览

```mermaid
flowchart LR
  subgraph L1["第 1 层：实验配置输入 (CLI / .env)"]
    C_ID["cases / algo / cc-encoding"]
    C_MEM["budget / k / item-len"]
    C_RUN["commands / warmup / threads / instances"]
    C_SW["latency / full-compact / calibrate / USE_ROCKSDB"]
    C_WL["universe / alpha / workload / seed"]
  end

  subgraph L2["第 2 层：运行期原始采样"]
    R_CMD["executed / measured"]
    R_LAT["latencies_us 样本数组"]
    R_KV["KVStats (预热后跨实例累加)"]
    R_STAT["RocksDB Statistics (stats_base, stats_end)"]
    R_SPACE["SpaceMetricsSnapshot + sampled_peak_sst"]
    R_ORC["ExactTopKOracle freq_ + 末次 LIST"]
  end

  subgraph L3["第 3 层：CSV 33 列输出"]
    O_META["1-4: case_id, algo, budget_bytes, k"]
    O_MEM["31-32: counter_bytes, heap_bytes"]
    O_CMD["5-6: commands, measured"]
    O_LAT["13-14: p50_us, p99_us"]
    O_KV["7-12: gets, mget_calls, mget_keys, puts, deletes, write_bytes"]
    O_PHY["15-16, 20-22: block_cache_hit_ratio, compaction_write_bytes, wal_bytes, flush_bytes, write_amp"]
    O_SPC["23-30: logical_data_bytes, sst/live/space_amp (flush & compact), peak_sst_bytes"]
    O_ACC["17-19: recall, precision, are"]
    O_NOTE["33: notes"]
  end

  C_ID --> O_META
  C_ID --> O_MEM
  C_MEM --> O_META
  C_MEM --> O_MEM

  C_RUN --> R_CMD --> O_CMD
  C_RUN --> R_LAT
  C_SW --> R_LAT --> O_LAT

  C_WL --> R_KV
  C_RUN --> R_KV --> O_KV

  C_SW --> R_STAT
  C_RUN --> R_STAT --> O_PHY
  O_KV -->|"分母 write_bytes"| O_PHY

  C_SW --> R_SPACE --> O_SPC
  C_RUN -->|"10% 采样步长"| R_SPACE

  C_WL --> R_ORC
  C_MEM -->|"k"| R_ORC
  C_RUN -->|"num_instances 门控"| O_ACC
  R_ORC --> O_ACC

  C_RUN --> O_NOTE
  C_SW --> O_NOTE
  R_STAT -->|"bg_wait_timed_out"| O_NOTE
```

### 4.2 逐列端到端映射表（33 列全覆盖）

下表按三层关系列出每列 CSV 的直接输入、中间采样量与对应公式编号（公式正文见第 3 节）。

| 输出列（列号） | 加工类型 | 第 1 层配置输入 | 第 2 层运行期原始采样 | 对应公式与输出规则 |
| --- | --- | --- | --- | --- |
| `case_id` (1) | 配置直出 | `--cases` | 无 | 原样输出选中配型编号（`M1`–`M9`、`H1`–`H9`） |
| `algo` (2) | 配置派生 | `--cases` | 无 | `M*` 映射为 `CC`，`H*` 映射为 `HK` |
| `budget_bytes` (3) | 配置直出 | `--budget` | 无 | 原样输出预算字节数 |
| `k` (4) | 配置直出 | `--k` | 无 | 原样输出 Top-K 长度 |
| `commands` (5) | 计数聚合 | `--commands`, `--threads` | `executed` | 式 (1) |
| `measured` (6) | 计数聚合 | `--commands`, `--warmup`, `--threads` | `measured` | 式 (2) |
| `gets` (7) | 原始聚合 | `--instances`, `--warmup` | 各实例 `get_count` | 式 (3) |
| `mget_calls` (8) | 原始聚合 | `--instances`, `--warmup` | 各实例 `multiget_calls` | 式 (3) |
| `mget_keys` (9) | 原始聚合 | `--instances`, `--warmup` | 各实例 `multiget_keys` | 式 (4) |
| `puts` (10) | 原始聚合 | `--instances`, `--warmup` | 各实例 `put_count` | 式 (3) |
| `deletes` (11) | 原始聚合 | `--instances`, `--warmup` | 各实例 `delete_count` | 式 (3) |
| `write_bytes` (12) | 原始聚合 | `--instances`, `--warmup`, `TOPK_SIM_USE_ROCKSDB` | 各实例 `write_bytes`（每条 `Put`/`Delete` 的键与值字节） | 式 (5) |
| `p50_us` (13) | 样本分位 | `--latency`, `--warmup` | `latencies_us`（耗时样本数组） | 式 (6)（0.50 分位）；`--latency=0` 或无样本时为 `0.000` |
| `p99_us` (14) | 样本分位 | `--latency`, `--warmup` | `latencies_us`（耗时样本数组） | 式 (6)（0.99 分位）；`--latency=0` 或无样本时为 `0.000` |
| `block_cache_hit_ratio` (15) | 双快照派生 | `--warmup`, `TOPK_SIM_USE_ROCKSDB` | `stats_base` / `stats_end` 的 `BLOCK_CACHE_HIT` 与 `BLOCK_CACHE_MISS` | 式 (7)、式 (8)；分母为 0 时输出 `0.000000` |
| `compaction_write_bytes` (16) | 双快照差值 | `--warmup`, `TOPK_SIM_USE_ROCKSDB` | `stats_base` / `stats_end` 的 `COMPACT_WRITE_BYTES` | 式 (7)、式 (9) |
| `recall` (17) | 基准比对 | `--k`, `--instances` | `ExactTopKOracle::freq_`、末次 `LIST` | 式 (11)、式 (12)；`num_instances > 1` 时输出 `NA` |
| `precision` (18) | 基准比对 | `--k`, `--instances` | `ExactTopKOracle::freq_`、末次 `LIST` | 式 (11)、式 (12)；`num_instances > 1` 时输出 `NA` |
| `are` (19) | 基准比对 | `--k`, `--instances` | `ExactTopKOracle::freq_`、末次 `LIST` | 式 (11)、式 (12)；`num_instances > 1` 时输出 `NA` |
| `wal_bytes` (20) | 双快照差值 | `--warmup`, `TOPK_SIM_USE_ROCKSDB` | `stats_base` / `stats_end` 的 `WAL_FILE_BYTES` | 式 (7)、式 (9)；无 Statistics 时输出 `NA` |
| `flush_bytes` (21) | 双快照差值 | `--warmup`, `TOPK_SIM_USE_ROCKSDB` | `stats_base` / `stats_end` 的 `FLUSH_WRITE_BYTES` | 式 (7)、式 (9)；无 Statistics 时输出 `NA` |
| `write_amp` (22) | 二次派生 | `--warmup`, `TOPK_SIM_USE_ROCKSDB` | 第 16、20、21 列物理写与第 12 列 `write_bytes` | 式 (10)；无 Statistics 或 `write_bytes = 0` 时输出 `NA` |
| `logical_data_bytes` (23) | 扫描聚合 | `TOPK_SIM_USE_ROCKSDB` | `PrimarySubkey` 迭代器全表遍历 | 式 (13)；非 RocksDB 模式输出 `NA` |
| `sst_bytes_after_flush` (24) | 属性直读 | `TOPK_SIM_USE_ROCKSDB` | Flush 后 `kTotalSstFilesSize` | 直接输出属性字节数；非 RocksDB 模式输出 `NA` |
| `live_bytes_after_flush` (25) | 属性直读 | `TOPK_SIM_USE_ROCKSDB` | Flush 后 `kEstimateLiveDataSize` | 直接输出属性字节数；非 RocksDB 模式输出 `NA` |
| `space_amp_after_flush` (26) | 二次派生 | `TOPK_SIM_USE_ROCKSDB` | 第 24 列与第 23 列 `logical_data_bytes` | 式 (14)；`logical_data_bytes = 0` 或非 RocksDB 模式输出 `NA` |
| `sst_bytes_after_compact` (27) | 属性直读 | `--full-compact`, `TOPK_SIM_USE_ROCKSDB` | Compact 后 `kTotalSstFilesSize` | 直接输出属性字节数；未开启 `--full-compact=1` 时输出 `NA` |
| `live_bytes_after_compact` (28) | 属性直读 | `--full-compact`, `TOPK_SIM_USE_ROCKSDB` | Compact 后 `kEstimateLiveDataSize` | 直接输出属性字节数；未开启 `--full-compact=1` 时输出 `NA` |
| `space_amp_after_compact` (29) | 二次派生 | `--full-compact`, `TOPK_SIM_USE_ROCKSDB` | 第 27 列与第 23 列 `logical_data_bytes` | 式 (14)；未开启或 `logical_data_bytes = 0` 时输出 `NA` |
| `peak_sst_bytes` (30) | 极值派生 | `--commands`, `--warmup`, `TOPK_SIM_USE_ROCKSDB` | 运行期每 10% 采样 `sampled_peak_sst` 与第 24 列 | 式 (15)；非 RocksDB 模式输出 `NA` |
| `counter_bytes` (31) | 静态派生 | `--cases`, `--budget`, `--cc-encoding` | 无 | CC 见式 (16)，HK 见式 (17) |
| `heap_bytes` (32) | 静态派生 | `--cases`, `--k`, `--item-len` | 无 | CC 见式 (16)，HK 见式 (17) |
| `notes` (33) | 条件标记 | `--instances`, `--calibrate` | `bg_wait_timed_out` | 按 `;` 拼接单/多实例标签、后台等待超时标签与跳过校准标签 |

### 4.3 按配置输入反查受影响的公式与输出列

调整某一实验配置参数时，可通过下表定位其直接参与公式计算或触发输出门控的 CSV 列。

| 配置输入（CLI / `.env`） | 直接进入公式或门控的 CSV 列 | 涉及公式与作用机制 |
|---|---|---|
| `--budget` / `MEMORY_BUDGET` | `budget_bytes`、`counter_bytes` | 式 (16)、式 (17)：决定 CC 的桶数与 HK 的宽度，间接影响冲突率与精度 |
| `--k` / `TOPK_K` | `k`、`heap_bytes`、`recall`、`precision`、`are` | 式 (11)、式 (12)、式 (16)、式 (17)：决定堆槽数量与有效 Top-K 规模 |
| `--cc-encoding` / `CC_ENCODING` | `counter_bytes` | 式 (16)：决定 CC 单桶字节数（8 或 16 字节）与桶数 |
| `--item-len` / `ITEM_LEN` | `heap_bytes` | 式 (16)、式 (17)：直接进入堆槽字节公式，间接改变每个元素的持久化体积 |
| `--commands` / `--warmup` | `commands`、`measured`、`peak_sst_bytes` | 式 (1)、式 (2)、式 (15)：决定统计窗口长度、预热基线重置点与 SST 10% 采样步长 |
| `--threads` / `NUM_THREADS` | `commands`、`measured`、`peak_sst_bytes` | 式 (1)、式 (2)、式 (15)：切换单/多线程路径，改变末条 `LIST` 计数与 0 号线程采样步长 |
| `--instances` / `NUM_INSTANCES` | `recall`、`precision`、`are`、`notes` | 大于 1 时将精度输出设为 `NA` 并切换 `notes` 标签，同时将 `KVStats` 设为多实例总和 |
| `--latency` | `p50_us`、`p99_us` | 式 (6)：为 `0` 时跳过单命令计时，两列输出 `0.000` |
| `--full-compact` | `sst_bytes_after_compact`、`live_bytes_after_compact`、`space_amp_after_compact` | 式 (14)：为 `0` 时跳过全量 `CompactRange`，3 列输出 `NA` |
| `--calibrate` | `notes` | 为 `0` 时跳过前置校准并在 `notes` 追加 `;calibration_skipped` |
| `TOPK_SIM_USE_ROCKSDB` | 第 15–16、20–30 列及第 12 列 `write_bytes` 计算方式 | 关闭时 RocksDB 物理写与空间列均输出 `NA`，`write_bytes` 改用 24 字节固定头估算 |

---

## 5 实测样本验算

使用 `current-data/run_staged_1M_100_12b4/results_1M_100_12b4.csv` 中的 `M1` 与 `H1`（参数：`budget_bytes = 65536`、`k = 100`、`item_len = 13`、`cc_encoding = 12b4`、`commands = 1000000`、`warmup = 100000`、`full_compact = 0`）验算核心派生公式，结果与 CSV 逐位一致。

| 指标 | 对应公式 | `M1`（CC）验算值 | `H1`（HK）验算值 | CSV 实测值（M1 / H1） |
|---|---|---|---|---|
| `write_amp` | 式 (10) | `1.010920` | `1.009965` | `1.010920` / `1.009965` |
| `space_amp_after_flush` | 式 (14) | `3.927342` | `4.908834` | `3.927342` / `4.908834` |
| `counter_bytes` | 式 (16) / 式 (17) | `65536` | `65520` | `65536` / `65520` |
| `heap_bytes` | 式 (16) / 式 (17) | `2525` | `2100` | `2525` / `2100` |
| `space_amp_after_compact` | 式 (14) | `NA`（未开启） | `NA`（未开启） | `NA` / `NA` |

代入明细如下：

$$
\mathrm{WA}_{\text{M1}} = \frac{1589484420 + 1756407 + 437466}{1574485072} = 1.010920, \quad
\mathrm{WA}_{\text{H1}} = \frac{3466243119 + 3853145 + 942060}{3436791087} = 1.009965
$$

$$
\mathrm{SA}_{\text{flush,M1}} = \frac{291668}{74266} = 3.927342, \quad
\mathrm{SA}_{\text{flush,H1}} = \frac{362375}{73821} = 4.908834
$$

$$
M_{\text{counter}}^{\text{CC}} = 2 \times 2048 \times 16 = 65536, \quad
M_{\text{counter}}^{\text{HK}} = 7 \times 1170 \times 8 = 65520
$$

$$
M_{\text{heap}}^{\text{CC}} = (100 + \lceil 0.01 \times 100 \rceil) \times (13 + 12) = 2525, \quad
M_{\text{heap}}^{\text{HK}} = 100 \times (13 + 8) = 2100
$$
