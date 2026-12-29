# SG-TopK Baseline Changes, Bug Fixes, and Test Plan

This document summarizes the changes in the current SG-TopK baseline relative to the initial SG-TopK prototype: the two P0 defects discovered during code review, how each was fixed, the build adjustments, and the unit test plan added to verify fixes and boundary behaviors.

---

## 1. Summary of Changes vs. Initial Prototype

- **`sg/sg_topk.h`** (`+94 / -19` lines vs. the initial prototype):
  - Fixed duplicate `fp16` insertion and missing cross-region migration in `PlaceInColdBucket` (`P0-1`).
  - Replaced the unit-by-unit decay loop on cold-bucket `TOPK.INCRBY` with geometric jump sampling via `SampleDecayTrials` (`P0-2`).
- **`sg/sg_metadata.h`**: Unchanged (`44 B` big-endian metadata, `SGParams`, `SipHash24`).
- **`common/kv_adapter.h` & `common/trace_runner.h`**:
  - Guarded embedded-Kvrocks code paths with `defined(TOPK_SIM_USE_ROCKSDB) && !defined(TOPK_SIM_STANDALONE_ROCKSDB)` so standalone builds compile cleanly without full Kvrocks headers.
- **`CMakeLists.txt` & `tests/`**:
  - Added `stage5_sg_test`, shared test fixture `tests/sg_test_common.h` (`UT-0`), and 4 targeted unit test batches (`sg_batch1_cold_bucket_test.cc` through `sg_batch4_protocol_repl_test.cc`, covering `UT-1.1` ~ `UT-4.4`).
  - Registered all targets with CTest (`stage1_test` ~ `stage5_sg_test`, `sg_ut1_1` ~ `sg_ut4_4`) and linked `Threads::Threads` for `sg_batch4_protocol_repl_test`.

---

## 2. Baseline Bugs Discovered and Fixes

### 2.1 `P0-1`: Duplicate `fp16` Slots and Missing Cross-Region Migration in `PlaceInColdBucket`

- **Problem**:
  - A `ColdBucket32B` has 7 slots split across two value regions: 5 low-value 16-bit slots (`slots 0..4`, range `0..65,535`) and 2 high-value 32-bit slots (`slots 5..6`).
  - In the initial prototype, the low-value branch (`val <= 65,535`) mixed `b->fp[i] == fp16 || b->fp[i] == 0` in a single loop. If an empty slot appeared before an existing matching slot, a second record with the same `fp16` was written into the bucket.
  - The high-value branch (`val > 65,535`) only scanned `slots 5..6`. If the same `fp16` already resided in `slots 0..4`, a second copy was inserted into the high region instead of migrating the existing record.
  - Duplicate entries in the same bucket could cause `TOPK.COUNT` to return a stale value and distort promotion/eviction decisions.
- **Fix (`sg/sg_topk.h`)**:
  - Added an early guard `if (fp16 == 0) return;`.
  - Performed a full-bucket deduplication scan (`i = 0..6`) before inserting:
    - If `fp16` already exists and `val <= 65,535` or it is already in the high region (`i >= 5`), update `b->cnt[i] = val` in place and return.
    - If `fp16` already exists in a low slot (`i < 5`) and `val > 65,535`, migrate it into an empty high slot (`5..6`) and clear the original low slot (`fp[i] = 0`, `cnt[i] = 0`).
    - If both high slots are occupied, compare against the smaller high slot `hm`: if `val > b->cnt[hm]`, place the updated record in `hm` (demoting `hm` into slot `i` if `b->cnt[hm] <= 65,535`, otherwise clearing slot `i`); else saturate `b->cnt[i] = 65535U`.
  - Changed the fallback insertion loops to match empty slots only (`b->fp[i] == 0`).

### 2.2 `P0-2`: Linear Decay Loop DoS Risk on Large Cold-Bucket `TOPK.INCRBY`

- **Problem**:
  - On a cold-bucket miss with a full bucket, the initial prototype decayed the minimum slot with:
    ```cpp
    for (uint32_t rem = inc; rem > 0; --rem) { ... }
    ```
  - When the minimum slot counter is large enough that `DecayProb(cnt)` underflows to `0.0` in IEEE-754 double precision, the loop still spins `inc` times with zero chance of decrementing. A single large `TOPK.INCRBY` (e.g., `10^7`) can stall a worker thread.
