# Cuckoo Counter Top-K 接入 Redis（RedisBloom 模块）设计方案

状态：待审阅（未修改代码、未执行编译）  
参考基线：`topk-simulator/material/algo/CuckooCounter/CC_R2_Final/Redis/RedisBloom/`（RedisBloom 2.2.13 + Redis 6.2.6）  
算法基线：`topk-simulator/mvp/cc/` 已验证胜出的 **CC `12b4`** 编码与 Top-K 逻辑

---

## 1. 目标与边界

本方案用于在 Redis 中以 Redis Module 形式接入**完整的 Cuckoo Counter Top-K 数据结构**，达到两个目的：

1. 补齐论文原仓库 `CC_R2_Final/Redis/RedisBloom` 中仅实现纯频次（`cc.create` / `cc.insert` / `cc.query`）、缺少 Top-K 榜单层与完整命令集的缺口。
2. 在同一台 `redis-server` 内，让 **Cuckoo Counter Top-K（`CCTOPK.*`）** 与 RedisBloom 原生 **HeavyKeeper Top-K（`TOPK.*`）** 同进程并存，便于开展同等内存预算下的端到端吞吐、延迟、内存与精度对照实验。

本方案不改动 `kvrocks-cuckoo-pr3567` 与 `topk-simulator/mvp` 模拟器代码。

---

## 2. 论文原版 `rm_cc.c` 的问题与避坑清单

论文仓库现有 `src/cc.c` 与 `src/rm_cc.c` 存在多处严重缺陷，本次接入**不沿用 `rm_cc.c` 为模板，改以 `rm_topk.c` 为外壳蓝本重写独立模块 `cctopk`**：

| 序号 | 原版 `cc.c` / `rm_cc.c` 问题 | 实际后果 | 新模块 `cctopk` 处理方式 |
|---|---|---|---|
| 1 | 无 Top-K 榜单结构，不存元素字符串 | 无法执行 `LIST` / `QUERY` / 挤出返回 | 新增完整 Top-K 榜单层，支持 `RESERVE / ADD / INCRBY / QUERY / COUNT / LIST / INFO` |
| 2 | 结构体写死 `node HK[2][100010][4]` | 单键固定占 6.1 MiByte，与 `WIDTH` 无关 | 按 `2 × width × 16 Byte` 动态分配，64 KiByte 预算仅占约 70 KiByte |
| 3 | `CCS_Destroy` 对内嵌数组成员调用 `free` | 执行 `DEL` / `FLUSHALL` / 过期时进程崩溃 | 严格一一对应释放动态指针，杜绝非法 `free` |
| 4 | 注释掉 `#define REDIS_MODULE_TARGET` | 内存绕过 `used_memory` 与 `maxmemory` / `deny-oom` | 强制启用 `REDIS_MODULE_TARGET`，全路径走 `RedisModule_Calloc/Free` |
| 5 | `CCS_IncrBy` / `CCS_Query` 用 `strlen(item)` | 非二进制安全，含 `\0` 的 key 会发生截断碰撞 | 全路径显式传递并使用 `itemlen` |
| 6 | 已有元素再次 `CCS_IncrBy` 时写死只 `+1` | 无法正确支持 `INCRBY` 任意正整数增量 | 支持任意正整数 `increment` 正确累加与溢位迁移 |
| 7 | `rm_cc.c` 重复注册 `test.test` 命令 | 模块加载中途返回 `REDISMODULE_ERR` | 移除调试命令注册，仅注册正式 `CCTOPK.*` 命令 |

---

## 3. 核心数据结构与内存布局

### 3.1 计数层：CC `12b4` 紧致 16 Byte Bucket

直接复用我们在 Kvrocks 模拟器中经过多轮实验验证胜出的 **`12b4` 编码**：

