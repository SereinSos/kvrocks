# Heap-Fixed 接入压测合入计划单

日期：2026-11-27
范围：`doc/02-混合堆布局旁支改动指南-202611251833.md` 第 8 节第 7 步（`bench_main.cc`、`main.cc`、`scripts/ch/`、`scripts/en/` 与配置模板）。

## 1 目标与范围

本计划单用于将 `Heap-Fixed`（`HeapFixedLayout`）接入压测入口、骨架验证入口和自动化脚本，并补齐 1 MiB 单条记录上限的运行前预判。

依据：`doc/02-混合堆布局旁支改动指南-202611251833.md` 第 5.1 节、第 6.7 节、第 7 节与第 8 节，以及 `doc/03-Heap-Fixed改动说明-202611252020.md` 第 9 节。

## 2 前置待定项

修改代码前，项目负责人必须先确认以下 3 项口径：

- [ ] **确定 4 个新配型的 case 编号**：Cuckoo Counter（CC）配 `HeapFixedLayout{8}`、HeavyKeeper（HK）配 `HeapFixedLayout{4}`，各组合 `BucketPageLayout{512}` 和 `BucketPageLayout{2048}`，共 4 组。
- [ ] **确定 `INVALID_1MiB` 的 CSV 输出格式**：`doc/02` 第 5.1 节要求在 `case_id` 后加注 `INVALID_1MiB`。确认将 `case_id` 写为 `<case_id>_INVALID_1MiB`，还是保留原 `case_id` 并在 `notes` 列追加 `;INVALID_1MiB`，同时确定被跳过行的数值列填 `0` 还是 `NA`。
- [ ] **确定 `heap_bytes` 的统计口径**：`bench_main.cc` 第 207–224 行的 `CCHeapBytes` 和 `HKHeapBytes` 当前按 Heap-Blob/Slot 估算。确认 `Heap-Fixed` 沿用现有公式，还是按 HeapMeta（`4 + slots × (13 + tail_bytes)` 字节）加 item 原文（`slots × item_len` 字节）单独计算。

## 3 代码与脚本改动清单

本步涉及 7 个代码与脚本文件，另有 2 个配置模板文件需核对。

| 文件 | 改动位置 | 改动内容 |
|---|---|---|
| `bench_main.cc` | 第 576–596 行 | 在 CC 与 HK 矩阵中注册 4 个 `HeapFixedLayout` 组合（CC 用 `HeapFixedLayout{8}`，HK 用 `HeapFixedLayout{4}`，Bucket 分别用 `BucketPageLayout{512}` 和 `BucketPageLayout{2048}`）。 |
| `bench_main.cc` | 运行每个 case 前 | 按参数计算该 case 可能出现的最大单条记录字节数；超过 `kMaxSingleRecordBytes`（1 MiB）时跳过执行，并写入带 `INVALID_1MiB` 标注的 `BenchRow`。 |
| `bench_main.cc` | 第 232、264、307 行 | 更新 `PrintUsage` 的 case 范围说明；调整 `PrintTable` 与 `WriteCsv`，兼容 `INVALID_1MiB` 跳过行的打印和导出。 |
| `main.cc` | 第 29–64、71–107 行 | 在 `InstantiateCCMatrix` 与 `InstantiateHKMatrix` 中加入对应 4 个 `HeapFixedLayout` 组合的实例化，并同步更新 `results.reserve` 容量。 |
| `scripts/ch/topk_bench.sh`、`scripts/en/topk_bench_en.sh` | 第 322 行 `ALL_CASES` | 追加 4 个新 case 编号。 |
| `scripts/ch/topk_bench.sh`、`scripts/en/topk_bench_en.sh` | 第 21、22、408–412 行 | 保持 `DEFAULT_NON_BLOB_CASES` 不加入新编号；核对非交互默认筛选逻辑（`ALL_CASES` 减去 `DEFAULT_SKIP_CASES`），按需决定是否将新编号加入 `DEFAULT_SKIP_CASES`。 |
| `scripts/ch/plot_bench_csv.py`、`scripts/en/plot_bench_csv_en.py` | 第 20–38 行 `LAYOUT_MAP` 与第 49 行 `load_rows` | 补充 4 个新 case 的布局显示名（`Bucket-Page{512} + Heap-Fixed`、`Bucket-Page{2048} + Heap-Fixed`）；兼容 `INVALID_1MiB` 标注行，避免查表缺失或数值解析报错。 |
| `run_plan_full.env`、`run_plan_stats.env` | 第 3 行 `ALL_CASES` | 核对是否保持原 12 组不变，或按需追加 4 个新 case 编号。 |

## 4 验证与验收清单

所有验证项均在改动完成后依次执行。

注意：以下编译步骤执行前，必须先征得项目负责人同意。

### 4.1 内存模拟模式（`TOPK_SIM_USE_ROCKSDB=OFF`）

1. 编译 `topk_sim_bench`、`topk_sim_mvp` 与 `stage4_heap_fixed_test`，确认无告警。
2. 运行 `topk_sim_bench`，对比新 4 组与 `M1`/`M4`/`H1`/`H4` 的同种子结果，确认 `recall`、`precision`、`are` 完全一致，且堆层 KV 操作次数差符合 `doc/02` 第 7.4 节预期。
3. 传入会超过 1 MiB 单条记录上限的参数（例如大 `k` 与大 `item-len`），运行 `topk_sim_bench`，确认超限 case 跳过执行并在 CSV 中写入 `INVALID_1MiB`。
4. 用中英文两版 `plot_bench_csv*.py` 读取含新 case 与 `INVALID_1MiB` 行的 CSV，确认均可生成 HTML 报告且无报错。
5. 运行 `M1`–`M6` 与 `H1`–`H6`，确认相同参数下计数与精度指标 0 差异。

### 4.2 嵌入式 RocksDB 模式（`TOPK_SIM_USE_ROCKSDB=ON`）

1. 编译 RocksDB 版 `topk_sim_bench`，确认链接通过且无告警。
2. 运行新 4 组与 `M1`/`H1` 对照实验，补齐 `doc/03` 第 9 节第 3 条记录的 RocksDB 模式实测验证。

### 4.3 文档同步

1. 更新 `doc/07-测试体系解读清单.md`（第 129、165 行），补全最终 case 编号表。
2. 更新 `doc/03-Heap-Fixed改动说明-202611252020.md` 或新增第 7 步改动说明，记录最终编号、CSV 字段口径与验收结果。
