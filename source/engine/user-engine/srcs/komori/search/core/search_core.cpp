// check-file-lines: ignore 行数上限 (p99) 導入時点で超過している既存ファイル。分割は別課題。
#include "komori/search/core/search_core.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "komori/common/pv_candidate_order.hpp"
#include "komori/search/construct/port/pv_construction_session.hpp"
#include "komori/search/construct/port/pv_diagnostics.hpp"
#include "komori/search/core/busy_table.hpp"
#include "komori/search/expansion/expansion_evaluator.hpp"
#include "komori/search/expansion/local_expansion.hpp"
#include "komori/search/expansion/search_thresholds.hpp"
#include "komori/search/params/thread_initialization.hpp"
#include "komori/search/pv/budget/memory_budget.hpp"
#include "komori/search/pv/budget/work_budget.hpp"
#include "komori/search/pv/certificate/interposition_certificate.hpp"
#include "komori/search/pv/certificate/selection_compare.hpp"
#include "komori/search/pv/fail_safe_pv.hpp"
#include "komori/search/pv/length_first_poc.hpp"
#include "komori/search/pv/repair/defense_audit.hpp"
#include "komori/search/pv/resolve/resolve_mate_candidates.hpp"
#include "komori/search/pv/resolve/resolve_mate_lookup.hpp"
#include "komori/search/pv/rule/redundant_interposition.hpp"
#include "komori/search/pv/rule/validation.hpp"
#include "komori/search/pv/types/canonical_pool.hpp"
#include "komori/shogi/hands.hpp"
#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/move_picker.hpp"
#include "komori/shogi/node.hpp"
#include "komori/shogi/splitted_hand.hpp"
#include "komori/shogi/typedefs.hpp"
#include "komori/tt/search_result.hpp"

namespace komori::search {

namespace {
/// 他スレッドが探索中の最善手を避けて次善手へ切り替えてよい Phi 差の上限（実験で kPnDnUnit が最良）
constexpr PnDn kBusySwitchSlack = kPnDnUnit;
/// 診断出力だけに使う。1回の ProbeAnd がこの nodes 以上を使ったら trace に出す。
}  // namespace

// 1回のprobeだけをnode終端で打ち切る。親policyと共有stop・PV全体枠の判定は変えない。
template <typename Parent>
struct ProbeNodeEndBudgetPolicy {
  Parent& parent;
  const SearchMonitor& monitor;
  std::uint64_t node_end;

