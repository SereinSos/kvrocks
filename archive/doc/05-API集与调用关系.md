# TopK 联合优化模拟器 API 集与调用关系

本文档依据 `/home/kurisu/kvrocks-dev/topk-simulator/mvp` 源码，列出项目各模块的公开 API、公开常量、构建接口、CLI（命令行界面）接口与脚本函数，并标注每个 API 的调用方（Caller）与被调方（Callee）。

收录口径：
- 各模块主表列出全部对外公开函数、类方法、C++20 concept、结构体/枚举与 `constexpr` 常量接口。
- 内部命名空间（`*_detail`）中，承担核心算法/统计/校准逻辑的辅助 API（`runner_detail`、`cf_cal_detail`、`cc_detail`）在所属模块显式单列；纯大端整数编解码与哈希底层辅助（`heap_fixed_detail`、`store_detail`、`cc_meta_detail`、`hk_meta_detail`、`pr3242_detail`）在主表 Callee 中逐项引用，不单独建表展开。

## 1. 模块分层与调用总览

本项目采用 5 层解耦结构：入口与脚本层驱动负载与命令执行层，命令执行层调用算法层与存储包装层，存储包装层经由布局策略与键值（KV）适配层访问嵌入式 Kvrocks / RocksDB 或内存桩。

```mermaid
flowchart TD
  S["脚本层 scripts/ch/ & scripts/en/\ntopk_bench.sh / plot_bench_csv.py / parse_rocksdb_log.py"]
  E["入口层\nmain.cc / bench_main.cc"]
  T["测试层\ntests/stage1..4_*test.cc"]
  R["执行与驱动层\nexecute_topk.h / trace_runner.h"]
  CC["CC 算法与校准\ncc_metadata.h / cuckoo_counter.h / cf_calibration.h"]
  HK["HK 算法与校准\nhk_metadata.h / heavy_keeper.h / pr3242_layouts.h / hk_calibration.h"]
  ST["存储包装层\ntopk_store.h"]
  LY["布局与格式\nlayouts.h / heap_fixed.h"]
  KV["KV 适配与基础类型\nkv_adapter.h / rocksdb_stub.h"]
  DB["外部后端（TOPK_SIM_USE_ROCKSDB=1）\nKvrocks engine::Storage / RocksDB / CuckooPageCache"]

  S --> E
  E --> R
  E --> CC
  E --> HK
  T --> R
  T --> CC
  T --> HK
  T --> ST
  T --> LY
  T --> KV
  R --> CC
  R --> HK
  R --> ST
  R --> KV
  CC --> ST
  CC --> LY
  CC --> KV
  HK --> ST
  HK --> LY
  HK --> KV
  ST --> LY
  ST --> KV
  KV --> DB
```

---

## 2. 底层基础类型与 KV 适配层

### 2.1 `common/rocksdb_stub.h`

当未定义 `TOPK_SIM_USE_ROCKSDB` 时，提供与 RocksDB 公开头文件同名的占位类型；定义 `TOPK_SIM_USE_ROCKSDB=1` 时切换为真实 `<rocksdb/slice.h>`、`<rocksdb/status.h>`、`<rocksdb/write_batch_base.h>`。

| API / 类型 | 作用 | Caller（调用方） | Callee（被调方） |
|---|---|---|---|
| `rocksdb::Slice`（构造、`data()`、`size()`、`empty()`、`ToString()`） | 二进制字节切片视图 | 显式引用：`common/kv_adapter.h`、`common/heap_fixed.h`、`common/topk_store.h`、`common/execute_topk.h`、`cc/cc_metadata.h`、`cc/cf_calibration.h`（仅 RocksDB 模式：`CFBatchCounter::PutCF`/`DeleteCF` 与第 532 行显式构造）、`cc/cuckoo_counter.h`、`hk/hk_metadata.h`、`hk/heavy_keeper.h`、`hk/hk_calibration.h`、`tests/stage2_cc_test.cc`、`tests/stage3_hk_test.cc`；隐式构造（字符串实参传入 `Slice` 形参）：`tests/stage1_test.cc`、`tests/stage4_heap_fixed_test.cc` | 标准库 `std::string`、`std::string_view` |
| `rocksdb::Status::OK()` | 构造成功状态 | `common/kv_adapter.h`、`common/heap_fixed.h`、`common/topk_store.h`、`common/execute_topk.h`、`cc/cc_metadata.h`、`cc/cf_calibration.h`、`cc/cuckoo_counter.h`、`hk/hk_metadata.h`、`hk/heavy_keeper.h`、`hk/hk_calibration.h` | `Status(Code::kOk)` |
| `rocksdb::Status::NotFound(msg)` | 构造未找到状态 | `common/kv_adapter.h`（内存版 `KvrocksKV::Get`/`MultiGet`）、`cc/cf_calibration.h`（`RefMemKV::Get`/`MultiGet`） | `Status(Code::kNotFound, msg)` |
| `rocksdb::Status::Corruption(msg)` | 构造数据损坏或越界状态 | `common/heap_fixed.h`、`common/topk_store.h`、`cc/cc_metadata.h`、`cc/cf_calibration.h`、`cc/cuckoo_counter.h`、`hk/hk_metadata.h`、`hk/heavy_keeper.h`、`hk/hk_calibration.h` | `Status(Code::kCorruption, msg)` |
| `rocksdb::Status::NotSupported(msg)` | 构造不支持状态（含单记录超过 1 MiB） | `common/topk_store.h`（`PutChecked`）、`cc/cuckoo_counter.h`（`ValidateReady`/`ReadBucket`/`WriteBucket`） | `Status(Code::kNotSupported, msg)` |
| `rocksdb::Status::InvalidArgument(msg)` | 构造非法参数状态 | `common/kv_adapter.h`、`common/heap_fixed.h`、`common/topk_store.h`、`common/execute_topk.h`、`cc/cf_calibration.h`、`cc/cuckoo_counter.h`、`hk/heavy_keeper.h`、`hk/hk_calibration.h` | `Status(Code::kInvalidArgument, msg)` |
| `rocksdb::Status` 判别与格式化（`ok()`、`IsNotFound()`、`IsCorruption()`、`IsNotSupported()`、`msg()`、`ToString()`） | 状态码判断与错误文本输出 | `common/kv_adapter.h`、`common/topk_store.h`、`common/execute_topk.h`、`common/trace_runner.h`、`cc/cf_calibration.h`、`cc/cuckoo_counter.h`、`hk/heavy_keeper.h`、`hk/hk_calibration.h`、`bench_main.cc`、`tests/stage1_test.cc`、`tests/stage2_cc_test.cc`、`tests/stage3_hk_test.cc`、`tests/stage4_heap_fixed_test.cc` | 标准库 `std::string` |
| `rocksdb::WriteBatchBase` | 写入批次占位基类 | `common/kv_adapter.h`（`KvrocksKV::LocalBatch` 继承） | 无 |

### 2.2 `common/kv_adapter.h`

提供 KV 后端约束 `KVBackend`、统计结构体、每组隔离存储会话 `IsolatedStorageSession` 以及双轨 `KvrocksKV`（内存有序映射 / 真实嵌入式 Kvrocks `engine::Storage`）。

