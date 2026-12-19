#ifndef KOMORI_SEARCH_PV_MEMO_LINE_HPP_
#define KOMORI_SEARCH_PV_MEMO_LINE_HPP_

#include <cstdint>
#include <optional>
#include <vector>

#include "komori/common/defer.hpp"
#include "komori/search/pv/memo_exact_solver.hpp"
#include "komori/shogi/moves.hpp"
#include "komori/shogi/node.hpp"
#include "komori/shogi/typedefs.hpp"

namespace komori::search::memo_exact {

namespace detail {
/// 返却則で値 `v` の玉方 AND `n` の、L が `v` で無駄合でない応手。読み切れなければ MOVE_NONE。
/// `n` は呼び出し側が `AddBaseBloom` で経路へ足しておく。
inline Move RetSqLongestReply(ExactSolver& solver, Node& n, int v) {
  const std::uint64_t c0 = solver.Cutoffs();
  const auto moves = LegalMovesOrdered(n);
  // 合以外の応手は無駄合にならないので、L == v なら値を求めずに選べる。
  for (const Move m : moves) {
    if (is_drop(m) && IsInterposition(n, m)) {
      continue;
    }
    const auto scope = n.DoMoveScoped(m);
    const bool shorter = solver.Within(n, v - 3).ok;
    if (solver.Exhausted() || solver.Cutoffs() != c0) {
      return MOVE_NONE;
    }
    if (!shorter) {
      return m;
    }
  }
  int min_anc = kNoAncDep;
  Bloom bl;
  std::vector<ExactSolver::RetResp> rs;
  if (!solver.CollectReturnValues(n, moves, v, v + 2, v + 2, 0, min_anc, bl, rs) || solver.Cutoffs() != c0) {
    return MOVE_NONE;
  }
  ExactSolver::ReturnRuleValue(rs);
  for (const auto& x : rs) {
    if (!x.futile && x.L == v) {
      return x.move;
    }
  }
  return MOVE_NONE;
}
}  // namespace detail

/**
 * 返却則で `len` 手の詰みを読み切った `solver` から、攻方 OR `n` の `len` 手の手順を取り出す。攻方は `rem` 手以内に
 * 詰む手、玉方は無駄合でない L == `rem` の応手を選ぶ。局面ごとに読みの上限を `step_budget` へ戻す。
 * 読み切れないか入れ子を打ち切った局面があれば nullopt。手順の検査は呼び出し側が行う。
 */
inline std::optional<MovesFromRoot> ExtractRetSqShortestLine(ExactSolver& solver,
                                                             Node& n,
                                                             int len,
                                                             std::uint64_t step_budget) {
  if (n.GetNodeType() != NodeType::kOrNode || solver.Cutoffs() != 0) {
    return std::nullopt;
  }
  MovesFromRoot line;
  std::size_t played = 0;
  const auto undo = Defer([&] {
    for (; played > 0; --played) {
      n.UndoMove();
    }
  });
  for (int rem = len; rem > 0; --rem) {
    solver.ResetBudget(step_budget, ExactSolver::Clock::time_point::max());
    Move move = MOVE_NONE;
    if (n.GetNodeType() == NodeType::kOrNode) {
      const auto r = solver.Within(n, rem);
      move = r.ok && !solver.Exhausted() ? r.best : MOVE_NONE;
    } else {
      solver.AddBaseBloom(n.BoardKey());
      move = detail::RetSqLongestReply(solver, n, rem);
    }
    if (move == MOVE_NONE || solver.Cutoffs() != 0) {
      return std::nullopt;
    }
    solver.AddBaseBloom(n.BoardKey());
    n.DoMove(move);
    ++played;
    line.Push(move);
  }
  return line;
}

}  // namespace komori::search::memo_exact

#endif  // KOMORI_SEARCH_PV_MEMO_LINE_HPP_
