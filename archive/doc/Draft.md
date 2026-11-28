# +0
发现了一些明显有问题的组合以及错误的实验路径（proposal中将不出现这些组合）：
## 路径
貌似开了主从复制（这点说明一下，到时候重测一下。或者问问AI看types需不需要做这个）
 `kvrocks.conf` 默认为主从复制保留了 `archive/*.log` 历史 WAL
## 明显应该被筛掉的组合
M7 (Bucket-Blob + Heap-Blob) 不排除是数据量太大（1M太大）导致的？
M8
M9
H7
H8
H9

几乎都是Blob存储产生了问题。这点需要详细说明：当前的X-Blob和mapleFU的Blob预想是否有明显差别

现在的脚本 run_staged_bench.sh只要支持跳过，就没那么多麻烦事了

# +1
### 3.2 `.sst` 文件涨到 3–4 个后合成 1 个的原因与对成本模型的影响

- **触发机制**：`kvrocks.conf` 第 841 行配置 `rocksdb.write_buffer_size 64`（每写满 64 MiB MemTable 就 flush 出 1 个 L0 `.sst`），第 1034 行配置 `rocksdb.level0_file_num_compaction_trigger 4`。当 L0 `.sst` 数量达到 **4** 时，RocksDB 触发一次 L0 → L1 compaction，将 4 个文件合并为 1 个新 `.sst` 并删除旧文件。由于 Top-K 有效 key 很少（例如 `H4` 只有 33 个 key、总有效数据 64 KiB），4 个 L0 文件里全是同批 key 的重复覆盖，合并后旧版本被丢弃，磁盘文件数与体积随之缩回 1 个小文件。
- **对成本模型的影响**：
  - **不影响逻辑 KV 成本（`KVStats`）**：`Get`、`MultiGet`、`Put`、`Delete`、`write_bytes` 只取决于算法和存储布局。
  - **影响真实存储成本（`StorageMetrics`）**：trigger 越小，compaction 越频繁，后台 CPU 和 I/O 争抢越重，会抬高 P99 延迟；trigger 越大，L0 文件堆积越多，未命中缓存的读请求需查更多 L0 文件。所有对比方案共用同一份 `kvrocks.conf` 时，横向对比保持公平。

### 3.3 插入耗时少是否代表更优，以及成本模型对插入与查询的处理

- **结论**：插入耗时少不能单独作为更优的依据，可能掩盖三类代价：
  1. **后台写放大被推迟**：RocksDB 的 `Put` 多数仅写 WAL 与内存 MemTable，前台延迟差距小，但写放大会在落盘和 compaction 阶段暴露。例如 `M1` 与 `M4` 的 P50 只差 `2.4 us`（`13.32 us` vs `15.73 us`），而 `M4` 的 `write_bytes` 是 `M1` 的 `1.86` 倍（`2.96 GB` vs `1.59 GB`）。
  2. **读写权衡**：`Heap-Blob` 使 `LIST` 只需 1 次 `Get`，但每次堆更新需重写整块 Blob；`Heap-Slot` 写入字节小，但 `Get` 次数是 `Heap-Blob` 的 50–80 倍。
  3. **精度约束**：若低延迟伴随精度失效（如 `H3` P50 为 `21.57 us` 但 `recall = 0`），低延迟无效。
- **当前成本模型**（出处：`topk-simulator/mvp/README.md`、`topk-simulator/mvp/common/trace_runner.h`）：
  - 同时评估 3 类指标：逻辑 KV 成本（`KVStats`）、真实存储成本（`StorageMetrics`）和算法精度（`AccuracyMetrics`）。
  - 当前默认负载 `WorkloadConfig` 为写重混合流：`ADD` 占 **90%**、`QUERY` 占 **5%**、`COUNT` 占 **4%**、`LIST` 占 **1%**。当前综合 P50/P99 主要受写入主导；若 proposal 需要覆盖读重场景，需在 `WorkloadConfig` 中提高查询占比或按命令类型拆分延迟。

### 3.4 `.sst` 变动频率与写放大的关系

- **结论**：`.sst` 变动越快，说明相同业务数据产生的写放大越重。
- **依据**：所有方案执行相同的业务命令流，且 `rocksdb.write_buffer_size` 固定为 64 MiB。`.sst` 生成和“4 合 1”伸缩频率越高，说明 MemTable 被填满得越快，即单条业务命令产生的 KV 逻辑写入字节越多。
- **实测印证**：同样执行 100 万条命令，`M2` 写入 `0.62 GB`（约填满 MemTable 10 次），`M4` 写入 `2.96 GB`（约 46 次），`H4` 写入 `10.79 GB`（约 168 次，对应 `H4/rocksdb_stats.txt` 中 44 次 compaction），`M7` 写入 `53.6 GB`（约 830 次）。

# +2 

## 1
 从你本项目的评估指标来看：我认为KVRocks作为中间层，重要性：逻辑成本 >= 算法精度（我看精度都在90%以上） > 存储成本

**解答**：`逻辑成本 >= 算法精度 > 存储成本` 符合 Kvrocks 作为存储中间层的定位，但在正式评估模型中需要补充两条边界，建议表述为：**算法精度作底线门槛 → 逻辑 KV 成本作主优化目标 → 真实存储成本作权重校准与验证**。

1. **算法精度是硬约束（门槛），过线后才让位于逻辑成本**：
   - 当各方案均满足 `recall >= 0.95` 且 `ARE` 处于可接受范围时，不值得为 `0.98 → 0.99` 的精度提升付出数倍 KV 写入，此时逻辑成本优先级更高。
   - 但精度一旦失守，低成本失去意义。例如本批数据中 `H3` 的 P50 延迟仅 `21.574 us`，但 `recall = 0`；CC 组 `M1`/`M4` 的 `recall = 0.95`，但 `ARE` 达到 `291.69`，说明频次估计值存在严重失真。
2. **逻辑成本是“因”，存储成本是“果”，但存储成本负责标定不同逻辑操作的真实权重**：
   - 逻辑成本（`gets`、`mget_keys`、`puts`、`write_bytes`）与硬件环境无关，可复现且易于理论建模，适合作为 proposal 的主评估维度。
   - 仅看逻辑成本无法直接换算“1 次 `Get` 等价于多少字节 `Put`”。例如 `M1` 与 `M2` 相比：`M2` 的 `write_bytes` 仅为 `M1` 的 `38.7%`（`0.57 GiB` vs `1.48 GiB`），但 `gets` 是 `M1` 的 `67.4` 倍（`66,834,619` vs `991,945`），最终在 RocksDB 上 `M2` 的 P50 延迟是 `M1` 的 `8.1` 倍（`108.162 us` vs `13.317 us`）。存储成本的作用正是验证这些逻辑开销在 RocksDB 上的真实换算关系与后台放大效应。

## 2
我看到你说ARC越低越好，但是CC组合这边ARC直接到300去了，这是什么？它ARC那么高，presision却能维持得住，这是怎么回事？

**解答**：说明：CSV 与代码中的指标名称为 **`ARE`**（Average Relative Error，平均相对误差），不是 `ARC`。

`precision` 只看“榜单里有多少元素属于真实 Top-K”，不看估计频次准不准；`ARE` 对榜单全部 100 个元素的相对误差取算术平均，极少数低频误报元素一旦继承了高频元素的计数值，就会把整体均值拉高到数百。

1. **计算公式**（出处：`topk-simulator/mvp/common/trace_runner.h` 第 230–245 行）：
   - `precision = 命中真实 Top-K 的个数 / 上报榜单长度`（本批榜单长度为 `100`）。
   - `ARE = (1 / 100) * sum(|est - truth| / truth)`，遍历上报榜单中的全部 100 个元素（不限于命中元素）。
2. **数值放大机制**：
   - 假设榜单中有 95–98 个元素是真实热 key（`precision = 0.95–0.98`），其余 2–5 个是真实频次极低（例如 `truth = 1`）的冷 key。
   - 若冷 key 在 Cuckoo Counter 的短指纹桶内与一个热 key（计数约 `10,000`）发生指纹碰撞，冷 key 会直接读到或继承约 `10,000` 的估计频次并进入堆中。
   - 仅 1 个这样的冷 key 就会产生 `|10000 - 1| / 1 ≈ 10000` 的相对误差；除以 100 后，单条误报就会让总 `ARE` 暴涨 `+100`。
3. **本批实测印证**：
   - `M1`/`M4`：`precision = 0.95`（5 个误报），`ARE = 291.69`。
   - `M2`/`M5`：`precision = 0.98`（2 个误报），`ARE = 140.89`。
   - `M6`：`precision = 0.99`（仅 1 个误报），`ARE` 骤降到 `9.32`。
   - 对比 `H1`/`H4`（HK）：`precision = 1.00`（0 误报），且 HK 采用 7 层桶与指数衰减（`b = 1.08`），冷 key 极难继承热 key 计数，因此 `ARE` 仅为 `0.000506`。

## 3
gets,  mget_calls, mget_keys 这三个指标有无数学关系？实验数据符合吗？puts-write_bytes呢？

**解答**：

1. **`mget_calls` 与 `mget_keys`**：存在明确比例关系 `mget_keys <= d * mget_calls`（`d` 为桶数组行数，同一命令内多行落到同一页时去重，因此略小于或等于 `d`），实验数据完全符合：
   - `M1`–`M6`（CC，`d = 2`）：`1,692,198 / 846,099 = 2.0000`；其中 `846,099 / 900,001 ≈ 0.94`，对应 `ADD`（90%）+ `COUNT`（4%）。
   - `H1`–`H3`（HK，`depth = 7`，512 B 页）：`5,812,022 / 830,613 = 6.9973`。
   - `H4`–`H6`（HK，`depth = 7`，2048 B 页）：`5,768,261 / 830,613 = 6.9446`（页更大，跨行落到同一页的去重概率略高于 512 B 页）。
2. **`gets` 与 `mget_*`**：二者**没有固定数学等式**，分别对应不同结构的读路径：
   - `mget_calls` / `mget_keys` 统计 **Bucket（桶数组）** 的批量读取；`gets` 统计 **Heap（Top-K 堆）** 与二级索引的单键读取。
   - 同为 CC 组，`M1`、`M2`、`M3` 的 `mget_calls` 和 `mget_keys` 完全相同（`846,099` / `1,692,198`），但 `gets` 因 Heap 布局不同相差 `67` 倍（`Heap-Blob` `991,945` vs `Heap-Slot + Scan` `66,834,619`）。
3. **`puts` 与 `write_bytes`**：依据 `topk-simulator/mvp/common/kv_adapter.h`（第 278、436 行），每次 `Put` 累加 `key_len + value_len + 77 B`，每次 `Delete` 累加 `key_len + 77 B`。当 `deletes` 占比极小时满足 `write_bytes ≈ puts * (平均 key_len + 平均 value_len + 77 B)`。实测 `write_bytes / puts` 完全符合布局尺寸：
   - `M2`（`Bucket-Page{512}` + `Heap-Slot`）：`500.5 B/put`
   - `M1`（`Bucket-Page{512}` + `Heap-Blob`）：`1,292.7 B/put`
   - `M5`（`Bucket-Page{2048}` + `Heap-Slot`）：`1,614.1 B/put`
   - `M4`（`Bucket-Page{2048}` + `Heap-Blob`）：`2,409.4 B/put`
   - `H1`（`Bucket-Page{512}` + `Heap-Blob`）：`773.6 B/put`
   - `H4`（`Bucket-Page{2048}` + `Heap-Blob`）：`2,201.3 B/put`

# +3

## 1
所以我理解为ARE这个指标对误报非常敏感，我们需要在误报 和 逻辑读写成本 上做个取舍：目前ARE高的仍然可以考虑是这样的对吧
你提到了HK使用七层桶计数，我个人认为，CC如果开max-loop或许也能把ARC降下来（仅做纸面推演）

**解答**：

1. **关于 `ARE` 高的方案是否仍可考虑**：
   - **可以，但需先剔除实验 bug 干扰**。本批 RocksDB 实测中 CC 组 `ARE = 140–380` 有一部分受到 `SubKeyFilter` 静默清数据的污染（见下题根因），修复重测前不应直接淘汰 CC。
   - 从指标性质看，你的判断正确：`ARE` 对低频误报极度敏感（只要有 1 个真实频次为 `1` 的冷 key 撞上高位计数，就能把 100 项均值拉高约 `+100`）。如果目标场景更看重榜单命中（`Recall / Precision`）与写入成本，逻辑读写成本明显更低的方案仍在候选范围内；proposal 中宜补充 **中位相对误差（Median RE）** 或拆分“命中元素 ARE / 误报元素数”，避免单个极端冷 key 掩盖整体表现。
2. **关于 CC 开启 `maxloop` 的纸面推演**：
   - **能降一部分误差，但治不了指纹碰撞，且会拉高尾延迟**。
   - 依据 `topk-simulator/mvp/cc/cuckoo_counter.h`（第 518–565 行）：`maxloop = 0` 时，备用桶满后直接覆盖最小条目并取 `min(cur.count, victim.count)`，会丢失中高频计数；开启 `maxloop > 0` 可把被挤出的条目继续踢往下一跳备用桶，减少“桶满覆盖”导致的误差。
   - 但 CC 单条目指纹只有 **8 bit**（256 种取值），冷 key 与热 key 发生 8-bit 指纹碰撞时会直接命中同一条目并继承计数，**根本不会进入 `Kickout`**，因此 `maxloop` 无法消除碰撞带来的误报。
   - 代价：每多 1 轮 kickout 会额外增加 1 次无法预先 `MultiGet` 的随机页读与 1 次页写，推高 P99 延迟和写入字节。

## 2
一个反常：H3 和 H6区别只是Bucket-Page上，Page的大小差别，但是同样是Index，H6的Del数为0，而H3是有数的，这如何解释

**解答**：**已定位根因——不是 HK 算法或 `Heap-Slot + Index` 逻辑本身的问题，而是 Kvrocks 的 `SubKeyFilter` 在 compaction 时把所有 subkey 当成“无主孤儿 key”删掉了。**

1. **交叉验证**：用同一套代码的内存版（`topk-simulator/mvp/build/topk_sim_bench`，30,000 条命令）实测 `H1`–`H6`，6 组结果的 `Recall` 全部一致为 `0.9900`、`ARE` 全部一致为 `0.0084`，说明 `Heap-Slot + Index` 在正常 KV 持久化下没有逻辑错误。
2. **RocksDB 模式下真正的事故链**：
   - `ExecuteTopK`（`topk-simulator/mvp/common/execute_topk.h` 第 99–101 行）把 `RESERVE` 做成了空 stub，**没有向 Kvrocks 的 `metadata` 列族写入 `"topk_sim_key"` 的元数据**。
   - `KvrocksKV`（`topk-simulator/mvp/common/kv_adapter.h` 第 217 行）把所有 TopK subkey 写入 `PrimarySubkey` 列族。
   - 当写入触发 L0 compaction 时，Kvrocks 注册的 `SubKeyFilter::Filter`（`kvrocks-cuckoo-pr3567/src/storage/compact_filter.cc` 第 189–191 行）查不到 `"topk_sim_key"` 的 metadata，返回 `true`，**直接删除本次 compaction 中的全部 subkey**（`H4/rocksdb_stats.txt` 实证：`rocksdb.compaction.key.drop.user COUNT : 1452`，`rocksdb.compact.write.bytes COUNT : 0`）。
   - `Heap-Slot` 与 `Index` 更新频率低于热桶页；一旦较旧的 `Heap-Slot` 在 compaction 中被 `SubKeyFilter` 清掉而对应的 `Index` 仍在 MemTable 中（或根槽 0 被清掉），`HeavyKeeper::IncrBy` 立即返回 `Status::Corruption("indexed heap slot mismatch" / "full heap has empty root slot")`（`topk-simulator/mvp/hk/heavy_keeper.h` 第 280、323 行）。
   - `ExecuteTopK` 遇到非 OK 状态会提前返回，跳过 `FlushTo` 与 `kv.Write`；而 `trace_runner.h` 第 361 行用 `(void)s;` 吞掉了错误，导致后续大量 `ADD` 静默失败、不再写入。
