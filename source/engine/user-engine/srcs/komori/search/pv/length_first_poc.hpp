#ifndef KOMORI_SEARCH_PV_LENGTH_FIRST_POC_HPP_
#define KOMORI_SEARCH_PV_LENGTH_FIRST_POC_HPP_

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string_view>

#include "komori/common/pv_candidate_order.hpp"
#include "komori/common/type_traits.hpp"
#include "komori/diagnostic/fixture_history.hpp"
#include "komori/search/pv/rule/validation.hpp"

namespace komori::search {

/// 手数優先の改善を試みる根PVの最大手数。
inline constexpr std::size_t kPvLengthFirstMaxPlies = 9;
/// 基準手順自体の完成証明まで行う根PVの最大手数。これを超える場合は、より短い手順の探索だけを行う。
inline constexpr std::size_t kPvLengthFirstBaselineProofMaxPlies = 7;
/// 手数優先の改善1回で許す探索ステップ数。深さ7までの全物理応手の探索（rank399で約120万）を通せる値にしている。
inline constexpr std::uint64_t kPvLengthFirstMaxSteps = 5'000'000;

// 同期DFSで実履歴の全合法応手を閉じた候補。規則上の省略終端は使わない。
struct PvLengthFirstLine {
  MovesFromRoot moves;
  PieceCount unused{};
};

inline bool PvLengthFirstBetter(const PvLengthFirstLine& lhs, const PvLengthFirstLine& rhs, NodeType type) {
  // 手数が同じなら、OR・ANDとも余りが少ない方を選ぶ。TT・ResolveMateのAND選択と向きを合わせる。
  return ComparePvCandidate(type == NodeType::kOrNode ? PvSide::kAttacker : PvSide::kDefender, lhs.moves.size(),
                            lhs.unused, rhs.moves.size(), rhs.unused) == PvOrder::kLhsBetter;
}

class PvLengthFirstReceipt {
 public:
  const MovesFromRoot& Moves() const { return line_.moves; }
  PieceCount Unused() const { return line_.unused; }
  Hand ChildHand() const { return child_hand_; }
  bool Matches(const Node& n, const std::vector<Move>& baseline) const {
    return context_.Matches(n) && baseline == baseline_;
  }

 private:
  template <typename, typename>
  friend class PvLengthFirstProof;
  PvLengthFirstReceipt(const Node& n, std::vector<Move> baseline, PvLengthFirstLine line, Hand child_hand)
      : context_{n}, baseline_{std::move(baseline)}, line_{std::move(line)}, child_hand_{child_hand} {}
  PvDisplayProofContext context_;
  std::vector<Move> baseline_;
  PvLengthFirstLine line_;
  Hand child_hand_;
};

// 完成PVを保持後にのみ呼ぶ。unknownは不詰ではなく候補未完成として扱う。
template <typename ConsumeFn, typename DisprovenFn>
class PvLengthFirstProof {
 public:
  PvLengthFirstProof(Node& n, ConsumeFn consume, DisprovenFn disproven)
      : n_{n}, consume_{std::move(consume)}, disproven_{std::move(disproven)} {}
  const char* Reason() const { return interrupted_ ? "interrupted" : reason_; }
  const char* Detail() const { return detail_; }
  std::uint64_t DepthCutoffs() const { return depth_cutoffs_; }
  std::uint64_t DisproofCallbackRejects() const { return disproof_callback_rejects_; }
  std::uint64_t RepetitionRejects() const { return repetition_rejects_; }
  int BaselineLineUnused() const { return baseline_line_unused_; }
  int BaselineProofUnused() const { return baseline_proof_unused_; }
  int BaselineProofLength() const { return baseline_proof_length_; }

