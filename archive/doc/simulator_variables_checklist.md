# TopK 模拟器变量核对清单

本文档按当前代码（`topk-simulator/mvp/`）核对全部实验变量、固定项、公式推导和 CLI 参数映射，供手动全量重跑与后续合并实验单使用。

---

## 1. 默认固定项（全量重跑锁定）

以下参数在各组实验中保持一致，避免跨组口径漂移：

| 项目 | 固定值 / 参数 | 代码出处 | 说明 |
|---|---|---|---|
| 存储模式 | `--rocksdb` | `scripts/topk_bench.sh:53` | 使用嵌入式 Kvrocks RocksDB（`kvrocks-cuckoo-pr3567/build/topk_sim_bench`） |
| 随机种子 | `--seed=42` | `bench_main.cc:43` | 固定命令流与随机决策，保证可复现 |
| 元素长度 | `13 Byte`（不可配） | `common/trace_runner.h:68` | `WorkloadConfig::item_len` 写死为 13 Byte |
| WAL 归档 | `--no-wal-archive` | `scripts/topk_bench.sh:56` | 生成临时 conf 关闭历史 WAL 归档 |
| 目录清理 | `--fresh --no-smoke -y` | `scripts/topk_bench.sh:60-64` | 每组独立临时 DB 目录，跑完自动删除 |
| CC 固定超参 | `epsilon = 0.01`, `delta = 10` | `bench_main.cc:161-162` | 代码写死，不随预算变化 |
| HK 固定超参 | `depth = 7`, `decay = 0.9` | `bench_main.cc:180-183` | 代码写死，不随预算变化 |

---

## 2. 数据集与命令流变量

| 变量 | CLI 参数 | 环境变量 | 默认值 | 常用取值 / 说明 |
|---|---|---|---|---|
| 命令规模 | `--commands=<N>` | `TOTAL_COMMANDS` | `1000000` | 不含首条 `RESERVE` 与末条 `LIST`；常用 `200000`、`1000000`、`10000000` |
| 预热命令数 | `--warmup=<N>` | `WARMUP_COMMANDS` | `100000` | 预热后重置 KV 统计、延迟和 RocksDB 基线 |
| Zipf 偏斜度 | `--alpha=<D>` | `ZIPF_ALPHA` | `1.0` | `0.0` 近似均匀，常用 `0.8`、`1.0`、`1.2` |
| 元素唯一数 | `--universe=<N>` | `UNIVERSE_SIZE` | `100000` | 热度排名范围 `1..universe` |
| 读写比例 | `--workload=<MODE>` | `WORKLOAD` | `write-heavy` | `write-heavy`（ADD 90% / QUERY 5% / COUNT 4% / LIST 1%）或 `read-heavy`（10% / 40% / 40% / 10%） |
| 单实例内存预算 | `--budget=<BYTES>` | `MEMORY_BUDGET` | `65536` | 按公式决定 CC 的 `w` 与 HK 的 `width`，见下表 |
| 榜单长度 | `--k=<N>` | `TOPK_K` | `100` | 常用 `10`、`100`、`500`、`1000` |

注意：`--workload=read-heavy` 时 `ADD` 只占 10%。如果预热固定为 `100000`，预热期有效 `ADD` 仅约 10,000 次，可根据需要将该场景预热调整为 `200000`。

### 2.1 单实例预算推导公式（`bench_main.cc:151-186`）

- **CC**：`w = bit_floor(budget / (2 * cell_bytes))`，向下取 2 的幂；`8b` 时 `cell_bytes = 8`，`16b` / `16b-narrow` / `12b4` 时 `cell_bytes = 16`。
- **HK**：`width = max(1, budget / (depth * 8))`，其中 `depth = 7`，每个 cell 占 8 Byte。

常见预算档位换算结果：

| `--budget`（Byte） | CC `8b`（`w` / 实际字节） | CC `16b` / `12b4`（`w` / 实际字节） | HK `depth=7`（`width` / 实际字节） |
|---:|---|---|---|
| `448` | `16` / 256 B | `8` / 256 B | `8` / 448 B |
| `512` | `32` / 512 B | `16` / 512 B | `9` / 504 B |
| `16384`（16 KiB） | `1024` / 16,384 B | `512` / 16,384 B | `292` / 16,352 B |
| `65536`（64 KiB） | `4096` / 65,536 B | `2048` / 65,536 B | `1170` / 65,520 B |
| `131072`（128 KiB） | `8192` / 131,072 B | `4096` / 131,072 B | `2340` / 131,040 B |

---

## 3. 单机存储与负载变量

模拟器仅测单机，不涉及多机部署。单机存储压力由以下参数控制：