  bool ShouldStop() const { return monitor.NodeCount() >= node_end || parent.ShouldStop(); }
  bool Consume() { return monitor.NodeCount() < node_end && parent.Consume(); }
};

template <LookupMode S>
ScopedExpansion::ScopedExpansion(SearchCore& core,
                                 Node& n,
                                 VisitState visit_state,
                                 MateLen len,
                                 LookupModeTag<S> strategy,
                                 const void* result_overlay_context,
                                 LocalExpansion::ResultOverlay result_overlay)
    : core_{core}, local_{core_.PushExpansion(n, visit_state, len, strategy, result_overlay_context, result_overlay)} {}

ScopedExpansion::~ScopedExpansion() noexcept {
  core_.PopExpansion();
}

LocalExpansion& ScopedExpansion::Get() {
  return local_;
}

SearchCore::SearchCore(SearchMonitor& monitor,
                       tt::TranspositionTable& tt,
                       RootMoves& root_moves,
                       std::uint32_t thread_id,
                       bool is_main_thread,
                       bool is_gc_thread,
                       std::uint32_t pv_construction_iteration,
                       bool enable_pv_redundant_interposition)
    : PvCorePort{monitor, tt, root_moves, thread_id, enable_pv_redundant_interposition},
      is_main_thread_{is_main_thread},
      is_gc_thread_{is_gc_thread},
      pv_construction_iteration_{pv_construction_iteration} {}

bool SearchCore::FilterRootRedundantInterpositions(Node& n) {
  if (!enable_pv_redundant_interposition_ || n.GetNodeType() != NodeType::kAndNode) {
    return true;
  }
  auto session_storage = std::make_unique<PvConstructionSession>(*this);
  PvConstructionSession& session = *session_storage;
  std::vector<ResolveCandidate>& candidates = ResolveCandidates(n, session.scratch);
  LocalExpansion& root_expansion = GetTopExpansion();
  MateLen max_len = MateLen::Zero();
  std::vector<Move> original_moves;
  original_moves.reserve(candidates.size());
  bool all_results_final = true;
  for (const ResolveCandidate& candidate : candidates) {
    original_moves.push_back(candidate.move);
    const auto result = root_expansion.GetResult(candidate.move);
    if (!result) {
      all_results_final = false;
      continue;
    }
    if (result->Dn() == 0) {
      return true;
    }
    if (!result->IsFinal()) {
      all_results_final = false;
      continue;
    }
    max_len = std::max(max_len, result->GetProvenData().len + 1);
  }
  if (!all_results_final) {
    return false;
  }

  const auto root_pv = ConstructPv(n, {max_len});
  if (!root_pv) {
    return false;
  }
  if (root_pv->empty()) {
    for (const Move move : original_moves) {
      root_expansion.Exclude(move);
    }
    root_moves_.RemoveMoves(original_moves);
    return true;
  }

  session.construction_active = false;
  ResolveCandidates(n, session.scratch);
  LookupResolveCandidatesFromTt(n, candidates, session);
  if (!resolve_.SearchAndUpdateCandidates(n, candidates, MateLen{root_pv->size() - 1}, session)) {
    return false;
  }
  // 内側の構築の session は残らない。KH の手順が返却則と同じ長さだと打合を判定し直す反復も始まらないので、
  // 打合の有効性をここで決め直さないと、返却則で残す打合を無駄合として根から除く。
  session.memo_exact_probe_active = true;
  tt_.MarkMemoDefinitionProofs();
  // 仮想捕獲で有効合とした打合も返却則で判定する。
  session.retsq_judge_virtual_valid_drops = true;
  interposition_.ProbeCaptureDependentDrops(n, candidates, /*on_pv=*/true, session);
  interposition_.ClassifyAndResponses(n, candidates, session);

  for (const ResolveCandidate& candidate : candidates) {
    const auto previous_result = root_expansion.GetResult(candidate.move);
    if (!previous_result) {
      return false;
    }
    const Move child_pv_move = previous_result->Pn() == 0 ? previous_result->GetProvenData().pv_move : MOVE_NONE;
    const ExpansionView view = root_expansion.GetView();
    const auto i = view.GetOrderIndex(candidate.move);
    if (!i) {
      return false;
    }
    root_expansion.Update(nullptr, n, *i, MakeSearchResult(candidate.lookup, child_pv_move));
  }

  std::vector<Move> removed_moves;
  removed_moves.reserve(original_moves.size() - candidates.size());
  for (const Move move : original_moves) {
    const auto remaining = std::find_if(candidates.begin(), candidates.end(),
                                        [move](const ResolveCandidate& candidate) { return candidate.move == move; });
    if (remaining == candidates.end()) {
      removed_moves.push_back(move);
      root_expansion.Exclude(move);
    }
  }
  root_moves_.RemoveMoves(removed_moves);
  return true;
}

tt::SearchResult SearchCore::IterativeDeepeningSearch(Node& n,
                                                      const std::unordered_set<Move>& excluded_moves,
                                                      MateLen len) {
  // PV scope外から呼ばれた詰み探索だけ、ShouldStop() をPV専用判定なしの経路へ切り替える。
  // 手順構築へ入る `ConstructPv` は、この間も完全な判定へ戻す。
  const bool old_ordinary_stop = ordinary_stop_;
  ordinary_stop_ = IsOrdinaryStopState();
  const auto restore_ordinary_stop = Defer([&] { ordinary_stop_ = old_ordinary_stop; });
  for (const Move m : excluded_moves) {
    GetTopExpansion().Exclude(m);
  }

  SearchThresholds thresholds{(thread_id_ + 1) * kPnDnUnit, (thread_id_ + 1) * kPnDnUnit};
  // doループの先頭で必ず代入し、SearchResult の事前初期化コストを避ける。
  tt::SearchResult result;  // NOLINT(cppcoreguidelines-pro-type-member-init)
  std::uint32_t stalled_iterations = 0;
  // 初回探索を必ず実行してから停止条件を判定する。
  do {  // NOLINT(cppcoreguidelines-avoid-do-while)
    inc_flag_ = 0;
    const auto iteration_start_nodes = monitor_.NodeCount();
    result = SearchImpl(n, thresholds, len);
    if (result.IsFinal()) {
      break;
    }
    // 探索済み手数で打ち切らない探索は、進まない周回を node 予算で止められないので、ここで止める。
    // しきい値が育つまでの空回りは許す。
    stalled_iterations = monitor_.NodeCount() == iteration_start_nodes ? stalled_iterations + 1 : 0;
    if (explore_to_len_ && stalled_iterations >= static_cast<std::uint32_t>(kPvProofReadDepthLimit)) {
      break;
    }

    thresholds = NextThresholds(thresholds, result.Pn(), result.Dn(), thread_id_);
  } while (!ShouldStop() && !IsSearchLimitExceeded(result, thresholds, len, explore_to_len_));
  return result;
}

Move SearchCore::LookupOwnPvMove(const Node& n) {
  if (n.GetNodeType() != NodeType::kOrNode) {
    return MOVE_NONE;
  }
  const auto own = tt_.Retrieve<LookupMode::kExactLen>(n).result;
  if (own.Pn() != 0) {
    return MOVE_NONE;
  }
  // 持駒が現局面より少ない証明の手も、盤面が同じなので指せることが多い。指せるかはここで確かめる。
  const Move move = own.GetProvenData().pv_move;
  if (move == MOVE_NONE || !n.Pos().pseudo_legal_s<true>(move) || !n.Pos().legal(move) || !n.Pos().gives_check(move)) {
    return MOVE_NONE;
  }
  return move;
}

std::optional<MateLen> SearchCore::LookupOwnProvenLen(const Node& n) {
  const auto own = tt_.Retrieve<LookupMode::kExactLen>(n).result;
  if (own.Pn() != 0) {
    return std::nullopt;
  }
  return own.GetProvenData().len;
}

std::optional<MateLen> SearchCore::ProvenLenAfter(Node& n, Move move) {
  const auto child = tt_.RetrieveAfter<LookupMode::kExactLen>(n, move).result;
  if (child.Pn() == 0) {
    return child.GetProvenData().len;
  }
  if (child.Dn() == 0 || n.GetDepth() + 2 >= kMaxDepthFromRoot) {
    return std::nullopt;
  }
  // ANDの証明が TT から消えていても、受けの後のORの証明は残っていることがある。
  const auto and_scope = n.DoMoveScoped<kSkipRepetitionJudge>(move);
  std::optional<MateLen> longest;
  for (const Move reply : MoveList<LEGAL_ALL>{n.Pos()}) {
    const auto grandchild = tt_.RetrieveAfter<LookupMode::kExactLen>(n, reply).result;
    MateLen len = MateLen{1};
    if (grandchild.Pn() == 0) {
      len = grandchild.GetProvenData().len;
    } else {
      const auto or_scope = n.DoMoveScoped<kSkipRepetitionJudge>(reply);
      if (FindMateInOneNearFirst(n) == MOVE_NONE) {
        return std::nullopt;
      }
    }
    longest = std::max(longest.value_or(len), len);
  }
  return longest ? *longest + 1 : MateLen::Zero();
}

std::optional<std::vector<Move>> SearchCore::UnprovenRepliesAfter(Node& n, Move move) {
  const auto child = tt_.RetrieveAfter<LookupMode::kExactLen>(n, move).result;
  if (child.Pn() == 0) {
    return std::vector<Move>{};
  }
  if (child.Dn() == 0 || n.GetDepth() + 2 >= kMaxDepthFromRoot) {
    return std::nullopt;
  }
  const auto and_scope = n.DoMoveScoped<kSkipRepetitionJudge>(move);
  std::vector<Move> unproven;
  for (const Move reply : MoveList<LEGAL_ALL>{n.Pos()}) {
    if (tt_.RetrieveAfter<LookupMode::kExactLen>(n, reply).result.Pn() == 0) {
      continue;
    }
    const auto or_scope = n.DoMoveScoped<kSkipRepetitionJudge>(reply);
    if (FindMateInOneNearFirst(n) == MOVE_NONE) {
      unproven.push_back(reply);
    }
  }
  return unproven;
}

std::optional<tt::SearchResult> SearchCore::SearchWithinNodes(Node& n,
                                                              std::uint64_t node_limit,
                                                              std::uint64_t* spent_nodes,
                                                              MateLen len,
                                                              bool explore_to_len,
                                                              std::optional<std::uint64_t> undo_byte_end) {
  if (spent_nodes) {
    *spent_nodes = 0;
  }
  // 停止判定は間引かれるので、短い探索が停止要求を見逃さないよう、開始前に間引きなしで確認する。
  if (monitor_.ShouldStop(thread_id_, /*force_check=*/true)) {
    return std::nullopt;
  }
  const auto start_nodes = monitor_.NodeCount();
  const auto report_spent = Defer([&] {
    if (spent_nodes) {
      *spent_nodes = monitor_.NodeCount() - std::min(start_nodes, monitor_.NodeCount());
    }
  });
  const auto old_node_end = pv_node_end_;
  const auto node_end = PvWorkBudget::End(monitor_.NodeCount(), node_limit);
  pv_node_end_ = old_node_end ? std::min(*old_node_end, node_end) : node_end;
  const auto restore_node_end = Defer([&] { pv_node_end_ = old_node_end; });
  const auto old_undo_byte_end = std::exchange(undo_byte_end_, undo_byte_end);
  const auto restore_undo_byte_end = Defer([&] { undo_byte_end_ = old_undo_byte_end; });
  const bool old_explore_to_len = explore_to_len_;
  explore_to_len_ = explore_to_len;
  const auto restore_explore_to_len = Defer([&] { explore_to_len_ = old_explore_to_len; });
  const ScopedExpansion scope{*this, n, VisitState::kFirstVisit, len, ExactLenTag{}};
  return IterativeDeepeningSearch(n, {}, len);
}

std::uint64_t SearchCore::RemainingPvWork() const {
  return PvWorkBudget::Active() ? PvWorkBudget::Remaining(monitor_.NodeCount())
                                : static_cast<std::uint64_t>(RemainingPvTimeMs());
}

void SearchCore::StopForPvHistoryFailure() {
  // 通常TTの全消去は別探索thread停止後の次回NewSearchまで遅延する。
  tt_.MarkPvIntegrityFailure();
  monitor_.SignalPvIntegrityFailure();
}

TimePoint SearchCore::RemainingPvTimeMs() const {
  auto remaining = std::max<TimePoint>(0, monitor_.RemainingMs(thread_id_));
  return remaining;
}

bool SearchCore::ShouldStop() {
  // PV scope内では共有monitorの判定だけを間引く。局所停止（予算・node上限）は毎回判定する。
  const bool check_shared =
      ordinary_stop_ || (++pv_stop_check_count_ % kPvStopCheckInterval) == 0 || monitor_.IsStopRequestedCheap();
  const bool shared_stopped = check_shared && ShouldStopShared();
  if (ordinary_stop_) {
    // 詰み探索ではPV専用のthread_localとoptional_*を読まない。成立条件は `IsOrdinaryStopState()` を参照。
    return shared_stopped || private_gc_pressure_stop_ || UndoGcStopped();
  }
  return ShouldStopLocal(shared_stopped);
}

bool SearchCore::TryShouldNotStopBatch(std::uint64_t count) {
  // 詰み探索の経路は一括化しない。
  if (ordinary_stop_) {
    return false;
  }
  // 逐次なら呼出しごとに数を進め、16の倍数に達した回だけ共有monitorを判定する。
  const std::uint64_t first = pv_stop_check_count_;
  const bool crosses_interval = (first + count) / kPvStopCheckInterval != first / kPvStopCheckInterval;
  const bool check_shared = crosses_interval || monitor_.IsStopRequestedCheap();
  const bool shared_stopped = check_shared && ShouldStopShared();
  // 局所判定は列挙中に変化しないため、1回の結果が全k回の結果になる。
  if (ShouldStopLocal(shared_stopped)) {
    return false;
  }
  pv_stop_check_count_ = static_cast<std::uint32_t>(first + count);
  return true;
}

bool SearchCore::ShouldStopShared() {
  // 共有停止: 外部stop・時間・node上限・解発見・PV整合性失敗。全スレッドで共有する monitor が判定する。
  return PvAborted() || (ordinary_stop_ ? monitor_.ShouldStopOrdinary(thread_id_) : monitor_.ShouldStop(thread_id_));
}

bool SearchCore::IsOrdinaryStopState() const {
  return !PvWorkBudget::Active() && !PvWorkBudget::TotalActive() && !PvMemoryBudget::Current() &&
         !PvWorkBudget::ExtraShorten::Active() && !private_gc_pressure_stop_ && !pv_node_end_ &&
         !completed_pv_node_end_ && !completed_pv_shorten_active_;
}

namespace {
std::uint64_t ConfiguredPvLimit(const DiagnosticSettings& diag, PvLimit key) {
  if (diag.pv_work_limits && !diag.pv_work_limits->empty()) {
    const PvWorkBudget::Config config{*diag.pv_work_limits};
    if (config.good) {
      return config.Get(key);
    }
  }
  return PvWorkBudget::Default(key);
}
}  // namespace

std::uint64_t SearchCore::PvTotalNodeLimit() const {
  return ConfiguredPvLimit(pv_diagnostics_, PvLimit::kPvTotalNodes);
}

std::shared_ptr<PvMemoryBudget> SearchCore::SharedPvMemoryBudget() {
  // BeginPvConstructionScopes が作るものと同じ上限で先に作り、構築はこれを使い続ける。
  if (!pv_memory_budget_ && pv_quality_.requested) {
    pv_memory_budget_ = std::make_shared<PvMemoryBudget>(ConfiguredPvLimit(pv_diagnostics_, PvLimit::kLiveBytes));
  }
  return pv_memory_budget_;
}

bool SearchCore::ShouldStopLocal(bool shared_stopped) {
  // 局所停止: PV予算系（private GC圧・追加短縮枠・容量・全体node上限・作業予算・node上限）。この SearchCore
  // だけに効く。
  if (private_gc_pressure_stop_ || UndoGcStopped() || (undo_byte_end_ && TtWriteUndoPeakBytes() > *undo_byte_end_) ||
      PvAborted()) {
    return true;
  }
  if (PvWorkBudget::ExtraShorten::Active() && PvWorkBudget::ExtraShorten::Stopped(monitor_.NodeCount())) {
    return true;  // 親ShortenMate内のprivate再構築にも伝える。共有stopや監査工程は変更しない。
  }
  if (PvMemoryBudget::LimitHit()) {
    return true;  // PV scopeだけの容量停止。共有monitorのstopや最後valid PVは変更しない。
  }
  if (PvWorkBudget::TotalExhausted(TotalPvNodes())) {
    return true;
  }
  return shared_stopped || (PvWorkBudget::Active() && PvWorkBudget::Remaining(monitor_.NodeCount()) == 0) ||
         (pv_node_end_ && monitor_.NodeCount() >= *pv_node_end_) ||
         (completed_pv_shorten_active_ && completed_pv_node_end_ && monitor_.NodeCount() >= *completed_pv_node_end_);
}

void SearchCore::SignalSolutionFound() {
  monitor_.SignalSolutionFound();
}

void SearchCore::ResetSolutionFound() {
  monitor_.ResetSolutionFound();
}

std::optional<Move> SearchCore::GetEvasion(Node& n) {
  expansion_stack_.Emplace(tt_, n, VisitState::kRevisited, MateLen::MaxLen(), ExactLenTag{});
  std::optional<Move> evasion;
  while (!ShouldStop()) {
    const LocalExpansion& local_expansion = GetTopExpansion();
    IterativeDeepeningSearch(n, {});
    const tt::SearchResult result = local_expansion.GetView().GetResult(0);
    if (result.Dn() == 0) {
      evasion = local_expansion.GetView().GetMove(0);
      break;
    }
    if (result.IsFinal()) {
      // 先頭が不詰でないと確定したので、作り直しても同じ結果になる。
      break;
    }

    expansion_stack_.Pop();
    expansion_stack_.Emplace(tt_, n, VisitState::kRevisited, MateLen::MaxLen(), ExactLenTag{});
  }

  expansion_stack_.Pop();
  return evasion;
}

template <LookupMode S>
LocalExpansion& SearchCore::PushExpansion(Node& n,
                                          VisitState visit_state,
                                          MateLen len,
                                          LookupModeTag<S> strategy,
                                          const void* result_overlay_context,
                                          LocalExpansion::ResultOverlay result_overlay) {
  if (result_overlay == nullptr) {
    expansion_stack_.Emplace(tt_, n, visit_state, len, strategy);
  } else {
    expansion_stack_.Emplace(tt_, n, visit_state, len, strategy, result_overlay_context, result_overlay,
                             result_overlay == &SearchCore::ApplySearchResultOverlay);
  }
  return GetTopExpansion();
}

void SearchCore::PopExpansion() {
  expansion_stack_.Pop();
}

void SearchCore::ReportPvConstructionStage(const char* name,
                                           std::uint32_t iteration,
                                           bool success,
                                           bool witness,
                                           MateLen len,
                                           PvConstructionSession& session,
                                           TimePoint& stage_start_time,
                                           std::uint64_t& stage_start_nodes) {
  const TimePoint current_time = monitor_.ElapsedMs();
  const std::uint64_t current_nodes = monitor_.NodeCount();
  if (reporter_) {
    reporter_->DiagStream()
        << "pv construction stage: name=" << name << " iteration=" << iteration << " success=" << success
        << " witness=" << witness << " len=" << len << " elapsed=" << current_time - stage_start_time
        << " nodes=" << current_nodes - stage_start_nodes << " resolve_mate_or_calls=" << session.stats.or_calls
        << " resolve_mate_and_calls=" << session.stats.and_calls
        << " resolve_mate_and_descents=" << session.stats.and_descents
        << " resolve_mate_or_front_and_failures=" << session.stats.or_front_and_failures
        << " resolve_mate_or_next_candidate_attempts=" << session.stats.or_next_candidate_attempts
        << " resolve_mate_and_witness_attempts=" << session.stats.and_witness_attempts
        << " resolve_mate_and_witness_hits=" << session.stats.and_witness_hits
        << " resolve_mate_and_witness_skipped_descents=" << session.stats.and_witness_skipped_descents
        << " resolve_mate_complete_chain_selection_rejections=" << session.stats.complete_chain_selection_rejections
        << " resolve_mate_complete_chain_local_repair_failures=" << session.stats.complete_chain_local_repair_failures
        << " resolve_mate_tt_witness_read_calls=" << session.stats.tt_witness_read_calls
        << " resolve_mate_tt_witness_materializations=" << session.stats.tt_witness_materializations
        << " shorten_search_calls=" << session.stats.shorten_search_calls
        << " shorten_budget_exhausted=" << session.stops.Has(PvStopReason::kShorten)
        << " resolve_mate_budget_exhausted=" << session.stops.Has(PvStopReason::kResolveMateCalls)
        << " resolve_mate_tt_witness_budget_exhausted=" << session.stops.Has(PvStopReason::kTtWitnessReads)
        << " resolve_mate_or_failure_memo_hits=" << session.stats.or_failure_memo_hits
        << " resolve_mate_leaf_probe_cutoffs=" << session.stats.leaf_probe_cutoffs
        << " resolve_mate_leaf_probe_cutoff_reuses=" << session.stats.leaf_probe_cutoff_reuses
        << " resolve_mate_tt_witness_through_failure_hits=" << session.stats.tt_witness_through_failure_hits
        << " b_fixed_capture_removed=" << session.stats.b_fixed_capture_removed
        << " inferred_drop_hits=" << session.stats.inferred_drop_hits
        << " inferred_drop_removed=" << session.stats.inferred_drop_removed;
  }
  stage_start_time = current_time;
  stage_start_nodes = current_nodes;
  session.stats = {};
  session.tt_witness_reselection_records.clear();
}

std::string SearchCore::PvStorageSummary() const {
  std::ostringstream out;
  out << last_pv_canonical_pool_summary_;
  if (pv_memory_budget_) {
    out << " retained_bytes=" << pv_memory_budget_->Used() << " retained_peak_bytes=" << pv_memory_budget_->Peak()
        << " retained_cap_bytes=" << pv_memory_budget_->Limit() << " capacity_hit=" << pv_memory_budget_->Hit();
  }
  return out.str();
}

// 予算切れや返却局面の入れ子の打切りがあれば読み切っていないので、短い詰みがありうるとみなす。
// 読み切れなくても同じ手数では結果が変わらないので、手数ごとに1回だけ調べる。
void SearchCore::TickBlockingProgress() {
  monitor_.TickBlockingProgress(thread_id_);
}

memo_exact::ExactSolver SearchCore::MakeMemoExactSolver(std::uint64_t read_limit, memo_exact::Rule rule) {
  memo_exact::ExactSolver solver{read_limit, memo_exact::ExactSolver::Clock::time_point::max(), rule};
  solver.SetProgress([this] { monitor_.TickPvProgress(thread_id_); });
  solver.SetStopCheck([this](std::uint64_t reads) {
    return ShouldStopShared() || PvWorkBudget::TotalExhausted(PvWorkBudget::End(TotalPvNodes(), reads));
  });
  solver.SetTableByteLimit(PvMemoryBudget::kNestedAuxiliary);
  return solver;
}

std::optional<MovesFromRoot> SearchCore::FinishPvConstruction(ConstructPvFrame& f) {
  auto& session = f.session;
  refine_.RefinePvConstruction(f, 0, f.iteration_limit);
  // 予約枠を戻す前の上限で到達を記録する。
  session.stops.SetIf(PvStopReason::kCertifiedRepairCalls,
                      session.certified_repair_calls >= session.certified_repair_call_limit);
  std::optional<MovesFromRoot> selected;
  if (!display_.FinishDisplay(f, PvDisplayPoint::kFinish, selected)) {
    selected.reset();
  }
  return selected;
}

// ConstructPv の期間だけ有効な予算 scope と、その終了時の報告。宣言順の逆順に破棄される。
struct PvConstructionScopes {
  using Report = Defer<std::function<void()>>;

