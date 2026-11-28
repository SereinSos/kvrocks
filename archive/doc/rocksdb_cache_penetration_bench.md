# 单台 Kvrocks 打穿 RocksDB 缓存的 TopK 实测方法

日期：2026-11-23
适用范围：`topk-simulator/mvp`（嵌入式 `engine::Storage` 实测）
关联文件：`common/trace_runner.h`、`bench_main.cc`、`scripts/topk_bench.sh`

---

## 1 结论与目的

在单台 Kvrocks 实例上仅创建 1 个 64 KiByte 的 TopK key 时，全部数据常驻 64 MiB MemTable 与 4 GiB Block Cache，读请求几乎不穿透到 `.sst` 文件，无法暴露不同算法与存储布局在真实磁盘 I/O 下的延迟差距。

本测法在**单台 Kvrocks 实例（同一 `engine::Storage`）**上同时部署 `N` 个独立 TopK key（例如 `2,000` 个，总工作集 `128 MiByte`），并按比例缩小临时配置的 `rocksdb.block_cache_size`（`64 MiB`）与 `rocksdb.write_buffer_size`（`16 MiB`），以单机低成本稳定复现 **MemTable Flush → L0/L1 Compaction → Block Cache LRU 淘汰 → `.sst` 读穿透** 的线上穿盘工况。

---

## 2 原理：如何保证真正“打穿”RocksDB

### 2.1 RocksDB 读写路径与单 key 盲区

```text
写路径 (Put):
  WriteBatch ──> WAL ──> Active MemTable (write_buffer_size)
                            │ 写满冻结
                            ▼
                     Immutable MemTable ──(Flush)──> L0 .sst ──(4个触发)──> L1 .sst

读路径 (Get / MultiGet):
  [1] Active MemTable ──── 命中直接返回（不经过 Block Cache）
  [2] Immutable MemTable ─ 命中直接返回
  [3] L0..Ln .sst ──────── 查 Block Cache (block_cache_size)
                             ├── 命中：内存解压读
                             └── 未命中：穿透 OS Page Cache / 磁盘 .sst 读块并回填 LRU
```

- 在 `kvrocks.conf` 默认配置（`write_buffer_size = 64 MiB`、`block_cache_size = 4096 MiB`）下，1 个 64 KiByte 的 TopK key 体积不到 MemTable 的 `1/1000`，绝大部分热页在第 `[1]` 步即直接命中。
- 实测中 `M1`/`H1` 的 `block_cache_hit_ratio` 仅 `0.06–0.08`，并非缓存效率低，而是几乎没有读请求进入第 `[3]` 步。

### 2.2 缓存超配公式

要逼出真实的 `.sst` 读穿透，必须同时满足两个条件：

1. **写端快速落盘**：压小 `write_buffer_size`，使热更新在预热阶段即可写满 MemTable 并触发多次 Flush 与 Compaction，将大部分 key 的历史页推入 `.sst`。
2. **读端缓存超配**：让单台 Kvrocks 上的总有效工作集达到 Block Cache 容量的 **2 倍左右**：
   ```text
   总有效工作集 = NUM_INSTANCES × MEMORY_BUDGET
   目标比例     = 总有效工作集 / block_cache_size ≈ 2.0 ~ 2.5
   ```
   当 `NUM_INSTANCES = 2000`、`MEMORY_BUDGET = 65536 Byte`（64 KiByte）时，总工作集为 `128 MiByte`；将 `block_cache_size` 设为 `64 MiB`，Block Cache 最多只能装下约一半的 TopK 页，均匀随机访问必然持续触发 LRU 淘汰与 `.sst` 读穿透。

---

## 3 模拟器与脚本实现机制

1. **多 TopK key 共享单台 Storage**（`common/trace_runner.h` `RunStream`）：
   - `RunOptions::num_instances = N`（CLI 参数 `--instances=<N>`）时，在同一个 `IsolatedStorageSession`（单个 `engine::Storage` + 单个 `engine::Context`）上创建 `N` 个 `KvrocksKV` 实例，键名为 `topk_sim_key_0` .. `topk_sim_key_{N-1}`。
   - `RESERVE` 阶段为全部 `N` 个 key 向 `ColumnFamilyID::Metadata` 写入合法 `Metadata`，避免 `SubKeyFilter` 在 compaction 时误删 subkey。
   - 主命令流使用固定种子独立路由 RNG（`route_rng`）将每条命令均匀路由到 `0..N-1` 中的某一个 TopK key。
   - 预热期结束时重置全部 `N` 个实例的 `KVStats`、延迟数组与 `RocksDBStatsSnapshot` 基线；结束时聚合全部 `N` 个实例的 `KVStats`。
