# TopK 存储布局模拟器 MVP（C++20）

本目录是面向 Apache Kvrocks 的 Top-K 存储布局模拟器，用于在**进程无状态 + RocksDB 全状态落盘**约束下，横向评测 **Cuckoo Counter（CC）** 与 **HeavyKeeper（HK）** 在不同计数层/存储层布局、编码变体与缓存工况下的逻辑 KV 成本、真实 RocksDB 性能与算法精度。

---

## 1 当前现状

- **核心底座完成**：已完成内存模拟与嵌入式真实 Kvrocks `engine::Storage` 双后端切换（`TOPK_SIM_USE_ROCKSDB`），包含命令级页缓存、原子 `WriteBatch` 提交、`RESERVE` 写入合法 `Metadata`（防止 RocksDB compaction 时 `SubKeyFilter` 误删 subkey）以及 `ExecuteTopK` 非 OK 状态强校验。
- **CC 编码旁支完成**：在论文 8 Byte 编码（`8b`）基础上，已扩展 3 个 16 Byte 旁支：`16b`（16 Bit 指纹 + `16/32/32 Bit` 计数）、`16b-narrow`（16 Bit 指纹 + `8/32/32 Bit` 计数）、`12b4`（12 Bit 指纹 × 4 槽 + `8/8/32/32 Bit` 计数），并支持 `--cc-maxloop=<N>`。
- **多实例穿盘工况完成**：支持在单台 Kvrocks Storage 上同时部署 `N` 个独立 TopK 实例（`--instances=<N>`），并可通过脚本临时覆盖 `rocksdb.block_cache_size` 与 `rocksdb.write_buffer_size` 复现 Block Cache LRU 淘汰与 SST 读穿透。
- **实测工具链收敛**：配型修改、分段实测、临时配置生成、产物归档（`current-data/run_staged_<RUN_TAG>/`）与离线交互式 HTML 可视化已统一收口至 `scripts/topk_bench.sh`。
- **阶段性实测结论（64 KiByte 预算、`1M` Zipf `alpha = 1.0`）**：
  - `Bucket-Blob`（`M7`–`M9`、`H7`–`H9`）单组写放大超 50 GiByte，已淘汰。
  - `Bucket-Page{512}` 在写放大与延迟上全面优于 `Bucket-Page{2048}`；`k = 100` 下 `Heap-Blob` 全面优于 `Heap-Slot + Scan / Index`；`k = 1000` 下 `Heap-Blob` 体积达 ~29 KiByte（超 16 KiByte `block_size`），触发显著写放大拐点。
  - CC 的 `12b4` 编码（`M1`）在 `k = 100` 下取得 `Recall = 1.0000`、`ARE = 0.0013`（`maxloop = 1` 时 `ARE = 0.0000`），而 `WriteBytes` 仅为 `H1` 的 `43.9%`、`Puts` 仅为 `26.7%`、`P50` 延迟减半。

---

## 2 目录结构

```text
topk-simulator/mvp/
├── CMakeLists.txt           # C++20 内存版与单测构建配置
├── bench_main.cc            # 实测主入口（支持内存版与嵌入式 RocksDB 版）
├── main.cc                  # 组合矩阵显式实例化骨架
├── run_plan_full.env        # 默认实测配型文件
├── common/                  # CC 与 HK 100% 复用底座
│   ├── rocksdb_stub.h       # 内存版 RocksDB Status/Slice/WriteBatchBase 占位
│   ├── kv_adapter.h         # KVBackend concept、KVStats（77 Byte 固定开销）、IsolatedStorageSession、KvrocksKV
│   ├── layouts.h            # Geometry、CellLayout/SlotLayout concepts、BucketPage/BucketBlob/HeapBlob/HeapSlot
│   ├── topk_store.h         # TopKStore<KV, BL, HL, UseIndex>（单命令页缓存、'I' 二级索引、FlushTo）
│   ├── execute_topk.h       # 7 条 TopK 命令统一执行模板 ExecuteTopK
│   └── trace_runner.h       # ZipfCommandStream、ExactTopKOracle、单/多实例驱动 RunStream
├── cc/                      # Cuckoo Counter 独有模块
│   ├── cc_metadata.h        # CCParams、CCMetadata、4 种 CCBucketEncoding 定义
│   ├── cuckoo_counter.h     # CuckooCounter<Store>（算法 1–4、8b/16b/16b-narrow/12b4 编解码）
│   └── cf_calibration.h     # 对齐 Kvrocks Cuckoo Filter 的校准入口
├── hk/                      # HeavyKeeper 独有模块
│   ├── hk_metadata.h        # HKParams 与 HKMetadata
│   ├── heavy_keeper.h       # HeavyKeeper<Store>（按行独立 hash、decay^count 衰减、k 槽最小堆）
│   ├── pr3242_layouts.h     # PR #3242 布局（仅校准用）
│   └── hk_calibration.h     # PR #3242 414 次 Get 校准入口
├── scripts/
│   ├── topk_bench.sh        # All-in-One 主脚本（配型 + 分段实测 + 归档 + 自动出图 + plot 子命令）
│   └── plot_bench_csv.py    # 内部离线 HTML/SVG 绘图模块（Python 3 标准库，零依赖）
├── tests/                   # 单元测试（stage1_test、stage2_cc_test、stage3_hk_test）
├── current-data/            # 有效实测归档目录（run_staged_<RUN_TAG>/，含 CSV 与 HTML 报告）
├── doc/                     # Segment Layout 文档与 HTML 报告
├── archive/                 # 历史实验数据、旧脚本与阶段文档归档
└── Draft.md                 # 演进过程记录与问答存档
```