  std::optional<PvWorkBudget::TotalScope> total_nodes;
  std::optional<PvWorkBudget::Scope> work;
  std::optional<Report> report_work;
  std::optional<PvWorkBudget::SessionScope> quality;
  std::optional<PvMemoryBudgetScope> memory;
  std::optional<Report> report_memory;
  std::optional<PvCanonicalPoolScope> canonical;
  std::optional<Report> report_pool;
};

bool SearchCore::BeginPvConstructionScopes(PvConstructionScopes& scopes) {
  // 診断設定は手順構築の開始時に1回だけ取り込み、入れ子の構築と作業用coreへ引き継ぐ。
  pv_env_ = PvEnv::FromSettings(pv_diagnostics_);
  auto& work_scope = scopes.work.emplace(
      monitor_.NodeCount(), pv_env_.work_limits ? std::string_view{*pv_env_.work_limits} : std::string_view{});
  scopes.total_nodes.emplace(TotalPvNodes(), work_scope.Settings().Get(PvLimit::kPvTotalNodes));
  const auto report_settings = [&] {
    if (work_scope.Owner() && reporter_) {
      reporter_->StructuredStream() << work_scope.Settings().Json();
    }
  };
  scopes.report_work.emplace([&] {
    if (!work_scope.Owner() || !reporter_) {
      return;
    }
    monitor_.ShouldStop(thread_id_, true);
    const auto reason = monitor_.StopReason();
    const char* status = PvWorkStatus(PvWorkBudget::Good(), reason);
    reporter_->StructuredStream() << "{\"schema\":\"kh_pv_work_result.v1\",\"status\":\"" << status
                                  << "\",\"work_nodes\":" << PvWorkBudget::Spent(monitor_.NodeCount())
                                  << ",\"pv_node_limit\":" << PvWorkBudget::Get(PvLimit::kPvNodes)
                                  << ",\"total_pv_nodes\":" << PvWorkBudget::TotalSpent(TotalPvNodes())
                                  << ",\"pv_total_node_limit\":" << PvWorkBudget::TotalLimit()
                                  << ",\"stop_reason\":" << reason << ",\"pv_node_limit_hit\":"
                                  << (PvWorkBudget::Remaining(monitor_.NodeCount()) == 0 ? "true" : "false")
                                  << ",\"pv_total_node_limit_hit\":"
                                  << (PvWorkBudget::TotalExhausted(TotalPvNodes()) ? "true" : "false")
                                  << ",\"live_capacity_hit\":"
                                  << (pv_memory_budget_ && pv_memory_budget_->Hit() ? "true" : "false") << "}";
  });
  if (!PvWorkBudget::Good()) {
    report_settings();
    return false;
  }
  scopes.quality.emplace(pv_quality_);
  const bool nested_memory = static_cast<bool>(PvMemoryBudget::Current());
  if (nested_memory) {
    pv_memory_budget_ = PvMemoryBudget::Current();
  } else if (PvWorkBudget::NormalEnabled() && !pv_memory_budget_) {
    pv_memory_budget_ = std::make_shared<PvMemoryBudget>(PvWorkBudget::Get(PvLimit::kLiveBytes));
  }
  const auto& memory_scope =
      scopes.memory.emplace(PvWorkBudget::NormalEnabled() || nested_memory ? pv_memory_budget_ : nullptr,
                            nested_memory ? PvMemoryBudget::kNestedAuxiliary : PvMemoryBudget::kOuterAuxiliary);
  scopes.report_memory.emplace([&] {});
  if (!memory_scope.Ready()) {
    report_settings();
    return false;
  }
  if (!scopes.canonical.emplace().Ready()) {
    report_settings();
    return false;
  }
  last_pv_canonical_pool_summary_.clear();
  scopes.report_pool.emplace([&] {
    if (PvMemoryBudget::Current()) {
      last_pv_canonical_pool_summary_ = PvCanonicalPoolSummary();
      if (reporter_) {
        reporter_->DiagStream() << last_pv_canonical_pool_summary_;
      }
    }
  });
  return true;
}

std::optional<MateResolution> SearchCore::RunInitialResolveMate(Node& n,
                                                                const PvConstructionRequest& request,
                                                                PvConstructionSession& session,
                                                                TimePoint& stage_start_time,
                                                                std::uint64_t& stage_start_nodes) {
  const MateLen max_len = request.max_len;
  // 初回は既存の証明だけで最初の手順を構築する。
  session.probe_thpn_max = 0;
  session.initial_resolve = true;
  std::optional<MateResolution> root_result = resolve_.ResolveMate(n, max_len, session);
  session.initial_resolve = false;
  ReportPvConstructionStage("resolve_mate", 0, root_result.has_value(), root_result && root_result->has_witness,
                            root_result ? root_result->update.len : MateLen::Zero(), session, stage_start_time,
                            stage_start_nodes);
  return root_result;
}

bool SearchCore::AdoptInitialWitness(Node& n,
                                     bool trace_enabled,
                                     const MateResolution& root_result,
                                     std::optional<MovesFromRoot>& last_successful_pv,
                                     std::optional<NodeValue>& selected_root_update,
                                     std::optional<MateResolution>& selected_root_result,
                                     PvNodePtr<const PvWitnessNode>& iteration_witness) {
  last_successful_pv = MovesFromWitness(root_result);
  const bool initial_pv_valid = last_successful_pv->size() == static_cast<std::size_t>(root_result.update.len.Len());
  TracePvSelectionCandidate(n, trace_enabled, "initial", 0, root_result, *last_successful_pv, initial_pv_valid,
                            initial_pv_valid, std::nullopt);
  if (initial_pv_valid) {
    selected_root_update = root_result.update;
    selected_root_result = root_result;
    iteration_witness = root_result.witness;
  } else {
    last_successful_pv.reset();
  }
  return initial_pv_valid;
}

void SearchCore::SeedFallbackPv(Node& n,
                                const PvConstructionRequest& request,
                                const PvConstructionOutputs& outputs,
                                const MovesFromRoot& seed,
                                bool owns_work_scope,
                                std::optional<MovesFromRoot>& last_successful_pv,
                                std::optional<NodeValue>& selected_root_update,
                                std::optional<NodeValue>& root_update) {
  const bool from_repair_walk = &seed == request.repair_walk_pv;
  last_successful_pv = seed;
  if (bool* const seeded = from_repair_walk ? outputs.repair_walk_pv_seeded : outputs.fallback_pv_seeded) {
    *seeded = true;
  }
  NodeValue fallback_update;
  fallback_update.hand = n.OrHand();
  fallback_update.len = MateLen{static_cast<std::uint32_t>(last_successful_pv->size())};
  {
    const auto undo = RollForwardScoped(n, Span<const Move>{&(*last_successful_pv)[0], last_successful_pv->size()});
    fallback_update.unused = Count(n.OrHand());
  }
  fallback_update.effective_unused = fallback_update.unused;
  // witness はないので selected_root_result は空のまま。改善段の ShortenMate はこの手数から始める。
  selected_root_update = fallback_update;
  root_update = fallback_update;
  // 初回の ResolveMate が PV 全体枠を使い切っても改善段が動けるよう、改善段の枠を残す。初回が深い部分木で枠を
  // 使い切った局面の改善段の ResolveMate は fallback の短縮の枠(4M)を超えて 20M 近く要り、返却則の読みの巻き戻しで
  // 総枠も先に尽きる。
  constexpr std::uint64_t kImprovementBudgetFactor = 8;
  constexpr std::uint64_t kImprovementTotalFactor = 12;
  if (owns_work_scope) {
    const auto fallback_nodes = PvWorkBudget::Get(PvLimit::kFallbackShortenNodes);
    PvWorkBudget::EnsureRemaining(monitor_.NodeCount(), kImprovementBudgetFactor * fallback_nodes);
    PvWorkBudget::EnsureTotalRemaining(TotalPvNodes(), kImprovementTotalFactor * fallback_nodes);
  }
  if (reporter_) {
    reporter_->DiagStream() << "pv construction fallback seed: len=" << last_successful_pv->size()
                            << " unused=" << static_cast<unsigned>(fallback_update.effective_unused)
                            << " pv_nodes=" << PvWorkBudget::Get(PvLimit::kPvNodes)
                            << " source=" << (from_repair_walk ? "repair_walk" : "fallback");
  }
  if (request.on_progress && !ShouldStop()) {
    request.on_progress(*last_successful_pv);
  }
}

void SearchCore::ReserveDisplayCheckCalls(Node& n,
                                          const PvValidator& validator,
                                          PvConstructionSession& session,
                                          const std::optional<MovesFromRoot>& last_successful_pv,
                                          bool selected_line_validated,
                                          std::uint64_t& display_reserved_calls) {
  // 表示検査の対象となる完成PVがあるときだけ、既存の総枠内で全応手検査の予約を増やす。
  // 小さい総枠では先行修復を圧迫しないよう、追加予約を総枠の4分の1以下に抑える。
  if (display_reserved_calls && last_successful_pv && last_successful_pv->size() >= 7 && selected_line_validated &&
      validator && n.HasReceiptSupportedHistory() && !n.RepetitionStartOrInferior()) {
    const auto total_calls = session.certified_repair_call_limit + display_reserved_calls;
    const auto remaining_calls = total_calls - std::min(total_calls, session.certified_repair_calls);
    const auto wanted = std::min({std::uint64_t{100000}, total_calls / 4, remaining_calls});
    if (wanted > display_reserved_calls) {
      session.certified_repair_call_limit -= wanted - display_reserved_calls;
      display_reserved_calls = wanted;
    }
  }
}

// p99 しきい値導入時点で超過している既存関数 (複雑度=133, lines=399, statements=247)。分割は行わない。
// NOLINTNEXTLINE(readability-function-cognitive-complexity,readability-function-size)
std::optional<MovesFromRoot> SearchCore::ConstructPv(Node& n,
                                                     const PvConstructionRequest& request,
                                                     const PvConstructionOutputs& caller_outputs) {
  // 手順の由来は呼び出し側が seed 出力を求めなくても kh_pv_quality へ出すため、内部の旗を必ず持つ。
  bool fallback_seeded = false;
  PvConstructionOutputs outputs = caller_outputs;
  outputs.fallback_pv_seeded = &fallback_seeded;
  bool repair_walk_seeded = false;
  outputs.repair_walk_pv_seeded = &repair_walk_seeded;
  const auto sync_fallback_seeded = Defer([&] {
    if (caller_outputs.fallback_pv_seeded) {
      *caller_outputs.fallback_pv_seeded = fallback_seeded;
    }
    if (caller_outputs.repair_walk_pv_seeded) {
      *caller_outputs.repair_walk_pv_seeded = repair_walk_seeded;
    }
  });
  const MateLen max_len = request.max_len;
  const PvValidator& validator = request.validator;
  const std::vector<Move>* const root_baseline = request.root_baseline;
  const bool completed_pv_work_cap = request.completed_pv_work_cap;
  std::atomic<std::uint64_t>* const shared_completed_node_end = request.shared_completed_node_end;
  PieceCount* const selected_unused = outputs.selected_unused;
  std::shared_ptr<const PvOrdinaryRuleResult>* const ordinary_result = outputs.ordinary_result;
  MovesFromRoot* const audited_root_pv = outputs.audited_root_pv;
  std::optional<MovesFromRoot>* const completed_on_stop = outputs.completed_on_stop;
  std::shared_ptr<const PvLengthFirstReceipt>* const length_first = outputs.length_first;
  if (outputs.fallback_pv_seeded) {
    *outputs.fallback_pv_seeded = false;
  }
  if (outputs.yielded) {
    *outputs.yielded = false;
  }
  // 詰み探索から呼ばれても、手順構築中はPV専用の停止条件を必ず評価する。
  const bool old_ordinary_stop = ordinary_stop_;
  ordinary_stop_ = false;
  const auto restore_ordinary_stop = Defer([&] { ordinary_stop_ = old_ordinary_stop; });
  last_pv_quality_ = {};
  if (ordinary_result) {
    ordinary_result->reset();
  }
  if (audited_root_pv) {
    *audited_root_pv = {};
  }
  if (completed_on_stop) {
    completed_on_stop->reset();
  }
  if (length_first) {
    length_first->reset();
  }
  PvConstructionScopes scopes;
  if (!BeginPvConstructionScopes(scopes)) {
    return std::nullopt;
  }
  auto& work_scope = *scopes.work;
  // 構築が手順の entry を保護した後は、写した短い証明が採られない。
  if (request.resolve_interposition_detours && work_scope.Owner()) {
    interposition_.ResolveInterpositionDetours(n);
  }
  const auto& quality_scope = *scopes.quality;
  if (work_scope.Owner()) {
    SessionExitSink()->clear();
  }
  const auto start_rolled_back = monitor_.RolledBackCount();
  const bool trace_enabled = reporter_ && pv_env_.trace;
  // 改善反復へ入る前に戻る経路では、この値のまま kh_pv_quality へ出る。
  PvExitReason exit_reason = PvExitReason::kNoRefinement;
  const auto old_certified_state = CertifiedRepair();
  CertifiedRepair() = {};
  auto old_hidden_short_proofs = std::exchange(ShortenStore().hidden, {});
  const auto old_virtual_ledger = virtual_proof_ledger_;
  if (PvWorkBudget::NormalEnabled()) {
    virtual_proof_ledger_.reset();
  }
  const auto old_completed_node_end = completed_pv_node_end_;
  if (work_scope.Owner() && reporter_) {
    reporter_->StructuredStream() << work_scope.Settings().Json();
  }
  auto session_storage = std::make_unique<PvConstructionSession>(*this, quality_scope.Get(), work_scope.Owner());
  PvConstructionSession& session = *session_storage;
  // 修復予算は単調増加の計数なので、終了時点で上限に達していたかどうかを「到達した上限」として記録する。
  // 検証済みの手順を採用した出口は、止まった原因（PV の node 予算など）で名前を変えない。原因は stopped へ出す。
  const bool* selected_validated = nullptr;
  const auto record_quality = Defer([&] {
    const bool stopped = ShouldStop();
    const bool undecided = exit_reason == PvExitReason::kNoRefinement || exit_reason == PvExitReason::kIterationLimit ||
                           exit_reason == PvExitReason::kStop;
    if (stopped && undecided) {
      exit_reason =
          selected_validated != nullptr && *selected_validated ? PvExitReason::kStopWithValidated : PvExitReason::kStop;
    }
    last_pv_quality_.exit = PvExitReasonName(exit_reason);
    last_pv_quality_.stopped = !stopped ? "none" : ShouldStopShared() ? "search" : "pv_budget";
    last_pv_quality_.origin = repair_walk_seeded ? "repair_walk" : fallback_seeded ? "fallback" : "resolve_mate";
    auto& exits = *SessionExitSink();
    exits.push_back(last_pv_quality_.exit);
    last_pv_quality_.session_exits = exits;
    last_pv_quality_.rolled_back_nodes = monitor_.RolledBackCount() - start_rolled_back;
    bool repair_budget_hit = false;
    if (PvWorkBudget::NormalEnabled() && session.quality_config.requested) {
      // 修復は上限の手前に1局面分の予約を残して打ち切るので、予約分しか残らないときも上限到達とする。
      if (!PvWorkBudget::HasNodeRoom(session.certified_repair_nodes, 0, session.certified_repair_node_limit)) {
        last_pv_quality_.repair_budget_hit = "nodes";
        repair_budget_hit = true;
      } else if (session.stops.Has(PvStopReason::kCertifiedRepairCalls) ||
                 session.certified_repair_calls >= session.certified_repair_call_limit) {
        last_pv_quality_.repair_budget_hit = "calls";
        repair_budget_hit = true;
      }
    }
    if (caller_outputs.refinement_settled) {
      *caller_outputs.refinement_settled = session.refinement.last_iteration_settled && !repair_budget_hit &&
                                           !ShouldStop() && !PvMemoryBudget::LimitHit() &&
                                           exit_reason != PvExitReason::kPvMemoryCap;
    }
  });
  session.limit_fixed_capture_reads = work_scope.Owner() && n.GetDepth() > 0;
  session.root_construction = n.GetDepth() == 0;
  session.root_improvement = session.root_construction && root_baseline != nullptr;
  session.settled_root_move = session.root_improvement ? request.settled_root_move : MOVE_NONE;
  session.root_improvement_follows = work_scope.Owner() && n.GetDepth() > 0 && request.root_improvement_follows;
  auto display_reserved_calls = n.GetDepth() == 0 && n.GetNodeType() == NodeType::kOrNode
                                    ? std::min<std::uint64_t>(30000, session.certified_repair_call_limit)
                                    : 0;
  session.certified_repair_call_limit -= display_reserved_calls;
  // 明示された通常Rの出力元では、この取得で作った専有TTも同じ補完比較へ使う。
  session.native_capture_tt_fallback = ordinary_result != nullptr && !is_main_thread_;
  session.tie_validator = validator ? &validator : nullptr;
  const auto restore_deadline = Defer([&] {
    CertifiedRepair() = old_certified_state;
    ShortenStore().hidden = std::move(old_hidden_short_proofs);
    if (PvWorkBudget::NormalEnabled()) {
      virtual_proof_ledger_ = old_virtual_ledger;
    }
    completed_pv_node_end_ = old_completed_node_end;
  });
  // root側では既に保存済みの完成PVがある。実局面で厳密終端と駒余りを再検査する。
  if (completed_pv_work_cap && work_scope.Owner() && root_baseline && !root_baseline->empty() && validator &&
      !ShouldStop()) {
    const MovesFromRoot baseline{root_baseline->begin(), root_baseline->end()};
    if (validator(baseline) && IsStrictPvTerminal(n, baseline)) {
      const auto undo = RollForwardScoped(n, Span<const Move>{root_baseline->data(), root_baseline->size()});
      if (Count(n.OrHand()) == 0 && !ShouldStop()) {
        const auto node_end = RefineStage::PublishCompletedPvNodeEnd(
            shared_completed_node_end,
            PvWorkBudget::End(monitor_.NodeCount(), PvWorkBudget::Get(PvLimit::kRepairNodes)));
        completed_pv_node_end_ = old_completed_node_end ? std::min(*old_completed_node_end, node_end) : node_end;
      }
    }
  }
  session.resolve_mate_call_limit = PvWorkBudget::Get(PvLimit::kInitialResolveCalls);
  session.tt_witness_read_limit = PvWorkBudget::Get(PvLimit::kInitialTtReads);
  const std::uint64_t initial_read_limit = session.tt_witness_read_limit;
  // 最初の完成手順を優先し、次の構築工程の読取枠の半分を先に使えるようにする。
  // 明示的な診断予算と入れ子の専有予算は変更しない。
  const bool share_initial_reads = work_scope.Owner() && !pv_env_.work_limits;
  const std::uint64_t borrowed_read_limit = share_initial_reads ? PvWorkBudget::Get(PvLimit::kTtReads) / 2 : 0;
  session.tt_witness_read_limit = PvWorkBudget::End(initial_read_limit, borrowed_read_limit);

  TimePoint stage_start_time = monitor_.ElapsedMs();
  std::uint64_t stage_start_nodes = monitor_.NodeCount();

  std::optional<MateResolution> root_result =
      RunInitialResolveMate(n, request, session, stage_start_time, stage_start_nodes);
  std::uint64_t borrowed_reads = session.stats.tt_witness_read_calls > initial_read_limit
                                     ? session.stats.tt_witness_read_calls - initial_read_limit
                                     : 0;
  std::optional<NodeValue> root_update = root_result ? std::optional{root_result->update} : std::nullopt;
  // 初回の ResolveMate が完成手順を作れず、呼出し側が検証済みの手順(修復の手順か fallback)を渡したときは、
  // それを初期の完成 PV として改善段の ShortenMate へ渡す。改善できなければその手順を返す。
  // 修復の手順は玉方の応手を先読みでたどった手数の長さで選ぶので、fallback より先に使う。
  bool initial_witness = root_result && root_result->has_witness;
  const auto usable_seed = [&](const MovesFromRoot* seed) {
    return seed && !seed->empty() && seed->size() < kMaxDepthFromRoot && (!validator || validator(*seed));
  };
  const MovesFromRoot* seed_pv = nullptr;
  if (!initial_witness) {
    if (usable_seed(request.repair_walk_pv)) {
      seed_pv = request.repair_walk_pv;
    } else if (usable_seed(request.fallback_pv)) {
      seed_pv = request.fallback_pv;
    }
  }
  if (seed_pv && work_scope.Owner()) {
    if (auto seed_result = resolve_.ResolveSeedLineWitness(n, *seed_pv, session)) {
      root_result = std::move(seed_result);
      root_update = root_result->update;
      initial_witness = true;
      seed_pv = nullptr;
    }
  }
  const bool use_fallback_pv = seed_pv != nullptr;
  // 千日手候補つき OR の段上限で初回構築に失敗したら、改善段で残りの PV 全体枠を使わずに fallback へ任せる。
  // 完成手順がないまま改善段へ進んでも、上限で失敗した OR を含む根からは完成しにくい。
  if (work_scope.Owner() && session.stops.Has(PvStopReason::kRepetitionOrStage) && !initial_witness &&
      !use_fallback_pv) {
    return std::nullopt;
  }
  session.probe_thpn_max = kInfiniteThreshold;

  std::optional<MovesFromRoot> last_successful_pv;
  std::optional<NodeValue> selected_root_update;
  std::optional<MateResolution> selected_root_result;
  PvNodePtr<const PvWitnessNode> iteration_witness;
  bool initial_pv_valid = false;
  if (root_result && root_result->has_witness) {
    initial_pv_valid = AdoptInitialWitness(n, trace_enabled, *root_result, last_successful_pv, selected_root_update,
                                           selected_root_result, iteration_witness);
  } else if (use_fallback_pv) {
    SeedFallbackPv(n, request, outputs, *seed_pv, work_scope.Owner(), last_successful_pv, selected_root_update,
                   root_update);
    initial_pv_valid = true;
  }

  if (initial_pv_valid && initial_witness) {
    refine_.CapturePvStopCertificate(completed_on_stop, validator, n, max_len);
    if (request.on_progress && !ShouldStop()) {
      request.on_progress(*last_successful_pv);
    }
  }

  session.native_capture_repair = ordinary_result != nullptr && !is_main_thread_;

  bool restoring_attempted = false;
  bool selected_line_validated = false;
  selected_validated = &selected_line_validated;
  bool selected_strict = false;
  bool selected_capture_terminal = false;
  std::optional<std::size_t> initial_validated_len;
  bool strict_display_reconstruct_attempted = false;
  bool continuation_active = false;
  std::vector<PvConstructionIterationState> iteration_states;
  std::uint64_t next_root_generation = 0;
  bool actual_progress_pending = false;
  bool previous_root_unimproved = false;
  std::uint32_t refinement_iterations = 0;
  std::uint32_t iteration_limit = pv_construction_iteration_;
  bool restored_display = false;
  ConstructPvFrame frame{n,
                         request,
                         outputs,
                         work_scope,
                         trace_enabled,
                         exit_reason,
                         session,
                         display_reserved_calls,
                         stage_start_time,
                         stage_start_nodes,
                         root_result,
                         borrowed_reads,
                         root_update,
                         last_successful_pv,
                         selected_root_update,
                         selected_root_result,
                         iteration_witness,
                         restoring_attempted,
                         selected_line_validated,
                         selected_strict,
                         selected_capture_terminal,
                         initial_validated_len,
                         strict_display_reconstruct_attempted,
                         continuation_active,
                         iteration_states,
                         next_root_generation,
                         actual_progress_pending,
                         previous_root_unimproved,
                         refinement_iterations,
                         iteration_limit,
                         restored_display};
  std::optional<MovesFromRoot> display;
  if (display_.FinishDisplay(frame, PvDisplayPoint::kBeforeRefinement, display)) {
    // 専用履歴束縛Rだけで閉じた表示。ordinary exportや通常改善へ逆流させない。
    return display;
  }
  if (selected_root_result &&
      refine_.HasReachedRefinementGoal(validator, n, last_successful_pv, selected_root_update)) {
    if (selected_unused && selected_root_update) {
      *selected_unused = selected_root_update->effective_unused;
    }
    refine_.ExportOrdinaryPvResult(ordinary_result, validator, n, session, last_successful_pv, selected_root_update,
                                   selected_root_result);
    if (!display_.FinishDisplay(frame, PvDisplayPoint::kRefinementGoal, display)) {
      display.reset();
    }
    return display;
  }

  // 初回の通常比較でも、検証済みstrict表示を短いsoft候補へ置き換えない。
  // repair取得より前の選択にも、規則証拠取得後と同じ終端品質を維持する。
  selected_line_validated = session.quality_config.requested && last_successful_pv && validator && !ShouldStop() &&
                            validator(*last_successful_pv);
  ReserveDisplayCheckCalls(n, request.validator, session, last_successful_pv, selected_line_validated,
                           display_reserved_calls);
  RefinementEntryState entry_state{last_successful_pv,      selected_root_update, selected_root_result,
                                   selected_line_validated, selected_strict,      initial_validated_len,
                                   continuation_active};
  refine_.PrepareRefinementEntry(n, request, session, entry_state);
  exit_reason = PvExitReason::kIterationLimit;
  return FinishPvConstruction(frame);
}

tt::SearchResult SearchCore::ApplyMateResolutionOverlay(const void* self,
                                                        const Node& n,
                                                        Move move,
                                                        MateLen len,
                                                        const tt::RetrieveResult& retrieved) {
  const tt::SearchResult& result = retrieved.result;
  // callbackのselfは非constなPvConstructionSessionをconst void*で受け渡したもの。
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast)
  auto* session = const_cast<PvConstructionSession*>(static_cast<const PvConstructionSession*>(self));
  if (session == nullptr || len <= MateLen::Zero()) {
    return result;
  }

