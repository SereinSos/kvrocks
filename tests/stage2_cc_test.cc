/**
 * @file stage2_cc_test.cc
 * @brief Stage 2 Cuckoo Counter algorithm acceptance tests:
 *        1. CCMetadata round-trip codec and invalid parameter checks;
 *        2. 8 B bucket codec, in-bucket promotion swap, 65535 saturation, and kickout;
 *        3. TOPK.INCRBY multi-tier jump and ADD eviction / DeleteIndex;
 *        4. Algorithm 4 false-positive filtering (QUERY vs LIST and floor(epsilon * k) cap);
 *        5. M1-M9 100K Zipf stream zero-side-effect check and KVStats table.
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
 * @brief Test 1: CCMetadata round-trip and invalid input rejection.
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

  // Verify CCMetadata Encode/Decode round-trip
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

  // Non-power-of-two w must return Status::Corruption
  CCMetadata bad_w = orig;
  bad_w.params.w = 3000;
  std::string bad_w_bytes;
  bad_w.Encode(&bad_w_bytes);
  CCMetadata out;
  CHECK(out.Decode(bad_w_bytes).IsCorruption(), "non-power-of-two w must return Corruption");

  // page_size < cell_bytes (8 B) must return Status::Corruption
  CCMetadata small_page = orig;
  small_page.params.page_size = 4;
  std::string small_page_bytes;
  small_page.Encode(&small_page_bytes);
  CHECK(out.Decode(small_page_bytes).IsCorruption(), "undersized page_size must return Corruption");

  // page_size > 16384 must return Status::Corruption
  CCMetadata bad_page = orig;
  bad_page.params.page_size = kRocksDBDefaultBlockSize + 1;
  std::string bad_page_bytes;
  bad_page.Encode(&bad_page_bytes);
  CHECK(out.Decode(bad_page_bytes).IsCorruption(), "oversized page_size must return Corruption");

  // Huge epsilon overflowing uint32_t must return Status::Corruption
  CCMetadata bad_eps = orig;
  bad_eps.params.epsilon = 1e20;
  std::string bad_eps_bytes;
  bad_eps.Encode(&bad_eps_bytes);
  CHECK(out.Decode(bad_eps_bytes).IsCorruption(), "overflowing epsilon must return Corruption");

  // Truncated input must return Status::Corruption
  CHECK(out.Decode(rocksdb::Slice(encoded.data(), encoded.size() - 1)).IsCorruption(),
        "truncated metadata must return Corruption");

  // Encodings 4 (16b4) and 5 (16b4-24) round-trip cleanly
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

  // Invalid enum value (e.g., 6) must return Status::Corruption
  {
    std::string bad_enc_bytes = encoded;
    bad_enc_bytes[32] = static_cast<char>(6U);  // offset 32 = version(8)+k(4)+w(4)+eps(8)+delta(4)+maxloop(4)
    CCMetadata dec_bad;
    CHECK(dec_bad.Decode(bad_enc_bytes).IsCorruption(), "invalid CCBucketEncoding=6 must return Corruption");
  }
}

/**
 * @brief Test 2: 8 B bucket codec, in-bucket promotion swap, 65535 saturation, and kickout.
 */
