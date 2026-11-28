# TopK 模拟器四阶段漏斗实验组织方案

本文档按“先布局剪枝 → 再划算法分水岭 → 单算法纵深 → 极限压轴”的顺序组织全量实验，避免 18 组布局与全量参数做笛卡尔积膨胀，同时保证每一步剪枝都有数据依据。

---

## 0. 全局固定项

以下参数在四个阶段中默认保持一致，仅在对应对照实验里显式覆盖：

- 运行模式：`--rocksdb`（嵌入式 Kvrocks RocksDB，`kvrocks-cuckoo-pr3567/build/topk_sim_bench`）
- 随机种子：`--seed=42`
- 元素唯一数：`--universe=100000`
- CC 固定超参：`epsilon = 0.01`, `delta = 10`；默认 `--cc-encoding=12b4 --cc-maxloop=0`
- HK 固定超参：`depth = 7`, `decay = 0.9`
- 运行控制：`--no-wal-archive --no-drop-caches --fresh --no-smoke -y`（每组结果自动归档至 `topk-simulator/mvp/current-data/<编号>_<参数标签>/`，编号由 `--exp` 指定，见第 2 节对应表）
- OS page cache：不限制，与生产环境一致。Block Cache 未命中的读请求由 OS page cache 接住，本方案不测磁盘读延迟。因此不需要清理 page cache，所有命令都加 `--no-drop-caches`。

---

## 1. 四阶段漏斗总览

| 阶段 | 主题 | 待跑 Case | 核心目标 | 剪枝结论（进入下一阶段前提） |
|---|---|---|---|---|
| **阶段 1** | 布局剪枝 | `M1–M6, H1–H6` + `M1, M7` | 在标准档淘汰劣势物理布局 | 确认 `Bucket-Page 512B` 与小 `k` 下 `Heap-Blob` 最优，后续从 18 组收敛为 **`M1 vs H1`** |
| **阶段 2** | 算法分水岭 | `M1, H1` | 在 4 个最可能反转胜负的边界对决 CC 与 HK | 划清生产预算、读主导与 Block Cache 压力场景下 `M1` 全面占优的分水岭，**后续不再带 `H1` 陪跑** |
| **阶段 3** | 单算法纵深 | 仅 `M1` 或 `M1–M3` | 补齐 CC 编码演进与 Heap 布局切换拐点 | 坐实 `12b4` 编码选型，并按 `k × (item_len + 12)` 标出 `Heap-Blob → Heap-Slot` 约 16 KiB 切换线 |
| **阶段 4** | 压轴极限对照 | `M1, H1` | 在 S2-4 配置上把流量提到 10M 收尾验证 | 产出 Proposal 最终压轴性能与吞吐数据 |

---

## 2. 各阶段实验明细与参考命令

以下命令均在仓库根目录 `/home/kurisu/kvrocks-dev` 下执行。每条命令都用 `--exp=<编号>` 指定实验编号，结果目录为 `current-data/<编号>_<参数标签>/`，目录里有合并 CSV、单组 CSV、`db/<case>/` 和 HTML 报告。同一命令不带 `--resume` 时，会覆盖同名目录。

一个编号对应多次运行时，按顺序加字母后缀（a、b、c……）。编号与结果目录的对应关系如下：