  const MateLen child_max_len = len - 1;
  if (IsTooLongResolveMateProven(result, child_max_len)) {
    return ResolveMateLookupMissUnknown();
  }

  if (result.Pn() == 0 && IsUsablePvMove(n, move)) {
    // constインターフェースの局面をRAIIで一時更新し、スコープ終了時に必ず復元する。
    Node& mutable_n = const_cast<Node&>(n);  // NOLINT(cppcoreguidelines-pro-type-const-cast)
    const auto move_scope = mutable_n.DoMoveScoped<kSkipRepetitionJudge>(move);
    if (const auto entry = session->core.PvTt().LookupProtectedResolveMateEntry(mutable_n, result, child_max_len)) {
      return MakeSearchResult(*entry);
    }
  }
  return result;
}

tt::SearchResult SearchCore::ApplySearchResultOverlay(const void* self,
                                                      const Node& n,
                                                      Move move,
                                                      MateLen len,
                                                      const tt::RetrieveResult& retrieved) {
  if (self == nullptr || retrieved.result.Pn() != 0) {
    return retrieved.result;
  }
  return ApplyMateResolutionOverlay(self, n, move, len, retrieved);
}

template <typename BudgetPolicy>
tt::SearchResult SearchCore::SearchPvQuery(Node& n,
                                           SearchThresholds thresholds,
                                           MateLen len,
                                           BudgetPolicy& budget,
                                           bool* progress,
                                           std::optional<RootMoveIndex> root_index,
                                           PvConstructionSession& session) {
  return SearchImplCore(n, thresholds, len, budget, progress, root_index, PvUpdateMode::kResync,
                        session.construction_active ? &session : nullptr);
}

