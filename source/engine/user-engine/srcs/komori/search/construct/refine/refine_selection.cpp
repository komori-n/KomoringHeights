#include <algorithm>
#include <cstdlib>
#include <memory>
#include <utility>

#include "komori/search/construct/display/display_stage.hpp"
#include "komori/search/construct/port/pv_construction_session.hpp"
#include "komori/search/construct/refine/refine_stage.hpp"
#include "komori/search/construct/resolve/resolve_stage.hpp"
#include "komori/search/construct/shorten/shorten_stage.hpp"
#include "komori/search/pv/budget/memory_budget.hpp"
#include "komori/search/pv/budget/work_budget.hpp"
#include "komori/search/pv/certificate/interposition_certificate.hpp"
#include "komori/search/pv/certificate/proof_certificate_reader.hpp"
#include "komori/search/pv/certificate/selection_compare.hpp"
#include "komori/search/pv/rule/validation.hpp"
#include "komori/shogi/hands.hpp"
#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/node.hpp"
#include "komori/shogi/typedefs.hpp"

namespace komori::search {

std::uint64_t RefineStage::PublishCompletedPvNodeEnd(std::atomic<std::uint64_t>* shared, std::uint64_t node_end) {
  if (!shared) {
    return node_end;
  }
  auto previous = shared->load(std::memory_order_relaxed);
  while ((previous == 0 || node_end < previous) &&
         !shared->compare_exchange_weak(previous, node_end, std::memory_order_relaxed)) {
  }
  return previous == 0 ? node_end : std::min(previous, node_end);
}

// 停止後に採用する手順は、現在の履歴で全合法応手を読んだ証明から得る。
// ResolveMate の線形 witness や TT の proven 値だけでは全応手の証明にならない。
void RefineStage::CapturePvStopCertificate(std::optional<MovesFromRoot>* completed_on_stop,
                                           const PvValidator& validator,
                                           Node& n,
                                           MateLen max_len) {
  if (!completed_on_stop || *completed_on_stop || !validator || !n.HasReceiptSupportedHistory() ||
      n.RepetitionStartOrInferior() || core_.Monitor().ShouldStop(core_.ThreadId(), true)) {
    return;
  }
  const auto certificate_start_nodes = core_.Monitor().NodeCount();
  PvProofCertificateReadStatus status;
  PvProofCertificateReadDiagnostics diagnostics;
  const auto consume = [&] {
    return !core_.Monitor().ShouldStop(core_.ThreadId(), true) && !PvMemoryBudget::LimitHit();
  };
  const auto proof = ReadCurrentTtPvProofCertificate(n, core_.Tt(), max_len, consume, status, diagnostics,
                                                     kPvProofCertificateNodeLimit);
  if (proof && HasCompletedPvProofRootContract(n, *proof, max_len, std::nullopt, kPvProofCertificateNodeLimit)) {
    const auto pv = MovesFromWitness(proof->resolution);
    if (validator(pv) && IsStrictPvTerminal(n, pv) && consume()) {
      *completed_on_stop = pv;
    }
  }
  if (core_.Reporter()) {
    core_.Reporter()->DiagStream() << "pv stop certificate completed=" << completed_on_stop->has_value()
                                   << " reason=" << status.reason << " start_nodes=" << certificate_start_nodes;
  }
}

bool RefineStage::HasReachedRefinementGoal(const PvValidator& validator,
                                           Node& n,
                                           std::optional<MovesFromRoot>& last_successful_pv,
                                           std::optional<NodeValue>& selected_root_update) {
  const auto& refinement_max_len = core_.OptionalPvRefinementMaxLen();
  return refinement_max_len && IsRefinementGoalPv(validator, n, last_successful_pv, selected_root_update,
                                                  static_cast<std::size_t>(refinement_max_len->Len()));
}

bool RefineStage::IsRefinementGoalPv(const PvValidator& validator,
                                     Node& n,
                                     const std::optional<MovesFromRoot>& pv,
                                     const std::optional<NodeValue>& update,
                                     std::size_t max_len) {
  if (!update || update->effective_unused != 0 || !pv || pv->size() > max_len || !validator || core_.ShouldStop() ||
      !validator(*pv) || !ValidatePvSuffix(n, *pv, nullptr)) {
    return false;
  }
  const auto undo = RollForwardScoped(n, Span<const Move>{pv->empty() ? nullptr : &(*pv)[0], pv->size()});
  return n.GetNodeType() == NodeType::kAndNode && n.Pos().in_check() && n.Pos().is_mated() && Count(n.OrHand()) == 0;
}

void RefineStage::ExportOrdinaryPvResult(std::shared_ptr<const PvOrdinaryRuleResult>* ordinary_result,
                                         const PvValidator& validator,
                                         Node& n,
                                         PvConstructionSession& session,
                                         std::optional<MovesFromRoot>& last_successful_pv,
                                         std::optional<NodeValue>& selected_root_update,
                                         std::optional<MateResolution>& selected_root_result) {
  if (ordinary_result && validator && selected_root_update && selected_root_result &&
      selected_root_result->has_witness && selected_root_result->witness && last_successful_pv &&
      !last_successful_pv->empty() && !core_.ShouldStop() && !session.ResolveLimitHit() &&
      !PvMemoryBudget::LimitHit() && n.HasReceiptSupportedHistory() && validator(*last_successful_pv) &&
      IsStrictValidPv(n, *last_successful_pv)) {
    const auto& a = selected_root_result->update;
    const auto& b = *selected_root_update;
    const auto& c = selected_root_result->witness->Update();
    const bool same = a.hand == b.hand && a.len == b.len && a.unused == b.unused &&
                      a.effective_unused == b.effective_unused && a.pn == b.pn && a.dn == b.dn &&
                      a.repetition_start == b.repetition_start;
    const bool root_same = a.hand == c.hand && a.len == c.len && a.unused == c.unused &&
                           a.effective_unused == c.effective_unused && a.pn == c.pn && a.dn == c.dn &&
                           a.repetition_start == c.repetition_start;
    if (same && root_same && a.pn == 0 && a.dn == kInfinitePnDn && a.len > MateLen::Zero() &&
        a.len < MateLen::MaxLen() && a.repetition_start == kMaxDepthFromRoot &&
        a.len.Len() == last_successful_pv->size() && hand_is_equal_or_superior(n.OrHand(), a.hand) &&
        selected_root_result->witness->Context() == WitnessContext(n) &&
        selected_root_result->witness->GetMove() == (*last_successful_pv)[0]) {
      auto ordinary = MakePvMemoryOwned<PvOrdinaryRuleResult>(sizeof(PvOrdinaryRuleResult) + 96);
      if (ordinary && ordinary->sfen_.assign(n.Pos().sfen()) &&
          ordinary->history_.assign(n.MovesFromStart().begin(), n.MovesFromStart().end()) &&
          ordinary->modes_.assign(n.RepetitionModesFromStart().begin(), n.RepetitionModesFromStart().end())) {
        ordinary->context_ = WitnessContext(n);
        ordinary->update_ = a;
        ordinary->witness_ = selected_root_result->witness;
        ordinary->owner_ = n.ReceiptOwnerIdentity();
        *ordinary_result = std::move(ordinary);
      }
    }
  }
  return;
}

// 初回も改善後も、元探索の上界以内のstrict・実余0表示を検証して取得方針へ渡す。
// 子H・全応手証明・最短性は作らず、通常比較と合駒後の子依存は引き続き取得する。
void RefineStage::UpdateStrictZeroSelection(MateLen max_len,
                                            Node& n,
                                            PvConstructionSession& session,
                                            std::optional<MovesFromRoot>& last_successful_pv,
                                            std::optional<NodeValue>& selected_root_update,
                                            bool& selected_line_validated,
                                            bool& selected_strict) {
  if (session.strict_zero_selected || !session.root_work_owner || !PvWorkBudget::NormalEnabled() ||
      !selected_line_validated || !selected_strict || !selected_root_update ||
      selected_root_update->effective_unused != 0 || max_len >= MateLen::MaxLen() ||
      selected_root_update->len > max_len || !last_successful_pv || core_.ShouldStop()) {
    return;
  }
  const auto undo = RollForwardScoped(
      n,
      Span<const Move>{last_successful_pv->empty() ? nullptr : &(*last_successful_pv)[0], last_successful_pv->size()});
  session.strict_zero_selected = n.GetNodeType() == NodeType::kAndNode && n.Pos().in_check() && n.Pos().is_mated() &&
                                 Count(n.OrHand()) == 0 && !core_.ShouldStop();
}

void RefineStage::ArmCompletedPvNodeEnd(bool completed_pv_work_cap,
                                        std::atomic<std::uint64_t>* shared_completed_node_end,
                                        PvConstructionSession& session) {
  if (!completed_pv_work_cap || core_.CompletedPvNodeEnd() || !session.strict_zero_selected) {
    return;
  }
  const auto now = core_.Monitor().NodeCount();
  const auto shared_node_end = PublishCompletedPvNodeEnd(
      shared_completed_node_end, PvWorkBudget::End(now, PvWorkBudget::Get(PvLimit::kRepairNodes)));
  // 完成PV以後のShortenMate追加仕事を、初回とrootで共有するnode枠に収める。
  core_.CompletedPvNodeEnd() =
      std::min(shared_node_end, PvWorkBudget::End(now, PvWorkBudget::Get(PvLimit::kOptionalCompletedNodes)));
}

std::optional<MateResolution> RefineStage::ReconstructStrictDisplay(Node& n,
                                                                    MateLen max_len,
                                                                    PvConstructionSession& session,
                                                                    std::optional<MovesFromRoot>& last_successful_pv,
                                                                    bool& strict_display_reconstruct_attempted) {
  strict_display_reconstruct_attempted = true;
  const auto old_strict_display =
      std::exchange(core_.PvTt().StrictDisplay(), StrictDisplayState{true, n.GetDepth(), max_len});
  session.complete_chain_failures.clear();
  session.tt_witness_materialized_lookups.clear();
  ++session.tt_witness_epoch;
  const auto restore = Defer([&] {
    core_.PvTt().StrictDisplay() = old_strict_display;
    session.complete_chain_failures.clear();
    session.tt_witness_materialized_lookups.clear();
    ++session.tt_witness_epoch;
  });
  auto resolution = resolve_.ResolveMate(n, max_len, session);
  if (resolution && resolution->update.effective_unused == 0 &&
      HasStrictPvRuleDisplay(n, *resolution, [this] { return !core_.ShouldStop(); })) {
    return resolution;
  }
  const auto original = core_.PvTt().CertifiedRepair().FindActualRoot(WitnessContext(n), max_len);
  if (!original || !last_successful_pv || core_.ShouldStop() || session.ResolveLimitHit()) {
    return resolution;
  }
  const auto started = core_.Monitor().NodeCount();
  const auto initial = session.finalization_audit_read_nodes;
  const auto account = Defer([&] {
    session.finalization_audit_read_nodes = PvWorkBudget::End(initial, core_.Monitor().NodeCount() - started);
  });
  bool stopped = false;
  std::uint64_t reads = 0;
  const auto consume = [&] {
    stopped = stopped || reads >= session.certified_repair_certificate_limit || core_.ShouldStop() ||
              PvMemoryBudget::LimitHit() ||
              !PvWorkBudget::HasNodeRoom(initial, core_.Monitor().NodeCount() - started,
                                         PvWorkBudget::Get(PvLimit::kFinalizationNodes)) ||
              session.certified_repair_calls >= session.certified_repair_call_limit ||
              session.TtWitnessReadsExhausted();
    if (stopped) {
      return false;
    }
    ++reads;
    ++session.certified_repair_calls;
    ++session.finalization_audit_read_calls;
    ++session.stats.tt_witness_read_calls;
    return true;
  };
  const auto capacity = PvWorkBudget::ProofCapacity(n.GetDepth(), session.certified_repair_proof_bytes,
                                                    session.certified_repair_certificate_limit);
  std::uint64_t fresh = 0;
  PvProofCertificateReadStatus status;
  std::optional<PvProofCertificate> completed;
  {
    PvWorkBudget::FreshHScope reservation{capacity, fresh};
    completed = ReadStrictPvDisplayRepair(n, original, *last_successful_pv, max_len, consume, status,
                                          session.certified_repair_certificate_limit);
  }
  session.certified_repair_proof_bytes += fresh * PvWorkBudget::kBytesPerActualNode;
  bool retained = false;
  if (completed && !stopped) {
    auto rule = MakePvMemoryOwned<PvRuleProofNode>(sizeof(PvRuleProofNode) + 96);
    if (rule) {
      rule->actual_root = completed->root;
      rule->rule_upper = completed->resolution.update.len;
      rule->projection = completed->resolution;
      const auto verified = VerifyPvRuleProof(n, rule, consume);
      retained = verified && !stopped && core_.PvTt().CertifiedRepair().RetainRule(n, rule, consume);
      if (retained) {
        resolution = completed->resolution;
      }
    }
  }
  return resolution;
}

void RefineStage::EnablePvContinuation(std::optional<MovesFromRoot>& last_successful_pv,
                                       bool& continuation_active,
                                       bool validated) {
  if (continuation_active || !validated || !last_successful_pv || core_.ShouldStop()) {
    return;
  }
  // 検証済み完成手順を保持できる場合だけ局所停止を有効にし、改善による時計延長はしない。
  continuation_active = true;
  if (core_.Reporter()) {
    core_.Reporter()->DiagStream() << "pv continuation budget global_remaining_ms="
                                   << core_.Monitor().RemainingMs(core_.ThreadId());
  }
}

// 駒余り削減中の詰み探索は従来の予算を維持する。余りなしの保存候補だけ再構築枠を予約する。
void RefineStage::UpdateWitnessReconstructReady(PvConstructionSession& session,
                                                std::optional<MovesFromRoot>& last_successful_pv,
                                                std::optional<MateResolution>& selected_root_result,
                                                bool& selected_line_validated,
                                                bool& continuation_active) {
  session.witness_reconstruct_ready =
      session.witness_reconstruct_ready ||
      (continuation_active && selected_line_validated && selected_root_result && selected_root_result->has_witness &&
       selected_root_result->witness && selected_root_result->update.pn == 0 &&
       selected_root_result->update.effective_unused == 0 &&
       selected_root_result->update.repetition_start == kMaxDepthFromRoot && last_successful_pv &&
       selected_root_result->update.len >= MateLen::Zero() &&
       last_successful_pv->size() == static_cast<std::size_t>(selected_root_result->update.len.Len()));
}

}  // namespace komori::search