| 编号 | 变量取值 | 结果目录（`current-data/` 下） |
|---|---|---|
| S1-1 | 标准档，M1–M6、H1–H6 | `S1-1_1M_100_12b4_ml0` |
| S1-2 | 200K，M1、M7 | `S1-2_200K_100_12b4_ml0` |
| S2-1 | read-heavy | `S2-1_1M_100_12b4_ml0_rh` |
| S2-2a | budget=448 B，k=10 | `S2-2a_1M_10_12b4_ml0_b448B` |
| S2-2b | budget=512 B，k=10 | `S2-2b_1M_10_12b4_ml0_b512B` |
| S2-2c | write-heavy，budget=16 KiB | `S2-2c_1M_100_12b4_ml0_b16K` |
| S2-2d | write-heavy，budget=128 KiB | `S2-2d_1M_100_12b4_ml0_b128K` |
| S2-2e | read-heavy，budget=16 KiB | `S2-2e_1M_100_12b4_ml0_b16K_rh` |
| S2-2f | read-heavy，budget=128 KiB | `S2-2f_1M_100_12b4_ml0_b128K_rh` |
| S2-3a | alpha=0.8 | `S2-3a_1M_100_12b4_ml0_a0.8` |
| S2-3b | alpha=1.2 | `S2-3b_1M_100_12b4_ml0_a1.2` |
| S2-4 | 2000 Key，8 线程，BC 64 MiB | `S2-4_1M_100_12b4_ml0_i2000_t8_bc64M` |
| S2-4s | 同 S2-4，打开 RocksDB 统计输出 | `S2-4s_1M_100_12b4_ml0_i2000_t8_bc64M` |
| S3-1a | encoding=8b | `S3-1a_1M_100_8b_ml0` |
| S3-1b | encoding=16b | `S3-1b_1M_100_16b_ml0` |
| S3-1c | encoding=16b-narrow | `S3-1c_1M_100_16b-narrow_ml0` |
| S3-1d | encoding=12b4，maxloop=1 | `S3-1d_1M_100_12b4_ml1` |
| S3-2a | item_len=13，k=10 | `S3-2a_1M_10_12b4_ml0` |
| S3-2b | item_len=13，k=500 | `S3-2b_1M_500_12b4_ml0` |
| S3-2c | item_len=13，k=1000 | `S3-2c_1M_1000_12b4_ml0` |
| S3-2d | item_len=64，k=100 | `S3-2d_1M_100_12b4_ml0_len64` |
| S3-2e | item_len=64，k=200 | `S3-2e_1M_200_12b4_ml0_len64` |
| S3-2f | item_len=128，k=100 | `S3-2f_1M_100_12b4_ml0_len128` |
| S3-2g | item_len=128，k=200 | `S3-2g_1M_200_12b4_ml0_len128` |
| S4-1 | 10M，2000 Key，8 线程，BC 64 MiB，打开 RocksDB 统计输出 | `S4-1_10M_100_12b4_ml0_i2000_t8_bc64M` |

### MemTable 与 Block Cache 命中统计（S2-4s、S4-1）

CSV 里的 `block_cache_hit_ratio` 只统计 Block Cache，并且混有 index 块和 filter 块。在 MemTable 里命中的读请求不会查 Block Cache，CSV 里看不到。单实例实验（`instances = 1`）数据量小，读请求大多由 MemTable 返回，`block_cache_hit_ratio` 不宜用于跨布局比较（CSV 末列 `notes` 标注 `single_instance_cache_hit_uncomparable`）。S2-4s 和 S4-1 传入 `topk-simulator/mvp/run_plan_stats.env`，用来补上 MemTable 和数据块命中统计。

说明：`kvrocks_stats.conf` 第 944 行配置了 `rocksdb.compression snappy`。`logical_data_bytes` 按未压缩的 `key + value` 长度求和，SST 文件启用 Snappy 压缩后，`space_amp_after_flush` 与 `space_amp_after_compact` 可能小于 1。

- `run_plan_stats.env` 与 `run_plan_full.env` 只有一处不同：`KVROCKS_CONF` 指向 `topk-simulator/mvp/kvrocks_stats.conf`。
- `kvrocks_stats.conf` 是 `kvrocks-cuckoo-pr3567/kvrocks.conf` 的副本，只把 `rocksdb.stats_dump_period_sec` 从 0 改为 5。重新生成的命令：
  ```bash
  sed 's/^rocksdb\.stats_dump_period_sec .*/rocksdb.stats_dump_period_sec 5/' \
    kvrocks-cuckoo-pr3567/kvrocks.conf > topk-simulator/mvp/kvrocks_stats.conf
  ```
- RocksDB 每 5 秒向 `db/<case>/LOG` 写一次 `STATISTICS`。跑完后用下面的命令提取最后一次输出：
  ```bash
  python3 topk-simulator/mvp/scripts/parse_rocksdb_log.py \
    topk-simulator/mvp/current-data/S2-4s_1M_100_12b4_ml0_i2000_t8_bc64M \
    topk-simulator/mvp/current-data/S4-1_10M_100_12b4_ml0_i2000_t8_bc64M \
    --csv topk-simulator/mvp/current-data/rocksdb_log_stats.csv
  ```
- 输出包含以下列：
  - `memtable_hit_ratio`：MemTable 命中占比。不存在的 Key（未写过的全 0 页）也计为未命中。
  - `bc_data_hit_ratio`：只统计数据块的 Block Cache 命中率。
  - `l0_hit`、`l1_hit`、`l2andup_hit`：读请求在哪一层 SST 命中。
- 计数从 DB 打开时开始累计，包含预热段，只能作为近似值。
- S2-4s 和 S2-4 的 seed 相同。两组的 P50/P99 可以用来确认统计输出没有影响延迟。

不得同时运行两条 `topk_bench.sh` 命令。所有实验共用 `topk-simulator/mvp/run_staged/` 暂存目录，后启动的命令会删除这个目录，破坏正在运行的实验。

