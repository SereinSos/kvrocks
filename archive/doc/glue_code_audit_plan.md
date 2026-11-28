# `topk-simulator/mvp` Glue Code & 脚本无死角审阅方案

> **适用角色**：代码审核员（Auditor）  
> **审阅目标**：确认除 CC / HK 算法本体之外的**全部粘合代码、存储适配、压测框架、构建配置、脚本与测试**逻辑严谨、统计口径真实、无静默错误与无隐藏作弊。

---

## 0. 盘点边界：100% 覆盖与明确豁免

### 0.1 明确豁免（本轮不审）
- 算法核心实现（2 个文件，1,846 行）：
  - `topk-simulator/mvp/cc/cuckoo_counter.h`（1,170 行）
  - `topk-simulator/mvp/hk/heavy_keeper.h`（676 行）
- 非代码归档与产物目录：`build/`、`archive/`、`current-data/`、Markdown 笔记与已生成 HTML。

### 0.2 全量纳入审阅清单（21 个文件，约 6,480 行，无任何遗漏）

| 波次 | 优先级 | 主题 | 包含文件 | 代码行数 |
|---|---:|---|---|---:|
| **Wave 1** | P0 | 构建粘合与 RocksDB 双轨适配 | `kvrocks-cuckoo-pr3567/CMakeLists.txt` (L331–337), `CMakeLists.txt`, `common/rocksdb_stub.h`, `common/kv_adapter.h` | ~702 |
| **Wave 2** | P0 | 存储布局、缓冲层与元数据编码 | `common/layouts.h`, `common/topk_store.h`, `cc/cc_metadata.h`, `hk/hk_metadata.h`, `hk/pr3242_layouts.h` | ~1,203 |
| **Wave 3** | P0 | 命令执行与单/多线程压测引擎 | `common/execute_topk.h`, `common/trace_runner.h` | ~920 |
| **Wave 4** | P1 | CLI 入口、参数解析与配置模板 | `bench_main.cc`, `main.cc`, `run_plan_full.env` | ~569 |
| **Wave 5** | P1 | 自动化调度脚本与离线可视化 | `scripts/topk_bench.sh`, `scripts/plot_bench_csv.py` | ~1,221 |
| **Wave 6** | P2 | 校准模块与三阶段单元测试（反向验证） | `cc/cf_calibration.h`, `hk/hk_calibration.h`, `tests/stage1_test.cc`, `tests/stage2_cc_test.cc`, `tests/stage3_hk_test.cc` | ~1,866 |

> **审阅顺序原则**：先审**直接决定实验真伪的底层粘合（Wave 1–3）**，再审**参数传递与外围脚本（Wave 4–5）**，最后用**单测与校准代码（Wave 6）**核对测试覆盖是否真有约束力。

---

## Wave 1（P0）：构建粘合与 RocksDB 双轨适配

这一波决定“模拟器跑的到底是不是真实 Kvrocks RocksDB、有没有被 `SubKeyFilter` 静默吞数据、统计口径是否准确”。

- [ ] **Station 1.1：`kvrocks-cuckoo-pr3567/CMakeLists.txt`（L331–337） & `topk-simulator/mvp/CMakeLists.txt`（43 行）**
  - **职责**：控制内存版（`TOPK_SIM_USE_ROCKSDB` 未定义）与嵌入式 Kvrocks 版（`TOPK_SIM_USE_ROCKSDB=1`，链接 `kvrocks_objs`）的编译隔离。
  - **必查点**：
    1. `BEFORE PRIVATE "${TOPK_SIM_MVP_DIR}"` 是否会意外遮蔽 Kvrocks 同名头文件。
    2. `stage1_test` / `stage2_cc_test` / `stage3_hk_test` 是否覆盖了核心编译开关与告警（`-Wall -Wextra`）。

- [ ] **Station 1.2：`common/rocksdb_stub.h`（103 行）**
  - **职责**：内存版编译时替代 RocksDB 的 `Slice`、`Status`、`WriteBatchBase` 桩实现。
  - **必查点**：
    1. `Slice` 构造/比较/生命周期是否与真实 `rocksdb::Slice` 一致（防悬垂视图）。
    2. `Status::NotFound()` / `Corruption()` / `InvalidArgument()` / `ToString()` 在双轨下语义是否完全等价。

