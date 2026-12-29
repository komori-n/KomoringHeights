#include "komori/search/construct/display/display_stage.hpp"

#include <algorithm>
#include <cstdlib>
#include <memory>
#include <utility>
#include <vector>

#include "komori/common/span.hpp"
#include "komori/search/construct/port/pv_construction_session.hpp"
#include "komori/search/pv/budget/memory_budget.hpp"
#include "komori/search/pv/budget/work_budget.hpp"
#include "komori/search/pv/certificate/interposition_certificate.hpp"
#include "komori/search/pv/length_first_poc.hpp"
#include "komori/search/pv/repair/local_restoring_proof.hpp"
#include "komori/search/pv/resolve/restoring_guide_memo.hpp"
#include "komori/search/pv/rule/validation.hpp"
#include "komori/shogi/hands.hpp"
#include "komori/shogi/node.hpp"
#include "komori/shogi/typedefs.hpp"
#include "komori/tt/pv_lookup.hpp"

namespace komori::search {

namespace {
struct PvDisplayStep {
  PvDisplayStage stage;
  /// 表示を確定したら残りの段を試さずに止まるか。false の段は確定しても次の段へ進む。
  bool settles;
};

constexpr PvDisplayStep kRestoringLoopPlan[] = {{PvDisplayStage::kRestoringLoop, true}};
constexpr PvDisplayStep kRefinementGoalPlan[] = {{PvDisplayStage::kRestoringLoop, false},
                                                 {PvDisplayStage::kLengthFirst, true},
                                                 {PvDisplayStage::kLastSuccessful, true}};
// 予約枠は kPartialInterposition より後で戻す。前の段は予約を除いた calls の上限で読む。
constexpr PvDisplayStep kFinishPlan[] = {
    {PvDisplayStage::kKeptForcedRoot, true},       {PvDisplayStage::kRetSqForcedRoot, true},
    {PvDisplayStage::kPartialInterposition, true}, {PvDisplayStage::kReturnReservedCalls, false},
    {PvDisplayStage::kShortCandidates, true},      {PvDisplayStage::kLengthFirst, true},
    {PvDisplayStage::kLastSuccessful, true}};
constexpr PvDisplayStep kRetSqForcedRootPlan[] = {{PvDisplayStage::kRetSqForcedRoot, true}};
constexpr PvDisplayStep kShortCandidatesPlan[] = {{PvDisplayStage::kShortCandidates, true}};

template <std::size_t N>
Span<const PvDisplayStep> Steps(const PvDisplayStep (&steps)[N]) {
  return {steps, N};
}

Span<const PvDisplayStep> DisplayPlan(PvDisplayPoint point) {
  switch (point) {
    case PvDisplayPoint::kBeforeRefinement:
    case PvDisplayPoint::kAfterRefinement:
      return Steps(kRestoringLoopPlan);
    case PvDisplayPoint::kRefinementGoal:
      return Steps(kRefinementGoalPlan);
    case PvDisplayPoint::kFinish:
      return Steps(kFinishPlan);
    case PvDisplayPoint::kRetSqForcedRoot:
      return Steps(kRetSqForcedRootPlan);
    case PvDisplayPoint::kShortCandidates:
      return Steps(kShortCandidatesPlan);
  }
  return {};
}

/// `line` があれば `result` へ写して true を返す。
bool Take(std::optional<MovesFromRoot>& result, const std::optional<MovesFromRoot>& line) {
  if (!line) {
    return false;
  }
  result = line;
  return true;
}
}  // namespace

bool DisplayStage::FinishDisplay(ConstructPvFrame& f,
                                 PvDisplayPoint point,
                                 std::optional<MovesFromRoot>& result,
                                 const PvDisplayQuery& query) {
  auto& session = f.session;
  auto& outputs = f.outputs;
  const auto run = [&](PvDisplayStage stage) {
    switch (stage) {
      case PvDisplayStage::kRestoringLoop:
        return FinalizeRestoringDisplay(f.request.final_restoring_loop_display, outputs.ordinary_result,
                                        f.request.validator, f.n, outputs.selected_unused, session,
                                        f.last_successful_pv, f.selected_root_update, f.restoring_attempted) &&
               Take(result, f.last_successful_pv);
      case PvDisplayStage::kKeptForcedRoot:
        if (!session.memo_root.forced_display) {
          return false;
        }
        if (outputs.selected_unused) {
          *outputs.selected_unused = session.memo_root.forced_display_unused;
        }
        return Take(result, session.memo_root.forced_display);
      case PvDisplayStage::kRetSqForcedRoot:
        return SearchRetSqForcedRootDisplay(f, result);
      case PvDisplayStage::kPartialInterposition:
        return ComposePartialInterpositionDisplay(f, result);
      case PvDisplayStage::kReturnReservedCalls:
        session.certified_repair_call_limit += f.display_reserved_calls;
        return false;
      case PvDisplayStage::kShortCandidates:
        return SearchDisplayOnlyShortCandidates(f, result, query.max_len, query.forced_root);
      case PvDisplayStage::kLengthFirst:
        return Take(result,
                    TryLengthFirstPv(f.request.root_baseline, outputs.audited_root_pv, outputs.length_first,
                                     f.request.validator, f.n, outputs.selected_unused, session, f.last_successful_pv));
      case PvDisplayStage::kLastSuccessful:
        return Take(result, f.last_successful_pv);
    }
    return false;
  };
  for (const auto& step : DisplayPlan(point)) {
    if (run(step.stage) && step.settles) {
      return true;
    }
  }
  return false;
}

bool DisplayStage::FinalizeRestoringDisplay(bool final_restoring_loop_display,
                                            std::shared_ptr<const PvOrdinaryRuleResult>* ordinary_result,
                                            const PvValidator& validator,
                                            Node& n,
                                            PieceCount* selected_unused,
                                            PvConstructionSession& session,
                                            std::optional<MovesFromRoot>& last_successful_pv,
                                            std::optional<NodeValue>& selected_root_update,
                                            bool& restoring_attempted) {
  // 表示専用callerだけ。初回ResolveMate後、通常refinement前に局所prefixを認証して除外する。
  // 通常R/TT/seedへ数値を返さず、unknownは費用を戻さず通常改善へ進む。
  if (restoring_attempted) {
    return false;
  }
  if (!final_restoring_loop_display || detail::tl_count_drops || ordinary_result || !last_successful_pv ||
      !selected_root_update || !validator || core_.ShouldStop() || session.ResolveLimitHit()) {
    return false;
  }
  const auto started_nodes = core_.Monitor().NodeCount();
  const auto started_time = core_.Monitor().ElapsedMs();
  const bool finalization = session.root_work_owner && PvWorkBudget::Active();
  auto& spent_nodes = finalization ? session.finalization_audit_read_nodes : session.certified_repair_nodes;
  const auto node_limit =
      finalization ? PvWorkBudget::Get(PvLimit::kFinalizationNodes) : session.certified_repair_node_limit;
  const auto initial_nodes = spent_nodes;
  const auto initial_ms = session.certified_repair_ms;
  const auto account = Defer([&] {
    spent_nodes = PvWorkBudget::End(initial_nodes, core_.Monitor().NodeCount() - started_nodes);
    session.certified_repair_ms = PvWorkBudget::End(initial_ms, core_.Monitor().ElapsedMs() - started_time);
  });
  std::uint64_t reads = 0;
  bool stopped = false;
  std::uint32_t stop_mask = 0;
  std::uint64_t checkpoints = 0, proof_reads = 0, guide_reads = 0, hint_hits = 0;
  bool reading_guide = false;
  const auto consume = [&] {
    ++checkpoints;
    if (!stopped) {
      stop_mask =
          (core_.ShouldStop() ? 1U : 0U) | (PvMemoryBudget::LimitHit() ? 2U : 0U) |
          (reads >= session.certified_repair_certificate_limit ? 4U : 0U) |
          (!PvWorkBudget::HasNodeRoom(initial_nodes, core_.Monitor().NodeCount() - started_nodes, node_limit) ? 8U
                                                                                                              : 0U) |
          (session.certified_repair_calls >= session.certified_repair_call_limit ? 32U : 0U) |
          (session.TtWitnessReadsExhausted() ? 64U : 0U);
      stopped = stop_mask != 0;
    }
    if (stopped) {
      return false;
    }
    ++session.certified_repair_calls;
    ++session.finalization_audit_read_calls;
    ++session.stats.tt_witness_read_calls;
    return true;
  };
  PvWorkBudget::ReadScope final_reads{[&] {
    ++reads;
    ++(reading_guide ? guide_reads : proof_reads);
    return consume();
  }};
  // 現表示は取得hintだけ。線形の復元観測を除外証明へ昇格させない。
  PvOwnedCapacity<std::pair<PvWitnessContext, Move>> hints;
  PieceCount actual_previous_unused = selected_root_update->effective_unused;
  bool possible = false;
  {
    std::size_t pushed = 0;
    const auto restore = Defer([&] {
      while (pushed) {
        n.UndoMove();
        --pushed;
      }
    });
    for (const auto move : *last_successful_pv) {
      if (!consume() || n.GetDepth() >= kMaxDepthFromRoot - 1 || !local_restoring_detail::LegalMove(n, move) ||
          !hints.emplace_back(WitnessContext(n), move)) {
        return false;
      }
      n.DoMove(move);
      ++pushed;
      possible = possible || static_cast<bool>(detail::PvRestoringLoopReturnDepth(n) < kMaxDepthFromRoot);
    }
    actual_previous_unused = Count(n.OrHand());
  }
  if (!possible || !consume()) {
    return false;
  }
  restoring_attempted = true;  // 証明を試すpassは一度だけ。読取枠を再生成しない。
  if (core_.Reporter()) {
    core_.Reporter()->DiagStream()
        << "pv local restoring phase=begin enabled=1 root_h_required=0 selection_entry=before_refinement before="
        << last_successful_pv->size() << " unused=" << static_cast<unsigned>(actual_previous_unused);
  }
  // 通常callerはDispatchAllの合流後。以降のreader/Verifier/validatorはTTへ書かない。
  // cacheはこのpass内だけで破棄し、通常refinement/次のjob/Storeを越えて保持しない。
  PvRestoringGuideMemo guide_memo{core_.Tt()};
  if (!guide_memo.Ready()) {
    return false;
  }
  const auto guide = [&](const Node& node) -> std::optional<Move> {
    const auto context = WitnessContext(node);
    for (const auto& hint : hints) {
      if (hint.first == context) {
        ++hint_hits;
        return hint.second;
      }
    }
    reading_guide = true;
    const auto restore_source = Defer([&] { reading_guide = false; });
    const auto selected = guide_memo.Lookup(node, [&] { return consume() && PvWorkBudget::ReadScope::Consume(); });
    return selected ? std::optional<Move>{node.Pos().to_move(*selected)} : std::nullopt;
  };
  PvLocalRestoringStatus status;
  const auto old_length = last_successful_pv->size();
  const auto display = ReadPvLocalRestoringDisplay(n, old_length, actual_previous_unused, guide, consume, status,
                                                   session.certified_repair_certificate_limit);
  const bool accepted = display && validator(display->moves) && consume();
  if (core_.Reporter()) {
    core_.Reporter()->DiagStream()
        << "pv local restoring phase=finish enabled=1 accepted=" << accepted << " before=" << old_length
        << " after=" << (display ? display->moves.size() : old_length)
        << " unused=" << static_cast<unsigned>(display ? display->unused : actual_previous_unused)
        << " prefix_attempts=" << status.prefix_attempts << " prefix_completed=" << status.prefix_completed
        << " history_captures=" << status.history_captures << " direct_mate_children=" << status.direct_mate_children
        << " direct_mate_reused=" << status.direct_mate_reused << " verified_exclusions=" << status.verified_exclusions
        << " selected_exclusions=" << status.selected_exclusions << " verified_height=" << status.verified_height
        << " reads=" << status.reads << " acquisition_reads=" << status.acquisition_reads
        << " verification_reads=" << status.verification_reads << " budget_reads=" << reads
        << " proof_reads=" << proof_reads << " guide_reads=" << guide_reads
        << " physical_slots=" << guide_memo.physical_slots << " checkpoints=" << checkpoints
        << " hint_hits=" << hint_hits << " memo_lookups=" << guide_memo.lookups << " memo_hits=" << guide_memo.hits
        << " memo_misses=" << guide_memo.misses << " memo_entries=" << guide_memo.Size()
        << " memo_reservation_bytes=" << PvRestoringGuideMemo::ReservationBytes()
        << " memo_fallbacks=" << guide_memo.capacity_fallbacks << " stop_mask=" << stop_mask
        << " certified_repair_calls=" << session.certified_repair_calls
        << " certified_repair_call_limit=" << session.certified_repair_call_limit
        << " budget_nodes=" << PvWorkBudget::End(initial_nodes, core_.Monitor().NodeCount() - started_nodes)
        << " budget_node_limit=" << node_limit
        << " budget_ms=" << PvWorkBudget::End(initial_ms, core_.Monitor().ElapsedMs() - started_time)
        << " reason=" << status.reason << " failed_depth=" << status.failed_context[4]
        << " first_rule_failure=" << status.first_rule_failure;
  }
  if (accepted && display) {
    const auto& line = *display;
    if (core_.Reporter()) {
      for (const auto& sample : status.selected) {
        core_.Reporter()->DiagStream() << "pv local restoring exclusion drop=" << sample.drop
                                       << " parent_depth=" << sample.parent << " anchor_sample=" << sample.anchor
                                       << " before_hand=" << static_cast<std::uint64_t>(sample.before)
                                       << " after_hand=" << static_cast<std::uint64_t>(sample.after)
                                       << " all_prefix_leaves_strict=1";
      }
    }
    last_successful_pv = line.moves;
    if (selected_unused) {
      *selected_unused = line.unused;
    }
  }
  return accepted;
}

std::optional<MovesFromRoot> DisplayStage::TryLengthFirstPv(const std::vector<Move>* root_baseline,
                                                            MovesFromRoot* audited_root_pv,
                                                            std::shared_ptr<const PvLengthFirstReceipt>* length_first,
                                                            const PvValidator& validator,
                                                            Node& n,
                                                            PieceCount* selected_unused,
                                                            PvConstructionSession& session,
                                                            std::optional<MovesFromRoot>& last_successful_pv) {
  const bool unchanged_baseline =
      root_baseline && last_successful_pv && last_successful_pv->size() == root_baseline->size() &&
      std::equal(last_successful_pv->begin(), last_successful_pv->end(), root_baseline->begin());
  // 同手数・異手列で監査が一致しない候補は既存のroot gateが拒否する。
  const bool rejected_alternate =
      root_baseline && root_baseline->size() <= kPvLengthFirstMaxPlies && last_successful_pv &&
      last_successful_pv->size() == root_baseline->size() && !unchanged_baseline && audited_root_pv &&
      (audited_root_pv->size() != last_successful_pv->size() ||
       !std::equal(last_successful_pv->begin(), last_successful_pv->end(), audited_root_pv->begin()));
  const MovesFromRoot root_held =
      rejected_alternate ? MovesFromRoot{root_baseline->begin(), root_baseline->end()} : MovesFromRoot{};
  const auto* held = rejected_alternate ? &root_held : (last_successful_pv ? &*last_successful_pv : nullptr);
  if (enable_pv_length_first_ && length_first && (unchanged_baseline || rejected_alternate) && validator &&
      n.GetDepth() == 0 && n.GetNodeType() == NodeType::kOrNode && !core_.ShouldStop() && !PvMemoryBudget::LimitHit() &&
      core_.RemainingPvWork() > 0) {
    std::uint64_t steps = 0;
    const auto start_time = core_.Monitor().ElapsedMs();
    const auto start_nodes = core_.Monitor().NodeCount();
    const auto initial_nodes = session.certified_repair_nodes;
    const auto initial_ms = session.certified_repair_ms;
    const auto account = Defer([&] {
      session.certified_repair_nodes = PvWorkBudget::End(initial_nodes, core_.Monitor().NodeCount() - start_nodes);
      session.certified_repair_ms = PvWorkBudget::End(initial_ms, core_.Monitor().ElapsedMs() - start_time);
    });
    bool reader_exhausted = false;
    const auto consume = [&] {
      if (reader_exhausted || core_.ShouldStop() || PvMemoryBudget::LimitHit() || core_.RemainingPvWork() == 0 ||
          session.certified_repair_calls >= session.certified_repair_call_limit || steps >= kPvLengthFirstMaxSteps ||
          !PvWorkBudget::HasNodeRoom(initial_nodes, core_.Monitor().NodeCount() - start_nodes,
                                     session.certified_repair_node_limit)) {
        return false;
      }
      ++steps;
      ++session.certified_repair_calls;
      return true;
    };
    const auto disproven = [&](const Node& current) {
      tt::PvLookup known{current.OrHand(), current.GetDepth()};
      const bool read_complete = core_.Tt().ForEachEntryBudgeted(
          current,
          [&] {
            if (session.TtWitnessReadsExhausted() || !consume()) {
              return false;
            }
            ++session.stats.tt_witness_read_calls;
            return true;
          },
          [&](const tt::Context& context, const tt::EntrySnapshot& entry, std::size_t) {
            known.Visit(entry, context.protection_generation);
            return true;
          });
      reader_exhausted = !read_complete;
      return reader_exhausted || known.HasDisproof();
    };
    PvLengthFirstProof proof{n, consume, disproven};
    if (core_.Reporter()) {
      core_.Reporter()->DiagStream() << "pv length first proof start";
    }
    const auto receipt = proof.Improve(*root_baseline, held);
    if (core_.Reporter()) {
      core_.Reporter()->DiagStream() << "pv length first proof steps=" << steps
                                     << " completed=" << static_cast<bool>(receipt) << " reason=" << proof.Reason()
                                     << " elapsed_ms=" << core_.Monitor().ElapsedMs() - start_time
                                     << " nodes=" << core_.Monitor().NodeCount() - start_nodes
                                     << " reader_exhausted=" << reader_exhausted << " detail=" << proof.Detail()
                                     << " depth_cutoffs=" << proof.DepthCutoffs()
                                     << " disproof_callback_rejects=" << proof.DisproofCallbackRejects()
                                     << " repetition_rejects=" << proof.RepetitionRejects()
                                     << " baseline_line_unused=" << proof.BaselineLineUnused()
                                     << " baseline_proof_unused=" << proof.BaselineProofUnused()
                                     << " baseline_proof_length=" << proof.BaselineProofLength();
    }
    bool preserves_held = receipt && receipt->Moves().size() <= held->size();
    if (preserves_held && receipt->Moves().size() == held->size()) {
      preserves_held = validator(*held) && IsStrictPvTerminal(n, *held);
      if (preserves_held) {
        const auto scope = RollForwardScoped(n, Span<const Move>{&(*held)[0], held->size()});
        preserves_held = receipt->Unused() <= Count(n.OrHand());
      }
    }
    if (preserves_held && !core_.ShouldStop() && receipt->Matches(n, *root_baseline) && validator(receipt->Moves()) &&
        consume()) {
      *length_first = std::make_shared<PvLengthFirstReceipt>(*receipt);
      if (selected_unused) {
        *selected_unused = receipt->Unused();
      }
      return receipt->Moves();
    }
  }
  return std::nullopt;
}

}  // namespace komori::search
