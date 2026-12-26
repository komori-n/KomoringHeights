#include <algorithm>
#include <cstdlib>
#include <limits>
#include <utility>
#include <vector>

#include "komori/common/pv_candidate_order.hpp"
#include "komori/search/construct/certified/certified_stage.hpp"
#include "komori/search/construct/display/display_stage.hpp"
#include "komori/search/construct/port/pv_construction_session.hpp"
#include "komori/search/construct/refine/refine_stage.hpp"
#include "komori/search/construct/resolve/resolve_stage.hpp"
#include "komori/search/construct/shorten/shorten_stage.hpp"
#include "komori/search/pv/budget/memory_budget.hpp"
#include "komori/search/pv/budget/work_budget.hpp"
#include "komori/search/pv/certificate/selection_compare.hpp"
#include "komori/search/pv/certificate/witness_traversal.hpp"
#include "komori/search/pv/repair/defense_audit.hpp"
#include "komori/search/pv/resolve/resolve_mate_candidates.hpp"
#include "komori/search/pv/resolve/resolve_mate_lookup.hpp"
#include "komori/search/pv/rule/validation.hpp"
#include "komori/shogi/hands.hpp"
#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/node.hpp"
#include "komori/shogi/typedefs.hpp"

namespace komori::search {
namespace {
// 組み直しのやり直しに取り置く、`pv_nodes` の残りに対する割合の逆数。やり直しは先の組み直しが残した証明を使うので、
// 少ない node 数で終わる。取り置きを増やすと、枠の足りていた組み直しまで切れる。
constexpr std::uint64_t kReconstructReserveDivisor = 8;
}  // namespace

void RefineStage::PrepareRefinementSlice(ConstructPvFrame& f, RefinementIteration& it) {
  auto& n = f.n;
  auto& session = f.session;
  auto& stage_start_time = f.stage_start_time;
  auto& stage_start_nodes = f.stage_start_nodes;
  auto& root_update = f.root_update;
  auto& last_successful_pv = f.last_successful_pv;
  auto& selected_root_update = f.selected_root_update;
  auto& selected_root_result = f.selected_root_result;
  auto& iteration_witness = f.iteration_witness;
  auto& selected_line_validated = f.selected_line_validated;
  auto& selected_strict = f.selected_strict;
  auto& continuation_active = f.continuation_active;
  const auto iteration = it.iteration;
  auto& iteration_state = it.state;
  session.trace.generation = iteration_state.root_generation;
  session.trace.stage = "shorten";
  session.trace.repeat = 0;  // ShortenMateにはResolveMate repeatがない。
  core_.Tt().AdvanceProtectionGeneration();
  core_.ReportPvConstructionStage("advance_protection", iteration, true, false,
                                  root_update ? root_update->len : MateLen::Zero(), session, stage_start_time,
                                  stage_start_nodes);

  // 初回完成前も総枠をShortenMateと再構築に分け、ShortenMate中断後は元上界からTTを再読する。
  const auto iteration_limit = f.iteration_limit;
  const bool first_witness_reserve =
      !last_successful_pv && PvWorkBudget::Active() && iteration + 1 < iteration_limit && core_.RemainingPvWork() > 1;
  session.shorten_budget_active = last_successful_pv.has_value() || first_witness_reserve;
  session.stops.Set(PvStopReason::kShorten, false);
  session.refinement.deferred_frontier_yield_ready =
      iteration + 1 < iteration_limit && session.quality_config.requested && continuation_active &&
      selected_line_validated && selected_root_result && selected_root_result->has_witness &&
      selected_root_result->witness && last_successful_pv.has_value();
  session.refinement.deferred_frontier_yielded = false;
  session.refinement.certified_frontier_reconstruct_due = false;
  session.certified_frontier_stage_completed = false;
  const bool consider_short_slice = PvWorkBudget::Active() && session.refinement.strict_zero_shortened &&
                                    selected_strict && selected_line_validated && selected_root_update &&
                                    selected_root_update->effective_unused == 0 && last_successful_pv;
  bool competing_defense = false, uncertain_defense_scan = false;
  if (!first_witness_reserve && consider_short_slice) {
    const auto scan_start = core_.Monitor().NodeCount();
    const auto scan = [&](auto&& self, const PvNodePtr<const PvWitnessNode>& witness, unsigned depth) -> void {
      if (!witness) {
        return;
      }
      if (depth >= 128 || core_.ShouldStop() || PvMemoryBudget::LimitHit() ||
          core_.RemainingPvWork() <= session.certified_repair_witness_reserve ||
          core_.Monitor().NodeCount() - scan_start >= kPvProbeLimit || witness->Context() != WitnessContext(n)) {
        uncertain_defense_scan = true;
        return;
      }
      const auto move = witness->GetMove();
      if (move == MOVE_NONE) {
        uncertain_defense_scan = static_cast<bool>(witness->Next());
        return;
      }
      if (!IsUsablePvMove(n, move) || n.RepetitionStartOrInferiorAfter(move)) {
        uncertain_defense_scan = true;
        return;
      }
      if (witness->Next() && HasOtherLegalDefenseToSquare(n, move)) {
        // TT上界は最短長を保証しない。同地点への別応手があれば短縮の node 予算を小さく区切らない。
        competing_defense = true;
        return;
      }
      if (core_.ShouldStop() || core_.RemainingPvWork() <= session.certified_repair_witness_reserve ||
          core_.Monitor().NodeCount() - scan_start >= kPvProbeLimit) {
        uncertain_defense_scan = true;
        return;
      }
      const auto scope = n.DoMoveScoped(move);
      self(self, witness->Next(), depth + 1);
    };
    if (selected_root_result && selected_root_result->witness) {
      scan(scan, selected_root_result->witness, 0);
    } else {
      uncertain_defense_scan = true;
    }
  }
  if (first_witness_reserve) {
    session.refinement.shorten_reconstruct_node_end =
        PvWorkBudget::End(core_.Monitor().NodeCount(), core_.RemainingPvWork() / 2);
  } else if (consider_short_slice && !competing_defense && !uncertain_defense_scan) {
    session.refinement.shorten_reconstruct_node_end =
        PvWorkBudget::End(core_.Monitor().NodeCount(), core_.RemainingPvWork() / 8);
  } else if (PvWorkBudget::Active() && selected_line_validated && selected_root_update &&
             selected_root_update->effective_unused > 0 && iteration + 1 < iteration_limit) {
    session.refinement.shorten_reconstruct_node_end =
        PvWorkBudget::End(core_.Monitor().NodeCount(), core_.RemainingPvWork() / 2 / (iteration_limit - iteration));
  } else {
    session.refinement.shorten_reconstruct_node_end.reset();
  }
  session.finalization_ready =
      session.finalization_ready ||
      std::any_of(core_.PvTt().CertifiedRepair().rule_proofs.begin(), core_.PvTt().CertifiedRepair().rule_proofs.end(),
                  [](const auto& owned) { return owned.quality_admitted; });
  if (core_.Reporter() && session.quality_config.requested) {
    auto stream = core_.Reporter()->DiagStream();
    stream << "pv repair frontier iteration=" << iteration
           << " phase=" << (session.certified_frontier.selected ? "selected" : "settle")
           << " selected_len=" << (last_successful_pv ? last_successful_pv->size() : 0)
           << " certified_repair_calls=" << session.certified_repair_calls << " moves=";
    for (auto item = session.certified_frontier.selected ? session.certified_frontier.selected : iteration_witness;
         item; item = item->Next()) {
      stream << item->GetMove() << ",";
    }
  }
}

// NOLINTNEXTLINE(readability-function-size)
RefinementFlow RefineStage::RunRefinementShortenStage(ConstructPvFrame& f, RefinementIteration& it) {
  auto& n = f.n;
  auto& validator = f.request.validator;
  auto& exit_reason = f.exit_reason;
  auto& session = f.session;
  auto& stage_start_time = f.stage_start_time;
  auto& stage_start_nodes = f.stage_start_nodes;
  auto& root_result = f.root_result;
  auto& root_update = f.root_update;
  auto& last_successful_pv = f.last_successful_pv;
  auto& selected_root_update = f.selected_root_update;
  auto& selected_root_result = f.selected_root_result;
  auto& iteration_witness = f.iteration_witness;
  auto& selected_line_validated = f.selected_line_validated;
  auto& actual_progress_pending = f.actual_progress_pending;
  auto& previous_root_unimproved = f.previous_root_unimproved;
  const auto iteration = it.iteration;
  const auto end_iteration = it.end_iteration;
  const auto input_len = it.input_len;
  auto& attempt_max_len = it.attempt_max_len;
  auto& iteration_state = it.state;
  auto& finalizing = it.finalizing;
  // 通常比較で採用したownerの短い提案を再帰再探索より先に認証する。初回ownerは変更しない。
  const bool post_adoption_extra_shorten_finished = session.post_adoption_extra_shorten.Exhausted();
  // 駒余りの合駒は、選択鎖の深い実捕獲子から通常Hを取得する。
  // 取得は元履歴で行い、親Rや別履歴の証明としては移植しない。
  const auto acquire_capture_dependencies = [&] {
    if (session.native_capture_repair && session.quality_config.requested && PvWorkBudget::NormalEnabled() &&
        session.certified_frontier.selected && session.certified_frontier.selected->Update().effective_unused > 0) {
      const auto stopped = [&] { return core_.ShouldStop() || session.ShouldStop() || !session.Consume(); };
      const auto capture = [&](const PvWitnessNode* owner) {
        if (core_.ShouldStop() || session.stops.Has(PvStopReason::kShorten) || session.ShouldStop()) {
          return false;
        }
        if (n.GetNodeType() != NodeType::kAndNode || !is_drop(owner->GetMove()) || !owner->Next() ||
            !owner->Next()->Next()) {
          return false;
        }
        const auto attack = owner->Next();
        const auto child = attack->Next();
        if (to_sq(owner->GetMove()) != to_sq(attack->GetMove()) || !IsUsablePvMove(n, owner->GetMove())) {
          return false;
        }
        const auto drop_scope = n.DoMoveScoped(owner->GetMove());
        if (attack->Context() != WitnessContext(n) || !IsUsablePvMove(n, attack->GetMove()) ||
            n.RepetitionStartOrInferiorAfter(attack->GetMove())) {
          return false;
        }
        const auto capture_scope = n.DoMoveScoped(attack->GetMove());
        if (child->Context() != WitnessContext(n) || child->Update().len <= MateLen{1}) {
          return false;
        }
        return static_cast<bool>(
            core_.Certified().TryCertifiedAndRepair(n, child->Update().len - 1, session, child.get()).admitted_rule);
      };
      VisitSelectedPvWitnessChildFirst(n, session.certified_frontier.selected.get(), stopped, capture);
    }
  };
  acquire_capture_dependencies();
  const bool deferred_proposal_repaired =
      !post_adoption_extra_shorten_finished && (core_.Certified().RepairDeferredOrProposals(n, session) ||
                                                core_.Certified().RepairSelectedDeepOrNodes(n, session));
  const auto selected_or_repair = post_adoption_extra_shorten_finished || deferred_proposal_repaired
                                      ? std::nullopt
                                      : core_.Certified().RepairSelectedOrCandidates(n, session);
  session.refinement.certified_frontier_reconstruct_due = deferred_proposal_repaired;
  // 局所H/Rの完成だけでは根の品質改善を保証しない。通常比較を続け、既存総枠と予約で停止する。
  // 不採用の再構築だけで残り反復を使わず、保持した証明を通常ShortenMateと最終化の双方へ渡す。
  std::optional<ShortenStage::ShortenResult> shorten_result;
  session.root_tied_alternative = false;
  session.stopped_root_proposal.reset();
  if (selected_or_repair) {
    shorten_result.emplace(
        ShortenStage::ShortenResult{selected_or_repair->update, true, MateShorteningKind::kAdmittedRule});
  } else {
    // 完成PVを保持した最終段、または駒余りのあるrootが停滞した次段では表示検査の枠を残す。
    const auto old_shorten_limit = session.shorten_search_call_limit;
    const bool stalled_with_unused =
        previous_root_unimproved && selected_root_update && selected_root_update->effective_unused > 0;
    const bool reserve_display = (iteration + 1 == end_iteration || stalled_with_unused) && session.root_work_owner &&
                                 n.GetDepth() == 0 && n.GetNodeType() == NodeType::kOrNode && last_successful_pv &&
                                 last_successful_pv->size() >= 7 && selected_line_validated && validator &&
                                 n.HasReceiptSupportedHistory() && !n.RepetitionStartOrInferior() &&
                                 !session.memo_exact_probe_active;
    if (reserve_display) {
      session.shorten_search_call_limit = std::min(
          old_shorten_limit,
          PvWorkBudget::End(session.stats.shorten_search_calls, PvWorkBudget::Get(PvLimit::kFinalShortenCalls)));
    }
    // 入口前の修復取得、出口後のResolveMate/Auditを課金しない。branch sliceは独立して維持する。
    PvWorkBudget::ExtraShorten::Phase post_adoption_extra_shorten_phase{session.post_adoption_extra_shorten,
                                                                        core_.Monitor().NodeCount()};
    const auto old_shorten_active = core_.CompletedPvShortenActive();
    core_.CompletedPvShortenActive() = core_.CompletedPvNodeEnd().has_value();
    session.shorten_root_depth = n.GetDepth();
    shorten_result =
        shorten_.ShortenMate(n, attempt_max_len, session, session.certified_frontier.Expected(iteration_witness));
    session.shorten_root_depth = -1;
    const bool completed_pv_node_exhausted =
        core_.CompletedPvShortenActive() &&
        core_.Monitor().NodeCount() >= core_.CompletedPvNodeEnd().value_or(std::numeric_limits<std::uint64_t>::max());
    core_.CompletedPvShortenActive() = old_shorten_active;
    if (completed_pv_node_exhausted) {
      shorten_result.reset();
    }
    session.shorten_search_call_limit = old_shorten_limit;
    if (post_adoption_extra_shorten_phase.Finish(core_.Monitor().NodeCount())) {
      session.witness_reconstruct_due = true;
      session.stops.Set(PvStopReason::kShorten);
      shorten_result.reset();  // 自然復帰でも境界を跨いだ結果は上界へ採らず、保持witnessを再監査する。
    } else if (session.post_adoption_extra_shorten.Armed() && !shorten_result && last_successful_pv) {
      // 枠内で失敗した場合も、枠が尽きた場合と同じく保持 witness を再構築する。
      // 短縮で更新した TT から ResolveMate が短い手順を得ることがあり、尽きたかどうかで結果を分けない。
      session.witness_reconstruct_due = true;
    }
  }
  // 局所sliceから戻るだけでShortenMateが完了しても、延期ownerの総枠引継ぎを省略しない。
  if (session.shorten_budget_active && session.certified_frontier.deferred &&
      !session.post_adoption_extra_shorten.Exhausted()) {
    session.ShouldStop();
  }
  if (session.refinement.certified_frontier_reconstruct_due) {
    shorten_result.reset();  // 中断結果から新上界を採らず、保持ownerと完成認証から再構築する。
  }
  if (shorten_result) {
    actual_progress_pending = shorten_result->kind == MateShorteningKind::kActualProgress;
    iteration_state.shorten_len = shorten_result->update.len;
  }
  core_.ReportPvConstructionStage("shorten", iteration, shorten_result.has_value(), false,
                                  shorten_result ? shorten_result->update.len : MateLen::Zero(), session,
                                  stage_start_time, stage_start_nodes);
  session.refinement.shorten_reconstruct_node_end.reset();
  session.shorten_budget_active = false;
  session.stops.Set(PvStopReason::kShorten, false);
  if (session.refinement.deferred_frontier_yielded && !session.post_adoption_extra_shorten.Exhausted()) {
    // 局所中断の結果やTT選択を採用せず、保持した検証済み手順のownerへ復帰する。
    root_result = selected_root_result;
    root_update = selected_root_update;
    iteration_witness = selected_root_result->witness;
    if (core_.Reporter()) {
      core_.Reporter()->DiagStream() << "pv deferred frontier yield iteration=" << iteration
                                     << " remaining_ms=" << core_.RemainingPvTimeMs()
                                     << " selected_len=" << selected_root_update->len;
    }
    return RefinementFlow::kNextIteration;
  }
  finalizing = ((session.finalization_ready && session.finalization_due) || session.witness_reconstruct_due ||
                session.refinement.certified_frontier_reconstruct_due) &&
               !core_.Monitor().ShouldStop(core_.ThreadId(), /*force_check=*/true) && !core_.ShouldStop();
  if (!shorten_result && !finalizing) {
    if (last_successful_pv) {
      exit_reason = PvExitReason::kShortenFailedWithFallback;
      return RefinementFlow::kExit;
    }
    return RefinementFlow::kNextIteration;
  }
  // 予約によるShorten中断は未完成の上界を採用しない。元上界から保持証拠を使って再構築する。
  // ただし根で出た短い提案は先に上界として試し、組めなければ元上界へ戻す。
  attempt_max_len = shorten_result ? shorten_result->update.len : input_len;
  if (!shorten_result && finalizing && session.stopped_root_proposal && *session.stopped_root_proposal < input_len) {
    attempt_max_len = *session.stopped_root_proposal;
    it.stopped_root_proposal_query = true;
  }
  // 局所Rの新規認証は根の手数・選択にまだ反映されないことがある。
  // 根の完成や探索進捗へ昇格させず、既存反復内のResolveMateで保持証拠を再監査する。
  if (!finalizing && shorten_result && last_successful_pv && selected_root_result && !last_successful_pv->empty() &&
      shorten_result->kind != MateShorteningKind::kActualProgress && !shorten_result->selection_changed &&
      !session.certified_frontier.deferred && !session.certified_frontier_stage_completed &&
      static_cast<std::size_t>(shorten_result->update.len.Len()) == last_successful_pv->size() &&
      (!session.root_tied_alternative ||
       display_.RootHasNoShorterRetSqMate(n, session, static_cast<int>(last_successful_pv->size())))) {
    // 根の手ごとの構築では、反復を足さないと分かっていれば打ち切らずに代替手を読み足す(short1000 rank 349)。
    if (session.alternatives_incomplete && display_.CanStartMemoExactProbe(f) &&
        (n.GetDepth() == 0 || display_.NeedsMemoExactProbe(f))) {
      // メモ定義の判定は、最初に収束した段で始めると短い手順へ届く。後の段へ遅らせない。
      if (core_.Reporter()) {
        core_.Reporter()->DiagStream() << "pv construction converged: iteration=" << iteration
                                       << " reason=alternatives_incomplete len=" << shorten_result->update.len;
      }
      exit_reason = PvExitReason::kAlternativesIncomplete;
      return RefinementFlow::kExit;
    }
    if (session.alternatives_incomplete) {
      // 調べ残した代替手は次の段で読み足せる。反復上限か PV の node 予算まで収束とみなさない。
      return RefinementFlow::kNextIteration;
    }
    if (core_.Reporter()) {
      core_.Reporter()->DiagStream() << "pv construction converged: iteration=" << iteration
                                     << " reason=unchanged_selection len=" << shorten_result->update.len;
    }
    exit_reason = PvExitReason::kUnchangedSelection;
    return RefinementFlow::kExit;
  }
  if (core_.ShouldStop()) {
    exit_reason = PvExitReason::kStop;
    return RefinementFlow::kExit;
  }
  return RefinementFlow::kProceed;
}

std::optional<MateResolution> RefineStage::ResolveMateWithinBudget(Node& n,
                                                                   MateLen max_len,
                                                                   PvConstructionSession& session) {
  const std::uint64_t start_nodes = core_.Monitor().NodeCount();
  const std::uint64_t remaining = PvWorkBudget::Remaining(start_nodes);
  const std::uint64_t node_end = PvWorkBudget::End(start_nodes, remaining - remaining / kReconstructReserveDivisor);
  std::optional<MateResolution> result;
  {
    const auto old_node_end = core_.PvNodeEnd();
    const auto restore_node_end = Defer([&] { core_.SetPvNodeEnd(old_node_end); });
    core_.SetPvNodeEnd(old_node_end ? std::min(*old_node_end, node_end) : node_end);
    result = resolve_.ResolveMate(n, max_len, session);
  }
  const std::uint64_t retry_start_nodes = core_.Monitor().NodeCount();
  if ((result && result->has_witness) || retry_start_nodes < node_end || core_.ShouldStop()) {
    return result;
  }

  const auto end_retry = Defer([&] { session.resolve.budget_retry = false; });
  session.resolve.budget_retry = true;
  auto retried = resolve_.ResolveMate(n, max_len, session);
  if (core_.Reporter()) {
    core_.Reporter()->DiagStream() << "pv construction budget retry: first_nodes=" << retry_start_nodes - start_nodes
                                   << " nodes=" << core_.Monitor().NodeCount() - retry_start_nodes
                                   << " witness=" << (retried && retried->has_witness);
  }
  return retried ? retried : result;
}

RefinementFlow RefineStage::ReconstructRefinementRoot(ConstructPvFrame& f, RefinementIteration& it) {
  auto& n = f.n;
  auto& max_len = f.request.max_len;
  auto& exit_reason = f.exit_reason;
  auto& session = f.session;
  auto& stage_start_time = f.stage_start_time;
  auto& stage_start_nodes = f.stage_start_nodes;
  auto& root_result = f.root_result;
  auto& borrowed_reads = f.borrowed_reads;
  auto& root_update = f.root_update;
  auto& last_successful_pv = f.last_successful_pv;
  auto& selected_root_update = f.selected_root_update;
  auto& selected_line_validated = f.selected_line_validated;
  auto& selected_strict = f.selected_strict;
  auto& strict_display_reconstruct_attempted = f.strict_display_reconstruct_attempted;
  const auto iteration = it.iteration;
  auto& attempt_max_len = it.attempt_max_len;
  auto& iteration_state = it.state;
  auto& finalizing = it.finalizing;
  auto& next_root_result = it.next_root_result;
  session.resolve_mate_call_limit = last_successful_pv ? PvWorkBudget::Get(PvLimit::kResolveCalls)
                                                       : PvWorkBudget::Get(PvLimit::kRecoveryResolveCalls);
  session.stops.Set(PvStopReason::kResolveMateCalls, false);
  session.tt_witness_read_limit = PvWorkBudget::Get(PvLimit::kTtReads);
  const auto repayment = std::min(borrowed_reads, session.tt_witness_read_limit);
  const auto unborrowed_recovery_reads = session.tt_witness_read_limit - repayment;
  if (last_successful_pv) {
    session.tt_witness_read_limit = unborrowed_recovery_reads;
    borrowed_reads -= repayment;
  } else {
    // 初回完成まで次の改善段からも借りる。未使用分は借りず、借入総額は一段分に収める。
    session.tt_witness_read_limit =
        PvWorkBudget::End(unborrowed_recovery_reads, std::min(repayment, unborrowed_recovery_reads));
  }
  session.stops.Set(PvStopReason::kTtWitnessReads, false);
  // 短縮が根の上界を縮めた直後の再構築は、短縮の消費で pv_nodes が尽きていても一段分を残す。
  // 残さないと縮めた上界を手順にできず、長い手順が残る(dificulu 01 で 665 手が 693 手になった)。
  if (!finalizing && last_successful_pv && selected_root_update && session.root_work_owner &&
      attempt_max_len < selected_root_update->len) {
    PvWorkBudget::EnsureRemaining(core_.Monitor().NodeCount(), kPvLargeStageLimit);
  }
  // ShortenMate により TT の選択候補が変わり得るため、前段の witness 構築失敗を持ち越さない。
  // 各段の探索量上限は別途維持し、同じ失敗の無制限な再探索は避ける。
  AdvanceTtWitnessEpoch(session);
  session.trace.stage = "improvement_resolve_mate";
  if (core_.Reporter() && (session.finalization_ready || session.witness_reconstruct_ready)) {
    core_.Reporter()->DiagStream() << "pv finalization phase=begin reserved=" << finalizing
                                   << " root_depth=" << n.GetDepth() << " query=" << attempt_max_len
                                   << " remaining_ms=" << core_.RemainingPvTimeMs()
                                   << " certified_repair_witness_reserve=" << session.certified_repair_witness_reserve;
  }
  // 同長候補の駒余りの再比較は表示再構築だけで行い、Shorten/隔離探索や短縮時の証拠選択を変えない。
  // 根の駒余りが 0 でも、途中の OR の保持 seed にある駒余りで親 AND の選択が変わるため再比較する。
  {
    const auto old_recompare = core_.RecompareNonzeroUnusedSeeds();
    core_.RecompareNonzeroUnusedSeeds() = selected_root_update && attempt_max_len == selected_root_update->len;
    const auto restore_recompare = Defer([&] { core_.RecompareNonzeroUnusedSeeds() = old_recompare; });
    auto old_seed_consume = std::move(core_.PvTt().CertifiedSeedRecompareConsume());
    core_.PvTt().CertifiedSeedRecompareConsume() = [&] {
      if (core_.ShouldStop() || session.TtWitnessReadsExhausted()) {
        session.stops.SetIf(PvStopReason::kTtWitnessReads, session.TtWitnessReadsExhausted());
        return false;
      }
      ++session.stats.tt_witness_read_calls;
      return true;
    };
    const auto restore_seed_consume =
        Defer([&] { core_.PvTt().CertifiedSeedRecompareConsume() = std::move(old_seed_consume); });
    const bool strict_reconstruct = session.quality_config.requested && !strict_display_reconstruct_attempted &&
                                    !core_.PvTt().StrictDisplay().reconstruct && session.root_work_owner &&
                                    selected_line_validated && !selected_strict && selected_root_update &&
                                    selected_root_update->effective_unused == 0 && iteration + 1 == f.iteration_limit;
    next_root_result = strict_reconstruct ? ReconstructStrictDisplay(n, max_len, session, last_successful_pv,
                                                                     strict_display_reconstruct_attempted)
                                          : ResolveMateWithinBudget(n, attempt_max_len, session);
    // 通常の再構築がshortenの根上界へ届かないときだけ、完成鎖に隠れた短い保護proofを子候補値へ戻して再構築する。
    // 入れ子の子手順構築では行わない。子PVだけが先に縮むと、根のshortenが根の別手へ届かなくなることがある。
    // 根の手を指した後の局面（深さ1）から始まる最上位の手順構築も根として扱う。
    const bool hidden_retry =
        !strict_reconstruct && (n.GetDepth() == 0 || session.root_work_owner) &&
        !core_.PvTt().ShortenStore().hidden.empty() && !core_.ShouldStop() &&
        (!next_root_result || !next_root_result->has_witness || attempt_max_len < next_root_result->update.len);
    if (hidden_retry) {
      // 再構築は同じ段の残り予算だけを使う。採らなければ初回の結果と予算超過の状態へ戻す。
      const auto first_stops = session.stops;
      session.stops.Set(PvStopReason::kResolveMateCalls, false);
      session.stops.Set(PvStopReason::kTtWitnessReads, false);
      std::optional<MateResolution> retried;
      {
        const auto old_use_hidden = std::exchange(core_.PvTt().ShortenStore().use_hidden, true);
        const auto restore_use_hidden = Defer([&] { core_.PvTt().ShortenStore().use_hidden = old_use_hidden; });
        retried = resolve_.ResolveMate(n, attempt_max_len, session);
      }
      const bool adopt_retry =
          retried && retried->has_witness &&
          (!next_root_result || !next_root_result->has_witness || retried->update.len < next_root_result->update.len);
      if (adopt_retry) {
        next_root_result = std::move(retried);
      } else {
        session.stops.Set(PvStopReason::kResolveMateCalls, first_stops.Has(PvStopReason::kResolveMateCalls));
        session.stops.Set(PvStopReason::kTtWitnessReads, first_stops.Has(PvStopReason::kTtWitnessReads));
      }
    }
    // 止まった shorten の根の提案で元の上界以内に組めなければ、shorten 前の上界で組み直す。
    if (!strict_reconstruct && it.stopped_root_proposal_query && !core_.ShouldStop() &&
        (!next_root_result || !next_root_result->has_witness || it.input_len < next_root_result->update.len)) {
      attempt_max_len = it.input_len;
      next_root_result = resolve_.ResolveMate(n, attempt_max_len, session);
    }
  }
  // 未完成Hによる祖先の延期は、一度の通常ShortenMate/ResolveMate伝播までとする。
  // 次の既存反復で未試行依存へ進める。取得台帳と各予算はリセットしない。
  if (session.native_capture_repair) {
    session.certified_frontier.unresolved_owner.reset();
    session.certified_frontier.unresolved_private_history = MovesFromRoot{};
  }
  if (next_root_result) {
    iteration_state.resolve_mate_len = next_root_result->update.len;
  }
  if (!last_successful_pv && session.stats.tt_witness_read_calls > unborrowed_recovery_reads) {
    borrowed_reads = PvWorkBudget::End(borrowed_reads, session.stats.tt_witness_read_calls - unborrowed_recovery_reads);
  }
  core_.ReportPvConstructionStage(
      "resolve_mate", iteration + 1, next_root_result.has_value(), next_root_result && next_root_result->has_witness,
      next_root_result ? next_root_result->update.len : MateLen::Zero(), session, stage_start_time, stage_start_nodes);
  if (!next_root_result || !next_root_result->has_witness) {
    // 検証済み PV がある場合、構築できなかった frontier を次段の ShortenMate へ渡しても
    // 品質改善を保証できず、同じ部分木の再探索だけが増えやすい。
    if (last_successful_pv) {
      exit_reason = PvExitReason::kResolveMateFailedOrBudgetWithFallback;
      return RefinementFlow::kExit;
    }
    if (next_root_result) {
      root_result = next_root_result;
      root_update = next_root_result->update;
    }
    return RefinementFlow::kNextIteration;
  }
  // 次反復では更新後のfrontierを使う。返却候補はlast_successful_pvとselected_root_updateで別に保持する。
  root_result = next_root_result;
  root_update = next_root_result->update;
  return RefinementFlow::kProceed;
}

// 状態は更新しない。
RefinementCandidateVerdict RefineStage::EvaluateRefinementCandidate(ConstructPvFrame& f, RefinementIteration& it) {
  auto& n = f.n;
  auto& validator = f.request.validator;
  auto& trace_enabled = f.trace_enabled;
  auto& session = f.session;
  auto& last_successful_pv = f.last_successful_pv;
  auto& selected_root_update = f.selected_root_update;
  auto& selected_root_result = f.selected_root_result;
  auto& iteration_witness = f.iteration_witness;
  auto& selected_line_validated = f.selected_line_validated;
  auto& selected_strict = f.selected_strict;
  auto& selected_capture_terminal = f.selected_capture_terminal;
  auto& initial_validated_len = f.initial_validated_len;
  auto& iteration_state = it.state;
  auto& candidate_witness_constructed = it.candidate_witness_constructed;
  auto& candidate_valid = it.candidate_valid;
  auto& next_root_result = it.next_root_result;
  MovesFromRoot next_pv = MovesFromWitness(*next_root_result);
  candidate_witness_constructed = true;
  bool validator_checked = false;
  candidate_valid = next_pv.size() == static_cast<std::size_t>(next_root_result->update.len.Len());
  bool candidate_strict = false;
  bool candidate_capture_terminal = false;
  if (candidate_valid && !core_.PvTt().CertifiedRepair().rule_proofs.empty()) {
    candidate_strict = HasStrictPvRuleDisplay(n, *next_root_result, [this] { return !core_.ShouldStop(); });
    const auto owned = core_.PvTt().CertifiedRepair().FindRule(n, next_root_result->update.len, &*next_root_result);
    // 未認証のsoftは昇格しない。旧候補より短く、終端の全合駒を即取り詰みと認証できた表示だけを採る。
    // 規則の手数より短い候補には同じprojectionの所有規則がない。所有規則がなければ、根の手が旧候補と
    // 同じ候補に限る。根の手を替える短い候補は、所有規則の認証を経たものだけを採る。
    const bool same_root_move = last_successful_pv && !last_successful_pv->empty() && !next_pv.empty() &&
                                (*last_successful_pv)[0] == next_pv[0];
    candidate_capture_terminal =
        !candidate_strict && last_successful_pv && next_pv.size() < last_successful_pv->size() &&
        ((owned && owned->capture_terminal) || same_root_move) &&
        HasCaptureMatePvRuleDisplay(n, *next_root_result, [this] { return !core_.ShouldStop(); });
    candidate_valid = candidate_strict || candidate_capture_terminal;
    validator_checked = true;
  }
  // 初回の ResolveMate が失敗して fallback の手順を種にしている間は selected_root_result が空である。
  // fallback は玉方の最長応手を省くため手数が不当に短くなり得る。通常の ResolveMate が完成 witness を
  // 作れたら、fallback の手数より長くても必ずそちらへ置き換える。
  const bool replacing_fallback_seed = last_successful_pv && !selected_root_result;
  if (candidate_valid && !replacing_fallback_seed && (selected_strict || selected_capture_terminal) &&
      !candidate_strict && !candidate_capture_terminal) {
    const bool checked = validator && validator(next_pv);
    candidate_strict = checked && IsStrictPvTerminal(n, next_pv);
    // 同長のstrict優先は維持。短縮候補だけ、終端全応手の即取り詰み・単調再合駒を別に認証する。
    candidate_capture_terminal =
        checked && !candidate_strict && last_successful_pv && next_pv.size() < last_successful_pv->size() &&
        HasCertifiedCaptureMateTerminal(
            n, next_pv, [this] { return !core_.ShouldStop(); }, nullptr, core_.RedundantInterpositionEnabled());
    candidate_valid = candidate_strict || candidate_capture_terminal;
    validator_checked = true;
  }
  // softの短縮後も、初回長以内の完成したstrict・余りなし表示を再選できる。
  // 認証済み即取り終端の選択は正しい詰みなので、それより長いstrict表示へは戻さない。
  const bool upgrade_within_capture =
      !selected_capture_terminal || (last_successful_pv && next_pv.size() <= last_successful_pv->size());
  bool strict_display_upgrade = false;
  if (candidate_valid && !selected_strict && upgrade_within_capture && selected_line_validated &&
      initial_validated_len && selected_root_update && selected_root_update->effective_unused == 0 &&
      next_root_result->update.effective_unused == 0 && next_pv.size() <= *initial_validated_len &&
      next_root_result->update.pn == 0 && next_root_result->update.repetition_start == kMaxDepthFromRoot &&
      next_pv.size() == static_cast<std::size_t>(next_root_result->update.len.Len())) {
    const bool checked = validator && validator(next_pv);
    candidate_strict = checked && IsStrictPvTerminal(n, next_pv);
    strict_display_upgrade = candidate_strict;
    validator_checked = true;
  }
  // 所有証明からの再構築も、保存候補との最初のAND分岐を全Hと選択規則で監査する。
  // 同長の合法PVだけでは採用しない。旧応手の短縮が完成証明で確認できた場合だけ印を付ける。
  if (candidate_valid && PvWorkBudget::NormalEnabled() && selected_root_result &&
      !HasAuditedPvTie(*next_root_result, *selected_root_result)) {
    core_.Certified().AuditCertifiedReselection(n, *next_root_result, *selected_root_result, session);
  }
  if (candidate_valid) {
    iteration_witness = next_root_result->witness;
  }
  // 応手間ではAND最長を選ぶが、改善世代間では完了した短い証明候補を保存する。
  // budget中のfallback結果やstop後の候補は旧候補を置き換えない。
  // ResolveMateは完成witnessの後のrepeatで局所予算を使い切っても、そのwitnessを返す。
  // 初回の完成候補だけは実際の停止とは分け、呼出元の手順検証を通して保持する。
  const bool first_completed_fallback =
      (!last_successful_pv || replacing_fallback_seed) && next_root_result->has_witness && !core_.ShouldStop();
  const bool stopped = core_.ShouldStop() || (!first_completed_fallback && session.ResolveLimitHit());
  const bool audited_match = selected_root_result && HasAuditedPvTie(*next_root_result, *selected_root_result);
  const bool audited_checked =
      audited_match && validator && next_pv.size() == static_cast<std::size_t>(next_root_result->update.len.Len());
  const bool audited_tie = audited_checked && ValidateAuditedPvTie(*next_root_result, *selected_root_result, validator);
  validator_checked = validator_checked || audited_checked;
  const auto terminal_tie = !stopped && selected_root_result
                                ? CompareStrictPvTie(n, *next_root_result, *selected_root_result, validator)
                                : PvTerminalTieQuality::kUnverified;
  validator_checked = validator_checked || terminal_tie != PvTerminalTieQuality::kUnverified;
  // 手数・駒余りが同じなら、最初に分かれる手が成・不成だけの違いのとき成を優先する。
  const bool promotion_tie = !replacing_fallback_seed && candidate_valid && last_successful_pv &&
                             PrefersPromotionAtFirstDifference(next_pv, *last_successful_pv);
  const std::optional<NodeValue> comparison_update = replacing_fallback_seed ? std::nullopt : selected_root_update;
  const bool eligible =
      !stopped && (ShouldSelectImprovedPv(*next_root_result, next_pv.size(), candidate_valid, stopped,
                                          comparison_update, audited_tie, terminal_tie, promotion_tie) ||
                   strict_display_upgrade);
  bool line_valid = candidate_valid;
  if (eligible && validator && !validator_checked) {
    validator_checked = true;
    line_valid = validator(next_pv);
  }
  const bool final_stopped = stopped ||
                             ((session.finalization_ready || session.witness_reconstruct_due) &&
                              core_.Monitor().ShouldStop(core_.ThreadId(), /*force_check=*/true)) ||
                             core_.ShouldStop();
  const bool accepted = eligible && !final_stopped && line_valid &&
                        (ShouldSelectImprovedPv(*next_root_result, next_pv.size(), line_valid, final_stopped,
                                                comparison_update, audited_tie, terminal_tie, promotion_tie) ||
                         strict_display_upgrade);
  if (trace_enabled && selected_root_result && next_root_result->witness && selected_root_result->witness) {
    auto next = next_root_result->witness;
    auto old = selected_root_result->witness;
    while (next && old && next->Context() == old->Context() && next->GetMove() == old->GetMove()) {
      next = next->Next();
      old = old->Next();
    }
  }
  core_.TracePvSelectionCandidate(n, trace_enabled, "improvement", iteration_state.root_generation, *next_root_result,
                                  next_pv, candidate_valid, accepted, selected_root_update);
  return RefinementCandidateVerdict{
      std::move(next_pv),        accepted, final_stopped, line_valid, validator_checked, candidate_strict,
      candidate_capture_terminal};
}

RefinementFlow RefineStage::AdoptRefinementCandidate(ConstructPvFrame& f,
                                                     RefinementIteration& it,
                                                     const RefinementCandidateVerdict& v) {
  auto& completed_pv_work_cap = f.request.completed_pv_work_cap;
  auto& n = f.n;
  auto& completed_on_stop = f.outputs.completed_on_stop;
  auto& max_len = f.request.max_len;
  auto& shared_completed_node_end = f.request.shared_completed_node_end;
  auto& validator = f.request.validator;
  auto& exit_reason = f.exit_reason;
  auto& session = f.session;
  auto& last_successful_pv = f.last_successful_pv;
  auto& selected_root_update = f.selected_root_update;
  auto& selected_root_result = f.selected_root_result;
  auto& selected_line_validated = f.selected_line_validated;
  auto& selected_strict = f.selected_strict;
  auto& selected_capture_terminal = f.selected_capture_terminal;
  auto& continuation_active = f.continuation_active;
  auto& previous_root_unimproved = f.previous_root_unimproved;
  const auto iteration = it.iteration;
  auto& candidate_valid = it.candidate_valid;
  auto& next_root_result = it.next_root_result;
  const MovesFromRoot& next_pv = v.next_pv;
  const bool accepted = v.accepted;
  const bool final_stopped = v.final_stopped;
  const bool line_valid = v.line_valid;
  const bool validator_checked = v.validator_checked;
  const bool candidate_strict = v.candidate_strict;
  const bool candidate_capture_terminal = v.candidate_capture_terminal;
  previous_root_unimproved =
      !accepted && !final_stopped && candidate_valid && validator_checked && line_valid &&
      next_root_result->has_witness && next_root_result->update.pn == 0 &&
      next_root_result->update.repetition_start == kMaxDepthFromRoot && selected_root_update &&
      ComparePvCandidate(PvSide::kAttacker, next_root_result->update.len, next_root_result->update.effective_unused,
                         selected_root_update->len, selected_root_update->effective_unused) != PvOrder::kLhsBetter;
  // 検証済みの短縮を保存した場合だけ、既存有限反復の残枠で次の再構築へ進む。
  // 次段ShortenMateは予約停止のままで、時計・総node枠・反復数を復活させない。
  const bool continue_reconstruct = session.witness_reconstruct_due && !session.finalization_ready && accepted &&
                                    validator_checked && line_valid && last_successful_pv &&
                                    next_pv.size() < last_successful_pv->size();
  const bool extra_shortening = session.root_work_owner && session.quality_config.requested && accepted &&
                                validator_checked && line_valid && next_root_result->update.effective_unused == 0 &&
                                last_successful_pv && next_pv.size() < last_successful_pv->size();
  if (accepted) {
    const bool replaced_fallback_seed = last_successful_pv && !selected_root_result;
    last_successful_pv = next_pv;
    selected_root_update = next_root_result->update;
    selected_root_result = next_root_result;
    selected_line_validated = validator_checked && line_valid;
    if (replaced_fallback_seed && f.outputs.fallback_pv_seeded) {
      *f.outputs.fallback_pv_seeded = false;
    }
    if (replaced_fallback_seed && f.outputs.repair_walk_pv_seeded) {
      *f.outputs.repair_walk_pv_seeded = false;
    }
    CapturePvStopCertificate(completed_on_stop, validator, n, max_len);
    if (f.request.on_progress && !core_.ShouldStop()) {
      f.request.on_progress(next_pv);
    }
    EnablePvContinuation(last_successful_pv, continuation_active, selected_line_validated);
    if (session.quality_config.requested) {
      selected_strict = candidate_strict || (validator && line_valid && IsStrictPvTerminal(n, next_pv));
      selected_capture_terminal = candidate_capture_terminal;
    }
    UpdateWitnessReconstructReady(session, last_successful_pv, selected_root_result, selected_line_validated,
                                  continuation_active);
    if (extra_shortening && selected_strict) {
      session.refinement.strict_zero_shortened = true;
    }
    if (extra_shortening && selected_strict && !session.certified_frontier.deferred) {
      session.post_adoption_extra_shorten.Arm(
          PvWorkBudget::ExtraShorten::NodeLimitFor(session.certified_repair_witness_reserve));
    }
  }
  if (core_.Reporter() && session.quality_config.requested) {
    auto stream = core_.Reporter()->DiagStream();
    stream << "pv repair frontier result iteration=" << iteration << " accepted=" << accepted
           << " deferred=" << session.certified_frontier.deferred
           << " selected_len=" << (last_successful_pv ? last_successful_pv->size() : 0)
           << " certified_repair_calls=" << session.certified_repair_calls << " moves=";
    if (last_successful_pv) {
      for (const auto move : *last_successful_pv) {
        stream << move << ",";
      }
    }
  }
  // 通常改善の進行中は既存の比較順を維持する。検証済み駒余りPVが停滞してから、
  // 次の既存反復の残予算だけで実捕獲依存を補う。総枠や反復回数は増やさない。
  if (!accepted && !final_stopped && selected_line_validated && selected_root_update &&
      selected_root_update->effective_unused > 0) {
    session.native_capture_repair = true;
  }
  if (accepted) {
    UpdateStrictZeroSelection(max_len, n, session, last_successful_pv, selected_root_update, selected_line_validated,
                              selected_strict);
    ArmCompletedPvNodeEnd(completed_pv_work_cap, shared_completed_node_end, session);
  }
  if (accepted && HasReachedRefinementGoal(validator, n, last_successful_pv, selected_root_update)) {
    exit_reason = PvExitReason::kRefinementGoal;
    return RefinementFlow::kExit;
  }
  if (session.finalization_due || (session.witness_reconstruct_due && !continue_reconstruct)) {
    exit_reason = accepted ? PvExitReason::kFinalizedBeforeDeadline : PvExitReason::kFinalizationKeptValidatedFallback;
    return RefinementFlow::kExit;
  }
  return RefinementFlow::kProceed;
}

void RefineStage::ReconstructStrictDisplayAfterRefinement(ConstructPvFrame& f) {
  auto& n = f.n;
  auto& max_len = f.request.max_len;
  auto& validator = f.request.validator;
  auto& session = f.session;
  auto& last_successful_pv = f.last_successful_pv;
  auto& selected_root_update = f.selected_root_update;
  auto& selected_strict = f.selected_strict;
  auto& initial_validated_len = f.initial_validated_len;
  auto& strict_display_reconstruct_attempted = f.strict_display_reconstruct_attempted;
  auto& refinement_iterations = f.refinement_iterations;
  if (!strict_display_reconstruct_attempted && !core_.PvTt().StrictDisplay().reconstruct && session.root_work_owner &&
      session.quality_config.requested && f.selected_line_validated && !selected_strict && selected_root_update &&
      selected_root_update->effective_unused == 0 && initial_validated_len &&
      refinement_iterations < f.iteration_limit && !session.ResolveLimitHit() && !core_.ShouldStop() &&
      !PvMemoryBudget::LimitHit()) {
    ++refinement_iterations;
    const auto reconstructed =
        ReconstructStrictDisplay(n, max_len, session, last_successful_pv, strict_display_reconstruct_attempted);
    bool accepted = false;
    if (reconstructed && reconstructed->has_witness && reconstructed->update.pn == 0 &&
        reconstructed->update.effective_unused == 0 && reconstructed->update.repetition_start == kMaxDepthFromRoot) {
      const auto line = MovesFromWitness(*reconstructed);
      // 認証済みの即取り終端は合駒を除いた正しい詰みなので、strict表示は同長以下のときだけ採る。旧候補が非strictの
      // ときに採った手順は未認証なのでここで認証する。メモ定義の反復を戻したときも、変わったTTから長い手順を読み得る。
      const bool within_selected =
          (last_successful_pv && line.size() <= last_successful_pv->size()) ||
          (!f.selected_capture_terminal && !session.memo_root.probe_restored &&
           !(last_successful_pv && HasCertifiedCaptureMateTerminal(
                                       n, *last_successful_pv, [this] { return !core_.ShouldStop(); }, nullptr,
                                       core_.RedundantInterpositionEnabled())));
      if (line.size() == static_cast<std::size_t>(reconstructed->update.len.Len()) &&
          line.size() <= *initial_validated_len && within_selected && validator && validator(line) &&
          IsStrictPvTerminal(n, line)) {
        bool actual_zero = false;
        {
          const auto scope = RollForwardScoped(n, Span<const Move>{line.empty() ? nullptr : &line[0], line.size()});
          actual_zero = Count(n.OrHand()) == 0;
        }
        accepted = actual_zero && !core_.ShouldStop() && !session.ResolveLimitHit() && !PvMemoryBudget::LimitHit();
        if (accepted) {
          last_successful_pv = line;
          selected_root_update = reconstructed->update;
          f.selected_root_result = reconstructed;
          selected_strict = true;
          f.selected_capture_terminal = false;
          CapturePvStopCertificate(f.outputs.completed_on_stop, validator, n, max_len);
        }
      }
    }
  }
}

void RefineStage::MeasureAndSeedCertificates(ConstructPvFrame& f) {
  auto& n = f.n;
  auto& audited_root_pv = f.outputs.audited_root_pv;
  auto& root_baseline = f.request.root_baseline;
  auto& validator = f.request.validator;
  auto& session = f.session;
  auto& root_result = f.root_result;
  auto& last_successful_pv = f.last_successful_pv;
  auto& selected_root_update = f.selected_root_update;
  auto& selected_root_result = f.selected_root_result;
  auto& selected_line_validated = f.selected_line_validated;
  auto& selected_strict = f.selected_strict;
  auto& refinement_iterations = f.refinement_iterations;
  bool current_certificate_seeded = false;
  // 分岐監査が一度も読まなかった短い一致線だけ、同じ最終監査枠で完成Hを一回取得する。
  // 先の監査枠は復活させず、取得後も既存ResolveMate・全AND再選監査・採用条件へ戻す。
  if (!current_certificate_seeded && session.root_work_owner && PvWorkBudget::Active() &&
      session.quality_config.requested && selected_line_validated && selected_strict && selected_root_update &&
      selected_root_update->effective_unused == 0 && root_result && selected_root_result &&
      session.post_adoption_extra_shorten.Exhausted() && session.finalization_audit_read_calls == 0 &&
      refinement_iterations < f.iteration_limit && !session.ResolveLimitHit() && !core_.ShouldStop() &&
      !PvMemoryBudget::LimitHit() &&
      PvWorkBudget::HasNodeRoom(session.finalization_audit_read_nodes, 0,
                                PvWorkBudget::Get(PvLimit::kFinalizationNodes)) &&
      session.certified_repair_calls < session.certified_repair_call_limit && !session.TtWitnessReadsExhausted() &&
      core_.RemainingPvWork() > session.certified_repair_witness_reserve) {
    const auto started_nodes = core_.Monitor().NodeCount();
    const auto initial_audit_nodes = session.finalization_audit_read_nodes;
    // helperの履歴歩行も同じ枠へ精算する。reader内の課金分を再加算しない。
    const auto sync_nodes = [&] {
      session.finalization_audit_read_nodes =
          PvWorkBudget::End(initial_audit_nodes, core_.Monitor().NodeCount() - started_nodes);
    };
    const auto account_walk = Defer(sync_nodes);
    const auto stopped = [&] {
      sync_nodes();
      return core_.ShouldStop() || PvMemoryBudget::LimitHit() ||
             !PvWorkBudget::HasNodeRoom(session.finalization_audit_read_nodes, 0,
                                        PvWorkBudget::Get(PvLimit::kFinalizationNodes)) ||
             session.certified_repair_calls >= session.certified_repair_call_limit ||
             session.TtWitnessReadsExhausted() || core_.RemainingPvWork() <= session.certified_repair_witness_reserve;
    };
    ++refinement_iterations;  // 失敗した取得も残り反復を消費し、補充しない。
    current_certificate_seeded = CompleteSamePvSelectedDefenses(
        n, *root_result, *selected_root_result,
        [&](const Node& current, MateLen limit) {
          return core_.Certified().LookupCompletedPvDefense(current, limit, session, true);
        },
        stopped);
    sync_nodes();
  }
  if (current_certificate_seeded && selected_root_update && selected_root_result && !core_.ShouldStop()) {
    session.trace.stage = "current_certificate_resolve_mate";
    session.resolve_mate_call_limit = PvWorkBudget::Get(PvLimit::kResolveCalls);
    session.stops.Set(PvStopReason::kResolveMateCalls, false);
    session.stops.Set(PvStopReason::kTtWitnessReads, false);
    ++session.tt_witness_epoch;
    // 完成証明の追加前に物化した候補上界は再利用せず、既存lookupで再比較する。
    session.tt_witness_materialized_lookups.clear();
    std::optional<MateResolution> reconstructed;
    {
      auto old_consume = std::move(core_.PvTt().CertifiedSeedRecompareConsume());
      core_.PvTt().CertifiedSeedRecompareConsume() = [&] {
        if (core_.ShouldStop() || session.TtWitnessReadsExhausted()) {
          session.stops.SetIf(PvStopReason::kTtWitnessReads, session.TtWitnessReadsExhausted());
          return false;
        }
        ++session.stats.tt_witness_read_calls;
        return true;
      };
      const auto restore = Defer([&] { core_.PvTt().CertifiedSeedRecompareConsume() = std::move(old_consume); });
      reconstructed = resolve_.ResolveMate(n, selected_root_update->len, session);
    }
    bool accepted = false;
    if (reconstructed && reconstructed->has_witness) {
      const auto pv = MovesFromWitness(*reconstructed);
      const bool valid = validator && validator(pv) && IsStrictPvTerminal(n, pv) &&
                         (core_.PvTt().CertifiedRepair().rule_proofs.empty() ||
                          HasStrictPvRuleDisplay(n, *reconstructed, [this] { return !core_.ShouldStop(); }));
      if (valid) {
        core_.Certified().AuditCertifiedReselection(n, *reconstructed, *selected_root_result, session);
      }
      const bool audit = valid && HasAuditedPvTie(*reconstructed, *selected_root_result) &&
                         ValidateAuditedPvTie(*reconstructed, *selected_root_result, validator);
      const auto terminal = CompareStrictPvTie(n, *reconstructed, *selected_root_result, validator);
      accepted = ShouldSelectImprovedPv(*reconstructed, pv.size(), valid,
                                        ((session.finalization_ready || session.witness_reconstruct_due) &&
                                         core_.Monitor().ShouldStop(core_.ThreadId(), /*force_check=*/true)) ||
                                            core_.ShouldStop() || session.ResolveLimitHit(),
                                        selected_root_update, audit, terminal);
      if (accepted) {
        if (audit && root_baseline && audited_root_pv && !core_.ShouldStop() &&
            IsAuditedRootReselection(*reconstructed, *selected_root_result, *root_baseline, validator) &&
            !core_.ShouldStop()) {
          *audited_root_pv = pv;
        }
        last_successful_pv = pv;
        selected_root_update = reconstructed->update;
        selected_root_result = reconstructed;
      }
    }
  }
}

PvNodePtr<const PvWitnessNode> RefineStage::FindEqualRootAlternative(Node& n,
                                                                     PvConstructionSession& session,
                                                                     const MateResolution& selected) {
  if (n.GetNodeType() != NodeType::kOrNode || !selected.has_witness || !selected.witness || selected.update.pn != 0 ||
      selected.update.repetition_start != kMaxDepthFromRoot || selected.update.len <= MateLen{1}) {
    return {};
  }
  const Move selected_move = selected.witness->GetMove();
  // ResolveMateAnd が同じ深さの候補 buffer を使い直すので、先に手と TT の値を写す。
  std::vector<std::pair<Move, LookupEntry>> alternatives;
  for (const ResolveCandidate& candidate : ResolveCandidates(n, session.scratch)) {
    if (candidate.move == selected_move || candidate.lookup.repetition_start < kMaxDepthFromRoot) {
      continue;
    }
    const auto entry = core_.PvTt().LookupProtectedEntryAfter(n, candidate.move);
    // TT の最良の値は短い witness を持つ証明より長いことがあるため、kShortenAndLenSlack 手まで長い手も試す。
    // ただし採用する witness は同手数の手だけを使う。
    if (!entry || entry->pn != 0 || entry->repetition_start != kMaxDepthFromRoot ||
        entry->len + 1 < selected.update.len || entry->len + 1 > selected.update.len + kShortenAndLenSlack) {
      continue;
    }
    alternatives.emplace_back(candidate.move, *entry);
  }
  std::stable_sort(alternatives.begin(), alternatives.end(),
                   [](const auto& lhs, const auto& rhs) { return lhs.second.len < rhs.second.len; });
  for (const auto& [move, entry] : alternatives) {
    if (core_.ShouldStop()) {
      break;
    }
    std::optional<MateResolution> child;
    {
      const auto move_scope = n.DoMoveScoped(move);
      child = resolve_.ResolveMateAnd(n, entry.len, session, /*require_witness=*/true);
    }
    if (!child || !child->has_witness || child->update.pn != 0 || child->update.repetition_start != kMaxDepthFromRoot ||
        child->update.len + 1 != selected.update.len) {
      continue;
    }
    const auto value = MakeProvenOrNodeValue(n, move, LookupEntry{child->update, true});
    const auto alternative = PrependPvWitness(n, value, move, child->witness);
    if (alternative.has_witness) {
      return alternative.witness;
    }
  }
  return {};
}

}  // namespace komori::search
