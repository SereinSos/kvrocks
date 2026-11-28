# 第二轮补充验证实验单（5 组对照实验）

状态：已对齐需求，待执行  
前置基线：已完成第一轮 `64 KiByte` 写主导单实例（`alpha = 1.0 / 0.8`）、`k` 拐点（`10 / 100 / 500 / 1000`）及 8/32 线程 2,000 Key 穿盘基线。  
本轮目标：针对 4 个核心审稿质疑 + 读主导跨预算对称性，设计 **5 组控制变量实验（E1–E5）**，为 Apache Kvrocks TopK Proposal 补齐无死角证据链。

---

## 0. 全局固定口径与前置条件

- **统一硬件/引擎基线**：嵌入式 Kvrocks RocksDB（`kvrocks-cuckoo-pr3567/build/topk_sim_bench`），每组独立临时 DB 目录，跑完立即删除（`--keep-db=0`），关闭历史 WAL 归档（`--no-wal-archive`）。
- **固定流参数**：`universe = 100,000`、`seed = 42`、`Zipf alpha = 1.0`（默认）、`CC maxloop = 0`（不循环踢出）、`HK decay = 0.9, depth = 7`。
- **代码前置依赖提醒**：
  - **E1、E2、E5** 可直接用当前已编译的 `topk_sim_bench` 与 `topk_bench.sh` 运行，无需改代码。
  - **E3、E4**（读主导负载）需要在 `bench_main.cc` 与 `scripts/topk_bench.sh` 暴露 `--workload=read-heavy`（将 `WorkloadConfig` 切为 `ADD 10% / QUERY 40% / COUNT 40% / LIST 10%`），待你授权改代码并编译后执行。

---

## 1. 5 组实验总览矩阵

| 组号 | 实验主题 | 核心验证问题 | 对比 Case | 负载类型 | 预算档位（Byte） | 命令量 / 预热 | 并发与实例 |
|---|---|---|---|---|---|---:|---|
| **E1** | `Bucket-Blob` vs 编码归因复核 | `M7` 写放大究竟源于 Blob 布局本身，还是 `8b`/`16b` 编码？ | `M1, M7` × `{8b, 16b, 12b4}` | 写主导 (90/5/4/1) | `65536` (64 KiByte) | `200K / 20K` | `1 Key, 1 线程` |
| **E2** | 写主导 × Redis/Dragonfly 规格对齐 | 在 Redis/Dragonfly 典型生产预算区间内，CC 优势是否稳定？ | `M1, H1` | 写主导 (90/5/4/1) | `16384`, `65536`(复用), `131072` | `1M / 100K` | `1 Key, 1 线程` |
| **E3** | 读主导 × 布局对照（64 KiByte） | 读重场景下 `M1` vs `H1` 及 `Heap-Blob` vs `Heap-Slot+Index` 格局是否反转？ | `M1, M2, M3, H1, H3` | 读主导 (10/40/40/10) | `65536` (64 KiByte) | `1M / 100K` | `1 Key, 1 线程` |
| **E4** | 读主导 × Redis/Dragonfly 规格对齐 | 读主导下跨 Redis/Dragonfly 典型预算档位，CC 读放大与延迟优势是否稳定？ | `M1, H1` | 读主导 (10/40/40/10) | `16384`, `65536`(复用 E3), `131072` | `1M / 100K` | `1 Key, 1 线程` |
| **E5** | 极小规格（RedisBloom 默认）× 大流量 | `d=7, w=8`（448 Byte）及等预算 512 Byte 在 1M 大流下精度与写放大谁胜？ | `M1, H1` | 写主导 (90/5/4/1) | `448`, `512` | `1M / 100K` | `1 Key, 1 线程` |

---

## 2. 各组详细配置参数与执行命令

### E1：`Bucket-Blob` 与编码方式（`8b` / `16b` / `12b4`）控制变量复核

- **实验假设**：
  - 写放大锅在 `Bucket-Blob` 布局（无论哪种编码，整块 64 KiByte 每次 `ADD` 重写都会导致约 10–12 GiByte 写入，为 `M1` 的 35× 以上）；
  - 编码方式只决定精度与溢出行为（`12b4` 在 `M1` 与 `M7` 下均应保持 `Recall = 1.0000`，而 `8b` / `16b` 出现明显 `ARE` 劣化）。
- **固定参数**：`k = 100`、`budget = 65536`、`commands = 200,000`、`warmup = 20,000`、`alpha = 1.0`（200K 规模下 `M7` 写入约 11 GiByte，耗时可控且不撑爆磁盘）。
- **几何换算核对**：
  - `8b`（8 Byte/Bucket）：`w = 4096`（`2 × 4096 × 8 = 65,536 Byte`）
  - `16b` / `12b4`（16 Byte/Bucket）：`w = 2048`（`2 × 2048 × 16 = 65,536 Byte`）
