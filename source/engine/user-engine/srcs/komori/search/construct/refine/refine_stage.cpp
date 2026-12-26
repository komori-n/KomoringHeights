#include "komori/search/construct/refine/refine_stage.hpp"

#include <algorithm>
#include <cstdlib>
#include <limits>
#include <utility>
#include <vector>

#include "komori/search/construct/display/display_stage.hpp"
#include "komori/search/construct/port/pv_construction_session.hpp"
#include "komori/search/construct/resolve/resolve_stage.hpp"
#include "komori/search/construct/shorten/shorten_stage.hpp"
#include "komori/search/pv/budget/memory_budget.hpp"
#include "komori/search/pv/certificate/selection_compare.hpp"
#include "komori/search/pv/rule/validation.hpp"
#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/node.hpp"
#include "komori/shogi/typedefs.hpp"

namespace komori::search {
namespace {
/// 選んだ手順の手数から根のメモ定義の手数を引いた値。手数が未確認なら値を持たない。
std::optional<int> MemoRootLenExcess(const PvConstructionSession& session, const std::optional<MovesFromRoot>& pv) {
  if (session.memo_root.root_len <= 0 || !pv) {
    return std::nullopt;
  }
  return static_cast<int>(pv->size()) - session.memo_root.root_len;
}
}  // namespace

class PvConstructionIterationScope {
 public:
  PvConstructionIterationScope(std::vector<PvConstructionIterationState>& states,
                               PvConstructionIterationState& state,
                               bool& witness_constructed)
      : states_{states}, state_{state}, witness_constructed_{witness_constructed} {}

  ~PvConstructionIterationScope() {
    if (IsCompletedPvConstructionIteration(state_, witness_constructed_)) {
      states_.push_back(state_);
    }
  }