### 阶段 1：布局剪枝（收敛到 `M1 vs H1`）

**目标**：区分“布局带来的写放大”与“算法带来的写放大”，淘汰 `Bucket-Blob`、`Bucket-Page 2048B` 与小 `k` 下的 `Heap-Slot`。

1. **S1-1 标准档全非 Blob 布局**（`1M / 64 KiB / k=100 / alpha=1.0 / 13 B / write-heavy`）：
   ```bash
   ./topk-simulator/mvp/scripts/topk_bench.sh \
     --exp=S1-1 \
     --cases=M1,M2,M3,M4,M5,M6,H1,H2,H3,H4,H5,H6 \
     --commands=1000000 --warmup=100000 --universe=100000 --alpha=1.0 --item-len=13 \
     --workload=write-heavy --budget=65536 --k=100 --seed=42 \
     --cc-encoding=12b4 --cc-maxloop=0 --instances=1 --threads=1 \
     --no-wal-archive --no-drop-caches --fresh --no-smoke -y
   ```
2. **S1-2 `Bucket-Page` vs `Bucket-Blob` 写放大对照**（`200K` 控制磁盘开销）：
   ```bash
   ./topk-simulator/mvp/scripts/topk_bench.sh \
     --exp=S1-2 \
     --cases=M1,M7 \
     --commands=200000 --warmup=20000 --universe=100000 --alpha=1.0 --item-len=13 \
     --workload=write-heavy --budget=65536 --k=100 --seed=42 \
     --cc-encoding=12b4 --cc-maxloop=0 --instances=1 --threads=1 \
     --no-wal-archive --no-drop-caches --fresh --no-smoke -y
   ```

**剪枝判据**：`M1`（512 B/页 + `Heap-Blob`）在逻辑写入、后台 Compaction 写入与 P50/P99 延迟上同时优于 `M4`（2048 B/页）、`M7`（Blob）及 `M2/M3`（`Heap-Slot`），且 `H1` 同样为 HK 最优布局。

M1这边：P50/P99确实最好，逻辑写入和后台Compaction写入不是第一
H1这边：同样结论

---

### 阶段 2：划出 M 与 H 的分水岭（仅跑 `M1 vs H1`）

**目标**：集中扫描 4 个最可能让 HK 反超的维度，给出“此后不再带 H”的数据依据。

1. **S2-1 读写比例（`read-heavy` 对照，`warmup=200000` 保证榜单填满）**：
   ```bash
   ./topk-simulator/mvp/scripts/topk_bench.sh \
     --exp=S2-1 \
     --cases=M1,H1 \
     --commands=1000000 --warmup=200000 --universe=100000 --alpha=1.0 --item-len=13 \
     --workload=read-heavy --budget=65536 --k=100 --seed=42 \
     --cc-encoding=12b4 --cc-maxloop=0 --instances=1 --threads=1 \
     --no-wal-archive --no-drop-caches --fresh --no-smoke -y
   ```
   说明：写主导基准复用阶段 1 的 `S1-1` 中 `M1, H1`。

M1优势大，尤其是Compaction Write。

3. **S2-2 内存预算梯度（极小规格 + Redis/Dragonfly 生产档位）**：
   - 极小规格（`448 B` 对齐 RedisBloom 默认 `d=7, w=8`；`512 B` 严格等字节；`k=10`）：
     ```bash
     for spec in a:448 b:512; do
       IFS=: read -r sub b <<< "${spec}"
       ./topk-simulator/mvp/scripts/topk_bench.sh \
         --exp="S2-2${sub}" \
         --cases=M1,H1 \
         --commands=1000000 --warmup=100000 --universe=100000 --alpha=1.0 --item-len=13 \
         --workload=write-heavy --budget="${b}" --k=10 --seed=42 \
         --cc-encoding=12b4 --cc-maxloop=0 --instances=1 --threads=1 \
         --no-wal-archive --no-drop-caches --fresh --no-smoke -y
     done
     ```

两种topk实例预算下：M1的精度完全不可以接受（很低）其余持平

   - 生产预算档（`16 KiB`、`128 KiB`，`64 KiB` 复用 `S1-1` 与 `S2-1`，覆盖写主导与读主导）：
     ```bash
     for spec in c:write-heavy:16384 d:write-heavy:131072 e:read-heavy:16384 f:read-heavy:131072; do
       IFS=: read -r sub wl b <<< "${spec}"
       wup=$([[ "${wl}" == "read-heavy" ]] && echo 200000 || echo 100000)
       ./topk-simulator/mvp/scripts/topk_bench.sh \
         --exp="S2-2${sub}" \
         --cases=M1,H1 \
         --commands=1000000 --warmup="${wup}" --universe=100000 --alpha=1.0 --item-len=13 \
         --workload="${wl}" --budget="${b}" --k=100 --seed=42 \
         --cc-encoding=12b4 --cc-maxloop=0 --instances=1 --threads=1 \
         --no-wal-archive --no-drop-caches --fresh --no-smoke -y
     done
     ```

