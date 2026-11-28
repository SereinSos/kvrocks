# RocksDB 三组指标因果关系与去留权重说明

日期：2026-11-27
依据：`common/trace_runner.h`、`common/kv_adapter.h`、`bench_main.cc`、`doc/07-测试体系解读清单.md`

## 1 结论

1. **三组 RocksDB 指标之间存在明确的因果传导**：上游逻辑 KV 读写量（`gets`、`mget_keys`、`puts`、`write_bytes`）同时驱动“延迟与缓存”“写放大”“空间放大”三组结果；写放大引发的后台 Flush/Compaction 又会反过来推高尾延迟（`p99_us`），并在合并完成前推高运行期磁盘峰值（`peak_sst_bytes`）。
2. **当前 15 个 RocksDB 指标中存在明显共线与派生成对冗余**：真正决定选型结论的核心指标只有 6 个（`p50_us`、`p99_us`、`compaction_write_bytes`、`write_amp`、`space_amp_after_flush`、`peak_sst_bytes`）；其余 9 个属于分子分母拆解或诊断归因指标，适合折叠到详情视图，不宜全部铺在截图主表中。
3. **跨组解读边界**：`write_amp` 是相对 `write_bytes` 的比值，单看 `write_amp` 可能误判总写入量；单实例（`instances = 1`）下 `block_cache_hit_ratio` 不可横向比较，必须在图表上显式标注口径。

## 2 跨组因果关系图

```mermaid
flowchart LR
  L["逻辑 KV 层<br/>Gets / MGetKeys / Puts / WriteBytes"]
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
  CMP -->|"后台 I/O 争抢与写停顿"| LAT
```

说明：
- **上游驱动**：逻辑 `write_bytes` 决定 WAL 写入量、MemTable 填满速度与刷盘频率；逻辑 `gets` / `mget_keys` 决定读请求路径长度与 Block Cache 访问压力。
- **组间反馈**：`flush_bytes` 和 `compaction_write_bytes` 越高，后台 I/O 与锁竞争越重，直接拉高 `p99_us`；旧版本在 Compaction 清理前持续留在 L0/L1 SST 中，直接推高 `peak_sst_bytes` 和 `space_amp_after_flush`。

## 3 逐组指标定义、因果链与结论权重

各组权重表示“该指标在**本组结论**中的决策占比”，每组合计 100%；档位分为 **主表必留（P0）**、**按场景保留（P1）**、**折叠进详情（P2）**。

### 3.1 RocksDB 延迟与缓存（3 项）

| 指标 | 计算口径（`common/trace_runner.h`） | 组内因果位置 | 结论权重 | 去留建议 |
|---|---|---|---|---|
| `p50_us` | 稳态命令耗时中位数（微秒） | 最终结果：反映常规路径成本与吞吐 | **50%** | **P0 主表必留** |
| `p99_us` | 稳态命令耗时 99 分位（微秒） | 最终结果：暴露后台 Compaction、Flush 与大 Blob 写入抖动 | **35%** | **P0 主表必留** |
| `block_cache_hit_ratio` | `BLOCK_CACHE_HIT / (HIT + MISS)` | 中间归因：解释“穿盘读”是否导致延迟上升 | **15%** | **P1 按场景保留**（仅 `instances > 1` 时有效） |

注意：当 `instances = 1` 且预算较小时（如 64 KiB），热点数据主要命中 MemTable，几乎不触发 Block Cache 访问，`block_cache_hit_ratio` 对延迟没有解释力。此时必须由 `notes` 中的 `single_instance_cache_hit_uncomparable` 在图上标出。

### 3.2 RocksDB 写放大（4 项）

公式：`write_amp = (wal_bytes + flush_bytes + compaction_write_bytes) / write_bytes`（`common/trace_runner.h` 第 371 行）。

| 指标 | 计算口径 | 组内因果位置 | 结论权重 | 去留建议 |
|---|---|---|---|---|
| `compaction_write_bytes` | 实测阶段 `COMPACT_WRITE_BYTES` 增量 | 核心结果：长期压测中物理写放大的主要来源，最能区分布局在 LSM 层的优劣 | **40%** | **P0 主表必留** |
| `write_amp` | 物理总写字节 ÷ 逻辑 `write_bytes` | 汇总比值：量化存储引擎把逻辑写入放大了多少倍 | **30%** | **P0 主表必留** |
| `flush_bytes` | 实测阶段 `FLUSH_WRITE_BYTES` 增量 | 中间诊断：验证是否触发 MemTable 刷盘及 Flush 占比 | **20%** | **P2 折叠详情** |
| `wal_bytes` | 实测阶段 `WAL_FILE_BYTES` 增量 | 强共线项：每次写入必落 WAL，`wal_bytes ≈ 1.01 × write_bytes`，对方案排序几乎无独立增量 | **10%** | **P2 折叠详情** |

