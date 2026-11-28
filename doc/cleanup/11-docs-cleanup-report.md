# 文档清理报告

两类问题：**语义过时**（文档描述的对象或行为在当前仓库代码/产物里不存在，或与之不一致）、**赘述**（同一件事在 2 处以上出现，可合成 1 处而不丢信息）。



## 1. `topk-simulator/mvp/doc/experiment_funnel_plan.md`

| 类型 | 位置 | 建议 | 依据 |
| --- | --- | --- | --- |
| 赘述 | `topk-simulator/mvp/doc/experiment_funnel_plan.md:16` | 合并到 `topk-simulator/mvp/doc/01-topk_exploration.md#三实验准备公共固定项` | 本行与 topk_exploration 97、101–113 行重复列出同一组默认值（universe/alpha/item_len/workload/budget/k/seed/instances/threads） |
| 语义过时 | `topk-simulator/mvp/doc/experiment_funnel_plan.md:72` | 删除 | `diff run_plan_full.env run_plan_stats.env` 实测差异为首行注释 + `KVROCKS_CONF` + `BASE_DB_DIR` + `KEEP_DB_DIR` 共 4 处，非「只有一处不同」；`run_plan_stats.env:23-24` 确有 BASE_DB_DIR/KEEP_DB_DIR |
| 语义过时 | `topk-simulator/mvp/doc/experiment_funnel_plan.md:80` | 合并到 `topk-simulator/mvp/scripts/ch/parse_rocksdb_log.py` | 实测 `scripts/parse_rocksdb_log.py` 不存在；实文件为 `scripts/ch/parse_rocksdb_log.py`（另有 `scripts/en/parse_rocksdb_log_en.py`） |
| 语义过时 | `topk-simulator/mvp/doc/experiment_funnel_plan.md:100` | 合并到 `topk-simulator/mvp/scripts/ch/topk_bench.sh` | 实测 `scripts/topk_bench.sh` 不存在；`ls scripts` 只有 `ch/`、`en/` 两个子目录，主脚本在 `scripts/ch/topk_bench.sh` |
| 语义过时 | `topk-simulator/mvp/doc/experiment_funnel_plan.md:110` | 合并到 `topk-simulator/mvp/scripts/ch/topk_bench.sh` | 同上：`scripts/topk_bench.sh` 不存在 |
| 赘述 | `topk-simulator/mvp/doc/experiment_funnel_plan.md:119` | 合并到 `topk-simulator/mvp/doc/experiment_funnel_plan.md#1-四阶段漏斗总览` | 与 §1 总览表阶段 1 行（第 25 行）「剪枝结论」列同义复述 |
| 语义过时 | `topk-simulator/mvp/doc/experiment_funnel_plan.md:132` | 合并到 `topk-simulator/mvp/scripts/ch/topk_bench.sh` | 同上：`scripts/topk_bench.sh` 不存在 |
| 语义过时 | `topk-simulator/mvp/doc/experiment_funnel_plan.md:149` | 合并到 `topk-simulator/mvp/scripts/ch/topk_bench.sh` | 同上：`scripts/topk_bench.sh` 不存在 |
| 语义过时 | `topk-simulator/mvp/doc/experiment_funnel_plan.md:166` | 合并到 `topk-simulator/mvp/scripts/ch/topk_bench.sh` | 同上：`scripts/topk_bench.sh` 不存在 |
| 语义过时 | `topk-simulator/mvp/doc/experiment_funnel_plan.md:183` | 合并到 `topk-simulator/mvp/scripts/ch/topk_bench.sh` | 同上：`scripts/topk_bench.sh` 不存在 |
| 赘述 | `topk-simulator/mvp/doc/experiment_funnel_plan.md:199` | 合并到 `topk-simulator/mvp/doc/01-topk_exploration.md:183` | 两处同写「命令按 Key 平均分配、每 Key 约 500 条命令、榜单未稳定、不报精度」；保留正式报告版（topk_exploration 183） |
| 语义过时 | `topk-simulator/mvp/doc/experiment_funnel_plan.md:202` | 合并到 `topk-simulator/mvp/scripts/ch/topk_bench.sh` | 同上：`scripts/topk_bench.sh` 不存在 |
| 语义过时 | `topk-simulator/mvp/doc/experiment_funnel_plan.md:215` | 合并到 `topk-simulator/mvp/scripts/ch/topk_bench.sh` | 同上：`scripts/topk_bench.sh` 不存在 |
| 赘述 | `topk-simulator/mvp/doc/experiment_funnel_plan.md:227` | 合并到 `topk-simulator/mvp/doc/experiment_funnel_plan.md#1-四阶段漏斗总览` | 与 §1 总览表阶段 2 行（第 26 行）「剪枝结论」列同义复述 |
| 语义过时 | `topk-simulator/mvp/doc/experiment_funnel_plan.md:240` | 合并到 `topk-simulator/mvp/scripts/ch/topk_bench.sh` | 同上：`scripts/topk_bench.sh` 不存在 |
| 语义过时 | `topk-simulator/mvp/doc/experiment_funnel_plan.md:250` | 合并到 `topk-simulator/mvp/scripts/ch/topk_bench.sh` | 同上：`scripts/topk_bench.sh` 不存在 |
| 语义过时 | `topk-simulator/mvp/doc/experiment_funnel_plan.md:267` | 合并到 `topk-simulator/mvp/scripts/ch/topk_bench.sh` | 同上：`scripts/topk_bench.sh` 不存在 |
| 语义过时 | `topk-simulator/mvp/doc/experiment_funnel_plan.md:285` | 合并到 `topk-simulator/mvp/scripts/ch/topk_bench.sh` | 同上：`scripts/topk_bench.sh` 不存在 |
| 语义过时 | `topk-simulator/mvp/doc/experiment_funnel_plan.md:312` | 合并到 `topk-simulator/mvp/scripts/ch/topk_bench.sh` | 同上：`scripts/topk_bench.sh` 不存在 |