在生产预算下，M1的水平回归到和H1齐平，且其余项更优于H1


2. **S2-3 分布偏斜度（`alpha = 0.8 / 1.2`，`1.0` 复用 `S1-1`）**：
   ```bash
   for spec in a:0.8 b:1.2; do
     IFS=: read -r sub a <<< "${spec}"
     ./topk-simulator/mvp/scripts/topk_bench.sh \
       --exp="S2-3${sub}" \
       --cases=M1,H1 \
       --commands=1000000 --warmup=100000 --universe=100000 --alpha="${a}" --item-len=13 \
       --workload=write-heavy --budget=65536 --k=100 --seed=42 \
       --cc-encoding=12b4 --cc-maxloop=0 --instances=1 --threads=1 \
       --no-wal-archive --no-drop-caches --fresh --no-smoke -y
   done
   ```

在这两种偏斜度下，M1均优于H1



3. **S2-4 多 Key Block Cache 压力与并发（`2000 Key / 64 MiB BC / 16 MiB WB / 8 线程`）**：

   说明：命令按 Key 平均分配，每个 Key 约 500 条命令（1,000,000 ÷ 2000）。精度只统计第 0 个 Key，榜单未进入稳定状态。本组只用 P50/P99、`write_bytes` 和 `block_cache_hit_ratio`，不报精度（`instances > 1` 时 CSV 的 `recall`、`precision`、`are` 输出 `NA`，`notes` 标注 `multi_instance_accuracy_na`）。开跑后先确认 `block_cache_hit_ratio` 明显低于 1。

   ```bash
   ./topk-simulator/mvp/scripts/topk_bench.sh \
     --exp=S2-4 \
     --cases=M1,H1 \
     --commands=1000000 --warmup=100000 --universe=100000 --alpha=1.0 --item-len=13 \
     --workload=write-heavy --budget=65536 --k=100 --seed=42 \
     --cc-encoding=12b4 --cc-maxloop=0 \
     --instances=2000 --threads=8 --block-cache-mb=64 --write-buffer-mb=16 \
     --no-wal-archive --no-drop-caches --fresh --no-smoke -y
   ```

   S2-4s：同一配置打开 RocksDB 统计输出，补上 MemTable 和数据块命中率（见第 2 节“MemTable 与 Block Cache 命中统计”）。第一个参数是计划文件路径：

   ```bash
   ./topk-simulator/mvp/scripts/topk_bench.sh topk-simulator/mvp/run_plan_stats.env \
     --exp=S2-4s \
     --cases=M1,H1 \
     --commands=1000000 --warmup=100000 --universe=100000 --alpha=1.0 --item-len=13 \
     --workload=write-heavy --budget=65536 --k=100 --seed=42 \
     --cc-encoding=12b4 --cc-maxloop=0 \
     --instances=2000 --threads=8 --block-cache-mb=64 --write-buffer-mb=16 \
     --no-wal-archive --no-drop-caches --fresh --no-smoke -y
   ```

多并发下，M1的Compaction成本优于H1

**剪枝判据**：在生产预算（16–128 KiB）、读主导与多 Key Block Cache 压力场景下，`M1` 的 `MGetKeys`、`WriteBytes`、P50/P99 均稳定优于或持平 `H1`；在单 Key 实验（S2-1～S2-3）中，`M1` 的精度也优于或持平 `H1`。确认分水岭后，阶段 3 不再带 `H`。

---

### 阶段 3：单算法纵深（只测 M，不带 H）
（这一阶段需要画折线图）

**目标**：验证 CC 自身编码演进，以及贴近 Kvrocks 真实长 `item` 业务的 `Heap-Blob → Heap-Slot` 切换拐点。

