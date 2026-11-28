# Page 利用率统计、页规格扩展与实验执行实施计划

日期：2026-11-27  
适用范围：`topk-simulator/mvp/`  
设计依据：[14-多目标实验设计与纸面定界操作手册.md](14-多目标实验设计与纸面定界操作手册.md)

---

## 1 任务目标与拆包总览

本计划供执行 agent 按阶段认领。目标分为两段：

1. **代码补齐（任务包 P1–P4）**：在 `topk-simulator/mvp/` 补齐 `--page-size` 页规格覆写、`--full-compact` 脚本透传与 4 项 Page 利用率指标（CSV 从 33 列扩展至 37 列），并通过双轨编译与校准验收。
2. **实验执行（任务包 E1–E3）**：依据 [14-多目标实验设计与纸面定界操作手册.md](14-多目标实验设计与纸面定界操作手册.md) 第 4 节与第 6.2 节，依次完成筛选、双子空间表征、约束选型与多种子确认。

| 任务包 | 依赖 | 涉及路径 | 产出 |
| --- | --- | --- | --- |
| **P1** | 无 | `topk-simulator/mvp/common/kv_adapter.h`、`topk-simulator/mvp/common/trace_runner.h` | 双轨后端 Page 利用率采集逻辑 |
| **P2** | P1 | `topk-simulator/mvp/bench_main.cc` | `--page-size` 参数覆写与 37 列 CSV 输出 |
| **P3** | P2 | `topk-simulator/mvp/scripts/ch/topk_bench.sh`、`topk-simulator/mvp/scripts/en/topk_bench_en.sh`、`topk-simulator/mvp/scripts/ch/plot_bench_csv.py`、`topk-simulator/mvp/scripts/en/plot_bench_csv_en.py` | 编排脚本参数透传与 37 列 CSV 绘图兼容 |
| **P4** | P1–P3 | `topk-simulator/mvp/tests/stage1_test.cc`（或独立用例）及双轨编译目标 | Page 利用率单测、双轨编译与校准通过 |


---

## 2 全局硬性约束

认领任意任务包的 agent 必须遵守以下全部规则：

1. **编译前必须先停下来询问项目负责人**。未获得明确批准时，不得执行 `cmake`、`make` 或 `ninja` 编译命令。
2. **获得编译批准后，必须使用 8–10 线程编译**（`-j8` 至 `-j10`）。如果当前已有正在运行的编译任务，必须等待该任务结束，不得并行启动第二个编译任务。
3. **不得修改单条命令热路径**。Page 利用率统计只能在压测结束后采集，不得在 `Get`、`MultiGet`、`Put`、`Delete`、`Write` 中增加额外逻辑。原因：保护 `p50_us`、`p99_us` 与 `KVStats` 口径不受污染。
4. **必须保持既有 33 列 CSV 列名、顺序与计算公式不变**。新增 4 列必须追加在 `notes` 列之后。
5. **不得关闭前置校准**。正式实验命令不得传入 `--calibrate=0`。
6. **任务包间必须按顺序验收**。上一任务包的验收项未全部通过前，不得进入下一任务包。

---

## 3 代码补齐任务包（P1–P4）

### 任务包 P1：双轨 Page 利用率采集

**目标文件**：
- `topk-simulator/mvp/common/kv_adapter.h`
- `topk-simulator/mvp/common/trace_runner.h`

**指标定义**：

| 字段名 | 类型 | 定义与边界条件 |
|---|---|---|
| `allocated_bucket_pages` | `uint64_t` | 压测结束时已落盘的 `'B'` 前缀记录条数（涵盖 `Bucket-Page` 与 `Bucket-Blob`；多实例时为全部实例总和） |
| `nonempty_buckets` | `uint64_t` | 上述 `'B'` 前缀记录中，按 `cell_bytes`（8 B 或 16 B）切片后包含至少 1 个非 0 字节的桶总数 |
| `bucket_page_util` | `double` | 页内桶利用率 = `nonempty_buckets × cell_bytes ÷ allocated_bucket_value_bytes`；分母为 0 时输出 `NA` |
| `bucket_payload_ratio` | `double` | 含 Key 开销的有效载荷占比 = `nonempty_buckets × cell_bytes ÷ allocated_bucket_kv_bytes`；分母为 0 时输出 `NA` |