2. **无侵入临时配置覆盖**（`scripts/topk_bench.sh`）：
   - 不修改原 `kvrocks.conf`，运行时生成临时配置文件覆盖 4 项参数：
     - `rocksdb.wal_ttl_seconds 0`、`rocksdb.wal_size_limit_mb 0`（关闭主从历史 WAL 归档，防止磁盘膨胀）
     - `rocksdb.block_cache_size <BLOCK_CACHE_MB>`
     - `rocksdb.write_buffer_size <WRITE_BUFFER_MB>`
   - 每组开跑前执行 `sync && echo 3 | sudo tee /proc/sys/vm/drop_caches` 清理 OS Page Cache，消除前一组 SST 残留影响。
   - 单组运行结束自动删除临时 DB 目录，CSV 汇总与 HTML 报告按标签自动归档至 `current-data/run_staged_<RUN_TAG>/`（自动带 `_i<N>_bc<MB>M` 后缀）。

---

## 4 推荐参数档位与操作步骤

### 4.1 推荐参数档位

| 档位 | `instances` | 单实例预算 | 总工作集 | `block_cache_size` | `write_buffer_size` | `commands` / `warmup` | 适用场景 |
|---|---:|---:|---:|---:|---:|---:|---|
| **推荐档（轻量穿盘）** | `2000` | `64 KiByte` | `128 MiByte` | `64 MiB` | `16 MiB` | `2,000,000` / `400,000` | 单机快速验证穿盘下 CC vs HK 的读写放大与延迟差距 |
| **加压档（中量多租户）** | `4000` | `64 KiByte` | `256 MiByte` | `128 MiB` | `32 MiB` | `4,000,000` / `800,000` | 贴近多租户高密部署，观察 P99 尾延迟与后台 Compaction |

### 4.2 操作步骤

1. 确认嵌入式 RocksDB 版 `topk_sim_bench` 已包含 `--instances` 参数：
   ```bash
   ./kvrocks-cuckoo-pr3567/build/topk_sim_bench --help | grep instances
   ```
2. 执行推荐档穿盘对比（核心候选 `M1` vs `H1`，固定 `12b4` 编码、`k = 100`、`alpha = 1.0`）：
   ```bash
   ./topk-simulator/mvp/scripts/topk_bench.sh \
     --cases=M1,H1 --commands=2000000 --warmup=400000 --k=100 --alpha=1.0 \
     --cc-encoding=12b4 --cc-maxloop=0 \
     --instances=2000 --block-cache-mb=64 --write-buffer-mb=16 \
     --no-wal-archive --fresh --no-smoke -y
   ```
3. 如需补充低偏斜度鲁棒性穿盘对照，将 `--alpha=1.0` 改为 `--alpha=0.8` 重复执行（归档目录自动带 `_a0.8_i2000_bc64M` 后缀，不覆盖原结果）。
4. 实验结束后打开 `topk-simulator/mvp/current-data/run_staged_2M_100_12b4_i2000_bc64M/bench_report_2M_100_12b4_i2000_bc64M.html` 查看结果。

### 4.3 怎么判断“真的打穿了”

核对产出 CSV 中的 3 个信号：

- **`compaction_write_bytes` 显著放大**：说明 MemTable 已持续写满并触发多轮 Flush 与 L0/L1 Compaction，热数据已落入 `.sst`。
- **`block_cache_hit_ratio` 落入中低区间（不再接近 `1.0`，且缓存访问总量大幅上升）**：说明读请求已穿透 MemTable 进入 `.sst` 并在 Block Cache 发生持续 LRU 淘汰。
- **`P50 / P99` 绝对值较单实例热工况明显抬升，且 `H1` 与 `M1` 延迟倍数扩大**：证明每次 `ADD` 读 7 页（HK）与读 2 页（CC）的读放大差异已在穿盘工况下兑现为真实延迟差。

---

## 5 边界与已知局限（Proposal 披露口径）

1. **并发模型边界**：当前测法为**单线程均匀路由**到 `N` 个 TopK key，专注隔离测试“缓存容量穿透与读写放大”，未覆盖 Kvrocks 线上 `workers 8` 多线程并发下的 WAL Group Commit 队列与键级锁争抢。端到端多线程吞吐应在 PR 接入 Kvrocks Server 后实测。
2. **精度采样口径**：多实例模式下 `ExactTopKOracle` 仅跟踪 0 号样本实例；当 `2,000,000` 条命令均分到 `2,000` 个实例时，单个实例仅分摊约 `1,000` 条命令，因此该模式下的 `Recall`/`ARE` 仅作逻辑正确性核对，算法精度结论应以单实例 `1M` 实测为准。
3. **OS Page Cache 影响**：组间执行 `drop_caches` 可消除跨组残留，但单组运行期间 Linux 内核仍会利用空闲内存缓存刚读取过的 `.sst` 页。因此本测法反映的是“打穿 RocksDB Block Cache（含解压与系统调用开销）+ 部分穿透磁盘”的工况；若需测纯裸盘随机 I/O，需配合 `direct_io` 或 `cgroup` 限制进程内存上限。
4. **横向对比约束**：同一组对比的所有方案必须固定相同的 `instances`、`block_cache_size`、`write_buffer_size` 与 `alpha`，并在 Proposal 的实验环境表中明确列出。
