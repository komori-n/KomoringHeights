#ifndef KOMORI_SEARCH_EXPANSION_INITIAL_ESTIMATION_HPP_
#define KOMORI_SEARCH_EXPANSION_INITIAL_ESTIMATION_HPP_

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <utility>

#include "komori/shogi/node.hpp"
#include "komori/shogi/typedefs.hpp"

// スレッドごとの推定表は初期化後に更新し、探索式の調整値は式の近傍に保持する。
// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,cppcoreguidelines-avoid-non-const-global-variables)
namespace komori::search {
namespace detail {
inline constexpr int kEvaluateRoughlyPromotionPenalty = 1000;
inline constexpr int kEvaluateRoughlyDistanceWeight = 20;
inline constexpr int kEvaluateRoughlyMaxDistance = FILE_NB - 1;
inline constexpr int kEvaluateRoughlyMaxScoreIncrease =
    kEvaluateRoughlyPromotionPenalty + kEvaluateRoughlyMaxDistance * kEvaluateRoughlyDistanceWeight;
inline constexpr int kEvaluateRoughlyMinPtValue =
    std::numeric_limits<int>::min() + kEvaluateRoughlyMaxScoreIncrease + 1;
inline constexpr int kEvaluateRoughlyMaxPtValue = std::numeric_limits<int>::max();

/// 最適値（シングルスレッド版のパラメータ）
inline constexpr std::array<int, 16> kDefaultPtValues = {
    {0, 0, 30, 0, 194, 256, 69, 154, 99, 153, 55, 163, 35, 169, 97, 123}};

/// スレッドごとに乱数を加えるため `thread_local` にしている。
thread_local inline std::array<int, 16> tl_pt_values = kDefaultPtValues;

struct DfpnPlusParameters {
  PnDn or_pn_base = kPnDnUnit;
  PnDn or_dn_base = kPnDnUnit;
  PnDn or_defense = kPnDnUnit / 2;
  PnDn or_support = kPnDnUnit;
  PnDn or_capture_gold_silver = kPnDnUnit;
  PnDn or_capture_others = kPnDnUnit;
  PnDn or_others = 2 * kPnDnUnit;
  /// 玉方の利きが2以上で攻方の利きと同数の升への王手。詰み率が高いので `or_others` より前へ出す。
  PnDn or_contested_others = 3 * kPnDnStep / 2;

  PnDn and_capture_pn = 2 * kPnDnUnit;
  PnDn and_capture_dn = kPnDnUnit;
  PnDn and_king_pn = kPnDnUnit;
  PnDn and_king_dn = 3 * kPnDnUnit / 2;
  PnDn and_good_pn = 2 * kPnDnUnit;
  PnDn and_good_dn = kPnDnUnit;
  PnDn and_bad_pn = kPnDnUnit;
  PnDn and_bad_dn = 2 * kPnDnUnit;
};

inline constexpr DfpnPlusParameters kDefaultDfpnPlusParameters{};
/// スレッドごとに乱数を加えるため `thread_local` にしている。
thread_local inline DfpnPlusParameters tl_dfpn_plus_parameters = kDefaultDfpnPlusParameters;

/// `dist(king_sq, to) * kEvaluateRoughlyDistanceWeight` の表。玉が無いとき `king_sq` は `SQ_NB` になる。
inline constexpr auto kEvaluateRoughlyDistanceTerms = [] {
  std::array<std::array<int, SQ_NB>, SQ_NB_PLUS1> terms{};
  for (int king_sq = SQ_ZERO; king_sq < SQ_NB_PLUS1; ++king_sq) {
    for (int to = SQ_ZERO; to < SQ_NB; ++to) {
      // `dist()` と同じ値。`std::abs` は constexpr でないので差を自前で正にする。
      const int file_diff = SquareToFile[king_sq] - SquareToFile[to];
      const int rank_diff = SquareToRank[king_sq] - SquareToRank[to];
      const int distance = std::max(file_diff < 0 ? -file_diff : file_diff, rank_diff < 0 ? -rank_diff : rank_diff);
      terms[king_sq][to] = distance * kEvaluateRoughlyDistanceWeight;
    }
  }
  return terms;
}();
}  // namespace detail

namespace detail {
using AttackCounts = std::array<int, COLOR_NB>;

inline AttackCounts CountAttackers(const Position& position, Square to) {
  const auto attackers = position.attackers_to(to);
  return {(attackers & position.pieces(BLACK)).pop_count(), (attackers & position.pieces(WHITE)).pop_count()};
}

/// 同じ親局面内の移動先ごとに先手・後手の利き数を再利用する。
class InitialAttackCache {
 public:
  explicit InitialAttackCache(const Position& position) : position_{position} {}

