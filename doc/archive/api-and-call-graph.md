# TopK Co-Design Simulator: API Reference and Call Graph

This document catalogs the public APIs, constants, build targets, CLI options, and script entry points of the TopK simulator (`topk-simulator/mvp/`), along with their callers and callees.

Inclusion criteria:
- Each module table lists all public functions, class methods, C++20 concepts, structs/enums, and `constexpr` constants.
- Within internal `*_detail` namespaces, helpers implementing core algorithm, metric, or calibration logic (`runner_detail`, `cf_cal_detail`, `cc_detail`) are listed explicitly; low-level big-endian codecs and hash primitives (`heap_fixed_detail`, `store_detail`, `cc_meta_detail`, `hk_meta_detail`, `pr3242_detail`) are referenced in Callee columns.

## 1. Layered Architecture and Call Overview

The simulator uses a 5-layer decoupled architecture: scripts and entry points drive the workload and command execution layer; the execution layer invokes the algorithm and storage wrapper layers; the storage wrapper accesses embedded Kvrocks/RocksDB or the in-memory stub through layout policies and the KV adapter layer.

```mermaid
flowchart TD
  S["Scripts Layer (scripts/)\ntopk_bench_en.sh / run_*.sh / plot_*.py / parse_rocksdb_log_en.py"]
  E["Entry Layer\nmain.cc / bench_main.cc"]
  T["Test Layer\ntests/stage1..4_*test.cc"]
  R["Execution & Driver Layer\nexecute_topk.h / trace_runner.h"]
  CC["CC Algorithm & Calibration\ncc_metadata.h / cuckoo_counter.h / cf_calibration.h"]
  HK["HK Algorithm & Calibration\nhk_metadata.h / heavy_keeper.h / pr3242_layouts.h / hk_calibration.h"]
  ST["Storage Wrapper Layer\ntopk_store.h"]
  LY["Layout & Format Layer\nlayouts.h / heap_fixed.h"]
  KV["KV Adapter & Base Types\nkv_adapter.h / rocksdb_stub.h"]
  DB["External Backend (TOPK_SIM_USE_ROCKSDB=1)\nKvrocks engine::Storage / RocksDB / CuckooPageCache"]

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

## 2. Base Types and KV Adapter Layer

### 2.1 `common/rocksdb_stub.h`

When `TOPK_SIM_USE_ROCKSDB` is undefined, provides minimal stub types matching RocksDB public headers. When `TOPK_SIM_USE_ROCKSDB=1` is defined, includes `<rocksdb/slice.h>`, `<rocksdb/status.h>`, and `<rocksdb/write_batch_base.h>`.

| API / Type | Purpose | Callers | Callees |
|---|---|---|---|
| `rocksdb::Slice` (ctors, `data()`, `size()`, `empty()`, `ToString()`) | Binary byte-slice view | Explicit: `common/kv_adapter.h`, `common/heap_fixed.h`, `common/topk_store.h`, `common/execute_topk.h`, `cc/cc_metadata.h`, `cc/cf_calibration.h` (RocksDB mode: `CFBatchCounter::PutCF`/`DeleteCF`), `cc/cuckoo_counter.h`, `hk/hk_metadata.h`, `hk/heavy_keeper.h`, `hk/hk_calibration.h`, `tests/stage2_cc_test.cc`, `tests/stage3_hk_test.cc`; implicit from `std::string`: `tests/stage1_test.cc`, `tests/stage4_heap_fixed_test.cc` | `std::string`, `std::string_view` |
| `rocksdb::Status::OK()` | Construct OK status | `common/kv_adapter.h`, `common/heap_fixed.h`, `common/topk_store.h`, `common/execute_topk.h`, `cc/cc_metadata.h`, `cc/cf_calibration.h`, `cc/cuckoo_counter.h`, `hk/hk_metadata.h`, `hk/heavy_keeper.h`, `hk/hk_calibration.h` | `Status(Code::kOk)` |
| `rocksdb::Status::NotFound(msg)` | Construct NotFound status | `common/kv_adapter.h` (in-memory `KvrocksKV::Get`/`MultiGet`), `cc/cf_calibration.h` (`RefMemKV::Get`/`MultiGet`) | `Status(Code::kNotFound, msg)` |
| `rocksdb::Status::Corruption(msg)` | Construct Corruption status | `common/heap_fixed.h`, `common/topk_store.h`, `cc/cc_metadata.h`, `cc/cf_calibration.h`, `cc/cuckoo_counter.h`, `hk/hk_metadata.h`, `hk/heavy_keeper.h`, `hk/hk_calibration.h` | `Status(Code::kCorruption, msg)` |
| `rocksdb::Status::NotSupported(msg)` | Construct NotSupported status (including > 1 MiB record guard) | `common/topk_store.h` (`PutChecked`), `cc/cuckoo_counter.h` (`ValidateReady`/`ReadBucket`/`WriteBucket`) | `Status(Code::kNotSupported, msg)` |
| `rocksdb::Status::InvalidArgument(msg)` | Construct InvalidArgument status | `common/kv_adapter.h`, `common/heap_fixed.h`, `common/topk_store.h`, `common/execute_topk.h`, `cc/cf_calibration.h`, `cc/cuckoo_counter.h`, `hk/hk_metadata.h`, `hk/heavy_keeper.h`, `hk/hk_calibration.h` | `Status(Code::kInvalidArgument, msg)` |
| `rocksdb::Status` predicates & formatting (`ok()`, `IsNotFound()`, `IsCorruption()`, `IsNotSupported()`, `msg()`, `ToString()`) | Status inspection and error text formatting | `common/kv_adapter.h`, `common/topk_store.h`, `common/execute_topk.h`, `common/trace_runner.h`, `cc/cf_calibration.h`, `cc/cuckoo_counter.h`, `hk/heavy_keeper.h`, `hk/hk_calibration.h`, `bench_main.cc`, `tests/stage1..4` | `std::string` |
| `rocksdb::WriteBatchBase` | Stub base class for atomic write batches | `common/kv_adapter.h` (`KvrocksKV::LocalBatch` base) | None |

### 2.2 `common/kv_adapter.h`

Defines the `KVBackend` concept, statistics structs, per-case `IsolatedStorageSession`, and dual-backend `KvrocksKV` (in-memory ordered map vs. embedded Kvrocks `engine::Storage`).

| API / Type | Purpose | Callers | Callees |
|---|---|---|---|
| `inline constexpr uint64_t kRocksDBInternalKeyFixedOverhead = 24` | Fixed Kvrocks `InternalKey` header overhead in bytes (keeps stub and RocksDB `write_bytes` aligned) | `KvrocksKV::Write` (stub mode), `cc/cf_calibration.h` (`RefMemKV::Put`/`Delete`) | Compile-time constant |
| `KVBackend` (C++20 concept) | Constrains `typename KV::Batch` and 8 methods: `Get`, `MultiGet`, `NewBatch`, `Put`, `Delete`, `Write`, `ReserveMetadata`, `stats` | `common/topk_store.h` (`TopKStore`), `common/execute_topk.h` (`ExecuteTopK`), `hk/hk_calibration.h` (`Pr3242CalibrationStore`), `static_assert(KVBackend<KvrocksKV>)` | Compile-time check |
| `KVStats` / `KVOpRecord` / `RocksDBStatsSnapshot` / `SpaceMetricsSnapshot` | Logical KV stats, op log, and RocksDB physical/space snapshots | `KvrocksKV`, `IsolatedStorageSession`, `common/trace_runner.h`, `cc/cf_calibration.h`, `hk/hk_calibration.h`, `bench_main.cc`, `tests/stage1..4` | Defaulted `operator==` |
| `IsolatedStorageSession::IsolatedStorageSession(conf_path, db_dir, keep_db_dir)` / `~IsolatedStorageSession()` | RAII creation and cleanup of isolated `engine::Storage` and `engine::Context` (no-op in stub mode) | `common/trace_runner.h` (`RunStream`), `cc/cf_calibration.h` (`RunCuckooFilterCalibration`), `hk/hk_calibration.h` (`RunPr3242Calibration`) | `Config::Load`, `engine::Storage::Open`, `engine::Storage::CloseDB`, `std::filesystem` |
| `IsolatedStorageSession::storage()` / `ctx()` / `db_dir()` | Access embedded storage handle and directory (RocksDB mode) | `common/trace_runner.h` (`RunStream`), `cc/cf_calibration.h`, `hk/hk_calibration.h` | Member access |
| `IsolatedStorageSession::SnapshotRocksDBStats()` | Snapshot `BLOCK_CACHE_HIT/MISS`, `COMPACT_WRITE_BYTES`, `WAL_FILE_BYTES`, `FLUSH_WRITE_BYTES` | `common/trace_runner.h` (`RunStream`) | `rocksdb::Statistics::getTickerCount` |
| `IsolatedStorageSession::WaitForBackgroundCompactions(timeout)` | Wait for active and queued background compaction/flush jobs | `common/trace_runner.h` (`RunStream`), `IsolatedStorageSession::CollectSpaceMetrics` | `rocksdb::DB::WaitForCompact` |
| `IsolatedStorageSession::QueryCurrentSstBytes(out_bytes)` | Query current SST bytes of `PrimarySubkey` CF | `common/trace_runner.h` (`RunStream`) | `engine::Storage::GetCFHandle`, `rocksdb::DB::GetIntProperty` |
| `IsolatedStorageSession::CollectSpaceMetrics(run_full_compact)` | Run Flush, optional full CompactRange, and full scan to measure logical bytes, SST size, and page utilization | `common/trace_runner.h` (`RunStream`) | `engine::Storage::FlushMemTable`, `engine::Storage::Compact`, `WaitForBackgroundCompactions`, `engine::Storage::NewIterator`, `rocksdb::DB::GetIntProperty` |
| `IsolatedStorageSession::DumpRocksDBStats(out_path)` | Write full RocksDB Statistics text to file | `common/trace_runner.h` (`RunStream`) | `rocksdb::Statistics::ToString`, `std::ofstream` |
| `KvrocksKV::ReserveMetadata()` | Write valid Metadata aligned with `version_` to metadata CF (no-op OK in stub mode) | `common/execute_topk.h` (`ExecuteTopK` on `kReserve`), `cc/cf_calibration.h`, `hk/hk_calibration.h` | `Metadata::Encode`, `engine::Storage::GetWriteBatchBase`, `WriteBatchBase::Put`, `engine::Storage::Write` |
| `KvrocksKV::Get(subkey, value)` | Point lookup for a subkey, incrementing `get_count` | `common/topk_store.h` (`LoadPage`, `LoadSlot`, `EnsureHeapBlobLoaded`, `EnsureHeapMetaLoaded`, `ReadSlotItem`, `ReadIndex`), `hk/hk_calibration.h` (`Pr3242CalibrationStore::LoadAll`, `RunPr3242Calibration`) | `EncodeSubKey`, `engine::Storage::Get` (or in-memory `store_.find`) |
| `KvrocksKV::MultiGet(subkeys, values, statuses)` | Batch lookup, incrementing `multiget_calls` and `multiget_keys` | `common/topk_store.h` (`Prefetch`, `ReadAllSlotItems`) | `EncodeSubKey`, `engine::Storage::MultiGet` (or in-memory `store_.find`) |
| `KvrocksKV::NewBatch()` | Create a per-command atomic WriteBatch | `common/execute_topk.h` (`ExecuteTopK`), `cc/cf_calibration.h`, `hk/hk_calibration.h`, `tests/stage1..4` | `engine::Storage::GetWriteBatchBase` (or `LocalBatch`) |
| `KvrocksKV::Put(batch, subkey, value)` | Stage a Put into batch and account pending `write_bytes` | `common/topk_store.h` (`PutChecked` / `FlushTo`), `hk/hk_calibration.h` (`Pr3242CalibrationStore::InitReserve` / `FlushTo`) | `EncodeSubKey`, `WriteBatchBase::Put` |
| `KvrocksKV::Delete(batch, subkey)` | Stage a Delete into batch and account pending `write_bytes` | `common/topk_store.h` (`FlushTo`) | `EncodeSubKey`, `WriteBatchBase::Delete` |
| `KvrocksKV::Write(batch)` | Atomically commit batch and update `KVStats` / `op_log_` | `common/execute_topk.h` (`ExecuteTopK`), `cc/cf_calibration.h`, `hk/hk_calibration.h`, `tests/stage1..4` | `engine::Storage::Write` (or in-memory `store_`) |
| `KvrocksKV::stats()` / `ResetStats()` | Read or reset `KVStats` | `common/trace_runner.h` (`RunStream`), `cc/cf_calibration.h`, `hk/hk_calibration.h`, `tests/stage1..4` | Member access |
| `KvrocksKV::SetRecordOps(enable)` / `op_log()` / `ClearOpLog()` | Toggle and read operation log | `tests/stage4_heap_fixed_test.cc` (`TestWriteUpdateSwapReplaceClear`), calibration/debug | Member access |
| `KvrocksKV::snapshot()` | Return const reference to in-memory `store_` (stub mode only) | `tests/stage1_test.cc`, `tests/stage4_heap_fixed_test.cc` | Member access |

---

## 3. Layout Policies and Heap-Fixed Metadata Format

### 3.1 `common/layouts.h`

Defines `Geometry`, `CellLayout` / `SlotLayout` concepts, and 5 compile-time layout policies injected into `TopKStore`.

| API / Type & Signature | Purpose | Callers | Callees |
|---|---|---|---|
| `inline constexpr uint32_t kRocksDBDefaultBlockSize = 16384` | Default RocksDB data block ceiling (bytes) | `CCParams::IsValid`, `HKParams::IsValid`, `tests/stage2_cc_test.cc`, `tests/stage3_hk_test.cc` | Compile-time constant |
| `inline constexpr uint64_t kMaxSingleRecordBytes = 1ULL << 20` | Single KV record size guard (1 MiB) | `TopKStore::PutChecked`, `tests/stage4_heap_fixed_test.cc` | Compile-time constant |
| `kBucketSubKeyPrefix = 'B'` / `kHeapSubKeyPrefix = 'H'` / `kIndexSubKeyPrefix = 'I'` / `kValueSubKeyPrefix = 'V'` | 1-byte subkey namespace prefixes | `Bucket*Layout::SubKey` (`'B'`); `Heap*Layout::SubKey`, `tests/stage4_heap_fixed_test.cc` (`'H'`); `store_detail::MakeIndexSubKey` (`'I'`); `HeapFixedLayout::ValueSubKey`, `tests/stage4_heap_fixed_test.cc` (`'V'`) | Compile-time constant |
| `void AppendBigEndian64(std::string *dst, uint64_t value)` | Append 64-bit big-endian integer | `BucketPageLayout::SubKey`, `HeapSlotLayout::SubKey`, `cc/cc_metadata.h` (`CCMetadata::Encode`), `hk/pr3242_layouts.h` | `std::string::push_back` |
| `struct Geometry` (`total_cells`, `cell_bytes`, `page_size`) | Counter-array geometry descriptor | `CCParams::ToGeometry`, `HKParams::ToGeometry`, `TopKStore`, `RunStream`, `RunOne`, `main.cc`, `bench_main.cc`, `cc/cf_calibration.h`, `tests/stage1..4` | None |
| `concept CellLayout<L>` (`RecordOf`, `OffsetOf`, `RecordSize`, `SubKey`) | Bucket-segment layout policy concept | `TopKStore`, `ExecuteTopK`, `RunStream`, `RunOne`, `bench_main.cc`, `static_assert` | Compile-time check |
| `concept SlotLayout<L>` (`RecordOf`, `SubKey`) | Heap-segment layout policy concept | `TopKStore`, `ExecuteTopK`, `RunStream`, `RunOne`, `bench_main.cc`, `static_assert` | Compile-time check |
| `BucketPageLayout` (`BucketsPerPage`, `RecordOf`, `OffsetOf`, `RecordSize`, `SubKey`) | Paged bucket layout (`'B' + BE64(page)`, supports short tail page) | `TopKStore`, `main.cc`, `bench_main.cc`, `cc/cf_calibration.h`, `tests/stage1..4` | `AppendBigEndian64` |
| `BucketBlobLayout` (`RecordOf`, `OffsetOf`, `RecordSize`, `SubKey`) | Single-record bucket blob layout (`'B'`) | `TopKStore`, `main.cc`, `bench_main.cc`, `tests/stage2_cc_test.cc`, `tests/stage3_hk_test.cc` | None |
| `HeapBlobLayout` (`RecordOf`, `SubKey`) | Single-record heap blob layout (`'H'`) | `TopKStore`, `main.cc`, `bench_main.cc`, `cc/cf_calibration.h`, `tests/stage1..4` | None |
| `HeapSlotLayout` (`RecordOf`, `SubKey`) | Per-slot heap layout (`'H' + BE64(slot)`) | `TopKStore`, `main.cc`, `bench_main.cc`, `tests/stage1..3` | `AppendBigEndian64` |
| `HeapFixedLayout` (`RecordOf`, `SubKey`, `ValueSubKey`) | Hot fixed metadata `'H'` separated from raw items `'V' + BE32(item_index)` | `TopKStore` (`kHeapFixed` path), `tests/stage4_heap_fixed_test.cc` | Bit-shift encoding |

### 3.2 `common/heap_fixed.h`

Defines `HeapMetaSlot`, binary codec, and independent 64-bit item fingerprint for `Heap-Fixed`.

| API / Type | Purpose | Callers | Callees |
|---|---|---|---|
| `inline constexpr size_t kHeapMetaSlotFixedOverhead = 13` | Fixed per-slot bytes excluding `tail` (`1 + 8 + 4`) | `EncodeHeapMeta`, `DecodeHeapMeta` | Compile-time constant |
| `inline constexpr uint64_t kHeapItemFingerprintSeed = 0x243F6A8885A308D3ULL` | Fixed 64-bit seed for `HeapItemFingerprint` | `HeapItemFingerprint` | Compile-time constant |
| `HeapMetaSlot` (with defaulted `operator==`) | Fixed-size slot metadata (`present`, `fp`, `tail`, `item_index`) | `common/topk_store.h`, `cc/cuckoo_counter.h`, `hk/heavy_keeper.h`, `tests/stage4_heap_fixed_test.cc` | Defaulted comparison |
| `HeapItemFingerprint(item)` | Compute 64-bit MurmurHash2 fingerprint with `kHeapItemFingerprintSeed` | `common/topk_store.h` (`WriteSlotFull`), `cc/cuckoo_counter.h`, `hk/heavy_keeper.h`, `tests/stage4_heap_fixed_test.cc` | `heap_fixed_detail::MurmurHash64A` |
| `EncodeHeapMeta(slots, tail_bytes, out)` | Encode `[slot_count:4B][slot * N]`, validating `tail` lengths | `common/topk_store.h` (`FlushTo`), `tests/stage4_heap_fixed_test.cc` | `heap_fixed_detail::AppendBE32`, `AppendBE64` |
| `DecodeHeapMeta(raw, tail_bytes, slots)` | Decode `HeapMeta` and validate length/flags | `common/topk_store.h` (`EnsureHeapMetaLoaded`), `tests/stage4_heap_fixed_test.cc` | `heap_fixed_detail::DecodeBE32`, `DecodeBE64` |

---

## 4. Generic Storage Wrapper Layer

### 4.1 `common/topk_store.h`

`TopKStore<KV, BL, HL, UseIndex>` translates logical algorithm operations into KV requests and maintains per-command page, slot, secondary-index, and `Heap-Fixed` caches.

| API | Constraint | Purpose | Callers | Callees |
|---|---|---|---|---|
| `static constexpr bool kUseIndex` | None | Compile-time flag for secondary index | `CuckooCounter`, `HeavyKeeper` | Compile-time constant |
| `static constexpr bool kHeapFixed` | None | Compile-time flag for `HeapFixedLayout` | `TopKStore`, `CuckooCounter`, `HeavyKeeper::kStoreHeapFixed` | Compile-time constant |
| `TopKStore(kv, geo, bl, hl)` | None | Construct per-command store wrapper | `common/trace_runner.h` (`RunStream`), `cc/cf_calibration.h`, `tests/stage1..4` | Member init |
| `Prefetch(cells)` | None | Deduplicated prefetch: 0 missing -> no-op, 1 -> `Get`, >= 2 -> `MultiGet` | `CuckooCounter`, `HeavyKeeper`, `cc/cf_calibration.h`, `tests/stage3_hk_test.cc` | `BL::RecordOf`, `BL::SubKey`, `BL::RecordSize`, `LoadPage`, `KV::MultiGet`, `NormalizePage` |
| `ReadCell(cell, out)` | None | Read fixed-size bucket bytes (cache hit or point `Get` fallback) | `CuckooCounter::ReadBucket`, `HeavyKeeper`, `cc/cf_calibration.h`, `tests/stage2_cc_test.cc` | `BL::RecordOf`, `BL::OffsetOf`, `LoadPage` |
| `WriteCell(cell, in)` | None | Write fixed-size bucket bytes; marks dirty only on change | `CuckooCounter::WriteBucket`, `HeavyKeeper::IncrBy`, `cc/cf_calibration.h`, `tests/stage2_cc_test.cc`, `tests/stage3_hk_test.cc` | `BL::RecordOf`, `BL::OffsetOf`, `LoadPage` |
| `ReadSlot(slot, out)` | `!kHeapFixed` | Read variable-length slot bytes | `CuckooCounter`, `HeavyKeeper`, `tests/stage1_test.cc`, `tests/stage3_hk_test.cc` | `EnsureHeapBlobLoaded` / `LoadSlot` |
| `WriteSlot(slot, in)` | `!kHeapFixed` | Write or clear variable-length slot bytes | `CuckooCounter::UpdateHeap`, `HeavyKeeper::WriteHeapEntry`, `tests/stage1_test.cc` | `EnsureHeapBlobLoaded` / `LoadSlot` |
| `ReadMetaSlot(slot, out)` | `kHeapFixed` | Read one fixed slot from `HeapMeta` (loads `'H'` in 1 `Get`) | `CuckooCounter`, `HeavyKeeper`, `tests/stage4_heap_fixed_test.cc` | `EnsureHeapMetaLoaded`, `MakeEmptyMetaSlot` |
| `NumMetaSlots()` | `kHeapFixed` | Return loaded `HeapMeta` slot count (no KV I/O) | `CuckooCounter::List`, `HeavyKeeper::List`, `tests/stage4_heap_fixed_test.cc` | Member access |
| `ReadSlotItem(slot, item)` | `kHeapFixed` | Read raw item string from `'V'` record for a slot | `CuckooCounter::UpdateHeap`, `HeavyKeeper::IncrBy`, `tests/stage4_heap_fixed_test.cc` | `EnsureHeapMetaLoaded`, `HeapFixedLayout::ValueSubKey`, `KV::Get` |
| `ReadAllSlotItems(items)` | `kHeapFixed` | Batch-read all occupied `'V'` records via single `MultiGet` | `CuckooCounter::List`, `HeavyKeeper::List`, `tests/stage4_heap_fixed_test.cc` | `EnsureHeapMetaLoaded`, `HeapFixedLayout::ValueSubKey`, `KV::MultiGet` |
| `WriteSlotTail(slot, tail)` | `kHeapFixed` | Update only fixed `tail` in `HeapMeta` (no `'V'` write) | `CuckooCounter::UpdateHeap`, `HeavyKeeper::IncrBy`, `tests/stage4_heap_fixed_test.cc` | `EnsureHeapMetaLoaded` |
| `WriteSlotFull(slot, item, tail, item_index)` | `kHeapFixed` | Insert/replace slot in `HeapMeta` and dirty `'V'` record | `CuckooCounter::UpdateHeap`, `HeavyKeeper::IncrBy`, `tests/stage4_heap_fixed_test.cc` | `EnsureHeapMetaLoaded`, `HeapItemFingerprint` |
| `SwapMetaSlots(a, b)` | `kHeapFixed` | Swap two `HeapMeta` slots without touching `'V'` records | `HeavyKeeper` (`SiftUp`, `SiftDown`), `tests/stage4_heap_fixed_test.cc` | `EnsureHeapMetaLoaded` |
| `ClearMetaSlot(slot)` | `kHeapFixed` | Clear `present` flag (retains `'V'` record) | `tests/stage4_heap_fixed_test.cc` | `EnsureHeapMetaLoaded` |
| `ReadIndex(item, slot)` | `UseIndex` | Look up 4 B slot index for `'I' + item` | `CuckooCounter`, `HeavyKeeper`, `tests/stage1_test.cc`, `tests/stage3_hk_test.cc` | `store_detail::MakeIndexSubKey`, `KV::Get`, `store_detail::DecodeBigEndian32` |
| `WriteIndex(item, slot)` | `UseIndex` | Stage secondary index update | `CuckooCounter::UpdateHeap`, `HeavyKeeper`, `tests/stage1_test.cc` | Cache write |
| `DeleteIndex(item)` | `UseIndex` | Mark secondary index entry for deletion | `CuckooCounter::UpdateHeap`, `HeavyKeeper::IncrBy`, `tests/stage1_test.cc` | Cache delete flag |
| `FlushTo(batch)` | None | Stage all dirty pages, slots, `HeapMeta`, `'V'` records, and index entries into `batch` (enforces 1 MiB guard; converts cleared existing records to `Delete`) | `common/execute_topk.h` (`ExecuteTopK`), `cc/cf_calibration.h`, `tests/stage1..4` | `BL::SubKey`, `HL::SubKey`, `HeapFixedLayout::ValueSubKey`, `EncodeHeapBlob`, `EncodeHeapMeta`, `KV::Put`, `KV::Delete` |

---

## 5. Command Execution and Workload Driver Layer

### 5.1 `common/execute_topk.h`

| API / Type | Purpose | Callers | Callees |
|---|---|---|---|
| `CommandType` / `TopKCommand` / `CommandReply` | Enum (`kReserve`, `kAdd`, `kIncrBy`, `kQuery`, `kCount`, `kList`, `kInfo`), command descriptor, and reply container | `common/trace_runner.h`, `hk/hk_calibration.h`, `main.cc`, `bench_main.cc`, `tests/stage1..4` | None |
| `TopKAlgorithm` (C++20 concept) | Requires `Add`, `IncrBy`, `Query`, `Count`, `List` | `ExecuteTopK` | Compile-time check |
| `ExecuteTopK(cmd, kv, store, algo, reply)` | Unified dispatcher for 7 commands; `kReserve` calls `ReserveMetadata()`; `kAdd`/`kIncrBy` commit via `FlushTo` + `kv.Write`; read commands emit zero writes | `common/trace_runner.h` (`RunStream`), `tests/stage2_cc_test.cc`, `tests/stage3_hk_test.cc` | `KV::ReserveMetadata`, `KV::NewBatch`, `KV::Write`, `TopKStore::FlushTo`, `Algo::*` |

### 5.2 `common/trace_runner.h`

| API / Type | Purpose | Callers | Callees |
|---|---|---|---|
| `Rng` (`Rng(seed)`, `NextU64()`, `NextUnitDouble()`) | Deterministic `std::mt19937_64` RNG | `ZipfCommandStream`, `RunStream`, `CuckooCounter`, `HeavyKeeper`, `hk/hk_calibration.h`, `tests/stage2..4` | `std::mt19937_64`, `std::uniform_real_distribution` |
| `Trace` / `WorkloadConfig` / `AccuracyMetrics` / `RunOptions` / `StorageMetrics` / `ExperimentResult` | Static trace, workload config, accuracy/storage metrics, and per-case summary | `RunStream`, `RunOne`, `main.cc`, `bench_main.cc`, `hk/hk_calibration.h`, `tests/stage1..4` | None |
| `ZipfCommandStream` (ctor, `Reset()`, `ForkForWorker()`, `config()`, `Next(out)`) | Constant-memory streaming Zipf generator (`kReserve` + N commands + `kList`) | `bench_main.cc`, `RunStream`, `tests/stage1_test.cc`, `tests/stage3_hk_test.cc`, `tests/stage4_heap_fixed_test.cc` | `Rng`, `BuildCdf`, `SampleItem` |
| `ExactTopKOracle` (`Observe(cmd)`, `Evaluate(k, predicted)`) | Tracks exact item frequencies and computes Recall, Precision, and ARE | `RunStream`, `tests/stage1_test.cc` | `std::nth_element`, hash map |
| `RunStream<AlgoTpl, BL, HL, UseIndex>(...)` | Runs one benchmark case in an `IsolatedStorageSession` with warmup reset, latency sampling, multi-instance threading, compaction drain, and physical/space/page-utilization metrics | `RunOne`, `bench_main.cc`, `tests/stage3_hk_test.cc`, `tests/stage4_heap_fixed_test.cc` | `TopKStore`, `AlgoTpl`, `ExecuteTopK`, `ZipfCommandStream::ForkForWorker`, `ExactTopKOracle`, `IsolatedStorageSession`, `KvrocksKV`, `runner_detail::PercentileUs`, `runner_detail::PopulatePhysicalMetrics` |
| `RunOne<AlgoTpl, BL, HL, UseIndex>(...)` | Adapter wrapping a static `Trace` and delegating to `RunStream` | `main.cc`, `tests/stage2_cc_test.cc` | `RunStream` |
| `runner_detail::PercentileUs` / `SaturatingDelta` / `PopulatePhysicalMetrics` | Latency percentile calculation, saturating unsigned delta, and RocksDB physical metric aggregation | `RunStream` | `std::nth_element`, `std::ceil`, `std::max` |

---

## 6. Cuckoo Counter (CC) Algorithm and Calibration Layer

### 6.1 `cc/cc_metadata.h`

| API / Type | Purpose | Callers | Callees |
|---|---|---|---|
| `CCBucketEncoding` / `IsValidCCBucketEncoding(enc)` / `CCBucketEncodedBytes(enc)` | 6 bucket encodings (`k8B_4Entries`, `k16B_3Entries`, `k16B_3Entries_Narrow`, `k16B_4Entries_12b`, `k16B_4Entries_16b`, `k16B_4Entries_16b24`), validation, and encoded width (8 B or 16 B) | `CCParams::IsValid`, `CCParams::ToGeometry`, `CCMetadata::Decode`, `CuckooCounter`, `bench_main.cc`, `tests/stage2_cc_test.cc` | Enum switch |
| `CCParams::IsValid()` / `CCParams::ToGeometry()` | Validate `k`, power-of-two `w`, `page_size`, `epsilon`, and export `Geometry` (`2 * w` buckets) | `CCMetadata::Decode`, `CuckooCounter::ValidateReady`, `main.cc`, `bench_main.cc`, `tests/stage2_cc_test.cc`, `tests/stage4_heap_fixed_test.cc` | `IsValidCCBucketEncoding`, `CCBucketEncodedBytes`, `std::has_single_bit` |
| `CCMetadata::kEncodedSize` (`37`) / `Encode(dst)` / `Decode(input)` | Fixed 37-byte big-endian metadata serialization and deserialization | `tests/stage2_cc_test.cc` | `AppendBigEndian64`, `cc_meta_detail::*`, `IsValidCCBucketEncoding`, `CCParams::IsValid` |

### 6.2 `cc/cuckoo_counter.h`

| API / Type | Purpose | Callers | Callees |
|---|---|---|---|
| `CCHashItem(item)` | 64-bit MurmurHash2 primary hash (seed = 0, bit-identical to `HllMurMurHash64A`) | `CuckooCounter`, `tests/stage2_cc_test.cc` | `cc_detail::HllMurMurHash64A` |
| `CCFingerprint` / `CCFingerprint12` / `CCFingerprint16` | Non-zero 8 / 12 / 16-bit fingerprints | `CuckooCounter::ComputeFingerprint`, `tests/stage2_cc_test.cc` | Modulo + 1 |
| `CCAltHash(fp, h1)` / `CCAltBucketIndex(bucket_idx, fp, w)` | Partial-key XOR alternate hash and involution-symmetric bucket index | `CuckooCounter`, `tests/stage2_cc_test.cc` | XOR & mask |
| `CCEntry` / `CCBucket` / `CCSlot` | In-memory bucket entry, bucket view (with per-encoding tier ceiling constants), and `(1+epsilon)k` heap slot | `EncodeBucket*`/`DecodeBucket*`, `CuckooCounter`, `tests/stage2_cc_test.cc` | Defaulted `operator==` |
| `EncodeBucket*` / `DecodeBucket*` (`8b`, `16b`, `16b-narrow`, `12b4`, `16b4`, `16b4-24`) | Pure codecs for all 6 CC bucket encodings | `CuckooCounter::ReadBucket`, `CuckooCounter::WriteBucket`, `tests/stage2_cc_test.cc` | Bit/byte packing |
| `EncodeSlot` / `DecodeSlot` / `EncodeCCTail` / `DecodeCCTail` | Variable-length `CCSlot` codec and 8 B `Heap-Fixed` tail codec | `CuckooCounter`, `tests/stage4_heap_fixed_test.cc` | `cc_meta_detail::AppendBigEndian32`, `DecodeBigEndian32` |
| `CuckooCounter::Add` / `IncrBy` / `Query` / `Count` / `List` | TopK algorithm methods implementing Algorithms 1–4 (promotion, kickout, saturation, and Algorithm 4 false-positive filtering in `List`) | `ExecuteTopK`, `RunStream`, `tests/stage2_cc_test.cc`, `tests/stage4_heap_fixed_test.cc` | `Store::*`, `CCHashItem`, `CCAltHash`, `EncodeBucket*`/`DecodeBucket*`, `HeapItemFingerprint`, `Rng::NextU64` |

### 6.3 `cc/cf_calibration.h`

Implements CA-1 calibration comparing `TopKStore + BucketPageLayout` against Kvrocks `redis::CuckooPageCache` (or an in-memory reference model in stub mode).

| API / Type | Purpose | Callers | Callees |
|---|---|---|---|
| `CFCalibrationReport` | CA-1 calibration report struct | `RunCuckooFilterCalibration`, `main.cc`, `bench_main.cc`, `tests/stage2_cc_test.cc` | None |
| `RunCuckooFilterCalibration(seed, report, kvrocks_conf, base_db_dir)` | Drives both sides with identical bucket ops (prefetch, short tail page, zero-page Delete, same-value write diff, seeded random ops) and asserts exact readback and 3 B subkey delta | `main.cc`, `bench_main.cc`, `tests/stage2_cc_test.cc` | `cf_cal_detail::BuildCalibrationOps`, `cf_cal_detail::DiffStats`, `IsolatedStorageSession`, `KvrocksKV`, `TopKStore`, `cf_cal_detail::RefMemKV`, `cf_cal_detail::CFPageCacheRef`, `redis::CuckooPageCache` (RocksDB mode) |

---

## 7. HeavyKeeper (HK) Algorithm, Compatibility Layouts, and Calibration Layer

### 7.1 `hk/hk_metadata.h`

| API / Type | Purpose | Callers | Callees |
|---|---|---|---|
| `HKParams::IsValid()` / `HKParams::ToGeometry()` | Validate `k`, `width`, `depth`, `decay`, `page_size`, and export `Geometry` (`width * depth` 8 B buckets) | `HKMetadata::Decode`, `HeavyKeeper`, `hk/hk_calibration.h`, `main.cc`, `bench_main.cc`, `tests/stage3_hk_test.cc`, `tests/stage4_heap_fixed_test.cc` | Range checks |
| `HKMetadata::kEncodedSize` (`32`) / `Encode(dst)` / `Decode(input)` | Fixed 32-byte big-endian metadata codec | `hk/hk_calibration.h`, `tests/stage3_hk_test.cc` | `hk_meta_detail::*`, `HKParams::IsValid` |

### 7.2 `hk/heavy_keeper.h`

| API / Type | Purpose | Callers | Callees |
|---|---|---|---|
| `kHKFingerprintSeed` (`1919U`) / `HKMurmurHash2` / `HKFingerprint` / `HKCellIndex` | Little-endian MurmurHash2 matching RedisBloom/PR `#3242`, 32-bit fingerprint, and row bucket index | `HeavyKeeper`, `Pr3242CalibrationStore`, `RunPr3242Calibration`, `tests/stage3_hk_test.cc` | Hash computation |
| `HKBucket` / `EncodeHKBucket` / `DecodeHKBucket` | 8 B bucket (`4 B fp + 4 B count`) codec | `HeavyKeeper`, `Pr3242CalibrationStore`, `tests/stage3_hk_test.cc` | Big-endian packing |
| `HKHeapEntry` / `EncodeHKHeapSlot` / `DecodeHKHeapSlot` / `EncodeHKTail` / `DecodeHKTail` | Variable-length min-heap slot codec and 4 B `Heap-Fixed` tail codec | `HeavyKeeper`, `Pr3242CalibrationStore`, `tests/stage3_hk_test.cc`, `tests/stage4_heap_fixed_test.cc` | `hk_meta_detail::AppendBE32`, `DecodeBE32` |
| `HeavyKeeper::Add` / `IncrBy` / `Query` / `Count` / `List` | TopK algorithm methods with Optimizations I & II, exact `pow(decay, count)` decay, and `k`-slot min-heap | `ExecuteTopK`, `RunStream`, `hk/hk_calibration.h`, `tests/stage3_hk_test.cc`, `tests/stage4_heap_fixed_test.cc` | `Store::*`, `HKFingerprint`, `HKCellIndex`, `Rng::NextUnitDouble`, `HeapItemFingerprint` |

