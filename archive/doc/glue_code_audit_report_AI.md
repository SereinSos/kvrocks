# `topk-simulator/mvp` 粘合代码审阅报告（第 1 轮）

> **标注：AI 审阅**。本报告由 AI 按 `doc/glue_code_audit_plan.md` 完成，结论需人工复核。
> **审阅对象**：工作区当前版本（含未提交改动：`bench_main.cc`、`cc/cc_metadata.h`、`common/trace_runner.h`、`run_plan_full.env` 等）。
> **审阅方式**：静态阅读源码，并对照 `kvrocks-cuckoo-pr3567/src` 与 `kvrocks-topk-pr3242/src` 的实现。本轮没有编译，也没有运行测试或压测。仅对 bash `EXIT` trap 在 `SIGINT` / `SIGTERM` 下的行为做了 1 次独立验证。

---

## 1 结论

主链路的存储语义基本可信：Metadata 预写、InternalKey 编码、`FlushTo` 的 Put / Delete 规则、预热隔离与 CC / HK 同流公平性，均与方案要求一致（见第 4 节）。

以下 3 类问题会影响结论的可信度，宜在下一轮压测前处理：

1. **校准没有约束力**：CF 校准是空实现，bench 把“未比对”当成“跳过”，不报错；C0 校准按公式自己发 414 次 Get，必然通过，不经过 H1–H9 使用的 `TopKStore` 路径。
2. **`write_bytes` 口径存疑**：77 Byte 来自 jihuayu 估算表的“实际页大小 − 页负载”，可能已含 InternalKey；代码又加了一遍 key 长度。内存版与 RocksDB 版每条记录相差 24 Byte。
3. **脚本与 CLI 有静默行为**：默认模式会删除同标签的历史结果目录；运行标签不区分内存版与 RocksDB 版；CLI 拼错的参数被静默忽略；线程数被静默截断。

问题共分 3 级：P0 为 1 项，P1 为 14 项，P2 为 12 项。另有 4 项需要作者确认的事实，见第 3 节。

---

## 2 问题清单

### 2.1 P0：直接影响结论能否采信

#### P0-1 CF 校准是空实现，bench 静默放行

- **位置**：`cc/cf_calibration.h:43–51`；`bench_main.cc:318–327`。
- **现象**：`RunCuckooFilterCalibration` 只返回空报告（`commands_checked = 0`）。`bench_main.cc` 只在 `commands_checked > 0` 时检查结果和打印信息，所以 CF 校准既不失败，也不提示“未执行”。
- **影响**：`cf_calibration.h` 的文件注释写明“校准未通过前，不得采信 CC 正式实验矩阵（M1–M9）的结果”。当前 M1–M9 的全部结果都没有满足这个前提。另外，RocksDB 模式完全跳过校准（`bench_main.cc:337`），`run_plan_full.env` 也设置了 `RUN_CALIBRATION=0`。
- **改法**：
  1. `commands_checked == 0` 时输出 `[CALIBRATION SKIPPED] CF: not implemented`，并在 CSV 或 stdout 中标记“CC 未校准”。
  2. 补齐 CF 对照实现之前，报告和 Draft 中引用 M1–M9 结果时注明“未经 CF 校准”。

### 2.2 P1：影响统计口径、可复现性或可能丢数据

#### P1-1 C0 校准按公式自证，必然通过