1. **S3-1 CC 编码与踢出深度演进（固定 `M1`）**：
   ```bash
   for spec in a:8b b:16b c:16b-narrow; do
     IFS=: read -r sub enc <<< "${spec}"
     ./topk-simulator/mvp/scripts/topk_bench.sh \
       --exp="S3-1${sub}" \
       --cases=M1 \
       --commands=1000000 --warmup=100000 --universe=100000 --alpha=1.0 --item-len=13 \
       --workload=write-heavy --budget=65536 --k=100 --seed=42 \
       --cc-encoding="${enc}" --cc-maxloop=0 --instances=1 --threads=1 \
       --no-wal-archive --no-drop-caches --fresh --no-smoke -y
   done

   # maxloop=1 对照（12b4, maxloop=0 复用 S1-1）
   ./topk-simulator/mvp/scripts/topk_bench.sh \
     --exp=S3-1d \
     --cases=M1 \
     --commands=1000000 --warmup=100000 --universe=100000 --alpha=1.0 --item-len=13 \
     --workload=write-heavy --budget=65536 --k=100 --seed=42 \
     --cc-encoding=12b4 --cc-maxloop=1 --instances=1 --threads=1 \
     --no-wal-archive --no-drop-caches --fresh --no-smoke -y
   ```

maxloop为0时，三种方案按上面的顺序，ARE降低（8b切到16b时降低明显）
maxloop为0时，使用12b4编码，非常优秀的方案

2. **S3-2 Heap 布局切换拐点（`M1, M2, M3`，覆盖 `k` × `item_len`）**：拐点意味着布局切换——我们要同时提供两种策略来做这件事情。（这或许可以成为我们的小pr）
   - 短元素（`13 B`）扫 `k = 10 / 500 / 1000`（`k=100` 复用 `S1-1`）：
     ```bash
     for spec in a:10 b:500 c:1000; do
       IFS=: read -r sub k <<< "${spec}"
       ./topk-simulator/mvp/scripts/topk_bench.sh \
         --exp="S3-2${sub}" \
         --cases=M1,M2,M3 \
         --commands=1000000 --warmup=100000 --universe=100000 --alpha=1.0 --item-len=13 \
         --workload=write-heavy --budget=65536 --k="${k}" --seed=42 \
         --cc-encoding=12b4 --cc-maxloop=0 --instances=1 --threads=1 \
         --no-wal-archive --no-drop-caches --fresh --no-smoke -y
     done
     ```

 短元素。
 在k=500时，各方精度都有损失，同时M1的缺陷暴露：M1的逻辑写入字节很严重，写放大很明显（符合切换判断）
在k=1000时，M1同样拉胯

   - 长元素（`64 B` UUID / `128 B` URL）验证拐点提前（`k = 100 / 200`）：
     ```bash
     for spec in d:64:100 e:64:200 f:128:100 g:128:200; do
       IFS=: read -r sub len k <<< "${spec}"
       ./topk-simulator/mvp/scripts/topk_bench.sh \
         --exp="S3-2${sub}" \
         --cases=M1,M2,M3 \
         --commands=1000000 --warmup=100000 --universe=100000 --alpha=1.0 --item-len="${len}" \
         --workload=write-heavy --budget=65536 --k="${k}" --seed=42 \
         --cc-encoding=12b4 --cc-maxloop=0 --instances=1 --threads=1 \
         --no-wal-archive --no-drop-caches --fresh --no-smoke -y
     done
     ```


**产出**：确定最终推荐编码（`12b4, maxloop=0`）与 `Heap-Blob → Heap-Slot` 按总字节数 `k × (item_len + 12)` 触发切换的工程阈值。

在长元素（64）下：M1的写放大比较突出
在长元素（128）下：M1的写放大比较突出，精度倒是都差不多

总之在M2和M3里面选

---

### 阶段 4：压轴极限对照（S4-1，`M1 vs H1` 收尾）

**目标**：沿用 S2-4 的配置，只把命令数从 1M 提到 10M，在 Block Cache 压力下做最终对照。记录终端打印的 `Throughput (8 threads): ... ops/sec`。

说明：alpha 和线程数与 S2-4 保持一致，结果差异只来自命令数。每个 Key 约 5000 条命令（10,000,000 ÷ 2000），本组同样不报精度（CSV 的 `recall`、`precision`、`are` 输出 `NA`）。

```bash
./topk-simulator/mvp/scripts/topk_bench.sh topk-simulator/mvp/run_plan_stats.env \
  --exp=S4-1 \
  --cases=M1,H1 \
  --commands=10000000 --warmup=100000 --universe=100000 --alpha=1.0 --item-len=13 \
  --workload=write-heavy --budget=65536 --k=100 --seed=42 \
  --cc-encoding=12b4 --cc-maxloop=0 \
  --instances=2000 --threads=8 --block-cache-mb=64 --write-buffer-mb=16 \
  --no-wal-archive --no-drop-caches --fresh --no-smoke -y
```