- **Fix (`sg/sg_topk.h`)**:
  - Added `SampleDecayTrials(double prob)` to draw the number of coin flips until the first decay success from a geometric distribution:
    - Returns `UINT64_MAX` immediately when `!(prob > 0.0)`.
    - Returns `1` when `prob >= 1.0`.
    - Otherwise computes `floor(log(u) / log1p(-prob)) + 1.0`, clamped to `UINT64_MAX` on overflow.
  - Rewrote the decay loop using `uint64_t rem = inc` and `while (!emptied && rem > 0)`:
    - Exits immediately when `prob <= 0.0`.
    - Handles `prob >= 1.0` in O(1) via `min(rem, b.cnt[min_i])`.
    - Otherwise jumps forward by `trials = SampleDecayTrials(prob)` and breaks if `trials > rem`.
  - When the slot empties, preserves carry-over semantics (`rem + 1` capped at `UINT32_MAX`, or full `inc` when entering an already-empty slot) and migrates via `PlaceInColdBucket` when `min_i < 5 && rem_cnt > 65535U`.

---

## 3. Test Plan

The baseline adds a core smoke suite (`tests/stage5_sg_test.cc`), a shared test fixture (`tests/sg_test_common.h`, `UT-0`), and 4 targeted unit test batches totaling 17 test cases (`UT-1.1` ~ `UT-4.4`).

### Batch 1 — Cold Bucket 32 B Slots & Fingerprints (`tests/sg_batch1_cold_bucket_test.cc`)

| Test ID | Target | Verification Goal |
| --- | --- | --- |
| `UT-1.1` | `P0-1` regression | Verify low-value `PlaceInColdBucket` updates existing `fp16` in place without creating duplicates. |
| `UT-1.2` | `P0-1` regression | Verify high-value (`> 65,535`) `PlaceInColdBucket` migrates an existing low-slot `fp16` to `slots 5..6` and clears the old slot. |
| `UT-1.3` | Boundary | Verify truncation, relative error, and replacement behavior when 3+ heavy hitters (`> 65,535`) collide in one cold bucket (2 high slots). |
| `UT-1.4` | Fingerprint quality | Verify `DeriveColdFp16` outputs values strictly in `[1, 65535]` and remains independent of bucket index `fp64 % num_buckets`. |

### Batch 2 — Decay DoS, Underflow & Oscillation (`tests/sg_batch2_decay_stress_test.cc`)

| Test ID | Target | Verification Goal |
| --- | --- | --- |
| `UT-2.1` | `P0-2` regression | Verify large `INCRBY` (`10^7`) against an underflowed cold bucket exits immediately (`< 1 ms`) with zero writes. |
| `UT-2.2` | Boundary mapping | Measure IEEE-754 underflow thresholds across `decay` values (`0.9 / 0.925 / 0.95 / 0.99`) and `SGDecayTable` continuity around `8191/8192`. |
| `UT-2.3` | Boundary reproduction | Reproduce the lock-in behavior when all 7 slots of a cold bucket underflow (`DecayProb == 0`) against a delayed heavy hitter. |
| `UT-2.4` | Boundary stress | Measure write amplification and recall under low-skew (`alpha = 0.6`) hot/cold boundary oscillation. |

### Batch 3 — Parameters, Metadata, Scaling & Budget Accounting (`tests/sg_batch3_dir_meta_test.cc`)

| Test ID | Target | Verification Goal |
| --- | --- | --- |
| `UT-3.1` | Validation | Verify `SGParams::IsValid` rejects invalid boundaries (`0` sizes, `decay <= 0` / `> 1` / NaN / Inf, unaligned or oversized `page_size`) and commands return `InvalidArgument`. |
| `UT-3.2` | Compatibility | Verify `FromReserve` `min_buckets = 128` floor behavior and `TOPK.INFO` field fidelity (`k`, `width`, `depth`, `decay`). |
| `UT-3.3` | Codec | Verify `SGMetadata` `44 B` big-endian round-trip and `Corruption` rejection for truncated, oversized, or invalid payloads. |
| `UT-3.4` | Scaling | Profile `'D'` directory size and `RecomputeMin()` behavior at `k = 1,000 / 5,000 / 10,000`. |
| `UT-3.5` | Accounting | Verify total storage budget accounting (`Meta + D + H + B`) and exact I/O counts for read-heavy `Query`/`Count`/`List` traces. |

### Batch 4 — Protocol Semantics, Replication & Collision Boundary (`tests/sg_batch4_protocol_repl_test.cc`)

| Test ID | Target | Verification Goal |
| --- | --- | --- |
| `UT-4.1` | Batch semantics | Verify `expelled` array length, positions, and items for variadic commands containing duplicate items and mixed `INCRBY`. |
| `UT-4.2` | `TOPK.COUNT` semantics | Verify `TOPK.COUNT` return values for hot items, demoted cold items, and rejected/overwritten cold items. |
| `UT-4.3` | Replication determinism | Verify `hash_seed` persistence in `44 B` metadata across instances, mismatch behavior with wrong seed, and deterministic multi-threaded `Rng`. |
| `UT-4.4` | Verification boundary | Explicitly confirm that `Query`/`Count` compare only the 64-bit `fp64` and do not read `'V'` to verify the raw item string. |

---

## 4. Build & Run

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure -R "^(stage5_sg_test|sg_ut)"
```
