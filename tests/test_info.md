# 阶段 1 自测数据源清单

日期：2026-11-22
范围：`topk-simulator/mvp/tests/stage1_test.cc` 中 4 组自测用例使用的全部输入数据、参数配置与断言基准。

## 1 结论

阶段 1 自测全部使用代码内联的确定性构造数据，不依赖外部磁盘数据集文件。4 组用例分别验证 `Heap-Blob`、`Heap-Slot`、`Index` 二级索引与流式 `ZipfCommandStream` / `ExactTopKOracle`，均在 `stage1_test` 中编译并通过。

## 2 数据源总表

| 用例名 | 验证对象 | 数据源类型 | 数据规模与关键参数 | 验证口径 |
|---|---|---|---|---|
| `TestHeapBlob` | `HeapBlobLayout` 打包读写与全空删除 | 代码内联静态字符串 | 3 个变长槽（5 B、16 B、1 B）；`Geometry{64, 8, 512}` | 写 3 槽仅 1 次 `Put`；跨命令读 3 槽仅 1 次 `Get`；写相同值 0 次 `Put`；全清空 1 次 `Delete` |
| `TestHeapSlot` | `HeapSlotLayout` 按槽读写与脏槽过滤 | 代码内联静态字符串 | 3 个槽（6 B、6 B、6 B）+ 1 次修改（14 B）；`Geometry{64, 8, 512}` | 首次写 3 槽 3 次 `Put`；仅改 slot 1 新增 1 次 `Put`；清空 slot 2 触发 1 次 `Delete` |
| `TestHeapIndex` | `'I' + item => 4 B slot_index` 二级索引 | 代码内联静态键值对 | 1 个命中键 `"hot_item"`（槽 3 -> 槽 1）、1 个缺失键 `"missing_item"` | 首次写槽+索引 2 次 `Put`；跨命令点查命中；无前置读直接 `DeleteIndex` 触发 1 次 `Delete` |
| `TestZipfStreamAndOracle` | `ZipfCommandStream` 与 `ExactTopKOracle` | 固定种子合成 Zipf 流 + 内联手算频次表 | Zipf 流：2000 条主命令 + 1 条 `RESERVE` + 1 条 `LIST`；Oracle：4 个元素 | `Reset` 后 2002 条命令逐条一致；Oracle 算出 Recall = 0.5、Precision = 0.5、ARE = 0.1 |

## 3 各用例数据源明细

### 3.1 `TestHeapBlob`

- **顶层键与版本**：`ns_key = "test_heap_blob"`，`version = 1`。
- **几何参数**：`total_cells = 64`，`cell_bytes = 8`，`page_size = 512`。
- **输入数据**：（体现出是变长的）
  - 槽 0：`"alpha"`（5 B）
  - 槽 1：`"beta_longer_item"`（16 B）
  - 槽 2：`"g"`（1 B）
  - 越界探测槽：槽 5（预期返回空串）
- **清空序列**：依次将槽 0、1、2 写入空串 `""`，验证已有 `'H'` 记录转为 `Delete`。

### 3.2 `TestHeapSlot`

- **顶层键与版本**：`ns_key = "test_heap_slot"`，`version = 1`。
- **几何参数**：`total_cells = 64`，`cell_bytes = 8`，`page_size = 512`。
- **输入数据**：
  - 初始写入：槽 0 = `"slot_0"`，槽 1 = `"slot_1"`，槽 2 = `"slot_2"`。
  - 更新写入：槽 0 原值重写 `"slot_0"`（验证不标脏），槽 1 改为 `"slot_1_updated"`。
  - 删除写入：槽 2 写空串 `""`（验证转为 `Delete`）。

### 3.3 `TestHeapIndex`

- **顶层键与版本**：`ns_key = "test_heap_index"`，`version = 1`。
- **几何参数**：`total_cells = 64`，`cell_bytes = 8`，`page_size = 512`。
- **输入数据**：
  - 初始写入：槽 3 = `"hot_item"`，索引 `"hot_item" => 3`。
  - 点查测试：查询 `"hot_item"`（预期命中 3）与 `"missing_item"`（预期 `std::nullopt`）。
  - 更新测试：索引 `"hot_item" => 1`。
  - 删除测试：在新命令级 `TopKStore` 中跳过 `ReadIndex`，直接调用 `DeleteIndex("hot_item")`，验证 `FlushTo` 仍发出 `Delete`。

### 3.4 `TestZipfStreamAndOracle`

- **Zipf 流配置（`WorkloadConfig`）**：
  - `total_commands = 2000`（加上首条 `RESERVE` 与末条 `LIST` 共 2002 条）
  - `universe_size = 500`（排名 `1..500`，元素格式 `"z" + rank` 并用 `'_'` 补齐）
  - `zipf_alpha = 1.0`
  - `item_len = 13`（单位：B，与 CAIDA `KEY_LEN = 13` 一致）
  - 命令配比：`add_ratio = 0.90`，`incrby_ratio = 0.00`，`query_ratio = 0.05`，`count_ratio = 0.04`，`list_ratio = 0.01`
  - `workload_seed = 42`
- **Oracle 手算数据源**：
  - 输入命令：`INCRBY`，元素 `{"a", "b", "c", "d"}`，增量 `{10, 5, 2, 1}`。
  - 参数：`k = 2`（真实 Top-2 为 `{"a", "b"}`）。
  - 模拟预测榜单：`{("a", 12), ("c", 2)}`。
  - 理论真值：`Recall = 1 / 2 = 0.5`，`Precision = 1 / 2 = 0.5`，`ARE = (|12 - 10| / 10 + |2 - 2| / 2) / 2 = 0.1`。

## 4 后续阶段数据源扩展说明

- **阶段 2–3（逻辑对比验证档）**：沿用 `ZipfCommandStream`，把 `total_commands` 设为 `100000`、`universe_size` 设为 `100000`，验证 CC（M1–M9）与 HK（H1–H9）的精度一致性和逻辑 `KVStats`。
- **阶段 4（嵌入式 RocksDB 压测档）**：把 `total_commands` 调至 `1000000`–`10000000`，并预留流式 CAIDA 13 B 真实网络流读取器，触发真实 SST compaction 与 block cache 淘汰。