- **位置**：`hk/hk_calibration.h` 中的 `Pr3242CalibrationStore::LoadAll`、`RunPr3242Calibration`。
- **现象**：`LoadAll` 按 `1 + 2 × width × depth + 3 × k + 1` 的循环逐条发 Get，HeavyKeeper 的读写全部落在内存数组上。所以 `actual_gets == 414` 由循环次数决定，与算法访问模式、`TopKStore`、`BucketPageLayout` 和 `KvrocksKV` 编码都无关。
- **影响**：C0 能证明“PR #3242 全量读公式 = 414”，但不能证明 H1–H9 的计数管线与真实系统一致。方案 Station 6.1 要求检查“有无硬编码凑数”，这一项不符合。
- **改法**：二选一，或两者都做。
  1. 在 kvrocks 工程内运行 PR #3242 的 `TopK::Add`，用计数包装的 `engine::Storage` 统计实际 Get 次数，再与模拟器比对。
  2. 至少给 H1–H9 补一个“手算期望”的小用例：例如 `width=8, depth=7, page=512`，单条 ADD 应发出的 Get / MultiGet 次数由人工推导后写死断言。

#### P1-2 `write_bytes` 可能重复计算 key 长度，且双轨不一致

- **位置**：`common/kv_adapter.h:35`、`305`、`318`、`500`、`507`；`common/trace_runner.h` 构造 `KvrocksKV` 的各处。
- **现象**：
  - jihuayu 在 PR #3481 的估算表（issuecomment-4395729667）中给出“1 KB 页实际大小 1101 B”。1101 − 1024 = 77，即 77 Byte 是“实际记录大小 − 页负载”。代码注释也写的是“InternalKey + 元信息差值”。按这个定义，77 Byte 已经包含 InternalKey。
  - RocksDB 版按 `internal_key.size() + value + 77` 计算。`internal_key` 含 1 + 11（`__namespace`）+ 4 + key 长度 + 8 + subkey。key 为 `topk_sim_key` 时，比内存版多 24 Byte。
  - 内存版按 `ns_key_.size() + subkey + value + 77` 计算。调用方传入的是裸 key 名，不是 `ComposeNamespaceKey` 的结果，与构造函数注释不符。
  - 多 Key 时，key 名长度随编号位数变化（`topk_sim_key_7` 与 `topk_sim_key_1999`），`write_bytes` 也随之变化。
- **影响**：绝对值偏大。每条记录多算的固定字节会放大“记录数多”的布局（Heap-Slot、Index）的写成本，可能影响布局排序。内存版和 RocksDB 版的 `write_bytes` 不能直接比较。
- **改法**：先确认 77 Byte 的定义（见第 3 节 Q1）。
  - 如果 77 已含 InternalKey：两种后端都改为 `value.size() + 77`（Delete 记 77）。
  - 如果 77 不含 InternalKey：内存版改用与 RocksDB 版相同的编码长度，并改正注释。

#### P1-3 多线程屏障在异常路径上会死锁

- **位置**：`common/trace_runner.h:417–426`、`527–534`。
- **现象**：某线程在预热中抛异常时，`catch` 把 `bar_arrived` 直接设为 `num_threads`。之后到达屏障的线程再执行 `bar_arrived += 1`，计数变为 `num_threads + 1`。等待条件是 `bar_arrived == num_threads`，永远不成立，这些线程会一直阻塞，`join` 无法返回。
- **影响**：错误不会报出，进程挂住。
- **改法**：等待条件和判断都改用 `>=`；或增加一个 `aborted` 标志，等待条件写成 `bar_arrived >= num_threads || aborted`。

#### P1-4 线程数被静默截断，且改变了负载

- **位置**：`common/trace_runner.h:366–368`、`451`；`bench_main.cc` 打印 `Throughput (<N> threads)` 处；`scripts/topk_bench.sh` 的 `_t<N>` 标签。
- **现象**：实际线程数为 `min(threads, instances)`。`--threads=8 --instances=1` 实际只有 1 个线程，但仍进入多线程分支。这个分支用 `ForkForWorker` 和新种子生成命令流，与单线程分支的命令序列不同，且不追加末尾 LIST。stdout 和运行标签仍显示 8 线程。
- **影响**：标为 `t8` 的结果实际是 1 线程，负载也不同，容易被误读为并发结果。
- **改法**：`threads > instances` 时报错退出，或打印警告并把实际线程数写入 CSV 和标签。

#### P1-5 末尾 LIST 的统计和错误处理与注释不符