template <typename SearchFn>
LookupEntry SearchCore::ProbeWithNodeLimit(Node& n,
                                           MateLen len,
                                           PvConstructionSession& session,
                                           std::uint64_t node_limit,
                                           bool resolved_from_protection,
                                           bool* made_progress,
                                           SearchFn&& search) {
  if (made_progress) {
    *made_progress = false;
  }
  if (len <= MateLen::Zero()) {
    return LookupFromSearchResult(n.OrHand(), MakeZeroLenQueryResult(n));
  }

  inc_flag_ = 1;

  const void* const overlay_context = session.construction_active ? &session : nullptr;
  const ScopedExpansion scoped_expansion{*this,
                                         n,
                                         VisitState::kRevisited,
                                         len,
                                         ExactLenTag{},
                                         overlay_context,
                                         session.construction_active ? &SearchCore::ApplySearchResultOverlay : nullptr};
  tt::SearchResult result;
  const auto search_with_node_limit = [&](auto& budget_policy) {
    if (node_limit == 0) {
      result = search(budget_policy);
      return;
    }
    ProbeNodeEndBudgetPolicy<std::remove_reference_t<decltype(budget_policy)>> limited{
        budget_policy, monitor_, PvWorkBudget::End(monitor_.NodeCount(), node_limit)};
    result = search(limited);
  };
  if (session.shorten_budget_active || session.shorten_slice) {
    search_with_node_limit(session);
  } else {
    NoBudgetPolicy budget_policy{};
    search_with_node_limit(budget_policy);
  }
  if (tt_.PvIntegrityFailed()) {
    return LookupFromSearchResult(n.OrHand(), result);
  }
  tt_.Store(n, result);
  if (result.Dn() == 0 && result.GetDisprovenData().RepetitionStart()) {
    return LookupFromSearchResult(n.OrHand(), result);
  }
  if (const auto entry = LookupBestEntry(n, resolved_from_protection)) {
    return *entry;
  }
  return LookupFromSearchResult(n.OrHand(), result);
}