| API / 类型 | 作用 | Caller（调用方） | Callee（被调方） |
|---|---|---|---|
| `inline constexpr uint64_t kRocksDBInternalKeyFixedOverhead = 24` | Kvrocks InternalKey 固定头部字节数（用于内存桩与 RocksDB 写字节口径一致） | `KvrocksKV::Write`（非 RocksDB 模式）、`cc/cf_calibration.h`（`RefMemKV::Put`/`Delete`） | 编译期常量 |
| `KVBackend`（C++20 concept，`common/kv_adapter.h:91-112`） | 约束关联类型 `typename KV::Batch` 与 8 个成员函数：`Get`、`MultiGet`、`NewBatch`、`Put`、`Delete`、`Write`、`ReserveMetadata`、`stats` | `common/topk_store.h`（`TopKStore`）、`common/execute_topk.h`（`ExecuteTopK`）、`hk/hk_calibration.h`（`Pr3242CalibrationStore`）、`static_assert(KVBackend<KvrocksKV>)` | 编译期类型检查 |
| `KVStats`（含 `bool operator==(const KVStats &) const = default`） / `KVOpRecord`（含 `bool operator==(const KVOpRecord &) const = default`） / `RocksDBStatsSnapshot` / `SpaceMetricsSnapshot` | 逻辑 KV 统计、操作日志与 RocksDB 物理统计/空间快照 | `KvrocksKV`、`IsolatedStorageSession`、`common/trace_runner.h`、`cc/cf_calibration.h`、`hk/hk_calibration.h`、`bench_main.cc`、`tests/stage1..4` | 默认成员比较 |
| `IsolatedStorageSession::IsolatedStorageSession(conf_path, db_dir, keep_db_dir)` / `~IsolatedStorageSession()` | RAII 创建与清理每组独立 `engine::Storage` 与 `engine::Context`（非 RocksDB 模式为空实现） | `common/trace_runner.h`（`RunStream`）、`cc/cf_calibration.h`（`RunCuckooFilterCalibration`）、`hk/hk_calibration.h`（`RunPr3242Calibration`） | `Config::Load`、`engine::Storage::Open`、`engine::Storage::CloseDB`、`std::filesystem` |
| `IsolatedStorageSession::storage()` / `ctx()` / `db_dir()` | 访问嵌入式存储句柄与目录（RocksDB 模式） | `common/trace_runner.h`（`RunStream`）、`cc/cf_calibration.h`、`hk/hk_calibration.h` | 成员访问 |
| `IsolatedStorageSession::SnapshotRocksDBStats()` | 采集 RocksDB `BLOCK_CACHE_HIT/MISS`、`COMPACT_WRITE_BYTES`、`WAL_FILE_BYTES`、`FLUSH_WRITE_BYTES` | `common/trace_runner.h`（`RunStream`） | `rocksdb::Statistics::getTickerCount` |
| `IsolatedStorageSession::WaitForBackgroundCompactions(timeout)` | 等待后台 compaction / flush 结束 | `common/trace_runner.h`（`RunStream`）、`IsolatedStorageSession::CollectSpaceMetrics` | `rocksdb::DB::WaitForCompact` |
| `IsolatedStorageSession::QueryCurrentSstBytes(out_bytes)` | 查询 `PrimarySubkey` 列族当前 SST 字节数 | `common/trace_runner.h`（`RunStream`） | `engine::Storage::GetCFHandle`、`rocksdb::DB::GetIntProperty` |
| `IsolatedStorageSession::CollectSpaceMetrics(run_full_compact)` | 执行 Flush、可选全量 Compact 与全表遍历，采集逻辑数据量与 SST 空间放大 | `common/trace_runner.h`（`RunStream`） | `engine::Storage::FlushMemTable`、`engine::Storage::Compact`、`WaitForBackgroundCompactions`、`engine::Storage::NewIterator`、`rocksdb::DB::GetIntProperty` |
| `IsolatedStorageSession::DumpRocksDBStats(out_path)` | 将完整 RocksDB Statistics 文本写入文件 | `common/trace_runner.h`（`RunStream`） | `rocksdb::Statistics::ToString`、`std::ofstream` |
| `KvrocksKV::ReserveMetadata()` | 向 Metadata 列族写入与 `version_` 一致的元数据（内存模式直接返回 OK） | `common/execute_topk.h`（`ExecuteTopK` 处理 `kReserve`）、`cc/cf_calibration.h`、`hk/hk_calibration.h` | `Metadata::Encode`、`engine::Storage::GetWriteBatchBase`、`WriteBatchBase::Put`、`engine::Storage::Write` |
| `KvrocksKV::Get(subkey, value)` | 单点读取 subkey 并累计 `get_count` | `common/topk_store.h`（`LoadPage`、`LoadSlot`、`EnsureHeapBlobLoaded`、`EnsureHeapMetaLoaded`、`ReadSlotItem`、`ReadIndex`）、`hk/hk_calibration.h`（`Pr3242CalibrationStore::LoadAll`、`RunPr3242Calibration`） | `EncodeSubKey`、`engine::Storage::Get`（或内存 `store_.find`） |
| `KvrocksKV::MultiGet(subkeys, values, statuses)` | 批量读取 subkey 并累计 `multiget_calls`、`multiget_keys` | `common/topk_store.h`（`Prefetch`、`ReadAllSlotItems`） | `EncodeSubKey`、`engine::Storage::MultiGet`（或内存 `store_.find`） |
| `KvrocksKV::NewBatch()` | 创建命令级写入批次 | `common/execute_topk.h`（`ExecuteTopK`）、`cc/cf_calibration.h`、`hk/hk_calibration.h`、`tests/stage1..4` | `engine::Storage::GetWriteBatchBase`（或构造 `LocalBatch`） |
| `KvrocksKV::Put(batch, subkey, value)` | 向批次追加 Put 并累计待提交写字节数 | `common/topk_store.h`（`PutChecked` / `FlushTo`）、`hk/hk_calibration.h`（`Pr3242CalibrationStore::InitReserve` / `FlushTo`） | `EncodeSubKey`、`WriteBatchBase::Put`（或追加 `LocalBatch::ops`） |
| `KvrocksKV::Delete(batch, subkey)` | 向批次追加 Delete 并累计待提交写字节数 | `common/topk_store.h`（`FlushTo`） | `EncodeSubKey`、`WriteBatchBase::Delete`（或追加 `LocalBatch::ops`） |
| `KvrocksKV::Write(batch)` | 原子提交批次并更新 `KVStats` 与 `op_log_` | `common/execute_topk.h`（`ExecuteTopK`）、`cc/cf_calibration.h`、`hk/hk_calibration.h`、`tests/stage1..4` | `engine::Storage::Write`（或写入内存 `store_`） |
| `KvrocksKV::stats()` / `ResetStats()` | 读取或清零 `KVStats` | `common/trace_runner.h`（`RunStream`）、`cc/cf_calibration.h`、`hk/hk_calibration.h`、`tests/stage1..4` | 成员访问 |
| `KvrocksKV::SetRecordOps(enable)` / `op_log()` / `ClearOpLog()` | 开关与读取操作日志 | `tests/stage4_heap_fixed_test.cc`（`TestWriteUpdateSwapReplaceClear`）、校准与调试用途 | 成员访问 |
| `KvrocksKV::snapshot()` | 返回内存 `store_` 只读引用（仅非 RocksDB 模式） | `tests/stage1_test.cc`、`tests/stage4_heap_fixed_test.cc` | 成员访问 |

---

## 3. 布局策略与定长堆元数据格式

### 3.1 `common/layouts.h`

定义 `Geometry`、`CellLayout` / `SlotLayout` 概念以及 5 种布局策略，全部在编译期经模板参数注入 `TopKStore`。

| API / 类型与源码签名 | 作用 | Caller（调用方） | Callee（被调方） |
|---|---|---|---|
| `inline constexpr uint32_t kRocksDBDefaultBlockSize = 16384` | RocksDB 默认 data block 字节上限（单页与 `Heap-Blob` 上限） | `CCParams::IsValid`、`HKParams::IsValid`、`tests/stage2_cc_test.cc`、`tests/stage3_hk_test.cc` | 编译期常量 |
| `inline constexpr uint64_t kMaxSingleRecordBytes = 1ULL << 20` | 单条 KV 记录最大字节上限（1 MiB） | `TopKStore::PutChecked`、`tests/stage4_heap_fixed_test.cc` | 编译期常量 |
| `inline constexpr char kBucketSubKeyPrefix = 'B'` / `kHeapSubKeyPrefix = 'H'` / `kIndexSubKeyPrefix = 'I'` / `kValueSubKeyPrefix = 'V'` | 4 类 subkey 1 字节命名空间前缀 | `BucketPageLayout::SubKey`、`BucketBlobLayout::SubKey`、`BucketPr3242Layout::SubKey`（`'B'`）；`HeapBlobLayout::SubKey`、`HeapSlotLayout::SubKey`、`HeapFixedLayout::SubKey`、`HeapPr3242Layout::SubKey`、`tests/stage4_heap_fixed_test.cc`（`'H'`）；`store_detail::MakeIndexSubKey`（`'I'`）；`HeapFixedLayout::ValueSubKey`、`tests/stage4_heap_fixed_test.cc`（`'V'`） | 编译期常量 |
| `void AppendBigEndian64(std::string *dst, uint64_t value)` | 64 位无符号整数大端编码 | `BucketPageLayout::SubKey`、`HeapSlotLayout::SubKey`、`cc/cc_metadata.h`（`CCMetadata::Encode`）、`hk/pr3242_layouts.h` | `std::string::push_back` |
| `struct Geometry`（`uint64_t total_cells = 0`、`uint32_t cell_bytes = 8`、`uint32_t page_size = 2048`） | 计数数组几何参数与默认值契约 | `CCParams::ToGeometry`、`HKParams::ToGeometry`、`TopKStore`、`RunStream`、`RunOne`、`main.cc`、`bench_main.cc`、`cc/cf_calibration.h`、`tests/stage1..4` | 无 |
| `concept CellLayout<L>`：`requires { { l.RecordOf(cell, g) } -> std::same_as<uint64_t>; { l.OffsetOf(cell, g) } -> std::same_as<uint64_t>; { l.RecordSize(rec, g) } -> std::same_as<uint64_t>; { l.SubKey(rec) } -> std::same_as<std::string>; }` | 约束 Bucket 布局策略的 4 个方法 | `TopKStore`、`ExecuteTopK`、`RunStream`、`RunOne`、`bench_main.cc`、`static_assert` | 编译期类型检查 |
| `concept SlotLayout<L>`：`requires { { l.RecordOf(slot) } -> std::same_as<uint64_t>; { l.SubKey(rec) } -> std::same_as<std::string>; }` | 约束 Heap 布局策略的 2 个方法 | `TopKStore`、`ExecuteTopK`、`RunStream`、`RunOne`、`bench_main.cc`、`static_assert` | 编译期类型检查 |
| `BucketPageLayout`：`uint64_t BucketsPerPage(const Geometry &g) const`、`uint64_t RecordOf(uint64_t cell, const Geometry &g) const`、`uint64_t OffsetOf(uint64_t cell, const Geometry &g) const`、`uint64_t RecordSize(uint64_t rec, const Geometry &g) const`、`std::string SubKey(uint64_t rec) const` | 分页 Bucket 布局（`'B' + BE64(page)`，支持末页短页） | `TopKStore`（`Prefetch`、`ReadCell`、`WriteCell`、`LoadPage`、`FlushTo`）、`main.cc`、`bench_main.cc`、`cc/cf_calibration.h`、`tests/stage1..4` | `AppendBigEndian64` |
| `BucketBlobLayout`：`uint64_t RecordOf(uint64_t, const Geometry &) const`、`uint64_t OffsetOf(uint64_t cell, const Geometry &g) const`、`uint64_t RecordSize(uint64_t, const Geometry &g) const`、`std::string SubKey(uint64_t) const` | 整块单记录 Bucket 布局（`'B'`） | `TopKStore`、`main.cc`、`bench_main.cc`、`tests/stage2_cc_test.cc`、`tests/stage3_hk_test.cc` | 无 |
| `HeapBlobLayout`：`uint64_t RecordOf(uint32_t) const`、`std::string SubKey(uint64_t) const` | 整块单记录 Heap 布局（`'H'`） | `TopKStore`、`main.cc`、`bench_main.cc`、`cc/cf_calibration.h`、`tests/stage1..4` | 无 |
| `HeapSlotLayout`：`uint64_t RecordOf(uint32_t slot) const`、`std::string SubKey(uint64_t rec) const` | 逐槽独立记录 Heap 布局（`'H' + BE64(slot)`） | `TopKStore`、`main.cc`、`bench_main.cc`、`tests/stage1..3` | `AppendBigEndian64` |
| `HeapFixedLayout`：`uint64_t RecordOf(uint32_t) const`、`std::string SubKey(uint64_t) const`、`std::string ValueSubKey(uint32_t item_index) const` | 定长元数据 `'H'` 与原文 `'V' + BE32(item_index)` 分离布局 | `TopKStore`（`kHeapFixed` 分支）、`tests/stage4_heap_fixed_test.cc` | 字节移位编码 |