- **位置**：`common/trace_runner.h:678–689`（单线程）、`519–524`（多线程）、`705–720`。
- **现象**：
  - 单线程多 Key 时，注释写“不计入压测延迟与 KVStats”，但这次 LIST 在汇总 KVStats 和采集 `stats_end` 之前执行，所以会被计入。Heap-Slot 布局下 1 次 LIST 约有 `(1 + ε) × k` 次 Get。
  - 单线程分支 `List` 失败时静默沿用上一次 LIST 的结果。多线程分支用 `(void)` 忽略返回值，失败时榜单为空，Recall 会静默变成 0。
- **影响**：数值偏差较小，但违反“无静默吞错”的要求。
- **改法**：把这次 LIST 移到 KVStats 汇总和 `stats_end` 采集之后；`List` 返回非 OK 时抛 `std::runtime_error`。

#### P1-6 单线程路径没有吞吐量

- **位置**：`common/trace_runner.h` 单线程分支（`throughput_ops_sec` 只在 `581` 行的多线程分支赋值）。
- **影响**：`threads=1` 时吞吐恒为 0，无法与多线程结果对比。吞吐量也没有写入 CSV（见 P1-10）。
- **改法**：单线程分支在预热结束时记录起始时间，循环结束后计算吞吐。

#### P1-7 脚本默认模式会删除同标签的全部历史结果

- **位置**：`scripts/topk_bench.sh:514`、`656–658`、`726–728`。
- **现象**：非交互模式下，未传 `--resume` 时 `SKIP_EXISTING=0`。脚本先 `rm -rf run_staged`，跑完后再 `rm -rf "${FINAL_DIR}"`，然后把本次目录移入。
- **影响**：例如先跑完 12 组，再用同一参数只跑 `--cases=M1`，原目录中另外 11 组的 CSV 和 HTML 报告都会被删除。方案要求“只在显式 `--fresh` 时清空旧结果”，当前行为不符合。
- **改法**：默认模式不删除 `FINAL_DIR`，只覆盖本次重跑的单组 CSV；仅在显式 `--fresh` 时清空。合并 CSV 宜从 `FINAL_DIR` 内全部单组 CSV 重新生成。

#### P1-8 运行标签缺少关键维度，不同配置会互相覆盖

- **位置**：`scripts/topk_bench.sh:576–598`。
- **现象**：`RUN_TAG` 不含以下维度：运行模式（内存版 / RocksDB 版）、`UNIVERSE_SIZE`、`WARMUP_COMMANDS`、`SEED`、`WRITE_BUFFER_MB`、`KEEP_WAL_ARCHIVE`。显式传 `--cc-encoding=16b` 时会加 `_16b` 后缀，不传时不加，同一配置得到两个标签。
- **影响**：配合 P1-7，内存版结果会覆盖同参数的 RocksDB 版结果。
- **改法**：标签至少加入运行模式；其他维度取非默认值时追加后缀；后缀只按“值是否等于默认值”判断，不看是否显式传参。

#### P1-9 计划文件不存在时，每次调用 bench 都会失败

- **位置**：`scripts/topk_bench.sh:634`、`689`；`bench_main.cc` 中的 `LoadPlanFile`。
- **现象**：脚本提示“未找到配型文件，使用内置默认配置”，但随后仍向 bench 传 `--plan="${PLAN_FILE}"`。`LoadPlanFile` 打不开文件时返回 `false`，`main` 以退出码 1 结束，`set -e` 使脚本中止。
- **改法**：`PLAN_LOADED=0` 时不传 `--plan`，并显式传入 `--latency` 和 `--calibrate`。

#### P1-10 CLI 与参数校验存在静默路径