3. **为什么 `H6` 的 `deletes = 0` 而 `H3` 的 `deletes = 55`**：
   - `H6` 采用 `Bucket-Page{2048}`，单次页写是 `H3`（`Bucket-Page{512}`）的 **4 倍**，因此 `H6` 填满 64 MiB MemTable 并触发首次 L0 compaction 的时间点比 `H3` **早约 4 倍**。
   - `H6` 过早触发 compaction 后，堆与索引很快失步并进入静默报错循环，总 `puts` 卡在 `73,869`，**还没来得及完成堆满后的淘汰（`DeleteIndex`）就停写了**，因此 `deletes = 0`（`recall = 0.02`）。
   - `H3` 写满 MemTable 更慢，在首次 compaction 破坏堆之前正常运行了更长时间，完成了 `1,381,003` 次 `Put` 和 `55` 次淘汰删索引（`deletes = 55`），随后同样被 compaction 清空根槽，最终 `LIST` 读不到数据（`recall = 0`）。
4. **顺带解释了此前 3 个异常**：
   - 所有 12 组 `compaction_write_bytes = 0`（因为全被 `SubKeyFilter` 过滤丢弃，L1 输出 0 字节）。
   - 此前 `.sst` “4 合 1 瞬间消失”。
   - `M1`–`M6` 同算法不同布局下 `Recall` 不一致（`0.95` / `0.98` / `0.97` / `0.99`），本质也是不同写入速率导致 compaction 清数据的时间点不同。
5. **修复方向**：在 `IsolatedStorageSession` 或 `KvrocksKV` 初始化时，向 `metadata` 列族写入一条 `"topk_sim_key"` 的合法 `Metadata`（`version = 1`、`expire = 0`），并在 `trace_runner.h` 中检查 `ExecuteTopK` 返回状态，不再静默丢弃错误。

## 3
综合以上，你认为maintainer可能会考虑选哪个？设想三个maintainer从不同的角度来考虑，他们最可能达成的维度共识是？Candidate是？

**解答**：

### 三位 Maintainer 的视角推演

1. **Maintainer A（RocksDB 存储引擎 / 性能视角）**：
   - 关注写放大（`write_bytes`）、Compaction 压力与 P99 尾延迟。
   - 明确否决 `Bucket-Blob`（64 KiB 下单组写放大 50+ GiB）和 `Heap-Slot + Scan`（`gets` 达 6700–7500 万次，P50 超 100 us）。
   - 偏好 **`Bucket-Page{512}` + `Heap-Blob`**（`M1` 或 `H1`）；在大写流量下更看重 `M1`（`puts` 为 `H1` 的 1/4，`write_bytes` 为 `H1` 的 42%）。
2. **Maintainer B（Redis 兼容 / 精度与用户心智视角）**：
   - 关注与 RedisBloom `TOPK.*` 的语义对齐（RedisBloom 基于 HeavyKeeper，参数为 `k / width / depth / decay`），以及 `TOPK.COUNT` 的频次准确性。
   - 偏向 **HeavyKeeper（`H1` / `H3`）**：精度稳定（`Recall = 1.0`、`ARE ≈ 0.0005`），且无对外 API 语义落差；若采用 CC，必须先在修复 `SubKeyFilter` 后验证 `ARE` 可控。
3. **Maintainer C（Kvrocks 架构复用 / 可维护性视角）**：
   - 关注代码复用（复用 PR #3567 Cuckoo Filter 的 `CuckooPageCache` 分页抽象与 `Metadata` 生命周期）与实现复杂度。
   - 倾向 **`Bucket-Page`**（与现有分页模型一致）+ **`Heap-Blob`**（单 key 原子更新，免去二级索引一致性维护，前提是 `k` 较小、Blob 远小于 16 KiB `block_size`）。

### 最可能达成的维度共识

1. **先修前置 bug 再拍板**：必须先补齐 `metadata` CF 写入以修复 `SubKeyFilter` 误删，重跑干净数据后做最终选型。
2. **布局共识**：淘汰 `Bucket-Blob` 与 `Heap-Slot + Scan`；Bucket 统一采用 **`Bucket-Page`**（优先 `512 B` 页）；小 `k`（如 `k <= 100`）用 **`Heap-Blob`**，仅在超大 `k` 导致 Blob 接近 16 KiB 时才引入 `Heap-Slot + Index`。
3. **指标决策顺序共识**：算法精度先过门槛（`Recall` 达标且 `ARE` 无异常失真）→ 逻辑 KV 成本（`write_bytes`、`puts`、`gets`）作主优化目标 → 真实 RocksDB P50/P99 与 compaction 写放大作最终验证。

### 最可能的 Candidate

- **主候选 1（稳妥 / 兼容优先）：`H1`（HK + `Bucket-Page{512}` + `Heap-Blob`）** — 精度最高、与 RedisBloom 语义完全一致、实现简单无索引维护风险；代价是写入量高于 CC。
- **主候选 2（性能 / 写放大优先）：`M1`（CC + `Bucket-Page{512}` + `Heap-Blob`）** — `puts` 与 `write_bytes` 最低、P50/P99 最低、可高度复用 Cuckoo 组件；能否胜出取决于修复 `SubKeyFilter` 重测后的真实 `ARE` 表现。
- **大 `k` 扩展候选：`H3`（HK + `Bucket-Page{512}` + `Heap-Slot + Index`）** — 内存版验证精度与 `H1` 一致，修复 `SubKeyFilter` 重测后可作为大 `k` 场景的补充方案。


# +4（先2后1）
## 1
别了，你说RESERVE没有向metadata列族写，这是绝对不行的，这属于runtime逻辑错误。所以现有的数据全部作废——我是这样理解的。
你能改的话直接改掉，我亲自验收完启动后台编译

**解答与修改记录**：同意，现有那批 RocksDB 实测数据应全部作废，修完重测后再采用。已完成 3 处 C++ 修改（未编译，待验收后由你启动编译）：

1. `topk-simulator/mvp/common/kv_adapter.h`：
   - 在 `KVBackend` concept 与两版 `KvrocksKV` 中新增 `ReserveMetadata()`。
   - RocksDB 模式下，向 `ColumnFamilyID::Metadata` 写入 `ns_key_` 对应的 `Metadata(kRedisCuckooFilter, false)`（`expire = 0`、`version = version_`、`size = 1`），满足 `SubKeyFilter::IsMetadataExpired` 的存活条件。
   - 内存模式下 `ReserveMetadata()` 返回 `Status::OK()`。
2. `topk-simulator/mvp/common/execute_topk.h`：
   - `CommandType::kReserve` 分支改为调用 `kv.ReserveMetadata()`，不再是空 stub。
3. `topk-simulator/mvp/common/trace_runner.h`：
   - 移除 `(void)s;`，当 `ExecuteTopK` 返回非 OK 状态时立即抛出 `std::runtime_error`（携带 `case_id`、`cmd_idx` 与错误详情），防止运行时错误被静默吞掉。

## 2
我评价你说的subkey filter那个也是因为metadata导致的对吧。

**解答**：**是的，完全是由缺失 `metadata` 导致的。**

- 依据 `kvrocks-cuckoo-pr3567/src/storage/compact_filter.cc`（第 189–191 行与第 130–140 行）：
  - Kvrocks 在 `PrimarySubkey` 列族注册了 `SubKeyFilter`，用来在后台 compaction 时回收“已删除、已过期或旧 version”的 subkey。
  - `SubKeyFilter::Filter` 会拿 subkey 对应的 `ns_key` 去 `ColumnFamilyID::Metadata` 查 `Metadata`；只要查不到（`Status::NotFound`），就返回 `true` 删掉该 subkey。
  - 即使查到了，还要检查 `IsMetadataExpired`（第 137–139 行）：不能是 SingleKV 类型、不能过期、且 `ikey.GetVersion() == metadata.version`。
- 只要 `RESERVE` 正常写入与 subkey `version` 一致的持久化 `Metadata`，`SubKeyFilter` 就会判定所有 subkey 存活并原样保留，compaction 也会恢复正常的 L0 → L1 合并行为。


# +5
## 1
我要求你写出H1-H6  M1-M6 的：item计数层  item存储层 相关的设施 的  segment layout成一份markdown（用ASCII格式，像以下这种）
Metadata 列族：
```
              +------+--------+---------+------+-----------+-----------+---------------+-------------+----------------+-------------------+-----------+
              | type | expire | version | size | n_filters | expansion | base_capacity | bucket_size | max_iterations | num_deleted_items | page_size |
ns_key =>     +------+--------+---------+------+-----------+-----------+---------------+-------------+----------------+-------------------+-----------+
              | 1B   | 8B     | 8B      | 8B   | 2B        | 2B        | 8B            | 1B          | 2B             | 8B                | 4B        |
              +------+--------+---------+------+-----------+-----------+---------------+-------------+----------------+-------------------+-----------+
```

并要求在源码的class的member variable 上用 // 注释上 Bytes/Bit数，方便我查（先注释CC相关的）

**完成记录**：
- `M1`–`M6` 与 `H1`–`H6` 的 ASCII Segment Layout 文档已写入 `topk-simulator/mvp/doc/segment_layout_m1_m6_h1_h6.md`（覆盖 Metadata 列族、PrimarySubkey 外框、Bucket 计数层、Heap 存储层与二级索引层）。
- 已为 CC 相关结构体的全部成员变量补充 `//` 字节/比特数注释：`topk-simulator/mvp/cc/cc_metadata.h`（`CCParams`、`CCMetadata`）与 `topk-simulator/mvp/cc/cuckoo_counter.h`（`CCEntry`、`CCBucket`、`CCSlot`、`CuckooCounter`）。



# +6
## 1
我关注到目前这个模拟器链接到实际rocksdb时，Metadata CF写入是不带CC/HK的Metadata Header的是吗？那有用padding来对齐吗？我觉得是要用一下的（给我指到源码）

**解答**：
1. **是的，当前没有写 CC/HK 算法特有字段，也没有做 padding 对齐**：
   - `topk-simulator/mvp/common/kv_adapter.h` 第 232–251 行（`ReserveMetadata()`）：目前只编码了 Kvrocks 公共基类 `Metadata(kRedisCuckooFilter, false)`（`flags 1B + expire 8B + version 8B + size 8B = 25 B`），未追加 `CCMetadata`（尾部 29 B，见 `topk-simulator/mvp/cc/cc_metadata.h` 第 112–125 行）或 `HKMetadata`（尾部 24 B，见 `topk-simulator/mvp/hk/hk_metadata.h` 第 95–106 行）。
   - Kvrocks 自身序列化 `Metadata` 也不做结构体对齐 padding，字段按大端紧凑拼接（见 `kvrocks-cuckoo-pr3567/src/storage/redis_metadata.cc` 第 193–200 行）。
2. **是否需要补齐或 padding**：
   - **只做长度 padding 意义不大**：`RESERVE` 整场实验只写 1 次 Metadata CF（25 B 与 54 B/49 B 仅差 24–29 字节），而且 `SubKeyFilter::GetMetadata` 只解码前 25 B 基类头，不读尾部。
   - **真正需要对齐的是“是否计入每条命令 1 次 Metadata CF 读”**：当前模拟器 `ExecuteTopK`（`topk-simulator/mvp/common/execute_topk.h` 第 98–100 行）只在 `RESERVE` 写一次 Metadata，后续 `ADD`/`QUERY`/`COUNT`/`LIST` 不读 Metadata CF；真实 Kvrocks 每条命令都会先读 1 次 Metadata CF（热 key 下常驻 Block Cache，所有方案开销相同，属于公共常数项，不影响横向排序，proposal 说明此口径即可）。若你想让 Metadata CF 里的记录字节数与正式实现完全一致，可把 `ReserveMetadata()` 改为直接编码完整 `CCMetadata`/`HKMetadata`（或按需补齐 29 B/24 B）。

## 2
模拟器会经历实际的hash计算吗

**解答**：**会，每条命令都执行真实哈希计算**，不是跳过或模拟随机数：
- **CC**（`topk-simulator/mvp/cc/cuckoo_counter.h` 第 84–114 行）：`CCHashItem` 调用 `HllMurMurHash64A`（与 Kvrocks `vendor/murmurhash2.h` 逐位一致的 64 位 MurmurHash2，`seed = 0`），再计算 8-bit 非 0 指纹 `CCFingerprint(h1)` 和异或部分键备用桶哈希 `CCAltHash(fp, h1)` / `CCAltBucketIndex`。
- **HK**（`topk-simulator/mvp/hk/heavy_keeper.h` 第 103–162 行）：`HKFingerprint`（`seed = 1919`）和每行桶定位 `HKCellIndex`（`row = 0..depth-1` 依次作 seed，共算 `depth` 次）均调用 `HKMurmurHash2`（与 RedisBloom / PR #3242 逐位一致的 32 位 MurmurHash2）。

## 3
Value (Bucket-Page{512}, M1-M3 / H1-H3): 你这里标了64个桶。CC有那么多桶吗？HK有那么多桶吗？如果一开始width和depth取得不够64，这个是不是就是payload了相当于

**解答**：
1. **64 KiB 预算下，CC 和 HK 都远超 64 个桶**：
   - CC：`w = 4096`，2 个数组共 `2 * w = 8,192` 个 8 B 桶，`Bucket-Page{512}` 共 **128 页**，每页正好 64 桶。
   - HK：`depth = 7, width = 1170`，共 `7 * 1170 = 8,190` 个 8 B 桶，`Bucket-Page{512}` 共 **128 页**（前 127 页每页 64 桶，第 128 页末页 62 桶 = `496 B`）。
2. **如果 `total_cells < 64`（例如 RedisBloom 默认极小规格 `width = 8, depth = 7`，共 56 桶 = 448 B）**：
   - **是的，此时就等价于整块 payload（即 `Bucket-Blob`）**。
   - 依据 `topk-simulator/mvp/common/layouts.h` 第 107–112 行（`BucketPageLayout::RecordSize`），单页实际字节数为 `min(bpp, total_cells - first) * 8 B`，不会补零到 512 B。整张表只落入第 0 页，与 `Bucket-Blob` 完全等价（即 `README.md` 中的约束 R6）。

## 4
我关注到item存储层布局是heap-slot 和 heap-blob。请问heap-page哪去了？

**解答**：**设计阶段已主动排除 `Heap-Page`（约束 R5）**，见 `topk-simulator/mvp/common/layouts.h` 第 62 行与 `topk-simulator/archive/CC与HK模拟器设计共识与分歧-v1.md` 第 50 行：
- `Bucket` 是**定长 8 B**，可以按 `slot / bpp` 和 `(slot % bpp) * 8` 直接 O(1) 定位页号与页内偏移。
- `Heap` 槽内包含**变长 `item` 字符串**，无法按固定偏移切页；强行做 `Heap-Page` 需要在页内维护变长偏移目录、处理跨页分裂/合并，复杂度接近自建 B+ 树页面管理器，而 Top-K 常见 `k <= 100` 时整个 `Heap-Blob` 仅约 2.5–3 KiB（远小于 RocksDB 16 KiB `block_size`），直接单条读写 `Heap-Blob` 或逐槽 `Heap-Slot` 更简单高效。

## 5
我们item存储层用什么数据结构（堆？ssummary？），item存储如果启用二级索引（类似zset？list？tree？），用什么索引结构——我认为这些问题也需要体现在proposal中，所以我们可能还要做一些实验？还是说这里可以允许不做实验直接快速推进流程