### 3.2 `common/heap_fixed.h`

定义 `Heap-Fixed` 布局的 `HeapMetaSlot` 格式、编解码函数与独立 64 bit 指纹函数。

| API / 类型 | 作用 | Caller（调用方） | Callee（被调方） |
|---|---|---|---|
| `inline constexpr size_t kHeapMetaSlotFixedBytes = 13` | `HeapMeta` 单槽除 `tail` 外的定长字节数（`1 + 8 + 4`） | `EncodeHeapMeta`、`DecodeHeapMeta` | 编译期常量 |
| `inline constexpr uint64_t kHeapItemFingerprintSeed = 0x243F6A8885A308D3ULL` | `HeapItemFingerprint` 固定 64 bit 哈希种子 | `HeapItemFingerprint` | 编译期常量 |
| `HeapMetaSlot`（含 `bool operator==(const HeapMetaSlot &) const = default`） | 单槽定长元数据（`present`、`fp`、`tail`、`item_index`） | `common/topk_store.h`（`WriteSlotFull`、`SwapMetaSlots` 调用 `operator==`/`!=`）、`cc/cuckoo_counter.h`、`hk/heavy_keeper.h`、`tests/stage4_heap_fixed_test.cc` | 默认成员比较 |
| `HeapItemFingerprint(item)` | 使用固定种子 `kHeapItemFingerprintSeed` 计算 64 bit MurmurHash2 指纹 | `common/topk_store.h`（`WriteSlotFull`）、`cc/cuckoo_counter.h`（`Query`、`Count`、`UpdateHeap`）、`hk/heavy_keeper.h`（`IncrBy`、`Query`、`Count`）、`tests/stage4_heap_fixed_test.cc` | `heap_fixed_detail::MurmurHash64A` |
| `EncodeHeapMeta(slots, tail_bytes, out)` | 编码 `HeapMeta` 为 `[槽数:4B][槽×N]`，校验 `tail` 长度 | `common/topk_store.h`（`FlushTo`）、`tests/stage4_heap_fixed_test.cc` | `heap_fixed_detail::AppendBE32`、`AppendBE64` |
| `DecodeHeapMeta(raw, tail_bytes, slots)` | 解码 `HeapMeta` 并校验截断、多余字节与 `present` 标志 | `common/topk_store.h`（`EnsureHeapMetaLoaded`）、`tests/stage4_heap_fixed_test.cc` | `heap_fixed_detail::DecodeBE32`、`DecodeBE64` |

---

## 4. 通用存储包装层

### 4.1 `common/topk_store.h`

`TopKStore<KV, BL, HL, UseIndex>` 负责将算法层逻辑读写翻译为底层 KV 操作，维护命令级页缓存、槽缓存、索引缓存与 `Heap-Fixed` 元数据/原文缓存。

| API | 约束条件 | 作用 | Caller（调用方） | Callee（被调方） |
|---|---|---|---|---|
| `static constexpr bool kUseIndex = UseIndex` | 无 | 编译期公开常量：标识是否启用二级索引 | `CuckooCounter`（`Query`、`Count`、`UpdateHeap`）、`HeavyKeeper`（`IncrBy`、`Query`、`Count`、`SwapSlots`） | 编译期常量 |
| `static constexpr bool kHeapFixed = std::same_as<HL, HeapFixedLayout>` | 无 | 编译期公开常量：标识是否为 `Heap-Fixed` 布局 | `TopKStore`（方法 `requires` 约束与 `FlushTo`）、`CuckooCounter`（`Query`、`Count`、`List`、`UpdateHeap`）、`HeavyKeeper::kStoreHeapFixed`（经 `requires { requires Store::kHeapFixed; }` 驱动 `IncrBy`/`Query`/`Count`/`List`/`SiftUp`/`SiftDown`） | 编译期常量 |
| `TopKStore(kv, geo, bl, hl)` | 无 | 构造命令级存储包装实例 | `common/trace_runner.h`（`RunStream`）、`cc/cf_calibration.h`、`tests/stage1..4` | 成员初始化 |
| `Prefetch(cells)` | 无 | 去重预取缺失页：0 缺失不发请求，1 缺失调 `Get`，多缺失调 `MultiGet` | `CuckooCounter`（`InsertCounter`、`Count`）、`HeavyKeeper`（`IncrBy`、`Count`）、`cc/cf_calibration.h`、`tests/stage3_hk_test.cc` | `BL::RecordOf`、`BL::SubKey`、`BL::RecordSize`、`LoadPage`、`KV::MultiGet`、`NormalizePage` |
| `ReadCell(cell, out)` | 无 | 读取定长 bucket 字节（命中缓存拷贝，未命中回退单点 `Get`） | `CuckooCounter::ReadBucket`、`HeavyKeeper`（`IncrBy`、`Count`）、`cc/cf_calibration.h`、`tests/stage2_cc_test.cc` | `BL::RecordOf`、`BL::OffsetOf`、`LoadPage` |
| `WriteCell(cell, in)` | 无 | 写入定长 bucket 字节，仅字节变化时标脏 | `CuckooCounter::WriteBucket`、`HeavyKeeper::IncrBy`、`cc/cf_calibration.h`、`tests/stage2_cc_test.cc`、`tests/stage3_hk_test.cc` | `BL::RecordOf`、`BL::OffsetOf`、`LoadPage` |
| `ReadSlot(slot, out)` | `!kHeapFixed` | 读取变长槽字节（`Heap-Blob` 首次 1 次 `Get` 整块加载；`Heap-Slot` 按槽缓存） | `CuckooCounter`（`Query`、`Count`、`List`、`UpdateHeap`）、`HeavyKeeper`（`ReadHeapEntry`、`IsHeapFull`、`FindHeapSizeBinarySearch`）、`tests/stage1_test.cc`、`tests/stage3_hk_test.cc` | `EnsureHeapBlobLoaded` / `LoadSlot` |
| `WriteSlot(slot, in)` | `!kHeapFixed` | 写入或清空变长槽字节，内容变化时标脏 | `CuckooCounter::UpdateHeap`、`HeavyKeeper::WriteHeapEntry`、`tests/stage1_test.cc` | `EnsureHeapBlobLoaded` / `LoadSlot` |
| `ReadMetaSlot(slot, out)` | `kHeapFixed` | 读取 `HeapMeta` 单槽（首次 1 次 `Get` 读入 `'H'`） | `CuckooCounter`（`Query`、`Count`、`List`、`UpdateHeap`）、`HeavyKeeper`（`IncrBy`、`Query`、`Count`、`List`、`SiftUp`、`SiftDown`）、`tests/stage4_heap_fixed_test.cc` | `EnsureHeapMetaLoaded`、`MakeEmptyMetaSlot` |
| `NumMetaSlots()` | `kHeapFixed` | 返回已加载 `HeapMeta` 槽数（不发 KV 请求） | `CuckooCounter::List`、`HeavyKeeper::List`、`tests/stage4_heap_fixed_test.cc` | 成员访问 |
| `ReadSlotItem(slot, item)` | `kHeapFixed` | 读取指定槽对应 `item_index` 的 `'V'` 原文记录 | `CuckooCounter::UpdateHeap`、`HeavyKeeper::IncrBy`、`tests/stage4_heap_fixed_test.cc` | `EnsureHeapMetaLoaded`、`HeapFixedLayout::ValueSubKey`、`KV::Get` |
| `ReadAllSlotItems(items)` | `kHeapFixed` | 批量读取全部有效槽的 `'V'` 原文记录（未命中合并为 1 次 `MultiGet`） | `CuckooCounter::List`、`HeavyKeeper::List`、`tests/stage4_heap_fixed_test.cc` | `EnsureHeapMetaLoaded`、`HeapFixedLayout::ValueSubKey`、`KV::MultiGet` |
| `WriteSlotTail(slot, tail)` | `kHeapFixed` | 仅修改已有槽定长 `tail`，变化时标脏 `HeapMeta` | `CuckooCounter::UpdateHeap`、`HeavyKeeper::IncrBy`、`tests/stage4_heap_fixed_test.cc` | `EnsureHeapMetaLoaded` |
| `WriteSlotFull(slot, item, tail, item_index)` | `kHeapFixed` | 写入新元素或替换槽位，更新 `HeapMeta` 并标脏对应 `'V'` 记录 | `CuckooCounter::UpdateHeap`、`HeavyKeeper::IncrBy`、`tests/stage4_heap_fixed_test.cc` | `EnsureHeapMetaLoaded`、`HeapItemFingerprint` |
| `SwapMetaSlots(a, b)` | `kHeapFixed` | 交换 `HeapMeta` 中两槽（不读写 `'V'` 记录） | `HeavyKeeper`（`SiftUp`、`SiftDown`）、`tests/stage4_heap_fixed_test.cc` | `EnsureHeapMetaLoaded` |
| `ClearMetaSlot(slot)` | `kHeapFixed` | 将指定槽 `present` 置 0（保留 `'V'` 记录） | `tests/stage4_heap_fixed_test.cc` | `EnsureHeapMetaLoaded` |
| `ReadIndex(item, slot)` | `UseIndex` | 读取 `'I' + item` 二级索引的 4 B 槽号 | `CuckooCounter`（`Query`、`Count`、`UpdateHeap`）、`HeavyKeeper`（`IncrBy`、`Query`、`Count`）、`tests/stage1_test.cc`、`tests/stage3_hk_test.cc` | `store_detail::MakeIndexSubKey`、`KV::Get`、`store_detail::DecodeBigEndian32` |
| `WriteIndex(item, slot)` | `UseIndex` | 写入或更新二级索引缓存 | `CuckooCounter::UpdateHeap`、`HeavyKeeper`（`IncrBy`、`SwapSlots`）、`tests/stage1_test.cc` | 缓存写入 |
| `DeleteIndex(item)` | `UseIndex` | 标记删除已挤出元素的二级索引 | `CuckooCounter::UpdateHeap`、`HeavyKeeper::IncrBy`、`tests/stage1_test.cc` | 缓存标记删除 |
| `FlushTo(batch)` | 无 | 将全部脏页、脏槽、`HeapMeta`、`'V'` 原文与脏索引写入 `batch`（校验 1 MiB 单记录上限，全 0 / 全空已有记录改 `Delete`） | `common/execute_topk.h`（`ExecuteTopK`）、`cc/cf_calibration.h`、`tests/stage1..4` | `BL::SubKey`、`HL::SubKey`、`HeapFixedLayout::ValueSubKey`、`EncodeHeapBlob`、`EncodeHeapMeta`、`store_detail::MakeIndexSubKey`、`store_detail::AppendBigEndian32`、`KV::Put`、`KV::Delete` |