小计：语义过时 15 处，赘述 4 处。

## 2. `topk-simulator/mvp/doc/01-topk_exploration.md`

| 类型 | 位置 | 建议 | 依据 |
|---|---|---|---|
| 语义过时 | `topk-simulator/mvp/doc/01-topk_exploration.md:7` | 删除 | 摘要写「32 线程 / M1 25.70 GiB / H1 74.96 GiB / 命中率 80.90% 与 52.65%」；`archive/2026年11月24日/S2-4_..._i2000_t8_bc64M/results_H1_*.csv` 实测为 8 线程、compaction_write_bytes=8856305753（8.25 GiB）、block_cache_hit_ratio=0.511964，与本文 183、229–236、307–315 行一致；全目录无 32 线程产物 |
| 语义过时 | `topk-simulator/mvp/doc/01-topk_exploration.md:129` | 合并到 `topk-simulator/mvp/archive/2026年11月24日/S1-1_1M_100_12b4_ml0/cards_zh.png` | 实测 `current-data/` 下只有 `run_staged_1M_100_12b4`，链接目标不存在；同名文件在 `archive/2026年11月24日/` 下 |
| 语义过时 | `topk-simulator/mvp/doc/01-topk_exploration.md:133` | 合并到 `topk-simulator/mvp/archive/2026年11月24日/S1-2_200K_100_12b4_ml0/cards_zh.png` | 同上：`current-data/S1-2_...` 不存在，文件在 archive 下 |
| 语义过时 | `topk-simulator/mvp/doc/01-topk_exploration.md:189` | 合并到 `topk-simulator/mvp/archive/2026年11月24日/S2-1_1M_100_12b4_ml0_rh/cards_zh.png` | 同上：`current-data/S2-1_...` 不存在，文件在 archive 下 |
| 语义过时 | `topk-simulator/mvp/doc/01-topk_exploration.md:195` | 合并到 `topk-simulator/mvp/archive/2026年11月24日/S2-2a_1M_10_12b4_ml0_b448B/cards_zh.png` | 同上：`current-data/S2-2a_...` 不存在，文件在 archive 下 |
| 语义过时 | `topk-simulator/mvp/doc/01-topk_exploration.md:198` | 合并到 `topk-simulator/mvp/archive/2026年11月24日/S2-2b_1M_10_12b4_ml0_b512B/cards_zh.png` | 同上：`current-data/S2-2b_...` 不存在，文件在 archive 下 |
| 语义过时 | `topk-simulator/mvp/doc/01-topk_exploration.md:204` | 合并到 `topk-simulator/mvp/archive/2026年11月24日/S2-2c_1M_100_12b4_ml0_b16K/cards_zh.png` | 同上：`current-data/S2-2c_...` 不存在，文件在 archive 下 |
| 语义过时 | `topk-simulator/mvp/doc/01-topk_exploration.md:207` | 合并到 `topk-simulator/mvp/archive/2026年11月24日/S2-2e_1M_100_12b4_ml0_b16K_rh/cards_zh.png` | 同上：`current-data/S2-2e_...` 不存在，文件在 archive 下 |
| 语义过时 | `topk-simulator/mvp/doc/01-topk_exploration.md:210` | 合并到 `topk-simulator/mvp/archive/2026年11月24日/S2-2d_1M_100_12b4_ml0_b128K/cards_zh.png` | 同上：`current-data/S2-2d_...` 不存在，文件在 archive 下 |
| 语义过时 | `topk-simulator/mvp/doc/01-topk_exploration.md:213` | 合并到 `topk-simulator/mvp/archive/2026年11月24日/S2-2f_1M_100_12b4_ml0_b128K_rh/cards_zh.png` | 同上：`current-data/S2-2f_...` 不存在，文件在 archive 下 |
| 语义过时 | `topk-simulator/mvp/doc/01-topk_exploration.md:219` | 合并到 `topk-simulator/mvp/archive/2026年11月24日/S2-3a_1M_100_12b4_ml0_a0.8/cards_zh.png` | 同上：`current-data/S2-3a_...` 不存在，文件在 archive 下 |
| 语义过时 | `topk-simulator/mvp/doc/01-topk_exploration.md:223` | 合并到 `topk-simulator/mvp/archive/2026年11月24日/S2-3b_1M_100_12b4_ml0_a1.2/cards_zh.png` | 同上：`current-data/S2-3b_...` 不存在，文件在 archive 下 |
| 语义过时 | `topk-simulator/mvp/doc/01-topk_exploration.md:227` | 合并到 `topk-simulator/mvp/archive/2026年11月24日/S2-4_1M_100_12b4_ml0_i2000_t8_bc64M/cards_zh.png` | 同上：`current-data/S2-4_...` 不存在，文件在 archive 下 |
| 语义过时 | `topk-simulator/mvp/doc/01-topk_exploration.md:267` | 合并到 `topk-simulator/mvp/archive/2026年11月24日/stage3_charts/s3_1_encoding_evolution_zh.png` | 同上：`current-data/stage3_charts/` 不存在，图表在 `archive/2026年11月24日/stage3_charts/` |
| 语义过时 | `topk-simulator/mvp/doc/01-topk_exploration.md:271` | 合并到 `topk-simulator/mvp/archive/2026年11月24日/stage3_charts/s3_2_heap_crossover_zh.png` | 同上：`current-data/stage3_charts/` 不存在，图表在 archive 下 |
| 语义过时 | `topk-simulator/mvp/doc/01-topk_exploration.md:305` | 合并到 `topk-simulator/mvp/archive/2026年11月24日/S4-1_10M_100_12b4_ml0_i2000_t8_bc64M/cards_zh.png` | 同上：`current-data/S4-1_...` 不存在，文件在 archive 下 |
| 赘述 | `topk-simulator/mvp/doc/01-topk_exploration.md:321` | 合并到 `topk-simulator/mvp/doc/01-topk_exploration.md#摘要与核心结论` | 摘要 5–9 行已给同样 3 条结论（12b4+M1、精度与写入优势、k≤100 边界），本节 321–327 行重述 |
| 赘述 | `topk-simulator/mvp/doc/01-topk_exploration.md:664` | 合并到 `topk-simulator/mvp/doc/01-topk_exploration.md#三实验准备公共固定项` | 附录 2 的 CLI 默认值表（664–676 行）与 §三 公共固定项表（101–113 行）重复给出同一批默认值 |

