#ifndef KOMORI_SEARCH_PV_BUDGET_PROOF_LIMITS_HPP_
#define KOMORI_SEARCH_PV_BUDGET_PROOF_LIMITS_HPP_

#include <algorithm>
#include <cstdint>

#include "komori/search/pv/budget/work_budget.hpp"

/// 手順構築と返却則の読みの上限のうち、根の証明の手数と重さで選ぶもの。
namespace komori::search {

/// 根の証明の手数と、証明までに探索した node 数。
struct RootProofSize {
  int plies{0};
  std::uint64_t nodes{0};
};

/// この手数以上の証明では、根の返却則の読みも構築中の読みもほぼ尽きる。
inline constexpr int kLongProofMinPlies = 100;

/// 証明までにこの node 数以上を探索した問題は重い。
inline constexpr std::uint64_t kHeavyProofNodes = 32'000'000;

/// 根の返却則の df-pn の読みの上限。最初の証明の直後と、短い証明の探索の後の 2 回に分けて読む。
struct RootDfpnReads {
  std::uint64_t first;
  std::uint64_t second;
};
/// 1 回目で決まれば、短い証明の探索も省ける。決まらない問題は難しいので、2 回目は多く読む。
/// 証明が重い問題は、多く読んでも決まらず、1 読みも遅いので、1 回目だけを短く読む。
constexpr RootDfpnReads RootDfpnReadLimits(const RootProofSize& proof) {
  return proof.nodes < kHeavyProofNodes ? RootDfpnReads{3 * kPvStageLimit, 5 * kPvStageLimit}
                                        : RootDfpnReads{kPvStageLimit, 0};
}

/// 根の返却則の読みが、手数を 2 手伸ばすと約 3 倍以上に増えるか。`last` は最後に答えの出た手数の読み、`shorter` は
/// それより短い手数の読みの合計。増えるなら、短い手数の問いは次の問いに比べて軽く、下から順に決めても無駄が少ない。
constexpr bool RootReadsGrowFast(std::uint64_t last, std::uint64_t shorter) {
  return last > 2 * shorter;
}

/// 2 回目の読みが短い手数の問いで尽きた後に、長い手数から問う読みの上限。図巧と無双で証明より短い詰みを示せる根は、
/// 8 万読みまでに示す。ほかの根は 500 万読みでも示せない。
inline constexpr std::uint64_t kRootLongestFirstReads = 250'000;

/// 構築中の返却則の読みの上限を割る数。重い証明の問題で割った例は少ないので、割るのは軽い問題に限る。
constexpr std::uint64_t ConstructionReadDivisor(const RootProofSize& proof) {
  return proof.plies >= kLongProofMinPlies && proof.nodes < kHeavyProofNodes ? 8 : 1;
}

/// 手数の上限つき探索で、手数の下界を覚える表(`tt::LengthBoundTable`)を使うか。長い証明では使うと構築が遅くなる。
constexpr bool UsesLengthBounds(int proof_plies) {
  return proof_plies < kLongProofMinPlies;
}

/// 短い証明の探索で、1 回に使う node 数の上限。`left` は全体の残り、`found` は見つけた回の合計、`floor_may_reach` は、
/// 返却則の下界が探す手数へ届きうるか。見つかる回はそれまでの 10 倍ほどまでの node 数で終わり、見つからない回は上限まで
/// 読むので、見つけた分に比例させる。
constexpr std::uint64_t ShorterProofRoundLimit(std::uint64_t left, std::uint64_t found, bool floor_may_reach) {
  constexpr std::uint64_t kGrowth = 16;
  // 下界が届く手数の証明は、最短と分かるので多く読む。最初の証明が軽くても、この証明は高いことがある
  // (mate11-02#59466 の 11 手は約 310 万 node)。
  const std::uint64_t min_nodes = floor_may_reach ? 4'000'000 : 1'000'000;
  return std::min(left, std::max(min_nodes, kGrowth * found));
}

/// 構築の根の読み直しの上限。根の最初の読みが決まらずに終わった問題では、読み直しも早く決まらなければほぼ尽きる。
constexpr std::uint64_t RootRereadLimit(bool first_read_undecided) {
  return first_read_undecided ? 250'000 : 2 * kPvStageLimit;
}

}  // namespace komori::search

#endif  // KOMORI_SEARCH_PV_BUDGET_PROOF_LIMITS_HPP_
