#ifndef KOMORI_SEARCH_PV_RULE_RETURNED_CAPTURE_TERMINAL_HPP_
#define KOMORI_SEARCH_PV_RULE_RETURNED_CAPTURE_TERMINAL_HPP_

#include <cstddef>
#include <cstdint>
#include <optional>

#include "komori/common/type_traits.hpp"
#include "komori/diagnostic/fixture_history.hpp"
#include "komori/search/pv/rule/redundant_interposition.hpp"
#include "komori/shogi/node.hpp"
#include "search.h"

namespace komori::search::detail {

inline constexpr std::uint64_t kReturnedCaptureWorkLimit = 8192;

struct ReturnedCaptureTerminalStats {
  std::uint64_t states{}, evasions{};
  bool other_capture{};
};

// 版1の分類でinvalidになり得る打合だけを受ける。仮想比較は後で全件検査する。
// 玉方の利きがある遠い打合も仮想捕獲で無効合になりうるので、合駒の打合はすべて受ける。
inline bool ReturnedCaptureCanBeInvalid(const Node& n, Move drop) {
  return InterpositionDistanceFromKing(n, drop).has_value();
}

// 同じ合法捕獲について、捕獲駒を玉方に返した後も strict終端であることを検査する。
template <typename Step>
inline bool HasReturnedImmediateCapture(Node& n,
                                        Move drop,
                                        Square checker,
                                        const Step& step,
                                        ReturnedCaptureTerminalStats& stats) {
  const auto dest = to_sq(drop);
  for (const Move capture : MoveList<LEGAL_ALL>{n.Pos()}) {
    if (!step()) {
      return false;
    }
    if (is_drop(capture) || to_sq(capture) != dest || !n.Pos().gives_check(capture) ||
        n.RepetitionStartOrInferiorAfter(capture)) {
      continue;
    }
    const auto captured = raw_type_of(n.Pos().piece_on(dest));
    const auto take = n.DoMoveScoped(capture);
    if (!step() || !n.Pos().in_check() || MoveList<LEGAL_ALL>{n.Pos()}.size() != 0) {
      continue;
    }
    n.Pos().steal_hand(captured);
    const auto restore = Defer([&] { n.Pos().give_hand(captured); });
    if (!n.RepetitionStartOrInferior() && step() && n.Pos().in_check() && MoveList<LEGAL_ALL>{n.Pos()}.size() == 0) {
      stats.other_capture = stats.other_capture || from_sq(capture) != checker;
      return true;
    }
  }
  return false;
}

// 実局面と返却局面を別々に呼ぶ。非終端なら全合法応手を打合に限り、
// 同じ捕獲の返却前後が即詰みである全枝から版1のB=0・R=0を合成する。
// 同時に物理長0または2を確定する。未知の辺は完成扱いしない。
template <typename Step>
inline std::optional<unsigned> ReadReturnedCaptureChild(Node& n,
                                                        const Step& step,
                                                        ReturnedCaptureTerminalStats& stats) {
  if (!step() || n.GetNodeType() != NodeType::kAndNode || !n.Pos().in_check() || n.RepetitionStartOrInferior()) {
    return std::nullopt;
  }
  ++stats.states;
  const MoveList<LEGAL_ALL> evasions{n.Pos()};
  if (evasions.size() == 0) {
    return 0;
  }
  const auto checker = TryGetCheckerSquare(n);
  if (!checker) {
    return std::nullopt;
  }
  for (const Move evasion : evasions) {
    if (!step() || !is_drop(evasion) || !IsInterposition(n, evasion) || !ReturnedCaptureCanBeInvalid(n, evasion) ||
        n.RepetitionStartOrInferiorAfter(evasion)) {
      return std::nullopt;
    }
    ++stats.evasions;
    const auto drop = n.DoMoveScoped(evasion);
    if (!HasReturnedImmediateCapture(n, evasion, *checker, step, stats)) {
      return std::nullopt;
    }
  }
  return 2;
}

// 選んだ捕獲後の物理長が2なら、他の合法王手による即詰みがないことも必要。
template <typename Step>
inline bool HasReturnedCaptureMateOne(Node& n, const Step& step, bool& stopped) {
  for (const Move move : MoveList<LEGAL_ALL>{n.Pos()}) {
    if (!step()) {
      stopped = true;
      return false;
    }
    if (!n.Pos().gives_check(move) || n.RepetitionStartOrInferiorAfter(move)) {
      continue;
    }
    const auto apply = n.DoMoveScoped(move);
    if (!step()) {
      stopped = true;
      return false;
    }
    if (n.Pos().in_check() && MoveList<LEGAL_ALL>{n.Pos()}.size() == 0) {
      return true;
    }
  }
  return false;
}

// 各実合駒について同じ捕獲の実・返却双方を検査する。物理長0または2が
// 等しく、内側R=0が完成した場合のみ、固定捕獲上界2を版1のB=0と比較する。
// 独立表示用であり、TTや所有証明に結果を保存しない。
template <typename Consume>
inline bool ReadReturnedMateAs(ReturnedMateKind<ReturnedMateRead::kCaptureTreeTerminal>,
                               Node& n,
                               const MovesFromRoot& suffix,
                               const Consume& consume,
                               ReturnedCaptureTerminalStats& result) {
  result = {};
  if (!IsCallableSet(consume) || !n.HasReceiptSupportedHistory() || n.GetDepth() > kMaxDepthFromRoot - 4 ||
      suffix.size() > static_cast<std::size_t>(kMaxDepthFromRoot - 4 - n.GetDepth())) {
    return false;
  }
  bool stopped = false;
  std::uint64_t calls = 0;
  const auto step = [&] {
    stopped = stopped || calls++ >= kReturnedCaptureWorkLimit || !consume() || diagnostic::FourfoldReason(n.Pos());
    return !stopped;
  };
  std::size_t applied = 0;
  const auto rollback = Defer([&] {
    while (applied) {
      n.UndoMove();
      --applied;
    }
  });
  for (const Move move : suffix) {
    if (!step() || !MoveList<LEGAL_ALL>{n.Pos()}.contains(move) ||
        (n.GetNodeType() == NodeType::kOrNode && !n.Pos().gives_check(move)) ||
        n.RepetitionStartOrInferiorAfter(move)) {
      return false;
    }
    n.DoMove(move);
    ++applied;
  }
  if (!step() || n.GetNodeType() != NodeType::kAndNode || !n.Pos().in_check() || n.RepetitionStartOrInferior() ||
      n.Pos().king_square(n.OrColor()) != SQ_NB || ::Search::Limits.enteringKingRule != EKR_NONE) {
    return false;
  }
  const auto checker = TryGetCheckerSquare(n);
  if (!checker) {
    return false;
  }
  const auto type = type_of(n.Pos().piece_on(*checker));
  if (type != ROOK && type != DRAGON && type != BISHOP && type != HORSE && type != LANCE) {
    return false;
  }
  const MoveList<LEGAL_ALL> evasions{n.Pos()};
  if (evasions.size() == 0) {
    return false;
  }
  ReturnedCaptureTerminalStats complete;
  ++complete.states;
  for (const Move evasion : evasions) {
    if (!step() || !is_drop(evasion) || !IsInterposition(n, evasion) || !ReturnedCaptureCanBeInvalid(n, evasion) ||
        n.RepetitionStartOrInferiorAfter(evasion)) {
      return false;
    }
    ++complete.evasions;
    const auto drop = n.DoMoveScoped(evasion);
    const bool shorter_mate = HasReturnedCaptureMateOne(n, step, stopped);
    if (stopped) {
      return false;
    }
    bool found = false;
    for (const Move capture : MoveList<LEGAL_ALL>{n.Pos()}) {
      if (!step()) {
        return false;
      }
      if (is_drop(capture) || to_sq(capture) != to_sq(evasion) || !n.Pos().gives_check(capture) ||
          n.RepetitionStartOrInferiorAfter(capture)) {
        continue;
      }
      const auto captured = raw_type_of(n.Pos().piece_on(to_sq(evasion)));
      const auto take = n.DoMoveScoped(capture);
      ReturnedCaptureTerminalStats candidate;
      const auto actual = ReadReturnedCaptureChild(n, step, candidate);
      if (!actual || (*actual == 2 && shorter_mate)) {
        continue;
      }
      n.Pos().steal_hand(captured);
      const auto restore = Defer([&] { n.Pos().give_hand(captured); });
      const auto returned = ReadReturnedCaptureChild(n, step, candidate);
      if (returned && *actual == *returned) {
        complete.states += candidate.states;
        complete.evasions += candidate.evasions;
        complete.other_capture = complete.other_capture || candidate.other_capture || from_sq(capture) != *checker;
        found = true;
        break;
      }
      if (stopped) {
        return false;
      }
    }
    if (!found) {
      return false;
    }
  }
  if (!step() || !complete.other_capture) {
    return false;
  }
  result = complete;
  return true;
}

}  // namespace komori::search::detail

#endif  // KOMORI_SEARCH_PV_RULE_RETURNED_CAPTURE_TERMINAL_HPP_