- **位置**：`bench_main.cc:66–118`、`279–300`。
- **现象**：
  - `ApplyKeyValue` 忽略未知 key。CLI 写错参数（如 `--instance=2000`）不报错，按默认值运行。
  - 没有调用 `CCParams::IsValid()` / `HKParams::IsValid()`。
  - 没有检查 `warmup < commands`。当 `warmup >= commands` 时，预热不会结束，`ResetStats` 不执行，KVStats 会包含全部命令，而 `measured = 0`。
  - `static_cast<uint32_t>(std::stoul(...))` 会静默截断超过 2^32 − 1 的值。
- **改法**：CLI 来源遇到未知 key 时报错（计划文件里的脚本专用 key 可以列白名单）；启动时校验参数并在失败时退出。

#### P1-11 CC 与 HK 的预算只在 2 的幂预算下对等

- **位置**：`bench_main.cc:150–163`、`182–190`。
- **现象**：CC 的 `w` 取 `bit_floor(budget / (2 × cell_bytes))`，HK 的 `width` 取 `floor(budget / 56)`。64 KiByte 时两者为 65536 Byte 与 65520 Byte，基本对等。预算为 100000 Byte、编码为 8b 时，CC 只用 65536 Byte（65.5%），HK 用 99960 Byte。
- **影响**：非 2 的幂预算下 CC 会吃亏，而 CSV 的 `budget_bytes` 列只记录名义预算。
- **改法**：CSV 增加 `actual_counter_bytes` 列；或在预算不能被 CC 精确用满时打印警告。

#### P1-12 CSV 缺少配置列，结果不能自描述

- **位置**：`bench_main.cc:254–276`；`scripts/plot_bench_csv.py:42–80`。
- **现象**：19 列中没有 `cc_encoding`、`cc_maxloop`、`num_instances`、实际线程数、`alpha`、`universe`、`warmup`、`seed`、运行模式和吞吐量。这些信息只存在于目录名中。
- **影响**：多份 CSV 合并后无法区分来源配置。
- **改法**：在末尾追加这些列，不改变现有 19 列的顺序；`plot_bench_csv.py` 对新列用 `r.get()` 读取，兼容旧 CSV。

#### P1-13 绘图脚本读取目录时会重复计数

- **位置**：`scripts/plot_bench_csv.py:47`。
- **现象**：`FINAL_DIR` 同时包含单组 CSV（`results_M1_<tag>.csv`）和合并 CSV（`results_<tag>.csv`），两者都匹配 `results_*.csv`。
- **影响**：`topk_bench.sh plot <目录>` 生成的图表中，每组会出现 2 次。
- **改法**：读取目录时排除 `results_[MH][0-9]_*.csv`，或按 `(case_id, algo, source 配置)` 去重。

#### P1-14 长生命周期 `engine::Context` 依赖 `txn-context-enabled no`

- **位置**：`common/kv_adapter.h:138`；`kvrocks-cuckoo-pr3567/src/storage/storage.cc:714–748`、`1484–1500`。
- **现象**：会话只创建 1 个 `engine::Context`，整组实验都复用它。当前 `kvrocks.conf:498` 为 `txn-context-enabled no`，所以没有问题。如果该项为 `yes`：
  - `Context` 会在第一次读取时固定 1 个 snapshot，之后的读取都基于这个 snapshot。
  - 每次 `Write` 的内容会追加到 `ctx.batch`（`WriteBatchWithIndex`），读取改走 `GetFromBatchAndDB`。
  - 结果是读取不经过 block cache，命中率失真，内存随命令数持续增长。
- **改法**：会话打开后检查 `config_.txn_context_enabled`，为 `true` 时抛异常；或改用 `engine::Context::NoTransactionContext`。`topk_bench.sh` 生成临时 conf 时宜固定写入 `txn-context-enabled no`。

### 2.3 P2：边界条件、可维护性与文档