### 7.3 `hk/pr3242_layouts.h` & `hk/hk_calibration.h`

| API / Type | Purpose | Callers | Callees |
|---|---|---|---|
| `BucketPr3242Layout` / `HeapPr3242Layout` | PR `#3242` field-level subkey layouts (calibration only) | `Pr3242CalibrationStore`, `RunPr3242Calibration` | `AppendBigEndian64`, `pr3242_detail::AppendBE32` |
| `kPr3242ExpectedGetCount` (`414`) / `kPr3242ExpectedAddPutCount` (`18`) / `MakePr3242CalibrationParams` / `MakePr3242CalibrationTrace` / `HKCalibrationReport` | Baseline counts, default calibration parameters (`width=8, depth=7, k=100`), trace, and report | `main.cc`, `bench_main.cc`, `tests/stage3_hk_test.cc` | None |
| `Pr3242CalibrationStore<KV>` / `RunPr3242Calibration(...)` | Full-load field-level store wrapper and CA-2 calibration runner verifying 414 Gets, 18 Puts, and persisted bytes | `main.cc`, `bench_main.cc`, `tests/stage3_hk_test.cc` | `IsolatedStorageSession`, `KvrocksKV`, `HeavyKeeper` |

---

## 8. Executables and Build Targets

### 8.1 `CMakeLists.txt`