**解答**：**这两点必须写入 proposal，但都不需要为此新写模拟器代码或补跑大规模实验，可直接基于现有架构结论与理论复杂度分析快速推进。**

1. **Item 存储层数据结构（堆 vs 无序槽表 vs Stream-Summary）**：
   - **现状**：模拟器中 HK 已实现 **k 槽最小堆**（`heavy_keeper.h`），CC 已实现 **`(1 + ε)k` 无序槽表**（`cuckoo_counter.h`，论文原设计）。
   - **为什么不用 Stream-Summary（Space-Saving 的双向链表桶结构）**：Stream-Summary 依赖大量指针跳转（父/子桶链表 + 元素双向链表），在内存中是 O(1)，但落到 RocksDB KV 上每次频次 +1 都要改写多条指针记录，写放大与实现复杂度极高，不适合外存 KV 引擎。
   - **结论**：小 `k`（如 `k <= 100`）采用 `Heap-Blob` 时，单次 `Get` 读入内存仅 ~2.5 KiB，内存中无论最小堆还是有序/无序数组，CPU 开销都不到 1 us，**瓶颈在 KV 读写而非内存数据结构**；因此 HK 沿用最小堆（对齐 RedisBloom），CC 沿用 `(1+ε)k` 槽表，无需额外做 Stream-Summary 对比实验。
2. **二级索引结构（若大 `k` 下启用 `Heap-Slot + Index`）**：
   - **已有实现**：模拟器已采用 **Hash 点查映射**（`'I' + item -> 4B slot_id`），与 Kvrocks `ZSet` 的双映射思路一致（`ZSet` 是 `member -> score` + `score|member -> ""` 两个 CF/前缀）。
   - **为什么不用 List / B-Tree**：List 只能按位置访问，无法按 `item` O(1) 定位；RocksDB 本身已是有序 LSM-Tree，不需要再在应用层手写 B-Tree。如果未来要支持超大 `k`（例如 `k = 10,000`），proposal 里给出 **Kvrocks `ZSet` 同款双键模型**（`'I' + item -> count` + `'S' + count_be + item -> ""`，利用 RocksDB 字典序天然维护最小/最大堆与 `LIST` 排序，连 `SiftUp`/`SiftDown` 的 O(log k) 次索引交换都省掉）作为扩展讨论即可，首版无需额外实验。

# +7
## 1
人家HK论文d=7 w=8，你这1170是咋回事？

**解答**：`width = 1170` 是为了与 CC 在**相同内存预算（64 KiB）**下做公平横向对比，由预算反推出来的，不是随意填的数字。

1. **计算公式与源码位置**：
   - `topk-simulator/mvp/bench_main.cc` 第 141–150 行（`MakeHKParams`）：
     `width = memory_budget / (depth * 8)`。
   - 在 `run_plan_full.env` 设定 `MEMORY_BUDGET = 65536`（64 KiB）、`depth = 7` 时：
     `width = floor(65536 / (7 * 8)) = floor(65536 / 56) = 1170`，总桶占用 `7 * 1170 * 8 B = 65,520 B`（约 64 KiB）。
   - 同预算下 CC（`MakeCCParams`，`bench_main.cc` 第 125–139 行）为 `w = bit_floor(65536 / 16) = 4096`，总桶占用 `2 * 4096 * 8 B = 65,536 B`（64 KiB），二者预算严格对齐。
2. **关于 `d = 7, w = 8` 的出处与局限**：
   - `width = 8, depth = 7` 是 **RedisBloom `TOPK.RESERVE` 的默认极小参数**（总计仅 `56` 个桶 = `448 B`）；HeavyKeeper 原论文实验也是按数十 KB 到数百 KB 内存预算配 `width`（通常几百到几千），并非固定 `w = 8`。
   - 在本批测试 `k = 100`、`universe = 100,000` 下，如果 HK 只给 `w = 8`（56 个桶），桶数比 `k = 100` 还少，冲突会打崩精度，且与 64 KiB 的 CC 不在同一量级，无法横向对比。
   - 此外，`448 B` 连 1 个 `512 B` 页都填不满，测不出 `Bucket-Page{512}`、`Bucket-Page{2048}` 与 `Bucket-Blob` 之间的分页差异。如需单独验证 RedisBloom 默认极小规格，运行 `topk_sim_bench` 时传 `--budget=448` 即可自动得到 `depth = 7, width = 8`。

# （+8）

## 1
你的意思是假设k=10，论文数据能不能拿来用。我的新思路是评测k=10和k=100，看哪个表现更均衡。

**解答**：

1. **论文数据不能直接替代本项目实测，仅作算法精度背景参考**：
   - HeavyKeeper 与 Cuckoo Counter 论文均在纯内存环境下评测，给出的是内存吞吐和精度，没有 RocksDB 的 `Get`/`MultiGet`/`Put`/`write_bytes` 与分页写放大数据；而 Kvrocks 选型的核心依据是 KV 读写成本与存储布局。
   - `width = 8, depth = 7` 是 RedisBloom `TOPK.RESERVE` 的工程默认值（适配极小 `k`，如 `k = 10`），并非 HeavyKeeper 论文的主实验配置（论文主实验通常使用数十 KB 到数百 KB 内存与 `k = 1000`）。
2. **同时评测 `k = 10` 与 `k = 100` 的思路可行且高效**：
   - 不需要改源码，直接用 `run_staged_bench_v2.sh` 的 `--k=10` 与 `--k=100` 即可跑出两套对照结果（目录自动区分 `M1_100K_10` 与 `M1_100K_100`）。
   - 两个规模正好覆盖两种典型场景：
     - `k = 10`（小榜）：`Heap-Blob` 约 250–300 B，`Heap-Slot + Scan` 最多只扫 10 槽，各布局差距收敛，可看小榜下的默认选型。
     - `k = 100`（中榜）：`Heap-Blob` 约 2.5–3 KiB，`Heap-Slot + Scan` 读放大充分暴露，可看中高 `k` 下的扩展性。
   - 注意：跑 `k = 10` 时要固定好内存预算口径（例如先用同一 64 KiB 测“同桶预算、变 `k`”，若要补测小预算再单独设 `--budget=4096` 或 `448`），不要把不同预算的数据混在一起横向比较。

## 2
为什么depth一般固定下来，

**解答**：主要出于 3 个原因：

1. **精度收益呈指数递减**：HK 在 `depth` 行上独立哈希，元素在所有行同时冲突的概率随 `depth` 近似指数下降；`depth` 过小（1–2）时冲突严重，增大到 `4–7` 后至少有一行干净的概率已接近 1，继续加大 `depth` 的精度收益很小。
2. **总预算固定时，`depth` 与 `width` 此消彼长**：在固定 `memory_budget` 下 `width * depth` 为常数，拉大 `depth` 会压缩每行 `width`，反而推高单行冲突率。
3. **在 Kvrocks 外存场景下，`depth` 直接线性放大 KV 读写成本**：HK 每条 `ADD` 必须按 `depth` 行批量读（`mget_keys ≈ depth * mget_calls`），且最多改写 `depth` 个桶页。固定一个行业经验值（对齐 RedisBloom 默认 `depth = 7`）后，只需调 `width` 适配不同预算，既控制读/写放大，也避免调参维度爆炸。

## 3
我看你cc和hk的w也不一样啊。一个1170一个4096

**解答**：因为两个算法的 `w` 指的都是**单行/单数组的桶数**，而它们的**行数（数组数）不同**；反推后二者的**总桶数和总内存预算是一致的**：

- **CC** 固定 **2 个数组**（`A1`、`A2`）：总桶数 = `2 * 4096 = 8,192` 个 8 B 桶 = **`65,536 B`（64 KiB）**。
- **HK** 固定 **7 行**（`depth = 7`）：总桶数 = `7 * 1170 = 8,190` 个 8 B 桶 = **`65,520 B`（≈ 64 KiB）**。

如果强行让 CC 和 HK 的单行 `w` 相等，HK 占用的存储空间会是 CC 的 `3.5` 倍，无法公平对比。

此外，CC 的 `w` 必须是 **2 的幂**（`4096`，约束 R14），以保证异或部分键哈希 `alt(alt(b, fp), fp) == b` 成立（`topk-simulator/mvp/cc/cuckoo_counter.h` 第 112 行）；HK 每行独立取模（`topk-simulator/mvp/hk/heavy_keeper.h` 第 160 行），无 2 的幂限制，因此可直接取 `floor(65536 / (7 * 8)) = 1170`。

# （+9）
## 1 CC也要对齐RedisBloom不是吗
对，CC 也要对齐 RedisBloom，但对齐的是“命令协议 + 总内存预算映射”，而不是内部算法超参。