- [ ] **Station 1.3：`common/kv_adapter.h`（549 行）** —— **核心 P0 重点**
  - **锚点**：
    - `KVStats` / `RocksDBStatsSnapshot` / `KVBackend` concept（L35–105）
    - 嵌入式 RocksDB 分支：`IsolatedStorageSession`（L107–202）与 `KvrocksKV`（L203–369）
    - 内存桩分支：`IsolatedStorageSession`（L371–383）与 `KvrocksKV`（L384–549）
  - **必查点**：
    1. **`ReserveMetadata()`**：写入 `ColumnFamilyID::Metadata` 的 `Metadata(kRedisCuckooFilter, false)`（`expire=0, version=1, size=1`）是否与 Kvrocks `SubKeyFilter` 校验逻辑严格匹配；多线程每 Key 是否都正确调用。
    2. **多 Key 命名空间隔离**：`InternalKey(ns_key_, subkey, version_, is_slot_id_encoded)` 编码是否与真实 Kvrocks 一致，多实例 `key_id` 之间是否绝对无前缀碰撞。
    3. **多线程并发安全**：`KvrocksKV` 每次读写是否使用线程独享的 `engine::Context`（而非跨线程共享 `ctx`），`WriteBatch` 提交是否带锁/无竞态。
    4. **统计口径**：
       - `kRocksDBRecordFixedOverhead = 77` Byte 的逻辑写入字节计算方式。
       - `Get` / `MultiGet` / `Put` / `Delete` 计数是否与真实操作 1:1 对应。
       - `SnapshotRocksDBStats()` 采集的 `BLOCK_CACHE_HIT` / `BLOCK_CACHE_MISS` / `COMPACT_WRITE_BYTES` 是否准确反映增量（前后做差）。
    5. **资源清理**：`IsolatedStorageSession` 析构时是否先关闭 `Storage` 再按 `keep_db` 决定是否删除目录；`kvrocks.conf` 加载失败是否硬报错。

---

## Wave 2（P0）：存储布局、缓冲层与元数据编码

这一波决定“M1–M9 / H1–H9 的物理键值映射是否忠实于设计、是否存在漏写/误删/无效 Tombstone”。

- [ ] **Station 2.1：`common/layouts.h`（196 行）**
  - **锚点**：`Geometry`（L41）、`BucketPageLayout`（L76）、`BucketBlobLayout`（L141）、`HeapBlobLayout`（L162）、`HeapSlotLayout`（L175）。
  - **必查点**：
    1. 子键前缀 `'B'` / `'H'` / `'I'` 与大端序 `AppendBigEndian64` 编码是否无重叠、按字典序连续。
    2. `BucketPageLayout` 在 `page_size` 不能整除总字节数时，末页裁剪长度与跨页边界计算是否正确。
    3. `kRocksDBDefaultBlockSize = 16384` 校验是否拦截非法配置。

- [ ] **Station 2.2：`common/topk_store.h`（567 行）** —— **核心 P0 重点**
  - **锚点**：`MakeIndexSubKey`（L47）、`TopKStore` 类（L68–567：Bucket 读缓存、Heap 读缓存、Index 缓存、`FlushTo` 脏数据落盘）。
  - **必查点**：
    1. **单命令读写合并**：同一条 `ADD` 内多次访问同一 Bucket 页是否命中命令级页缓存（不重复发 `Get`/`MultiGet`）。
    2. **缺页全 0 语义**：`Get` 返回 `NotFound` 时是否按全 0 页处理，且标记 `existed = false`。
    3. **`FlushTo` 落盘与 Tombstone 逻辑**：
       - 全 0 新页是否跳过 `Put`（不写垃圾页）？
       - 原来存在但变为全 0 的页/槽是否发 `Delete`？
       - `Heap-Blob` 变长序列化格式（槽数 + 每槽长度 + 字段）编解码是否二进制安全、无越界？
       - `UseIndex = true` 时，索引新增/修改/删除的 `Put` 与 `Delete` 是否与 Heap 槽完全同步？
    4. **命令级缓存重置**：每条命令结束 `FlushTo` 后是否彻底清空脏页/缓存状态，避免跨命令“偷缓存”（尤其是多 Key 轮换时）。

- [ ] **Station 2.3：`cc/cc_metadata.h`（182 行）、`hk/hk_metadata.h`（141 行）、`hk/pr3242_layouts.h`（117 行）**
  - **职责**：CC / HK 参数结构校验、元数据编解码、以及 HK 历史 PR #3242 对照布局。
  - **必查点**：
    1. `CCParams::IsValid()`（`w` 为 2 的幂、`encoding` 枚举 `8b/16b/16b-narrow/12b4`、`page_size <= 16384`）与 `HKParams::IsValid()` 边界检查是否严密。
    2. `Encode` / `Decode` 字段顺序与字节数校验是否一致，异常输入是否返回 `Corruption`。
    3. `pr3242_layouts.h` 是否准确还原 PR #3242 每字段 1 条 subkey 的行为（用于校准测试 C0）。