---

## 5. 命令统一执行与负载驱动层

### 5.1 `common/execute_topk.h`

提供 7 条 TopK 命令的统一执行模板与算法层 concept 约束。

| API / 类型 | 作用 | Caller（调用方） | Callee（被调方） |
|---|---|---|---|
| `CommandType` / `TopKCommand` / `CommandReply` | 命令枚举（`kReserve`、`kAdd`、`kIncrBy`、`kQuery`、`kCount`、`kList`、`kInfo`）、输入命令与返回值结构 | `common/trace_runner.h`、`hk/hk_calibration.h`、`main.cc`、`bench_main.cc`、`tests/stage1..4` | 无 |
| `TopKAlgorithm`（C++20 concept） | 约束算法类暴露 `Add`、`IncrBy`、`Query`、`Count`、`List` | `ExecuteTopK` | 编译期类型检查 |
| `ExecuteTopK(cmd, kv, store, algo, reply)` | 统一分发 7 条命令；`kReserve` 调 `kv.ReserveMetadata()`，`kAdd`/`kIncrBy` 结束后调 `store.FlushTo` + `kv.Write`，读命令零写入 | `common/trace_runner.h`（`RunStream`）、`tests/stage2_cc_test.cc`、`tests/stage3_hk_test.cc` | `KV::ReserveMetadata`、`KV::NewBatch`、`KV::Write`、`TopKStore::FlushTo`、`Algo::Add`、`Algo::IncrBy`、`Algo::Query`、`Algo::Count`、`Algo::List` |

### 5.2 `common/trace_runner.h`

提供固定种子随机数源、常量内存流式 Zipf 负载生成器、精确 Top-K 精度核对器及单/多线程实验执行器。

| API / 类型 | 作用 | Caller（调用方） | Callee（被调方） |
|---|---|---|---|
| `Rng`（`Rng(seed)`、`NextU64()`、`NextUnitDouble()`） | 固定种子 `std::mt19937_64` 随机数源 | `ZipfCommandStream`、`RunStream`、`CuckooCounter`（`Kickout`、`InsertCounter`）、`HeavyKeeper`（`NextUnitDouble`）、`hk/hk_calibration.h`、`tests/stage2..4` | 标准库 `std::mt19937_64`、`std::uniform_real_distribution` |
| `Trace` / `WorkloadConfig` / `AccuracyMetrics` / `RunOptions` / `StorageMetrics` / `ExperimentResult` | 静态命令流、流式负载配置、精度/存储指标与单组实验汇总结构 | `RunStream`、`RunOne`、`main.cc`、`bench_main.cc`、`hk/hk_calibration.h`、`tests/stage1..4` | 无 |
| `ZipfCommandStream`（构造、`Reset()`、`ForkForWorker(worker_seed, worker_commands)`、`config()`、`Next(out)`） | 流式 Zipf 命令生成器（首条 `kReserve` + N 条主命令 + 末条 `kList`） | `bench_main.cc`（`main`）、`RunStream`（多线程分片调用 `ForkForWorker`）、`tests/stage1_test.cc`、`tests/stage3_hk_test.cc`、`tests/stage4_heap_fixed_test.cc` | `Rng::NextUnitDouble`、`Rng::NextU64`、`BuildCdf`、`SampleItem` |
| `ExactTopKOracle`（`Observe(cmd)`、`Evaluate(k, predicted)`） | 维护精确频次并计算 Recall、Precision 与 ARE（平均相对误差） | `RunStream`、`tests/stage1_test.cc` | `std::nth_element`、哈希表统计 |
| `RunStream<AlgoTpl, BL, HL, UseIndex>(case_id, stream, geo, params, bl, hl, seed, opts)` | 在独立 `IsolatedStorageSession` 中运行单组实验（支持预热重置、延迟采样、多实例并发线程分片、后台 compaction 等待、物理写放大与空间放大统计） | `RunOne`、`bench_main.cc`（`main`）、`tests/stage3_hk_test.cc`、`tests/stage4_heap_fixed_test.cc` | 公共路径：`TopKStore`、`AlgoTpl`、`ExecuteTopK`、`ZipfCommandStream::ForkForWorker`、`ExactTopKOracle`、`runner_detail::PercentileUs`、`runner_detail::PopulatePhysicalMetrics`；`TOPK_SIM_USE_ROCKSDB=1` 路径：真实 `IsolatedStorageSession`（`storage`、`ctx`、`SnapshotRocksDBStats`、`WaitForBackgroundCompactions`、`QueryCurrentSstBytes`、`CollectSpaceMetrics`、`DumpRocksDBStats`）与真实 `KvrocksKV(storage, ctx, key, version)`；非 RocksDB 路径：`IsolatedStorageSession` 同名空实现（不调用 `DumpRocksDBStats`）与内存 `KvrocksKV(key, version)` |
| `RunOne<AlgoTpl, BL, HL, UseIndex>(case_id, trace, geo, params, bl, hl, seed, opts)` | 静态 `Trace` 适配器，封装为流式源后转发 `RunStream` | `main.cc`（`InstantiateCCMatrix`、`InstantiateHKMatrix`）、`tests/stage2_cc_test.cc` | `RunStream` |
| `double runner_detail::PercentileUs(std::vector<double> *samples, double p)` | 计算微秒延迟样本的第 `p` 分位数（`common/trace_runner.h:335`） | `RunStream` | `std::nth_element`、`std::ceil` |
| `uint64_t runner_detail::SaturatingDelta(uint64_t end_val, uint64_t base_val)` | 无符号饱和差值（防下溢，`common/trace_runner.h:344`） | `runner_detail::PopulatePhysicalMetrics` | 无 |
| `void runner_detail::PopulatePhysicalMetrics(const RocksDBStatsSnapshot &stats_base, const RocksDBStatsSnapshot &stats_end, const SpaceMetricsSnapshot &space, uint64_t sampled_peak_sst_bytes, uint64_t logical_write_bytes, StorageMetrics *out)` | 根据 RocksDB 统计差值与空间快照填充 `StorageMetrics`（`common/trace_runner.h:348`） | `RunStream` | `runner_detail::SaturatingDelta`、`std::max` |

---

## 6. Cuckoo Counter（CC）算法与校准层

### 6.1 `cc/cc_metadata.h`

定义 CC 参数、4 种 bucket 编码枚举与 37 字节定长元数据编解码。

| API / 类型 | 作用 | Caller（调用方） | Callee（被调方） |
|---|---|---|---|
| `CCBucketEncoding` / `IsValidCCBucketEncoding(enc)` / `CCBucketEncodedBytes(enc)` | 4 种编码枚举（`k8B_4Entries`、`k16B_3Entries`、`k16B_3Entries_Narrow`、`k16B_4Entries_12b`）、合法性校验与字节宽度（8 B 或 16 B） | `CCParams::IsValid`、`CCParams::ToGeometry`、`CCMetadata::Decode`、`CuckooCounter`、`bench_main.cc`、`tests/stage2_cc_test.cc` | 枚举判断 |
| `CCParams::IsValid()` / `CCParams::ToGeometry()` | 校验 `k`、`w`（2 的幂）、`page_size`、`epsilon` 并导出 `Geometry`（`2 * w` 桶） | `CCMetadata::Decode`、`CuckooCounter::ValidateReady`、`main.cc`、`bench_main.cc`、`tests/stage2_cc_test.cc`、`tests/stage4_heap_fixed_test.cc` | `IsValidCCBucketEncoding`、`CCBucketEncodedBytes`、`std::has_single_bit` |
| `CCMetadata::kEncodedSize`（`static constexpr size_t = 37`） | `CCMetadata` 定长编码字节数 | `CCMetadata::Encode`、`CCMetadata::Decode`、`tests/stage2_cc_test.cc` | 编译期常量 |
| `CCMetadata::Encode(dst)` / `CCMetadata::Decode(input)` | 37 字节大端定长序列化与反序列化 | `tests/stage2_cc_test.cc` | `CCMetadata::kEncodedSize`、`AppendBigEndian64`、`cc_meta_detail::AppendBigEndian32`、`DecodeBigEndian32`、`DecodeBigEndian64`、`IsValidCCBucketEncoding`、`CCParams::IsValid` |

### 6.2 `cc/cuckoo_counter.h`

实现 CC 哈希、4 种 bucket 编解码、槽编解码以及满足 `TopKAlgorithm` 的 `CuckooCounter<Store>`。