小计：语义过时 16 处，赘述 2 处。

## 3. `topk-simulator/mvp/doc/02-混合堆布局旁支改动指南-202611251833.md`

| 类型 | 位置 | 建议 | 依据 |
|---|---|---|---|
| 赘述 | `topk-simulator/mvp/doc/02-混合堆布局旁支改动指南-202611251833.md:158` | 合并到 `topk-simulator/mvp/doc/03-Heap-Fixed改动说明-202611252020.md:29` | §6.1 与改动说明 §1（29–42 行）描述同一批 layouts.h 改动（kMaxSingleRecordBytes、kValueSubKeyPrefix、HeapFixedLayout、static_assert） |
| 赘述 | `topk-simulator/mvp/doc/02-混合堆布局旁支改动指南-202611251833.md:173` | 合并到 `topk-simulator/mvp/doc/03-Heap-Fixed改动说明-202611252020.md:44` | §6.2 与改动说明 §2（44–71 行）描述同一批 heap_fixed.h 定义与校验 |
| 赘述 | `topk-simulator/mvp/doc/02-混合堆布局旁支改动指南-202611251833.md:181` | 合并到 `topk-simulator/mvp/doc/03-Heap-Fixed改动说明-202611252020.md:73` | §6.3 的 8 个 Heap-Fixed 接口表（192–199 行）与改动说明 §3 接口表（87–95 行）逐行同义，后者多带代码行号 |
| 赘述 | `topk-simulator/mvp/doc/02-混合堆布局旁支改动指南-202611251833.md:209` | 合并到 `topk-simulator/mvp/doc/03-Heap-Fixed改动说明-202611252020.md:137` | §6.4 的 UpdateHeap 伪代码与改动说明 §5（145–153 行）的 4 步判断顺序说明重复，实现已落地于 `cc/cuckoo_counter.h:1192` |
| 赘述 | `topk-simulator/mvp/doc/02-混合堆布局旁支改动指南-202611251833.md:238` | 合并到 `topk-simulator/mvp/doc/03-Heap-Fixed改动说明-202611252020.md:155` | §6.5（242–250 行）按位置列 7 条 Heap-Fixed 做法，与改动说明 §6（161–171 行）的 9 处 `kStoreHeapFixed` 分支行号讲同一批改动，只是切分角度不同（做法 vs 行号） |

