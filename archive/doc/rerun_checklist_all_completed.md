# 已做实验全量重跑清单（R1–R12）

状态：已清空 `current-data/`，准备用同一版最新 `topk_sim_bench`（已含 `SubKeyFilter` 修复、`12b4`、`--instances`、`--threads`）统一口径重跑。  
说明：本清单覆盖 `archive/` 中历史上跑过的全部有效实验（已剔除早期未修 `SubKeyFilter` 前的废弃运行及重复组），共 **12 组（R1–R12）**。  
与第二轮补充实验单 [experiment_sheet_round2_5groups.md](experiment_sheet_round2_5groups.md)（E1–E5）**零重叠、完全互补**。

---

## 0. 重跑前自检（一次性确认）

1. 确认 `topk-simulator/mvp/current-data/` 为空，避免与旧文件混淆。
2. 统一参数约定：每条命令均带 `--no-wal-archive --fresh --no-smoke -y`（不留历史 WAL、单组独立临时 DB 跑完即删、无需人工回车）。
3. **归档规范**：`topk_bench.sh` 默认把产物写到 `topk-simulator/mvp/run_staged/`；下面每条命令已拼接 `&& mv`，跑完自动归档到 `topk-simulator/mvp/current-data/R<编号>_.../`，彻底防止互相覆盖。

---

## 1. 全量重跑总览表

| 编号 | 分组 | 对应历史归档 | 对比 Case | 核心参数 | 预计耗时级 |
|---|---|---|---|---|---|
| **R1** | A. 编码演化 | `results_staged-20261123-3-8b-1M-10` | `M1–M6` | `1M, k=100, enc=8b` | ~1–2 min |
| **R2** | A. 编码演化 | `results_staged-20261123-16b(cc)-1M-100` | `M1–M6` | `1M, k=100, enc=16b` | ~1–2 min |
| **R3** | A. 编码演化 | `run_staged_1M_100_16b-narrow` | `M1` | `1M, k=100, enc=16b-narrow` | ~20 s |
| **R4** | A. 编码演化 | `run_staged_1M_100_12b4_ml1` | `M1` | `1M, k=100, enc=12b4, maxloop=1` | ~20 s |
| **R5** | B. 主力基线 | `run_staged_1M_100_12b4` | `M1–M6, H1–H6` | `1M, k=100, alpha=1.0, enc=12b4` | ~5–8 min |
| **R6** | B. 倾斜度对照 | 此前 `alpha=0.8` 组 | `M1–M6, H1–H6` | `1M, k=100, alpha=0.8, enc=12b4` | ~5–8 min |
| **R7** | C. `k` 拐点 | `run_staged_1M_10_12b4` | `M1–M6, H1–H6` | `1M, k=10, alpha=1.0, enc=12b4` | ~3–5 min |
| **R8** | C. `k` 拐点 | `run_staged_1M_500_12b4` | `M1–M3, H1–H3` | `1M, k=500, alpha=1.0, enc=12b4` | ~4–6 min |
| **R9** | C. `k` 拐点 | `run_staged_1M_1000_12b4` | `M1–M3, H1–H3` | `1M, k=1000, alpha=1.0, enc=12b4` | ~6–10 min |
| **R10** | D. 穿盘并发 | `run_staged_1M_100_12b4_i2000_t8_bc64M` | `M1, H1` | `1M, k=100, 2000 Key, 8 线程, BC 64M` | ~1–2 min |
| **R11** | D. 穿盘并发 | `run_staged_1M_10_12b4_i2000_t64_bc64M` | `M1, H1` | `1M, k=10, 2000 Key, 64 线程, BC 64M` | ~1–2 min |
| **R12** | D. 穿盘极限 | `run_staged_10M_100_12b4_a1.2_i2000_t32_bc64M` | `M1, H1` | `10M, k=100, alpha=1.2, 2000 Key, 32 线程, BC 64M` | ~10–15 min |

> 提示：若只想先快速产出 Proposal 必需的主力数据，可优先跑 **`R5`、`R6`、`R7`、`R8`、`R9`、`R10`、`R12`**（7 组）；`R1`–`R4` 用于还原编码演进曲线，`R11` 用于补充高线程 `k=10` 穿盘对照。