| 变量 | CLI 参数 | 环境变量 | 默认值 | 说明 |
|---|---|---|---|---|
| 单机 TopK Key 数量 | `--instances=<N>` | `NUM_INSTANCES` | `1` | `1` 为单实例；多 Key 穿盘压测常用 `2000` |
| RocksDB Block Cache | `--block-cache-mb=<MB>` | `BLOCK_CACHE_MB` | 留空（4096 MiB） | 覆盖 `rocksdb.block_cache_size`；多 Key 穿盘常用 `64` |
| RocksDB Write Buffer | `--write-buffer-mb=<MB>` | `WRITE_BUFFER_MB` | 留空（64 MiB） | 覆盖 `rocksdb.write_buffer_size`；多 Key 穿盘常用 `16` |
| OS Page Cache 清理 | `--drop-caches` / `--no-drop-caches` | 无 | 关闭 | 每组开跑前清理系统页缓存（需 `sudo`） |

---

## 4. 并发度变量

并发线程数通过 `--threads=<N>`（`NUM_THREADS`，默认 `1`）指定。

| 组合 | 参数示例 | 当前支持情况 | 说明 |
|---|---|---|---|
| 1 并发打单实例 | `--instances=1 --threads=1` | 支持 | 走单线程主路径 |
| 1 并发打多实例 | `--instances=2000 --threads=1` | 支持 | 单线程随机路由到多个 TopK Key |
| 多并发打多实例 | `--instances=2000 --threads=8` | 支持 | 按 Key 分片并发访问同一 `engine::Storage`，需 `instances >= threads` |
| 多并发打单实例 | `--instances=1 --threads=8` | **不支持** | `common/trace_runner.h:365` 截断为 `min(threads, instances) = 1`，不会产生单 Key 并发争用 |

---

## 5. 模拟器算法与物理布局变量

### 5.1 CC 桶编码精度（`--cc-encoding` / `CC_ENCODING`）

代码（`bench_main.cc:95-108`）共实现 4 种编码，没有独立的 `12`（CLI 中的 `12b` 是 `12b4` 的别名）：

| `--cc-encoding` | 桶大小 | 槽数 | fp 位宽 | 各槽 count 位宽 | 说明 |
|---|---:|---:|---:|---|---|
| `8b` | 8 Byte | 4 | 8 bit | 4 / 4 / 8 / 16 bit | 论文原始压缩编码 |
| `16b` | 16 Byte | 3 | 16 bit | 16 / 32 / 32 bit | 方案 B（3 槽宽计数） |
| `16b-narrow` | 16 Byte | 3 | 16 bit | 8 / 32 / 32 bit | 3 槽窄首槽计数 |
| `12b4` | 16 Byte | 4 | 12 bit | 8 / 8 / 32 / 32 bit | 当前主力编码（4 槽兼顾防冲突与大计数） |

### 5.2 CC 踢出循环上限（`--cc-maxloop` / `CC_MAXLOOP`）

- 默认值：`0`（满桶时不循环踢出，直接原地衰减或替换）。
- 对照值：`1`（允许最多 1 次布谷鸟踢出）。

### 5.3 算法 × 物理布局方案（`--cases` / `ALL_CASES`）

共 18 组（`bench_main.cc:398-418`），`M1–M9` 为 Cuckoo Counter，`H1–H9` 为 HeavyKeeper：

| Bucket 布局 | Heap-Blob | Heap-Slot | Heap-Slot + 二级索引 |
|---|---|---|---|
| `BucketPageLayout`（512 B/页） | `M1` / `H1` | `M2` / `H2` | `M3` / `H3` |
| `BucketPageLayout`（2048 B/页） | `M4` / `H4` | `M5` / `H5` | `M6` / `H6` |
| `BucketBlobLayout`（整块 Blob） | `M7` / `H7` | `M8` / `H8` | `M9` / `H9` |

---

## 6. 手动重跑通用命令模板

在仓库根目录 `/home/kurisu/kvrocks-dev` 下执行。`topk_bench.sh` 默认输出到 `topk-simulator/mvp/run_staged/`，每跑完一组用 `mv` 移至 `topk-simulator/mvp/current-data/<实验标签>/` 防止覆盖。

### 单实例单线程模板

```bash
./topk-simulator/mvp/scripts/topk_bench.sh \
  --cases=M1,M2,M3,H1,H2,H3 \
  --commands=1000000 --warmup=100000 --universe=100000 --alpha=1.0 \
  --workload=write-heavy --budget=65536 --k=100 --seed=42 \
  --cc-encoding=12b4 --cc-maxloop=0 \
  --instances=1 --threads=1 \
  --no-wal-archive --fresh --no-smoke -y \
  && mv topk-simulator/mvp/run_staged topk-simulator/mvp/current-data/<标签名>
```

### 多实例多线程穿盘模板

```bash
./topk-simulator/mvp/scripts/topk_bench.sh \
  --cases=M1,H1 \
  --commands=1000000 --warmup=100000 --universe=100000 --alpha=1.0 \
  --workload=write-heavy --budget=65536 --k=100 --seed=42 \
  --cc-encoding=12b4 --cc-maxloop=0 \
  --instances=2000 --threads=8 --block-cache-mb=64 --write-buffer-mb=16 \
  --no-wal-archive --fresh --no-smoke -y \
  && mv topk-simulator/mvp/run_staged topk-simulator/mvp/current-data/<标签名>
```
