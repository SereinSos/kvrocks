# M7（及 CC `Bucket-Blob` 组 M7–M9）取消清单

日期：2026-11-22
位置：`topk-simulator/mvp/TODO-M7取消清单.md`

## 1 取消依据（64 KiB、100 万条 Zipf 真实 RocksDB 实测）

| 指标 | M1（`Bucket-Page{512}` + `Heap-Blob`） | M4（`Bucket-Page{2048}` + `Heap-Blob`） | M7（`Bucket-Blob` + `Heap-Blob`） |
|---|---|---|---|
| 逻辑写入字节（`WriteBytes`） | 1.48 GiB | 2.76 GiB | **49.92 GiB**（`M1` 的 34 倍） |
| `P50` / `P99` 延迟 | 15.63 / 62.61 us | 19.59 / 96.30 us | **360.01 / 3768.79 us**（P99 为 `M1` 的 60 倍） |
| 单组磁盘目录占用 | 1.6 GB | 3.0 GB | **56 GB**（大量 WAL 归档） |
| 单组运行耗时 | < 1 分钟 | < 1 分钟 | 约 9 分钟 |

说明：`M8`、`M9` 同属 CC `Bucket-Blob`（每条 `ADD` 重写 64 KiB），还叠加 `Heap-Slot` 5100–6700 万次 `Get`（`M8` 中途终止时已占 5.4 GB 磁盘），建议与 `M7` 一并从真实 RocksDB 实测矩阵中取消。

---

## 2 磁盘产物清理清单（优先处理，释放约 61.4 GB）

- [ ] 删除 `topk-simulator/mvp/run_db_full/M7/`（当前占用 **56 GB**）
- [ ] 删除 `topk-simulator/mvp/run_db_full/M8/`（中途终止残留，当前占用 **5.4 GB**）
- [ ] 按需归档或删除 `topk-simulator/mvp/results_staged/results_M7.csv`（4 KB；若要留作“证伪 `Bucket-Blob`”的实测证据，建议保留该 CSV，只删 `run_db_full/M7`）

参考清理命令（仅删磁盘目录，保留 `results_M7.csv` 作证据）：

```bash
rm -rf topk-simulator/mvp/run_db_full/M7 topk-simulator/mvp/run_db_full/M8
```

---

## 3 运行配置与脚本清单

- [ ] `topk-simulator/mvp/run_plan_full.env`（第 1、2、7、9 行）：
  - `CC_CASES` 改为 `"M1,M2,M3,M4,M5,M6"`
  - `ALL_CASES` 移除 `M7,M8,M9`（若 HK 同样在 64 KiB 下不做 `Bucket-Blob`，可一并决定是否移除 `H7,H8,H9`）
- [ ] `topk-simulator/mvp/scripts/select_options.sh`（第 43、53、101 行）：
  - `Bucket-Blob` 默认值由 `"Y"` 改为 `"N"`，或在选择 CC 时默认跳过 `M7`–`M9`

---

## 4 源码与单元测试清单

- [ ] `topk-simulator/mvp/bench_main.cc`（第 155、341、348–350 行）：
  - 决定是否保留 `M7`–`M9` 的分发代码（仅在 `--cases` 显式指定时触发），或直接删除第 348–350 行
- [ ] `topk-simulator/mvp/main.cc`（第 3、25、55–61 行）：
  - 决定是否移除 `M7`–`M9` 骨架实例化
- [ ] `topk-simulator/mvp/tests/stage2_cc_test.cc`（第 8、598–600、639–641、645–651 行）：
  - 内存版 10 万条单测不受磁盘空间影响；按需决定保留（用于验 `BucketBlobLayout` 逻辑正确）或同步缩减为 `M1`–`M6`
- [ ] `topk-simulator/mvp/tests/stage3_hk_test.cc`（第 8、322、392、423–429 行）：
  - 同上，决定是否同步缩减为 `M1`–`M6`

---

## 5 文档同步清单