 private:
  std::vector<PvConstructionIterationState>& states_;
  PvConstructionIterationState& state_;
  bool& witness_constructed_;
};

// 8275af4de 時点で行数の上限を超えていた既存関数。分割は別課題。
// NOLINTNEXTLINE(readability-function-size)
void RefineStage::RefinePvConstruction(ConstructPvFrame& f,
                                       std::uint32_t first_iteration,
                                       std::uint32_t end_iteration) {
  auto& n = f.n;
  auto& selected_unused = f.outputs.selected_unused;
  auto& max_len = f.request.max_len;
  auto& validator = f.request.validator;
  auto& ordinary_result = f.outputs.ordinary_result;
  auto& work_scope = f.work_scope;
  auto& exit_reason = f.exit_reason;
  auto& session = f.session;
  auto& trace_enabled = f.trace_enabled;
  auto& root_update = f.root_update;
  auto& last_successful_pv = f.last_successful_pv;
  auto& selected_root_update = f.selected_root_update;
  auto& selected_root_result = f.selected_root_result;
  auto& iteration_witness = f.iteration_witness;
  auto& selected_line_validated = f.selected_line_validated;
  auto& iteration_states = f.iteration_states;
  auto& next_root_generation = f.next_root_generation;
  auto& actual_progress_pending = f.actual_progress_pending;
  auto& refinement_iterations = f.refinement_iterations;
  auto& restored_display = f.restored_display;
  // 根の通常工程に限り、前段で選択PVの手数か駒余りが改善した間は最終段を後ろへずらす。
  // メモ定義の判定を使わない問題では、代替手を探し残した間もずらす。使う問題でずらすと、判定の段が遅れて短い手順へ届かなくなる。
  // 遅延 frontier を譲った段の後はずらさない。ずらすと最終段の扱いが変わり、譲った後の修復が足りなくなる。
  // 最終段判定（f.iteration_limit）も一緒にずらし、延長した最後の段だけを最終段として扱う。
  const bool extendable = session.root_work_owner && pv_iteration_extend_max_ > end_iteration;
  bool previous_iteration_improved = false;
  // 同じ frontier で止まったときに一度だけ修復の対象にする、同手数の別の根の手の witness。
  PvNodePtr<const PvWitnessNode> equal_root_alternative;
  bool equal_root_alternative_tried = false;
  std::optional<MemoExactProbeSnapshot> before_memo_probe;
  // 通常の反復も、構築の根の手ごとの旧メモ定義の反復が TT に残した証明から、airsqv では短すぎる手順を読むことがある
  // (v6 default rank 4061)。そうなったら反復前の手順へ戻す。
  std::optional<MemoExactProbeSnapshot> before_refinement;
  if (display_.IsMemoConstructionRoot(f) && last_successful_pv) {
    before_refinement.emplace(display_.TakeSelectionSnapshot(f));
  }
  std::uint32_t memo_extra_iterations = 0;
  const std::uint32_t memo_extra_iterations_max =
      pre_pv_proof_shortened_ ? kMemoExactProbeExtraIterationsAfterPrePvProof : kMemoExactProbeExtraIterations;
  const auto restore_memo_probe_running =
      Defer([this, old = core_.PvTt().MemoExactProbeRunning()] { core_.PvTt().MemoExactProbeRunning() = old; });
  const auto start_memo_exact_probe = [&](std::uint32_t iteration) {
    return display_.StartMemoExactProbe(f, before_memo_probe, iteration, end_iteration);
  };
  // 根のメモ定義の手数が分かっていれば、届くまでメモ定義の反復を足し、届いた後は反復を延ばさない。
  const auto reached_memo_len = [&] { return MemoRootLenExcess(session, last_successful_pv).value_or(1) <= 0; };
  for (std::uint32_t iteration = first_iteration; iteration < end_iteration && !core_.ShouldStop(); ++iteration) {
    if (extendable && !reached_memo_len() &&
        (previous_iteration_improved ||
         (session.alternatives_incomplete && !session.refinement.deferred_frontier_yielded &&
          !session.memo_exact_probe_undecided_drop)) &&
        iteration + 1 == end_iteration && end_iteration < pv_iteration_extend_max_) {
      ++end_iteration;
      f.iteration_limit = end_iteration;
    }
    if (f.request.yield_node_end != 0 && last_successful_pv &&
        core_.Monitor().NodeCount() >= f.request.yield_node_end) {
      exit_reason = PvExitReason::kYield;
      if (f.outputs.yielded) {
        *f.outputs.yielded = true;
      }
      break;
    }
    if (f.request.enough_len != 0 && last_successful_pv && last_successful_pv->size() <= f.request.enough_len &&
        (!f.request.enough_len_needs_goal ||
         IsRefinementGoalPv(validator, n, last_successful_pv, selected_root_update, f.request.enough_len))) {
      exit_reason = PvExitReason::kRefinementGoal;
      break;
    }
    const bool iteration_start_had_witness = static_cast<bool>(selected_root_result);
    const auto iteration_start_len =
        last_successful_pv ? last_successful_pv->size() : std::numeric_limits<std::size_t>::max();
    const auto iteration_start_unused =
        selected_root_update ? selected_root_update->effective_unused : std::numeric_limits<std::uint32_t>::max();
    const auto iteration_improved = [&] {
      const auto len = last_successful_pv ? last_successful_pv->size() : std::numeric_limits<std::size_t>::max();
      const auto unused =
          selected_root_update ? selected_root_update->effective_unused : std::numeric_limits<std::uint32_t>::max();
      return (!iteration_start_had_witness && selected_root_result) || len < iteration_start_len ||
             (len == iteration_start_len && unused < iteration_start_unused);
    };
    // 検証済み完成PVを保持した後は従来の改善経路へ戻す。総枠とstopは維持する。
    session.limit_fixed_capture_reads =
        work_scope.Owner() && n.GetDepth() > 0 && !(last_successful_pv && selected_line_validated);
    if (trace_enabled && core_.Reporter()) {
      core_.Reporter()->DiagStream() << "pv diagnostic policy phase=refine iteration=" << iteration
                                     << " owner=" << work_scope.Owner()
                                     << " has_pv=" << static_cast<bool>(last_successful_pv)
                                     << " validated=" << selected_line_validated
                                     << " limited=" << session.limit_fixed_capture_reads;
    }
    ++refinement_iterations;
    session.BeginRefinementIteration();
    if (PvMemoryBudget::LimitHit()) {
      exit_reason = PvExitReason::kPvMemoryCap;
      break;  // 最後に検証したPVと駒余りをそのまま返す。
    }
    const MateLen input_len = root_update ? root_update->len : max_len;
    std::vector<Move> frontier_pv;
    // 主探索のfrontierは手順が変われば改善余地を残す。専有refinementの収束抑止は維持する。
    if (core_.IsMainThread()) {
      for (auto item = iteration_witness; item && item->GetMove() != MOVE_NONE; item = item->Next()) {
        frontier_pv.push_back(item->GetMove());
      }
    }
    // 通常比較から持ち越した追加repairは既存の有限反復内で一度選択PVへ向ける。
    const bool previous_actual_progress = std::exchange(actual_progress_pending, false);
    const bool deferred_repair = session.certified_frontier.deferred || previous_actual_progress;
    // 同手数の別の根の手を試す段は、その手順を修復の対象にする。
    session.certified_frontier.Begin(
        session.quality_config.requested && iteration > 0 && selected_root_result
            ? (equal_root_alternative ? std::exchange(equal_root_alternative, {}) : selected_root_result->witness)
            : nullptr);
    // 同じ frontier は候補の採否によらず一度だけ再実行し、その段で子の証明が短くならなければ打ち切る。
    // 短くなるかは段を実行するまで分からないので、実行後に判定する。
    const PvConstructionIterationState* previous_iteration =
        deferred_repair ? nullptr
                        : FindPreviousPvConstructionIteration(iteration_states, input_len, root_update, frontier_pv);
    const bool repeated_frontier = previous_iteration != nullptr;
    RefinementIteration it{iteration, end_iteration,
                           PvConstructionIterationState{input_len, root_update, std::nullopt, std::nullopt,
                                                        next_root_generation++, frontier_pv}};
    const PvConstructionIterationScope iteration_scope{iteration_states, it.state, it.candidate_witness_constructed};
    const std::uint64_t shortened_before = session.shortened_complete_proofs;
    const std::uint64_t shortened_root_moves_before = session.shortened_root_move_proofs;

    PrepareRefinementSlice(f, it);
    auto flow = RunRefinementShortenStage(f, it);
    if (flow == RefinementFlow::kProceed) {
      flow = ReconstructRefinementRoot(f, it);
    }
    if (flow == RefinementFlow::kProceed) {
      flow = AdoptRefinementCandidate(f, it, EvaluateRefinementCandidate(f, it));
    }
    previous_iteration_improved = iteration_improved();
    if ((flow == RefinementFlow::kExit || iteration + 1 == end_iteration) && start_memo_exact_probe(iteration)) {
      continue;
    }
    // メモ定義の反復で縮んだ手順は、続けて縮むことがある。縮んだ間と根のメモ定義の手数に届かない間は、上限まで反復を足す。
    // 子の証明だけ縮んで根の手数が変わらない反復の後に、次の反復で根が縮むことがある(short1000 rank 324)。
    if (before_memo_probe && flow != RefinementFlow::kExit && !reached_memo_len() &&
        (previous_iteration_improved || MemoRootLenExcess(session, last_successful_pv).value_or(0) > 0) &&
        iteration + 1 == end_iteration && memo_extra_iterations < memo_extra_iterations_max) {
      ++memo_extra_iterations;
      ++end_iteration;
      f.iteration_limit = end_iteration;
    }
    if (flow == RefinementFlow::kExit) {
      break;
    }
    if (repeated_frontier && session.shortened_complete_proofs == shortened_before &&
        session.shortened_root_move_proofs == shortened_root_moves_before) {
      // 選んだ手の側で縮まなくても、同手数の別の根の手の側は縮むことがあるため、根の改善だけで一度試す。
      if (!equal_root_alternative_tried && n.GetDepth() == 0 && session.root_work_owner &&
          session.quality_config.requested && selected_root_result && iteration + 1 < end_iteration) {
        equal_root_alternative_tried = true;
        equal_root_alternative = FindEqualRootAlternative(n, session, *selected_root_result);
        if (equal_root_alternative) {
          continue;
        }
      }
      if (start_memo_exact_probe(iteration)) {
        continue;
      }
      if (session.alternatives_incomplete) {
        continue;  // 代替手を探し残した間は、反復上限まで同じ frontier から読み足す。
      }
      exit_reason = PvExitReason::kRepeatedFrontier;
      break;
    }
  }

  session.refinement.last_iteration_settled = refinement_iterations > 0 && !previous_iteration_improved;
  display_.RestoreUnshortenedMemoExactProbe(f, before_memo_probe);
  // メモ定義の証明が TT に無ければ読まない。この読みは 100 万読みまで使い、根の手の子の構築では根の PV の改善の
  // 総枠を削る(hard500 rank 195)。
  if (before_refinement && last_successful_pv && core_.Tt().MemoDefinitionProofsMayRemain() &&
      last_successful_pv->size() < before_refinement->last_successful_pv->size() &&
      display_.LineTooShort(n, *last_successful_pv)) {
    display_.RestoreSelectionSnapshot(f, *before_refinement);
  }

  if (last_successful_pv) {
    ReconstructStrictDisplayAfterRefinement(f);
    MeasureAndSeedCertificates(f);
    if (selected_unused && selected_root_update) {
      *selected_unused = selected_root_update->effective_unused;
    }
    ExportOrdinaryPvResult(ordinary_result, validator, n, session, last_successful_pv, selected_root_update,
                           selected_root_result);
    std::optional<MovesFromRoot> restored;
    restored_display = display_.FinishDisplay(f, PvDisplayPoint::kAfterRefinement, restored);
  }
}

// 保持済みの実証拠を起点に、一部だけ検査できた合駒を表示用Rへ合成する。
// 未取得の候補は既存の実応手のまま残す。規則上界は通常TTへ書かない。
void RefineStage::PrepareRefinementEntry(Node& n,
                                         const PvConstructionRequest& request,
                                         PvConstructionSession& session,
                                         RefinementEntryState& st) {
  auto& last_successful_pv = st.last_successful_pv;
  auto& selected_root_update = st.selected_root_update;
  auto& selected_root_result = st.selected_root_result;
  auto& selected_line_validated = st.selected_line_validated;
  auto& selected_strict = st.selected_strict;
  auto& initial_validated_len = st.initial_validated_len;
  auto& continuation_active = st.continuation_active;
  const MateLen max_len = request.max_len;
  selected_strict = session.quality_config.requested && selected_line_validated && !core_.ShouldStop() &&
                    IsStrictPvTerminal(n, *last_successful_pv);
  UpdateStrictZeroSelection(max_len, n, session, last_successful_pv, selected_root_update, selected_line_validated,
                            selected_strict);
  ArmCompletedPvNodeEnd(request.completed_pv_work_cap, request.shared_completed_node_end, session);
  // 主探索由来の元上界以内でstrict表示を再取得する。期待手数は参照しない。
  initial_validated_len =
      session.quality_config.requested && selected_line_validated && last_successful_pv
          ? std::optional<std::size_t>{max_len < MateLen::MaxLen()
                                           ? std::max<std::size_t>(last_successful_pv->size(),
                                                                   static_cast<std::size_t>(max_len.Len()))
                                           : last_successful_pv->size()}
          : std::nullopt;
  EnablePvContinuation(last_successful_pv, continuation_active, selected_line_validated);
  UpdateWitnessReconstructReady(session, last_successful_pv, selected_root_result, selected_line_validated,
                                continuation_active);
}

}  // namespace komori::search