  std::optional<PvLengthFirstReceipt> Improve(const std::vector<Move>& baseline, const MovesFromRoot* held = nullptr) {
    if (baseline.empty() || n_.GetNodeType() != NodeType::kOrNode || !n_.HasReceiptSupportedHistory() ||
        n_.RepetitionStartOrInferior() || !Check()) {
      return std::nullopt;
    }
    // root以前の履歴走査も有限にし、長い履歴では既存PVを保持する。
    int history_size = 0;
    for (auto* state = n_.Pos().state(); state; state = state->previous) {
      if (++history_size > 128 || !Check()) {
        return std::nullopt;
      }
    }
    if (diagnostic::FourfoldReason(n_.Pos())) {
      return std::nullopt;
    }
    const PvDisplayProofContext context{n_};
    // 先行処理の短縮候補は、全物理応手を閉じた場合だけ元の根PVより優先する。
    if (held && !held->empty() && held->size() < baseline.size() && held->size() <= kPvLengthFirstMaxPlies &&
        ValidatePvSuffix(n_, *held, nullptr) && IsStrictPvTerminal(n_, *held) && Check()) {
      const auto certified = RootMove((*held)[0], static_cast<int>(held->size()));
      if (certified && !interrupted_ && certified->first.moves.size() <= held->size() && Check() &&
          context.Matches(n_) && ValidatePvSuffix(n_, certified->first.moves, nullptr) &&
          IsStrictPvTerminal(n_, certified->first.moves) && Check()) {
        reason_ = "completed_held";
        return PvLengthFirstReceipt{n_, baseline, certified->first, certified->second};
      }
      if (interrupted_) {
        return std::nullopt;
      }
    }
    if (baseline.size() > kPvLengthFirstMaxPlies) {
      return std::nullopt;
    }
    const MovesFromRoot old_line{baseline.begin(), baseline.end()};
    if (!ValidatePvSuffix(n_, old_line, nullptr) || !IsStrictPvTerminal(n_, old_line) || !Check()) {
      return std::nullopt;
    }
    PieceCount old_unused;
    {
      const auto scope = RollForwardScoped(n_, Span<const Move>{&old_line[0], old_line.size()});
      old_unused = Count(n_.OrHand());
    }
    baseline_line_unused_ = old_unused;
    const PvLengthFirstLine displayed{old_line, old_unused};
    // 長い基準手順は完成証明が高価なので検証せず、より短い手順の探索だけを行う。
    const bool verify_baseline = baseline.size() <= kPvLengthFirstBaselineProofMaxPlies;
    if (verify_baseline) {
      const auto old = RootMove(baseline.front(), static_cast<int>(baseline.size()));
      if (old) {
        baseline_proof_unused_ = old->first.unused;
        baseline_proof_length_ = static_cast<int>(old->first.moves.size());
      }
      if (!old || interrupted_) {
        detail_ = interrupted_ ? "interrupted" : "baseline_no_completed_proof";
        reason_ = "baseline_unverified";
        return std::nullopt;
      }
      if (old->first.moves.size() != baseline.size()) {
        detail_ = "baseline_length_mismatch";
      } else if (old->first.unused != old_unused) {
        detail_ = "baseline_unused_mismatch";
      }
      if (PvLengthFirstBetter(old->first, displayed, NodeType::kOrNode)) {
        if (!Check() || !context.Matches(n_) || !ValidatePvSuffix(n_, old->first.moves, nullptr) ||
            !IsStrictPvTerminal(n_, old->first.moves) || !Check()) {
          return std::nullopt;
        }
        reason_ = "completed_baseline_move";
        return PvLengthFirstReceipt{n_, baseline, old->first, old->second};
      }
    }

    std::optional<std::pair<PvLengthFirstLine, Hand>> best;
    const MoveList<LEGAL_ALL> legal{n_.Pos()};
    const int max_depth = static_cast<int>(baseline.size()) - (verify_baseline ? 0 : 1);
    for (int depth = 1; depth <= max_depth; depth += 2) {
      for (const Move move : legal) {
        if (!Check()) {
          return std::nullopt;
        }
        if (!n_.Pos().gives_check(move) || n_.RepetitionStartOrInferiorAfter(move)) {
          continue;
        }
        auto candidate = RootMove(move, depth);
        if (interrupted_) {
          return std::nullopt;
        }
        if (candidate && PvLengthFirstBetter(candidate->first, displayed, NodeType::kOrNode) &&
            (!best || PvLengthFirstBetter(candidate->first, best->first, NodeType::kOrNode))) {
          best = std::move(candidate);
        }
      }
      if (best) {
        break;
      }
    }
    if (!best) {
      reason_ = "no_improvement";
      return std::nullopt;
    }
    if (!Check() || !context.Matches(n_) || !ValidatePvSuffix(n_, best->first.moves, nullptr) ||
        !IsStrictPvTerminal(n_, best->first.moves) || !Check()) {
      return std::nullopt;
    }
    reason_ = "completed";
    return PvLengthFirstReceipt{n_, baseline, std::move(best->first), best->second};
  }