说明：`allocated_bucket_value_bytes` 是所有 `'B'` 记录的 `value.size()` 之和；`allocated_bucket_kv_bytes` 是所有 `'B'` 记录的 `internal_key_bytes + value.size()` 之和。

**执行要求**：

1. 在 `topk-simulator/mvp/common/kv_adapter.h` 的 `SpaceMetricsSnapshot` 中新增字段：`has_bucket_util`（`bool`）、`allocated_bucket_pages`（`uint64_t`）、`nonempty_buckets`（`uint64_t`）、`allocated_bucket_value_bytes`（`uint64_t`）、`allocated_bucket_kv_bytes`（`uint64_t`）。
2. 在 `topk-simulator/mvp/common/kv_adapter.h` 提供公共辅助函数 `CountNonEmptyBuckets(std::string_view value, uint32_t cell_bytes)`。函数必须按 `cell_bytes` 步长遍历 `value`（仅处理完整桶 `value.size() / cell_bytes` 个，`cell_bytes == 0` 时返回 `0`），每遇到包含非 `0` 字节的切片计数加 `1`。
3. 修改 `IsolatedStorageSession::CollectSpaceMetrics(bool run_full_compact, uint32_t cell_bytes = 0)`（RocksDB 与非 RocksDB 两个分支签名必须保持一致）：
   - 在 RocksDB 分支遍历 `PrimarySubkey` 列族时，调用 `InternalKey(it->key(), storage_->IsSlotIdEncoded()).GetSubKey()` 取得 `subkey`。
   - 当 `cell_bytes > 0` 且 `!subkey.empty()` 且 `subkey[0] == 'B'` 时，累加 `allocated_bucket_pages += 1`、`allocated_bucket_value_bytes += it->value().size()`、`allocated_bucket_kv_bytes += it->key().size() + it->value().size()`、`nonempty_buckets += CountNonEmptyBuckets(it->value().ToStringView(), cell_bytes)`。
   - 迭代器状态正常且 `cell_bytes > 0` 时，置 `snap.has_bucket_util = true`。
4. 为内存桩版 `KvrocksKV` 新增只读统计方法 `AccumulateBucketUtil(uint32_t cell_bytes, SpaceMetricsSnapshot *out) const`：
   - 遍历 `store_`，当 `cell_bytes > 0` 且 `!subkey.empty()` 且 `subkey[0] == 'B'` 时，按 `kRocksDBInternalKeyFixedOverhead + ns_key_.size() + subkey.size()` 计算 `key_bytes`，累加与 RocksDB 分支同口径的 4 个字节/计数项，并置 `out->has_bucket_util = true`。
5. 在 `topk-simulator/mvp/common/trace_runner.h` 的 `StorageMetrics` 中新增字段：`has_bucket_util`（`bool`）、`allocated_bucket_pages`（`uint64_t`）、`nonempty_buckets`（`uint64_t`）、`bucket_page_util`（`double`）、`bucket_payload_ratio`（`double`）。
6. 在 `topk-simulator/mvp/common/trace_runner.h` 的 `RunStream` 中完成双轨采集：
   - RocksDB 模式（单线程与多线程路径）：调用 `session.CollectSpaceMetrics(opts.full_compact_for_space, geo.cell_bytes)`。
   - 内存桩模式单线程路径：遍历 `kvs`，调用 `kv->AccumulateBucketUtil(geo.cell_bytes, &space)`。
   - 内存桩模式多线程路径：在工作线程退出前遍历本线程 `local_kvs`，把 4 项计数存入 `WorkerOut`，主线程汇总写入 `space`。原因：内存桩多线程路径结束后 `local_kvs` 会随线程作用域销毁。