注意：不得脱离 `write_bytes` 单独比较 `write_amp`。若某布局逻辑 `write_bytes` 本身很大，其 `write_amp` 比值可能不高，但物理总写（`wal_bytes + flush_bytes + compaction_write_bytes`）仍然远高于低逻辑写布局。

### 3.3 RocksDB 空间放大（8 项）

公式（`common/trace_runner.h` 第 378–394 行）：
- `space_amp_after_flush = sst_bytes_after_flush / logical_data_bytes`
- `space_amp_after_compact = sst_bytes_after_compact / logical_data_bytes`
- `peak_sst_bytes = max(运行期每 10% 采样 SST, sst_bytes_after_flush)`

| 指标 | 计算口径 | 组内因果位置 | 结论权重 | 去留建议 |
|---|---|---|---|---|
| `space_amp_after_flush` | Flush 后 SST 总字节 ÷ 逻辑数据字节 | 核心结果：反映自然运行结束时旧版本覆盖堆积造成的真实空间放大 | **35%** | **P0 主表必留** |
| `peak_sst_bytes` | 运行期与 Flush 后的 SST 最大值 | 核心约束：决定磁盘容量水位线，反映写放大导致的瞬时膨胀 | **25%** | **P0 主表必留** |
| `space_amp_after_compact` | 全量 `CompactRange` 后 SST ÷ 逻辑字节 | 下界指标：清除旧版本后的静态编码空间放大（仅 `--full-compact=1` 时非 `NA`） | **15%** | **P1 按场景保留**（开启 compact 时显示） |
| `sst_bytes_after_flush` | Flush 后全部 SST 文件字节 | `space_amp_after_flush` 的分子，提供绝对体积感知 | **10%** | **P2 折叠详情** |
| `logical_data_bytes` | 遍历 `PrimarySubkey` CF 得到的全库逻辑字节 | 空间放大的分母，用于核对各方案逻辑数据量是否可比 | **10%** | **P2 折叠详情** |
| `sst_bytes_after_compact` | 全量 Compact 后 SST 文件字节 | 与 `space_amp_after_compact` 高度冗余（分子与比值二选一即可） | **3%** | **P2 折叠详情** |
| `live_bytes_after_flush` | Flush 后 RocksDB 估算有效数据字节 | 诊断项：与 `sst_bytes_after_flush` 对比看垃圾版本占比 | **2%** | **P2 折叠详情** |
| `live_bytes_after_compact` | 全量 Compact 后估算有效数据字节 | 极高冗余：全量 Compact 后基本等于 `sst_bytes_after_compact` | **0%** | **建议默认隐藏** |

## 4 指标去留决策表（供勾选）

如果目标是让 HTML 报表**既能一屏清晰截图、又不丢诊断信息**，建议将表格分为两档视图：

1. **截图主表视图（默认，13–14 列，无横向滚动）**：
   - 方案标识（3 列）：`Case`、`Algo`、`存储布局`
   - 逻辑 KV 层（3 列）：`Gets`、`MGetKeys`、`WriteBytes`（或按需加 `Puts`）
   - RocksDB 延迟与缓存（2 列）：`P50 (us)`、`P99 (us)`（多实例时自动带 `CacheHit`）
   - RocksDB 写放大（2 列）：`Compact`、`WriteAmp`
   - RocksDB 空间放大（2 列）：`SpaceAmp(F)`、`PeakSST`（开启 `--full-compact=1` 时带 `SpaceAmp(C)`）
   - 算法层（2 列）：`Recall`、`ARE`
2. **全量诊断视图（一键切换，含 33 列与顶部来源层复选框）**：
   - 展开 `MGetCalls`、`Puts`、`Deletes`、`WAL`、`Flush`、`Logical`、`SST(Flush)`、`Live(Flush)`、`SST(Compact)`、`Live(Compact)`、`Precision`、`CounterBytes`、`HeapBytes`、`Notes`。

说明：CSV 文件仍保留全部 33 列不做删减，上述去留仅控制 HTML 可视化报表的默认展示层，确保历史脚本与离线分析完全兼容。
