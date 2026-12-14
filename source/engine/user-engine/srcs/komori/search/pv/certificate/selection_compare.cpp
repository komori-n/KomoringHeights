#include "komori/search/pv/certificate/selection_compare.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <vector>

#include "komori/common/pv_candidate_order.hpp"
#include "komori/search/pv/certificate/virtual_proof_ledger.hpp"
#include "komori/search/pv/rule/validation.hpp"
#include "komori/search/pv/types/witness_helpers.hpp"
#include "komori/shogi/moves.hpp"

namespace komori::search {

bool PreferRetainedPvProofByActualLength(const PvProofCertificateNode* retained,
                                         const PvProofCertificateNode* completed_guide) {
  return retained &&
         (!completed_guide || (retained->Context() == completed_guide->Context() &&
                               ComparePvCandidate(PvSide::kAttacker, retained->Update().len,
                                                  retained->Update().effective_unused, completed_guide->Update().len,
                                                  completed_guide->Update().effective_unused) == PvOrder::kLhsBetter));
}

bool CanAdoptOwnedPvRuleProof(const OwnedPvRuleProof& owned, MateLen max_len) {
  return owned.root && owned.root->projection && owned.line_verified && (owned.strict || owned.capture_terminal) &&
         owned.quality_admitted && owned.root->rule_upper <= max_len &&
         owned.display_len == owned.root->rule_upper.Len() &&
         owned.actual_unused == owned.root->projection->update.effective_unused;
}

std::optional<MateResolution> SelectPvRuleRecomparison(Node& n,
                                                       const OwnedPvRuleProof& retained,
                                                       std::optional<MateResolution> candidate,
                                                       const std::function<bool()>& consume) {
  // 再比較hintで完成Rを失わない。別履歴・未認証表示はfallbackにも使わない。
  if (!retained.strict || !CanAdoptOwnedPvRuleProof(retained, MateLen::MaxLen()) ||
      retained.root->actual_root->Context() != WitnessContext(n) || retained.root->restoring_history ||
      retained.root->kind == PvRuleProofKind::kRestoringLoops || retained.sfen != n.Pos().sfen() ||
      !retained.exact_history || !retained.exact_history->Matches(n) ||
      retained.history.size() != n.MovesFromStart().size() ||
      !std::equal(retained.history.begin(), retained.history.end(), n.MovesFromStart().begin())) {
    return candidate;
  }
  const auto& previous = *retained.root->projection;
  if (candidate &&
      ShouldSelectImprovedPv(*candidate, candidate->update.len.Len(), true, false, previous.update,
                             HasAuditedPvTie(*candidate, previous)) &&
      HasStrictPvRuleDisplay(n, *candidate, consume)) {
    return candidate;
  }
  return previous;
}

std::optional<MateResolution> SelectPvCaptureRuleDisplay(Node& n,
                                                         const OwnedPvRuleProof& retained,
                                                         const MateResolution& previous,
                                                         const std::function<bool()>& consume) {
  if (!consume || !consume() || !retained.capture_terminal || retained.strict ||
      !CanAdoptOwnedPvRuleProof(retained, previous.update.len) || !retained.root->actual_root ||
      retained.root->actual_root->Context() != WitnessContext(n) || retained.root->restoring_history ||
      retained.root->kind == PvRuleProofKind::kRestoringLoops || retained.sfen != n.Pos().sfen() ||
      !retained.exact_history || !retained.exact_history->Matches(n) ||
      retained.history.size() != n.MovesFromStart().size() ||
      !std::equal(retained.history.begin(), retained.history.end(), n.MovesFromStart().begin())) {
    return std::nullopt;
  }
  const auto& candidate = *retained.root->projection;
  // strictかつ余り0の完成表示は、短い省略終端より優先する既存方針を維持する。
  if (previous.update.effective_unused == 0 && IsStrictPvTerminal(n, MovesFromWitness(previous))) {
    return std::nullopt;
  }
  if (candidate.update.len >= previous.update.len ||
      !ShouldSelectImprovedPv(candidate, candidate.update.len.Len(), true, false, previous.update) ||
      !HasCaptureMatePvRuleDisplay(n, candidate, consume) || !consume()) {
    return std::nullopt;
  }
  return candidate;
}

bool HasStrictPvRuleDisplay(Node& n, const MateResolution& resolution, const std::function<bool()>& consume) {
  if (!consume || !consume()) {
    return false;
  }
  const auto line = MovesFromWitness(resolution);
  if (line.size() != resolution.update.len.Len() || !ValidatePvSuffix(n, line, nullptr) ||
      !IsStrictPvTerminal(n, line) || !consume()) {
    return false;
  }
  bool same_unused = false;
  {
    const auto scope = RollForwardScoped(n, Span<const Move>{line.empty() ? nullptr : &line[0], line.size()});
    same_unused = Count(n.OrHand()) == resolution.update.effective_unused;
  }
  return same_unused && consume();
}

bool HasCaptureMatePvRuleDisplay(Node& n, const MateResolution& resolution, const std::function<bool()>& consume) {
  if (!consume || !consume()) {
    return false;
  }
  const auto line = MovesFromWitness(resolution);
  if (line.size() != resolution.update.len.Len() || !ValidatePvSuffix(n, line, nullptr) ||
      !HasCertifiedCaptureMateTerminal(n, line, consume) || !consume()) {
    return false;
  }
  bool same_unused = false;
  {
    const auto scope = RollForwardScoped(n, Span<const Move>{line.empty() ? nullptr : &line[0], line.size()});
    same_unused = Count(n.OrHand()) == resolution.update.effective_unused;
  }
  return same_unused && consume();
}

bool HasAuditedPvTie(const MateResolution& candidate, const MateResolution& previous) {
  if (!candidate.has_witness || !previous.has_witness || !candidate.repair_scope || !previous.repair_scope ||
      candidate.repair_scope->root != previous.repair_scope->root || !SamePvProof(candidate.update, previous.update)) {
    return false;
  }
  auto next = candidate.witness;
  auto old = previous.witness;
  while (next && old && next->Context() == old->Context()) {
    if (next->Repair() && next->Repair()->scope == candidate.repair_scope &&
        next->Repair()->context == next->Context() && next->Context().type == NodeType::kAndNode &&
        SamePvProof(next->Repair()->repaired_update, next->Update()) &&
        next->Repair()->selected_move == next->GetMove() && next->GetMove() != old->GetMove() &&
        next->Repair()->previous_move == old->GetMove() &&
        SamePvProof(next->Repair()->previous_update, old->Update()) && SamePvProof(next->Update(), old->Update())) {
      return true;
    }
    // 修復地点に到達するprefixが異なる場合、その証拠は旧候補には適用できない。
    if (next->GetMove() != old->GetMove()) {
      return false;
    }
    next = next->Next();
    old = old->Next();
  }
  return false;
}

bool ValidateAuditedPvTie(const MateResolution& candidate,
                          const MateResolution& previous,
                          const PvValidator& validator) {
  if (!validator || !HasAuditedPvTie(candidate, previous)) {
    return false;
  }
  const auto pv = MovesFromWitness(candidate);
  return pv.size() == static_cast<std::size_t>(candidate.update.len.Len()) && validator(pv);
}

bool IsAuditedRootReselection(const MateResolution& candidate,
                              const MateResolution& previous,
                              const std::vector<Move>& baseline,
                              const PvValidator& validator) {
  if (!ValidateAuditedPvTie(candidate, previous, validator)) {
    return false;
  }
  const auto old = MovesFromWitness(previous);
  return old.size() == static_cast<std::size_t>(previous.update.len.Len()) && old.size() == baseline.size() &&
         std::equal(old.begin(), old.end(), baseline.begin()) && validator(old);
}

PvTerminalTieQuality CompareStrictPvTie(Node& n,
                                        const MateResolution& candidate,
                                        const MateResolution& previous,
                                        const PvValidator& validator) {
  if (!validator || !candidate.has_witness || !previous.has_witness || !candidate.witness || !previous.witness ||
      candidate.update.effective_unused > 0 || previous.update.effective_unused > 0 ||
      !SamePvProof(candidate.update, previous.update) || candidate.witness->Context() != WitnessContext(n) ||
      previous.witness->Context() != WitnessContext(n) || !SamePvProof(candidate.witness->Update(), candidate.update) ||
      !SamePvProof(previous.witness->Update(), previous.update)) {
    return PvTerminalTieQuality::kUnverified;
  }
  const auto next_pv = MovesFromWitness(candidate);
  const auto old_pv = MovesFromWitness(previous);
  if (next_pv.size() != static_cast<std::size_t>(candidate.update.len.Len()) ||
      old_pv.size() != static_cast<std::size_t>(previous.update.len.Len()) || !validator(next_pv) ||
      !validator(old_pv)) {
    return PvTerminalTieQuality::kUnverified;
  }
  // validatorにより合法性・王手・反復を確認してから手を適用する。TTは読み書きしない。
  const bool next_strict = IsStrictPvTerminal(n, next_pv);
  const bool old_strict = IsStrictPvTerminal(n, old_pv);
  return next_strict == old_strict ? PvTerminalTieQuality::kEqual
                                   : (next_strict ? PvTerminalTieQuality::kUpgrade : PvTerminalTieQuality::kDowngrade);
}

bool PrefersPromotionAtFirstDifference(const MovesFromRoot& candidate, const MovesFromRoot& previous) {
  if (candidate.size() != previous.size()) {
    return false;
  }
  for (std::size_t i = 0; i < candidate.size(); ++i) {
    if (candidate[i] != previous[i]) {
      return IsPromotionOverNonPromotion(candidate[i], previous[i]);
    }
  }
  return false;
}

bool ShouldSelectImprovedPv(const MateResolution& candidate,
                            std::size_t actual_len,
                            bool line_valid,
                            bool stopped_or_limit_hit,
                            const std::optional<NodeValue>& current,
                            bool audited_tie,
                            PvTerminalTieQuality terminal_tie,
                            bool promotion_tie) {
  if (stopped_or_limit_hit || !line_valid || !candidate.has_witness || candidate.update.pn != 0 ||
      candidate.update.repetition_start < kMaxDepthFromRoot ||
      actual_len != static_cast<std::size_t>(candidate.update.len.Len())) {
    return false;
  }
  if (!current) {
    return true;
  }
  const auto order = ComparePvCandidate(PvSide::kAttacker, candidate.update.len, candidate.update.effective_unused,
                                        current->len, current->effective_unused);
  if (order != PvOrder::kEqual) {
    return order == PvOrder::kLhsBetter;
  }
  return (audited_tie && terminal_tie != PvTerminalTieQuality::kDowngrade) ||
         terminal_tie == PvTerminalTieQuality::kUpgrade ||
         (promotion_tie && terminal_tie != PvTerminalTieQuality::kDowngrade);
}

bool ShouldSelectResolveMateRepeat(const MateResolution& candidate,
                                   std::size_t actual_len,
                                   bool stopped_or_limit_hit,
                                   const std::optional<MateResolution>& current,
                                   bool audited_tie) {
  if (stopped_or_limit_hit) {
    return false;
  }
  if (!candidate.has_witness) {
    return !current || !current->has_witness;
  }
  const std::optional<NodeValue> current_update =
      current && current->has_witness ? std::optional{current->update} : std::nullopt;
  return ShouldSelectImprovedPv(candidate, actual_len, true, false, current_update, audited_tie);
}

namespace {
bool SamePvConstructionRootUpdate(const std::optional<NodeValue>& lhs, const std::optional<NodeValue>& rhs) {
  if (lhs.has_value() != rhs.has_value()) {
    return false;
  }
  if (!lhs) {
    return true;
  }
  return lhs->hand == rhs->hand && lhs->len == rhs->len && (lhs->effective_unused > 0) == (rhs->effective_unused > 0) &&
         lhs->pn == rhs->pn && lhs->dn == rhs->dn && lhs->repetition_start == rhs->repetition_start;
}
}  // namespace

bool IsSameNodeValue(const NodeValue& lhs, const NodeValue& rhs) {
  return lhs.hand == rhs.hand && lhs.len == rhs.len && lhs.unused == rhs.unused &&
         lhs.effective_unused == rhs.effective_unused && lhs.pn == rhs.pn && lhs.dn == rhs.dn &&
         lhs.repetition_start == rhs.repetition_start;
}

const PvConstructionIterationState* FindPreviousPvConstructionIteration(
    const std::vector<PvConstructionIterationState>& states,
    MateLen input_len,
    const std::optional<NodeValue>& root_update,
    const std::vector<Move>& frontier_pv) {
  for (const PvConstructionIterationState& state : states) {
    if (state.input_len == input_len && state.frontier_pv == frontier_pv &&
        SamePvConstructionRootUpdate(state.root_update, root_update)) {
      return &state;
    }
  }
  return nullptr;
}

bool IsCompletedPvConstructionIteration(const PvConstructionIterationState& state, bool witness_constructed) {
  return state.shorten_len.has_value() && state.resolve_mate_len.has_value() && witness_constructed;
}

}  // namespace komori::search