| API / 类型 | 作用 | Caller（调用方） | Callee（被调方） |
|---|---|---|---|
| `CCHashItem(item)` | 64 位 MurmurHash2 主哈希（seed = 0） | `CuckooCounter`（`Count`、`List`、`InsertCounter`）、`tests/stage2_cc_test.cc` | `cc_detail::HllMurMurHash64A` |
| `CCFingerprint(h1)` / `CCFingerprint12(h1)` / `CCFingerprint16(h1)` | 生成非 0 的 8 / 12 / 16 bit 指纹 | `CuckooCounter::ComputeFingerprint`、`tests/stage2_cc_test.cc` | 取模加 1 |
| `CCAltHash(fp, h1)` / `CCAltBucketIndex(bucket_idx, fp, w)` | 异或部分键备用哈希与对合备用桶下标 | `CuckooCounter`（`Count`、`Kickout`、`KickOverflow`、`InsertCounter`）、`tests/stage2_cc_test.cc` | 异或与取模 |
| `CCEntry`（`bool Empty() const`、`bool operator==(const CCEntry &) const = default`） | 桶内分层 entry（`fp`、`count`），`Empty()` 判定 `fp == 0` | `EncodeBucket`/`EncodeBucket16`/`EncodeBucket16Narrow`/`EncodeBucket12b4`、`DecodeBucket12b4`、`CuckooCounter`（`Count`、`Kickout`、`KickOverflow`、`InsertCounter`）、`CCBucket::operator==`、`tests/stage2_cc_test.cc` | 成员比较 |
| `CCBucket`（公开常量 `kNumEntries=4`、`kEncodedBytes=8`、`kMaxCount={15,15,255,65535}`、`k16BNumEntries=3`、`k16BEncodedBytes=16`、`k16BMaxCount`、`k16BNarrowMaxCount`、`k12B4MaxCount`；`bool operator==(const CCBucket &) const = default`） | 压缩桶内存视图与编码常量 | `CuckooCounter`（`NumEntries`、`TierMaxCount`、`ReadBucket`、`WriteBucket`）、`EncodeBucket*`/`DecodeBucket*`、`tests/stage2_cc_test.cc`（往返断言调用 `operator==`） | `CCEntry::operator==`、编译期常量 |
| `CCSlot`（含 `bool operator==(const CCSlot &) const = default`） | `(1+ε)k` 无序槽表内存表示（`item`、`f_now`、`f_start`） | `EncodeSlot`、`DecodeSlot`、`CuckooCounter`（`Query`、`Count`、`List`、`UpdateHeap`）、`tests/stage2_cc_test.cc` | 默认成员比较 |
| `cc_detail::kFingerprintModulus`（255）/ `kFingerprint12Modulus`（4095）/ `kFingerprint16Modulus`（65535）/ `kAltHashMultiplier`（`0x5bd1e995ULL`） | 指纹模数与备用哈希乘子（内部命名空间常量） | `CCFingerprint`、`CCFingerprint12`、`CCFingerprint16`、`CCAltHash` | 编译期常量 |
| `EncodeBucket` / `DecodeBucket`（8 B）、`EncodeBucket16` / `DecodeBucket16`（16 B 3 槽）、`EncodeBucket16Narrow` / `DecodeBucket16Narrow`（16 B 窄低档）、`EncodeBucket12b4` / `DecodeBucket12b4`（16 B 12 bit 4 槽） | 4 种 CC bucket 字节编解码纯函数 | `CuckooCounter::ReadBucket`、`CuckooCounter::WriteBucket`、`tests/stage2_cc_test.cc` | 位运算打包/解包 |
| `EncodeSlot(slot)` / `DecodeSlot(raw, out)` | 变长 `CCSlot` 编解码（`[len][item][f_now][f_start]`） | `CuckooCounter`（`Query`、`Count`、`List`、`UpdateHeap`） | `cc_meta_detail::AppendBigEndian32`、`DecodeBigEndian32` |
| `EncodeCCTail(f_now, f_start)` / `DecodeCCTail(tail, f_now, f_start)` | `Heap-Fixed` 8 B 定长 tail 编解码 | `CuckooCounter`（`Count`、`List`、`UpdateHeap`）、`tests/stage4_heap_fixed_test.cc` | `cc_meta_detail::AppendBigEndian32`、`DecodeBigEndian32` |
| `CuckooCounter::CuckooCounter(store, params, rng)` | 构造单条命令级 CC 算法实例 | `common/trace_runner.h`（`RunStream`）、`tests/stage2_cc_test.cc`、`tests/stage4_heap_fixed_test.cc` | 成员初始化 |
| `CuckooCounter::Add(item, expelled)` | 单次计数加 1（转发 `IncrBy(item, 1, expelled)`） | `ExecuteTopK`、`tests/stage2_cc_test.cc`、`tests/stage4_heap_fixed_test.cc` | `CuckooCounter::IncrBy` |
| `CuckooCounter::IncrBy(item, n, expelled)` | 计数加 `n`（含跨档升级、踢出与饱和）并更新 `(1+ε)k` 槽表 | `ExecuteTopK`、`CuckooCounter::Add`、`tests/stage2_cc_test.cc` | `ValidateReady`、`InsertCounter`（调 `CCHashItem`、`ComputeFingerprint`、`CCAltHash`、`Store::Prefetch`、`ReadBucket`、`WriteBucket`、`KickOverflow`、`Kickout`、`Rng::NextU64`）、`UpdateHeap`（调 `Store::ReadIndex`/`WriteIndex`/`DeleteIndex`、`Store::ReadMetaSlot`/`WriteSlotTail`/`WriteSlotFull`/`ReadSlotItem`、`Store::ReadSlot`/`WriteSlot`、`HeapItemFingerprint`、`EncodeCCTail`/`DecodeCCTail`、`EncodeSlot`/`DecodeSlot`） |
| `CuckooCounter::Query(item, in_topk)` | 查询元素是否在槽表内（不做算法 4 过滤） | `ExecuteTopK`、`tests/stage2_cc_test.cc`、`tests/stage4_heap_fixed_test.cc` | `ValidateReady`、`Store::ReadIndex` / `Store::ReadMetaSlot` + `HeapItemFingerprint` / `Store::ReadSlot` + `DecodeSlot` |
| `CuckooCounter::Count(item, count)` | 查询估算频次（双候选桶估算并与槽表 `f_now` 取较大值） | `ExecuteTopK`、`tests/stage2_cc_test.cc`、`tests/stage4_heap_fixed_test.cc` | `ValidateReady`、`CCHashItem`、`ComputeFingerprint`、`CCAltHash`、`Store::Prefetch`、`ReadBucket`、`Store::ReadIndex` / `ReadMetaSlot` + `DecodeCCTail` / `ReadSlot` + `DecodeSlot` |
| `CuckooCounter::List(out)` | 输出前 `k` 名榜单，按论文算法 4 过滤假 top-k 流 | `ExecuteTopK`、`common/trace_runner.h`（`RunStream` 多实例 0 号样本）、`tests/stage2_cc_test.cc`、`tests/stage4_heap_fixed_test.cc` | `ValidateReady`、`Store::ReadAllSlotItems` + `ReadMetaSlot` + `DecodeCCTail` / `Store::ReadSlot` + `DecodeSlot`、`CCHashItem`、`ComputeFingerprint`、`std::sort` |

### 6.3 `cc/cf_calibration.h`

实现 Cuckoo Filter（CF）页存储层校准（CA-1），比对 `TopKStore + BucketPageLayout` 与 kvrocks `redis::CuckooPageCache`（或非 RocksDB 模式参考模型）。

| API / 类型与源码签名 | 作用 | Caller（调用方） | Callee（被调方） |
|---|---|---|---|
| `CFCalibrationReport` | CA-1 校准报告结构体 | `RunCuckooFilterCalibration`、`main.cc`、`bench_main.cc`、`tests/stage2_cc_test.cc` | 无 |
| `rocksdb::Status RunCuckooFilterCalibration(uint64_t seed, CFCalibrationReport *report, const std::string &kvrocks_conf = {}, const std::string &base_db_dir = {})` | 用同一串 bucket 读写序列驱动左路 `TopKStore` 与右路 `CuckooPageCache`（或 `CFPageCacheRef`），核对读回字节、Get/MultiGet/Put/Delete、`write_bytes`（精确差 3 B）及“写入相同值”差异 | `main.cc`（`InstantiateCCMatrix`）、`bench_main.cc`（`main`）、`tests/stage2_cc_test.cc`（`TestCFPageCacheCalibration`） | `cf_cal_detail::BuildCalibrationOps`、`cf_cal_detail::DiffStats`、`IsolatedStorageSession`、`KvrocksKV`、`TopKStore`（`Prefetch`、`WriteCell`、`ReadCell`、`FlushTo`）、`cf_cal_detail::RefMemKV`、`cf_cal_detail::CFPageCacheRef`；`TOPK_SIM_USE_ROCKSDB=1` 路径额外调用真实 `redis::CuckooPageCache` 与 `cf_cal_detail::CFBatchCounter` |
| `cf_cal_detail` 公开常量：`kFilterIndex = 0`（`uint16_t`）、`kNumBuckets = 130`（`uint32_t`）、`kBucketBytes = 8`（`uint8_t`）、`kPageSize = 512`（`uint32_t`）、`kSubKeyLenDiffBytes = 3`（`uint64_t`）（`cc/cf_calibration.h:70-74`） | CA-1 校准固定几何参数与 9 B vs 6 B subkey 长度差常量 | `CFCalOp`、`BuildCalibrationOps`、`RunCuckooFilterCalibration` | 编译期常量 |
| `struct cf_cal_detail::CFCalOp`（`std::string label`、`std::vector<uint32_t> prefetch_buckets`、`std::vector<std::pair<uint32_t, std::array<uint8_t, kBucketBytes>>> writes`、`std::vector<uint32_t> reads`、`bool expect_same_value_diff = false`）（`cc/cf_calibration.h:76-82`） | 单条 CA-1 校准操作描述符 | `cf_cal_detail::BuildCalibrationOps`、`RunCuckooFilterCalibration` | `cf_cal_detail::kBucketBytes` |
| `std::vector<CFCalOp> cf_cal_detail::BuildCalibrationOps(uint64_t seed)` | 构造 CA-1 校准操作序列（同页/跨页预取、短页、全 0 删除、同值写与随机序列，`cc/cf_calibration.h:84`） | `RunCuckooFilterCalibration` | `CFCalOp`、`kNumBuckets`、`kBucketBytes`、`std::mt19937_64` |
| `KVStats cf_cal_detail::DiffStats(const KVStats &after, const KVStats &before)` | 计算单条校准命令的 `KVStats` 增量（`cc/cf_calibration.h:395`） | `RunCuckooFilterCalibration` | 算术差值 |
| `cf_cal_detail::RefMemKV`（`explicit RefMemKV(std::string ns_key)`、`rocksdb::Status Get(const std::string &subkey, std::string *value)`、`void MultiGet(const std::vector<std::string> &subkeys, std::vector<std::string> *values, std::vector<rocksdb::Status> *statuses)`、`void Put(const std::string &subkey, const std::string &value)`、`void Delete(const std::string &subkey)`、`const KVStats &stats() const`）（`cc/cf_calibration.h:186`） | 校准参考模型使用的进程内 KV 桩 | `RunCuckooFilterCalibration`、`cf_cal_detail::CFPageCacheRef` | `kRocksDBInternalKeyFixedOverhead`、`rocksdb::Status::OK`/`NotFound` |
| `cf_cal_detail::CFPageCacheRef`（`CFPageCacheRef(RefMemKV *kv, uint8_t bucket_size, uint32_t page_size)`、`rocksdb::Status PrefetchBuckets(uint16_t filter_index, uint32_t num_buckets, uint32_t bucket1_index, uint32_t bucket2_index)`、`rocksdb::Status GetBucketSlot(uint16_t filter_index, uint32_t num_buckets, uint32_t bucket_index, uint32_t slot_idx, uint8_t *out)`、`rocksdb::Status SetBucketSlot(uint16_t filter_index, uint32_t num_buckets, uint32_t bucket_index, uint32_t slot_idx, uint8_t val)`、`rocksdb::Status WriteBackDirtyPages()`）（`cc/cf_calibration.h:237`） | 复刻 kvrocks `CuckooPageCache` 逻辑的参考模型 | `RunCuckooFilterCalibration` | `cf_cal_detail::RefMemKV`（`Get`、`MultiGet`、`Put`、`Delete`）、私有辅助 `Resolve`、`LoadPage`、`LoadPages`、`EncodeCFSubKey` |
| `cf_cal_detail::CFBatchCounter`（`rocksdb::Status PutCF(uint32_t, const rocksdb::Slice &key, const rocksdb::Slice &value) override`、`rocksdb::Status DeleteCF(uint32_t, const rocksdb::Slice &key) override`，仅 `TOPK_SIM_USE_ROCKSDB=1`）（`cc/cf_calibration.h:407`） | 继承 `rocksdb::WriteBatch::Handler`，统计真实 `CuckooPageCache` 写批次的 Put/Delete/写字节 | `RunCuckooFilterCalibration`（`TOPK_SIM_USE_ROCKSDB=1` 路径通过 `WriteBatch::Iterate` 回调） | `rocksdb::Slice::size`、`rocksdb::Status::OK` |

