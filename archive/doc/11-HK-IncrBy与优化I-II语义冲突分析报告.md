# HK IncrBy 与优化 I / II 语义冲突分析报告

## 结论

1. `HeavyKeeper::IncrBy(item, n)` 在 `n > 1` 时与优化 I、优化 II 存在语义冲突，会导致堆外高频元素跨过入堆门槛后无法进入最小堆。
2. 当前仓库的基准压测默认 `incrby_ratio = 0.00`，只执行 `kAdd`（`n = 1`），现有压测精度不受该问题影响。
3. 启用 `kIncrBy` 且单次增量 `n > 1` 时，HK（HeavyKeeper）的 Top-K 召回率与计数精度会被拉低。

## 1. 代码机制与冲突成因

冲突源于 `HeavyKeeper::IncrBy(item, n)` 的一次性累加实现与优化 I、优化 II 的单次加 1 前提不匹配。

- **空桶与指纹命中路径一次性加 `n`**：在 `hk/heavy_keeper.h` 第 369–384 行中，空桶分支直接写入 `b.count = n`；指纹命中分支在满足 `in_heap || b.count <= heap_min` 时一次执行 `SaturatingAdd(b.count, n)`。仅指纹冲突分支（第 390–406 行）按 `rem = n` 逐次循环尝试衰减。
- **优化 I 依赖单次加 1 经过 `heap_min + 1`**：在 `hk/heavy_keeper.h` 第 463–465 行中，满堆时仅在 `top.count == 0` 或 `max_count - top.count == 1` 时替换堆顶。该条件对齐 RedisBloom `src/topk.c` 第 383 行的单次加 1 路径，假设堆外元素每次只增加 1，必然经过 `heap_min + 1`。
- **优化 II 跳过堆外高计数桶的累加与写回**：在 `hk/heavy_keeper.h` 第 377–384 行中，指纹命中时仅在 `in_heap || b.count <= heap_min` 时累加计数并调用 `WriteCell`。堆外元素的桶计数大于 `heap_min` 时，优化 II 跳过累加和写回，用于抑制指纹冲突或残留高计数继续膨胀，同时减少无效写回。

当 `IncrBy(item, n)` 传入 `n > 1` 且一次跨越 `heap_min + 1` 时，优化 I 会把该高频元素挡在堆外。随后对该元素再次调用 `Add` 或 `IncrBy` 时，优化 II 会因为 `b.count > heap_min` 跳过累加与写回，该元素持续留在堆外。

## 2. 触发路径与测试用例对照

`TestHK4OptIIAndHeapUpdateSemantics` 第 1 项（`tests/stage3_hk_test.cc` 第 479–519 行）通过 `IncrBy(item_b, 20)` 触发上述跨步，构造出堆外元素计数大于 `heap_min` 的前置状态。

执行步骤如下：

1. 构造 `k = 1`、`width = 64`、`depth = 1` 的实例，并用循环挑选与 `"a"` 落在不同桶的 `item_b`，保证 `"a"` 与 `item_b` 无哈希冲突。
2. 调用 `IncrBy("a", 10)`：`"a"` 写入自身桶并进入最小堆，`heap_min = 10`。
3. 调用 `IncrBy(item_b, 20)`：`item_b` 落入独立空桶，桶计数从 0 直接跳到 20，跨过 `heap_min + 1 = 11`。因 `20 - 10 != 1`，优化 I 不替换堆顶，`"a"(10)` 留在堆内，`item_b(20)` 留在堆外。
4. 调用 `IncrBy(item_b, 1)`：算法读取 `item_b` 自己的桶，指纹命中 `item_b` 本身，且 `in_heap == false`、`20 > heap_min(10)`。优化 II 跳过累加与 `WriteCell`，产生 0 次 `Put`，`item_b` 仍无法进入堆。

说明：在该用例中，优化 II 不动作的原因是 `item_b` 不在堆中且自身桶计数大于 `heap_min`。`"a"` 与 `item_b` 位于不同桶，不存在哈希冲突，算法也不会修改 `"a"` 的计数。

## 3. 对精度与基准压测的影响范围

当前仓库的基准压测不受该问题影响，但启用 `kIncrBy`（`n > 1`）的负载会低估 HK 精度。

| 配置或代码位置 | 当前值或行为 | 影响 |
|---|---|---|
| `common/trace_runner.h` 第 73 行 | `WorkloadConfig::incrby_ratio = 0.00` | 默认不生成 `kIncrBy` 命令 |
| `common/trace_runner.h` 第 77 行 | `WorkloadConfig::incrby_max = 10` | 启用 `kIncrBy` 后单次增量范围为 `1` 到 `10` |
| `bench_main.cc` 第 486–497 行 | 默认负载与 `read-heavy` 负载均未改写 `incrby_ratio` | 现有基准压测的写命令全部为 `kAdd`（`n = 1`），不触发跨步 |

注意：将 `incrby_ratio` 设为大于 0，或在业务流量中使用 `TOPK.INCRBY` 传入大于 1 的增量时，堆外高频元素跨过 `heap_min + 1` 后无法替换堆顶，且后续 `Add` 会被优化 II 跳过，导致 HK 召回率与计数精度偏低。

## 4. 可选修复方向

要使 `HeavyKeeper::IncrBy(item, n)` 符合 Top-K 语义，需要消除一次性加 `n` 与优化 I 严格判等条件的错配。

- **方案 A（拆分增量）**：当堆外元素的本次增量跨越 `heap_min` 时，先累加至 `heap_min + 1` 触发优化 I 替换堆顶，再将剩余增量累加到桶与堆内；或按 `n` 次加 1 依次执行。
- **方案 B（调整优化 I 判定）**：区分“调用前桶计数已大于 `heap_min`”与“调用前桶计数不超过 `heap_min`、累加 `n` 后超过 `heap_min`”。后一种情况允许替换堆顶，前一种情况仍受优化 II 保护而不替换。

说明：若修改 `HeavyKeeper::IncrBy` 的跨步语义，`tests/stage3_hk_test.cc` 中 `TestHK4OptIIAndHeapUpdateSemantics` 第 1 项需要改为直接预置堆外高计数桶（与第 1b 项一致），不再依赖 `IncrBy(item_b, 20)` 跳步构造前置状态。
