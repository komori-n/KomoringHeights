#ifndef KOMORI_SEARCH_EXPANSION_EDGE_COST_HPP_
#define KOMORI_SEARCH_EXPANSION_EDGE_COST_HPP_

#include <algorithm>
#include <cstdint>
#include <limits>

#include "komori/search/expansion/initial_estimation.hpp"
#include "komori/shogi/typedefs.hpp"

namespace komori::search {
namespace detail {
/// 今のスレッドの探索(深さ 0 の展開から)で決着した王手の数。辺のコストの重みを決める。
struct SettledCheckCounts {
  std::uint32_t proven{};
  std::uint32_t disproven{};
  /// 展開ごとに求めず、王手が決着したときだけ求め直す。
  PnDn edge_cost_weight{};
};
inline thread_local SettledCheckCounts tl_settled_checks;
/// 辺のコストは詰みの本探索だけで使う。手順構築の探索で使うと、返す手順がメモ定義より長くなる問題が出る。
inline thread_local bool tl_edge_cost_enabled = false;

inline constexpr std::uint64_t kEdgeCostWeight = 4;       // 1/8 単位
inline constexpr std::uint64_t kEdgeCostRatioLow = 250;   // 詰みの割合(1/1000)がこれ以下なら重み 0
inline constexpr std::uint64_t kEdgeCostRatioHigh = 450;  // これ以上なら重み kEdgeCostWeight
// 決着が少ない間の割合は、10% の詰みを 32 個見たものとして均す。
inline constexpr std::uint64_t kEdgeCostPriorCount = 32;
inline constexpr std::uint64_t kEdgeCostPriorPermille = 100;

/// 詰みの割合が高い探索(解が多い問題)ほど、王手の経験則を読んだ後の値にも強く残す。
inline PnDn EdgeCostWeight(const SettledCheckCounts& counts) {
  const std::uint64_t settled = std::uint64_t{counts.proven} + counts.disproven;
  const std::uint64_t ratio = (std::uint64_t{counts.proven} * 1000 + kEdgeCostPriorCount * kEdgeCostPriorPermille) /
                              (settled + kEdgeCostPriorCount);
  if (ratio <= kEdgeCostRatioLow) {
    return 0;
  }
  if (ratio >= kEdgeCostRatioHigh) {
    return kEdgeCostWeight;
  }
  return kEdgeCostWeight * (ratio - kEdgeCostRatioLow) / (kEdgeCostRatioHigh - kEdgeCostRatioLow);
}

inline void ResetSettledChecks() {
  tl_settled_checks = {};
  tl_settled_checks.edge_cost_weight = EdgeCostWeight(tl_settled_checks);
}

inline void RecordSettledCheck(bool proven) {
  auto& counts = tl_settled_checks;
  ++(proven ? counts.proven : counts.disproven);
  counts.edge_cost_weight = EdgeCostWeight(counts);
}

/// 王手の経験則 `check_pn`(`CheckHeuristic::pn`)に重みを掛けた辺のコスト。
/// `or_pn_base` の 1 単位からのずれ(既定は 0、乱数を加えたスレッドでは ±kPnDnStep)も経験則の側に数える。
inline PnDn CheckEdgeCost(PnDn check_pn, PnDn weight) {
  const PnDn excess = tl_dfpn_plus_parameters.or_pn_base + check_pn;
  return excess > kPnDnUnit ? (excess - kPnDnUnit) * weight / 8 : 0;
}

/// 展開ごとの子の辺のコスト。既定の初期値では 10 以下なので、`SearchCore` の大きさを抑えるため 16 bit に飽和させる。
using EdgeCostValue = std::uint16_t;
inline EdgeCostValue SaturateEdgeCost(PnDn edge_cost) {
  return static_cast<EdgeCostValue>(std::min<PnDn>(edge_cost, std::numeric_limits<EdgeCostValue>::max()));
}
}  // namespace detail

/// 生存中に作る今のスレッドの展開で、王手の辺のコストを使う。詰みの本探索の入口で作る。
class EdgeCostScope {
 public:
  EdgeCostScope() : previous_{detail::tl_edge_cost_enabled} { detail::tl_edge_cost_enabled = true; }
  EdgeCostScope(const EdgeCostScope&) = delete;
  EdgeCostScope& operator=(const EdgeCostScope&) = delete;
  EdgeCostScope(EdgeCostScope&&) = delete;
  EdgeCostScope& operator=(EdgeCostScope&&) = delete;
  ~EdgeCostScope() { detail::tl_edge_cost_enabled = previous_; }

 private:
  bool previous_;
};
}  // namespace komori::search

#endif  // KOMORI_SEARCH_EXPANSION_EDGE_COST_HPP_