void TestBucketEncodingUpgradeAndOverflow() {
  // 2.1 Pure codec round-trip: empty bucket and 4-tier ceilings (15 / 15 / 255 / 65535)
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

  // 2.2 In-bucket promotion swap (entry 0 increments 15 -> 16, swaps with entry 2 count 10)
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

    // Seed bucket A1[b1]: entry0={fp,15}, entry1={other_fp,12}, entry2={other_fp,10}, entry3={high_fp,500}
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

    // Single Add promotes fp 15 -> 16 and swaps with entry2 (10)
    {
      using Store = TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false>;
      Store store(&kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
      CuckooCounter<Store> cc(&store, params, &rng);
      std::optional<std::string> expelled;
      CHECK(cc.Add(item, &expelled).ok(), "Add triggering stay-swap");
      auto batch = kv.NewBatch();
      CHECK(store.FlushTo(batch).ok() && kv.Write(batch).ok(), "commit stay-swap");
    }

    // Verify swap result: entry0={other_fp,10}, entry2={fp,16}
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

  // 2.3 Entry 3 saturates at 65535 without overflowing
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

  // 2.4 Kick_overflow: all higher tiers exceed new count; relocate to A2 and clear original entry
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
      CHECK(store.ReadCell(params.w + b2, raw2).ok(), "read A2 bucket"); // Flattened 2D array index
      CCBucket a1 = DecodeBucket(raw1);
      CCBucket a2 = DecodeBucket(raw2);
      CHECK(a1.entries[0].Empty(), "original entry in A1 must be cleared after Kick_overflow");
      CHECK(a2.entries[2] == (CCEntry{fp, 16}), "overflowed entry must land in A2 tier 2");
    }
  }

  // 2.5 Both buckets full + new fp: evict smaller 4-bit entry 1; when alt bucket full and maxloop=0, take min per Alg 1
  {
    KvrocksKV kv("test_cc_full_kick_maxloop0", /*version=*/1);
    CCParams params;
    params.k = 10;
    params.w = 64;
    params.epsilon = 0.0;
    params.maxloop = 0;
    params.page_size = 512;
    const Geometry geo = params.ToGeometry();

    // Predict array picked by rng(42).NextU64() & 1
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

    // Seed both candidate buckets full with entry1.count(5) < entry0.count(12),
    // and fill victim alt bucket (min count 3) to verify min(5, 3) = 3 replacement at maxloop=0.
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

  // 2.6 Multi-hop kickout chain with maxloop > 0 (finds empty slot in 2 hops without losing victim)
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
 * @brief Test 3: TOPK.INCRBY multi-tier jump and ADD eviction + DeleteIndex.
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

  // 1. item_a += 300 (jumps directly to 16-bit tier)
  CommandReply r1;
  run_cmd(TopKCommand{CommandType::kIncrBy, {"item_a"}, {300}}, &r1);
  CHECK(r1.expelled.size() == 1 && !r1.expelled[0].has_value(), "no eviction on first insert");

  // 2. item_b += 50
  CommandReply r2;
  run_cmd(TopKCommand{CommandType::kIncrBy, {"item_b"}, {50}}, &r2);
  CHECK(r2.expelled.size() == 1 && !r2.expelled[0].has_value(), "no eviction on second insert");

  // 3. Verify Count
  CommandReply rc;
  run_cmd(TopKCommand{CommandType::kCount, {"item_a", "item_b"}, {}}, &rc);
  CHECK(rc.count_results.size() == 2 && rc.count_results[0] == 300 && rc.count_results[1] == 50,
        "Count mismatch after IncrBy");

  // 4. item_c += 120 expels item_b and calls DeleteIndex("item_b")
  const uint64_t deletes_before = kv.stats().delete_count;
  CommandReply r3;
  run_cmd(TopKCommand{CommandType::kIncrBy, {"item_c"}, {120}}, &r3);
  CHECK(r3.expelled.size() == 1 && r3.expelled[0].has_value() && *r3.expelled[0] == "item_b",
        "item_b must be expelled by item_c");
  CHECK(kv.stats().delete_count == deletes_before + 1,
        "eviction under UseIndex=true must trigger 1 DeleteIndex");

  // 5. Verify secondary index consistency via Query
  CommandReply rq;
  run_cmd(TopKCommand{CommandType::kQuery, {"item_a", "item_b", "item_c"}, {}}, &rq);
  CHECK(rq.query_results == (std::vector<bool>{true, false, true}),
        "Query results mismatch after eviction");
}

/**
 * @brief Test 4: Algorithm 4 false-positive filtering (QUERY returns true; LIST filters up to floor(epsilon * k)).
 */