- Option `TOPK_SIM_USE_ROCKSDB` (default `OFF`; injects `TOPK_SIM_USE_ROCKSDB=1` when enabled).
- Targets: `topk_sim_mvp` (`main.cc`), `topk_sim_bench` (`bench_main.cc`), `stage1_test` / `stage1_test_debug` (`tests/stage1_test.cc`), `stage2_cc_test` (`tests/stage2_cc_test.cc`), `stage3_hk_test` (`tests/stage3_hk_test.cc`), `stage4_heap_fixed_test` (`tests/stage4_heap_fixed_test.cc`).

### 8.2 `main.cc` (`topk_sim_mvp`)

| Function | Purpose | Callers | Callees |
|---|---|---|---|
| `main()` | Constructs a 4-command `Trace` and instantiates CC and HK layout matrices | CLI | `InstantiateCCMatrix`, `InstantiateHKMatrix` |
| `InstantiateCCMatrix` / `InstantiateHKMatrix` | Run CA-1 / CA-2 calibration and instantiate `M1`–`M11` / `H1`–`H11` | `main()` | `RunCuckooFilterCalibration`, `RunPr3242Calibration`, `RunOne` |

### 8.3 `bench_main.cc` (`topk_sim_bench`)

Benchmark CLI accepting `--key=value` flags (`-h` / `--help` standalone) and outputting a 37-column CSV:
- Plan & cases: `--plan=<env>`, `--cases=<M1,M10,...>`, `--page-size=<bytes>`
- Workload & scale: `--commands=<N>`, `--warmup=<N>`, `--universe=<N>`, `--alpha=<double>`, `--item-len=<bytes>`, `--workload=<write-heavy|read-heavy>`, `--budget=<bytes>`, `--k=<N>`, `--cc-encoding=<8b|16b|16b-narrow|12b4|16b4|16b4-24>`, `--cc-maxloop=<N>`, `--instances=<N>`, `--threads=<N>`, `--seed=<N>`
- Storage & toggles (`=0` or `=1`): `--latency=<0|1>`, `--calibrate=<0|1>`, `--conf=<kvrocks.conf>`, `--db-dir=<path>`, `--keep-db=<0|1>`, `--full-compact=<0|1>`, `--out=<results.csv>`