  AttackCounts Get([[maybe_unused]] const Position& position, Square to) {
    assert(&position == &position_);
    assert(SQ_ZERO <= to && to < SQ_NB);
    if (square_ != to) {
      const auto index = static_cast<unsigned>(to);
      const auto mask = std::uint64_t{1} << (index & 63);
      auto& valid = valid_[index >> 6];
      if ((valid & mask) == 0) {
        by_square_[index] = CountAttackers(position_, to);
        valid |= mask;
      }
      counts_ = by_square_[index];
      square_ = to;
    }
    return counts_;
  }

 private:
  const Position& position_;
  Square square_{SQ_NB};
  AttackCounts counts_{};
  // 利き数は初期化せず、有効bitを確認してから読む。
  static_assert(SQ_NB <= 128);
  std::array<AttackCounts, SQ_NB> by_square_;
  std::uint64_t valid_[2]{};
};

inline AttackCounts InitialAttackCounts(const Position& position, Square to, InitialAttackCache* cache) {
  return cache != nullptr ? cache->Get(position, to) : CountAttackers(position, to);
}

/// 王手 1 手ごとの経験則で、初期 pn・dn の基礎値(`or_pn_base`・`or_dn_base`)へ足す量。
/// pn 側は読んだ後も辺のコスト(`edge_cost.hpp`)として残す。
struct CheckHeuristic {
  PnDn pn;
  PnDn dn;
};

FORCE_INLINE CheckHeuristic OrCheckHeuristic(const Position& n, Move move, InitialAttackCache* cache) {
  const auto& params = tl_dfpn_plus_parameters;
  CheckHeuristic heuristic{0, 0};

  const Color us = n.side_to_move();
  const Color them = ~us;
  const Square to = to_sq(move);
  const bool drop = is_drop(move);
  const auto counts = InitialAttackCounts(n, to, cache);
  const auto attack_support = counts[us];
  const auto defense_support = counts[them];

  if (defense_support >= 2) {
    // たくさん受け駒が利いている場合は後回し
    heuristic.pn += params.or_defense;
  }

  if (attack_support + (drop ? 1 : 0) > defense_support) {
    // 攻め駒がたくさんあるときは探索を優先する
    heuristic.dn += params.or_support;
  } else if (auto captured_pc = n.piece_on(to); captured_pc != NO_PIECE) {
    const auto captured_pr = raw_type_of(captured_pc);
    if (captured_pr == GOLD || captured_pr == SILVER) {
      heuristic.dn += params.or_capture_gold_silver;
    } else {
      heuristic.pn += params.or_capture_others;
    }
  } else if (defense_support >= 2 && attack_support + (drop ? 1 : 0) == defense_support) {
    heuristic.pn += params.or_contested_others;
  } else {
    heuristic.pn += params.or_others;
  }

  return heuristic;
}

FORCE_INLINE std::pair<PnDn, PnDn> OrInitialPnDn(const CheckHeuristic& heuristic) {
  const auto& params = tl_dfpn_plus_parameters;
  return {params.or_pn_base + heuristic.pn, params.or_dn_base + heuristic.dn};
}

FORCE_INLINE std::pair<PnDn, PnDn> InitialPnDnPlusOrNode(const Position& n, Move move, InitialAttackCache* cache) {
  return OrInitialPnDn(OrCheckHeuristic(n, move, cache));
}

inline std::pair<PnDn, PnDn> InitialPnDnPlusAndNode(const Position& n, Move move, InitialAttackCache* cache) {
  const auto& params = tl_dfpn_plus_parameters;
  const Square to = to_sq(move);
  const bool drop = is_drop(move);

  if (n.piece_on(to) != NO_PIECE) {
    // コマを取る手は探索を優先する
    return {params.and_capture_pn, params.and_capture_dn};
  }

  const Color us = n.side_to_move();
  if (!drop && from_sq(move) == n.king_square(us)) {
    // 玉を動かす手はそこそこ価値が高い
    return {params.and_king_pn, params.and_king_dn};
  }

  const Color them = ~us;
  const auto counts = InitialAttackCounts(n, to, cache);
  const auto attack_support = counts[them];
  const auto defense_support = counts[us];

  if (attack_support < defense_support + (drop ? 1 : 0)) {
    return {params.and_good_pn, params.and_good_dn};
  }
  return {params.and_bad_pn, params.and_bad_dn};
}
}  // namespace detail

/// 評価関数の設計は GPS 将棋を参考にした。
/// https://gps.tanaka.ecc.u-tokyo.ac.jp/cgi-bin/viewvc.cgi/trunk/osl/std/osl/checkmate/libertyEstimator.h?view=markup
// 展開の子ごとに呼ばれ、関数の出入りの命令が本体の 2 割を超えるので inline にする。
FORCE_INLINE std::pair<PnDn, PnDn> InitialPnDn(const Node& n, Move move, detail::InitialAttackCache* cache = nullptr) {
  if (n.GetNodeType() == NodeType::kOrNode) {
    return detail::InitialPnDnPlusOrNode(n.Pos(), move, cache);
  }
  return detail::InitialPnDnPlusAndNode(n.Pos(), move, cache);
}

/// 返却する関数オブジェクトは `n` を参照するため、寿命は `n` を超えないこと。
inline auto MakeInitialEvaluationFunc(const Node& n, Move move, detail::InitialAttackCache* cache = nullptr) {
  return [&n, move, cache]() { return InitialPnDn(n, move, cache); };
}

/// 値が小さいほど良い手を表し、MovePicker の指し手オーダリングに使う。
inline int EvaluateRoughly(Color us, Square king_sq, Move move) {
  const auto& pt_values = detail::tl_pt_values;
  auto to = to_sq(move);
  const bool drop = is_drop(move);

  int value = 0;

  if (!drop && !is_promote(move)) {
    auto from = from_sq(move);
    auto before_pt = type_of(Piece(move >> 16));
    if ((before_pt == PAWN || before_pt == BISHOP || before_pt == ROOK) &&
        (enemy_field(us).test(from) || enemy_field(us).test(to))) {
      value += detail::kEvaluateRoughlyPromotionPenalty;
      // 歩、角、飛車を成らないのは大きく減点する（打ち歩詰めの時以外は考える必要ない）
    }
  }

  auto after_pt = type_of(Piece(move >> 16));
  // after_pt は PieceType の有効範囲にあり、探索ホットパスに std::array::at() を追加しない。
  value -= pt_values[after_pt];  // NOLINT(cppcoreguidelines-pro-bounds-constant-array-index)
  // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index)
  value += detail::kEvaluateRoughlyDistanceTerms[king_sq][to];

  return value;
}
}  // namespace komori::search
// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,cppcoreguidelines-avoid-non-const-global-variables)

#endif  // KOMORI_SEARCH_EXPANSION_INITIAL_ESTIMATION_HPP_
