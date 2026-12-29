#ifndef KOMORI_SEARCH_PV_MEMO_LINE_HPP_
#define KOMORI_SEARCH_PV_MEMO_LINE_HPP_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <unordered_set>
#include <vector>

#include "komori/common/defer.hpp"
#include "komori/search/pv/memo_exact_return_rule.hpp"
#include "komori/search/pv/memo_exact_solver.hpp"
#include "komori/search/pv/retsq_dfpn.hpp"
#include "komori/shogi/hands.hpp"
#include "komori/shogi/move_picker.hpp"
#include "komori/shogi/moves.hpp"
#include "komori/shogi/node.hpp"
#include "komori/shogi/typedefs.hpp"

namespace komori::search::memo_exact {

/// `ExtractRetSqBoundLine` の読みの上限。
struct BoundLineLimits {
  std::uint64_t total{1'000'000};
  std::uint64_t question{100'000};  ///< 問い 1 つ
  std::uint64_t shorter{10'000};    ///< 手順の局面へ進むたびに、2 手以上短く詰むかを問う 1 つ
};

// 手順の取り出しは、返却則の問いに答える探索器(`ExactSolver` か `RetSqDfpn`)のどちらでも行える。
namespace detail {
/// 深さ優先の探索器には、手順の上の局面へ戻る詰みを答えないよう、手順の局面を伝える。df-pn の答えは経路に依らない。
inline auto LinePathScope(ExactSolver& solver) {
  return solver.BaseBloomScope();
}
inline void AddToLinePath(ExactSolver& solver, const Node& n) {
  solver.AddBaseBloom(n.BoardKey());
}
struct NoLinePath {};
inline NoLinePath LinePathScope(RetSqDfpn& /*solver*/) {
  return {};
}
inline void AddToLinePath(RetSqDfpn& /*solver*/, const Node& /*n*/) {}

/// 値が `v` の玉方の局面 `n` の応手 `moves` のうち、証明から v 手の応手と分かるもの。無ければ MOVE_NONE。
inline Move ProvenLongestReply(ExactSolver& /*solver*/, Node& /*n*/, const std::vector<Move>& /*moves*/, int /*v*/) {
  return MOVE_NONE;
}
inline Move ProvenLongestReply(RetSqDfpn& solver, Node& n, const std::vector<Move>& moves, int v) {
  return solver.ProvenLongestReply(n, moves, v);
}

/// 返却則で値 `v` の玉方 AND `n` の、L が `v` で無駄合でない応手を順に `visit` へ渡す。`visit` が true を返せば
/// そこで終えて true を返し、応手が尽きるか読み切れなければ false を返す。
/// `n` は呼び出し側が `AddToLinePath` で経路へ足しておく。
template <typename Solver, typename Visit>
bool VisitRetSqLongestReplies(Solver& solver, Node& n, int v, Visit&& visit) {
  const auto moves = LegalMovesOrdered(n);
  const Move proven = ProvenLongestReply(solver, n, moves, v);
  if (!solver.Settled()) {
    return false;
  }
  if (proven != MOVE_NONE && visit(proven)) {
    return true;
  }
  // 合以外の応手は無駄合にならないので、L == v なら値を求めずに選べる。
  bool has_drop = false;
  for (const Move m : moves) {
    if (m == proven) {
      continue;
    }
    if (search::detail::MayBeRedundantDrop(n, m)) {
      has_drop = true;
      continue;
    }
    bool shorter = false;
    {
      const auto scope = n.DoMoveScoped(m);
      shorter = solver.Within(n, v - 3).ok;
    }
    if (!solver.Settled()) {
      return false;
    }
    if (!shorter && visit(m)) {
      return true;
    }
  }
  if (!has_drop || !solver.Settled()) {
    return false;
  }
  std::vector<RetResp> rs;
  // 値が v なので L > v の応手はどれも無駄合で、L を v で打ち切っても印は変わらない。v + 2 まで証明すると、根の読みより
  // はるかに重いことがある(v6 unsound rank 4834)。
  if (!solver.CollectReturnValues(n, moves, v, rs)) {
    return false;
  }
  ReturnRuleValue(rs);
  return std::any_of(rs.begin(), rs.end(),
                     [&](const RetResp& x) { return x.drop && !x.futile && x.L == v && visit(x.move); });
}

/// 返却則の最短手順の木を深さ優先で調べ、詰め上がりで攻方の持駒が余らない手順を探す。
template <typename Solver>
class ZeroUnusedLineSearch {
 public:
  ZeroUnusedLineSearch(Solver& solver, Node& n) : solver_{solver}, n_{n}, start_{n.MovesFromStart().size()} {}

  /// 今の局面から `rem` 手で詰み、駒の余らない手順があれば true。
  bool Search(int rem) {
    // 攻方は 1 手に 1 枚しか持駒を減らせない。
    if (!solver_.Settled() || static_cast<int>(Count(n_.OrHand())) > (rem + 1) / 2 ||
        dead_ends_.count(n_.GetKey()) != 0) {
      return false;
    }
    const auto r = solver_.Within(n_, rem);
    if (!r.ok || !solver_.Settled()) {
      return false;
    }
    if (rem == 0) {
      for (std::size_t i = start_; i < n_.MovesFromStart().size(); ++i) {
        line_.Push(n_.MovesFromStart()[i]);
      }
      return true;
    }
    [[maybe_unused]] const auto path = LinePathScope(solver_);
    AddToLinePath(solver_, n_);
    // 左右対称な手の片側は根の手の一覧に無く、選ぶと手順を採れない。一覧と同じ MovePicker にある手だけを選ぶ。
    const MovePicker listed{n_};
    const auto visit = [&](Move m) {
      if (std::none_of(listed.begin(), listed.end(), [m](const ExtMove& x) { return x.move == m; })) {
        return false;
      }
      const auto scope = n_.DoMoveScoped(m);
      return Search(rem - 1);
    };
    bool found = false;
    if (n_.GetNodeType() == NodeType::kAndNode) {
      found = VisitRetSqLongestReplies(solver_, n_, rem, visit);
    } else {
      // 表にある手は読み直しが要らないので先に調べる。
      found = visit(r.best);
      if (!found) {
        const auto ordered = LegalMovesOrdered(n_);
        found = std::any_of(ordered.begin(), ordered.end(), [&](Move m) { return m != r.best && visit(m); });
      }
    }
    if (!found && solver_.Settled()) {
      dead_ends_.insert(n_.GetKey());
    }
    return found;
  }

  const MovesFromRoot& Line() const { return line_; }

 private:
  Solver& solver_;
  Node& n_;
  std::size_t start_;
  MovesFromRoot line_;
  std::unordered_set<Key> dead_ends_;
};

/// 最短手数の決まらない局面から、詰むと示した手数にちょうど届く手順を探す。
class BoundLineSearch {
 public:
  static constexpr int kNotShown = std::numeric_limits<int>::max();

  BoundLineSearch(RetSqDfpn& solver, Node& n, RetSqDfpn::Clock::time_point deadline, const BoundLineLimits& limits)
      : solver_{solver}, n_{n}, deadline_{deadline}, limits_{limits}, end_{solver.TotalReads() + limits.total} {}

  /// 今の局面が詰むと示した手数。`len` 手なら、その手順を `Line()` へ足す。`len` 手以内に詰むと示せなければ kNotShown。
  int Search(int len) {
    auto r = Ask(len - 2, limits_.shorter);
    const bool shortest = !r.ok && solver_.Settled();
    if (!r.ok) {
      r = Ask(len, limits_.question);
    }
    if (!r.ok || r.len < len || len == 0) {
      return r.ok ? r.len : kNotShown;
    }
    if (n_.GetNodeType() == NodeType::kAndNode) {
      return SearchReplies(len, shortest);
    }
    const int rest = SearchAfter(r.best, len - 1);
    return rest == kNotShown ? kNotShown : rest + 1;
  }

  const MovesFromRoot& Line() const { return line_; }

 private:
  RetSqDfpn::WithinResult Ask(int cap, std::uint64_t reads) {
    const auto limit = std::min(solver_.TotalReads() + reads, end_);
    solver_.ResetBudget(limit - std::min(limit, solver_.TotalReads()), deadline_);
    const auto r = solver_.Within(n_, cap);
    if (solver_.Exhausted() && solver_.TotalReads() <= limit) {
      // 上限の前に打ち切られたのは、期限か停止のためである。探索器はどちらも間引いて確かめるので、次の問いは読めてしまう。
      end_ = 0;
    }
    return r;
  }

  int SearchReplies(int len, bool shortest) {
    const auto lasts = [&](Move m) { return SearchAfter(m, len - 1) == len - 1; };
    // 最短が決まらなければ、合が無駄合かどうかも決まらない。無駄合にならない、合以外の応手を先に選ぶ。
    for (const bool drops : {false, true}) {
      if (shortest) {
        break;
      }
      for (const Move m : LegalMovesOrdered(n_)) {
        if (search::detail::MayBeRedundantDrop(n_, m) == drops && lasts(m)) {
          return len;
        }
      }
      // どの応手も `len` 手に届かないと分かった後は、短く詰むことを示しやすい。
      if (const auto r = Ask(len - 2, limits_.question); r.ok) {
        return r.len;
      }
      shortest = solver_.Settled();
    }
    return shortest && VisitRetSqLongestReplies(solver_, n_, len, lasts) ? len : kNotShown;
  }

  int SearchAfter(Move m, int len) {
    const auto size = line_.size();
    line_.Push(m);
    const auto scope = n_.DoMoveScoped(m);
    const int shown = Search(len);
    if (shown != len) {
      line_.clear_after(size);
    }
    return shown;
  }

  RetSqDfpn& solver_;
  Node& n_;
  const RetSqDfpn::Clock::time_point deadline_;
  const BoundLineLimits limits_;
  std::uint64_t end_;  ///< 読みの合計の上限。0 なら打ち切った
  MovesFromRoot line_;
};
}  // namespace detail

/**
 * 返却則で最短が `len` 手と分かった `n`(攻方 OR か玉方 AND)から、`len` 手の手順を取り出す。攻方は `rem` 手以内に
 * 詰む手、玉方は無駄合でない L == `rem` の応手を選ぶ。局面ごとに読みの上限を `step_budget` へ戻す。
 * `deadline` を過ぎるか、読み切れないか、入れ子を打ち切った局面があれば nullopt。手順の検査は呼び出し側が行う。
 */
template <typename Solver>
std::optional<MovesFromRoot> ExtractRetSqShortestLine(Solver& solver,
                                                      Node& n,
                                                      int len,
                                                      std::uint64_t step_budget,
                                                      typename Solver::Clock::time_point deadline) {
  [[maybe_unused]] const auto path = detail::LinePathScope(solver);
  MovesFromRoot line;
  std::size_t played = 0;
  const auto undo = Defer([&] {
    for (; played > 0; --played) {
      n.UndoMove();
    }
  });
  for (int rem = len; rem > 0; --rem) {
    solver.ResetBudget(step_budget, deadline);
    Move move = MOVE_NONE;
    if (n.GetNodeType() == NodeType::kOrNode) {
      const auto r = solver.Within(n, rem);
      move = r.ok ? r.best : MOVE_NONE;
    } else {
      detail::AddToLinePath(solver, n);
      detail::VisitRetSqLongestReplies(solver, n, rem, [&move](Move m) {
        move = m;
        return true;
      });
    }
    if (move == MOVE_NONE || !solver.Settled()) {
      return std::nullopt;
    }
    detail::AddToLinePath(solver, n);
    n.DoMove(move);
    ++played;
    line.Push(move);
  }
  return line;
}

/**
 * `solver` が `len` 手以内に詰むと答えた `n` から、最短手数が決まっていなくても手順を取り出す。玉方がどう応じても手順の
 * 手数以内に詰むと示してあり、手順は `len` 手より長くならない。たどる間に短く詰むと分かれば、その手数の手順にする。
 * 読みが尽きれば nullopt。手順の検査は呼び出し側が行う。
 */
inline std::optional<MovesFromRoot> ExtractRetSqBoundLine(RetSqDfpn& solver,
                                                          Node& n,
                                                          int len,
                                                          RetSqDfpn::Clock::time_point deadline,
                                                          const BoundLineLimits& limits = {}) {
  detail::BoundLineSearch search{solver, n, deadline, limits};
  while (len != detail::BoundLineSearch::kNotShown) {
    const int shown = search.Search(len);
    if (shown == len) {
      return search.Line();
    }
    len = shown;
  }
  return std::nullopt;
}

/**
 * `ExtractRetSqShortestLine` の手順で駒が余るとき、同じ `len` 手で駒の余らない手順を `read_limit` 読みまで探す。
 * 手順構築と同じく、攻方も玉方も、手数の同じ手のうち駒の余らない方を選ぶ(`ComparePvCandidate`)。
 * 手順の検査は呼び出し側が行う。
 */
template <typename Solver>
std::optional<MovesFromRoot> FindRetSqZeroUnusedLine(Solver& solver,
                                                     Node& n,
                                                     int len,
                                                     std::uint64_t read_limit,
                                                     typename Solver::Clock::time_point deadline) {
  solver.ResetBudget(read_limit, deadline);
  detail::ZeroUnusedLineSearch<Solver> search{solver, n};
  return search.Search(len) ? std::optional{search.Line()} : std::nullopt;
}

/**
 * `len` 手以内に詰む `n` の最短の手順。駒の余らない手順があれば、それを優先する。読み切れなければ nullopt。
 * 手数を決める読みは `settle_limit` で、駒の余らない手順を探す読みと、手順を取り出す局面ごとの読みは `step_limit`
 * で打ち切る。
 */
inline std::optional<MovesFromRoot> FindShortestRetSqLine(RetSqDfpn& solver,
                                                          Node& n,
                                                          int len,
                                                          std::uint64_t settle_limit,
                                                          std::uint64_t step_limit,
                                                          RetSqDfpn::Clock::time_point deadline) {
  solver.ResetBudget(settle_limit, deadline);
  RetSqDfpn::LengthRange range{-1, len};
  if (!solver.Settle(n, range, RetSqDfpn::Order::kLongestFirst)) {
    return std::nullopt;
  }
  if (auto line = FindRetSqZeroUnusedLine(solver, n, range.yes, step_limit, deadline)) {
    return line;
  }
  return ExtractRetSqShortestLine(solver, n, range.yes, step_limit, deadline);
}

}  // namespace komori::search::memo_exact

#endif  // KOMORI_SEARCH_PV_MEMO_LINE_HPP_