- **执行命令（3 条，依次跑完后分别归档）**：
  ```bash
  # E1-a: 8b 编码 (M1 vs M7)
  ./topk-simulator/mvp/scripts/topk_bench.sh \
    --cases=M1,M7 --commands=200000 --warmup=20000 --k=100 --budget=65536 \
    --cc-encoding=8b --cc-maxloop=0 --alpha=1.0 \
    --no-wal-archive --fresh --no-smoke -y

  # E1-b: 16b 编码 (M1 vs M7)
  ./topk-simulator/mvp/scripts/topk_bench.sh \
    --cases=M1,M7 --commands=200000 --warmup=20000 --k=100 --budget=65536 \
    --cc-encoding=16b --cc-maxloop=0 --alpha=1.0 \
    --no-wal-archive --fresh --no-smoke -y

  # E1-c: 12b4 编码 (M1 vs M7)
  ./topk-simulator/mvp/scripts/topk_bench.sh \
    --cases=M1,M7 --commands=200000 --warmup=20000 --k=100 --budget=65536 \
    --cc-encoding=12b4 --cc-maxloop=0 --alpha=1.0 \
    --no-wal-archive --fresh --no-smoke -y
  ```
- **观测指标**：对比 3×2 矩阵的 `WriteBytes`、`P50/P99`、`Recall`、`ARE`，用一张表彻底坐实“布局管写放大、编码管精度”。

---

### E2：写主导 × Redis / Dragonfly 生产实例预算对齐梯度实验

- **为什么选这 3 个档位（与 RedisBloom / Dragonfly 对齐依据）**：
  - RedisBloom 与 Dragonfly 的 HeavyKeeper 生产常见规格集中在 `depth = 7, width = 250 ~ 2000`（计数表约 `14 KiByte ~ 112 KiByte`），单 Key 加榜单总占用约 `17 KiByte ~ 120 KiByte`：
    - **16 KiByte（轻量档）**：HK `depth=7, width=292`（`16,352 Byte`）；CC `12b4` `w=512`（`16,384 Byte`）。
    - **64 KiByte（标准档，已有可直接复用）**：HK `depth=7, width=1170`（`65,520 Byte`）；CC `12b4` `w=2048`（`65,536 Byte`）。
    - **128 KiByte（高精档）**：HK `depth=7, width=2340`（`131,040 Byte`）；CC `12b4` `w=4096`（`131,072 Byte`）。
- **固定参数**：`k = 100`、`commands = 1,000,000`、`warmup = 100,000`、`alpha = 1.0`、`cc-encoding = 12b4`、`workload = write-heavy (90/5/4/1)`。
- **执行命令（只需补跑 16 KiByte 与 128 KiByte 两档；64 KiByte 复用已有数据）**：
  ```bash
  # E2-a: 16 KiByte 轻量档 (写主导)
  ./topk-simulator/mvp/scripts/topk_bench.sh \
    --cases=M1,H1 --commands=1000000 --warmup=100000 --k=100 --budget=16384 \
    --cc-encoding=12b4 --cc-maxloop=0 --alpha=1.0 \
    --no-wal-archive --fresh --no-smoke -y

  # E2-b: 128 KiByte 高精档 (写主导)
  ./topk-simulator/mvp/scripts/topk_bench.sh \
    --cases=M1,H1 --commands=1000000 --warmup=100000 --k=100 --budget=131072 \
    --cc-encoding=12b4 --cc-maxloop=0 --alpha=1.0 \
    --no-wal-archive --fresh --no-smoke -y
  ```
- **观测指标**：各预算档位下 `M1` vs `H1` 的 `WriteBytes`、`P50/P99`、`Recall`、`ARE`，证明在 Redis/Dragonfly 典型生产区间（16K–128K）内，64 KiByte 处于精度与成本的甜点区，且 `M1` 全区间胜出。

---

### E3：读主导（Read-Heavy）× 存储布局横向对照（64 KiByte）

- **实验目的**：补齐 Proposal 中缺失的“读占主导”业务画像（如排行榜展示、热词校验高频调用 `QUERY` / `COUNT` / `LIST`）。
- **负载比例**：`ADD 10% / QUERY 40% / COUNT 40% / LIST 10%`（写 10%、读 90%）。
  - 说明：预热阶段（`100K`）仍需保证足够 `ADD` 建立真实热点分布，或沿用 `ZipfCommandStream` 预热；建议在 `read-heavy` 模式下保持 `warmup = 200,000`（约 20K 次有效 `ADD` 使榜单充分填满稳定后再测量 `1M` 主流）。
- **对比 Case**：`M1, M2, M3, H1, H3`（`M1/H1` 看 `Heap-Blob` 读重表现，`M2/M3/H3` 验证读主导下 `Heap-Slot + Index` 能否凭借 O(1) `QUERY` 缩短与 `Heap-Blob` 的差距，以及 `COUNT` 阶段 CC 查 2 桶 vs HK 查 7 桶的读放大差异）。
- **执行命令（需先补 `--workload=read-heavy` 参数后执行）**：
  ```bash
  # E3: 64 KiByte 标准档 (读主导 10/40/40/10)
  ./topk-simulator/mvp/scripts/topk_bench.sh \
    --cases=M1,M2,M3,H1,H3 --commands=1000000 --warmup=200000 --k=100 --budget=65536 \
    --cc-encoding=12b4 --cc-maxloop=0 --alpha=1.0 --workload=read-heavy \
    --no-wal-archive --fresh --no-smoke -y
  ```