LookupEntry SearchCore::ProbeAnd(Node& n,
                                 MateLen len,
                                 SearchThresholds thresholds,
                                 PvConstructionSession& session,
                                 bool* made_progress,
                                 bool retry_after_tca,
                                 tt::SearchResult* diagnostic_raw_result,
                                 std::uint64_t node_limit) {
  return ProbeWithNodeLimit(
      n, len, session, node_limit, /*resolved_from_protection=*/true, made_progress, [&](auto& budget_policy) {
        const auto root_index = FindRootMoveIndex(n);
        bool first_search_progress = false;
        bool second_search_progress = false;
        auto result = SearchPvQuery(n, thresholds, len, budget_policy, made_progress ? &first_search_progress : nullptr,
                                    root_index, session);
        // 元の有限max_len/PN/DN境界に達した結果を再延長しない。
        // inc_flagの復帰で要求手前に戻った場合だけ、同じ境界の探索を継続する。
        const bool original_query_reached = IsSearchLimitExceeded(result, thresholds, len);
        if (retry_after_tca && !budget_policy.ShouldStop() && !ShouldStop() && !original_query_reached) {
          result = SearchPvQuery(n, thresholds, len, budget_policy, made_progress ? &second_search_progress : nullptr,
                                 root_index, session);
        }
        if (made_progress) {
          *made_progress = first_search_progress || second_search_progress;
        }
        if (diagnostic_raw_result != nullptr) {
          *diagnostic_raw_result = result;
        }
        return result;
      });
}