7. 在 `runner_detail::PopulatePhysicalMetrics` 中把 `space` 的页利用率字段换算写入 `StorageMetrics`。注意：`has_bucket_util` 独立于 `space.valid`，内存桩模式不产出 SST 字段，但必须正常产出 4 项页利用率字段。

**验收标准**：
- 双轨模式下 `KVBackend` concept 仍满足约束，无新增热路径开销。
- 内存桩模式单线程、内存桩模式多线程、RocksDB 模式单线程、RocksDB 模式多线程 4 条路径均可产出 4 项指标。

---

### 任务包 P2：`--page-size` 覆写与 37 列 CSV 输出

**目标文件**：
- `topk-simulator/mvp/bench_main.cc`

**执行要求**：

1. 在 `BenchConfig` 中新增 `uint32_t page_size_override = 0;`（默认 `0` 表示沿用各 case 默认页规格）。
2. 在 `ApplyKeyValue` 中支持 `page-size` 与 `PAGE_SIZE`：
   - 当值为 `0` 时保持默认。
   - 当值非 `0` 时，必须校验取值范围为 `[16, kRocksDBDefaultBlockSize]`（即 `16` 至 `16384`）且为 `16` 的倍数；非法值必须抛出 `std::invalid_argument`。
3. 在 `PrintUsage` 中补充 `--page-size=<bytes>` 说明，写明默认 `0`（不覆写）及合法范围。
4. 在 `run_cc` 与 `run_hk` 调度 `BucketPageLayout` 时，如果 `cfg.page_size_override > 0`，必须用 `cfg.page_size_override` 替换默认 `bl.page_size` 与 `geo.page_size`。
   - 对 `BucketBlobLayout`（`M7`–`M9`、`H7`–`H9`），`--page-size` 不生效。
   - `MaxSingleRecordBytes` 校验必须使用覆写后的 `bl` 与 `geo`。
5. 在 `WriteCsv` 中更新表头与行输出：
   - 原前 33 列（`case_id` 至 `notes`）必须保持名称、顺序与格式不变。
   - 在 `notes` 后追加 4 列：`allocated_bucket_pages,nonempty_buckets,bucket_page_util,bucket_payload_ratio`。
   - `row.invalid_1mib == true` 时，新增 4 列全部输出 `NA`。
   - `sm.has_bucket_util == true` 时，输出 `allocated_bucket_pages` 与 `nonempty_buckets`；分母大于 `0` 时以 `std::setprecision(6)` 输出 `bucket_page_util` 与 `bucket_payload_ratio`，否则输出 `NA`。
   - `sm.has_bucket_util == false` 时，4 列输出 `NA`。

**验收标准**：
- `--page-size=0`（或不传）时，所有 case 的行为与原逻辑一致。
- `--page-size=1024` 运行 `M1,M10,H1,H10` 时，单页大小生效为 `1024 B`，输出 CSV 为 37 列。

---

### 任务包 P3：编排脚本透传与离线绘图兼容

**目标文件**：
- `topk-simulator/mvp/scripts/ch/topk_bench.sh`
- `topk-simulator/mvp/scripts/en/topk_bench_en.sh`
- `topk-simulator/mvp/scripts/ch/plot_bench_csv.py`
- `topk-simulator/mvp/scripts/en/plot_bench_csv_en.py`

**执行要求**：

1. 在 `topk-simulator/mvp/scripts/ch/topk_bench.sh` 与 `topk-simulator/mvp/scripts/en/topk_bench_en.sh` 中新增 2 个命令行与环境变量透传参数：
   - `--page-size=<BYTES>` / `PAGE_SIZE`（默认 `0`），透传 `--page-size="${PAGE_SIZE}"` 给 `topk_sim_bench`。当 `PAGE_SIZE != 0` 时，在 `VARIANT_SUFFIX` 追加 `_p${PAGE_SIZE}`，防止不同页规格覆盖同名结果目录。
   - `--full-compact=<0|1>` / `FULL_COMPACT`（默认 `0`），透传 `--full-compact="${FULL_COMPACT}"` 给 `topk_sim_bench`。