---

## 7. HeavyKeeper（HK）算法、兼容布局与校准层

### 7.1 `hk/hk_metadata.h`

定义 HK 参数与 32 字节定长元数据编解码。

| API / 类型 | 作用 | Caller（调用方） | Callee（被调方） |
|---|---|---|---|
| `HKParams::IsValid()` / `HKParams::ToGeometry()` | 校验 `k`、`width`、`depth`、`decay`、`page_size` 并导出 `Geometry`（`width * depth` 桶，每桶 8 B） | `HKMetadata::Decode`、`HeavyKeeper`、`hk/hk_calibration.h`、`main.cc`、`bench_main.cc`、`tests/stage3_hk_test.cc`、`tests/stage4_heap_fixed_test.cc` | 数值校验 |
| `HKMetadata::kEncodedSize`（`static constexpr size_t = 32`） | `HKMetadata` 定长编码字节数 | `HKMetadata::Encode`、`HKMetadata::Decode`、`tests/stage3_hk_test.cc` | 编译期常量 |
| `HKMetadata::Encode(dst)` / `HKMetadata::Decode(input)` | 32 字节大端定长序列化与反序列化 | `hk/hk_calibration.h`（`Pr3242CalibrationStore::InitReserve`）、`tests/stage3_hk_test.cc` | `HKMetadata::kEncodedSize`、`hk_meta_detail::AppendBE32/64`、`DecodeBE32/64`、`HKParams::IsValid` |

### 7.2 `hk/heavy_keeper.h`

实现 HK 哈希、8 B bucket 编解码、最小堆槽编解码及满足 `TopKAlgorithm` 的 `HeavyKeeper<Store>`（含优化 I 与优化 II）。

| API / 类型 | 作用 | Caller（调用方） | Callee（被调方） |
|---|---|---|---|
| `inline constexpr uint32_t kHKFingerprintSeed = 1919U` | HeavyKeeper 32 bit 指纹哈希固定种子 | `HKFingerprint` | 编译期常量 |
| `HKBucket`（含 `bool operator==(const HKBucket &) const = default`） / `EncodeHKBucket(bucket, out)` / `DecodeHKBucket(in)` | 8 B 定长计数桶（4 B fp + 4 B count）大端编解码与相等比较 | `HeavyKeeper`（`IncrBy`、`Count`）、`Pr3242CalibrationStore`（`ReadCell`、`WriteCell` 调用 `operator==`）、`tests/stage3_hk_test.cc` | 位运算打包/解包、默认成员比较 |
| `HKHeapEntry`（含 `bool operator==(const HKHeapEntry &) const = default`） / `EncodeHKHeapSlot(entry, dst)` / `DecodeHKHeapSlot(raw, out)` | 最小堆变长单槽（`[len][item][count]`）编解码与相等比较 | `HeavyKeeper`（`ReadHeapEntry`、`WriteHeapEntry`）、`Pr3242CalibrationStore`（`ReadSlot`、`WriteSlot`）、`tests/stage3_hk_test.cc` | `hk_meta_detail::AppendBE32`、`DecodeBE32`、默认成员比较 |
| `EncodeHKTail(count)` / `DecodeHKTail(tail, count)` | `Heap-Fixed` 4 B 定长 tail 编解码 | `HeavyKeeper`（`IncrBy`、`Count`、`List`、`SiftUp`、`SiftDown`）、`tests/stage4_heap_fixed_test.cc` | `hk_meta_detail::AppendBE32`、`DecodeBE32` |
| `HKMurmurHash2(key, len, seed)` / `HKFingerprint(item)` / `HKCellIndex(item, row, width)` | 与 RedisBloom / PR #3242 逐位一致的小端 MurmurHash2、32 bit 指纹（seed = 1919）与行内桶编号 | `HeavyKeeper`（`IncrBy`、`Count`）、`Pr3242CalibrationStore::WriteSlot`、`RunPr3242Calibration`、`tests/stage3_hk_test.cc` | 哈希计算 |
| `HeavyKeeper<Store>::kStoreHeapFixed`（`static constexpr bool kStoreHeapFixed = requires { requires Store::kHeapFixed; };`，`hk/heavy_keeper.h:230`，类内编译期开关） | 编译期检测 `Store` 是否提供且启用 `kHeapFixed`（兼容 `TopKStore` 与 `Pr3242CalibrationStore`） | `HeavyKeeper`（`IncrBy`、`Query`、`Count`、`List`、`SiftUp`、`SiftDown`） | 编译期 `requires` 表达式、`TopKStore::kHeapFixed` |
| `HeavyKeeper::HeavyKeeper(store, params, rng)` | 构造单条命令级 HK 算法实例 | `common/trace_runner.h`（`RunStream`）、`hk/hk_calibration.h`、`tests/stage3_hk_test.cc`、`tests/stage4_heap_fixed_test.cc` | 成员初始化 |
| `HeavyKeeper::Add(item, expelled)` | 单次计数加 1（转发 `IncrBy(item, 1, expelled)`） | `ExecuteTopK`、`hk/hk_calibration.h`、`tests/stage3_hk_test.cc`、`tests/stage4_heap_fixed_test.cc` | `HeavyKeeper::IncrBy` |
| `HeavyKeeper::IncrBy(item, n, expelled)` | 前置判堆获取 `in_heap` 与 `heap_min`，预取并更新 `depth` 行计数桶（含指数衰减与优化 II），最后按优化 I 更新最小堆与二级索引 | `ExecuteTopK`、`HeavyKeeper::Add`、`hk/hk_calibration.h`、`tests/stage3_hk_test.cc` | `HKFingerprint`、`HKCellIndex`、`Store::Prefetch`、`Store::ReadCell`、`Store::WriteCell`、`EncodeHKBucket`/`DecodeHKBucket`、`Rng::NextUnitDouble`、`ScanHeap`、`IsHeapFull`、`FindHeapSizeBinarySearch`、`ReadHeapEntry`、`WriteHeapEntry`、`SiftUp`、`SiftDown`、`Store::ReadIndex`/`WriteIndex`/`DeleteIndex`、`Store::ReadMetaSlot`/`WriteSlotTail`/`WriteSlotFull`/`ReadSlotItem`/`SwapMetaSlots`、`HeapItemFingerprint`、`EncodeHKTail`/`DecodeHKTail` |
| `HeavyKeeper::Query(item, in_topk)` | 判断元素是否在最小堆中 | `ExecuteTopK`、`hk/hk_calibration.h`、`tests/stage3_hk_test.cc`、`tests/stage4_heap_fixed_test.cc` | `Store::ReadIndex` / `Store::ReadMetaSlot` + `HeapItemFingerprint` / `ReadHeapEntry` |
| `HeavyKeeper::Count(item, count)` | 堆内命中直接返回堆计数，否则预取并读取 `depth` 行桶取最大匹配计数 | `ExecuteTopK`、`hk/hk_calibration.h`、`tests/stage3_hk_test.cc`、`tests/stage4_heap_fixed_test.cc` | `Store::ReadIndex` / `Store::ReadMetaSlot` + `DecodeHKTail` / `ReadHeapEntry`、`HKFingerprint`、`HKCellIndex`、`Store::Prefetch`、`Store::ReadCell`、`DecodeHKBucket` |
| `HeavyKeeper::List(out)` | 输出最小堆中全部元素并按 `count` 降序排列 | `ExecuteTopK`、`common/trace_runner.h`（`RunStream` 多实例 0 号样本）、`hk/hk_calibration.h`、`tests/stage3_hk_test.cc`、`tests/stage4_heap_fixed_test.cc` | `Store::ReadAllSlotItems` + `ReadMetaSlot` + `DecodeHKTail` / `ReadHeapEntry`、`std::sort` |

### 7.3 `hk/pr3242_layouts.h` 与 `hk/hk_calibration.h`

复现 PR #3242 字段级独立 subkey 与全量读模型，仅用于 HK 前置校准组 C0（CA-2）。