| 编号 | 位置 | 问题 | 改法 |
|---|---|---|---|
| P2-1 | `common/topk_store.h:251`、`312` | `WriteSlot` / `WriteIndex` 对未读入缓存的项直接写，标记 `exists=false`。同一命令内如果先写非空值、再清空，`FlushTo` 不会发 Delete，磁盘上的旧记录会残留。当前算法可能不会走到这条路径。 | 盲写时先 `LoadSlot` / `ReadIndex` 获取真实 `exists`；或加断言禁止“盲写后清空”。 |
| P2-2 | `hk/hk_metadata.h` | `HKParams::IsValid()` 没有 `page_size >= 8` 的下限，CC 有。Heap-Blob 不超过 16384 Byte（R7）在任何地方都没有检查。`Geometry::page_size` 不被任何布局读取，是无效字段。 | 补下限；在 `FlushTo` 写 Heap-Blob 时检查大小；删除或注明 `Geometry::page_size`。 |
| P2-3 | `CMakeLists.txt`；`kvrocks-cuckoo-pr3567/CMakeLists.txt:331–337` | MVP 工程打开 `TOPK_SIM_USE_ROCKSDB=ON` 只会加宏，不加 kvrocks 头文件路径和库，无法编译。kvrocks 工程里的 `topk_sim_bench` 没有 `-Wall -Wextra`；3 个 stage 测试只在内存版编译。`BEFORE PRIVATE` 目前没有遮蔽同名头文件，但 kvrocks 源码使用 `#include "common/xxx.h"`，MVP 也有 `common/` 目录，以后新增同名文件会被优先选用。 | 删除 MVP 的该选项或注明不可用；给 kvrocks 侧目标加告警选项；在 README 中注明命名约束。 |
| P2-4 | `common/kv_adapter.h:119–125` | `remove_all` 的错误码被 `create_directories` 覆盖。删除部分失败时，RocksDB 会静默打开残留数据。`remove_all` 作用于用户传入的 `--db-dir` 加 case_id，没有归属检查。 | 分别检查两个错误码；删除前确认目录为空或带有本工具写入的标记文件。 |
| P2-5 | `bench_main.cc` | `RunStream` 抛出的异常没有在 `main` 中捕获，进程走 `std::terminate`，`IsolatedStorageSession` 析构不执行（脚本的 `cleanup` 会兜底删除目录）。 | `main` 外层加 `try / catch`，打印错误后返回非 0。 |
| P2-6 | `common/trace_runner.h:214–278` | Oracle 口径未写明：有并列时真实 Top-K 集合会大于 k；ARE 按上报项计算，不按真实 Top-K 计算；真实频次为 0 的上报项计入分母，不计入分子。 | 在 README 写明 3 个指标的定义；如果按真实 Top-K 计算 ARE，需要改代码。 |
| P2-7 | `common/trace_runner.h` 单线程分支 | 多 Key 时 Oracle 只跟踪 0 号 Key。0 号 Key 只收到约 1/N 的流量：2000 个 Key、1M 条命令时约 500 条。 | 多 Key 结果中的精度列宜标为“仅供参考”，或对全部 Key 求平均。 |
| P2-8 | `scripts/topk_bench.sh:631–643` | 烟雾测试没有传 `--universe`、`--alpha`、`--seed`、`--instances`、`--threads`，只用计划文件中的值，CLI 覆盖不生效。交互输入的数字没有校验，非数字会使 `$(( ))` 报错。 | 补全参数；对数字字段加正则校验。 |
| P2-9 | `scripts/topk_bench.sh:560–568` | 每组都使用新建的空 DB 目录，`drop_caches` 只能清掉二进制和 conf 的页缓存，对实验数据的作用很小，却要求 sudo。 | 默认关闭，或在帮助文字中说明作用范围。 |
| P2-10 | `scripts/plot_bench_csv.py` | 没有展示 `block_cache_hit_ratio`，而它是缓存穿透实验的核心指标。值为 0 的柱子仍画 1 px 高。元信息栏只取 `ROWS[0]`。`case_id` 未转义就写入 `innerHTML`。 | 增加命中率图；值为 0 时不画柱；混合来源时元信息栏显示“多值”；对 `case_id` 转义。 |
| P2-11 | `bench_main.cc:3`、`194` | 注释和帮助文字仍引用已删除的 `scripts/select_options.sh` 和 `run_plan.env`。 | 改为 `scripts/topk_bench.sh` 和 `run_plan_full.env`。 |
| P2-12 | `common/kv_adapter.h` `SnapshotRocksDBStats` | `kvrocks.conf:939` 为 `cache_index_and_filter_blocks yes`，`BLOCK_CACHE_HIT` / `BLOCK_CACHE_MISS` 同时包含数据块和 index / filter 块。 | 另外采集 `BLOCK_CACHE_DATA_HIT` / `BLOCK_CACHE_DATA_MISS`，或在报告中注明口径。 |