---

## 9. Unit Test Call Matrix (`tests/`)

| Test File | Test Functions | Core Callees |
|---|---|---|
| `tests/stage1_test.cc` | `TestHeapBlob`, `TestHeapSlot`, `TestHeapIndex`, `TestZipfStreamAndOracle`, `TestPageUtilization` | `KvrocksKV`, `TopKStore`, `ZipfCommandStream`, `ExactTopKOracle` |
| `tests/stage2_cc_test.cc` | `TestMetadataRoundTripAndValidation`, `TestBucketEncodingUpgradeAndOverflow`, `TestIncrByAndEvictionWithIndex`, `TestAlgorithm4FalseTopKFilter`, `TestM1ToM9ZeroSideEffectAndStats`, `TestM1HandDerivedKVExpectation`, `TestCFPageCacheCalibration`, `Test16BEncodingsRoundTrip`, `TestLowestTierHotItemProtection`, `Test16b4Single32BitSlotOverflow` | `CCMetadata`, `CCParams`, `CuckooCounter`, `EncodeBucket*`/`DecodeBucket*`, `TopKStore`, `ExecuteTopK`, `RunOne`, `RunCuckooFilterCalibration` |
| `tests/stage3_hk_test.cc` | `TestMetadataEncodeDecode`, `TestBucketCodecAndNoDirtyOnNonDecay`, `TestMinHeapInvariantAndIndexSync`, `TestPr3242Calibration`, `TestH1ToH9ZeroSideEffectAndCCComparison`, `TestH1HandDerivedKVExpectation`, `TestHK4OptIIAndHeapUpdateSemantics` | `HKMetadata`, `HKParams`, `HeavyKeeper`, `CuckooCounter`, `TopKStore`, `ExecuteTopK`, `RunStream`, `RunPr3242Calibration` |
| `tests/stage4_heap_fixed_test.cc` | `TestWriteUpdateSwapReplaceClear`, `TestReadAllSlotItems`, `TestHeapMetaCorruption`, `TestOneMiBLimit`, `TestCuckooCounterHeapFixedEquivalence`, `TestHeavyKeeperHeapFixedEquivalence` | `HeapFixedLayout`, `HeapItemFingerprint`, `EncodeHeapMeta`/`DecodeHeapMeta`, `TopKStore`, `CuckooCounter`, `HeavyKeeper`, `RunStream` |

---

## 10. Automation, Plotting, and Log-Parsing Scripts (`scripts/`)

See [scripts/README.md](../scripts/README.md) for the complete script-to-SCOR-phase mapping, CLI options, and usage examples.
