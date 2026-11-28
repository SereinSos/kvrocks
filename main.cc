/**
 * @file main.cc
 * @brief TopK simulator MVP entry: explicitly instantiates all compile-time combinations for CC (M1-M11) and HK (C0 + H1-H11).
 *
 * Skeleton verification entry ensuring all concept constraints, template instantiations,
 * and orthogonal layout matrices compile cleanly under C++20 without warnings.
 */
#include <iostream>
#include <vector>

#include "cc/cc_metadata.h"
#include "cc/cf_calibration.h"
#include "cc/cuckoo_counter.h"
#include "common/layouts.h"
#include "common/trace_runner.h"
#include "hk/heavy_keeper.h"
#include "hk/hk_calibration.h"
#include "hk/hk_metadata.h"

namespace {

using namespace topk_sim;

/**
 * @brief Instantiate and run CC pre-calibration plus 11 formal experiment layouts (M1-M11, including Heap-Fixed).
 * @param trace Shared input command stream across all combinations.
 * @param seed Fixed random seed.
 */
void InstantiateCCMatrix(const Trace &trace, uint64_t seed) {
  CCParams params;
  const Geometry geo = params.ToGeometry();

  CFCalibrationReport cal;
  (void)RunCuckooFilterCalibration(seed, &cal);

  std::vector<ExperimentResult> results;
  results.reserve(11);

  // M1–M3: Bucket-Page{512}
  results.push_back(RunOne<CuckooCounter, BucketPageLayout, HeapBlobLayout, false>(
      "M1", trace, geo, params, BucketPageLayout{512}, HeapBlobLayout{}, seed));
  results.push_back(RunOne<CuckooCounter, BucketPageLayout, HeapSlotLayout, false>(
      "M2", trace, geo, params, BucketPageLayout{512}, HeapSlotLayout{}, seed));
  results.push_back(RunOne<CuckooCounter, BucketPageLayout, HeapSlotLayout, true>(
      "M3", trace, geo, params, BucketPageLayout{512}, HeapSlotLayout{}, seed));

  // M4–M6: Bucket-Page{2048}
  results.push_back(RunOne<CuckooCounter, BucketPageLayout, HeapBlobLayout, false>(
      "M4", trace, geo, params, BucketPageLayout{2048}, HeapBlobLayout{}, seed));
  results.push_back(RunOne<CuckooCounter, BucketPageLayout, HeapSlotLayout, false>(
      "M5", trace, geo, params, BucketPageLayout{2048}, HeapSlotLayout{}, seed));
  results.push_back(RunOne<CuckooCounter, BucketPageLayout, HeapSlotLayout, true>(
      "M6", trace, geo, params, BucketPageLayout{2048}, HeapSlotLayout{}, seed));

  // M7–M9: Bucket-Blob
  results.push_back(RunOne<CuckooCounter, BucketBlobLayout, HeapBlobLayout, false>(
      "M7", trace, geo, params, BucketBlobLayout{}, HeapBlobLayout{}, seed));
  results.push_back(RunOne<CuckooCounter, BucketBlobLayout, HeapSlotLayout, false>(
      "M8", trace, geo, params, BucketBlobLayout{}, HeapSlotLayout{}, seed));
  results.push_back(RunOne<CuckooCounter, BucketBlobLayout, HeapSlotLayout, true>(
      "M9", trace, geo, params, BucketBlobLayout{}, HeapSlotLayout{}, seed));

  // M10–M11: Bucket-Page{512/2048} + Heap-Fixed
  results.push_back(RunOne<CuckooCounter, BucketPageLayout, HeapFixedLayout, false>(
      "M10", trace, geo, params, BucketPageLayout{512}, HeapFixedLayout{8}, seed));
  results.push_back(RunOne<CuckooCounter, BucketPageLayout, HeapFixedLayout, false>(
      "M11", trace, geo, params, BucketPageLayout{2048}, HeapFixedLayout{8}, seed));

  std::cout << "CC matrix instantiated: " << results.size() << " cases (stub)\n";
}

/**
 * @brief Instantiate and run HK C0 calibration plus 11 formal experiment layouts (H1-H11, including Heap-Fixed).
 * @param trace Shared input command stream (shared with CC for fair comparison).
 * @param seed Fixed random seed.
 */
void InstantiateHKMatrix(const Trace &trace, uint64_t seed) {
  HKParams params;
  const Geometry geo = params.ToGeometry();

  HKCalibrationReport cal;
  (void)RunPr3242Calibration(trace, params, seed, &cal);

  std::vector<ExperimentResult> results;
  results.reserve(11);

  // H1–H3: Bucket-Page{512}
  results.push_back(RunOne<HeavyKeeper, BucketPageLayout, HeapBlobLayout, false>(
      "H1", trace, geo, params, BucketPageLayout{512}, HeapBlobLayout{}, seed));
  results.push_back(RunOne<HeavyKeeper, BucketPageLayout, HeapSlotLayout, false>(
      "H2", trace, geo, params, BucketPageLayout{512}, HeapSlotLayout{}, seed));
  results.push_back(RunOne<HeavyKeeper, BucketPageLayout, HeapSlotLayout, true>(
      "H3", trace, geo, params, BucketPageLayout{512}, HeapSlotLayout{}, seed));

  // H4–H6: Bucket-Page{2048}
  results.push_back(RunOne<HeavyKeeper, BucketPageLayout, HeapBlobLayout, false>(
      "H4", trace, geo, params, BucketPageLayout{2048}, HeapBlobLayout{}, seed));
  results.push_back(RunOne<HeavyKeeper, BucketPageLayout, HeapSlotLayout, false>(
      "H5", trace, geo, params, BucketPageLayout{2048}, HeapSlotLayout{}, seed));
  results.push_back(RunOne<HeavyKeeper, BucketPageLayout, HeapSlotLayout, true>(
      "H6", trace, geo, params, BucketPageLayout{2048}, HeapSlotLayout{}, seed));

  // H7–H9: Bucket-Blob
  results.push_back(RunOne<HeavyKeeper, BucketBlobLayout, HeapBlobLayout, false>(
      "H7", trace, geo, params, BucketBlobLayout{}, HeapBlobLayout{}, seed));
  results.push_back(RunOne<HeavyKeeper, BucketBlobLayout, HeapSlotLayout, false>(
      "H8", trace, geo, params, BucketBlobLayout{}, HeapSlotLayout{}, seed));
  results.push_back(RunOne<HeavyKeeper, BucketBlobLayout, HeapSlotLayout, true>(
      "H9", trace, geo, params, BucketBlobLayout{}, HeapSlotLayout{}, seed));

  // H10–H11: Bucket-Page{512/2048} + Heap-Fixed
  results.push_back(RunOne<HeavyKeeper, BucketPageLayout, HeapFixedLayout, false>(
      "H10", trace, geo, params, BucketPageLayout{512}, HeapFixedLayout{4}, seed));
  results.push_back(RunOne<HeavyKeeper, BucketPageLayout, HeapFixedLayout, false>(
      "H11", trace, geo, params, BucketPageLayout{2048}, HeapFixedLayout{4}, seed));

  std::cout << "HK matrix instantiated: 1 calibration + " << results.size() << " cases (stub)\n";
}

}  // namespace

int main() {
  Trace trace;
  trace.commands.push_back(TopKCommand{CommandType::kReserve, {}, {}});
  trace.commands.push_back(TopKCommand{CommandType::kAdd, {"item_1"}, {}});
  trace.commands.push_back(TopKCommand{CommandType::kQuery, {"item_1"}, {}});
  trace.commands.push_back(TopKCommand{CommandType::kList, {}, {}});

  constexpr uint64_t kSeed = 42;
  InstantiateCCMatrix(trace, kSeed);
  InstantiateHKMatrix(trace, kSeed);
  return 0;
}