---

## 3 需要作者确认的事实

- **Q1**：77 Byte 是否已包含 InternalKey？依据是 PR #3481 jihuayu 估算表“1 KB 页实际 1101 B”。确认后按 P1-2 的两种改法之一修改。【待补：77 Byte 的推导明细】
- **Q2**：真实 Kvrocks 每条命令都会先读 1 次 metadata 列族（`GetMetadata`）。模拟器的 `ExecuteTopK` 没有模拟这次读取，也没有计入 KVStats。这样每条命令少 1 次 Get，block cache 统计和延迟也少了这一部分。【待补：这是否为有意省略】
- **Q3**：`ReserveMetadata` 对 CC 和 HK 都写 `kRedisCuckooFilter` 类型。`SubKeyFilter` 只检查类型是否可为空、是否过期和版本号，所以不影响 compaction。【待补：是否需要为 HK 换成独立类型，便于以后接入真实命令】
- **Q4**：`run_plan_full.env` 中 `TOPK_K=10`，脚本内置默认值和 bench 默认值都是 `100`。【待补：哪一个是正式实验的基准值】

---

## 4 已核对、未发现问题的检查点

以下检查点按方案逐项核对，未发现问题：

- **Metadata 预写**（Station 1.3-1）：写入 `kRedisCuckooFilter`、`expire=0`、`version=1`、`size=1`。CuckooFilter 属于可为空类型（`redis_metadata.cc:336–339`），`ExpireAt` 不判过期。`SubKeyFilter::IsMetadataExpired` 只比较版本号，与 `KvrocksKV::version_ = 1` 一致。单线程和多线程分支都为每个 Key 调用一次。
- **多 Key 隔离**（Station 1.3-2）：subkey 使用 kvrocks 的 `InternalKey::Encode`，key 之前有 4 Byte 长度前缀，`topk_sim_key_1` 与 `topk_sim_key_10` 不会发生前缀碰撞。
- **多线程上下文**（Station 1.3-3）：每个工作线程创建自己的 `engine::Context` 和 `KvrocksKV`，不共享 WriteBatch。
- **计数时机**（Station 1.3-4）：Put / Delete / write_bytes 只在 `Write` 成功后累加。kvrocks 在 `storage.cc:170` 总会创建 `statistics`，命中率分母为 0 时返回 0。
- **资源释放顺序**（Station 1.3-5）：析构时先释放 `Context`，再 `CloseDB`，最后删除目录。conf 加载失败会抛异常。
- **布局编码**（Station 2.1）：前缀 `'B'` / `'H'` / `'I'` 互不重叠，页号使用 8 Byte 大端编码。`RecordSize` 正确计算末页长度。
- **`TopKStore`**（Station 2.2）：
  - `Prefetch` 先去重；缺 1 页时用 Get，缺 2 页及以上时用 MultiGet。
  - `NotFound` 按全 0 页处理，并标记 `exists=false`。
  - 新建的全 0 页不写；原有页变成全 0 时发 Delete。
  - Heap-Blob 解码对每个长度字段都做了越界检查。
  - 每条命令新建一个 `TopKStore`，命令级缓存不会跨命令保留。