- **数组形态**：2 个桶数组 `array[0]` 与 `array[1]`，每个数组包含 `width` 个 Bucket（要求 `width` 为 2 的幂，便于位掩码取模 `hash & (width - 1)`）。
- **单 Bucket 布局（固定 16 Byte，4 槽）**：
  - 4 个 12 Bit 指纹（共 48 Bit = 6 Byte，保留 `fp = 0` 表示空槽，有效指纹范围 `1..4095`）。
  - 4 个分级计数器（共 80 Bit = 10 Byte）：
    - `entry[0]`：8 Bit 计数器（上限 `255`）
    - `entry[1]`：8 Bit 计数器（上限 `255`）
    - `entry[2]`：32 Bit 计数器（上限 `4,294,967,295`）
    - `entry[3]`：32 Bit 计数器（上限 `4,294,967,295`）
  - 总大小 `6 + 10 = 16 Byte`，与 64 Byte CPU Cache Line 精确整除（1 条 Cache Line 容纳 4 个 Bucket），无额外对齐填充。
- **溢出与迁移策略**：
  - 桶内优先复用同指纹槽或空槽；若低阶 8 Bit 槽（`entry[0]` / `entry[1]`）即将溢出（`> 255`），按 CC 溢出规则优先向同桶高阶 32 Bit 槽（`entry[2]` / `entry[3]`）晋升，或向另一数组对应桶迁移。
  - 支持可配置 `maxloop`（默认 `0` 表示仅单跳不循环踢出，与当前 `M1` 最佳配置一致；可设为正整数开启有限步 cuckoo 踢出）。
- **哈希函数**：
  - 复用 RedisBloom 自带 `contrib/MurmurHash2.h` 中的 `MurmurHash64A`（64 Bit 输出），按 `(item, itemlen)` 计算二进制安全哈希，拆分得出 `h1`、`h2` 桶下标与 12 Bit 非零指纹 `fp`（避免原版 32 Bit 哈希截断）。

### 3.2 Top-K 榜单层（纯内存优化）

Redis 是纯内存引擎，不存在 RocksDB 跨页 I/O 问题，榜单层采用 **最小堆 + 开放定址哈希索引**：

- **最小堆（`heap[0..k-1]`）**：
  - 每槽保存 `{ char *item; uint32_t itemlen; uint32_t fp; uint32_t count; }`。
  - `heap[0]` 始终为当前 Top-K 最小值，冷元素判定 `est_count <= heap[0].count` 为 **`O(1)`**。
- **开放定址索引表（`index`，容量取 `>= 2 * k` 的最小 2 的幂）**：
  - 映射 `(item, itemlen) -> heap_slot_idx`，查询元素是否已在榜内为 **`O(1)`**。
  - 堆执行 `sift_up` / `sift_down` 交换父子节点时，同步更新这两个元素的索引槽位，单次改榜复杂度 **`O(log k)`**。
- **与 `TOPK.ADD` 语义一致的挤出返回**：
  - 当新元素 `est_count > heap[0].count` 且堆已满时，返回被替换出的 `heap[0].item`（含长度）给命令层作为回复，并在回复后释放临时副本。

### 3.3 内存占用估算（以 64 KiByte 计数预算、`k = 100`、13 Byte item 为例）

| 组件 | 占用大小 | 说明 |
|---|---|---|
| 计数层 Bucket 数组 | `2 × 2048 × 16 Byte = 65,536 Byte`（64 KiByte） | 与模拟器 `M1` 完全一致 |
| 最小堆数组（100 槽） | `100 × 24 Byte = 2,400 Byte` | 64 Bit 指针 + 长度 + fp + count |
| 开放定址索引表（256 槽） | `256 × 8 Byte ≈ 2,048 Byte` | `O(1)` 查榜 |
| 100 个元素字符串拷贝 | `≈ 1,300 Byte` | 按 `itemlen` 精确分配 |
| 元数据结构体 | `≈ 128 Byte` | 参数与指针 |
| **合计** | **≈ 71.4 KiByte** | 较论文原版 6.1 MiByte 节省 **98.8%** |