| API / 类型与源码签名 | 作用 | Caller（调用方） | Callee（被调方） |
|---|---|---|---|
| `BucketPr3242Layout`（公开常量 `kTopKIndexBucket=0`、`kFieldFp=0`、`kFieldCount=1`、`kFieldsPerBucket=2`）：`uint64_t RecordOf(uint64_t cell, const Geometry &) const`、`uint64_t OffsetOf(uint64_t, const Geometry &) const`、`uint64_t RecordSize(uint64_t, const Geometry &g) const`、`std::string SubKey(uint64_t rec) const`、`std::string FieldSubKey(uint32_t bucket_index, uint8_t field) const` | PR #3242 字段级 bucket 布局（每桶 2 条记录：fp、count） | `Pr3242CalibrationStore`、`RunPr3242Calibration` | `AppendBigEndian64`、`pr3242_detail::AppendBE32` |
| `HeapPr3242Layout`（公开常量 `kTopKIndexHeap=1`、`kTopKIndexHeapSize=2`、`kFieldCount=0`、`kFieldFp=1`、`kFieldItem=2`、`kFieldsPerHeapSlot=3`）：`uint64_t RecordOf(uint32_t slot) const`、`std::string SubKey(uint64_t rec) const`、`std::string FieldSubKey(uint32_t slot_index, uint8_t field) const`、`std::string HeapSizeSubKey() const`、`std::string MetadataSubKey() const` | PR #3242 字段级 heap 布局（每槽 3 条记录 + `heap_size` + `metadata`） | `Pr3242CalibrationStore`、`RunPr3242Calibration` | `AppendBigEndian64`、`pr3242_detail::AppendBE32` |
| `kPr3242ExpectedGetCount`（414）/ `kPr3242ExpectedAddPutCount`（18） | PR #3242 实测确认的单条 ADD 基准 Get 与 Put 次数常量 | `HKCalibrationReport` 默认成员值、`tests/stage3_hk_test.cc` | 编译期常量 |
| `MakePr3242CalibrationParams()` / `MakePr3242CalibrationTrace()` / `HKCalibrationReport` | 生成 C0 校准参数（`width=8, depth=7, k=100`）、校准序列与校准报告结构 | `bench_main.cc`（`main`）、`tests/stage3_hk_test.cc`（`TestPr3242Calibration`）、`main.cc` | 无 |
| `Pr3242CalibrationStore<KV>`（含 `static constexpr bool kUseIndex = false`、`InitReserve`、`LoadAll`、`Prefetch`、`ReadCell`、`WriteCell`、`ReadSlot`、`WriteSlot`、`FlushTo`） | 实现与 `TopKStore` 一致的算法层接口，模拟 PR #3242 全量逐字段 Get（414 次）与脏字段写回（18 次） | `RunPr3242Calibration`、`HeavyKeeper<Pr3242CalibrationStore<KvrocksKV>>` | `KV::Get`、`KV::Put`、`HKMetadata::Encode`、`EncodeHKBucket`/`DecodeHKBucket`、`EncodeHKHeapSlot`/`DecodeHKHeapSlot`、`HKFingerprint`、`BucketPr3242Layout::FieldSubKey`、`HeapPr3242Layout::FieldSubKey`/`HeapSizeSubKey`/`MetadataSubKey` |
| `RunPr3242Calibration(trace, params, seed, report, kvrocks_conf, base_db_dir)` | 执行 C0 校准并逐字段回读验证 Get 次数、Put 次数与落盘字节 | `main.cc`（`InstantiateHKMatrix`）、`bench_main.cc`（`main`）、`tests/stage3_hk_test.cc`（`TestPr3242Calibration`） | `IsolatedStorageSession`、`KvrocksKV`、`Pr3242CalibrationStore`、`HeavyKeeper`、`HKFingerprint`、`HKCellIndex` |

---

## 8. 可执行入口与构建目标

### 8.1 `CMakeLists.txt`

定义 1 个构建选项、1 个调试宏定义与 7 个可执行构建目标：
- 构建选项：`TOPK_SIM_USE_ROCKSDB`（默认 `OFF`；开启时向全部 7 个目标注入编译定义 `TOPK_SIM_USE_ROCKSDB=1`）。
- 调试编译定义：`stage1_test_debug` 额外附加 `-g -O0` 与编译定义 `TOPK_SIM_DEBUG=1`（默认开启 `tests/stage1_test.cc` 的 `g_debug_mode`）。
- 可执行目标：`topk_sim_mvp`（`main.cc`）、`topk_sim_bench`（`bench_main.cc`）、`stage1_test` / `stage1_test_debug`（`tests/stage1_test.cc`）、`stage2_cc_test`（`tests/stage2_cc_test.cc`）、`stage3_hk_test`（`tests/stage3_hk_test.cc`）、`stage4_heap_fixed_test`（`tests/stage4_heap_fixed_test.cc`）。

### 8.2 `main.cc`（`topk_sim_mvp`）

| API / 函数 | 作用 | Caller（调用方） | Callee（被调方） |
|---|---|---|---|
| `main()` | 构造最小 4 条命令 `Trace`，依次触发 CC 与 HK 矩阵实例化 | 外部 CLI 启动 | `InstantiateCCMatrix`、`InstantiateHKMatrix` |
| `InstantiateCCMatrix(trace, seed)` | 运行 CF 校准并显式实例化 M1–M9 | `main()` | `CCParams::ToGeometry`、`RunCuckooFilterCalibration`、`RunOne<CuckooCounter, ...>` |
| `InstantiateHKMatrix(trace, seed)` | 运行 HK C0 校准并显式实例化 H1–H9 | `main()` | `HKParams::ToGeometry`、`RunPr3242Calibration`、`RunOne<HeavyKeeper, ...>` |

### 8.3 `bench_main.cc`（`topk_sim_bench`）

正式实测二进制入口。CLI 解析器（`bench_main.cc:393-412`）仅接受 `--key=value` 形式的参数（`-h` 与 `--help` 为唯一无等号独立标志），完整参数如下，并输出 33 列逗号分隔值（CSV）文件：
- 计划与方案：`--plan=<env>`、`--cases=<M1,M4,...>`
- 负载与规模：`--commands=<N>`、`--warmup=<N>`、`--universe=<N>`、`--alpha=<double>`、`--item-len=<bytes>`、`--workload=<write-heavy|read-heavy>`、`--budget=<bytes>`、`--k=<N>`、`--cc-encoding=<8b|16b|16b-narrow|12b4>`、`--cc-maxloop=<N>`、`--instances=<N>`、`--threads=<N>`、`--seed=<N>`
- 开关与存储（布尔项须显式传 `=0` 或 `=1`）：`--latency=<0|1>`、`--calibrate=<0|1>`、`--conf=<kvrocks.conf>`、`--db-dir=<path>`、`--keep-db=<0|1>`、`--full-compact=<0|1>`、`--out=<results.csv>`

| API / 函数 | 作用 | Caller（调用方） | Callee（被调方） |
|---|---|---|---|
| `main(argc, argv)` | 解析参数与 plan 文件、执行前置校准、按 `selected` 调度 M1–M9 / H1–H9 并输出终端表格与 CSV | `scripts/ch/topk_bench.sh`、`scripts/en/topk_bench_en.sh`、用户直接 CLI 调用 | `PrintUsage`、`LoadPlanFile`、`ApplyKeyValue`、`SplitCsv`、`RunCuckooFilterCalibration`、`RunPr3242Calibration`、`MakePr3242CalibrationTrace`、`MakePr3242CalibrationParams`、`MakeCCParams`、`MakeHKParams`、`CCCounterBytes`、`CCHeapBytes`、`HKCounterBytes`、`HKHeapBytes`、`CCEncodingName`、`ZipfCommandStream`、`RunStream<CuckooCounter/HeavyKeeper, ...>`、`PrintTable`、`WriteCsv` |
| `LoadPlanFile(path, cfg)` / `ApplyKeyValue(key, raw_val, cfg)` / `StripQuotes(s)` / `SplitCsv(csv)` | 解析 `.env` 计划文件与 `--key=value` 参数 | `main`、`LoadPlanFile` | 标准库文件与字符串解析 |
| `MakeCCParams(cfg)` / `MakeHKParams(cfg)` / `CCEncodingName(enc)` | 根据内存预算与编码推导 `CCParams`（`w` 取 2 的幂）与 `HKParams`（`depth=7, decay=0.9`） | `main` | `CCBucketEncodedBytes`、`std::bit_floor` |
| `CCCounterBytes` / `CCHeapBytes` / `HKCounterBytes` / `HKHeapBytes` | 计算 CC 与 HK 的计数层与堆层理论内存字节数，用于校验总内存差是否超过 1% | `main` | `CCBucketEncodedBytes`、`std::ceil` |
| `PrintTable(cfg, rows)` / `WriteCsv(path, cfg, rows)` / `PrintUsage(prog)` | 输出控制台汇总表、写出 33 列 CSV 与打印帮助信息 | `main` | `std::cout`、`std::ofstream` |

---

## 9. 测试套件调用矩阵（`tests/`）

### 9.1 测试用例调用矩阵