2. 在两个脚本的 `usage` 与运行前参数摘要中打印 `PAGE_SIZE` 与 `FULL_COMPACT`。
3. 检查 `topk-simulator/mvp/scripts/ch/plot_bench_csv.py` 与 `topk-simulator/mvp/scripts/en/plot_bench_csv_en.py` 对 37 列 CSV 的兼容性：
   - 必须能正常解析 37 列 CSV 且不报错。
   - 在数据表列配置中追加 `allocated_bucket_pages`、`nonempty_buckets`、`bucket_page_util`、`bucket_payload_ratio` 4 列展示（旧版 19 列 / 33 列 CSV 缺列时回退为空或 `NA`）。

**验收标准**：
- `bash -n topk-simulator/mvp/scripts/ch/topk_bench.sh` 与 `bash -n topk-simulator/mvp/scripts/en/topk_bench_en.sh` 语法检查通过。
- `python3 -m py_compile topk-simulator/mvp/scripts/ch/plot_bench_csv.py topk-simulator/mvp/scripts/en/plot_bench_csv_en.py` 语法检查通过。

---

### 任务包 P4：单元测试与双轨编译验收

**前置门禁**：
- 在执行任何编译命令前，必须先停下来向项目负责人请示编译批准。

**执行要求**：

1. 在 `topk-simulator/mvp/tests/stage1_test.cc`（或 `stage4_heap_fixed_test.cc`）新增 1 组 Page 利用率单元测试，覆盖 3 种情况：
   - 空库：写 0 条 `'B'` 记录，`allocated_bucket_pages == 0`、`nonempty_buckets == 0`。
   - 稀疏页：写 1 页 `512 B`（`cell_bytes = 16`，共 32 桶），仅 2 桶非全 0，断言 `allocated_bucket_pages == 1`、`nonempty_buckets == 2`、`bucket_page_util == 32.0 / 512.0`（允许误差 `1e-9`）。
   - 满页：全部 32 桶非全 0，断言 `bucket_page_util == 1.0` 且 `bucket_payload_ratio` 等于 `512.0 / (512.0 + internal_key_len)`。
2. 获批编译后，先以 8–10 线程编译内存桩目标（`topk-simulator/mvp/build`），运行以下全部测试并记录通过结果：
   - `./topk-simulator/mvp/build/stage1_test`
   - `./topk-simulator/mvp/build/stage1_test_debug`
   - `./topk-simulator/mvp/build/stage2_cc_test`
   - `./topk-simulator/mvp/build/stage3_hk_test`
   - `./topk-simulator/mvp/build/stage4_heap_fixed_test`
   - `./topk-simulator/mvp/build/topk_sim_mvp`
3. 运行内存桩冒烟校验（37 列 CSV、稀疏与稠密对比、`--page-size=1024` 覆写），确认前 33 列与改动前回归基线一致。
4. 获批编译嵌入式 RocksDB 目标（`kvrocks-cuckoo-pr3567/build`，8–10 线程，等前一个编译完成后再执行）后，跑 1 组短命令 RocksDB 冒烟（如 `--cases=M1,M10 --page-size=1024 --commands=20000 --warmup=2000 --full-compact=1`），核对：
   - CA-1 与 CA-2 校准通过。
   - CSV 存在 37 列，新增 4 列均为有效数值（非 `NA`）。
   - `plot_bench_csv.py` 生成 HTML 报告无报错。

**验收标准**：
- 4 个阶段单元测试、双轨校准、37 列 CSV 与离线 HTML 绘图全部通过。

---