---

## 3 实验矩阵与快速使用

### 3.1 布局编号（`M1`–`M6`、`H1`–`H6`）

| CC 编号 | HK 编号 | Bucket 计数层 | Heap 存储层 | 说明 |
|---|---|---|---|---|
| `M1` | `H1` | `Bucket-Page{512}` | `Heap-Blob` | 当前 `k <= 100` 主力候选 |
| `M2` | `H2` | `Bucket-Page{512}` | `Heap-Slot + Scan` | 逐槽线性扫描对照组 |
| `M3` | `H3` | `Bucket-Page{512}` | `Heap-Slot + Index` | `'I'` 前缀二级索引（大 `k` 候选） |
| `M4` | `H4` | `Bucket-Page{2048}` | `Heap-Blob` | 2048 Byte 大页对照组 |
| `M5` | `H5` | `Bucket-Page{2048}` | `Heap-Slot + Scan` | 2048 Byte 页 + 逐槽扫描 |
| `M6` | `H6` | `Bucket-Page{2048}` | `Heap-Slot + Index` | 2048 Byte 页 + 二级索引 |

说明：`M7`–`M9`、`H7`–`H9` 为 `Bucket-Blob` 组合，脚本默认跳过。

### 3.2 编译与单测

```bash
# 内存版与单元测试
cmake --build topk-simulator/mvp/build -j10
./topk-simulator/mvp/build/stage1_test
./topk-simulator/mvp/build/stage2_cc_test
./topk-simulator/mvp/build/stage3_hk_test

# 嵌入式 RocksDB 版（链接 kvrocks_objs）
cmake --build kvrocks-cuckoo-pr3567/build --target topk_sim_bench -j10
```

### 3.3 运行实测与绘图

```bash
# 交互模式（查看/修改配置、分段运行、自动归档并生成 HTML）
./topk-simulator/mvp/scripts/topk_bench.sh

# 非交互模式：单实例（1M, k=100, 12b4, alpha=1.0）
./topk-simulator/mvp/scripts/topk_bench.sh \
  --cases=M1,M2,M3,M4,H1,H2,H3,H4 --commands=1000000 --warmup=100000 --k=100 \
  --cc-encoding=12b4 --cc-maxloop=0 --no-wal-archive --fresh --no-smoke -y

# 非交互模式：多实例穿盘工况（2000 实例 = 128 MiByte 工作集 vs 64 MiB Block Cache）
./topk-simulator/mvp/scripts/topk_bench.sh \
  --cases=M1,H1 --commands=2000000 --warmup=400000 --k=100 --alpha=1.0 \
  --cc-encoding=12b4 --cc-maxloop=0 \
  --instances=2000 --block-cache-mb=64 --write-buffer-mb=16 \
  --no-wal-archive --fresh --no-smoke -y

# 单独为已有 CSV 补画 HTML 图
./topk-simulator/mvp/scripts/topk_bench.sh plot
```

---

## 4 需要重点审计与复核的部分（供第三方模型 / 审稿人细查）

以下 6 处直接决定 Proposal 数据的可信度与算法选型结论，建议外部模型按优先级逐项审查源码与实验口径：

### 4.1 CC `12b4` 编码与 `CuckooCounter` 踢出/过滤逻辑（最高优先级）