LookupEntry SearchCore::ProbeAndWithNodeLimit(Node& n,
                                              MateLen len,
                                              SearchThresholds thresholds,
                                              PvConstructionSession& session,
                                              std::uint64_t node_limit) {
  return ProbeAnd(n, len, thresholds, session, nullptr, false, nullptr, node_limit);
}

LookupEntry SearchCore::ProbeOr(Node& n,
                                MateLen len,
                                SearchThresholds thresholds,
                                PvConstructionSession& session,
                                bool resolved_from_protection,
                                bool* made_progress,
                                std::uint64_t node_limit) {
  return ProbeWithNodeLimit(
      n, len, session, node_limit, resolved_from_protection, made_progress, [&](auto& budget_policy) {
        return SearchPvQuery(n, thresholds, len, budget_policy, made_progress, FindRootMoveIndex(n), session);
      });
}

tt::SearchResult SearchCore::TightenProvenResult(Node& n, tt::SearchResult result) {
  if (result.Pn() != 0) {
    return result;
  }

  if (const auto strict_result = tt_.Retrieve<LookupMode::kExactLen>(n, result.GetProvenData().len).result;
      strict_result.Pn() == 0 && strict_result.GetProvenData().len <= result.GetProvenData().len &&
      IsUsablePvMove(n, strict_result.GetProvenData().pv_move)) {
    result = strict_result;
  }
  return result;
}

tt::SearchResult SearchCore::SearchImpl(Node& n, const SearchThresholds orig_thresholds, MateLen len) {
  NoBudgetPolicy budget_policy{};
  return SearchImplCore(n, orig_thresholds, len, budget_policy, nullptr, FindRootMoveIndex(n),
                        PvUpdateMode::kIncremental);
}

template <typename BudgetPolicy>
// p99 しきい値導入時点で超過している既存関数 (lines=191)。分割は行わない。
// NOLINTNEXTLINE(readability-function-size)
tt::SearchResult SearchCore::SearchImplCore(Node& n,
                                            const SearchThresholds orig_thresholds,
                                            MateLen len,
                                            BudgetPolicy& budget_policy,
                                            bool* made_progress,
                                            std::optional<RootMoveIndex> root_index,
                                            const PvUpdateMode pv_update_mode,
                                            PvConstructionSession* session) {
  if (made_progress) {
    *made_progress = false;
  }
  // 探索済み手数で打ち切らない探索では、手数を使い切った局面をここで確定させないと同じ葉を選び続ける。
  if (explore_to_len_ && len <= MateLen::Zero()) {
    return MakeZeroLenQueryResult(n);
  }
  const bool pv_construction_active = session != nullptr;
  LocalExpansion& local_expansion = GetTopExpansion();
  if (!budget_policy.Consume()) {
    return AccumulateForSearchImpl(local_expansion, n, len, pv_construction_active);
  }
  // 詰み探索では停止判定の結果を使い回し、ノード入口とループ周回で重複して評価しない。
  // 再評価の間に停止状態を変える処理はない。PV中は呼び出しごとに局所予算を消費するため従来どおり再評価する。
  bool stopped = ShouldStop();
  const auto stopped_now = [&] { return ordinary_stop_ ? stopped : (stopped = ShouldStop()); };
  if (stopped) {
    return AccumulateForSearchImpl(local_expansion, n, len, pv_construction_active);
  }

  if (n.GetDepth() >= kMaxDepthFromRoot - 1) {
    return tt::SearchResult::MakeRepetition(n.OrHand(), kRepetitionStartDepthLimit);
  }

  // 専有探索の再訪問では、同じ元履歴で認証した全AND証明だけを検索する。
  // TT数値や線形PVを証明へ昇格させず、探索境界より短い完成実長だけを返す。
  if (isolated_seeds_.source) {
    if (const auto proof = isolated_seeds_.source->FindSearchSeed(n, len);
        proof && !budget_policy.ShouldStop() && !stopped_now()) {
      LookupEntry entry;
      static_cast<NodeValue&>(entry) = proof->resolution.update;
      ++isolated_seeds_.hits;
      return MakeSearchResult(entry);
    }
  }

  const std::uint32_t orig_inc_flag = inc_flag_;

  if (is_main_thread_) {
    UpdateRootAndReport(n, root_index, pv_update_mode);
  }

  // 手順構築は全workerの合流後にmainだけで進み、GC担当workerは止まっている。mainがGCを引き継がないと、
  // 小さいTTが満杯になり、線形探索の走査が伸びて作業枠より先に実時間を使い切る。
  if (is_gc_thread_ || (pv_construction_active && is_main_thread_)) {
    MaybeCollectGarbage(n);
    // 専有TTのGC圧迫だけが局所状態として停止に変わる。共有monitorは次の判定で観測する。
    stopped = private_gc_pressure_stop_;
  }

  if (budget_policy.ShouldStop() || stopped_now()) {
    return AccumulateForSearchImpl(local_expansion, n, len, pv_construction_active);
  }
  // 直前に停止なしと判定した状態から節点数も予算も進んでいないので、次の周回の先頭では再判定しない。
  bool stop_checked = true;

  // TCA: 浅い結果を参照している場合、無限ループを防ぐため探索を少し延長する。
  if (local_expansion.DoesHaveOldChild()) {
    inc_flag_++;
  }

  tt::SearchResult curr_result = AccumulateForSearchImpl(local_expansion, n, len, pv_construction_active);
  SearchThresholds thresholds =
      inc_flag_ > 0 ? ApplyTCA(orig_thresholds, curr_result.Pn(), curr_result.Dn()) : orig_thresholds;
  bool updated_child = false;
  while ((std::exchange(stop_checked, false) || (!budget_policy.ShouldStop() && !stopped_now())) &&
         !IsSearchLimitExceeded(curr_result, thresholds, len, explore_to_len_)) {
    const ExpansionView view = local_expansion.GetView();
    // 他スレッドが探索中の最善手と同程度に有望な次善手があれば、そちらを先に探索して重複を減らす。
    std::uint32_t child_idx = 0;
    if (session == nullptr && busy_table_ != nullptr && busy_table_->Enabled() && view.Size() >= 2 &&
        n.GetDepth() > 0) {
      const NodeType node_type = n.GetNodeType();
      if (busy_table_->IsBusy(n.BoardKeyAfter(view.GetMove(0))) &&
          !busy_table_->IsBusy(n.BoardKeyAfter(view.GetMove(1))) && view.GetResult(1).Phi(node_type) > 0 &&
          view.GetResult(1).Phi(node_type) < kInfinitePnDn &&
          view.GetResult(1).Phi(node_type) <= view.GetResult(0).Phi(node_type) + kBusySwitchSlack &&
          view.GetResult(1).Phi(node_type) < ::komori::Phi(thresholds.thpn, thresholds.thdn, node_type)) {
        child_idx = 1;
      }
    }
    const Move best_move = view.GetMove(child_idx);
    const VisitState visit_state = view.GetResult(child_idx).GetUnknownData().visit_state;
    SearchThresholds child_thresholds = CalcChildThresholds(view, n.GetNodeType(), thresholds);
    if (const PnDn edge_cost = local_expansion.EdgeCostAt(child_idx);
        edge_cost != 0 && child_thresholds.thpn < kInfinitePnDn) {
      child_thresholds.thpn = sub_sat<PnDn>(child_thresholds.thpn, edge_cost);
    }
    if (child_idx != 0) {
      const NodeType node_type = n.GetNodeType();
      const PnDn child_phi = view.GetResult(child_idx).Phi(node_type);
      const PnDn thphi = ::komori::Phi(thresholds.thpn, thresholds.thdn, node_type);
      const PnDn new_thphi = std::min<PnDn>(thphi, child_phi + kPnDnStep + child_phi / (4 * kPnDnStep) * kPnDnStep);
      if (node_type == NodeType::kOrNode) {
        child_thresholds.thpn = new_thphi;
      } else {
        child_thresholds.thdn = new_thphi;
      }
    }
    std::optional<RootMoveIndex> child_root_index = root_index;
    if (is_main_thread_ && n.GetDepth() == 0) {
      child_root_index = root_moves_.GetIndex(best_move);
    }
    // 後続の全経路で代入してから使用し、SearchResult の事前初期化コストを避ける。
    tt::SearchResult child_result;  // NOLINT(cppcoreguidelines-pro-type-member-init)
    Key child_board_key{};
    {
      const BusyTable::Guard busy_guard{busy_table_, n.BoardKeyAfter(best_move)};
      n.DoMove(best_move);
      // 子局面を展開する。展開した expansion は UndoMove() の直前に忘れずに開放しなければならない。
      if (session == nullptr) {
        expansion_stack_.Emplace(tt_, n, visit_state, len - 1);
      } else {
        expansion_stack_.Emplace(tt_, n, visit_state, len - 1, RelaxedTag{}, session,
                                 &SearchCore::ApplySearchResultOverlay, true);
      }
      auto& child_expansion = GetTopExpansion();

      bool skip_child_search = false;
      if (visit_state == VisitState::kFirstVisit) {
        // オリジナルの TCA は bool の inc_flag に false を代入するが、ここでは非負整数へ拡張し 1 減らす。
        if (inc_flag_ > 0) {
          inc_flag_--;
        }

        // 子局面を初展開する場合、child_result を計算した時点で threshold を超過する可能性がある
        // しかし、SearchImpl をコールしてしまうと TCA の探索延長によりすぐに返ってこない可能性がある
        // ゆえに、この時点で Exceed している場合は SearchImpl を呼ばないようにする。
        const ExpansionView child_view = child_expansion.GetView();
        if (IsThresholdsExceeded(Pn(n.GetNodeType(), child_view), Dn(n.GetNodeType(), child_view), child_thresholds)) {
          child_result = AccumulateForSearchImpl(child_expansion, n, len - 1, pv_construction_active);
          const ExpansionView revealed_child_view = child_expansion.GetView();
          if (IsThresholdsExceeded(Pn(n.GetNodeType(), revealed_child_view), Dn(n.GetNodeType(), revealed_child_view),
                                   child_thresholds)) {
            skip_child_search = true;
          }
        }
      }
      if (explore_to_len_ && len - 1 <= MateLen::Zero()) {
        // 展開時の自明な詰み判定は手数の上限を見ないので、上限を超えた証明を親へ返さない。
        child_result = MakeZeroLenQueryResult(n);
      } else if (!skip_child_search) {
        child_result = SearchImplCore(n, child_thresholds, len - 1, budget_policy, nullptr, child_root_index,
                                      PvUpdateMode::kIncremental, session);
      }
      if (session != nullptr && !budget_policy.ShouldStop() && !ShouldStop()) {
        child_result = StoreResolveMateSearchResult(n, child_result);
      }
      expansion_stack_.Pop();
      child_board_key = n.BoardKey();
    }  // busy_guard
    n.UndoMove();

    bool stop_now = budget_policy.ShouldStop();
    if (!stop_now) {
      stopped = ShouldStop();
      stop_now = stopped;
    }
    if (stop_now) {
      inc_flag_ = std::min(inc_flag_, orig_inc_flag);
      if (session == nullptr && child_result.IsFinal()) {
        // 停止を検出した時点で子が確定していれば、結果を捨てずに反映してから戻る。
        assert(local_expansion.GetView().GetMove(child_idx) == best_move);
        local_expansion.Update(&tt_, n, child_idx, child_result, child_board_key);
        updated_child = true;
        curr_result = AccumulateForSearchImpl(local_expansion, n, len, pv_construction_active);
      }
      if (made_progress) {
        *made_progress = updated_child;
      }
      return curr_result;
    }
    stop_checked = true;
    assert(local_expansion.GetView().GetMove(child_idx) == best_move);
    local_expansion.Update(&tt_, n, child_idx, child_result, child_board_key);
    updated_child = true;
    if (is_main_thread_ && n.GetDepth() == 0 && child_root_index) {
      root_moves_[*child_root_index].UpdateResult(child_result);
    }
    curr_result = AccumulateForSearchImpl(local_expansion, n, len, pv_construction_active);

    if (inc_flag_ > 0) {
      // TCA 継続中ならしきい値を伸ばす。このとき、探索開始時点のしきい値を基準にして TCA を適用する。
      thresholds = ApplyTCA(orig_thresholds, curr_result.Pn(), curr_result.Dn());
    } else if (orig_inc_flag > 0) {
      // TCA の展開が終わったので、いったん親局面に戻る
      break;
    } else if (session == nullptr && std::is_same_v<BudgetPolicy, NoBudgetPolicy> &&
               static_cast<std::uint32_t>(n.GetDepth()) >= tca_reset_min_depth_) {
      // この局面自身が TCA を起こした場合も、延長が終わったら元のしきい値へ戻す。戻さないと、親より大きい
      // しきい値のまま深い局面に留まり、根へ戻らない(回帰テスト: tests/search/tca_threshold_restore_test.cpp)。
      // 手順構築と予算つき probe は延長後のしきい値で深く潜ることに頼るので戻さない。
      thresholds = orig_thresholds;
    }
  }

  inc_flag_ = std::min(inc_flag_, orig_inc_flag);
  if (made_progress) {
    *made_progress = updated_child;
  }
  if (session != nullptr && updated_child) {
    curr_result = StoreResolveMateSearchResult(n, curr_result);
  }
  return curr_result;
}