- [ ] `topk-simulator/mvp/README.md`（第 11、91、101–103 行）：将 `M7`–`M9` 标注为“已由 64 KiB 实测证伪并取消”
- [ ] `topk-simulator/mvp/doc/algo_impl_cc.md`（第 9、100 行）：更新 CC 实测矩阵范围说明
- [ ] `topk-simulator/mvp/doc/algo_impl_hk.md`（第 110 行）：更新与 CC 横向对比范围说明
- [ ] `topk-simulator/mvp/tests/test_info.md`（第 68 行）：更新阶段 2–3 说明
- [ ] `topk-simulator/current/TODO-特化模拟器v1设计稿-CC.md` 与 `topk-simulator/current/CC与HK模拟器设计共识与分歧-v1.md`：记录 `M7` 实测写放大数据（49.92 GiB / 56 GB 磁盘）与取消决定

---

## 6 其余高风险用例估算清单（64 KiB、100 万条 Zipf）

依据 `stage3_hk_test`（10 万条逻辑实测）× 10 倍外推，结合 `M1`–`M7` 真实磁盘占用（含 RocksDB WAL 归档）：

### 极高风险（与 `M7` 同级，建议全部取消 64 KiB 实测）

| 编号 | 布局组合 | 估算 `WriteBytes` | 估算磁盘占用（含 WAL 归档） | 估算单组耗时 | 风险原因 |
|---|---|---|---|---|---|
| `M7`（已跑） | CC `Bucket-Blob` + `Heap-Blob` | 53.6 GB | **56 GB** | ~9 分钟 | 每条 `ADD` 重写 64 KiB Blob |
| `M8`（已停） | CC `Bucket-Blob` + `Heap-Slot + Scan` | ~53 GB | **~55 GB** | ~12–15 分钟 | 64 KiB 写放大 + 6700 万次 `Get` |
| `M9` | CC `Bucket-Blob` + `Heap-Slot + Index` | ~53 GB | **~55 GB** | ~11–14 分钟 | 64 KiB 写放大 + 5100 万次 `Get` |
| `H7` | HK `Bucket-Blob` + `Heap-Blob` | ~60 GB | **~60 GB** | ~9–11 分钟 | 每条 `ADD` 重写 64 KiB Blob |
| `H8` | HK `Bucket-Blob` + `Heap-Slot + Scan` | ~59 GB | **~60 GB** | ~13–16 分钟 | 64 KiB 写放大 + 8700 万次 `Get` |
| `H9` | HK `Bucket-Blob` + `Heap-Slot + Index` | ~59 GB | **~60 GB** | ~10–12 分钟 | 64 KiB 写放大 + 450 万次 `Get` |

说明：以上 6 组全部跑完预计消耗约 **350 GB 磁盘空间**和 **1 小时以上**。`Bucket-Blob` 仅应在极小规格（如 896 B）下单独验证。

### 中等风险（可跑，注意磁盘空间）

| 编号 | 布局组合 | 估算 `WriteBytes` | 估算磁盘占用（含 WAL 归档） | 建议 |
|---|---|---|---|---|
| `H4` | HK `Bucket-Page{2048}` + `Heap-Blob` | ~12.7 GB | **~13 GB** | **必跑**（与 `M4` 核心横向对比） |
| `H5` | HK `Bucket-Page{2048}` + `Heap-Slot + Scan` | ~11.8 GB | **~12 GB** | 8600 万次 `Get`，耗时约 4–5 分钟，可跳过 |
| `H6` | HK `Bucket-Page{2048}` + `Heap-Slot + Index` | ~11.8 GB | **~12 GB** | **必跑**（验证 HK 最小堆 + `Index` 优势） |

### 低风险（轻快，推荐保留）

- `M1`–`M6`（单组 0.6–3.0 GB，已跑完）、`H1`–`H3`（单组 3.4–4.4 GB，其中 `H1`、`H3` 必跑）。

## 8 附带提醒（后续重跑前）

- **关闭 WAL 归档可大幅省盘**：`M7` 占用 56 GB 主要是 `kvrocks.conf` 默认为主从复制保留了 `archive/*.log` 历史 WAL；在 `IsolatedStorageSession` 中将 `wal_ttl_seconds` 与 `wal_size_limit_mb` 设为较小值或 `0` 后，每组磁盘占用可从数 GB 降到几十 MB。
- 本轮 `M1`–`M7` 中发现的“不同 Heap 布局下 `Recall` 不一致（`0.95` / `0.97` / `0.98` / `0.99`）”问题，建议在跑下一轮 HK 或重跑前先排查修复。