void TestAlgorithm4FalseTopKFilter() {
  // Find 3 items sharing the same 8-bit fp: 1 real heavy hitter + 2 colliding false positives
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

  // Seed 3 slots directly for Algorithm 4 test:
  // - real_heavy:  f_now=500, f_start=1   (growth=499 >= delta=10, kept)
  // - collide_0:   f_now=400, f_start=398 (fp collision & growth=2 < 10, filtered #1)
  // - collide_1:   f_now=350, f_start=350 (fp collision & growth=0 < 10, kept due to max_filter=1 cap)
  {
    Store store(&kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
    CHECK(store.WriteSlot(0, EncodeSlot(CCSlot{real_heavy, 500, 1})).ok(), "write slot 0");
    CHECK(store.WriteSlot(1, EncodeSlot(CCSlot{colliding_items[0], 400, 398})).ok(), "write slot 1");
    CHECK(store.WriteSlot(2, EncodeSlot(CCSlot{colliding_items[1], 350, 350})).ok(), "write slot 2");
    auto batch = kv.NewBatch();
    CHECK(store.FlushTo(batch).ok() && kv.Write(batch).ok(), "commit algo4 slots");
  }

  // QUERY checks Heap only and must return true for collide_0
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
 * @brief Test 5: M1-M9 zero-side-effect check and KVStats table on 100K Zipf stream.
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
  params.w = 4096;  // 64 KiB budget tier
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
  // Expected: prefetch 2 bucket pages (1 MultiGet, 2 keys) + 1 Get for Heap-Blob;
  // write 1 dirty bucket page + 1 Heap-Blob = 2 Puts, 0 Deletes.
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
 * @brief Test CA-5.1: round-trip codec tests for 16b / 16b-narrow / 12b4 / 16b4 / 16b4-24 (empty, max, clamping, seeded random).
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
        if ((rng.NextU64() & 3ULL) == 0ULL) continue;  // 25% chance empty slot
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

    // Clamping and empty-slot zeroing check
    CCBucket clamp_b;
    clamp_b.entries[0] = CCEntry{0U, 123U};      // fp=0 empty slot must decode as 0
    clamp_b.entries[1] = CCEntry{10U, 500U};     // clamped to 255
    clamp_b.entries[2] = CCEntry{20U, 70000U};   // clamped to 65535
    clamp_b.entries[3] = CCEntry{30U, kU32Max};
    EncodeBucket16b4(clamp_b, raw);
    CHECK(raw[8] == 0, "16b4 empty slot count byte must be 0");
    raw[8] = 0x7FU;  // Corrupt empty-slot count byte to verify decoder fp==0 -> count=0 guard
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

    // Clamping and empty-slot zeroing check
    CCBucket clamp_b;
    clamp_b.entries[0] = CCEntry{0U, 123U};         // fp=0 empty slot must decode as 0
    clamp_b.entries[1] = CCEntry{10U, 500U};        // clamped to 255
    clamp_b.entries[2] = CCEntry{20U, 20000000U};   // clamped to 16777215
    clamp_b.entries[3] = CCEntry{30U, kU32Max};     // clamped to 16777215
    EncodeBucket16b4_24(clamp_b, raw);
    CHECK(raw[8] == 0, "16b4-24 empty slot count byte must be 0");
    raw[8] = 0x7FU;  // Corrupt empty-slot count byte to verify decoder fp==0 -> count=0 guard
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
 * @brief Test CA-5.2: low-tier hot-item protection (16b single low-tier slot vs 12b4/16b4/16b4-24 dual low-tier slots).
 */
void TestLowestTierHotItemProtection() {
  // 1a. 16b (single low-tier slot entry[0], max 65535): when both buckets full and hot alt bucket empty,
  //     new item evicts hot item from pick bucket and Kickout relocates it to empty alt bucket.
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

    // Pick new_item whose alt bucket does not collide with hot item alt bucket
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
      full_pick.entries[0] = CCEntry{fp_hot, 50000U};  // Hot item in sole low-tier slot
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

    // Setup complete (both candidate buckets full)

    // Execute Add
    {
      using Store = TopKStore<KvrocksKV, BucketPageLayout, HeapBlobLayout, false>;
      Store store(&kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
      CuckooCounter<Store> cc(&store, params, &rng);
      std::optional<std::string> expelled;
      CHECK(cc.Add(new_item, &expelled).ok(), "16b Add intruder");
      auto batch = kv.NewBatch();
      CHECK(store.FlushTo(batch).ok() && kv.Write(batch).ok(), "commit 16b Add");
    }


    // Verify results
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

  // 1b. 16b hot-item degradation: alt bucket also full with count 100 -> maxloop=0 Kickout clamps to min(50000, 100)=100.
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
      full_hot_alt.entries[0] = CCEntry{fp_hi1, 100U};  // Alt bucket low-tier count 100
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

  // 2. 12b4 (dual low-tier slots entry[0]/entry[1], max 255): hot in entry[0](200), cold in entry[1](1)
  //    -> new item evicts cold entry[1] while hot entry[0] stays intact.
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
      full_pick.entries[0] = CCEntry{fp_hot, 200U};  // Low-tier hot item
      full_pick.entries[1] = CCEntry{fp_cold, 1U};   // Low-tier cold item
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

  // 3. 16b4 & 16b4-24 (dual low-tier slots entry[0]/entry[1], max 255): hot in entry[0](200), cold in entry[1](1)
  //    -> new cold item evicts entry[1] and preserves entry[0].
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
 * @brief Test: 16b4 single 32-bit slot cross-bucket overflow (two hot items in same bucket exceeding 65,535).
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

  // Find two items with distinct fingerprints mapping to the same primary bucket A1[b1]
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

  // 1. item_a crosses 65,535 first -> occupies A1[b1].entries[3] (sole 32-bit slot)
  {
    Store store(&kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
    CuckooCounter<Store> cc(&store, params, &rng);
    std::optional<std::string> expelled;
    CHECK(cc.IncrBy(item_a, 70000U, &expelled).ok(), "IncrBy item_a 70000");
    auto batch = kv.NewBatch();
    CHECK(store.FlushTo(batch).ok() && kv.Write(batch).ok(), "commit item_a");
  }

  // 2. item_b reaches 65,535 in entries[2] (16-bit), then +1 triggers KickOverflow to A2[b2_b]
  {
    Store store(&kv, geo, BucketPageLayout{512}, HeapBlobLayout{});
    CuckooCounter<Store> cc(&store, params, &rng);
    std::optional<std::string> expelled;
    CHECK(cc.IncrBy(item_b, 65535U, &expelled).ok(), "IncrBy item_b 65535");
    CHECK(cc.IncrBy(item_b, 1U, &expelled).ok(), "IncrBy item_b +1 to trigger KickOverflow");
    auto batch = kv.NewBatch();
    CHECK(store.FlushTo(batch).ok() && kv.Write(batch).ok(), "commit item_b overflow");
  }

  // 3. Verify A1[b1] keeps item_a with entries[2] cleared, A2[b2_b].entries[3] holds item_b(65536), and Count matches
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