---

## Wave 3（P0）：命令执行与单/多线程压测引擎

这一波决定“流量生成是否公平、预热是否隔离、Oracle 精度评测是否真实、多线程并发是否无竞态与无口径偏差”。

- [ ] **Station 3.1：`common/execute_topk.h`（157 行）**
  - **锚点**：`TopKCommand`（L37）、`CommandReply`（L46）、`TopKAlgorithm` concept（L57）、`ExecuteTopK`（L90）。
  - **必查点**：
    1. `kReserve` 分支是否一定先调用 `kv.ReserveMetadata()` 再执行算法 `Reserve`。
    2. 单条命令是否严格遵循“读 -> 内存算 -> `FlushTo(batch)` -> `kv.Write(batch)`”原子边界，中间出错是否不提交 `WriteBatch`。

- [ ] **Station 3.2：`common/trace_runner.h`（763 行）** —— **核心 P0 重点**
  - **锚点**：
    - `Rng` / `WorkloadConfig` / `ZipfCommandStream`（L40–204，含 `ForkForWorker`）
    - `ExactTopKOracle`（L214–278，`Recall` / `Precision` / `ARE` 定义）
    - `PercentileUs`（L314–340）
    - `RunCase` 单线程路径与多线程旁路（L341–735）
    - 便捷包装（L736–763）
  - **必查点**：
    1. **流量公平性**：同一实验下 CC 与 HK 是否使用完全相同的 `seed`、`alpha`、`universe` 与 Zipf 命令序列；多线程 `ForkForWorker` 时每个线程分到的 key 集合（`key_id % num_threads`）是否互不重叠、无锁冲突且覆盖全部 `num_instances`。
    2. **预热与统计隔离**：
       - 单线程与多线程下，是否都在 `warmup` 全部结束后才重置 `KVStats`、采集 `RocksDBStatsSnapshot` 基线、并开始记录延迟样本？
       - 多线程屏障（barrier）是否正确同步所有工作线程，避免某线程提前结束或滞后导致吞吐墙钟时间失真？
    3. **精度评测（Oracle）**：
       - 多 Key 场景下 Oracle 跟踪的是哪个 Key（`inst 0`），`LIST` 结果与 Oracle 真值的 `Recall` / `Precision` / `ARE` 计算公式是否正确（特别是同频次平局、未满 k 时的除零防护）。
    4. **错误处理**：所有 `ExecuteTopK` 返回非 `OK` 时是否立即抛 `std::runtime_error`（无静默吞错）。
    5. **RocksDB 指标汇总**：`block_cache_hit_ratio` 分母为 0 时是否安全处理；`compaction_write_bytes` 是否在测量窗口结束后做差。

---

## Wave 4（P1）：CLI 入口、参数解析与配置模板

这一波决定“命令行/env 文件里的参数有没有传错、漏传或被静默覆盖”。

- [ ] **Station 4.1：`bench_main.cc`（426 行）**
  - **锚点**：`BenchConfig`（L36）、`ApplyKeyValue`（L66）、`LoadPlanFile`（L120）、`PrintTable`（L220）、`WriteCsv`（L254）、`main`（L279）。
  - **必查点**：
    1. 参数优先级：`run_plan_full.env` 与命令行 `--flag=val` 谁覆盖谁，是否符合预期。
    2. **64 KiByte 等预算换算**：CC 不同编码（`8b` 每桶 8 Byte vs `12b4`/`16b` 每桶 16 Byte）下 `w` 的推导是否严格保持相同计数字节预算；HK 的 `width × depth × 8 Byte` 是否对齐同一预算。
    3. `M1`–`M9`、`H1`–`H9` 的 case 映射表与 `WriteCsv` 的 19 列输出顺序是否一一对应、无错位。
    4. `num_threads > 1` 时 `Throughput (<N> threads)` 的打印逻辑与单线程分支兼容性。

- [ ] **Station 4.2：`main.cc`（121 行） & `run_plan_full.env`（22 行）**
  - **职责**：轻量 `topk_sim_mvp` 演示入口与默认压测参数模板。
  - **必查点**：默认参数（`CC_ENCODING`、`CC_MAXLOOP`、`ZIPF_ALPHA`、`NUM_INSTANCES`、`NUM_THREADS`、`BLOCK_CACHE_MB`、`WRITE_BUFFER_MB`）是否与脚本默认值一致。