void SearchCore::UpdateRootAndReport(const Node& n,
                                     const std::optional<RootMoveIndex> root_index,
                                     const PvUpdateMode pv_update_mode) {
  if (n.GetDepth() > 0) {
    if (root_index) {
      root_moves_[*root_index].Visit(n.GetDepth());
      if (pv_update_mode == PvUpdateMode::kResync) {
        root_moves_[*root_index].SyncPv(ToView(n.MovesFromStart()));
      } else {
        root_moves_[*root_index].UpdatePv(n.MovesFromStart().back(), n.GetDepth());
      }
    }
    if (monitor_.ShouldPrint() && reporter_) {
      reporter_->OutputNodeState(n);
    }
  }
}

std::optional<RootMoveIndex> SearchCore::FindRootMoveIndex(const Node& n) const {
  // 修復の経路なし探索は深さ0でない局面から手順なしで始まる。
  if (!is_main_thread_ || n.GetDepth() == 0 || n.MovesFromStart().empty()) {
    return std::nullopt;
  }
  return root_moves_.GetIndex(n.MovesFromStart().front());
}

void SearchCore::BeginTtWriteUndo() {
  if (undo_gc_stop_) {
    MaybeCollectGarbage(undo_gc_or_color_);
  }
  tt_.BeginWriteUndo();
}

void SearchCore::MaybeCollectGarbage(const Node& n) {
  MaybeCollectGarbage(n.OrColor());
}

void SearchCore::MaybeCollectGarbage(Color or_color) {
  // 取消しの区間の中のGCは全slotを記録し、rollbackでGCごと戻る。区間ではGCせず、要る量に達したら
  // `UndoGcStopped()` で区間の探索を止める。区間を閉じた後の最初の呼出しで、確認の時期を待たずにGCする。
  const bool deferred = tt_.RegularGcDeferred();
  if (deferred && undo_gc_stop_) {
    return;
  }
  const bool forced = !deferred && std::exchange(undo_gc_stop_, false);
  const auto gc_progress = [this] { TickBlockingProgress(); };
  if (private_gc_next_nodes_) {
    const auto nodes = monitor_.NodeCount();
    if ((nodes < *private_gc_next_nodes_ && !forced) || private_gc_pressure_stop_) {
      return;
    }
    // 強制確認は区間のrollbackで使用率が戻っていても、GC停止した試行を同じ状態で繰り返さないためGCする。
    if (!forced && tt_.GetRegularTable().CalculateHashRate() < kExecuteGcHashRate) {
      const auto capacity = tt_.GetRegularTable().Capacity();
      private_gc_next_nodes_ = PvWorkBudget::End(nodes, std::max<std::uint64_t>(1, capacity / 8));
      return;
    }
    if (deferred) {
      undo_gc_stop_ = true;
      undo_gc_or_color_ = or_color;
      return;
    }
    const auto capacity = tt_.GetRegularTable().Capacity();
    private_gc_next_nodes_ = PvWorkBudget::End(nodes, std::max<std::uint64_t>(1, capacity / 8));
    const auto stats = tt_.CollectGarbage(kGcRemovalRatio, or_color, /*keep_proven=*/false, gc_progress);
    ++private_gc_count_;
    // 保護済みfinal等で回収できない表を、全slot走査で使い続けない。
    private_gc_pressure_stop_ = stats.IsUnderPressure(capacity);
    return;
  }
  if (forced || monitor_.ShouldCheckHashfull()) {
    const double hash_rate = tt_.CalculateHashRate();

    if (deferred && hash_rate >= kExecuteGcHashRate) {
      // 確認の時期を進めない。区間の外の最初の呼出しは `forced` でGCする。
      undo_gc_stop_ = true;
      undo_gc_or_color_ = or_color;
      return;
    }
    if (forced || hash_rate >= kExecuteGcHashRate) {
      tt_.CollectGarbage(kGcRemovalRatio, or_color, keep_proven_on_gc_, gc_progress);
    }
    monitor_.ResetNextHashfullCheck();
  }
}

tt::SearchResult SearchCore::SearchIsolatedProbe(Node& n,
                                                 SearchThresholds thresholds,
                                                 MateLen len,
                                                 IsolatedProbeBudget& budget) {
  return SearchImplCore(n, thresholds, len, budget, nullptr, std::nullopt, PvUpdateMode::kIncremental);
}

template LocalExpansion& SearchCore::PushExpansion<LookupMode::kRelaxed>(Node& n,
                                                                         VisitState visit_state,
                                                                         MateLen len,
                                                                         RelaxedTag strategy,
                                                                         const void* result_overlay_context,
                                                                         LocalExpansion::ResultOverlay result_overlay);
template LocalExpansion& SearchCore::PushExpansion<LookupMode::kExactLen>(Node& n,
                                                                          VisitState visit_state,
                                                                          MateLen len,
                                                                          ExactLenTag strategy,
                                                                          const void* result_overlay_context,
                                                                          LocalExpansion::ResultOverlay result_overlay);
template tt::SearchResult SearchCore::SearchImplCore<IsolatedProbeBudget>(Node& n,
                                                                          SearchThresholds thresholds,
                                                                          MateLen len,
                                                                          IsolatedProbeBudget& budget_policy,
                                                                          bool* made_progress,
                                                                          std::optional<RootMoveIndex> root_index,
                                                                          PvUpdateMode pv_update_mode,
                                                                          PvConstructionSession* session);
template ScopedExpansion::ScopedExpansion(SearchCore&,
                                          Node&,
                                          VisitState,
                                          MateLen,
                                          RelaxedTag,
                                          const void*,
                                          LocalExpansion::ResultOverlay);
template ScopedExpansion::ScopedExpansion(SearchCore&,
                                          Node&,
                                          VisitState,
                                          MateLen,
                                          ExactLenTag,
                                          const void*,
                                          LocalExpansion::ResultOverlay);

}  // namespace komori::search