小计：语义过时 0 处，赘述 5 处。

## 4. `topk-simulator/mvp/doc/04-对模拟器变量的解读.md`

| 类型 | 位置 | 建议 | 依据 |
| --- | --- | --- | --- |
| 赘述 | `topk-simulator/mvp/doc/04-对模拟器变量的解读.md:7` | 合并到 `topk-simulator/mvp/doc/02-混合堆布局旁支改动指南-202611251833.md#74-kv-操作次数的预期` | 「LIST 多 1 次 MultiGet」结论在指南 313 行 LIST 行已给出（Heap-Fixed = 1 Get + 1 MultiGet） |
| 赘述 | `topk-simulator/mvp/doc/04-对模拟器变量的解读.md:9` | 合并到 `topk-simulator/mvp/doc/02-混合堆布局旁支改动指南-202611251833.md#43-fp` | fp 误判期望 5×10⁻¹² 与指南 125 行同文，且指南给出推算过程 |
| 赘述 | `topk-simulator/mvp/doc/04-对模拟器变量的解读.md:10` | 合并到 `topk-simulator/mvp/doc/02-混合堆布局旁支改动指南-202611251833.md#72-等价性检查` | 「判断顺序必须与现有分支一致」已写在指南 213、295 行与改动说明 145 行 |
| 赘述 | `topk-simulator/mvp/doc/04-对模拟器变量的解读.md:12` | 合并到 `topk-simulator/mvp/doc/02-混合堆布局旁支改动指南-202611251833.md#21-三种-heap-布局` | 12–17 行的 Heap-Blob/Heap-Slot/Heap-Fixed 描述与指南 28–33 行逐字相同 |

小计：语义过时 0 处，赘述 4 处。
