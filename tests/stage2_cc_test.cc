/**
 * @file stage2_cc_test.cc
 * @brief 阶段 2 Cuckoo Counter 算法层验收测试：
 *        1. CCMetadata 编解码往返与非法参数校验；
 *        2. 8 B Bucket 编解码、桶内升档交换、65535 饱和封顶与溢出踢出；
 *        3. TOPK.INCRBY n 跨档升级与 ADD 挤出/DeleteIndex；
 *        4. 算法 4 假 top-k 过滤（QUERY vs LIST 与 floor(epsilon * k) 上限）；
 *        5. M1–M9 10 万条 Zipf 流零副作用验收与 KVStats 对比表。
 */
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "cc/cc_metadata.h"
#include "cc/cf_calibration.h"
#include "cc/cuckoo_counter.h"
#include "common/kv_adapter.h"
#include "common/layouts.h"
#include "common/topk_store.h"
#include "common/trace_runner.h"

namespace {

using namespace topk_sim;

#define CHECK(cond, msg)                                                                  \
  do {                                                                                    \
    if (!(cond)) {                                                                        \
      std::cerr << "[FAIL] " << __func__ << ":" << __LINE__ << " -> " << (msg) << "\n";  \
      std::exit(1);                                                                       \
    }                                                                                     \
  } while (0)

/**
 * @brief 用例 1：CCMetadata 往返一致与非法输入校验。
 */
void TestMetadataRoundTripAndValidation() {
  CCMetadata orig;
  orig.version = 0x0102030405060708ULL;
  orig.params.k = 1000;
  orig.params.w = 16384;
  orig.params.epsilon = 0.01;
  orig.params.delta = 10;
  orig.params.maxloop = 0;
  orig.params.bucket_encoding = CCBucketEncoding::k8B_4Entries; // 8Byte
  orig.params.page_size = 2048;

  std::string encoded;
  orig.Encode(&encoded);
  CHECK(encoded.size() == CCMetadata::kEncodedSize, "encoded metadata size must be 37 B");

  // 验证Meta的Encode和Decode API工作正常
  CCMetadata decoded;
  auto s = decoded.Decode(encoded);
  CHECK(s.ok(), "valid CCMetadata Decode must succeed");
  CHECK(decoded.version == orig.version, "version mismatch");
  CHECK(decoded.params.k == orig.params.k, "k mismatch");
  CHECK(decoded.params.w == orig.params.w, "w mismatch");
  CHECK(decoded.params.epsilon == orig.params.epsilon, "epsilon mismatch");
  CHECK(decoded.params.delta == orig.params.delta, "delta mismatch");
  CHECK(decoded.params.maxloop == orig.params.maxloop, "maxloop mismatch");
  CHECK(decoded.params.bucket_encoding == orig.params.bucket_encoding, "encoding mismatch");
  CHECK(decoded.params.page_size == orig.params.page_size, "page_size mismatch");

  // 非 2 的幂 w 必须返回 Status::Corruption
  CCMetadata bad_w = orig;
  bad_w.params.w = 3000;
  std::string bad_w_bytes;
  bad_w.Encode(&bad_w_bytes);
  CCMetadata out;
  CHECK(out.Decode(bad_w_bytes).IsCorruption(), "non-power-of-two w must return Corruption");

  // page_size 小于 cell_bytes（8 B）必须返回 Status::Corruption
  CCMetadata small_page = orig;
  small_page.params.page_size = 4;
  std::string small_page_bytes;
  small_page.Encode(&small_page_bytes);
  CHECK(out.Decode(small_page_bytes).IsCorruption(), "undersized page_size must return Corruption");

  // page_size 超过 16384 必须返回 Status::Corruption
  CCMetadata bad_page = orig;
  bad_page.params.page_size = kRocksDBDefaultBlockSize + 1;
  std::string bad_page_bytes;
  bad_page.Encode(&bad_page_bytes);
  CHECK(out.Decode(bad_page_bytes).IsCorruption(), "oversized page_size must return Corruption");

  // 极大 epsilon 导致 (1 + epsilon) * k 溢出 uint32_t 必须返回 Status::Corruption
  CCMetadata bad_eps = orig;
  bad_eps.params.epsilon = 1e20;
  std::string bad_eps_bytes;
  bad_eps.Encode(&bad_eps_bytes);
  CHECK(out.Decode(bad_eps_bytes).IsCorruption(), "overflowing epsilon must return Corruption");

  // 截断字节必须返回 Status::Corruption
  CHECK(out.Decode(rocksdb::Slice(encoded.data(), encoded.size() - 1)).IsCorruption(),
        "truncated metadata must return Corruption");

  // 增补编码枚举值 4 (16b4) 与 5 (16b4-24) 编解码往返一致
  for (CCBucketEncoding enc : {CCBucketEncoding::k16B_4Entries_16b, CCBucketEncoding::k16B_4Entries_16b24}) {
    CCMetadata m = orig;
    m.params.bucket_encoding = enc;
    std::string raw_m;
    m.Encode(&raw_m);
    CHECK(raw_m.size() == CCMetadata::kEncodedSize, "encoded metadata size for 16b4/16b4-24 must be 37 B");
    CCMetadata dec_m;
    CHECK(dec_m.Decode(raw_m).ok(), "16b4/16b4-24 CCMetadata Decode must succeed");
    CHECK(dec_m.params.bucket_encoding == enc, "16b4/16b4-24 encoding mismatch after Decode");
    CHECK(dec_m.params.ToGeometry().cell_bytes == 16U, "16b4/16b4-24 cell_bytes must be 16 B");
  }

  // 非法枚举值（如 6）必须返回 Status::Corruption
  {
    std::string bad_enc_bytes = encoded;
    bad_enc_bytes[32] = static_cast<char>(6U);  // offset 32 = version(8)+k(4)+w(4)+eps(8)+delta(4)+maxloop(4)
    CCMetadata dec_bad;
    CHECK(dec_bad.Decode(bad_enc_bytes).IsCorruption(), "invalid CCBucketEncoding=6 must return Corruption");
  }
}

/**
 * @brief 用例 2：8 B Bucket 编码往返、桶内升档交换、65535 饱和封顶与溢出踢出。
 */
void TestBucketEncodingUpgradeAndOverflow() {
  // 2.1 纯函数编码往返：空桶全 0 与 4 档位上限边界（15 / 15 / 255 / 65535）
  {
    CCBucket empty_b;
    uint8_t raw[8];
    EncodeBucket(empty_b, raw);
    for (uint8_t byte : raw) {
      CHECK(byte == 0, "empty CCBucket must encode to all-zero bytes");
    }
    CHECK(DecodeBucket(raw) == empty_b, "empty CCBucket round-trip mismatch");

    CCBucket max_b;
    max_b.entries[0] = CCEntry{1, 15};
    max_b.entries[1] = CCEntry{2, 15};
    max_b.entries[2] = CCEntry{127, 255};
    max_b.entries[3] = CCEntry{255, 65535};
    EncodeBucket(max_b, raw);
    CHECK(DecodeBucket(raw) == max_b, "max-boundary CCBucket round-trip mismatch");
  }

  // 2.2 桶内升档交换（entry 0 满 15 递增至 16，与 entry 2 较小的 10 交换）
  {
    KvrocksKV kv("test_cc_stay_swap", /*version=*/1);
    CCParams params;
    params.k = 10;
    params.w = 64;
    params.epsilon = 0.0;
    params.delta = 0;
    params.maxloop = 0;
    params.page_size = 512;
    const Geometry geo = params.ToGeometry();
    Rng rng(42);

    const std::string item = "swap_target";
    const uint64_t h1 = CCHashItem(item);
    const uint8_t fp = CCFingerprint(h1);
    const uint32_t b1 = static_cast<uint32_t>(h1 % params.w);
    const uint8_t other_fp = static_cast<uint8_t>((fp % 255U) + 1U);
    const uint8_t high_fp = static_cast<uint8_t>((other_fp % 255U) + 1U);

    // 预置 bucket A1[b1]：entry0={fp,15}, entry1={other_fp,12}, entry2={other_fp,10}, entry3={high_fp,500}
    {
      TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false> store(
          &kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
      CCBucket init;
      init.entries[0] = CCEntry{fp, 15};
      init.entries[1] = CCEntry{other_fp, 12};
      init.entries[2] = CCEntry{other_fp, 10};
      init.entries[3] = CCEntry{high_fp, 500};
      uint8_t raw[8];
      EncodeBucket(init, raw);
      CHECK(store.WriteCell(b1, raw).ok(), "seed bucket for stay-swap");
      auto batch = kv.NewBatch();
      CHECK(store.FlushTo(batch).ok() && kv.Write(batch).ok(), "commit seeded bucket");
    }

    // 执行 1 次 Add：fp 从 15 升至 16，与 entry2 (10) 桶内交换
    {
      using Store = TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false>;
      Store store(&kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
      CuckooCounter<Store> cc(&store, params, &rng);
      std::optional<std::string> expelled;
      CHECK(cc.Add(item, &expelled).ok(), "Add triggering stay-swap");
      auto batch = kv.NewBatch();
      CHECK(store.FlushTo(batch).ok() && kv.Write(batch).ok(), "commit stay-swap");
    }

    // 校验交换结果：entry0={other_fp,10}, entry2={fp,16}
    {
      TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false> store(
          &kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
      uint8_t raw[8];
      CHECK(store.ReadCell(b1, raw).ok(), "read bucket after stay-swap");
      CCBucket after = DecodeBucket(raw);
      CHECK(after.entries[0] == (CCEntry{other_fp, 10}), "entry0 should receive swapped-down entry");
      CHECK(after.entries[2] == (CCEntry{fp, 16}), "entry2 should hold upgraded fp with count 16");
    }
  }

  // 2.3 Entry 3 达到 65535 饱和封顶，不再溢出
  {
    KvrocksKV kv("test_cc_saturate", /*version=*/1);
    CCParams params;
    params.k = 10;
    params.w = 64;
    params.epsilon = 0.0;
    params.page_size = 512;
    const Geometry geo = params.ToGeometry();
    Rng rng(42);

    const std::string item = "sat_item";
    const uint64_t h1 = CCHashItem(item);
    const uint8_t fp = CCFingerprint(h1);
    const uint32_t b1 = static_cast<uint32_t>(h1 % params.w);

    {
      TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false> store(
          &kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
      CCBucket init;
      init.entries[3] = CCEntry{fp, 65534};
      uint8_t raw[8];
      EncodeBucket(init, raw);
      CHECK(store.WriteCell(b1, raw).ok(), "seed saturation bucket");
      auto batch = kv.NewBatch();
      CHECK(store.FlushTo(batch).ok() && kv.Write(batch).ok(), "commit saturation seed");
    }

    {
      using Store = TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false>;
      Store store(&kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
      CuckooCounter<Store> cc(&store, params, &rng);
      std::optional<std::string> expelled;
      CHECK(cc.IncrBy(item, 100, &expelled).ok(), "IncrBy past 65535");
      auto batch = kv.NewBatch();
      CHECK(store.FlushTo(batch).ok() && kv.Write(batch).ok(), "commit saturation");
    }

    {
      using Store = TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false>;
      Store store(&kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
      CuckooCounter<Store> cc(&store, params, &rng);
      uint32_t cnt = 0;
      CHECK(cc.Count(item, &cnt).ok(), "Count saturated item");
      CHECK(cnt == 65535, "entry3 must saturate at 65535");
    }
  }

  // 2.4 溢出踢出（Kick_overflow）：高档位计数均大于新值，迁移到 A2 且清空原 entry
  {
    KvrocksKV kv("test_cc_kick_overflow", /*version=*/1);
    CCParams params;
    params.k = 10;
    params.w = 64;
    params.epsilon = 0.0;
    params.maxloop = 0;
    params.page_size = 512;
    const Geometry geo = params.ToGeometry();
    Rng rng(42);

    const std::string item = "overflow_kick_item";
    const uint64_t h1 = CCHashItem(item);
    const uint8_t fp = CCFingerprint(h1);
    const uint64_t h2 = CCAltHash(fp, h1);
    const uint32_t b1 = static_cast<uint32_t>(h1 % params.w);
    const uint32_t b2 = static_cast<uint32_t>(h2 % params.w);
    const uint8_t other_fp = static_cast<uint8_t>((fp % 255U) + 1U);

    {
      TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false> store(
          &kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
      CCBucket init;
      init.entries[0] = CCEntry{fp, 15};
      init.entries[1] = CCEntry{other_fp, 15};
      init.entries[2] = CCEntry{other_fp, 100};
      init.entries[3] = CCEntry{other_fp, 500};
      uint8_t raw[8];
      EncodeBucket(init, raw);
      CHECK(store.WriteCell(b1, raw).ok(), "seed bucket for kick_overflow");
      auto batch = kv.NewBatch();
      CHECK(store.FlushTo(batch).ok() && kv.Write(batch).ok(), "commit kick_overflow seed");
    }

    {
      using Store = TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false>;
      Store store(&kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
      CuckooCounter<Store> cc(&store, params, &rng);
      std::optional<std::string> expelled;
      CHECK(cc.Add(item, &expelled).ok(), "Add triggering kick_overflow");
      auto batch = kv.NewBatch();
      CHECK(store.FlushTo(batch).ok() && kv.Write(batch).ok(), "commit kick_overflow");
    }

    {
      TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false> store(
          &kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
      uint8_t raw1[8], raw2[8];
      CHECK(store.ReadCell(b1, raw1).ok(), "read A1 bucket");
      CHECK(store.ReadCell(params.w + b2, raw2).ok(), "read A2 bucket"); // 这里相当于展平二维数组定位
      CCBucket a1 = DecodeBucket(raw1);
      CCBucket a2 = DecodeBucket(raw2);
      CHECK(a1.entries[0].Empty(), "original entry in A1 must be cleared after Kick_overflow");
      CHECK(a2.entries[2] == (CCEntry{fp, 16}), "overflowed entry must land in A2 tier 2");
    }
  }

  // 2.5 两桶全满 + 新指纹（4-bit 档位选较小计数 entry 1 踢出；备用桶满且 maxloop=0 时按论文算法 1 取 min）
  {
    KvrocksKV kv("test_cc_full_kick_maxloop0", /*version=*/1);
    CCParams params;
    params.k = 10;
    params.w = 64;
    params.epsilon = 0.0;
    params.maxloop = 0;
    params.page_size = 512;
    const Geometry geo = params.ToGeometry();

    // 预知 rng(42).NextU64() & 1 选择的数组
    Rng peek_rng(42);
    const uint32_t pick_arr = static_cast<uint32_t>(peek_rng.NextU64() & 1ULL);
    Rng rng(42);

    const std::string item = "full_bucket_new_item";
    const uint64_t h1 = CCHashItem(item);
    const uint8_t fp = CCFingerprint(h1);
    const uint64_t h2 = CCAltHash(fp, h1);
    const uint32_t b[2] = {
        static_cast<uint32_t>(h1 % params.w),
        static_cast<uint32_t>(h2 % params.w),
    };
    const uint8_t fp_a = static_cast<uint8_t>((fp % 255U) + 1U);
    const uint8_t fp_b = static_cast<uint8_t>((fp_a % 255U) + 1U);
    const uint8_t fp_c = static_cast<uint8_t>((fp_b % 255U) + 1U);

    // 预置两个候选桶均满，且 pick_arr 桶内 entry1.count(5) < entry0.count(12)，
    // 并将被踢 entry1(fp_b, 5) 在另一数组的备用桶也填满（最小计数为 3），验证 maxloop=0 论文 min(5, 3)=3 替换。
    const uint32_t alt_arr = 1U - pick_arr;
    const uint32_t alt_b = CCAltBucketIndex(b[pick_arr], fp_b, params.w);
    {
      TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false> store(
          &kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
      CCBucket full_pick;
      full_pick.entries[0] = CCEntry{fp_a, 12};
      full_pick.entries[1] = CCEntry{fp_b, 5};
      full_pick.entries[2] = CCEntry{fp_c, 100};
      full_pick.entries[3] = CCEntry{fp_c, 500};

      CCBucket full_other;
      full_other.entries[0] = CCEntry{fp_a, 14};
      full_other.entries[1] = CCEntry{fp_a, 13};
      full_other.entries[2] = CCEntry{fp_c, 120};
      full_other.entries[3] = CCEntry{fp_c, 600};

      CCBucket full_alt;
      full_alt.entries[0] = CCEntry{fp_c, 3};
      full_alt.entries[1] = CCEntry{fp_a, 9};
      full_alt.entries[2] = CCEntry{fp_c, 80};
      full_alt.entries[3] = CCEntry{fp_c, 400};

      uint8_t raw[8];
      EncodeBucket(full_pick, raw);
      CHECK(store.WriteCell(static_cast<uint64_t>(pick_arr) * params.w + b[pick_arr], raw).ok(),
            "seed pick bucket");
      EncodeBucket(full_other, raw);
      CHECK(store.WriteCell(static_cast<uint64_t>(alt_arr) * params.w + b[alt_arr], raw).ok(),
            "seed other bucket");
      EncodeBucket(full_alt, raw);
      CHECK(store.WriteCell(static_cast<uint64_t>(alt_arr) * params.w + alt_b, raw).ok(),
            "seed alt bucket");
      auto batch = kv.NewBatch();
      CHECK(store.FlushTo(batch).ok() && kv.Write(batch).ok(), "commit full buckets");
    }

    {
      using Store = TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false>;
      Store store(&kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
      CuckooCounter<Store> cc(&store, params, &rng);
      std::optional<std::string> expelled;
      CHECK(cc.Add(item, &expelled).ok(), "Add into full buckets with maxloop=0");
      auto batch = kv.NewBatch();
      CHECK(store.FlushTo(batch).ok() && kv.Write(batch).ok(), "commit full kick");
    }

    {
      TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false> store(
          &kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
      uint8_t raw_pick[8], raw_alt[8];
      CHECK(store.ReadCell(static_cast<uint64_t>(pick_arr) * params.w + b[pick_arr], raw_pick).ok(),
            "read pick bucket");
      CHECK(store.ReadCell(static_cast<uint64_t>(alt_arr) * params.w + alt_b, raw_alt).ok(),
            "read alt bucket");
      CCBucket after_pick = DecodeBucket(raw_pick);
      CCBucket after_alt = DecodeBucket(raw_alt);
      CHECK(after_pick.entries[0] == (CCEntry{fp_a, 12}), "larger 4-bit entry0 should remain");
      CHECK(after_pick.entries[1] == (CCEntry{fp, 1}), "smaller 4-bit entry1 should be replaced");
      CHECK(after_alt.entries[0] == (CCEntry{fp_b, 3}),
            "maxloop=0 alt bucket must apply paper min(victim, alt_min) replacement");
    }
  }

  // 2.6 maxloop > 0 多跳踢出链验证（2 跳找到空位，不丢弃受害者）
  {
    KvrocksKV kv("test_cc_kick_chain_maxloop2", /*version=*/1);
    CCParams params;
    params.k = 10;
    params.w = 64;
    params.epsilon = 0.0;
    params.maxloop = 2;
    params.page_size = 512;
    const Geometry geo = params.ToGeometry();

    Rng peek_rng(42);
    const uint32_t pick_arr = static_cast<uint32_t>(peek_rng.NextU64() & 1ULL);
    Rng rng(42);

    const std::string item = "chain_new_item";
    const uint64_t h1 = CCHashItem(item);
    const uint8_t fp = CCFingerprint(h1);
    const uint64_t h2 = CCAltHash(fp, h1);
    const uint32_t b[2] = {
        static_cast<uint32_t>(h1 % params.w),
        static_cast<uint32_t>(h2 % params.w),
    };
    const uint8_t fp1 = static_cast<uint8_t>((fp % 255U) + 1U);
    const uint8_t fp2 = static_cast<uint8_t>((fp1 % 255U) + 1U);
    const uint8_t fp3 = static_cast<uint8_t>((fp2 % 255U) + 1U);

    const uint32_t alt_arr = 1U - pick_arr;
    const uint32_t hop1_b = CCAltBucketIndex(b[pick_arr], fp1, params.w);
    const uint32_t hop2_b = CCAltBucketIndex(hop1_b, fp2, params.w);

    {
      TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false> store(
          &kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
      CCBucket full_pick;
      full_pick.entries[0] = CCEntry{fp1, 4};
      full_pick.entries[1] = CCEntry{fp3, 10};
      full_pick.entries[2] = CCEntry{fp3, 100};
      full_pick.entries[3] = CCEntry{fp3, 500};

      CCBucket full_other;
      full_other.entries[0] = CCEntry{fp3, 14};
      full_other.entries[1] = CCEntry{fp3, 15};
      full_other.entries[2] = CCEntry{fp3, 120};
      full_other.entries[3] = CCEntry{fp3, 600};

      CCBucket full_hop1;
      full_hop1.entries[0] = CCEntry{fp2, 6};
      full_hop1.entries[1] = CCEntry{fp3, 11};
      full_hop1.entries[2] = CCEntry{fp3, 90};
      full_hop1.entries[3] = CCEntry{fp3, 450};

      uint8_t raw[8];
      EncodeBucket(full_pick, raw);
      CHECK(store.WriteCell(static_cast<uint64_t>(pick_arr) * params.w + b[pick_arr], raw).ok(),
            "seed pick bucket");
      EncodeBucket(full_other, raw);
      CHECK(store.WriteCell(static_cast<uint64_t>(alt_arr) * params.w + b[alt_arr], raw).ok(),
            "seed other bucket");
      EncodeBucket(full_hop1, raw);
      CHECK(store.WriteCell(static_cast<uint64_t>(alt_arr) * params.w + hop1_b, raw).ok(),
            "seed hop1 bucket");
      auto batch = kv.NewBatch();
      CHECK(store.FlushTo(batch).ok() && kv.Write(batch).ok(), "commit hop buckets");
    }

    {
      using Store = TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false>;
      Store store(&kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
      CuckooCounter<Store> cc(&store, params, &rng);
      std::optional<std::string> expelled;
      CHECK(cc.Add(item, &expelled).ok(), "Add triggering 2-hop kick chain");
      auto batch = kv.NewBatch();
      CHECK(store.FlushTo(batch).ok() && kv.Write(batch).ok(), "commit 2-hop kick chain");
    }

    {
      TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false> store(
          &kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
      uint8_t raw_hop1[8], raw_hop2[8];
      CHECK(store.ReadCell(static_cast<uint64_t>(alt_arr) * params.w + hop1_b, raw_hop1).ok(),
            "read hop1 bucket");
      CHECK(store.ReadCell(static_cast<uint64_t>(pick_arr) * params.w + hop2_b, raw_hop2).ok(),
            "read hop2 bucket");
      CCBucket after_hop1 = DecodeBucket(raw_hop1);
      CCBucket after_hop2 = DecodeBucket(raw_hop2);
      CHECK(after_hop1.entries[0] == (CCEntry{fp1, 4}), "hop1 must hold kicked fp1");
      if (hop2_b != b[pick_arr]) {
        CHECK(after_hop2.entries[0] == (CCEntry{fp2, 6}), "hop2 must hold kicked fp2");
      }
    }
  }
}

/**
 * @brief 用例 3：TOPK.INCRBY n 一次跨档升级与 ADD 挤出 + DeleteIndex 验证。
 */
void TestIncrByAndEvictionWithIndex() {
  KvrocksKV kv("test_cc_incrby_index", /*version=*/1);
  CCParams params;
  params.k = 2;
  params.w = 64;
  params.epsilon = 0.0;  // total_slots = 2
  params.delta = 0;
  params.maxloop = 0;
  params.page_size = 512;
  const Geometry geo = params.ToGeometry();
  Rng rng(42);

  using Store = TopKStore<KvrocksKV, BucketPageLayout, HeapSlotLayout, true>;

  auto run_cmd = [&](const TopKCommand &cmd, CommandReply *reply) {
    Store store(&kv, geo, BucketPageLayout{512}, HeapSlotLayout{});
    CuckooCounter<Store> cc(&store, params, &rng);
    CHECK(ExecuteTopK(cmd, kv, store, cc, reply).ok(), "ExecuteTopK failed");
  };

  // 1. item_a 一次加 300（直接跨越 4b/8b 档位进入 16b 档位）
  CommandReply r1;
  run_cmd(TopKCommand{CommandType::kIncrBy, {"item_a"}, {300}}, &r1);
  CHECK(r1.expelled.size() == 1 && !r1.expelled[0].has_value(), "no eviction on first insert");

  // 2. item_b 加 50
  CommandReply r2;
  run_cmd(TopKCommand{CommandType::kIncrBy, {"item_b"}, {50}}, &r2);
  CHECK(r2.expelled.size() == 1 && !r2.expelled[0].has_value(), "no eviction on second insert");

  // 3. 验证 Count
  CommandReply rc;
  run_cmd(TopKCommand{CommandType::kCount, {"item_a", "item_b"}, {}}, &rc);
  CHECK(rc.count_results.size() == 2 && rc.count_results[0] == 300 && rc.count_results[1] == 50,
        "Count mismatch after IncrBy");

  // 4. item_c 加 120，应挤出 item_b 并触发 DeleteIndex("item_b")
  const uint64_t deletes_before = kv.stats().delete_count;
  CommandReply r3;
  run_cmd(TopKCommand{CommandType::kIncrBy, {"item_c"}, {120}}, &r3);
  CHECK(r3.expelled.size() == 1 && r3.expelled[0].has_value() && *r3.expelled[0] == "item_b",
        "item_b must be expelled by item_c");
  CHECK(kv.stats().delete_count == deletes_before + 1,
        "eviction under UseIndex=true must trigger 1 DeleteIndex");

  // 5. Query 验证二级索引一致性
  CommandReply rq;
  run_cmd(TopKCommand{CommandType::kQuery, {"item_a", "item_b", "item_c"}, {}}, &rq);
  CHECK(rq.query_results == (std::vector<bool>{true, false, true}),
        "Query results mismatch after eviction");
}

/**
 * @brief 用例 4：算法 4 假 top-k 过滤（QUERY 返回 true，LIST 过滤且受 floor(epsilon * k) 约束）。
 */
void TestAlgorithm4FalseTopKFilter() {
  // 构造 3 个具有相同 8 位指纹的 item：1 个真实高频流 + 2 个假 top-k 碰撞流
  const std::string real_heavy = "heavy_stream_0";
  const uint8_t target_fp = CCFingerprint(CCHashItem(real_heavy));
  std::vector<std::string> colliding_items;
  for (int i = 1; i < 100000 && colliding_items.size() < 2; ++i) {
    std::string cand = "collide_stream_" + std::to_string(i);
    if (CCFingerprint(CCHashItem(cand)) == target_fp) {
      colliding_items.push_back(std::move(cand));
    }
  }
  CHECK(colliding_items.size() == 2, "failed to find 2 items colliding on 8-bit fingerprint");

  KvrocksKV kv("test_cc_algo4", /*version=*/1);
  CCParams params;
  params.k = 2;
  params.w = 64;
  params.epsilon = 0.5;  // total_slots = 3, max_filter = floor(0.5 * 2) = 1
  params.delta = 10;
  params.maxloop = 0;
  params.page_size = 512;
  const Geometry geo = params.ToGeometry();
  Rng rng(42);

  using Store = TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false>;

  // 直接写入 3 个槽，精确构造算法 4 场景：
  // - real_heavy:  f_now=500, f_start=1   (growth=499 >= delta=10, 保留)
  // - collide_0:   f_now=400, f_start=398 (fp 冲突且 growth=2 < 10, 被过滤 #1)
  // - collide_1:   f_now=350, f_start=350 (fp 冲突且 growth=0 < 10, 但已达 max_filter=1 上限，保留！)
  {
    Store store(&kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
    CHECK(store.WriteSlot(0, EncodeSlot(CCSlot{real_heavy, 500, 1})).ok(), "write slot 0");
    CHECK(store.WriteSlot(1, EncodeSlot(CCSlot{colliding_items[0], 400, 398})).ok(), "write slot 1");
    CHECK(store.WriteSlot(2, EncodeSlot(CCSlot{colliding_items[1], 350, 350})).ok(), "write slot 2");
    auto batch = kv.NewBatch();
    CHECK(store.FlushTo(batch).ok() && kv.Write(batch).ok(), "commit algo4 slots");
  }

  // QUERY 只看 Heap，对 collide_0 必须返回 true（P6）
  {
    Store store(&kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
    CuckooCounter<Store> cc(&store, params, &rng);
    bool in_topk = false;
    CHECK(cc.Query(colliding_items[0], &in_topk).ok() && in_topk,
          "Query must return true for item present in heap (no Algo 4 filter)");

    std::vector<std::pair<std::string, uint32_t>> list_out;
    CHECK(cc.List(&list_out).ok(), "List must succeed");
    CHECK(list_out.size() == 2, "List must output top-k=2 items");
    CHECK(list_out[0].first == real_heavy && list_out[0].second == 500,
          "rank 1 must be real_heavy");
    CHECK(list_out[1].first == colliding_items[1] && list_out[1].second == 350,
          "collide_0 must be filtered and collide_1 retained due to max_filter=floor(epsilon*k)=1");
  }
}

/**
 * @brief 用例 5：M1–M9 在 10 万条 Zipf 流下的零副作用验收与 KVStats 对比表输出。
 */
void TestM1ToM9ZeroSideEffectAndStats() {
  WorkloadConfig wcfg;
  wcfg.total_commands = 100000;
  wcfg.universe_size = 100000;
  wcfg.zipf_alpha = 1.0;
  wcfg.item_len = 13;
  wcfg.workload_seed = 42;

  CCParams params;
  params.k = 100;
  params.w = 4096;  // 小预算对照档：64 KiB
  params.epsilon = 0.01;
  params.delta = 10;
  params.maxloop = 0;
  params.bucket_encoding = CCBucketEncoding::k8B_4Entries;
  params.page_size = 2048;

  const Geometry geo = params.ToGeometry();
  constexpr uint64_t kAlgoSeed = 42;

  ZipfCommandStream stream(wcfg);
  std::vector<ExperimentResult> results;
  results.reserve(9);

  auto run_case = [&](auto tag_bl, auto tag_hl, auto use_index_tag, const char *id) {
    stream.Reset();
    using BL = decltype(tag_bl);
    using HL = decltype(tag_hl);
    constexpr bool kIdx = decltype(use_index_tag)::value;
    results.push_back(RunStream<CuckooCounter, BL, HL, kIdx>(
        id, stream, geo, params, tag_bl, tag_hl, kAlgoSeed));
  };

  run_case(BucketPageLayout{512}, HeapBlobLayout{}, std::false_type{}, "M1");
  run_case(BucketPageLayout{512}, HeapSlotLayout{}, std::false_type{}, "M2");
  run_case(BucketPageLayout{512}, HeapSlotLayout{}, std::true_type{}, "M3");
  run_case(BucketPageLayout{2048}, HeapBlobLayout{}, std::false_type{}, "M4");
  run_case(BucketPageLayout{2048}, HeapSlotLayout{}, std::false_type{}, "M5");
  run_case(BucketPageLayout{2048}, HeapSlotLayout{}, std::true_type{}, "M6");
  run_case(BucketBlobLayout{}, HeapBlobLayout{}, std::false_type{}, "M7");
  run_case(BucketBlobLayout{}, HeapSlotLayout{}, std::false_type{}, "M8");
  run_case(BucketBlobLayout{}, HeapSlotLayout{}, std::true_type{}, "M9");

  const AccuracyMetrics &base = results[0].accuracy;
  for (size_t i = 1; i < results.size(); ++i) {
    CHECK(results[i].accuracy.recall == base.recall, "M1-M9 Recall must match exactly");
    CHECK(results[i].accuracy.precision == base.precision, "M1-M9 Precision must match exactly");
    CHECK(results[i].accuracy.are == base.are, "M1-M9 ARE must match exactly");
  }

  std::cout << "\n=== Stage 2 CC M1-M9 Summary (100k Zipf, w=4096, k=100, eps=0.01, delta=10) ===\n";
  std::cout << "Accuracy (identical across M1-M9): Recall=" << std::fixed << std::setprecision(4)
            << base.recall << " Precision=" << base.precision << " ARE=" << base.are << "\n";
  std::cout << std::left << std::setw(6) << "Case" << std::right << std::setw(12) << "get_count"
            << std::setw(16) << "multiget_calls" << std::setw(15) << "multiget_keys"
            << std::setw(12) << "put_count" << std::setw(14) << "delete_count" << std::setw(16)
            << "write_bytes" << "\n";
  for (const auto &r : results) {
    std::cout << std::left << std::setw(6) << r.case_id << std::right << std::setw(12)
              << r.kv_stats.get_count << std::setw(16) << r.kv_stats.multiget_calls
              << std::setw(15) << r.kv_stats.multiget_keys << std::setw(12) << r.kv_stats.put_count
              << std::setw(14) << r.kv_stats.delete_count << std::setw(16)
              << r.kv_stats.write_bytes << "\n";
  }
}

void TestM1HandDerivedKVExpectation() {
  CCParams params;
  params.k = 10;
  params.w = 2048;
  params.bucket_encoding = CCBucketEncoding::k16B_4Entries_12b;
  params.maxloop = 0;
  params.page_size = 512;
  const Geometry geo = params.ToGeometry();

  KvrocksKV kv("m1_hand_check", 1);
  Rng rng(42);
  using StoreT = TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false>;
  StoreT store(&kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
  CuckooCounter<StoreT> algo(&store, params, &rng);
  TopKCommand cmd;
  cmd.type = CommandType::kAdd;
  cmd.items = {"alpha"};
  CommandReply reply;
  auto s = ExecuteTopK(cmd, kv, store, algo, &reply);
  CHECK(s.ok(), "M1 single ADD must succeed");
  // 手算期望：预取 2 个数组桶页 (1 次 MultiGet, 2 keys) + 1 次 Get 读 Heap-Blob；
  // 落盘 1 个脏 Bucket 页 + 1 个 Heap-Blob = 2 次 Put, 0 次 Delete。
  CHECK(kv.stats().multiget_calls == 1, "M1 single ADD expected 1 MultiGet");
  CHECK(kv.stats().multiget_keys == 2, "M1 single ADD expected 2 MultiGet keys");
  CHECK(kv.stats().get_count == 1, "M1 single ADD expected 1 Get (Heap-Blob)");
  CHECK(kv.stats().put_count == 2, "M1 single ADD expected 2 Puts (1 bucket page + 1 heap blob)");
  CHECK(kv.stats().delete_count == 0, "M1 single ADD expected 0 Deletes");
}

void TestCFPageCacheCalibration() {
  CFCalibrationReport rep;
  auto s = RunCuckooFilterCalibration(/*seed=*/42, &rep);
  CHECK(s.ok(), "RunCuckooFilterCalibration returned non-OK status");
  CHECK(rep.passed, ("CA-1 CF calibration failed: " + rep.first_mismatch).c_str());
  CHECK(rep.commands_checked == 27, "CA-1 expected 27 calibration ops");
  CHECK(rep.verified_same_value_diff, "CA-1 must verify same-value write dirty-page diff");
}

/**
 * @brief CA-5 用例 1：16b / 16b-narrow / 12b4 / 16b4 / 16b4-24 编码往返测试（全空、各档最大值、饱和裁剪、固定种子随机值）。
 */
void Test16BEncodingsRoundTrip() {
  constexpr uint32_t kU32Max = std::numeric_limits<uint32_t>::max();
  Rng rng(20261125ULL);

  // 1. 16b (k16B_3Entries): 16-bit fp × 3, counts 16/32/32 bit
  {
    CCBucket empty_b;
    uint8_t raw[CCBucket::k16BEncodedBytes];
    EncodeBucket16(empty_b, raw);
    for (uint8_t byte : raw) {
      CHECK(byte == 0, "16b empty bucket must encode to all-zero bytes");
    }
    CHECK(DecodeBucket16(raw) == empty_b, "16b empty round-trip mismatch");

    CCBucket max_b;
    max_b.entries[0] = CCEntry{65535U, 65535U};
    max_b.entries[1] = CCEntry{65534U, kU32Max};
    max_b.entries[2] = CCEntry{1U, kU32Max};
    EncodeBucket16(max_b, raw);
    CHECK(DecodeBucket16(raw) == max_b, "16b max-boundary round-trip mismatch");

    for (int iter = 0; iter < 200; ++iter) {
      CCBucket b;
      for (size_t j = 0; j < CCBucket::k16BNumEntries; ++j) {
        if ((rng.NextU64() & 3ULL) == 0ULL) continue;  // 25% 概率为空槽
        uint16_t fp = static_cast<uint16_t>((rng.NextU64() % 65535ULL) + 1ULL);
        uint32_t cap = CCBucket::k16BMaxCount[j];
        uint32_t cnt = (cap == kU32Max)
                           ? static_cast<uint32_t>(rng.NextU64() & 0xFFFFFFFFULL)
                           : static_cast<uint32_t>(rng.NextU64() % (static_cast<uint64_t>(cap) + 1ULL));
        b.entries[j] = CCEntry{fp, cnt};
      }
      EncodeBucket16(b, raw);
      CHECK(DecodeBucket16(raw) == b, "16b random round-trip mismatch");
    }
  }

  // 2. 16b-narrow (k16B_3Entries_Narrow): 16-bit fp × 3, counts 8/32/32 bit + 1 B reserved
  {
    CCBucket empty_b;
    uint8_t raw[CCBucket::k16BEncodedBytes];
    EncodeBucket16Narrow(empty_b, raw);
    for (uint8_t byte : raw) {
      CHECK(byte == 0, "16b-narrow empty bucket must encode to all-zero bytes");
    }
    CHECK(DecodeBucket16Narrow(raw) == empty_b, "16b-narrow empty round-trip mismatch");

    CCBucket max_b;
    max_b.entries[0] = CCEntry{65535U, 255U};
    max_b.entries[1] = CCEntry{65534U, kU32Max};
    max_b.entries[2] = CCEntry{1U, kU32Max};
    EncodeBucket16Narrow(max_b, raw);
    CHECK(raw[3] == 0, "16b-narrow reserved byte 3 must be 0");
    CHECK(DecodeBucket16Narrow(raw) == max_b, "16b-narrow max-boundary round-trip mismatch");

    for (int iter = 0; iter < 200; ++iter) {
      CCBucket b;
      for (size_t j = 0; j < CCBucket::k16BNumEntries; ++j) {
        if ((rng.NextU64() & 3ULL) == 0ULL) continue;
        uint16_t fp = static_cast<uint16_t>((rng.NextU64() % 65535ULL) + 1ULL);
        uint32_t cap = CCBucket::k16BNarrowMaxCount[j];
        uint32_t cnt = (cap == kU32Max)
                           ? static_cast<uint32_t>(rng.NextU64() & 0xFFFFFFFFULL)
                           : static_cast<uint32_t>(rng.NextU64() % (static_cast<uint64_t>(cap) + 1ULL));
        b.entries[j] = CCEntry{fp, cnt};
      }
      EncodeBucket16Narrow(b, raw);
      CHECK(raw[3] == 0, "16b-narrow reserved byte 3 must remain 0");
      CHECK(DecodeBucket16Narrow(raw) == b, "16b-narrow random round-trip mismatch");
    }
  }

  // 3. 12b4 (k16B_4Entries_12b): 12-bit fp × 4, counts 8/8/32/32 bit
  {
    CCBucket empty_b;
    uint8_t raw[CCBucket::k16BEncodedBytes];
    EncodeBucket12b4(empty_b, raw);
    for (uint8_t byte : raw) {
      CHECK(byte == 0, "12b4 empty bucket must encode to all-zero bytes");
    }
    CHECK(DecodeBucket12b4(raw) == empty_b, "12b4 empty round-trip mismatch");

    CCBucket max_b;
    max_b.entries[0] = CCEntry{4095U, 255U};
    max_b.entries[1] = CCEntry{4094U, 255U};
    max_b.entries[2] = CCEntry{2048U, kU32Max};
    max_b.entries[3] = CCEntry{1U, kU32Max};
    EncodeBucket12b4(max_b, raw);
    CHECK(DecodeBucket12b4(raw) == max_b, "12b4 max-boundary round-trip mismatch");

    for (int iter = 0; iter < 200; ++iter) {
      CCBucket b;
      for (size_t j = 0; j < CCBucket::kNumEntries; ++j) {
        if ((rng.NextU64() & 3ULL) == 0ULL) continue;
        uint16_t fp = static_cast<uint16_t>((rng.NextU64() % 4095ULL) + 1ULL);
        uint32_t cap = CCBucket::k12B4MaxCount[j];
        uint32_t cnt = (cap == kU32Max)
                           ? static_cast<uint32_t>(rng.NextU64() & 0xFFFFFFFFULL)
                           : static_cast<uint32_t>(rng.NextU64() % (static_cast<uint64_t>(cap) + 1ULL));
        b.entries[j] = CCEntry{fp, cnt};
      }
      EncodeBucket12b4(b, raw);
      CHECK(DecodeBucket12b4(raw) == b, "12b4 random round-trip mismatch");
    }
  }

  // 4. 16b4 (k16B_4Entries_16b): 16-bit fp × 4, counts 8/8/16/32 bit
  {
    CCBucket empty_b;
    uint8_t raw[CCBucket::k16BEncodedBytes];
    EncodeBucket16b4(empty_b, raw);
    for (uint8_t byte : raw) {
      CHECK(byte == 0, "16b4 empty bucket must encode to all-zero bytes");
    }
    CHECK(DecodeBucket16b4(raw) == empty_b, "16b4 empty round-trip mismatch");

    CCBucket max_b;
    max_b.entries[0] = CCEntry{65535U, 255U};
    max_b.entries[1] = CCEntry{65534U, 255U};
    max_b.entries[2] = CCEntry{2048U, 65535U};
    max_b.entries[3] = CCEntry{1U, kU32Max};
    EncodeBucket16b4(max_b, raw);
    CHECK(DecodeBucket16b4(raw) == max_b, "16b4 max-boundary round-trip mismatch");

    // 饱和裁剪与空槽计数清零校验
    CCBucket clamp_b;
    clamp_b.entries[0] = CCEntry{0U, 123U};      // fp=0 空槽必须清零
    clamp_b.entries[1] = CCEntry{10U, 500U};     // 裁剪至 255
    clamp_b.entries[2] = CCEntry{20U, 70000U};   // 裁剪至 65535
    clamp_b.entries[3] = CCEntry{30U, kU32Max};
    EncodeBucket16b4(clamp_b, raw);
    CHECK(raw[8] == 0, "16b4 empty slot count byte must be 0");
    raw[8] = 0x7FU;  // 人工污染空槽计数字节，直接验证解码侧 fp==0 -> count=0 守卫
    CCBucket dec_clamp = DecodeBucket16b4(raw);
    CHECK(dec_clamp.entries[0] == (CCEntry{0U, 0U}), "16b4 empty slot must decode count=0");
    CHECK(dec_clamp.entries[1] == (CCEntry{10U, 255U}), "16b4 tier 1 must clamp to 255");
    CHECK(dec_clamp.entries[2] == (CCEntry{20U, 65535U}), "16b4 tier 2 must clamp to 65535");
    CHECK(dec_clamp.entries[3] == (CCEntry{30U, kU32Max}), "16b4 tier 3 must preserve u32 max");

    for (int iter = 0; iter < 200; ++iter) {
      CCBucket b;
      for (size_t j = 0; j < CCBucket::kNumEntries; ++j) {
        if ((rng.NextU64() & 3ULL) == 0ULL) continue;
        uint16_t fp = static_cast<uint16_t>((rng.NextU64() % 65535ULL) + 1ULL);
        uint32_t cap = CCBucket::k16B4MaxCount[j];
        uint32_t cnt = (cap == kU32Max)
                           ? static_cast<uint32_t>(rng.NextU64() & 0xFFFFFFFFULL)
                           : static_cast<uint32_t>(rng.NextU64() % (static_cast<uint64_t>(cap) + 1ULL));
        b.entries[j] = CCEntry{fp, cnt};
      }
      EncodeBucket16b4(b, raw);
      CHECK(DecodeBucket16b4(raw) == b, "16b4 random round-trip mismatch");
    }
  }

  // 5. 16b4-24 (k16B_4Entries_16b24): 16-bit fp × 4, counts 8/8/24/24 bit
  {
    CCBucket empty_b;
    uint8_t raw[CCBucket::k16BEncodedBytes];
    EncodeBucket16b4_24(empty_b, raw);
    for (uint8_t byte : raw) {
      CHECK(byte == 0, "16b4-24 empty bucket must encode to all-zero bytes");
    }
    CHECK(DecodeBucket16b4_24(raw) == empty_b, "16b4-24 empty round-trip mismatch");

    CCBucket max_b;
    max_b.entries[0] = CCEntry{65535U, 255U};
    max_b.entries[1] = CCEntry{65534U, 255U};
    max_b.entries[2] = CCEntry{2048U, 16777215U};
    max_b.entries[3] = CCEntry{1U, 16777215U};
    EncodeBucket16b4_24(max_b, raw);
    CHECK(DecodeBucket16b4_24(raw) == max_b, "16b4-24 max-boundary round-trip mismatch");

    // 饱和裁剪与空槽计数清零校验
    CCBucket clamp_b;
    clamp_b.entries[0] = CCEntry{0U, 123U};         // fp=0 空槽必须清零
    clamp_b.entries[1] = CCEntry{10U, 500U};        // 裁剪至 255
    clamp_b.entries[2] = CCEntry{20U, 20000000U};   // 裁剪至 16777215
    clamp_b.entries[3] = CCEntry{30U, kU32Max};     // 裁剪至 16777215
    EncodeBucket16b4_24(clamp_b, raw);
    CHECK(raw[8] == 0, "16b4-24 empty slot count byte must be 0");
    raw[8] = 0x7FU;  // 人工污染空槽计数字节，直接验证解码侧 fp==0 -> count=0 守卫
    CCBucket dec_clamp = DecodeBucket16b4_24(raw);
    CHECK(dec_clamp.entries[0] == (CCEntry{0U, 0U}), "16b4-24 empty slot must decode count=0");
    CHECK(dec_clamp.entries[1] == (CCEntry{10U, 255U}), "16b4-24 tier 1 must clamp to 255");
    CHECK(dec_clamp.entries[2] == (CCEntry{20U, 16777215U}), "16b4-24 tier 2 must clamp to 16777215");
    CHECK(dec_clamp.entries[3] == (CCEntry{30U, 16777215U}), "16b4-24 tier 3 must clamp to 16777215");

    for (int iter = 0; iter < 200; ++iter) {
      CCBucket b;
      for (size_t j = 0; j < CCBucket::kNumEntries; ++j) {
        if ((rng.NextU64() & 3ULL) == 0ULL) continue;
        uint16_t fp = static_cast<uint16_t>((rng.NextU64() % 65535ULL) + 1ULL);
        uint32_t cap = CCBucket::k16B4_24MaxCount[j];
        uint32_t cnt = static_cast<uint32_t>(rng.NextU64() % (static_cast<uint64_t>(cap) + 1ULL));
        b.entries[j] = CCEntry{fp, cnt};
      }
      EncodeBucket16b4_24(b, raw);
      CHECK(DecodeBucket16b4_24(raw) == b, "16b4-24 random round-trip mismatch");
    }
  }
}

/**
 * @brief CA-5 用例 2：最低档热点保护（对比 16b 单最低档槽与 12b4 双最低档槽在满桶挤入时的行为）。
 */
void TestLowestTierHotItemProtection() {
  // 1a. 16b（单最低档槽 entry[0]，上限 65535）：双桶全满且热点在 entry[0]、热点备用桶为空时，
  //     新元素挤入会将热点逐出 pick 桶并由 Kickout 完整搬迁至空备用桶。
  {
    KvrocksKV kv("test_cc_hot_prot_16b_relocate", /*version=*/1);
    CCParams params;
    params.k = 10;
    params.w = 64;
    params.epsilon = 0.0;
    params.maxloop = 0;
    params.bucket_encoding = CCBucketEncoding::k16B_3Entries;
    params.page_size = 512;
    const Geometry geo = params.ToGeometry();

    Rng peek_rng(42);
    const uint32_t pick_arr = static_cast<uint32_t>(peek_rng.NextU64() & 1ULL);
    const uint32_t alt_arr = 1U - pick_arr;
    Rng rng(42);

    // 避碰选择 new_item，确保热点在 alt_arr 的备用桶不与 new_item 的 alt_arr 候选桶重合
    std::string new_item = "intruder_16b";
    uint16_t fp_new = 0, fp_hot = 0;
    uint32_t b[2] = {0, 0};
    uint32_t hot_alt_b = 0;
    for (int i = 0;; ++i) {
      if (i > 0) new_item = "intruder_16b_" + std::to_string(i);
      const uint64_t h1 = CCHashItem(new_item);
      fp_new = CCFingerprint16(h1);
      const uint64_t h2 = CCAltHash(fp_new, h1);
      b[0] = static_cast<uint32_t>(h1 % params.w);
      b[1] = static_cast<uint32_t>(h2 % params.w);
      fp_hot = static_cast<uint16_t>((fp_new % 65535U) + 1U);
      hot_alt_b = CCAltBucketIndex(b[pick_arr], fp_hot, params.w);
      if (hot_alt_b != b[alt_arr]) break;
    }
    const uint16_t fp_hi1 = static_cast<uint16_t>((fp_hot % 65535U) + 1U);
    const uint16_t fp_hi2 = static_cast<uint16_t>((fp_hi1 % 65535U) + 1U);

    {
      TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false> store(
          &kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
      CCBucket full_pick;
      full_pick.entries[0] = CCEntry{fp_hot, 50000U};  // 唯一最低档槽上的热点元素
      full_pick.entries[1] = CCEntry{fp_hi1, 80000U};
      full_pick.entries[2] = CCEntry{fp_hi2, 90000U};

      CCBucket full_other;
      full_other.entries[0] = CCEntry{fp_hi1, 40000U};
      full_other.entries[1] = CCEntry{fp_hi2, 70000U};
      full_other.entries[2] = CCEntry{fp_hi2, 85000U};

      uint8_t raw[CCBucket::k16BEncodedBytes];
      EncodeBucket16(full_pick, raw);
      CHECK(store.WriteCell(static_cast<uint64_t>(pick_arr) * params.w + b[pick_arr], raw).ok(),
            "seed 16b pick bucket");
      EncodeBucket16(full_other, raw);
      CHECK(store.WriteCell(static_cast<uint64_t>(alt_arr) * params.w + b[alt_arr], raw).ok(),
            "seed 16b other bucket");
      auto batch = kv.NewBatch();
      CHECK(store.FlushTo(batch).ok() && kv.Write(batch).ok(), "commit 16b seed");
    }

    // 数据准备与初始化工作完成（两个数组的候选桶全满）

    // Add操作内部
    {
      using Store = TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false>;
      Store store(&kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
      CuckooCounter<Store> cc(&store, params, &rng);
      std::optional<std::string> expelled;
      CHECK(cc.Add(new_item, &expelled).ok(), "16b Add intruder");
      auto batch = kv.NewBatch();
      CHECK(store.FlushTo(batch).ok() && kv.Write(batch).ok(), "commit 16b Add");
    }


    // 这里是开始校验
    {
      TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false> store(
          &kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
      uint8_t raw_pick[CCBucket::k16BEncodedBytes];
      uint8_t raw_alt[CCBucket::k16BEncodedBytes];
      CHECK(store.ReadCell(static_cast<uint64_t>(pick_arr) * params.w + b[pick_arr], raw_pick).ok(),
            "read 16b pick bucket");
      CHECK(store.ReadCell(static_cast<uint64_t>(alt_arr) * params.w + hot_alt_b, raw_alt).ok(),
            "read 16b hot alt bucket");
      CCBucket after_pick = DecodeBucket16(raw_pick);
      CCBucket after_alt = DecodeBucket16(raw_alt);
      CHECK(after_pick.entries[0] == (CCEntry{fp_new, 1U}),
            "16b single lowest-tier slot must be overwritten by intruder (hot item displaced from pick bucket and relocated by Kickout)");
      CHECK(after_alt.entries[0] == (CCEntry{fp_hot, 50000U}),
            "16b displaced hot item must be relocated intact to its empty alt bucket");
    }
  }

  // 1b. 16b 热点真正受损场景：热点备用桶也满且最低档计数为 100，maxloop=0 时 Kickout 将热点计数截断为 min(50000, 100)=100。
  {
    KvrocksKV kv("test_cc_hot_prot_16b_damaged", /*version=*/1);
    CCParams params;
    params.k = 10;
    params.w = 64;
    params.epsilon = 0.0;
    params.maxloop = 0;
    params.bucket_encoding = CCBucketEncoding::k16B_3Entries;
    params.page_size = 512;
    const Geometry geo = params.ToGeometry();

    Rng peek_rng(42);
    const uint32_t pick_arr = static_cast<uint32_t>(peek_rng.NextU64() & 1ULL);
    const uint32_t alt_arr = 1U - pick_arr;
    Rng rng(42);

    std::string new_item = "intruder_16b_dmg";
    uint16_t fp_new = 0, fp_hot = 0;
    uint32_t b[2] = {0, 0};
    uint32_t hot_alt_b = 0;
    for (int i = 0;; ++i) {
      if (i > 0) new_item = "intruder_16b_dmg_" + std::to_string(i);
      const uint64_t h1 = CCHashItem(new_item);
      fp_new = CCFingerprint16(h1);
      const uint64_t h2 = CCAltHash(fp_new, h1);
      b[0] = static_cast<uint32_t>(h1 % params.w);
      b[1] = static_cast<uint32_t>(h2 % params.w);
      fp_hot = static_cast<uint16_t>((fp_new % 65535U) + 1U);
      hot_alt_b = CCAltBucketIndex(b[pick_arr], fp_hot, params.w);
      if (hot_alt_b != b[alt_arr]) break;
    }
    const uint16_t fp_hi1 = static_cast<uint16_t>((fp_hot % 65535U) + 1U);
    const uint16_t fp_hi2 = static_cast<uint16_t>((fp_hi1 % 65535U) + 1U);

    {
      TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false> store(
          &kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
      CCBucket full_pick;
      full_pick.entries[0] = CCEntry{fp_hot, 50000U};
      full_pick.entries[1] = CCEntry{fp_hi1, 80000U};
      full_pick.entries[2] = CCEntry{fp_hi2, 90000U};

      CCBucket full_other;
      full_other.entries[0] = CCEntry{fp_hi1, 40000U};
      full_other.entries[1] = CCEntry{fp_hi2, 70000U};
      full_other.entries[2] = CCEntry{fp_hi2, 85000U};

      CCBucket full_hot_alt;
      full_hot_alt.entries[0] = CCEntry{fp_hi1, 100U};  // 备用桶最低档计数 100
      full_hot_alt.entries[1] = CCEntry{fp_hi2, 70000U};
      full_hot_alt.entries[2] = CCEntry{fp_hi2, 85000U};

      uint8_t raw[CCBucket::k16BEncodedBytes];
      EncodeBucket16(full_pick, raw);
      CHECK(store.WriteCell(static_cast<uint64_t>(pick_arr) * params.w + b[pick_arr], raw).ok(),
            "seed 16b dmg pick bucket");
      EncodeBucket16(full_other, raw);
      CHECK(store.WriteCell(static_cast<uint64_t>(alt_arr) * params.w + b[alt_arr], raw).ok(),
            "seed 16b dmg other bucket");
      EncodeBucket16(full_hot_alt, raw);
      CHECK(store.WriteCell(static_cast<uint64_t>(alt_arr) * params.w + hot_alt_b, raw).ok(),
            "seed 16b dmg hot alt bucket");
      auto batch = kv.NewBatch();
      CHECK(store.FlushTo(batch).ok() && kv.Write(batch).ok(), "commit 16b dmg seed");
    }

    {
      using Store = TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false>;
      Store store(&kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
      CuckooCounter<Store> cc(&store, params, &rng);
      std::optional<std::string> expelled;
      CHECK(cc.Add(new_item, &expelled).ok(), "16b dmg Add intruder");
      auto batch = kv.NewBatch();
      CHECK(store.FlushTo(batch).ok() && kv.Write(batch).ok(), "commit 16b dmg Add");
    }

    {
      TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false> store(
          &kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
      uint8_t raw_pick[CCBucket::k16BEncodedBytes];
      uint8_t raw_alt[CCBucket::k16BEncodedBytes];
      CHECK(store.ReadCell(static_cast<uint64_t>(pick_arr) * params.w + b[pick_arr], raw_pick).ok(),
            "read 16b dmg pick bucket");
      CHECK(store.ReadCell(static_cast<uint64_t>(alt_arr) * params.w + hot_alt_b, raw_alt).ok(),
            "read 16b dmg hot alt bucket");
      CCBucket after_pick = DecodeBucket16(raw_pick);
      CCBucket after_alt = DecodeBucket16(raw_alt);
      CHECK(after_pick.entries[0] == (CCEntry{fp_new, 1U}),
            "16b dmg pick bucket entry[0] must hold intruder");
      CHECK(after_alt.entries[0] == (CCEntry{fp_hot, 100U}),
            "16b hot item kicked to full alt bucket with maxloop=0 must have count truncated to min(50000, 100)=100");
    }
  }

  // 2. 12b4（双最低档槽 entry[0]/entry[1]，上限均为 255）：热点在 entry[0](200)、冷元素在 entry[1](1) 时，
  //    新元素挤入应只踢走冷元素 entry[1]，热点 entry[0] 原地保留不被挤走。
  {
    KvrocksKV kv("test_cc_hot_prot_12b4", /*version=*/1);
    CCParams params;
    params.k = 10;
    params.w = 64;
    params.epsilon = 0.0;
    params.maxloop = 0;
    params.bucket_encoding = CCBucketEncoding::k16B_4Entries_12b;
    params.page_size = 512;
    const Geometry geo = params.ToGeometry();

    Rng peek_rng(42);
    const uint32_t pick_arr = static_cast<uint32_t>(peek_rng.NextU64() & 1ULL);
    const uint32_t alt_arr = 1U - pick_arr;
    Rng rng(42);

    const std::string new_item = "intruder_12b4";
    const uint64_t h1 = CCHashItem(new_item);
    const uint16_t fp_new = CCFingerprint12(h1);
    const uint64_t h2 = CCAltHash(fp_new, h1);
    const uint32_t b[2] = {
        static_cast<uint32_t>(h1 % params.w),
        static_cast<uint32_t>(h2 % params.w),
    };
    const uint16_t fp_hot = static_cast<uint16_t>((fp_new % 4095U) + 1U);
    const uint16_t fp_cold = static_cast<uint16_t>((fp_hot % 4095U) + 1U);
    const uint16_t fp_hi1 = static_cast<uint16_t>((fp_cold % 4095U) + 1U);
    const uint16_t fp_hi2 = static_cast<uint16_t>((fp_hi1 % 4095U) + 1U);

    {
      TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false> store(
          &kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
      CCBucket full_pick;
      full_pick.entries[0] = CCEntry{fp_hot, 200U};  // 最低档热点
      full_pick.entries[1] = CCEntry{fp_cold, 1U};   // 最低档冷元素
      full_pick.entries[2] = CCEntry{fp_hi1, 5000U};
      full_pick.entries[3] = CCEntry{fp_hi2, 9000U};

      CCBucket full_other;
      full_other.entries[0] = CCEntry{fp_hi1, 180U};
      full_other.entries[1] = CCEntry{fp_hi2, 150U};
      full_other.entries[2] = CCEntry{fp_hi1, 6000U};
      full_other.entries[3] = CCEntry{fp_hi2, 8000U};

      uint8_t raw[CCBucket::k16BEncodedBytes];
      EncodeBucket12b4(full_pick, raw);
      CHECK(store.WriteCell(static_cast<uint64_t>(pick_arr) * params.w + b[pick_arr], raw).ok(),
            "seed 12b4 pick bucket");
      EncodeBucket12b4(full_other, raw);
      CHECK(store.WriteCell(static_cast<uint64_t>(alt_arr) * params.w + b[alt_arr], raw).ok(),
            "seed 12b4 other bucket");
      auto batch = kv.NewBatch();
      CHECK(store.FlushTo(batch).ok() && kv.Write(batch).ok(), "commit 12b4 seed");
    }

    {
      using Store = TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false>;
      Store store(&kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
      CuckooCounter<Store> cc(&store, params, &rng);
      std::optional<std::string> expelled;
      CHECK(cc.Add(new_item, &expelled).ok(), "12b4 Add intruder");
      auto batch = kv.NewBatch();
      CHECK(store.FlushTo(batch).ok() && kv.Write(batch).ok(), "commit 12b4 Add");
    }

    {
      TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false> store(
          &kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
      uint8_t raw_pick[CCBucket::k16BEncodedBytes];
      CHECK(store.ReadCell(static_cast<uint64_t>(pick_arr) * params.w + b[pick_arr], raw_pick).ok(),
            "read 12b4 pick bucket");
      CCBucket after_pick = DecodeBucket12b4(raw_pick);
      CHECK(after_pick.entries[0] == (CCEntry{fp_hot, 200U}),
            "12b4 hot item in entry[0] must be protected and stay in place");
      CHECK(after_pick.entries[1] == (CCEntry{fp_new, 1U}),
            "12b4 cold item in entry[1] must be evicted instead of hot item");
    }
  }

  // 3. 16b4 与 16b4-24（双最低档槽 entry[0]/entry[1]，上限均为 255）：热点在 entry[0](200)、冷元素在 entry[1](1) 时，
  //    新冷元素挤入必须淘汰 entry[1] 而保留 entry[0]。
  for (CCBucketEncoding enc : {CCBucketEncoding::k16B_4Entries_16b, CCBucketEncoding::k16B_4Entries_16b24}) {
    const bool is_24 = (enc == CCBucketEncoding::k16B_4Entries_16b24);
    KvrocksKV kv(is_24 ? "test_cc_hot_prot_16b4_24" : "test_cc_hot_prot_16b4", /*version=*/1);
    CCParams params;
    params.k = 10;
    params.w = 64;
    params.epsilon = 0.0;
    params.maxloop = 0;
    params.bucket_encoding = enc;
    params.page_size = 512;
    const Geometry geo = params.ToGeometry();

    Rng peek_rng(42);
    const uint32_t pick_arr = static_cast<uint32_t>(peek_rng.NextU64() & 1ULL);
    const uint32_t alt_arr = 1U - pick_arr;
    Rng rng(42);

    const std::string new_item = is_24 ? "intruder_16b4_24" : "intruder_16b4";
    const uint64_t h1 = CCHashItem(new_item);
    const uint16_t fp_new = CCFingerprint16(h1);
    const uint64_t h2 = CCAltHash(fp_new, h1);
    const uint32_t b[2] = {
        static_cast<uint32_t>(h1 % params.w),
        static_cast<uint32_t>(h2 % params.w),
    };
    const uint16_t fp_hot = static_cast<uint16_t>((fp_new % 65535U) + 1U);
    const uint16_t fp_cold = static_cast<uint16_t>((fp_hot % 65535U) + 1U);
    const uint16_t fp_hi1 = static_cast<uint16_t>((fp_cold % 65535U) + 1U);
    const uint16_t fp_hi2 = static_cast<uint16_t>((fp_hi1 % 65535U) + 1U);

    {
      TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false> store(
          &kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
      CCBucket full_pick;
      full_pick.entries[0] = CCEntry{fp_hot, 200U};
      full_pick.entries[1] = CCEntry{fp_cold, 1U};
      full_pick.entries[2] = CCEntry{fp_hi1, 5000U};
      full_pick.entries[3] = CCEntry{fp_hi2, 9000U};

      CCBucket full_other;
      full_other.entries[0] = CCEntry{fp_hi1, 180U};
      full_other.entries[1] = CCEntry{fp_hi2, 150U};
      full_other.entries[2] = CCEntry{fp_hi1, 6000U};
      full_other.entries[3] = CCEntry{fp_hi2, 8000U};

      uint8_t raw[CCBucket::k16BEncodedBytes];
      if (is_24) {
        EncodeBucket16b4_24(full_pick, raw);
      } else {
        EncodeBucket16b4(full_pick, raw);
      }
      CHECK(store.WriteCell(static_cast<uint64_t>(pick_arr) * params.w + b[pick_arr], raw).ok(),
            "seed 16b4/16b4-24 pick bucket");
      if (is_24) {
        EncodeBucket16b4_24(full_other, raw);
      } else {
        EncodeBucket16b4(full_other, raw);
      }
      CHECK(store.WriteCell(static_cast<uint64_t>(alt_arr) * params.w + b[alt_arr], raw).ok(),
            "seed 16b4/16b4-24 other bucket");
      auto batch = kv.NewBatch();
      CHECK(store.FlushTo(batch).ok() && kv.Write(batch).ok(), "commit 16b4/16b4-24 seed");
    }

    {
      using Store = TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false>;
      Store store(&kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
      CuckooCounter<Store> cc(&store, params, &rng);
      std::optional<std::string> expelled;
      CHECK(cc.Add(new_item, &expelled).ok(), "16b4/16b4-24 Add intruder");
      auto batch = kv.NewBatch();
      CHECK(store.FlushTo(batch).ok() && kv.Write(batch).ok(), "commit 16b4/16b4-24 Add");
    }

    {
      TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false> store(
          &kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
      uint8_t raw_pick[CCBucket::k16BEncodedBytes];
      CHECK(store.ReadCell(static_cast<uint64_t>(pick_arr) * params.w + b[pick_arr], raw_pick).ok(),
            "read 16b4/16b4-24 pick bucket");
      CCBucket after_pick = is_24 ? DecodeBucket16b4_24(raw_pick) : DecodeBucket16b4(raw_pick);
      CHECK(after_pick.entries[0] == (CCEntry{fp_hot, 200U}),
            "16b4/16b4-24 hot item in entry[0] must be protected and stay in place");
      CHECK(after_pick.entries[1] == (CCEntry{fp_new, 1U}),
            "16b4/16b4-24 cold item in entry[1] must be evicted instead of hot item");
    }
  }
}

/**
 * @brief 用例：16b4 单 32 bit 槽跨桶溢出验证（双热元素在同一桶先后跨越 65,535 触发 KickOverflow）。
 */
void Test16b4Single32BitCrossBucketOverflow() {
  KvrocksKV kv("test_cc_16b4_cross_bucket_overflow", /*version=*/1);
  CCParams params;
  params.k = 10;
  params.w = 64;
  params.epsilon = 0.0;
  params.maxloop = 0;
  params.bucket_encoding = CCBucketEncoding::k16B_4Entries_16b;
  params.page_size = 512;
  const Geometry geo = params.ToGeometry();
  Rng rng(20261128ULL);

  // 寻找两个落在同一主桶 A1[b1] 且指纹不同的元素
  const std::string item_a = "hot_item_alpha";
  const uint64_t h1_a = CCHashItem(item_a);
  const uint16_t fp_a = CCFingerprint16(h1_a);
  const uint32_t b1 = static_cast<uint32_t>(h1_a % params.w);

  std::string item_b;
  uint16_t fp_b = 0;
  uint32_t b2_b = 0;
  for (uint32_t idx = 0; idx < 100000; ++idx) {
    std::string cand = "hot_item_beta_" + std::to_string(idx);
    const uint64_t h1_c = CCHashItem(cand);
    const uint16_t fp_c = CCFingerprint16(h1_c);
    if (static_cast<uint32_t>(h1_c % params.w) == b1 && fp_c != fp_a) {
      item_b = std::move(cand);
      fp_b = fp_c;
      b2_b = static_cast<uint32_t>(CCAltHash(fp_b, h1_c) % params.w);
      break;
    }
  }
  CHECK(!item_b.empty(), "must find colliding item_b in same A1 bucket");

  using Store = TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false>;

  // 1. item_a 先跨越 65,535 -> 占据 A1[b1].entries[3]（唯一 32 bit 槽）
  {
    Store store(&kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
    CuckooCounter<Store> cc(&store, params, &rng);
    std::optional<std::string> expelled;
    CHECK(cc.IncrBy(item_a, 70000U, &expelled).ok(), "IncrBy item_a 70000");
    auto batch = kv.NewBatch();
    CHECK(store.FlushTo(batch).ok() && kv.Write(batch).ok(), "commit item_a");
  }

  // 2. item_b 先写入 65,535 -> 落入 A1[b1].entries[2]（16 bit 槽），再 +1 跨越 65,535 触发 KickOverflow 迁至 A2[b2_b]
  {
    Store store(&kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
    CuckooCounter<Store> cc(&store, params, &rng);
    std::optional<std::string> expelled;
    CHECK(cc.IncrBy(item_b, 65535U, &expelled).ok(), "IncrBy item_b 65535");
    CHECK(cc.IncrBy(item_b, 1U, &expelled).ok(), "IncrBy item_b +1 to trigger KickOverflow");
    auto batch = kv.NewBatch();
    CHECK(store.FlushTo(batch).ok() && kv.Write(batch).ok(), "commit item_b overflow");
  }

  // 3. 验证 A1[b1] 保留 item_a 且 entries[2] 已清空，A2[b2_b].entries[3] 承接 item_b(65536)，且 Count 查询不丢频次
  {
    Store store(&kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
    uint8_t raw_a1[CCBucket::k16BEncodedBytes];
    uint8_t raw_a2[CCBucket::k16BEncodedBytes];
    CHECK(store.ReadCell(static_cast<uint64_t>(b1), raw_a1).ok(), "read A1[b1]");
    CHECK(store.ReadCell(static_cast<uint64_t>(params.w) + b2_b, raw_a2).ok(), "read A2[b2_b]");
    CCBucket buck_a1 = DecodeBucket16b4(raw_a1);
    CCBucket buck_a2 = DecodeBucket16b4(raw_a2);
    CHECK(buck_a1.entries[2].Empty(), "A1[b1].entries[2] must be cleared after KickOverflow");
    CHECK(buck_a1.entries[3] == (CCEntry{fp_a, 70000U}), "A1[b1].entries[3] must keep item_a");
    CHECK(buck_a2.entries[3] == (CCEntry{fp_b, 65536U}),
          "A2[b2_b].entries[3] must hold migrated item_b with count 65536");

    CuckooCounter<Store> cc(&store, params, &rng);
    uint32_t cnt_a = 0;
    uint32_t cnt_b = 0;
    CHECK(cc.Count(item_a, &cnt_a).ok(), "Count item_a");
    CHECK(cc.Count(item_b, &cnt_b).ok(), "Count item_b");
    CHECK(cnt_a == 70000U, "item_a frequency must be preserved as 70000");
    CHECK(cnt_b == 65536U, "item_b frequency must be preserved as 65536");
  }
}

}  // namespace

int main() {
  TestMetadataRoundTripAndValidation();
  TestBucketEncodingUpgradeAndOverflow();
  Test16BEncodingsRoundTrip();
  TestLowestTierHotItemProtection();
  Test16b4Single32BitCrossBucketOverflow();
  TestIncrByAndEvictionWithIndex();
  TestAlgorithm4FalseTopKFilter();
  TestM1HandDerivedKVExpectation();
  TestCFPageCacheCalibration();
  TestM1ToM9ZeroSideEffectAndStats();
  std::cout << "stage2_cc_test: ALL PASSED\n";
  return 0;
}