---

## Wave 5（P1）：自动化调度脚本与离线可视化

这一波决定“压测执行环境是否干净隔离、RocksDB 临时配置是否按预期生效、图表有没有画错数字或单位”。

- [ ] **Station 5.1：`scripts/topk_bench.sh`（746 行）** —— **脚本核心重点**
  - **锚点**：
    - `cleanup` trap（L20）、`usage`（L30）、`run_plot_subcommand`（L76）
    - 交互问答与校验（L207–308）、`compute_case_lists`（L309）、`save_plan_file`（L355）
    - `drop_os_caches_and_confirm`（L560）与主执行循环（L590–746）
  - **必查点**：
    1. **临时 `kvrocks.conf` 生成**：`rocksdb.block_cache_size`、`rocksdb.write_buffer_size`、`wal_ttl_seconds=0`、`wal_size_limit_mb=0` 是否确实写入了临时 conf 并传给 `topk_sim_bench`（且原始 `kvrocks.conf` 未被修改）。
    2. **每组 DB 隔离与清理**：每跑 1 个 case 是否使用独立 `/tmp/topk_sim_db_*` 目录、`--keep-db=0`、且 `EXIT/INT/TERM` 时 `cleanup` 能清理干净不留垃圾。
    3. **CSV 合并与落盘**：单组 CSV 拼接到总 CSV 时是否正确去重表头；是否只在显式 `--fresh` 时清空旧分段结果；归档/输出路径命名（`_i<N>_t<N>_bc<N>M`）是否无覆盖风险。
    4. **Shell 安全**：`set -euo pipefail`、变量双引号、外部命令失败时的退出码传播。

- [ ] **Station 5.2：`scripts/plot_bench_csv.py`（475 行）**
  - **锚点**：`load_rows`（L42）、HTML/SVG 图表渲染逻辑、`main`（L448）。
  - **必查点**：
    1. CSV 19 列字段名读取是否与 `bench_main.cc` 的 `WriteCsv` 完全一致（防列名变更静默读成 0）。
    2. 单位换算：Byte → GiByte（除以 `1024**3` 还是 `1000**3`）、百分比格式化、坐标轴刻度最大值（防数据为 0 时除零）。
    3. 离线独立 HTML：是否真正零外链 CDN、SVG 坐标有无截断或文字重叠。

---

## Wave 6（P2）：校准模块与三阶段单元测试（反向验证）

审完主链路后，最后审测试代码本身——确认测试没有“放水”或自欺欺人。

- [ ] **Station 6.1：`cc/cf_calibration.h`（51 行） & `hk/hk_calibration.h`（395 行）**
  - **必查点**：校准用例 C0（`actual_gets=414`）与 CF 对齐检查的期望值推导是否严格，有无硬编码凑数。

- [ ] **Station 6.2：`tests/stage1_test.cc`（302 行）、`tests/stage2_cc_test.cc`（676 行）、`tests/stage3_hk_test.cc`（442 行）**
  - **必查点**：
    1. `stage1_test`：是否真正测到了 `HeapBlob` / `HeapSlot` / `HeapIndex` 的边界条件（空榜、满榜、覆盖、删除 Tombstone）。
    2. `stage2_cc_test` & `stage3_hk_test`：9 组布局（M1–M9 / H1–H9）是否断言了**精度逐项完全一致**（证明存储布局切换绝对不影响算法语义）。
    3. **当前测试盲区识别**：单测目前只跑内存版且偏单线程；审阅时可顺手记录是否需要补一条“多线程 `ForkForWorker` 分片不重叠 + 多实例 `ReserveMetadata` 冒烟单测”。

---

## 推荐审阅节奏（高效分 3 次完成）

1. **第 1 次（最关键，约 40–60 分钟）**：完成 **Wave 1 + Wave 2**（`kv_adapter.h` → `layouts.h` → `topk_store.h` → `metadata`），重点确认 RocksDB 落盘、统计口径和 `FlushTo` 零漏洞。
2. **第 2 次（约 40 分钟）**：完成 **Wave 3 + Wave 4**（`execute_topk.h` → `trace_runner.h` → `bench_main.cc`），重点确认 Zipf 流量公平性、预热隔离、Oracle 精度和多线程旁路无竞态。
3. **第 3 次（约 30 分钟）**：完成 **Wave 5 + Wave 6**（`topk_bench.sh` → `plot_bench_csv.py` → 校准与单测），重点确认临时 conf、清理机制、绘图换算和测试覆盖强度。