RedisBloom 没有 CC 实现：RedisBloom 的 TOPK.* 底层是 HeavyKeeper，对外暴露的参数是 TOPK.RESERVE key k width depth decay]。CC 的 epsilon、delta、maxloop 是 CC 独有的内部参数，在 RedisBloom 里没有对应项。
CC 对齐 RedisBloom 的正确方式就是当前模拟器正在用的“等预算换算”：
   命令与 k 对齐：完全兼容 TOPK.RESERVE / ADD / INCRBY / QUERY / COUNT / LIST / INFO 7 条命令及相同的 k。
   空间预算对齐：将 RedisBloom 入参 width × depth × 8 B 视为总桶预算，映射到 CC 的 w = bit_floor(budget / 16)（见 [bench_main.cc）；epsilon、delta、maxloop 作为内部默认参数对客户端透明。
对下一步和 proposal 的影响：
   实验可直接开跑：当前 bench_main.cc 已经完成了这种对齐，无需改 CC 参数。
   proposal 需补一节兼容说明：如果最终推 CC，需要明确两处接口边界——TOPK.RESERVE 传入的 decay 在 CC 中不生效（忽略或仅记录），以及 TOPK.INFO 返回的 width / depth / decay 是回显入参还是返回 CC 内部换算值。

   # (+10)
   ## 1
   你来解读一下现在的数据：记得带上数据状态

**解答**：

### 1. 数据状态（有效、可采信）

- **数据来源**：`topk-simulator/mvp/results_1M_10.csv`（对应 12 份单组 CSV `results_staged/results_*_1M_10.csv` 与 DB 目录 `run_db/*_1M_10/`）。
- **实验条件**：已修复 `ReserveMetadata()`（消除 `SubKeyFilter` 误删）并关闭历史 WAL 归档（`wal_ttl_seconds = 0, wal_size_limit_mb = 0`）；`budget_bytes = 65536`（64 KiB）、`k = 10`、`commands = 1,000,000`（`warmup = 100,000`、`measured = 900,001`）、`universe = 100,000`、`Zipf alpha = 1.0`、`seed = 42`。
- **3 项健康验收全部通过**：
  1. **同算法不同布局精度严格一致**：CC（`M1`–`M6`）全部为 `recall = 0.70, precision = 0.70, ARE = 4940.112306`；HK（`H1`–`H6`）全部为 `recall = 1.00, precision = 1.00, ARE = 0.000000`（`H3`、`H6` 异常已彻底消除）。
  2. **Compaction 统计恢复正常**：12 组 `compaction_write_bytes` 均为非零（`140.6 KB`–`2.49 MB`），与逻辑 `write_bytes` 呈单调正相关。
  3. **磁盘占用可控**：关闭 WAL 归档后，单组 `run_db/*_1M_10/` 占用仅 **29 MB–65 MB**（此前为数 GB 至 56 GB）。

### 2. 核心数据解读

1. **精度：HK 满分，CC 在 `k = 10` + `1M` 下暴露 8-bit 指纹碰撞与 16-bit 计数饱和短板**
   - **HK（`H1`–`H6`）**：`Recall = 1.00`、`Precision = 1.00`、`ARE = 0.000000`。32-bit 指纹 + 7 行独立哈希 + 指数衰减在 64 KiB 预算下对 Top-10 做到精确命中且零误差。
   - **CC（`M1`–`M6`）**：`Recall = 0.70`、`Precision = 0.70`（10 个槽位有 3 个误报），`ARE = 4940.11`。原因有两点：
     - CC 单条目指纹仅 **8 bit**（碰撞概率 `1/255`），在 `universe = 100,000`、`1M` 命令下，少量冷 key 撞上头部热 key 指纹并继承上万计数挤进前 10；`k = 10` 时分母仅 `10`（比 `k = 100` 小 10 倍），3 个 `truth ≈ 1`、估计值约 `1.6 万` 的误报即可将 `ARE` 拉高至约 `4,940`。
     - CC `k8B_4Entries` 最高档位计数上限为 `65,535`（16 bit），而 `Zipf α = 1.0`、90 万次 `ADD` 下第 1 热 key 的真实频次约 `74,000`，会触发 16-bit 饱和截断。

2. **逻辑写入与写放大：CC 显著低于 HK；`Bucket-Page{512}` 全面优于 `Bucket-Page{2048}`**
   - 同为 `Bucket-Page{512} + Heap-Blob`：`M1` 写入 **`649.8 MB`**（`puts = 1.08M`、`compaction_write_bytes = 140.6 KB`），`H1` 写入 **`2.98 GB`**（`puts = 4.78M`、`compaction_write_bytes = 702.2 KB`）。**`M1` 的 `puts` 和 `write_bytes` 仅约为 `H1` 的 1/4.5**（CC 单次 `ADD` 只改 1–2 个桶页，HK 最多改 7 行桶页）。
   - 页大小从 `512 B` 扩大到 `2048 B` 后，`write_bytes` 和 `compaction_write_bytes` 同步放大 **3.1–3.9 倍**（`M1 → M4`：`0.65 GB → 2.02 GB`，`140.6 KB → 548.7 KB`；`H1 → H4`：`2.98 GB → 9.96 GB`，`702.2 KB → 2.47 MB`），且 P50 延迟更高。

3. **Heap 布局：`k = 10` 下 `Heap-Blob` 全面胜出**
   - `k = 10` 时整块 `Heap-Blob` 仅约 `250–300 B`，与 `Heap-Slot` 的写入字节差距不足 `9%`（`M1` 649.8 MB vs `M2`/`M3` 594.8 MB；`H1` 2.98 GB vs `H2`/`H3` 2.94 GB）。
   - 但 `Heap-Blob` 的 `gets` 仅为 `Heap-Slot + Scan` 的 **1/9**（`M1` 0.99M vs `M2` 9.19M；`H1` 0.90M vs `H2` 8.51M），且 P50/P99 延迟在同页大小组中最低（`M1` `8.98 / 37.50 us`，`H1` `22.19 / 63.69 us`）。
   - `Heap-Slot + Index` 在 HK 上将 `gets` 降低了 `70.7%`（`H3` 2.50M vs `H2` 8.51M），但在 `k = 10` 下 P50/P99 仍不及 `H1`；在 CC 上（`M3` vs `M2`）因淘汰时仍需扫描找最小槽，`gets` 仅降 `12.8%`，P50 反而略高（`21.14 us` vs `17.97 us`）。

4. **对 Candidate 选型的结论**
   - **布局结论明确**：`Bucket-Page{512} + Heap-Blob`（`H1` / `M1`）在 `k = 10` 下延迟、读放大和实现复杂度全面占优。
   - **算法权衡更清晰**：`H1` 精度满分（`Recall = 1.0, ARE = 0`），代价是写入量为 `M1` 的 `4.58` 倍、P50 为 `M1` 的 `2.47` 倍；`M1` 写性能和延迟最优，但在 8-bit 指纹下精度跌至 `Recall = 0.70, ARE = 4940`，当前配置下难以直接过精度门槛（若继续评估 CC，需验证 `k16B_3Entries` 16-bit 指纹编码）。


# +11
## 1
你不说了M1在k=10，数据量=1M时候，ARE飙升到4000了怎么还占优？

**解答**：前面的“占优”指的是**存储布局维度（同算法内部横向对比）**，不是跨算法综合胜出：
- 在 CC 内部（`M1`–`M6`）和 HK 内部（`H1`–`H6`），`Bucket-Page{512} + Heap-Blob`（`M1` / `H1`）在延迟、读次数、写放大和实现复杂度上都优于其他 5 种布局。
- **跨算法综合看，`M1` 目前没有过线**：按 `+2` 确立的“精度先过门槛 → 再比逻辑成本”顺序，`M1` 在 `k = 10, 1M` 下 `Recall = 0.70, ARE = 4940` 属于**精度不达标**；如果基于当前 v1 代码直接定型，唯一过线的是 `H1`，不是 `M1`。

## 2
指纹精度能调整吗？

**解答**：**可以调整，且元数据已预留方案，但当前 v1 算法层还未实现编解码**。
- **预留方案**（出处：`topk-simulator/mvp/cc/cc_metadata.h` 第 51–52 行）：已定义 `CCBucketEncoding::k16B_3Entries`（单桶 16 B，含 3 个分层 entry：**16-bit 指纹** + **8 / 16 / 32-bit 计数**），正好同时根治本次暴露的两个短板：
  1. 指纹碰撞概率从 `1/255`（8-bit）降至 **`1/65,535`**（16-bit，降幅 257 倍），大幅压低冷 key 误报和 `ARE`。
  2. 最高档位计数上限从 `65,535`（16-bit）升至 **`4,294,967,295`**（32-bit），消除 `1M` 流量下的头部计数饱和截断。
- **代价**：同 64 KiB 预算下，单桶翻倍使总桶数减半（`w` 从 `4096` 降为 `2048`），但每条 `ADD` 的 KV 读写页数和 `write_bytes` 基本不变（仍只读写 1–2 页 `512 B`）。
- **现状限制**：`topk-simulator/mvp/cc/cuckoo_counter.h` 第 480–481 行目前对非 `k8B_4Entries` 直接返回 `NotSupported`，需要补写 `16 B` 编解码与 16-bit 指纹提取逻辑。

## 3
再测几组数据可以判定CC可以接受？

**解答**：**如果维持当前 8-bit 编码，再多测几组也不能让 CC 在 `1M + k = 10` 下变成可接受**（`Recall = 0.70, ARE = 4940` 已是干净数据下的确定性结果）。要判定 CC 能否被接受，不需要再跑 12 组全矩阵，只需聚焦 `Bucket-Page{512} + Heap-Blob`（`M1` vs `H1`）补 **2–3 组定向验证**：

1. **第 1 组（现状摸底，无需改代码）**：修复后重跑 `1M + k = 100`（64 KiB）的 `M1` vs `H1`，确认 8-bit CC 在 `k = 100` 下的真实 `Recall` 与 `ARE`（判断 8-bit 是否在所有 `k` 下都不可接受）。
2. **第 2 组（决定 CC 去留的关键组）**：补齐 `k16B_3Entries`（16-bit 指纹 + 32-bit 计数）后，跑 `1M + k = 10` 和 `1M + k = 100` 的 `M1(16B)` vs `H1`。
   - **可接受门槛**：`k = 10` 下 `Recall >= 0.90`（理想 `1.0`）、`k = 100` 下 `Recall >= 0.95`、且 `ARE < 0.05`，同时保持 `write_bytes` 与 P50 显著低于 `H1`。
3. **第 3 组（边界校验，可选）**：在较低偏斜度（如 `Zipf alpha = 0.8`）下跑 `M1(16B)` vs `H1`，验证 `w` 减半后在冲突更分散的流量下不会因 `maxloop = 0` 导致精度退化。

**收敛规则**：第 2 组过门槛则 CC（`M1` + `16 B` 编码）具备“精度过线 + 写放大仅为 HK 约 1/4.5”的强说服力；若不打算投入 16-bit 编码改动，或第 2 组仍未过门槛，可直接收敛到 `H1` 写入 proposal。

# +12
## 1
16bit编码改动会给逻辑kv带来大的扰动吗？给实习生说说。我当时想着是顺便复用Cuckoo Filter，冲突吗？如果不冲突的话 + 理论推导出逻辑kv成本扰动不大，我们就加上这组方案。你是如何考虑的？

**解答（+12）**：

### 1. 逻辑 KV 成本会有大扰动吗？（给实习生的通俗版 + 理论推导）

**结论：扰动很小，CC 相对 HK 的写入优势（约 4.5 倍）基本不受影响。**

核心直觉：**RocksDB 是按“页（512 B）”读写的，不是按“桶（8 B / 16 B）”读写的。**

- **`mget_calls` / `mget_keys`（桶读次数）：完全不变**。无论单个桶是 8 B 还是 16 B，CC 每次 `ADD` / `COUNT` 依然只查 `A1[h1]` 和 `A2[h2]` 两个桶，最多读 2 页，`mget_keys / mget_calls` 恒为 `2.0`。
- **单次 `Put` 的 `write_bytes`：完全不变**。在 64 KiB 预算下：
  - 8 B 桶：每页 512 B 装 64 个桶，共 **128 页**；改 1 个桶写回 1 页 = `512 B + key + 77 B`。
  - 16 B 桶：每页 512 B 装 32 个桶，总共依然是 **128 页**；改 1 个桶写回 1 页依然是 `512 B + key + 77 B`。
- **`gets`（Heap 读次数）：完全不变**。Heap 布局独立于桶编码。
- **唯一会产生小幅扰动的点**：总预算不变时，单桶翻倍（`8 B -> 16 B`）且每桶槽位从 4 槽减为 3 槽，总槽位数变为原来的 `3/8`（`32,768 -> 12,288`）。槽位变少后，冷 key 进来发现桶满、触发 `Kickout`（多 1 次备用桶页读 + 多 1 次页写）的概率会略有上升。但在 Zipf α = 1.0 下，大部分流量集中在头部热 key，命中后原地累加计数、不触发踢出，因此 `puts` 与 `write_bytes` 的理论增幅预计在 **5%–15% 以内**，远小于 HK（`2.98 GB` vs CC `0.65 GB`）。

### 2. 顺便复用 Cuckoo Filter，冲突吗？

**完全不冲突，而且 `CuckooPageCache` 天生支持。**

- 依据 `topk-simulator/archive/CuckooFilter组件复用分析-202611220851.md`（第 18、72、80、131 行）：Kvrocks PR #3567 的 `CuckooPageCache` 只关心“每桶多少字节（`bucket_size`）”和“每页多少字节（`page_size`）”。页定位、缺页补 0、长度检查、`MultiGet` 预取、脏页写回、全 0 删除**全部与桶内部格式解耦**。
- 在当前模拟器中，`cc_metadata.h` 第 93 行已经按 `k16B_3Entries -> cell_bytes = 16` 写好了 `ToGeometry()`，切换到 16 B 编码时 **`TopKStore`、`BucketPageLayout`、`KvrocksKV` 一行代码都不用改**。
- 唯一不能直接照搬的是 Cuckoo Filter 的 8-bit `Fingerprint` 函数：16-bit 指纹只需改为 `h1 % 65535 + 1`（范围 `1..65535`，`0` 保留作空槽），备用桶异或公式 `h2 = h1 ^ (fp * 0x5bd1e995)` 依然严格满足对合对称性 `alt(alt(b, fp), fp) == b`，不破坏 Cuckoo 哈希结构。

### 3. 我的建议

**建议立刻加上 `k16B_3Entries` 这组方案**，理由有两点：
1. **改动极小、风险可控**：只改 `cc/cuckoo_counter.h`（加 16 B 编解码与 16-bit 指纹分发）和 `bench_main.cc`（加 `--cc-encoding=16b` 或新增对比 case），零侵入公共存储层。
2. **这是决定 CC 去留的胜负手**：当前 8-bit CC 因精度未过线（`Recall = 0.70, ARE = 4940`）无法进入 proposal；只要 16-bit 编码能把 `k = 10` / `k = 100` 拉回 `Recall >= 0.95, ARE < 0.05`，CC 就能以“精度过线 + 写放大仅为 HK 约 1/4”的强硬数据与 `H1` 正面竞争。


# +13
## 1
你给我介绍一下这个 `k16B`方案的各个参数。（B不要写B，要么Bit要么Byte要么Bucket要么Blob，不然让人看不懂）

**解答**：

以下介绍 `CCBucketEncoding::k16B_3Entries`（单 Bucket 占 16 Byte，内含 3 个分层条目）的布局与参数，并解释两个命名和结构问题：

- **为什么 `(fp, count)` 对的字节数不是固定等长的（有 `2 Byte + 2 Byte` 和 `2 Byte + 4 Byte`）**：
  - Cuckoo Counter 的核心设计就是**同 Bucket 内分层变宽计数器**：同一个 Bucket 里各条目的指纹位宽相同，但计数器位宽从小到大递增。绝大多数元素是小流，落在窄计数槽即可；当窄槽计满溢出时，在 Bucket 内部“升档”交换到更宽的计数槽。
  - 现行 8 Byte 方案（`k8B_4Entries`，见 `topk-simulator/mvp/cc/cuckoo_counter.h` 第 136 行 `kMaxCount = {15, 15, 255, 65535}`）本身就是分层不等宽的：4 个条目依次为 `(1 Byte fp, 4 Bit count)`、`(1 Byte fp, 4 Bit count)`、`(1 Byte fp, 1 Byte count)`、`(1 Byte fp, 2 Byte count)`。
  - 16 Byte 方案延续这一设计：3 个条目各占 2 Byte（16 Bit）指纹（共 6 Byte），剩余 10 Byte 按 `2 Byte + 4 Byte + 4 Byte` 分配，既吃满全部 16 Byte 零浪费，又全部落在自然字节边界上，不需要跨字节位操作。
- **`entry[0..2].fp` 的命名含义**：此前的 `e0` / `e1` / `e2` 是 `entry`（Bucket 内的单个条目，对应源码 `CCBucket::entries[0..2]`）的缩写，下文统一写全称 `entry[0]`、`entry[1]`、`entry[2]`。

### 1. 单个 16 Byte Bucket 内部布局（共 128 Bit）

```text
Byte:   [    0..1     ] [     2..3      ] [    4..5     ] [     6..9      ] [   10..11    ] [    12..15     ]
        +---------------+-----------------+---------------+-----------------+---------------+-----------------+
        | entry[0].fp   | entry[0].count  | entry[1].fp   | entry[1].count  | entry[2].fp   | entry[2].count  |
        +---------------+-----------------+---------------+-----------------+---------------+-----------------+
Size:   | 2 Byte        | 2 Byte          | 2 Byte        | 4 Byte          | 2 Byte        | 4 Byte          |
Bits:   | 16 Bit        | 16 Bit          | 16 Bit        | 32 Bit          | 16 Bit        | 32 Bit          |
Max:      1..65535        0..65535          1..65535        0..4,294,967,295  1..65535        0..4,294,967,295
```

设计收益：
1. 3 个条目全部按 2 Byte / 4 Byte 自然字节边界对齐，无跨字节位操作，编解码简单。
2. 同一个 Bucket 内同时提供 **2 个 32 Bit 大计数槽**（`entry[1]`、`entry[2]`），两个高频热 key 哈希到同一 Bucket 时不会互相溢出或触发踢出。
3. 最低档位 `entry[0]` 上限从 `15`（8 Byte 方案）提升到 `65,535`，中低频元素可直接原地累加，减少升档交换次数。

### 2. 参数全量对照表（64 KiByte 预算、512 Byte 分页）

| 参数项 | `k8B_4Entries`（现行 8 Byte 方案） | `k16B_3Entries`（16 Byte 方案） | 变化说明 |
|---|---|---|---|
| 单 Bucket 字节数（`cell_bytes`） | `8 Byte`（64 Bit） | `16 Byte`（128 Bit） | 翻倍 |
| 每 Bucket 条目数（`kNumEntries`） | `4` 条 | `3` 条 | 减少 1 条 |
| 指纹位宽与取值范围 | `8 Bit`（`1..255`，`0` 为空） | `16 Bit`（`1..65535`，`0` 为空） | 碰撞概率从 `1/255` 降至 `1/65535`（降 257 倍） |
| 计数器各档位位宽 | `4 / 4 / 8 / 16 Bit` | `16 / 32 / 32 Bit` | 最高档上限从 `65,535` 升至 `4,294,967,295`，消除 1M 流量饱和 |
| 备用 Bucket 异或公式 | `h2 = (h1 ^ (fp * 0x5bd1e995)) % w` | 相同（`fp` 为 16 Bit 无符号整数） | 仍满足对合对称性 `alt(alt(b, fp), fp) == b` |
| 单数组 Bucket 数 `w`（64 KiByte 预算） | `4,096`（`bit_floor(65536 / 16)`） | `2,048`（`bit_floor(65536 / 32)`） | 减半，仍为 2 的幂（约束 R14） |
| 双数组总 Bucket 数（`2 * w`） | `8,192` 个 Bucket | `4,096` 个 Bucket | 减半 |
| 总条目槽位数 | `32,768` 条 | `12,288` 条 | 缩为原来的 `3/8` |
| 每 512 Byte 页容纳 Bucket 数 | `64` 个 Bucket / 页 | `32` 个 Bucket / 页 | 减半 |
| 64 KiByte 总页数（512 Byte 页） | `128` 页 | `128` 页 | **不变** |
| 每条 `ADD` 的 `MultiGet` 键数 | 固定 `2` 页 | 固定 `2` 页 | **不变** |
| 单次脏页写回字节（512 Byte 页） | `512 Byte + key + 77 Byte` | `512 Byte + key + 77 Byte` | **不变** |
| `epsilon` / `delta` / `maxloop` | `0.01` / `10` / `0` | `0.01` / `10` / `0` | **不变** |
| 算法 4 假 Top-K 过滤 | 按 8 Bit 指纹统计同指纹槽数 | 按 16 Bit 指纹统计同指纹槽数 | 碰撞更少，误过滤更少 |
| Metadata 编码标识 | `bucket_encoding = 0`（1 Byte） | `bucket_encoding = 1`（1 Byte） | `cc_metadata.h` 已预留，Metadata 总长不变 |

# +14
## 1
1. 按照方案B改后10线程编译，我亲自跑
2. 写一个绘图脚本把跑出来的CSV画张图出来（html图都可以），可以看看能不能subagents，先利用archive里面的画一次样张

**完成记录**：
1. **方案 B（`k16B_3Entries`：16 Bit 指纹 × 3 + 16 / 32 / 32 Bit 计数）已实现并 10 线程编译通过**：
   - 修改文件：`topk-simulator/mvp/cc/cc_metadata.h`、`topk-simulator/mvp/cc/cuckoo_counter.h`、`topk-simulator/mvp/bench_main.cc`（默认 CC 编码切换为 `16b`，支持 `--cc-encoding=16b|8b` 切换；按 `2 * 16 Byte` 反推 `w = 2048`）。
   - 编译验证：内存版（`topk-simulator/mvp/build`，`-j10`）与 RocksDB 版（`kvrocks-cuckoo-pr3567/build/topk_sim_bench`，`-j10`）均编译通过；`stage1_test`、`stage2_cc_test`、`stage3_hk_test` 全部通过。
   - 20,000 条命令内存版快速核对：`M1 (16Byte, w=2048, k=10)` 的 `WriteBytes` 为 `12,890,263 Byte`，与 `8Byte`（`12,870,133 Byte`）仅差 `+0.15%`，印证此前理论推导。
2. **离线 HTML 绘图脚本与样张已就绪**：
   - 脚本：`topk-simulator/mvp/scripts/plot_bench_csv.py`（Python 3 标准库实现，零外部依赖，输出离线单页交互式 HTML + SVG，含 6 张图与可排序明细表）。
   - 样张：`topk-simulator/mvp/doc/bench_report_sample_8b_1M_10.html`（基于 `archive/results_staged-20261123-3-8b-1M-10/results_1M_10.csv` 生成）。

# +15
## 1
TOTAL_COMMANDS=1000000
UNIVERSE_SIZE=100000
ZIPF_ALPHA=1.0
MEMORY_BUDGET=65536
TOPK_K=100
SEED=42
WARMUP_COMMANDS=100000
COLLECT_LATENCY=1
来自 run_plan_full.env
从业务角度解释下他们的意义

**解答**：

以“电商爆款榜 / 热搜词榜 / CDN 热门 URL / 高频访问 IP 监控”等典型线上场景为例，这 8 个参数分别对应以下业务含义：

| 参数 | 当前值 | 业务含义与场景映射 |
|---|---|---|
| `TOTAL_COMMANDS` | `1000000` | **统计窗口内的总请求量**（100 万次命令；按默认配比含 90 万次上报写入 `ADD` + 10 万次读查询 `QUERY`/`COUNT`/`LIST`）。相当于 1,000 QPS 业务运行约 16 分钟，或 10,000 QPS 业务运行 100 秒的流量规模。 |
| `UNIVERSE_SIZE` | `100000` | **候选对象池大小（去重基数）**。表示业务中一共有 10 万个不同的统计对象（例如 10 万个在售商品 SKU、10 万个活跃客户端 IP 或 10 万个搜索词），要从中筛出最热的前 `K` 个。 |
| `ZIPF_ALPHA` | `1.0` | **流量冷热倾斜度（马太效应强度）**。`0.0` 代表完全均匀访问；`1.0` 是互联网最典型的长尾热榜分布（排名第 `i` 的访问量与 `1/i` 成正比，约前 10 个头部爆款吃掉 ~24% 流量，前 100 个吃掉 ~42%，其余 99,900 个长尾对象分散剩余流量）。 |
| `MEMORY_BUDGET` | `65536` | **单个 TopK 榜单的存储空间预算（64 KiByte）**。线上 Kvrocks 常同时维护成千上万个榜单（如每个直播间、每个商户或每小时一个 Key），单 Key 空间受限；64 KiByte 是在有限成本下换取高精度的典型单榜预算。 |
| `TOPK_K` | `100` | **业务榜单长度**。即最终要展示或告警的头部数量（如“热搜 Top 100”“全站畅销榜 Top 100”）；设为 `10` 时对应“首页 Top 10 精选榜”。 |
| `SEED` | `42` | **流量回放固定种子**。相当于把同一份线上真实请求日志原样回放给所有候选方案，保证 `M1`–`M6` 与 `H1`–`H6` 面对完全一致的点击序列，结果可复现、横向对比公平。 |
| `WARMUP_COMMANDS` | `100000` | **冷启动预热期（前 10 万条请求不计入统计）**。模拟线上服务跑进稳态：先让空榜填满、RocksDB MemTable 与缓存就绪，再统计后 90 万条稳态请求的成本与延迟，避免刚建表时的冷启动毛刺干扰评估。 |
| `COLLECT_LATENCY` | `1` | **开启 SLA 延迟采集（P50 / P99）**。从线上接口体验角度验收：不仅看总写入量，还要看常态响应时间（P50）以及最慢 1% 长尾请求是否会触发上游超时（P99）。 |

# +16
## 当前的模拟器CC源码还忠于CC算法模型吗

**解答**：**核心算法骨架忠于 CC 论文算法 1–4，但在 RocksDB 适配与 16 Byte 扩展中有 3 处偏离，其中第 3 处破坏了 CC 的冷热分层前提。**

1. **忠于论文的部分**（见 `topk-simulator/mvp/cc/cuckoo_counter.h` 与 `archive/doc/algo_impl_cc.md`）：
   - 双数组 `A1`/`A2` 异或部分键布谷鸟哈希、单桶内分层 `Stay_overflow` 升档、跨数组 `Kick_overflow`、`Kickout` 踢出、`(1 + epsilon) * k` 槽表与算法 4 假 Top-K 过滤均按论文实现，并修复了论文开源代码中的双写与算法 4 下标错位 bug。
2. **与论文原模型的 3 处偏离**：
   - **偏离 1（刻意取舍）：`maxloop = 0`**（`bench_main.cc` 第 141 行）。论文允许 `maxloop` 轮链式踢出；模拟器为控 RocksDB 随机读页将其置 `0`，备用桶满时直接执行 `count = min(cur.count, victim.count)` 截断。
   - **偏离 2（刻意取舍）：工程化存储与哈希对齐**。用 `(1 + epsilon) * k` 槽数组替代论文开源代码中的 `ssummary` 链表；`w` 约束为 2 的幂（R14）并复用 Kvrocks `HllMurMurHash64A`。
   - **偏离 3（16 Byte 方案 B 引入的结构性偏离）：最低档位 `entry[0]` 上限过高（16 Bit = 65,535），叠加满桶只踢最低档位规则**（`cuckoo_counter.h` 第 824–845 行）。CC 论文依赖“最低档位极窄（4 Bit，上限 15）”，确保中高频流超过 15 就升档进高档位避开冷流踢出；把 `entry[0]` 放宽到 65,535 后，冷热分层隔离机制实际上失效了。

## 为啥CC在改完16bit精度反而下降了不少，CC的精度提升需要从哪些方面考虑？

**解答**：

### 1. 先澄清数据对比口径

- **同等干净条件（`1M, k = 10, 64 KiByte`）下，16 Byte CC 相对 8 Byte CC 精度其实大幅上升，并未下降**：
  - 8 Byte CC（`archive/results_staged-20261123-3-8b-1M-10/results_1M_10.csv`）：`Recall = 0.70`、`ARE = 4940.11`，`write_bytes = 649.8 MB`。
  - 16 Byte CC（`archive/results_staged-20261123-16b(cc)-1M-10/results_1M_10.csv`）：`Recall = 0.90`（+0.20）、**`ARE = 0.1019`（下降约 48,000 倍）**，`write_bytes = 717.4 MB`（+10.4%，与理论推演一致）。
- 之所以感觉“精度下降”，是因为当前 `1M, k = 100`（`results_1M_100.csv`）中 16 Byte CC 的 `Recall = 0.86, ARE = 0.1170` 低于此前受 `SubKeyFilter` 污染的作废数据（误显示 `0.95–0.99`）以及 `100K` 内存单测（`1.00`），且明显落后于同组 `H1`（`Recall = 1.00, ARE = 0.0005`）。

### 2. 为什么 16 Byte CC（方案 B）在 `1M` 下只拿到 `Recall = 0.86`（`k=100`）/ `0.90`（`k=10`）？

有 3 个叠加原因，**第 1 条是核心根因**：

1. **核心根因：`entry[0]` 16 Bit 上限（65,535）导致热 key 无法升档，被冷 key 反复踢出腰斩**（`cuckoo_counter.h` 第 824–845 行、第 607–612 行）：
   - 在 `1M` 命令、`Zipf alpha = 1.0` 下，排名第 2 至第 100 的热 key 真实频次都在 `750 ~ 37,000` 之间，全部小于 `65,535`，**永远不会触发 `Stay_overflow` 升档到 `entry[1]`/`entry[2]`（32 Bit）**，只能一直留在 `entry[0]`。
   - 而 `InsertCounter` 满桶时固定寻找最低容量档位（即 `entry[0]`），会直接用新来的 `count = 1` 冷 key 替换 `entry[0]` 中已经累加到几千上万的热 key。
   - 被踢出的热 key 进入 `Kickout(maxloop = 0)`，只要备用桶也满，计数就会被截断为 `min(热 key 计数, 备用桶最小计数)`，直接从数千跌回个位数。
2. **总槽位数缩减为原来的 3/8**：64 KiByte 预算下，总条目槽位从 8 Byte 方案的 `32,768`（`2 * 4096 * 4`）降为 `12,288`（`2 * 2048 * 3`）。10 万个不同 key 挤进 12,288 个槽位，平均每桶面临 24.4 个不同 key 竞争，满桶踢出频率显著升高（`puts` 从 `1.08M` 增至 `1.19M`）。
3. **`maxloop = 0` 放大了单次踢出的信息损失**：被踢出的热 key 没有第 2 跳空位逃生机会。

### 3. CC 精度提升的 4 个方向（按性价比排序）



# +17 
## 当前一个KVRocks起一个Topk实例，不够，我觉得并发应该拉高一点模拟真实场景（推荐一组数据规模）
因为命令的缓存整个是无状态的（？Page Cache无状态和Topk type无状态，是一回事吗），所以xxx

**解答**：

### 1. “Page Cache 无状态”与“TopK Type 无状态”是一回事吗？

**不是一回事，但二者因果相关；同时必须区分“命令级 Page Cache”与“RocksDB / OS 缓存”。**

| 层次 | 对应实现 | 是否有状态 | 说明 |
|---|---|---|---|
| **TopK Type** | Kvrocks `src/types/`（`TopK` / `CuckooChain`） | **无状态** | Kvrocks 的架构红线：进程内存不常驻任何 key 的桶数组或最小堆，全部状态落盘 RocksDB，以突破单机内存上限；同 key 并发靠 Kvrocks 键级锁串行化。 |
| **命令级 Page Cache** | `TopKStore::page_cache_` / `CuckooPageCache` | **无状态（单命令生命周期）** | 是“TopK Type 无状态”的具体实现：每条命令新建、命令结束 `FlushTo(batch)` 后立即销毁（`trace_runner.h` 第 354 行），只做单条命令内的读去重与脏页合并，**不跨命令保留数据**。 |
| **底层存储缓存** | RocksDB MemTable / Block Cache + OS Page Cache | **有状态（全实例共享）** | 跨命令、跨 key 共享的热数据缓存。`kvrocks.conf` 第 806、841 行默认 `block_cache_size = 4096 MiB`、`write_buffer_size = 64 MiB`。 |

**由此引出的核心推论（补全你的“所以……”）**：
- 正因为 TopK Type 和命令级 Page Cache 都不跨命令缓存数据，**每条命令都必须穿透到底层 RocksDB 重新读页**。
- 当前只起 **1 个 TopK 实例（仅 64 KiByte 有效数据）**，面对 64 MiB MemTable + 4 GiB Block Cache，整张表永远常驻内存（实测 `M1`/`H1` 的 `block_cache_hit_ratio` 仅 `0.03–0.08`，说明读请求几乎全在 MemTable 命中，未真正触发 SST 块读取与磁盘 I/O）。
- 一旦拉高到多 TopK 实例并发，海量 key 挤爆 MemTable 与 Block Cache，读请求就会穿透到 SST 甚至磁盘——此时 **CC（每次 `ADD` 读 2 页）与 HK（每次 `ADD` 读 7 页）的真实延迟差距会被进一步放大**，而 `Heap-Slot + Scan` 会直接出现严重尾延迟劣化。

### 2. 推荐的多实例并发测试规模

注意两点：① 若保持默认 `4 GiB` Block Cache，需要 `> 65,536` 个 64 KiByte 实例才能打穿缓存，单机测不动；实测时应同步通过临时 conf **按比例缩小 `block_cache_size`**，使“总工作集 ≈ 2–2.5 × Block Cache”，以低成本复现线上缓存淘汰。② 拉高并发包含**多 TopK 实例数**（压缓存淘汰）与**多线程并发度**（压 WAL 写队列与锁争抢）两个维度。

| 档位 | `block_cache_size` / `write_buffer_size` | TopK 实例数（单实例 64 KiByte） | 总有效工作集 | 总命令数与线程数 | 适用目的 |
|---|---|---|---|---|---|
| **档位 1：轻量真实档（推荐优先测）** | `64 MiB` / `16 MiB` | **2,000 个实例** | **128 MiByte**（`2 × Cache`） | `2,000,000` 条命令，`4–8` 线程 | 单机几分钟跑完，稳定复现 Block Cache 淘汰与 SST 读穿透 |
| **档位 2：中量压测档（proposal 佐证）** | `256 MiB` / `64 MiB` | **10,000 个实例** | **640 MiByte**（`2.5 × Cache`） | `5,000,000` 条命令，`8–16` 线程 | 贴近生产多租户/多榜单场景，验证 P99 尾延迟与 compaction 争抢 |

补充建议：
- 多实例路由可采用 **Zipf（`alpha = 0.8`）或均匀分布**选择目标 TopK key（均匀分布最能打穿 Block Cache，Zipf 更贴近线上部分热榜场景）。
- 多实例压测无需跑全矩阵，只跑收敛后的核心候选（例如 `M1`、`H1`，加 `M2`/`H3` 作读放大反面对照）即可，省时且结论直观。

# +18
## 我得知CC 和 HeavyKeeper 一样，都是常驻内存、单遍处理流量的结构。那我们在干什么？看起来topk type的全部状态都是要落盘的

**解答**：**我们在做的是“把原本为纯内存单遍流式设计的 Top-K 算法，改造成适配 Kvrocks（进程无状态 + RocksDB 外存 KV）的持久化数据结构”。**

1. **为什么全部状态必须落盘**：这是 Kvrocks 与 Redis / RedisBloom 的本质区别。RedisBloom 把每个 key 的 HeavyKeeper 常驻进程内存，受单机 RAM 限制；Kvrocks 所有数据类型（Hash、ZSet、BloomFilter、CuckooFilter、TopK）全部状态落盘 RocksDB，进程本身无状态，热数据统一交给 RocksDB MemTable / Block Cache 与 OS Page Cache 管理。
2. **那“单遍流式”特性还有意义吗**：有，而且价值很大。流式算法的核心是**用固定小空间（如 64 KiByte）代替全量精确频次表**，每条命令只做 O(1) 次增量更新。如果没有流式算法，精确 Top-K 要用 ZSet 存下全部 10 万甚至上亿个元素，磁盘空间和写放大都会失控。
3. **我们现在干的活到底在解决什么**：原论文只优化了“内存字节数”和“CPU 吞吐”，完全没考虑落盘 KV 的读写放大。直接照搬进 RocksDB 会踩坑（例如 `Bucket-Blob` 每次改写 64 KiByte、PR #3242 单桶单 key 导致海量记录、HK `depth = 7` 每次改写多页）。模拟器与这轮实验的目的，就是在**必须全状态落盘**的前提下，找到**读写放大最低、精度过线、且可复现评估**的“算法 × 存储布局”组合，支撑 proposal 拍板。

## 回顾一下你说的四个方向，我认为...

1. **修复冷热分层隔离（最立竿见影，零额外 KV 成本）**：
   - **方式 A（改回窄低档）**：将 16 Byte Bucket 的 `entry[0]` 计数上限限制为 **8 Bit（上限 255）**（即 `8 / 24 / 32 Bit` 或 `8 / 16 / 32 Bit`），使频次 `> 255` 的中高频流自动升档进入 `entry[1]`/`entry[2]`，免受冷 key 覆盖。
   - **方式 B（改进满桶踢出策略）**：满桶时不盲目只踢 `entry[0]`，而是跨 `A1`/`A2` 选两桶全槽中**计数最小**的条目作候选；若最小计数仍远大于 `init_cnt = 1`，则按概率衰减或直接丢弃新冷 key（借鉴 HeavyKeeper 保护大流思想），避免 `count = 1` 覆写 `count = 10,000`。
2. **适度放开 `maxloop`（如 `maxloop = 1` 或 `2`）**：给被踢出的条目多 1–2 跳寻位机会，大幅降低计数被截断的概率；代价仅是满桶踢出路径多 1–2 次页读/页写。
3. **提高单桶槽位密度（替代 16 Byte 3 槽）**：若希望同时兼顾低碰撞与高槽数，可采用 12 Bit 指纹（碰撞率 `1/4095`，比 8 Bit 降 16 倍）配合紧凑 4 槽编码，在 64 KiByte 下保住更高槽位总数。
4. **提高预算档位验证（128 KiByte / 256 KiByte）**：CC 论文原实验内存为 256–500 KiByte（`w = 16,384`）；在 `UNIVERSE_SIZE = 100,000` 下，64 KiByte 16 Byte 编码的 12,288 槽本身处于重度超载区。

我认为这四个方向对应到动作，有4种吧。
改回低窄档，一种
改进踢出策略如果不想动算法本身的话，可以用过maxloop近似替代
16改12算一种
提高运算档位这个，应该结合真实的多topk实例并发测试验证来考虑

**解答**：你的 4 种动作划分非常清晰，且对每一种的工程约束抓得很准。逐项点评与推荐顺序如下：

1. **动作 1（改回窄低档：`entry[0]` 改 8 Bit 上限 255，如 `8 / 24 / 32 Bit`）— 优先级最高，建议先做**
   - 零额外 KV 成本，且完全忠于 CC 论文“窄槽拦冷流、高档保热流”的原意。
   - 改动极小（只改 `cuckoo_counter.h` 的 `k16BMaxCount` 与 `EncodeBucket16`/`DecodeBucket16`），最快能验证 CC 16 Byte 方案的真实精度上限。
2. **动作 2（用 `maxloop = 1..2` 替代修改踢出策略）— 思路成立，但应排在动作 1 之后**
   - 好处是守住“不魔改 CC 原算法”的底线，proposal 更容易被 maintainer 接受。
   - 边界：如果 `entry[0]` 不先收窄，热 key 仍会频繁被冷 key 从 `entry[0]` 踢出，只靠 `maxloop` 是事后补救且每次踢出会多 1–2 次随机页读/写；**先做动作 1 堵住误踢，再按需叠加 `maxloop = 1`** 才是治本组合。
3. **动作 3（16 Bit 改 12 Bit 指纹 + 4 槽编码）— 保留作备选**
   - 16 Byte 放 4 槽（12 Bit 指纹 × 4 = 48 Bit，剩余 80 Bit 拆 4 个分层计数），总槽位比 3 槽多 33%，碰撞率 `1/4095`。
   - 代价是需要跨字节位打包，代码复杂度高于字节对齐方案；如果动作 1（或动作 1 + `maxloop = 1`）已经把精度拉到 `Recall >= 0.95, ARE < 0.05`，就没必要引入 12 Bit 位打包。
4. **动作 4（提高预算档位，结合多 TopK 实例并发测试联合验证）— 判断非常准确**
   - 单实例下把预算从 64 KiByte 提到 256 KiByte 几乎看不到副作用；但在多实例并发下，单实例工作集翻 4 倍会直接把 Block Cache 可容纳的热实例数压成 1/4，提前触发缓存淘汰与 SST 读穿透。
   - 因此预算档位必须放在多实例并发场景下，与“Block Cache 命中率 / P99 延迟”联动评估，不能只在单实例里孤立调大预算。

**推荐执行顺序**：先执行 **动作 1**（几分钟可出结果）→ 若精度过线，直接进入 **多实例并发测试（联动评估动作 4，必要时对照动作 2）**；若动作 1 仍未过线，再评估 **动作 2（`maxloop`）** 或 **动作 3（12 Bit 4 槽）**。

# +19
## 是不是我论文找错了？我要找研究不驻留内存的Topk研究论文？有没

**解答**：**你没有找错论文。学术界不存在直接匹配“Kvrocks 单命令无状态 + RocksDB 全落盘 + Redis `TOPK.*` 语义”的现成算法论文；选 HeavyKeeper 与 Cuckoo Counter 是正确方向。**

### 1. 为什么没有找错论文？

- **流式 Top-K 论文的核心优化目标与 RocksDB 高度重合**：HeavyKeeper、Cuckoo Counter、Elastic Sketch、WavingSketch 等虽然面向内存/网络交换机，但它们优化的本质是**状态极小（几十 KiByte）+ 单次更新随机访存次数极少（2–7 次桶访问）**。落到 RocksDB 上，“随机访存次数少”直接转化为“读放大和写放大低”（例如 CC 每次 `ADD` 访问 2 桶，HK 访问 7 桶，实测写入量相差 4.5 倍）。
- **Kvrocks 社区所有概率数据结构都是同一条路线**：HyperLogLog（`HllSegmentCache`）、Bloom Filter、Cuckoo Filter（PR #3567 `CuckooPageCache`）、TDigest，全都是采用经典内存算法，再由 Kvrocks 侧自行设计 **Metadata + 分页 Subkey 的 RocksDB 落盘布局**，而不是寻找“外存专用概率结构论文”。

### 2. 学术界有没有“不驻留内存 / 外存 Top-K”论文？有，但不匹配 Kvrocks 场景

| 研究方向 | 解决的问题 | 为什么不适合 Kvrocks `TOPK.*` |
|---|---|---|
| **数据库外存 Top-K 查询**（如 Threshold Algorithm / NRA、索引 Top-K） | 对已落盘的多维静态表/倒排索引，按打分函数查询前 K 行 | 解决的是静态检索，不是在线流式频次计数（`TOPK.ADD`）。 |
| **外存 / I/O-efficient 流式计数与 SSD-friendly Sketch** | 单个 Sketch 体积达 GB 级放不进内存，靠内存大缓冲区批量刷盘或归并 | 依赖**进程内常驻写缓冲**；而 Kvrocks 必须单命令原子落盘、进程无状态，且线上常见成千上万个几十 KiByte 的小 TopK key。 |
| **Persistent / Sliding-Window Sketch** | 支持查询任意历史时间段的 Top-K | 目标是历史版本回溯，不是降低单次 `ADD` 的 LSM-Tree 读写放大。 |

### 3. 对你这份 Proposal 的意义

- **算法层**不必再大海捞针找“不驻留内存的 Top-K 论文”：HK（对齐 RedisBloom）与 CC（极少访存 + 复用 Cuckoo 组件）已经是最贴切的两条候选路线。
- **真正有价值的增量在存储适配层**：正因为学术论文只管内存算法、不管 RocksDB 落盘成本，你做的 **Segment Layout 设计（`Bucket-Page`、`Heap-Blob` / `Heap-Slot + Index`）+ 真实 RocksDB 成本/精度实测对比**，恰好是这份 proposal 相对旧实现（如 PR #3242 单桶单 key）最硬核的工程贡献。

# +20 
## 我建议把max-loop，窄低档，12bit直接加为旁支并且支持脚本修改，如果不危及算法就做

**完成记录**：3 个旁支均不改动已有 `8b` 与 `16b` 路径，已全部接入源码与分段脚本（未执行编译，待你确认后编译）：

1. **旁支 1：窄低档 16 Byte 编码（`k16B_3Entries_Narrow`，脚本参数 `--cc-encoding=16b-narrow`）**
   - 16 Byte（128 Bit），3 个条目：16 Bit 指纹 × 3 + **8 / 32 / 32 Bit** 计数（`entry[0]` 上限 `255`，恢复冷热分层隔离，`entry[1]`/`entry[2]` 均为 32 Bit，末尾 1 Byte 保留为 0）。
2. **旁支 2：12 Bit 指纹 4 槽紧凑编码（`k16B_4Entries_12b`，脚本参数 `--cc-encoding=12b4`）**
   - 16 Byte（128 Bit），4 个条目：12 Bit 指纹 × 4（取值 `1..4095`，打包占 6 Byte）+ **8 / 8 / 32 / 32 Bit** 计数（占 10 Byte，零浪费）。64 KiByte 预算下总槽位为 `16,384`（比 3 槽多 33%）。
3. **旁支 3：可配 `maxloop`（脚本参数 `--cc-maxloop=<N>`，默认 `0`）**
   - 直接透传至 `CCParams::maxloop` 与 `CuckooCounter::Kickout`，可与任意编码自由组合。
4. **改动文件**：
   - `topk-simulator/mvp/cc/cc_metadata.h`：新增 `k16B_3Entries_Narrow = 2`、`k16B_4Entries_12b = 3` 及公共校验/字节数辅助函数。
   - `topk-simulator/mvp/cc/cuckoo_counter.h`：新增 `CCFingerprint12`、`EncodeBucket16Narrow`/`DecodeBucket16Narrow`、`EncodeBucket12b4`/`DecodeBucket12b4` 及分发逻辑。
   - `topk-simulator/mvp/bench_main.cc`：扩展 `--cc-encoding=8b|16b|16b-narrow|12b4` 并新增 `--cc-maxloop=<N>`。
   - `topk-simulator/mvp/scripts/run_staged_bench_v2.sh`：新增 `--cc-encoding=<MODE>`、`--cc-maxloop=<N>`（及环境变量 `CC_ENCODING`、`CC_MAXLOOP`）；显式指定旁支时自动给 CSV 与 DB 目录追加后缀（如 `M1_1M_100_16b-narrow_ml1`），避免覆盖默认结果。已通过 `bash -n` 语法检查。

# +21
基于现在最新的脚本，推荐几版测试配置

**解答**：

基于最新 All-in-One 脚本 `topk-simulator/mvp/scripts/topk_bench.sh`（自动关闭历史 WAL 归档、不保留 DB 目录、结果自动归档到 `current-data/run_staged_<RUN_TAG>/` 并生成 HTML 报告），按**从快速筛选到 proposal 定稿**的顺序推荐 5 版配置：

### 配置 1：CC 旁支精度摸底（必跑，优先决定 CC 去留）

- **目标**：只跑最优布局 `M1,H1`（`Bucket-Page{512} + Heap-Blob`），用最少时间验证“窄低档”与“12 Bit 4 槽”能否把 CC 精度拉过线（门槛：`Recall >= 0.95`、`ARE < 0.05`）。
- **命令（共 3 组，依次执行，目录自动按旁支后缀隔离）**：
  ```bash
  # 1a. 窄低档 + maxloop=0（零额外 KV 成本）
  ./topk-simulator/mvp/scripts/topk_bench.sh \
    --cases=M1,H1 --commands=1000000 --warmup=100000 --k=100 \
    --cc-encoding=16b-narrow --cc-maxloop=0 \
    --no-wal-archive --fresh --no-smoke -y

  # 1b. 12 Bit 4 槽 + maxloop=0（总槽位 +33%）
  ./topk-simulator/mvp/scripts/topk_bench.sh \
    --cases=M1,H1 --commands=1000000 --warmup=100000 --k=100 \
    --cc-encoding=12b4 --cc-maxloop=0 \
    --no-wal-archive --fresh --no-smoke -y

  # 1c. 12 Bit 4 槽 + maxloop=1（若 1a/1b 仍未达标再加测）
  ./topk-simulator/mvp/scripts/topk_bench.sh \
    --cases=M1,H1 --commands=1000000 --warmup=100000 --k=100 \
    --cc-encoding=12b4 --cc-maxloop=1 \
    --no-wal-archive --fresh --no-smoke -y
  ```

### 配置 2：小榜 `k = 10` 双算法精简对照（必跑，配对 `k = 100`）

- **目标**：用配置 1 中胜出的 CC 编码（下例以 `12b4`、`maxloop=0` 为例，按实测结果替换），补跑 `k = 10`，与 `k = 100` 组成双榜单规模对照。
- **命令**：
  ```bash
  ./topk-simulator/mvp/scripts/topk_bench.sh \
    --cases=M1,H1 --commands=1000000 --warmup=100000 --k=10 \
    --cc-encoding=12b4 --cc-maxloop=0 \
    --no-wal-archive --fresh --no-smoke -y
  ```

### 配置 3：Proposal 定稿布局矩阵（必跑，产出正式主表与图表）

- **目标**：固定配置 1 选出的最优 CC 旁支，跑 8 组核心布局（`M1`–`M4`、`H1`–`H4`），同时覆盖 `Bucket-Page{512}` vs `{2048}` 与 `Heap-Blob` vs `Heap-Slot+Scan` vs `Heap-Slot+Index`，去掉已明确落后的 `M5`/`M6`/`H5`/`H6` 与 `Bucket-Blob`。
- **命令**：
  ```bash
  ./topk-simulator/mvp/scripts/topk_bench.sh \
    --cases=M1,M2,M3,M4,H1,H2,H3,H4 --commands=1000000 --warmup=100000 --k=100 \
    --cc-encoding=12b4 --cc-maxloop=0 \
    --no-wal-archive --fresh --no-smoke -y
  ```

### 配置 4：高预算论文档对照（可选，验证 256 KiByte 表现）

- **目标**：将预算提到 `262144 Byte`（256 KiByte，贴近 CC 原论文 256–500 KiByte 区间），确认槽位充裕时 CC 与 HK 的精度与写放大差距；输出目录会自动带 `_b256K` 后缀。
- **命令**：
  ```bash
  ./topk-simulator/mvp/scripts/topk_bench.sh \
    --cases=M1,H1 --commands=1000000 --warmup=100000 --k=100 --budget=262144 \
    --cc-encoding=12b4 --cc-maxloop=0 \
    --no-wal-archive --fresh --no-smoke -y
  ```

### 配置 5：低偏斜度压力边界（可选，验证流量更平坦时的退化）

- **目标**：把 `ZIPF_ALPHA` 降到 `0.8`（冷热差距缩小、冲突更分散），检验 CC 缩槽后的抗冲突能力。
- **命令**：
  ```bash
  ./topk-simulator/mvp/scripts/topk_bench.sh \
    --cases=M1,H1 --commands=1000000 --warmup=100000 --k=100 --alpha=0.8 \
    --cc-encoding=12b4 --cc-maxloop=0 \
    --no-wal-archive --fresh --no-smoke -y
  ```
- **注意**：当前脚本的 `RUN_TAG` 未包含 `alpha` 后缀，运行配置 5 前请先将 `current-data/` 中同标签的 `alpha=1.0` 目录改名备份，避免被覆盖。

说明：以上 `-y` 命令默认启用 `--drop-caches`（需 `sudo` 权限）；若在无 `sudo` 环境快速摸底，命令末尾追加 `--no-drop-caches` 即可。


# +22
1. 在k=100，12bCC，recall很好（我主要担心它在具体实现上影响CPU CacheLine，所以可能到时候会去凑padding？
2. 索引的方案我没有试。
3. 当前场景还要做哪些实验才能上升到能写proposal的场景去呢？

**解答**：

先同步刚跑出的 4 组 `current-data/` 实测亮点（64 KiByte 预算、`1M` 命令）：

| 实验目录 | 方案 | `WriteBytes` (GiByte) | `Puts` | `P50 / P99` (us) | `Compact` (KiByte) | `Recall` | `ARE` |
|---|---|---:|---:|---:|---:|---:|---:|
| `1M_100_16b-narrow` | `M1` (`16b-narrow`, `ml=0`) | `1.53` | `1.34M` | `12.49 / 38.80` | `437.5` | `0.8400` | `0.0832` |
| `1M_100_12b4` | `M1` (`12b4`, `ml=0`) | **`1.56`** | **`1.32M`** | **`12.65 / 38.65`** | **`437.5`** | **`1.0000`** | **`0.0013`** |
| `1M_100_12b4_ml1` | `M1` (`12b4`, `ml=1`) | **`1.65`** | **`1.47M`** | **`11.76 / 35.13`** | **`437.5`** | **`1.0000`** | **`0.0000`** |
| `1M_100_12b4` | `H1` (HK 基准) | `3.55` | `4.93M` | `24.42 / 62.18` | `942.1` | `1.0000` | `0.0005` |
| `1M_1000_12b4` | `M1` (`12b4`, `k=1000`) | `14.27` | `1.47M` | `49.13 / 171.27` | `5,757.9` | **`0.9920`** | `0.0941` |
| `1M_1000_12b4` | `H1` (HK, `k=1000`) | `14.29` | `5.08M` | `73.85 / 170.89` | `5,413.2` | `0.8570` | `0.0154` |

`12b4` 已经跑出决定性突破：`k = 100` 下 `M1` 做到 **`Recall = 1.00`、`ARE = 0.0013`**（`ml=1` 更是 **`ARE = 0.0000`**），而 `WriteBytes` 仅为 `H1` 的 **43.9%**、`Puts` 仅为 `H1` 的 **26.7%**、P50 延迟几乎减半；到 `k = 1000` 时 `M1` 仍保持 `Recall = 0.9920`，而同预算 `H1` 已跌到 `0.8570`。

---

### 1. `12b4` 会影响 CPU Cache Line 吗？需要凑 padding 吗？

**完全不会，且不需要、也不应该凑 padding。**

1. **Cache Line 对齐看的是 Bucket 总字节数，不是单字段位宽**：
   - `12b4` 单个 Bucket 总长恰好为 **16 Byte（128 Bit）**，与主流 CPU **64 Byte Cache Line 严格整除**（1 条 Cache Line 恰好装 4 个完整 Bucket，零跨行访问）；512 Byte 页恰好为 8 条完整 Cache Line（32 个 Bucket）。
   - 如果为了给 12 Bit 指纹凑整字节去加 padding，单 Bucket 会从 16 Byte 膨胀到 18–20 Byte，**反而破坏 64 Byte Cache Line 对齐**，并降低每页 Bucket 密度。
2. **12 Bit 打包解码的 CPU 开销可忽略不计**：
   - `EncodeBucket12b4` / `DecodeBucket12b4` 只需对连续 6 Byte 做几次移位与掩码，耗时约 **1–2 ns**；单次 RocksDB 读写耗时在 **10,000+ ns** 量级，两者相差 4 个数量级。
3. **顺带解释为什么 `12b4` 远胜 `16b-narrow`（`Recall 1.00` vs `0.84`）**：
   - 两者同样是 16 Byte/Bucket，但 `12b4` 每桶有 **4 个条目（2 个 8 Bit 低档 + 2 个 32 Bit 高档）**，总槽位 `16,384`；`16b-narrow` 每桶只有 1 个低档槽，总槽位 `12,288`。多出来的第 2 个低档槽和 33% 总槽位，大幅吸收了冷流冲击。

---

### 2. 关于未测试的 `Heap-Slot + Index` 索引方案

从刚跑出的 `k = 1000` 数据（`run_staged_1M_1000_12b4`）已经能直接看到**必须补测索引方案的拐点**：

- `k = 100` 时：`Heap-Blob` 仅约 `2.5–2.9 KiByte`，`M1` 总写入 `1.56 GiByte`，此时 `Heap-Blob` 全面优于 `Heap-Slot + Index`。
- `k = 1000` 时：`Heap-Blob` 膨胀到约 **`29 KiByte`**（超过 RocksDB 默认 `16 KiByte block_size`），导致 `M1` 的 `WriteBytes` 从 `1.56 GiByte` 暴涨近 10 倍到 **`14.27 GiByte`**，`P50` 从 `12.65 us` 飙升到 `49.13 us`。
- 因此，**`k = 1000` 下测试 `M3` / `H3`（`Heap-Slot + Index`）** 正好能验证大 `k` 场景下 `Heap-Slot + Index` 能否压住 `Heap-Blob` 的写放大拐点，直接给出 proposal 中“小 `k` 用 `Heap-Blob`、大 `k` 切 `Heap-Slot + Index`（或 ZSet 双键模型）”的定量分界线。

---

### 3. 上升到能写 Proposal 的场景，还需要补哪几组实验？

目前你已经拿到了最硬核的突破数据，离完整、无死角的 proposal 证据链只差 **3 组定向补测**（不需要再跑全矩阵）：

1. **补测 A（必跑）：`k = 100` 下的 `12b4` 布局对比矩阵（`M1,M2,M3,M4,H1,H2,H3,H4`）**
   - 目的：在统一的 `12b4` 胜出编码下，产出 proposal 主表——同时证明 `Bucket-Page{512}` 优于 `Bucket-Page{2048}`、`Heap-Blob` 在 `k = 100` 下优于 `Heap-Slot + Scan / Index`，以及 `M1` 相对 `H1` 的综合优势。
   ```bash
   ./topk-simulator/mvp/scripts/topk_bench.sh \
     --cases=M1,M2,M3,M4,H1,H2,H3,H4 --commands=1000000 --warmup=100000 --k=100 \
     --cc-encoding=12b4 --cc-maxloop=0 \
     --no-wal-archive --fresh --no-smoke -y
   ```
2. **补测 B（必跑）：`k = 10`（小榜）与 `k = 1000`（大榜 + 索引拐点）**
   - `k = 10` 跑 `M1,H1`（补齐 `k = 10 / 100 / 1000` 三档曲线，确认 `12b4` 在 `k = 10` 下 `Recall = 1.0`、`ARE ≈ 0`）：
     ```bash
     ./topk-simulator/mvp/scripts/topk_bench.sh \
       --cases=M1,H1 --commands=1000000 --warmup=100000 --k=10 \
       --cc-encoding=12b4 --cc-maxloop=0 \
       --no-wal-archive --fresh --no-smoke -y
     ```
   - `k = 1000` 跑 `M1,M3,H1,H3`（直接验证大 `k` 下 `Heap-Blob` vs `Heap-Slot + Index` 的写放大与延迟拐点）：
     ```bash
     ./topk-simulator/mvp/scripts/topk_bench.sh \
       --cases=M1,M3,H1,H3 --commands=1000000 --warmup=100000 --k=1000 \
       --cc-encoding=12b4 --cc-maxloop=0 \
       --no-wal-archive --fresh --no-smoke -y
     ```
3. **补测 C（强烈建议）：低偏斜度鲁棒性校验（`alpha = 0.8`）**
   - 目的：回应 maintainer 必然会问的“只在 `Zipf alpha = 1.0` 下好，流量更平坦时 CC 会不会精度崩塌？”（跑前记得把 `current-data/run_staged_1M_100_12b4` 改名备份，或稍后我给脚本加上 `_a0.8` 标签后缀）。
   ```bash
   ./topk-simulator/mvp/scripts/topk_bench.sh \
     --cases=M1,H1 --commands=1000000 --warmup=100000 --k=100 --alpha=0.8 \
     --cc-encoding=12b4 --cc-maxloop=0 \
     --no-wal-archive --fresh --no-smoke -y
   ```

**一句话收口**：补完这 3 组（总耗时约 15–20 分钟），你手上就齐了 **① 编码演进证据（`8b -> 16b -> 16b-narrow -> 12b4`）、② 布局选型主表（`512` vs `2048`、`Blob` vs `Slot+Scan` vs `Slot+Index`）、③ 多 `k` 扩展曲线（`k = 10 / 100 / 1000` 含大 `k` 拐点）、④ 分布鲁棒性校验（`alpha = 1.0` vs `0.8`）**，已经完全够格写出一份高说服力的正式 Kvrocks Proposal。至于多 TopK 实例并发压测，可以在 Proposal 定型后、落地 `src/types/redis_topk` PR 阶段作为端到端压测补充。

# +24
目前来看12b4是最稳的方案了。然后我只考虑k=100（因为这个工程上最常见）然后开始跑全量
- 考虑单topk实例，鲁棒性校验（2组）【2026年11月23日19:56:24】
已完成

- 考虑单topk实例，打穿rocksdb的改法，鲁棒性校验（2组）

- 考虑多topk实例 + 鲁棒性校验（2组）


# +25
给我补充下 RocksDB block_cache_size 和 write_buffer_size 是干什么的，怎么穿过rocksdb系统的，对我们的配置有何影响。现在你是mentor

**解答（Mentor 视角）**：

做存储层选型时，把这两个参数放进 RocksDB 的**写路径**和**读路径**里看，一下就透了。它们正好一写一读，管着 RocksDB 内存里的两大块地盘。

---

### 1. 它们在 RocksDB 里分别管什么

- **`write_buffer_size`（写缓冲区 / 单个 MemTable 上限，`kvrocks.conf` 第 841 行默认 `64 MiB`）**：
  - 管**写入端**。RocksDB 是 LSM-Tree，所有 `Put`/`Delete` 先追加写 WAL 保证不丢，然后直接写进内存里的活跃 **MemTable**（跳表）。
  - 单个 MemTable 写满 `write_buffer_size` 后，会冻结成 **Immutable MemTable**，由后台线程刷盘（Flush）生成 1 个 L0 层的 `.sst` 文件；同时新开 1 个活跃 MemTable 继续接写入（最多同时驻留 `max_write_buffer_number = 4` 个）。
- **`block_cache_size`（读缓存 / LRU Block Cache 上限，`kvrocks.conf` 第 806 行默认 `4096 MiB`）**：
  - 管**读取端**。`.sst` 文件落盘后是按 **16 KiByte Data Block**（`rocksdb.block_size 16384`）压缩存放的。
  - 当读请求在 MemTable 里没找到 key、必须去查磁盘 `.sst` 时，RocksDB 会把解压后的 Data Block（以及索引/布隆过滤器块，`cache_index_and_filter_blocks = yes`）放进 **Block Cache**。超过 `block_cache_size` 后，按 LRU 淘汰最久未使用的块。

---

### 2. 一条命令怎么穿过 RocksDB 系统

```text
写路径 (TOPK.ADD / INCRBY 的 WriteBatch):
  Put(key, val)
    ├──> [1] 追加写 WAL（顺序写，防宕机丢失）
    └──> [2] 写入 Active MemTable（上限 = write_buffer_size）
                │  写满触发冻结
                ▼
         Immutable MemTable ──(后台 Flush)──> L0 .sst 文件
                                                 │  达到 4 个 (level0_file_num_compaction_trigger)
                                                 ▼
                                          L0 -> L1 Compaction（合并去重旧版本）

读路径 (Get / MultiGet 读 Bucket 页或 Heap):
  Get(key)
    ├──> [1] 查 Active MemTable ────────── 命中直接返回（不走 Block Cache！）
    ├──> [2] 查 Immutable MemTable ─────── 命中直接返回
    └──> [3] 查各层 .sst（L0 -> L1 -> ...）
               ├──> 查 Block Cache（上限 = block_cache_size）── 命中返回（解压后内存读）
               └──> 未命中 ──> 读 OS Page Cache / 磁盘 .sst ──> 解压塞入 Block Cache
```

这里有一个新手最容易看晕的现象，顺手把你之前的数据串起来：
- **为什么单实例实测时 `M1`/`H1` 的 `block_cache_hit_ratio` 只有 `0.06–0.08`？**
  - 不是缓存命中率差，而是绝大多数热 key 的最新版本**在读路径第 `[1]` 步（MemTable）就直接命中返回了**，压根没走到第 `[3]` 步的 Block Cache。只有极少数冷页才落到 `.sst` 里查 Block Cache。

---

### 3. 对我们实验配置的 3 个直接影响

1. **`write_buffer_size` 决定“写放大何时暴露成真实磁盘 I/O 与 Compaction”**
   - `write_buffer_size` 越大，MemTable 越晚写满，同 key 的多次覆盖在内存里就被吸收掉，Flush 和 L0 Compaction 次数越少；反之越小，Flush 越频繁，写放大越早变成真实的磁盘写与后台 CPU 争抢。
   - **配置影响**：单实例只跑 100K 命令时总写入可能不到 64 MiB，连 1 次 Flush 都触发不了；所以单实例正式压测必须跑 `1M` 命令，或在多实例实验里把 `write_buffer_size` 调小到 `16 MiB`，让 Flush 和 Compaction 在几分钟内充分暴露。
2. **`block_cache_size` 决定“读放大（2 页 vs 7 页）会不会穿透到磁盘”**
   - 默认 `block_cache_size = 4096 MiB`（4 GiB），而 1 个 TopK 实例有效数据才 `64 KiByte`（相差 6 万倍），无论 `M1` 还是 `H1` 全部热在内存里，只能测出 CPU 和内存读差异。
   - **配置影响**：在单台 Kvrocks 上部署 `2000` 个 TopK 实例时，总有效工作集是 `2000 × 64 KiByte = 128 MiByte`。此时把 `block_cache_size` 设为 **`64 MiB`**（让工作集达到 Cache 的 **2 倍**），就能用单机极低成本逼出真实的 Block Cache LRU 淘汰和 SST 读穿透——这正是验证“线上内存放不下全部 TopK 时，CC（读 2 页）比 HK（读 7 页）抗穿透能力强多少”的关键条件。
3. **横向对比铁律**
   - 这两个参数属于**实验环境边界**，不是算法参数。同一组对比（例如 `M1` vs `H1`，或 `alpha = 1.0` vs `alpha = 0.8`）必须严格固定相同的 `block_cache_size` 与 `write_buffer_size`，并在 Proposal 的实验环境表里明文写清，审稿人一看就能判断你的压测有没有故意放水。


  # +26 
  看起来我的模拟器设计有误区？因为实际存储可能会影响Get效率，所以不能简单地按照成本模型计算？

**解答（Mentor 视角）**：**你的模拟器架构设计没有误区，反而恰恰规避了“只靠纸面成本模型拍板”的误区。**

### 1. 为什么不能“只按逻辑成本模型计算”

你的直觉很准：在 RocksDB 里，“1 次 `Get`”的真实耗时不是固定常数，取决于它落在哪一层：
- 命中 **Active MemTable**：约 `1–2 us`；
- 命中 **Block Cache**：约 `3–5 us`；
- 穿透到 **OS Page Cache / 磁盘 `.sst`**：约 `20–100+ us`（受 L0 文件数、解压与磁盘 I/O 影响）。

同样，1 次 `Put` 在前台只写 WAL 和 MemTable，真正代价延迟到后台 Flush 和 Compaction 才爆发。因此，**只数 `Get`/`Put` 次数确实无法直接算出线上真实 P50/P99 延迟**。

### 2. 为什么你的模拟器设计本身是对的

因为你设计的不是“纯逻辑计数器”，而是 **“逻辑 KV 成本（`KVStats`）+ 真实嵌入式 Kvrocks RocksDB 实测（`StorageMetrics`）”双层架构**：

1. **逻辑成本模型负责“解释因果 + 筛掉必败方案”**：
   - 它与机器、磁盘和缓存状态无关，能把复杂度直接摊开：例如 `M1` 每次 `ADD` 读 2 页写 1–2 页，`H1` 读 7 页写多页，`M2` 每条命令扫 100 槽产生 6,700 万次 `Get`。
   - **单调性通常成立**：逻辑读/写次数多出数倍的方案，在缓存穿透后不会反超逻辑次数少的方案，只会差距拉得更大。
2. **真实 RocksDB 层负责“校准权重 + 测量存储效应”**：
   - 把真实 `engine::Storage` 和 `kvrocks.conf` 接进来，直接测 P50 / P99、Block Cache 命中率和 Compaction 写字节，正好把你担心的“实际存储对 `Get`/`Put` 效率的影响”真实量了出来。

### 3. 此前唯一的测试盲区（且你已经主动补上了）

- 之前不是模拟器错了，而是**测试工况太单一**：只跑了“1 个 TopK 实例（64 KiByte）+ 默认 4 GiB Block Cache”，相当于只测了“数据 100% 热在 MemTable”的理想工况，没测到“穿盘”工况。
- 加上你刚落地的 **`--instances=2000` + `--block-cache-mb=64`** 多实例配置后，就同时覆盖了 **热工况（单实例）** 和 **穿盘工况（多实例超配缓存）** 两端。Proposal 里把“逻辑成本模型 + 热工况实测 + 多实例穿盘实测”三层数据并排摆出来，逻辑闭环就彻底严密了。

# +27
我看了下你在README中编写的多实例，似乎不是我想要的多实例？
我想要的是在KVRocks内产生多线程并发访问，是我的方向错了吗？实际我们不是这么用的吗？
从Redis的角度考虑，Redis是一个网络Actor多线程接请求然后单线程运行请求。我在思考KVRocks作为一个多线程执行模型，它也需要这样接请求才对（不过这似乎需要在server上更好做一些？）

**解答（Mentor 视角）**：**你的方向完全没错，而且准确抓住了 Kvrocks 与 Redis 执行模型的本质区别。**

### 1. Kvrocks 的真实并发模型 vs 当前模拟器的实现

- **Redis**：多线程处理网络 I/O，但命令执行仍是**单线程**。
- **Kvrocks 线上真实模型**：**多线程并行执行命令**（`kvrocks.conf` 第 40 行默认 `workers 8`）。8 个 worker 线程同时接请求并并行操作同一个 `engine::Storage`：
  - **不同 TopK key 之间**：在多个 worker 线程上真正并发读写 RocksDB，共享 WAL 写队列（Group Commit / `enable_pipelined_write`）、MemTable 和 Block Cache。
  - **同一个 TopK key 内部**：通过 Kvrocks 键级锁（`LockGuard`）串行化写操作，防止竞态覆盖。
- **当前模拟器 `--instances=2000` 做了什么、没做什么**：
  - 它实现了 **“单线程 + 多 key 实例”**——解决的是**缓存容量穿透**（让总工作集超过 `block_cache_size`，逼出真实 LRU 淘汰与 SST 读穿透）。
  - 它**还没有实现多线程并发**——因此测不到多核总 QPS、RocksDB WAL 写队列（Group Commit）争抢、Block Cache 分片锁竞争以及同 key 锁排队导致的 P99 抬升。这正是你觉得“不是我想要的多实例”的原因。

### 2. 多线程并发应该在模拟器做，还是在 Kvrocks Server 上做？

你的判断很准：**最真实的并发压测确实应该在 Kvrocks Server 上做**（覆盖网络收发、8 个 worker 调度、键级 `LockGuard` 和 RocksDB 完整链路）。不过按当前所处阶段，有两条路径可选：

| 路径 | 适用阶段 | 能测到什么 | 工程成本 |
|---|---|---|---|
| **路径 A：在模拟器加 `--threads=8`**（每 key 一把 mutex 或按 `inst % threads` 分片并发打同一个 `engine::Storage`） | **Proposal 选型阶段** | 不依赖接入 Server 命令层，即可提前测出 8 线程并发下 CC vs HK 的总 QPS、WAL 写放大争抢与 P99 尾延迟 | 低（仅改 `trace_runner.h` 与 `bench_main.cc`，约 100 行） |
| **路径 B：直接接入 Kvrocks Server，多客户端压测 `workers 8`** | **PR 落地验收阶段** | 100% 真实线上链路（网络协议 + worker 线程 + `LockGuard` + RocksDB） | 中（需先完成 `redis_topk.h/.cc` 与 `cmd_topk.cc` 接入） |

### 3. Mentor 建议

1. **Proposal 选型阶段**：
   - 先把单线程下的 **单实例（热工况）+ 2000 实例（穿盘工况）** 数据跑齐，用于公平、无线程调度噪声地拍板算法与存储布局（`M1 12b4` vs `H1`）。
   - 如果希望 Proposal 里直接带上“8 线程并发 QPS / P99”数据，我可以顺手给模拟器补一个 `--threads=<T>` 参数（模拟 Kvrocks `workers 8` + 键级锁并发访问同一 `engine::Storage`）。
2. **PR 实施阶段**：Proposal 拍板后，直接走**路径 B** 在真实 Kvrocks Server 上用多客户端压测 `workers 8`，作为最终合入 PR 的性能基线。

# +28
我有个疑问：为啥我线程拉到32了，这个命令直接是跑100万次命令，按理来说存储应该有消耗（我wsl挂在D盘，D盘空间会少）但是为啥看着我D盘几乎没啥变化呢

**解答**：这完全正常，不是没落盘，而是以下 4 个机制共同作用的结果：

1. **线程拉到 32 不会让总命令数翻 32 倍**：
   - 在 `topk-simulator/mvp/common/trace_runner.h` 中，多线程模式按 `base_cmds = total_main / num_threads` 将总命令数**平分**给各线程（32 线程跑 100 万条 = 每线程跑约 `31,250` 条），总写入量与单线程/8 线程处于同一量级，不会因为线程数增加而产生 32 倍磁盘占用。
2. **已关闭历史 WAL 归档，且 RocksDB 持续 Compaction 回收旧版本**：
   - 脚本生成临时 conf 将 `rocksdb.wal_ttl_seconds` 和 `rocksdb.wal_size_limit_mb` 设为 `0`，历史 WAL（`archive/*.log`）用完即删，不再像最早那样堆积几十 GB。
   - 2,000 个 TopK Key（每个 64 KiByte）的净有效数据上限只有 **128 MiByte**；即使累计触发了 `1.44 GB`（`M1`）或 `4.76 GB`（`H1`）的 Compaction 写入，旧 `.sst` 在合并后也会立即被删除，**磁盘峰值占用仅约 150–300 MB**。
3. **每组结束立即删除临时 DB 目录**：
   - `topk_bench.sh` 将临时 DB 目录建在 `/tmp/topk_sim_db_<RUN_TAG>.XXXXXX` 并传 `--keep-db="0"`，每跑完 1 组（`M1` 或 `H1`）就立刻 `rm -rf` 清理。
4. **WSL2 `ext4.vhdx` 虚拟磁盘的空间复用机制**：
   - `df -h /tmp` 显示 `/tmp` 与工作区同挂在 WSL2 的 ext4 虚拟磁盘（`/dev/sdd`，总容量 1007G、已用 72G）。
   - WSL2 在 D 盘上以动态扩展的 `ext4.vhdx` 文件存在：**此前你在 WSL 里删掉的 56 GB 旧 `run_db_full/M7` 等文件，在 `ext4.vhdx` 内部已经留出了大量空闲块**（WSL 不会自动把空块还给 Windows D 盘）。这次实验峰值写入几百 MB，直接复用 `ext4.vhdx` 内部的已有空闲块，因此 Windows 资源管理器里看到的 D 盘剩余空间几乎纹丝不动。

### 顺带核对：刚跑出的 8 线程 2,000 Key 穿盘数据已彻底打穿 RocksDB（非常漂亮）

数据来源：`topk-simulator/mvp/current-data/run_staged_1M_100_12b4_i2000_t8_bc64M/results_1M_100_12b4_i2000_t8_bc64M.csv`

| 方案 | `WriteBytes` (GiByte) | `Compact` (GiByte) | `Block Cache Hit` | 缓存未命中率（穿盘率） | `P50 / P99` (us) | `Recall` | `ARE` |
|---|---:|---:|---:|---:|---:|---:|---:|
| **`M1` (CC `12b4`)** | **`1.46`** | **`1.34`** | **`82.42%`** | **`17.58%`** | **`53.98 / 354.68`** | `1.0000` | `0.0000` |
| `H1` (HK) | `4.17` (**2.85×**) | `4.43` (**3.30×**) | `63.96%` | `36.04%` (**2.05×**) | `133.99 / 649.83` (**2.48× / 1.83×**) | `1.0000` | `0.0000` |

这组数据完美印证了此前关于形态 B 的全部纸面推演：打穿 Block Cache 后，**`H1` 的缓存未命中率飙升到 `M1` 的 2.05 倍、Compaction 真实磁盘写放大达 `M1` 的 3.30 倍、`P50` 延迟差距从热工况的 1.94× 进一步扩大到 2.48×**。

# +29
它这个kvrocks的这个info 和 warning 是啥

**解答**：终端里刷出来的 `INFO` 和 `WARNING`（`WARN`）是嵌入式 Kvrocks 注册给 RocksDB 的事件监听器（`kvrocks-cuckoo-pr3567/src/storage/event_listener.cc`）和存储启动流程（`src/storage/storage.cc`）打印的**引擎运行状态日志，都不是程序报错**。

### 1. 常见的 `INFO`（正常后台生命周期日志）

| 日志标签 | 源码位置 | 含义 |
|---|---|---|
| `[storage] Success to load the data from disk` | `storage.cc:410` | 本组独立的 RocksDB 实例打开成功。 |
| `[event_listener/flush_begin]` / `flush_completed` | `event_listener.cc:133–145` | 活跃 MemTable 写满（例如 16 MiB），后台线程正在将其刷盘生成 L0 `.sst` 文件。 |
| `[event_listener/compaction_begin]` / `compaction_completed` | `event_listener.cc:91–107` | L0 `.sst` 达到触发阈值（4 个），后台正在做 L0 → L1 合并去重，末尾带 `input bytes`、`output bytes` 和耗时 `elapsed(micro)`。 |
| `[event_listener/table_file_created]` / `table_file_deleted` | `event_listener.cc:186–195` | 新的 `.sst` 文件落盘生成，或合并完成后旧的 `.sst` 文件被删除（也就是你之前肉眼看到的 `.sst` “伸缩”）。 |

### 2. 常见的 `WARN`（最值得关注的压测信号）

高并发（如 8 / 32 线程）+ 小 `write_buffer_size`（16 MiB）下，终端最常出现的 `WARN` 是：

```text
[event_listener/stall_cond_changed] column family: default write stall condition was changed, from normal to delayed (或 stopped)
```

- **出处**：`kvrocks-cuckoo-pr3567/src/storage/event_listener.cc` 第 181 行。
- **含义（RocksDB Write Stall，写限速 / 写停顿）**：前台多线程写入速度**超过了后台 Flush / Compaction 的落盘消化速度**（Immutable MemTable 堆满 `max_write_buffer_number = 4`，或 L0 文件数达到 `level0_slowdown_writes_trigger` / `level0_stop_writes_trigger`）。RocksDB 主动把前台写请求减速（`delayed`）或短暂挂起（`stopped`），等后台把 `.sst` 消化完再恢复 `normal`。
- **对本次实验的价值**：这不是 bug，而是**写放大撞上 RocksDB 写墙的直接现场证据**——与形态 B 纸面推演一致，写入量更大的 `H1` 比 `M1` 更容易触发 `stall_cond_changed`，并直接反映为更高的 P99 尾延迟。

说明：如果你看到的是其他具体文本的 `WARN`（例如 `background_error` 或配置相关警告），把原文贴过来我再逐条核对。

# +30
你还记得heap-blob是怎么被捞回来的不，我记得有一次说这个方案有相当大问题

**解答**：这里先把之前容易混淆的两个“Blob”拆开，再回顾 `Heap-Blob` 从“被警惕”到“在 `k <= 100` 下胜出”的完整依据：

### 1. 先区分：被彻底淘汰的是 **`Bucket-Blob`**，不是 `Heap-Blob`

- **出现灾难性写放大、被直接淘汰的是 `Bucket-Blob`（`M7`–`M9`、`H7`–`H9`）**：它把整个 `64 KiByte` 计数数组塞进 1 条 KV 记录，每条 `ADD` 都要重写 `64 KiByte`，100 万条命令就写出 `50+ GiByte`（实测 `M7` 磁盘飙到 56 GB、P99 达 `3,769 us`）。
- **`Heap-Blob` 从未被一刀切淘汰**，早期对它的担忧是 **约束 R7（大 `k` 写放大风险）**：一旦 `k` 很大（如 `k = 1000`）或 `item` 很长，整块 `Heap-Blob` 超过 RocksDB 默认 `16 KiByte` 的 `block_size`，每次改榜重写整块会触发严重写放大。

### 2. `Heap-Blob` 在 `k <= 100` 下怎么靠实测“胜出”的

1. **体积远小于 `16 KiByte` 红线**：在主流 `k = 100`（13 Byte item）下，整块 `Heap-Blob` 仅约 **`2.5–2.9 KiByte`**（`k = 10` 时仅 ~300 Byte），完全落在单个 `16 KiByte` Data Block 内，写放大很温和。
2. **读写频次不对称，对手读放大太重**：每条 `ADD` 都要查榜（读），但稳态下只有少数热更新才会改榜（写）。`Heap-Blob` 查榜只需 **1 次 `Get`**（`M1` 共 `1.06M` 次），而：
   - `Heap-Slot + Scan`（`M2`）把 `Gets` 拉爆到 **`66.68M`–`81.49M`**（63–66 倍），P50 慢了 7 倍；
   - `Heap-Slot + Index`（`M3`）因 CC 底层是无序槽表，冷 key 未命中索引时仍须全扫 101 槽找最小值，`Gets` 仍有 **`48.99M`–`69.43M`**，P50 反而比 `M1` 慢 6–7 倍。
3. **工程零复杂度与零 Tombstone**：`Heap-Blob` 单 key 原子读写，不需要维护二级索引一致性，也不会产生索引删除 Tombstone（`Deletes = 0`）。

### 3. 它的“大问题”依然存在，但我们用实测划出了清晰的拐点边界

`archive/run_staged_1M_500_12b4` 与 `run_staged_1M_1000_12b4` 完整验证了早期担忧的边界：
- `k = 100`：`Heap-Blob` ~2.9 KiByte，`M1` `WriteBytes = 1.56 GiByte`、`P50 = 13.27 us` → **`Heap-Blob` 完胜**。
- `k = 500`：`Heap-Blob` ~14.5 KiByte（逼近 `16 KiByte`），`M1` `WriteBytes` 涨至 `6.82 GiByte`（`M3` 仅 `0.64 GiByte` 且 `P50` 降为 `22.36 us`）→ **拐点出现**。
- `k = 1000`：`Heap-Blob` ~29 KiByte（超过 `16 KiByte`），`M1` `WriteBytes` 飙升至 `14.27 GiByte`、`P50 = 49.13 us`。

因此 Proposal 里的结论非常严谨：**`Heap-Blob` 不是无条件最优，而是在 `k <= 100`（Blob 远小于 16 KiByte `block_size`）下的最优选；若未来扩展超大 `k`（如 `k >= 500`），应切到带 O(1) 最小值索引的逐槽结构（如最小堆 + Index 或 ZSet 双键模型）。**

---

### 顺带核对：刚跑出的 10M 命令 / 32 线程 / 2,000 Key 穿盘极限数据

数据来源：`topk-simulator/mvp/current-data/run_staged_10M_100_12b4_a1.2_i2000_t32_bc64M/results_10M_100_12b4_a1.2_i2000_t32_bc64M.csv`

| 方案 | `WriteBytes` (GiByte) | `Compact` (GiByte) | `Block Cache Hit` | 缓存未命中率（穿盘率） | `P50 / P99` (us) | `Recall` | `ARE` |
|---|---:|---:|---:|---:|---:|---:|---:|
| **`M1` (CC `12b4`)** | **`23.10`** | **`25.70`** | **`80.90%`** | **`19.10%`** | **`679.45 / 2446.38`** | **`1.0000`** | **`0.0000`** |
| `H1` (HK) | `51.51` (**2.23×**) | `74.96` (**2.92×**) | `52.65%` | `47.35%` (**2.48×**) | `1481.64 / 4881.92` (**2.18× / 2.00×**) | `1.0000` | `0.0017` |

在 32 线程、1000 万命令的高压穿盘稳态下，`M1` 的 Compaction 真实磁盘写比 `H1` 少了近 **50 GiByte**（`25.70` vs `74.96 GiByte`），穿盘未命中率不到 `H1` 的一半（`19.10%` vs `47.35%`），P50 与 P99 均不到 `H1` 的一半，同时保持 `Recall = 1.0000`、`ARE = 0.0000`。这份数据放在 Proposal 里极具说服力。