---

## 2. 可直接复制执行的命令清单（均在仓库根目录 `/home/kurisu/kvrocks-dev` 下运行）

### A 组：CC 编码与踢出深度演化（R1–R4）

```bash
# R1: 8b 编码 (M1-M6, 1M, k=100)
./topk-simulator/mvp/scripts/topk_bench.sh \
  --cases=M1,M2,M3,M4,M5,M6 --commands=1000000 --warmup=100000 --k=100 --budget=65536 \
  --cc-encoding=8b --cc-maxloop=0 --alpha=1.0 \
  --no-wal-archive --fresh --no-smoke -y \
  && mv topk-simulator/mvp/run_staged topk-simulator/mvp/current-data/R01_1M_k100_8b

# R2: 16b 编码 (M1-M6, 1M, k=100)
./topk-simulator/mvp/scripts/topk_bench.sh \
  --cases=M1,M2,M3,M4,M5,M6 --commands=1000000 --warmup=100000 --k=100 --budget=65536 \
  --cc-encoding=16b --cc-maxloop=0 --alpha=1.0 \
  --no-wal-archive --fresh --no-smoke -y \
  && mv topk-simulator/mvp/run_staged topk-simulator/mvp/current-data/R02_1M_k100_16b

# R3: 16b-narrow 编码 (M1, 1M, k=100)
./topk-simulator/mvp/scripts/topk_bench.sh \
  --cases=M1 --commands=1000000 --warmup=100000 --k=100 --budget=65536 \
  --cc-encoding=16b-narrow --cc-maxloop=0 --alpha=1.0 \
  --no-wal-archive --fresh --no-smoke -y \
  && mv topk-simulator/mvp/run_staged topk-simulator/mvp/current-data/R03_1M_k100_16b-narrow

# R4: 12b4 + maxloop=1 对照 (M1, 1M, k=100)
./topk-simulator/mvp/scripts/topk_bench.sh \
  --cases=M1 --commands=1000000 --warmup=100000 --k=100 --budget=65536 \
  --cc-encoding=12b4 --cc-maxloop=1 --alpha=1.0 \
  --no-wal-archive --fresh --no-smoke -y \
  && mv topk-simulator/mvp/run_staged topk-simulator/mvp/current-data/R04_1M_k100_12b4_ml1
```

---

### B 组：主力 `12b4` 全布局基线 & 分布倾斜度对照（R5–R6）

```bash
# R5: 标准主力全布局 (M1-M6 + H1-H6, 1M, k=100, alpha=1.0)
./topk-simulator/mvp/scripts/topk_bench.sh \
  --cases=M1,M2,M3,M4,M5,M6,H1,H2,H3,H4,H5,H6 --commands=1000000 --warmup=100000 --k=100 --budget=65536 \
  --cc-encoding=12b4 --cc-maxloop=0 --alpha=1.0 \
  --no-wal-archive --fresh --no-smoke -y \
  && mv topk-simulator/mvp/run_staged topk-simulator/mvp/current-data/R05_1M_k100_12b4_a1.0

# R6: 分散热点全布局 (M1-M6 + H1-H6, 1M, k=100, alpha=0.8)
./topk-simulator/mvp/scripts/topk_bench.sh \
  --cases=M1,M2,M3,M4,M5,M6,H1,H2,H3,H4,H5,H6 --commands=1000000 --warmup=100000 --k=100 --budget=65536 \
  --cc-encoding=12b4 --cc-maxloop=0 --alpha=0.8 \
  --no-wal-archive --fresh --no-smoke -y \
  && mv topk-simulator/mvp/run_staged topk-simulator/mvp/current-data/R06_1M_k100_12b4_a0.8
```

---

### C 组：`k` 值拐点扫描（R7–R9）

