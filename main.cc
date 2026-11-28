/**
 * @file main.cc
 * @brief TopK 模拟器 MVP 入口：显式实例化 CC（M1–M11）与 HK（C0 + H1–H11）全部编译期组合。
 *
 * 当前为骨架验证入口，用于确保全部 concept 约束、模板实例化与正交矩阵在 C++20 下无告警通过。
 * 后续将接入外部负载文件、kvrocks.conf 路径与结果导出逻辑。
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
 * @brief 实例化并运行 CC 前置校准与 11 组正式实验矩阵（M1–M11，含 Heap-Fixed）。
 * @param trace 所有组合共用的输入命令流。
 * @param seed 固定随机种子。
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
 * @brief 实例化并运行 HK C0 校准组与 11 组正式实验矩阵（H1–H11，含 Heap-Fixed）。
 * @param trace 所有组合共用的输入命令流（与 CC 共用，满足 R9）。
 * @param seed 固定随机种子。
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