| 测试文件 | 入口与测试函数 | Callee（被调的核心 API 与测试辅助函数） |
|---|---|---|
| `tests/stage1_test.cc` | `main(argc, argv)`（CLI：`stage1_test [--debug]`，传入 `--debug` 或以 `TOPK_SIM_DEBUG=1` 编译为 `stage1_test_debug` 时置 `g_debug_mode = true`） -> `TestHeapBlob`、`TestHeapSlot`、`TestHeapIndex`、`TestZipfStreamAndOracle` | `DebugLogKV`（被 `TestHeapBlob`、`TestHeapSlot`、`TestHeapIndex` 调用）、`KvrocksKV`（`NewBatch`、`Write`、`stats`、`snapshot`）、`TopKStore`（`ReadSlot`、`WriteSlot`、`ReadIndex`、`WriteIndex`、`DeleteIndex`、`FlushTo`）、`ZipfCommandStream`（`Next`、`Reset`）、`ExactTopKOracle`（`Observe`、`Evaluate`） |
| `tests/stage2_cc_test.cc` | `main` -> `TestMetadataRoundTripAndValidation`、`TestBucketEncodingUpgradeAndOverflow`、`TestIncrByAndEvictionWithIndex`、`TestAlgorithm4FalseTopKFilter`、`TestM1ToM9ZeroSideEffectAndStats`、`TestM1HandDerivedKVExpectation`、`TestCFPageCacheCalibration`、`Test16BEncodingsRoundTrip`、`TestLowestTierHotItemProtection` | `CCMetadata`（`Encode`、`Decode`）、`CCParams`（`ToGeometry`、`IsValid`）、`CCHashItem`、`CCFingerprint`/`12`/`16`、`CCAltHash`、`CCAltBucketIndex`、`EncodeBucket`/`DecodeBucket`、`EncodeBucket16`/`DecodeBucket16`、`EncodeBucket16Narrow`/`DecodeBucket16Narrow`、`EncodeBucket12b4`/`DecodeBucket12b4`、`CuckooCounter`（`Add`、`IncrBy`、`Query`、`Count`、`List`）、`TopKStore`（`ReadCell`、`WriteCell`、`FlushTo`）、`ExecuteTopK`、`RunOne`、`RunCuckooFilterCalibration`、`KvrocksKV` |
| `tests/stage3_hk_test.cc` | `main` -> `TestMetadataEncodeDecode`、`TestBucketCodecAndNoDirtyOnNonDecay`、`TestMinHeapInvariantAndIndexSync`、`TestPr3242Calibration`、`TestH1ToH9ZeroSideEffectAndCCComparison`、`TestH1HandDerivedKVExpectation`、`TestHK4OptIIAndHeapUpdateSemantics` | `PrintExperimentTable`（被 `TestH1ToH9ZeroSideEffectAndCCComparison` 调用）、`HKMetadata`（`Encode`、`Decode`）、`HKParams`（`ToGeometry`）、`EncodeHKBucket`/`DecodeHKBucket`、`DecodeHKHeapSlot`、`HKFingerprint`、`HKCellIndex`、`HeavyKeeper`（`Add`、`IncrBy`、`Query`、`Count`、`List`）、`CuckooCounter`、`TopKStore`（`Prefetch`、`WriteCell`、`ReadSlot`、`ReadIndex`、`FlushTo`）、`ExecuteTopK`、`RunStream`、`RunPr3242Calibration`、`MakePr3242CalibrationParams`、`MakePr3242CalibrationTrace`、`ZipfCommandStream`、`KvrocksKV` |
| `tests/stage4_heap_fixed_test.cc` | `main` -> `TestWriteUpdateSwapReplaceClear`、`TestReadAllSlotItems`、`TestHeapMetaCorruption`、`TestOneMiBLimit`、`TestCuckooCounterHeapFixedEquivalence`、`TestHeavyKeeperHeapFixedEquivalence` | `MakeTail8`（被 `TestWriteUpdateSwapReplaceClear`、`TestHeapMetaCorruption` 调用）、`CountOpsByPrefix`（被 `TestWriteUpdateSwapReplaceClear` 调用）、`HeapFixedLayout`、`HeapItemFingerprint`、`EncodeHeapMeta`/`DecodeHeapMeta`、`TopKStore`（`ReadMetaSlot`、`NumMetaSlots`、`ReadSlotItem`、`ReadAllSlotItems`、`WriteSlotTail`、`WriteSlotFull`、`SwapMetaSlots`、`ClearMetaSlot`、`FlushTo`）、`CuckooCounter`、`HeavyKeeper`、`RunStream`、`ZipfCommandStream`、`KvrocksKV`（`NewBatch`、`Write`、`stats`、`SetRecordOps`、`op_log`、`ClearOpLog`、`snapshot`） |

### 9.2 测试文件内部辅助函数清单

| 辅助函数（文件与行号） | 作用 | Caller（调用方） | Callee（被调方） |
|---|---|---|---|
| `void DebugLogKV(const char *tag, const KvrocksKV &kv)`（`tests/stage1_test.cc:27`） | 调试模式下打印 `KvrocksKV` 统计与快照键数 | `TestHeapBlob`、`TestHeapSlot`、`TestHeapIndex` | `KvrocksKV::stats`、`KvrocksKV::snapshot` |
| `void PrintExperimentTable(const std::string &title, const std::vector<ExperimentResult> &results)`（`tests/stage3_hk_test.cc:307`） | 打印 H1–H9 与 M1–M9 对比结果表 | `TestH1ToH9ZeroSideEffectAndCCComparison` | `std::cout` |
| `std::string MakeTail8(uint32_t a, uint32_t b)`（`tests/stage4_heap_fixed_test.cc:35`） | 构造 8 B 大端测试 `tail` 字节串 | `TestWriteUpdateSwapReplaceClear`、`TestHeapMetaCorruption` | `std::string::push_back` |
| `size_t CountOpsByPrefix(const std::vector<KVOpRecord> &log, KVOpRecord::Type type, char prefix)`（`tests/stage4_heap_fixed_test.cc:43`） | 按操作类型与 subkey 首字节前缀统计 `op_log` 条数 | `TestWriteUpdateSwapReplaceClear` | `KVOpRecord` 字段访问 |

---

## 10. 自动化编排、绘图与日志解析脚本（`scripts/`）

本节调用关系口径：Callee 仅记录项目内函数、项目编译产物（`topk_sim_bench`）与项目内脚本（`plot_bench_csv.py` / `plot_bench_csv_en.py`），不展开系统通用工具（如 `sed`、`awk`、`grep`、`cp`、`mv`、`rm`、`mkdir`、`cat`、`tail`）。

`scripts/ch/` 与 `scripts/en/` 提供中英文两套对等脚本，CLI 参数、内部函数名及项目内调用关系完全一致：
- `scripts/ch/topk_bench.sh` ↔ `scripts/en/topk_bench_en.sh`
- `scripts/ch/plot_bench_csv.py` ↔ `scripts/en/plot_bench_csv_en.py`
- `scripts/ch/parse_rocksdb_log.py` ↔ `scripts/en/parse_rocksdb_log_en.py`

### 10.1 `topk_bench.sh` / `topk_bench_en.sh`

| API / 函数或子命令 | 作用 | Caller（调用方） | Callee（被调方，项目内） |
|---|---|---|---|
| CLI 主入口与 `plot` 子命令 | 交互式或非交互式配置实验参数、逐组调用实测二进制、合并 CSV 并可选出图 | 用户 CLI | `usage`、`run_plot_subcommand`、`ask_yn`、`ask_choice`、`trim_upper`、`format_scale_tag`、`validate_cc_encoding`、`compute_case_lists`、`save_plan_file`、`cleanup`（经 `trap cleanup EXIT` 注册）、项目二进制 `topk_sim_bench`（RocksDB 版或内存版）、项目脚本 `plot_bench_csv.py`（或 `plot_bench_csv_en.py`，经 `python3` 启动） |
| `run_plot_subcommand(...)` | 独立出图子命令：按输入 CSV/目录生成 HTML 报告 | 主入口（`$1 == "plot"`） | 项目脚本 `plot_bench_csv.py`（或 `plot_bench_csv_en.py`，经 `python3` 启动） |
| `compute_case_lists(raw_cases, skip_cases)` | 展开并过滤 M1–M9 / H1–H9 方案列表 | 主流程 | `trim_upper` |
| `save_plan_file()` | 将当前配置写入 `run_plan_full.env`（供 `bench_main.cc --plan=` 消费） | 主流程 | 无（直接写盘） |
| `ask_yn` / `ask_choice` / `format_scale_tag` / `validate_cc_encoding` / `cleanup` | 交互提示、规模标签格式化、编码参数校验与临时配置清理 | 主流程；`cleanup` 由 `trap cleanup EXIT`（`topk_bench.sh:30` / `topk_bench_en.sh:30`）在脚本退出时触发 | 无（仅调用 Shell 内建与系统工具） |

### 10.2 `plot_bench_csv.py` / `plot_bench_csv_en.py`

| API / 函数 | 作用 | Caller（调用方） | Callee（被调方） |
|---|---|---|---|
| `main()`（CLI：`--input/-i`、`--output/-o`、`--title/-t`） | 读取 CSV 并注入模板生成离线交互式 HTML + SVG 报告 | `topk_bench.sh` / `topk_bench_en.sh`、用户 CLI | `load_rows`、`html.escape`、`json.dumps`、`Path.write_text` |
| `load_rows(input_paths)` | 扫描文件或目录内 `results_*.csv` 并映射 `LAYOUT_MAP` | `main` | `csv.DictReader`、`parse_optional_float` |
| `parse_optional_float(val)` | 将 `NA` 或空串解析为 `None`，否则转为 `float` | `load_rows` | `float` |
| 内嵌前端 JS（`showTip`、`hideTip`、`fmtNum`、`colorOf`、`applyTheme`、`makeBarChart`、`makeGroupedReadChart`、`makeParetoChart`、`bindTips`、`renderTable`） | 浏览器端渲染柱状图、分组读开销图、Pareto 散点图、排序表与主题切换 | 生成的 HTML 页面事件与初始化脚本 | 浏览器 DOM / SVG API |

### 10.3 `parse_rocksdb_log.py` / `parse_rocksdb_log_en.py`

| API / 函数 | 作用 | Caller（调用方） | Callee（被调方） |
|---|---|---|---|
| `main()`（CLI：`paths... [--csv 输出路径]`） | 汇总各 case 目录 RocksDB `LOG` 的最后一次 `STATISTICS` 命中率并可选导出 CSV | 用户 CLI | `find_case_dirs`、`summarize`、`csv.DictWriter` |
| `find_case_dirs(path)` / `logs_in(case_dir)` | 递归定位实验目录或 `db/<case>` 下的 `LOG` 与 `LOG.old.*` | `main`、`find_case_dirs` | `Path.glob`、`Path.iterdir` |
| `summarize(case_dir, logs)` | 提取 11 项 RocksDB ticker 并计算 `memtable_hit_ratio`、`bc_data_hit_ratio`、`sst_hit_total` | `main` | `parse_last_statistics`、`ratio` |
| `parse_last_statistics(log_path)` / `ratio(hit, miss)` | 正则解析 `LOG` 中最后一个 `STATISTICS:` 块与计算命中率 | `summarize` | `TICKER_RE`、`LOG_LINE_RE` |