```bash
# R7: k=10 小榜单全布局 (M1-M6 + H1-H6, 1M, k=10)
./topk-simulator/mvp/scripts/topk_bench.sh \
  --cases=M1,M2,M3,M4,M5,M6,H1,H2,H3,H4,H5,H6 --commands=1000000 --warmup=100000 --k=10 --budget=65536 \
  --cc-encoding=12b4 --cc-maxloop=0 --alpha=1.0 \
  --no-wal-archive --fresh --no-smoke -y \
  && mv topk-simulator/mvp/run_staged topk-simulator/mvp/current-data/R07_1M_k10_12b4

# R8: k=500 临界拐点 (M1-M3 + H1-H3, 1M, k=500)
./topk-simulator/mvp/scripts/topk_bench.sh \
  --cases=M1,M2,M3,H1,H2,H3 --commands=1000000 --warmup=100000 --k=500 --budget=65536 \
  --cc-encoding=12b4 --cc-maxloop=0 --alpha=1.0 \
  --no-wal-archive --fresh --no-smoke -y \
  && mv topk-simulator/mvp/run_staged topk-simulator/mvp/current-data/R08_1M_k500_12b4

# R9: k=1000 超 16 KiByte 拐点 (M1-M3 + H1-H3, 1M, k=1000)
./topk-simulator/mvp/scripts/topk_bench.sh \
  --cases=M1,M2,M3,H1,H2,H3 --commands=1000000 --warmup=100000 --k=1000 --budget=65536 \
  --cc-encoding=12b4 --cc-maxloop=0 --alpha=1.0 \
  --no-wal-archive --fresh --no-smoke -y \
  && mv topk-simulator/mvp/run_staged topk-simulator/mvp/current-data/R09_1M_k1000_12b4
```

---

### D 组：多 Key 穿盘与高并发压力测试（R10–R12）

> 注意：R10–R12 跑完时，顺手把终端打印的 `Throughput (<N> threads): xxx ops/sec` 记下来（或重定向日志保存），方便后续写入 Proposal。

```bash
# R10: 8 线程 / 2000 Key / 1M / k=100 / alpha=1.0 穿盘对比
./topk-simulator/mvp/scripts/topk_bench.sh \
  --cases=M1,H1 --commands=1000000 --warmup=100000 --k=100 --budget=65536 \
  --cc-encoding=12b4 --cc-maxloop=0 --alpha=1.0 \
  --instances=2000 --threads=8 --block-cache-mb=64 --write-buffer-mb=16 \
  --no-wal-archive --fresh --no-smoke -y \
  && mv topk-simulator/mvp/run_staged topk-simulator/mvp/current-data/R10_1M_k100_i2000_t8_bc64M

# R11: 64 线程 / 2000 Key / 1M / k=10 / alpha=1.0 穿盘对比
./topk-simulator/mvp/scripts/topk_bench.sh \
  --cases=M1,H1 --commands=1000000 --warmup=100000 --k=10 --budget=65536 \
  --cc-encoding=12b4 --cc-maxloop=0 --alpha=1.0 \
  --instances=2000 --threads=64 --block-cache-mb=64 --write-buffer-mb=16 \
  --no-wal-archive --fresh --no-smoke -y \
  && mv topk-simulator/mvp/run_staged topk-simulator/mvp/current-data/R11_1M_k10_i2000_t64_bc64M

# R12: 32 线程 / 2000 Key / 10M / k=100 / alpha=1.2 极限穿盘对比
./topk-simulator/mvp/scripts/topk_bench.sh \
  --cases=M1,H1 --commands=10000000 --warmup=100000 --k=100 --budget=65536 \
  --cc-encoding=12b4 --cc-maxloop=0 --alpha=1.2 \
  --instances=2000 --threads=32 --block-cache-mb=64 --write-buffer-mb=16 \
  --no-wal-archive --fresh --no-smoke -y \
  && mv topk-simulator/mvp/run_staged topk-simulator/mvp/current-data/R12_10M_k100_a1.2_i2000_t32_bc64M
```

---

## 3. 跑完后一键批量生成离线 HTML 报告

全部或部分重跑完成后，可用下面这条循环为 `current-data/` 下每个实验目录自动生成对应的离线 HTML/SVG 报告：

```bash
for d in topk-simulator/mvp/current-data/R*; do
  [ -d "$d" ] || continue
  csv=$(find "$d" -maxdepth 1 -name 'results_*.csv' | head -n 1)
  [ -n "$csv" ] && ./topk-simulator/mvp/scripts/topk_bench.sh plot "$csv" -o "$d/report.html"
done
```