---

## 4. 命令集与语义设计

采用独立命令前缀 **`CCTOPK.*`**，参数风格与返回格式尽量对齐 RedisBloom `TOPK.*`：

| 命令 | 语法 | 标志 | 返回值与语义 |
|---|---|---|---|
| `CCTOPK.RESERVE` | `CCTOPK.RESERVE key k [width [maxloop]]` | `write deny-oom` | 创建结构，返回 `OK`。`width` 缺省按 `k` 推导为 2 的幂（如默认 `2048`），`maxloop` 缺省 `0`。键已存在返回错误。 |
| `CCTOPK.ADD` | `CCTOPK.ADD key item [item ...]` | `write deny-oom` | 逐个插入 `item`（增量 1），返回等长数组：未挤出元素返回 `nil`，挤出时返回被淘汰的二进制安全字符串。 |
| `CCTOPK.INCRBY` | `CCTOPK.INCRBY key item incr [item incr ...]` | `write deny-oom` | 按正整数 `incr` 增加频次，返回格式同 `CCTOPK.ADD`。 |
| `CCTOPK.QUERY` | `CCTOPK.QUERY key item [item ...]` | `readonly` | 返回 `0` / `1` 数组，表示每个 `item` 当前是否在 Top-K 榜单内。 |
| `CCTOPK.COUNT` | `CCTOPK.COUNT key item [item ...]` | `readonly` | 返回每个 `item` 的估计频次整数数组（修正 `rm_topk.c` 误标为 `write` 的问题）。 |
| `CCTOPK.LIST` | `CCTOPK.LIST key [WITHCOUNT]` | `readonly` | 按估计频次降序返回当前 Top-K 元素；带 `WITHCOUNT` 时交替返回 `item, count`。 |
| `CCTOPK.INFO` | `CCTOPK.INFO key` | `readonly` | 返回键值数组：`k`、`width`、`depth`（固定 2）、`maxloop`、`encoding`（`12b4`）、`heap_size`。 |

---

## 5. Redis Module 生命周期对接

1. **模块数据类型注册**：
   - 调用 `RedisModule_CreateDataType(ctx, "CCTopK-T0", CCTOPK_ENC_VER, &tm)`（类型名严格 9 字符，`CCTOPK_ENC_VER = 1`）。
2. **复制与 AOF**：
   - `CCTOPK.RESERVE`、`CCTOPK.ADD`、`CCTOPK.INCRBY` 成功后调用 `RedisModule_ReplicateVerbatim(ctx)`。
   - `aof_rewrite` 回调使用 `RMUtil_DefaultAofRewrite`。
3. **RDB 持久化（`rdb_save` / `rdb_load`）**：
   - `rdb_save` 依次写入：`k`、`width`、`maxloop`、`heap_size`、计数层原始字节流（`2 × width × 16 Byte`）、以及 `heap_size` 条榜单记录 `(count, fp, itemlen, item_bytes)`（直接用 `RedisModule_SaveStringBuffer(io, item, itemlen)`，二进制安全）。
   - `rdb_load` 校验 `encver <= CCTOPK_ENC_VER` 及 Bucket 字节长度一致性，加载堆元素后在内存中重建 `O(1)` 哈希索引表。
4. **内存统计与释放**：
   - `mem_usage`：返回 `sizeof(CCTopK) + buckets_bytes + heap_bytes + index_bytes + sum(itemlen)`。
   - `free`：先遍历释放所有 `heap[i].item`，再依次释放 `heap`、`index`、`buckets`，最后释放 `CCTopK` 根对象。

---

## 6. 代码改动范围

拟采用最小侵入改动，不破坏 RedisBloom 原有模块：