- **观测指标**：`Gets`、`MGetKeys`（重点看 `COUNT` 40% 下 CC 2 桶 vs HK 7 桶的读放大）、`WriteBytes`、`P50/P99`、`Recall`、`ARE`。

---

### E4：读主导（Read-Heavy）× Redis / Dragonfly 生产实例预算对齐梯度实验

- **实验目的**：与 E2 形成严格对称的 **“写主导 / 读主导 × 16 KiByte / 64 KiByte / 128 KiByte”** 完整二维矩阵，消除“读重场景下换了规格结论会不会变”的质疑。
- **预算档位**：与 E2 完全一致——`16384 Byte`（16 KiByte）、`65536 Byte`（复用 E3 的 `M1, H1`）、`131072 Byte`（128 KiByte）。
- **执行命令（需先补 `--workload=read-heavy` 参数后执行）**：
  ```bash
  # E4-a: 16 KiByte 轻量档 (读主导)
  ./topk-simulator/mvp/scripts/topk_bench.sh \
    --cases=M1,H1 --commands=1000000 --warmup=200000 --k=100 --budget=16384 \
    --cc-encoding=12b4 --cc-maxloop=0 --alpha=1.0 --workload=read-heavy \
    --no-wal-archive --fresh --no-smoke -y

  # E4-b: 128 KiByte 高精档 (读主导)
  ./topk-simulator/mvp/scripts/topk_bench.sh \
    --cases=M1,H1 --commands=1000000 --warmup=200000 --k=100 --budget=131072 \
    --cc-encoding=12b4 --cc-maxloop=0 --alpha=1.0 --workload=read-heavy \
    --no-wal-archive --fresh --no-smoke -y
  ```
- **观测指标**：对比 E2 与 E4，检查读主导下 `M1` 相对 `H1` 的 `MGetKeys` 与 `P50/P99` 加速比在不同内存预算下是否稳定保持。

---

### E5：极小规格（RedisBloom 默认 `d=7, w=8`）× 大流量极限验证

- **实验目的**：正面回应“RedisBloom 默认参数 `width = 8, depth = 7`（448 Byte）在大数据流下表现如何”，验证双方精度崩塌程度与写放大胜负。
- **双预算对照设计**（兼顾“严格对齐 RedisBloom 默认”与“严格等字节公平”）：
  - **E5-a（`budget = 448 Byte`）**：严格复现 RedisBloom 默认 HK `depth = 7, width = 8`（`448 Byte`）；CC `12b4` 向下取 2 的幂为 `w = 8`（`256 Byte`）。
  - **E5-b（`budget = 512 Byte`）**：严格等字节满 1 页——HK `depth = 7, width = 9`（`504 Byte`）；CC `12b4` `w = 16`（`512 Byte`）。
- **固定参数**：`commands = 1,000,000`、`warmup = 100,000`、`universe = 100,000`、`k = 10`（与 RedisBloom 极小规格常用小 `k` 匹配；若想更极端，也可附加一组 `k = 100`）、`alpha = 1.0`。
- **执行命令**：
  ```bash
  # E5-a: 448 Byte (严格对齐 RedisBloom 默认 d=7, w=8)
  ./topk-simulator/mvp/scripts/topk_bench.sh \
    --cases=M1,H1 --commands=1000000 --warmup=100000 --k=10 --budget=448 \
    --cc-encoding=12b4 --cc-maxloop=0 --alpha=1.0 \
    --no-wal-archive --fresh --no-smoke -y

  # E5-b: 512 Byte (严格等字节对照)
  ./topk-simulator/mvp/scripts/topk_bench.sh \
    --cases=M1,H1 --commands=1000000 --warmup=100000 --k=10 --budget=512 \
    --cc-encoding=12b4 --cc-maxloop=0 --alpha=1.0 \
    --no-wal-archive --fresh --no-smoke -y
  ```
- **观测指标**：`Recall`、`ARE`、`Puts`、`WriteBytes`、`P50/P99`；验证极小规格退化为单页后，CC 与 HK 在“写放大 + 精度抗崩塌”上的真实表现。

---

## 3. 推荐执行顺序与归档目录约定

1. **先跑零代码改动的 3 组**：`E1` → `E2` → `E5`（全部可直接跑）。
2. **授权补齐 `--workload=read-heavy` 参数并编译后**，再跑 `E3` → `E4`。
3. **归档目录建议**（每跑完一条命令后，将 `run_staged/` 移至 `current-data/` 下明确命名，防止同 `k` 同 `commands` 覆盖）：
   - `current-data/E1_blob_vs_enc_{8b,16b,12b4}/`
   - `current-data/E2_write_budget_{16K,128K}/`
   - `current-data/E3_read_layout_64K/`
   - `current-data/E4_read_budget_{16K,128K}/`
   - `current-data/E5_tiny_budget_{448B,512B}/`
