#ifndef KOMORI_SEARCH_PV_LINE_READBACK_HPP_
#define KOMORI_SEARCH_PV_LINE_READBACK_HPP_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "komori/common/defer.hpp"
#include "komori/search/pv/budget/memory_budget.hpp"
#include "komori/search/pv/memo_exact_solver.hpp"
#include "komori/search/pv/memo_line.hpp"
#include "komori/search/pv/retsq_dfpn.hpp"
#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/moves.hpp"
#include "komori/shogi/node.hpp"
#include "komori/shogi/typedefs.hpp"
#include "komori/tt/transposition_table.hpp"

namespace komori::search::memo_exact {

/// `LineReadback` の読みの上限。
struct LineReadbackLimits {
  std::uint64_t total{20'000'000};
  /// 攻方の局面でもっと短く詰むかを問うのは、残りがこの手数までの局面に限る。手順を替えるときは、そこから先を読み切るので、
  /// 遠い局面で見つけても使えない。
  int detour_len{40};
  std::uint64_t detour{1'000};  ///< その問い 1 つ
  int near_len{20};             ///< 残りがこの手数以下なら、問い 1 つに `near_detour` まで読む
  std::uint64_t near_detour{1'000'000};
  std::uint64_t whole{5'000};        ///< 子の問いに分ける前の 1 回
  std::uint64_t attack{100'000};     ///< 子を示した後の攻方の局面 1 つ。示せなくても、別の王手で詰むことがある
  std::uint64_t replies{1'000'000};  ///< 応手ごとに示した後の玉方の局面 1 つ
  int far_len{80};  ///< 残りがこの手数を超える玉方の局面では、上界を求める読みを `far_bound` までにする
  std::uint64_t far_bound{3'000'000};
  std::uint64_t settle{8'000'000};  ///< 替える手順の手数を決める
  std::uint64_t tail{2'000'000};    ///< 替える手順を取り出す各段
};

/**
 * 詰み手順を終わりから根へ返却則で読み戻し、攻方の遠回りを除いた短い手順にする。
 *
 * 手順の局面ごとに、詰むまでの手数の上界を終わりから順に求める。終わりに近い攻方の局面では、もっと短く詰むかを問う。
 * 玉方の局面では、どの応手でも上界の手数以内に詰むことを示し、示せなければ上界を 2 手ずつ延ばす。
 * 玉方が途中で最善を外した手順は、終わりだけを縮めると真の最短より短くなる。そこで、根の上界が求まってから、
 * その手数の手順に替える。
 */
class LineReadback {
 public:
  /// 読む間は、ほかの thread が `tt` へ書いてはいけない。`should_stop` は 1024 読みごとに呼ぶ。
  LineReadback(Node& n,
               const tt::TranspositionTable& tt,
               std::shared_ptr<PvMemoryBudget> memory,
               std::function<bool()> should_stop,
               const LineReadbackLimits& limits = {})
      : n_{n}, tt_{tt}, solver_{std::move(memory), kTableBytes}, should_stop_{std::move(should_stop)}, limits_{limits} {
    solver_.UseKnowledge(tt, nullptr);
    solver_.SetStopCheck([this](std::uint64_t /*reads*/) { return stopped_ = should_stop_(); });
  }

  /// 根 `n` からの詰み手順 `pv` より短く、玉方がどう応じてもその手数以内に詰むと示した手順。無ければ nullopt。
  std::optional<MovesFromRoot> Shorten(const MovesFromRoot& pv) {
    if (n_.GetDepth() + static_cast<Depth>(pv.size()) + DepthSet::kDepths >= kMaxDepthFromRoot) {
      return std::nullopt;
    }
    MovesFromRoot line = pv;
    std::optional<MovesFromRoot> shown;
    int below = static_cast<int>(pv.size());
    while (const auto lens = MateLens(line, below)) {
      if (lens->front() == static_cast<int>(line.size())) {
        return line;
      }
      if (!ReplaceTail(line, *lens)) {
        break;
      }
      // 根の上界と同じ手数になれば、この後の周で読みが尽きても返せる。
      if (lens->front() == static_cast<int>(line.size())) {
        shown = line;
        below = lens->front() + 1;
      }
    }
    return shown;
  }

  std::uint64_t TotalReads() const { return solver_.TotalReads(); }

 private:
  static constexpr auto kNoDeadline = RetSqDfpn::Clock::time_point::max();
  /// 128 MiB では、確かめる途中で答えが追い出され、dificulu 06 の応手を示し切れないことがある。
  static constexpr std::uint64_t kTableBytes = 256ULL << 20;

  std::uint64_t Left() const { return stop_reads_ - std::min(stop_reads_, solver_.TotalReads()); }
  bool Spent() const { return stopped_ || Left() == 0; }
  /// ここから先の読みを、合計で `reads` までにする。
  void Allow(std::uint64_t reads) { stop_reads_ = std::min(limits_.total, solver_.TotalReads() + reads); }

  RetSqDfpn::WithinResult Ask(int cap, std::uint64_t reads) {
    solver_.ResetBudget(std::min(reads, Left()), kNoDeadline);
    return solver_.Within(n_, cap);
  }

  /// TT の証明の手数。無ければ `MateLen::Infinite()`。
  int ProvenLen(Key board, Hand hand) const { return static_cast<int>(tt_.FindFacts(board, hand).proven_len.Len()); }
  int ProvenLenAfter(Move m) const { return ProvenLen(n_.BoardKeyAfter(m), n_.OrHandAfter(m)); }

  /// `line` の局面ごとの、詰むまでの手数の上界。根の上界が `below` 手より短いと示せなければ nullopt。
  std::optional<std::vector<int>> MateLens(const MovesFromRoot& line, int below) {
    std::size_t played = 0;
    const auto undo = Defer([&] {
      for (; played > 0; --played) {
        n_.UndoMove();
      }
    });
    for (const Move m : line) {
      n_.DoMove(m);
      ++played;
    }
    std::vector<int> lens(line.size() + 1, 0);
    int len = 0;
    while (played > 0) {
      n_.UndoMove();
      --played;
      ++len;
      // 手前に縮まる攻方の局面が無ければ、上界を延ばして `below` 手に届いた時点で、根の上界も `below` 手に届く。
      const auto too_long = [&] {
        return (played == 0 || len > limits_.detour_len) && static_cast<int>(played) + len >= below;
      };
      if (n_.GetNodeType() == NodeType::kAndNode) {
        // 遠い局面に示せない応手があると、分けた先の問いの 1 つずつで、上限まで読んでしまう。
        Allow(len > limits_.far_len ? limits_.far_bound : limits_.total);
        while (!too_long() && !Prove(len) && !Spent()) {
          len += 2;
        }
      } else {
        Allow(limits_.total);
        // 指した王手で詰むことを表に残す。残さないと、1 手前の玉方の局面で、指した応手まで読み直す。
        Ask(len, limits_.whole);
        while (len <= limits_.detour_len) {
          const auto r = Ask(len - 2, len <= limits_.near_len ? limits_.near_detour : limits_.detour);
          if (!r.ok) {
            break;
          }
          len = r.len;
        }
      }
      if (too_long() || Spent()) {
        return std::nullopt;
      }
      lens[played] = len;
    }
    return lens;
  }

  /// 現局面が `cap` 手以内に詰むことを示す。df-pn だけで決まらない長い問いは、TT の証明をたどって子の問いに分ける。
  bool Prove(int cap) {
    if (Spent()) {
      return false;
    }
    if (ProvenLen(n_.BoardKey(), n_.OrHand()) <= cap || Ask(cap, limits_.whole).ok) {
      return true;
    }
    if (solver_.Settled()) {
      return false;
    }
    return n_.GetNodeType() == NodeType::kOrNode ? ProveByAttack(cap) : ProveByReplies(cap);
  }

  bool ProveByAttack(int cap) {
    Move best = MOVE_NONE;
    int best_len = static_cast<int>(MateLen::Infinite().Len());
    for (const Move m : LegalMovesOrdered(n_)) {
      if (const int len = ProvenLenAfter(m); len < best_len) {
        best = m;
        best_len = len;
      }
    }
    if (best != MOVE_NONE) {
      const auto scope = n_.DoMoveScoped(best);
      Prove(cap - 1);
    }
    // 示せたときも、答えを表に残すために問う。残さないと、1 手前の玉方の局面で、返却局面の重い問いまで読む。
    return Ask(cap, limits_.attack).ok;
  }

  bool ProveByReplies(int cap) {
    struct Reply {
      Move move;
      bool drop;
      int len;
    };
    std::vector<Reply> open;
    for (const Move m : LegalMovesOrdered(n_)) {
      if (const int len = ProvenLenAfter(m); len >= cap) {
        open.push_back({m, search::detail::MayBeRedundantDrop(n_, m), len});
      }
    }
    std::stable_sort(open.begin(), open.end(), [](const Reply& lhs, const Reply& rhs) {
      return lhs.drop != rhs.drop ? rhs.drop : lhs.len < rhs.len;
    });
    for (const Reply& reply : open) {
      const auto scope = n_.DoMoveScoped(reply.move);
      // 合は無駄合かもしれないので、示せなくても、最後に局面ごと問う。
      if (!Prove(cap - 1) && !reply.drop) {
        return false;
      }
    }
    return Ask(cap, limits_.replies).ok;
  }

  /// 上界どおりに進まない最初の局面から先を、最短の手順に替える。
  bool ReplaceTail(MovesFromRoot& line, const std::vector<int>& lens) {
    std::uint32_t keep = 0;
    while (lens[keep] == lens[keep + 1] + 1) {
      ++keep;
    }
    const auto scope = RollForwardScoped(n_, Span<const Move>{&line[0], keep});
    Allow(limits_.total);
    const auto tail = FindShortestRetSqLine(solver_, n_, lens[keep], std::min(limits_.settle, Left()),
                                            std::min(limits_.tail, Left()), kNoDeadline);
    if (!tail) {
      return false;
    }
    line.clear_after(keep);
    for (const Move m : *tail) {
      line.Push(m);
    }
    return true;
  }

  Node& n_;
  const tt::TranspositionTable& tt_;
  RetSqDfpn solver_;
  std::function<bool()> should_stop_;
  const LineReadbackLimits limits_;
  std::uint64_t stop_reads_{0};  ///< `solver_` の読みの合計がこの数に届いたら、読むのをやめる
  bool stopped_{false};
};

}  // namespace komori::search::memo_exact

#endif  // KOMORI_SEARCH_PV_LINE_READBACK_HPP_