- **新增文件（核心实现与外壳）**：
  - `src/cctopk.h` / `src/cctopk.c`：CC `12b4` 计数层 + 最小堆与索引表算法实现（纯 C99，便于直接链接入 RedisBloom）。
  - `src/rm_cctopk.h` / `src/rm_cctopk.c`：Redis Module 命令处理、RDB 存取、`mem_usage`、`free` 与 `CCTopKModule_onLoad`。
- **修改文件（仅 2 处）**：
  - `src/rebloom.c`：引入 `rm_cctopk.h`，在 `RedisModule_OnLoad` 中调用 `CCTopKModule_onLoad(ctx, argv, argc)` 并检查返回值。
  - `Makefile`：`DEPS` 中加入 `$(SRCDIR)/rm_cctopk.o` 与 `$(SRCDIR)/cctopk.o`。
- **新增测试与对照脚本**：
  - `tests/cctopk.py`：功能、边界、二进制安全、RDB 持久化与 `MEMORY USAGE` / `DEL` 回归测试。
  - 同进程压测脚本：在单实例 `redis-server` 上对比 `CCTOPK.ADD` vs `TOPK.ADD`（同 64 KiByte 计数预算、`k = 100`、Zipf `alpha = 1.0 / 0.8`）的 QPS、P50/P99 延迟、内存与 `Recall` / `ARE`。

---

## 7. 实施与验证步骤（待审阅通过后执行）

1. **步骤 1（环境准备）**：按审阅结论确定开发目录（独立拷贝目录或原地目录），解压并编译 `redis-6.2.6`（经你确认后再编译）。
2. **步骤 2（实现算法层）**：编写 `src/cctopk.h` 与 `src/cctopk.c`，先写轻量 C 单元测试验证 `12b4` 编解码、溢出迁移、最小堆与索引一致性及无内存泄漏。
3. **步骤 3（接入模块外壳）**：编写 `src/rm_cctopk.h` / `src/rm_cctopk.c`，挂载到 `src/rebloom.c` 与 `Makefile`，编译产出 `redisbloom.so`。
4. **步骤 4（功能与稳定性验收）**：启动 `redis-server --loadmodule ./redisbloom.so`，验证全部 7 条 `CCTOPK.*` 命令、含 `\0` 字符串、`MEMORY USAGE`、`DEL`/`FLUSHALL` 稳定性以及 `SAVE` 重启后 RDB 恢复一致性。
5. **步骤 5（同进程横向对比）**：在同一 `redis-server` 下跑 `CCTOPK.*` vs `TOPK.*` 的 Zipf 压测，收集 QPS、延迟、内存和 `Recall` / `ARE` 数据。

---

## 8. 待你审阅拍板的 4 个问题

1. **开发目录位置**：
   - **推荐**：在独立目录（如 `topk-simulator/redis-cc/`）从 `CC_R2_Final/Redis/` 拷贝一份 `RedisBloom` 与 `redis-6.2.6` 来开发，保持 `topk-simulator/material/` 原始论文材料干净只读。
   - 备选：直接在 `topk-simulator/material/algo/CuckooCounter/CC_R2_Final/Redis/RedisBloom/` 原地修改。
2. **命令命名方式**：
   - **推荐**：使用独立前缀 `CCTOPK.*`，保留原生 `TOPK.*`（HeavyKeeper）以便同进程直接横向对比。
   - 备选：直接覆盖替换 `TOPK.*` 命令。
3. **`CCTOPK.RESERVE` 参数设计**：
   - **推荐**：`CCTOPK.RESERVE key k [width [maxloop]]`（语义直接对应 CC 参数）。
   - 备选：额外兼容 `TOPK.RESERVE` 的 4 参数形式以便无缝复用外部客户端脚本。
4. **是否顺手修复原仓库 `rm_cc.c` 的 `test.test` 重复注册问题**：
   - 当前 `src/rebloom.c` 会调用原 `CCModule_onLoad`，里面因重复注册 `test.test` 会返回错误（虽然 `rebloom.c` 忽略了返回值）。是否保留不动，还是顺手移除那一行重复注册？