 private:
  bool Check() {
    if (interrupted_ || !IsCallableSet(consume_) || !consume_()) {
      interrupted_ = true;
      return false;
    }
    return true;
  }

  std::optional<std::pair<PvLengthFirstLine, Hand>> RootMove(Move move, int depth) {
    if (!Check() || depth <= 0 || !MoveList<LEGAL_ALL>{n_.Pos()}.contains(move) || !n_.Pos().gives_check(move) ||
        n_.RepetitionStartOrInferiorAfter(move)) {
      return std::nullopt;
    }
    const auto scope = n_.DoMoveScoped(move);
    const Hand hand = n_.OrHand();
    auto child = Visit(depth - 1);
    if (!child || interrupted_) {
      return std::nullopt;
    }
    PvLengthFirstLine line;
    line.moves.Push(move);
    for (const Move child_move : child->moves) {
      line.moves.Push(child_move);
    }
    line.unused = child->unused;
    return std::make_pair(std::move(line), hand);
  }

  std::optional<PvLengthFirstLine> Visit(int remaining) {
    if (!Check()) {
      return std::nullopt;
    }
    if (n_.RepetitionStartOrInferior() || diagnostic::FourfoldReason(n_.Pos())) {
      ++repetition_rejects_;
      return std::nullopt;
    }
    if (IsCallableSet(disproven_) && disproven_(n_)) {
      ++disproof_callback_rejects_;
      return std::nullopt;
    }
    const MoveList<LEGAL_ALL> legal{n_.Pos()};
    const bool defense = n_.GetNodeType() == NodeType::kAndNode;
    if (defense && legal.size() == 0 && n_.Pos().in_check()) {
      return PvLengthFirstLine{{}, Count(n_.OrHand())};
    }
    if (remaining <= 0) {
      ++depth_cutoffs_;
    }
    if (remaining <= 0 || n_.GetDepth() >= kMaxDepthFromRoot - 1 || (defense && !n_.Pos().in_check())) {
      return std::nullopt;
    }
    std::optional<PvLengthFirstLine> best;
    for (const Move move : legal) {
      if (!Check()) {
        return std::nullopt;
      }
      if ((!defense && !n_.Pos().gives_check(move)) || n_.RepetitionStartOrInferiorAfter(move)) {
        if (defense) {
          return std::nullopt;
        }
        continue;
      }
      const auto scope = n_.DoMoveScoped(move);
      auto child = Visit(remaining - 1);
      if (interrupted_ || (defense && !child)) {
        return std::nullopt;
      }
      if (!child) {
        continue;
      }
      PvLengthFirstLine line;
      line.moves.Push(move);
      for (const Move child_move : child->moves) {
        line.moves.Push(child_move);
      }
      line.unused = child->unused;
      if (!best || PvLengthFirstBetter(line, *best, defense ? NodeType::kAndNode : NodeType::kOrNode)) {
        best = std::move(line);
      }
    }
    return best;
  }

  Node& n_;
  ConsumeFn consume_;
  DisprovenFn disproven_;
  bool interrupted_{};
  const char* reason_{"ineligible"};
  const char* detail_{"none"};
  std::uint64_t depth_cutoffs_{};
  std::uint64_t disproof_callback_rejects_{};
  std::uint64_t repetition_rejects_{};
  int baseline_line_unused_{-1};
  int baseline_proof_unused_{-1};
  int baseline_proof_length_{-1};
};

}  // namespace komori::search
#endif  // KOMORI_SEARCH_PV_LENGTH_FIRST_POC_HPP_