- **元数据编解码**（Station 2.3）：编码长度分别为 37 Byte 和 32 Byte，与注释一致。长度不符或参数非法时返回 `Corruption`。PR #3242 的字段级 subkey 格式与 `redis_topk.cc:264–278` 一致。
- **命令执行**（Station 3.1）：任一 item 出错时直接返回，不提交 WriteBatch。说明：算法层没有 `Reserve` 方法，方案中“先 `ReserveMetadata` 再算法 `Reserve`”这一条不适用。
- **流量公平性**（Station 3.2-1）：CC 和 HK 使用同一个 `seed` 和同一个 `ZipfCommandStream`，每组开跑前调用 `Reset()`。多线程按 `key_id % threads` 分片，分片互不重叠，并覆盖全部 Key。
- **预热隔离**（Station 3.2-2）：正常路径下，两个分支都在预热结束后才重置 KVStats、记录 RocksDB 基线并开始采样延迟。
- **CSV 列**（Station 4.1-3、5.2-1）：`WriteCsv` 输出 19 列，列名与 `plot_bench_csv.py` 读取的列名一致。缺列时 Python 会抛 `KeyError`，不会静默读成 0。
- **64 KiByte 预算**（Station 4.1-2）：CC 8b 和 16b 都用满 65536 Byte，HK 用 65520 Byte。
- **临时 conf**（Station 5.1-1）：`awk` 只写临时文件，不修改原 conf。`block_cache_size` 和 `write_buffer_size` 的单位为 MB，与 `kvrocks.conf:806`、`841` 一致。
- **DB 隔离与清理**（Station 5.1-2）：每组使用 `STAGE_DB_TMP/<case>`，传 `--keep-db=0`。本轮实测确认，bash 收到 `SIGINT` 和 `SIGTERM` 时都会执行 `EXIT` trap。
- **CSV 合并与 Shell 写法**（Station 5.1-3、5.1-4）：合并时只保留第 1 个文件的表头。脚本设置了 `set -euo pipefail`，数组展开写法正确。
- **绘图**（Station 5.2-2、5.2-3）：GiB 按 `1024 ** 3` 换算；各图都设置了最大值下限，避免除以 0；HTML 不引用任何外部资源。

---

## 5 测试覆盖强度（Station 6.2）

当前测试能发现编解码错误和明显的布局错误，但对“布局切换不改变算法语义”的约束不足：

- stage2 和 stage3 只断言 Recall、Precision、ARE 这 3 个汇总值相等。这 3 个值相等，不能推出每条命令的返回值相等。宜改为逐条比对 `CommandReply`（`expelled`、`query_results`、`count_results`）和最终 LIST 的 `(item, count)`。
- KVStats 只打印，不断言。宜对 1 个小规模配置写死期望的 Get / MultiGet / Put / Delete 次数。
- 没有覆盖以下内容：
  - `Prefetch` 的 Get / MultiGet 分支；
  - Bucket-Page 末页长度和页长度不符时的 `Corruption`；
  - P2-1 中“盲写后清空”的路径；
  - 多 Key、多线程、预热、RocksDB 后端。
- 宜补 1 条冒烟测试：`instances=4, threads=2, warmup>0`，断言分片不重叠、每个 Key 都执行过 `ReserveMetadata`、`measured + warmup + 1 == commands_executed`。

---

## 6 本轮未覆盖

- 没有编译，也没有运行 `stage1_test`、`stage2_cc_test`、`stage3_hk_test`。工作区有未提交改动，`build/` 中的二进制可能与当前源码不一致。
- 没有在 RocksDB 模式下实测 compaction 是否删除 subkey。第 4 节的结论来自对 `compact_filter.cc` 的静态阅读。
- 算法本体 `cc/cuckoo_counter.h` 和 `hk/heavy_keeper.h` 按方案豁免，只为确认 `List` 返回的条数和 `page_size` 是否被使用读过相关片段。