- **代码位置**：`cc/cc_metadata.h`、`cc/cuckoo_counter.h`（`CCFingerprint12`、`CCAltHash`、`EncodeBucket12b4` / `DecodeBucket12b4`、`InsertCounter`、`Kickout`、`KickOverflow`、`List`）。
- **重点核查项**：
  1. `EncodeBucket12b4` / `DecodeBucket12b4` 对 4 个 12 Bit 指纹（跨 byte 0..5 位打包）与 `8/8/32/32 Bit` 计数的编解码是否严格可逆、有无截断或掩码越界；当前 `tests/stage2_cc_test.cc` 仅覆盖了 `k8B_4Entries`，**尚未补充 `16b` / `16b-narrow` / `12b4` 的专项单元测试**。
  2. `CCAltHash(uint16_t fp, uint64_t h1)` 与 `CCAltBucketIndex` 在 12 Bit / 16 Bit 指纹与 `w = 2048`（2 的幂）下是否严格满足对合对称性 `alt(alt(b, fp), fp) == b`，以及 `fp == 0` 保留作空槽的边界在所有路径是否无遗漏。
  3. `InsertCounter` 第 3 步（满桶替换最低容量档位）在 `12b4`（两个 8 Bit 低档 `entry[0]`/`entry[1]`）与 `16b-narrow`（仅 1 个 8 Bit 低档）下是否合理，以及 `Kickout(maxloop = 0)` 截断 `min(cur.count, victim.count)` 是否引入系统性低估。
  4. `List()` 中的算法 4 过滤（`fp_counts[fp] > 1 && growth < delta`）在 12 Bit 指纹下是否可能误删真实热 key。

### 4.2 RocksDB `Metadata` 写入口径与 `SubKeyFilter` 兼容性

- **代码位置**：`common/kv_adapter.h`（`ReserveMetadata()`）、`common/execute_topk.h`（`CommandType::kReserve`）。
- **重点核查项**：
  1. `ReserveMetadata()` 目前仅向 `ColumnFamilyID::Metadata` 写入 25 Byte 的 Kvrocks 基类 `Metadata(kRedisCuckooFilter, false)`（`expire = 0, version = 1, size = 1`），未追加 `CCMetadata`（29 Byte）或 `HKMetadata`（24 Byte）尾部字段，以防止 `SubKeyFilter` 误删 subkey。
  2. 模拟器在 `ADD`/`QUERY`/`COUNT`/`LIST` 路径上**不读 Metadata CF**（真实 Kvrocks 每条命令会先读 1 次 Metadata CF）。需核查该省略对 CC vs HK 横向对比是否严格构成相同常数项，以及是否影响多实例穿盘工况下的延迟占比。

### 4.4 `TopKStore` 脏页写回、空记录删除与 HK 二级索引一致性

- **代码位置**：`common/topk_store.h`（`ReadPage`/`WriteCell`/`WriteSlot`/`ReadIndex`/`WriteIndex`/`DeleteIndex`/`FlushTo`）、`hk/heavy_keeper.h`（`SwapSlots`、`FindHeapSizeBinarySearch`）。
- **重点核查项**：
  1. `FlushTo` 对全 0 Bucket 页、空 Heap-Blob/Slot、已删除 Index 的 `exists` 判定逻辑：是否保证“新建全 0 不写、已有全 0 发 `Delete`”，避免产生无效 Tombstone 或漏删残留索引。
  2. HK 启用 `UseIndex == true`（`H3`/`H6`）时，`SiftUp`/`SiftDown` 每次交换父子槽是否无遗漏地同步更新 2 条 `'I'` 索引，以及堆满淘汰根槽时 `DeleteIndex(top.item)` 与 `WriteIndex(item, 0)` 的顺序在 `top.item == item` 等边界下是否安全。

### 4.5 成本模型统计口径与 RocksDB 指标采集

- **代码位置**：`common/kv_adapter.h`（`kRocksDBRecordFixedOverhead = 77`、`SnapshotRocksDBStats`）、`common/trace_runner.h`（`ExactTopKOracle::Evaluate`）。
- **重点核查项**：
  1. `write_bytes` 按 `internal_key.size() + value.size() + 77 Byte` 计算是否与 Kvrocks 实际写入放大（WAL + SST）保持单调一致。
  2. `ARE` 计算遍历上报榜单的全部 `predicted` 元素（含误报元素，分母为 `predicted.size()`，且当 `truth == 0` 时跳过累加）。需核查该口径是否与 HeavyKeeper / Cuckoo Counter 论文常用口径一致，以及是否需要在 Proposal 中补充中位相对误差。
  3. `compaction_write_bytes` 与 `block_cache_hit_ratio` 通过预热结束前后 `rocksdb::Statistics` 做差获得；需核查后台异步 compaction 在测试结束瞬间尚未完成时，是否会导致单次统计波动。

### 4.6 脚本临时配置与可复现性

- **代码位置**：`scripts/topk_bench.sh`、`scripts/plot_bench_csv.py`。
- **重点核查项**：
  1. 临时 `kvrocks.conf` 仅覆盖 `wal_ttl_seconds`、`wal_size_limit_mb`、`block_cache_size`、`write_buffer_size`；需核查原 `kvrocks.conf` 中是否存在其他影响基准公平性的默认值（例如 `rocksdb.rate_limiter_auto_tuned`、`max_background_jobs`、`compression`）。
  2. 断点续跑（`--resume`）与产物归档（`run_staged/` → `current-data/run_staged_<RUN_TAG>/`）在同标签重跑或中途中断后是否会造成 CSV 重复拼接或残留。
