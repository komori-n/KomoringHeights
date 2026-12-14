// check-file-lines: ignore 行数上限 (p99) 導入時点で超過している既存ファイル。分割は別課題。
#include "komori/search/core/search_core.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <limits>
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
#include "komori/search/core/busy_table.hpp"
#include "komori/search/core/search_core_diagnostics.hpp"
#include "komori/search/core/search_core_internal.hpp"
#include "komori/search/expansion/expansion_evaluator.hpp"
#include "komori/search/expansion/local_expansion.hpp"
#include "komori/search/expansion/search_thresholds.hpp"
#include "komori/search/params/thread_initialization.hpp"
#include "komori/search/pv/budget/memory_budget.hpp"
#include "komori/search/pv/budget/work_budget.hpp"
#include "komori/search/pv/certificate/interposition_certificate.hpp"
#include "komori/search/pv/certificate/proof_certificate_reader.hpp"
#include "komori/search/pv/certificate/selection_compare.hpp"
#include "komori/search/pv/certificate/witness_traversal.hpp"
#include "komori/search/pv/fail_safe_pv.hpp"
#include "komori/search/pv/length_first_poc.hpp"
#include "komori/search/pv/repair/defense_audit.hpp"
#include "komori/search/pv/repair/local_restoring_proof.hpp"
#include "komori/search/pv/resolve/resolve_mate_candidates.hpp"
#include "komori/search/pv/resolve/resolve_mate_lookup.hpp"
#include "komori/search/pv/resolve/restoring_guide_memo.hpp"
#include "komori/search/pv/rule/redundant_interposition.hpp"
#include "komori/search/pv/rule/validation.hpp"
#include "komori/search/pv/types/canonical_pool.hpp"
#include "komori/shogi/hands.hpp"
#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/move_picker.hpp"
#include "komori/shogi/moves.hpp"
#include "komori/shogi/node.hpp"
#include "komori/shogi/splitted_hand.hpp"
#include "komori/shogi/typedefs.hpp"
#include "komori/tt/search_result.hpp"

namespace komori::search {

namespace {
/// 他スレッドが探索中の最善手を避けて次善手へ切り替えてよい Phi 差の上限（実験で kPnDnUnit が最良）
constexpr PnDn kBusySwitchSlack = kPnDnUnit;
/// 診断出力だけに使う。1回の ProbeAnd がこの nodes 以上を使ったら trace に出す。

/// 選んだ手順の手数から根のメモ定義の手数を引いた値。手数が未確認なら値を持たない。
std::optional<int> MemoRootLenExcess(const PvConstructionSession& session, const std::optional<MovesFromRoot>& pv) {
  if (session.memo_root.root_len <= 0 || !pv) {
    return std::nullopt;
  }
  return static_cast<int>(pv->size()) - session.memo_root.root_len;
}

/// OR局面 `n` のメモ定義の最短手数(`max_len` 以下)とその初手。詰まないか読み切れなければ値を持たない。
std::optional<std::pair<int, Move>> ShortestMemoWithin(memo_exact::ExactSolver& solver, Node& n, int max_len) {
  for (int len = 1; len <= max_len; len += 2) {
    const auto within = solver.Within(n, len);
    if (solver.Exhausted()) {
      return std::nullopt;
    }
    if (within.ok) {
      return std::pair{len, within.best};
    }
  }
  return std::nullopt;
}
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

SearchCore::SearchCore(SearchMonitor& monitor,
                       tt::TranspositionTable& tt,
                       RootMoves& root_moves,
                       std::uint32_t thread_id,
                       bool is_main_thread,
                       bool is_gc_thread,
                       std::uint32_t pv_construction_iteration,
                       bool enable_pv_redundant_interposition)
    : monitor_{monitor},
      tt_{tt},
      root_moves_{root_moves},
      thread_id_{thread_id},
      is_main_thread_{is_main_thread},
      is_gc_thread_{is_gc_thread},
      pv_construction_iteration_{pv_construction_iteration},
      enable_pv_redundant_interposition_{enable_pv_redundant_interposition} {}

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
  if (!SearchAndUpdateCandidates(n, candidates, MateLen{root_pv->size() - 1}, session)) {
    return false;
  }
  // 内側の構築の session は残らない。KH の手順がメモ定義と同じ長さだとメモ定義の反復も始まらないので、
  // 打合の有効性をここで決め直さないと、メモ定義で有効合の打合を無駄合として根から除く。
  session.memo_exact_probe_active = true;
  // 仮想捕獲で有効合とした打合も、根の手順の手数+2の地平まで捕獲後の詰みを探してメモ定義で判定する。
  session.memo_capture_mate_horizon = static_cast<int>(root_pv->size()) + 2;
  ProbeCaptureDependentDrops(n, candidates, /*on_pv=*/true, session);
  MarkInvalidInterpositions(n, candidates, session);
  SortResolveCandidates(candidates, PreferResolveMateAndCandidate);
  RemoveRedundantInterpositions(candidates, &session.stats);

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

std::uint64_t SearchCore::PublishCompletedPvNodeEnd(std::atomic<std::uint64_t>* shared, std::uint64_t node_end) {
  if (!shared) {
    return node_end;
  }
  auto previous = shared->load(std::memory_order_relaxed);
  while ((previous == 0 || node_end < previous) &&
         !shared->compare_exchange_weak(previous, node_end, std::memory_order_relaxed)) {
  }
  return previous == 0 ? node_end : std::min(previous, node_end);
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
  return ordinary_stop_ ? monitor_.ShouldStopOrdinary(thread_id_) : monitor_.ShouldStop(thread_id_);
}

bool SearchCore::IsOrdinaryStopState() const {
  return !PvWorkBudget::Active() && !PvWorkBudget::TotalActive() && !PvMemoryBudget::Current() &&
         !PvWorkBudget::ExtraShorten::Active() && !private_gc_pressure_stop_ && !pv_node_end_ &&
         !completed_pv_node_end_ && !completed_pv_shorten_active_;
}

std::uint64_t SearchCore::PvTotalNodeLimit() const {
  if (pv_diagnostics_.pv_work_limits && !pv_diagnostics_.pv_work_limits->empty()) {
    const PvWorkBudget::Config config{*pv_diagnostics_.pv_work_limits};
    if (config.good) {
      return config.Get(PvLimit::kPvTotalNodes);
    }
  }
  return PvWorkBudget::Default(PvLimit::kPvTotalNodes);
}

bool SearchCore::ShouldStopLocal(bool shared_stopped) {
  // 局所停止: PV予算系（private GC圧・追加短縮枠・容量・全体node上限・作業予算・node上限）。この SearchCore
  // だけに効く。
  if (private_gc_pressure_stop_ || UndoGcStopped() || (undo_byte_end_ && TtWriteUndoPeakBytes() > *undo_byte_end_)) {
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
        << " shorten_budget_exhausted=" << session.shorten_limit_hit
        << " resolve_mate_budget_exhausted=" << session.resolve_mate_limit_hit
        << " resolve_mate_tt_witness_budget_exhausted=" << session.tt_witness_limit_hit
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

// 停止後に採用する手順は、現在の履歴で全合法応手を読んだ証明から得る。
// ResolveMate の線形 witness や TT の proven 値だけでは全応手の証明にならない。
void SearchCore::CapturePvStopCertificate(std::optional<MovesFromRoot>* completed_on_stop,
                                          const PvValidator& validator,
                                          Node& n,
                                          MateLen max_len) {
  if (!completed_on_stop || *completed_on_stop || !validator || !n.HasReceiptSupportedHistory() ||
      n.RepetitionStartOrInferior() || monitor_.ShouldStop(thread_id_, true)) {
    return;
  }
  const auto certificate_start_nodes = monitor_.NodeCount();
  PvProofCertificateReadStatus status;
  PvProofCertificateReadDiagnostics diagnostics;
  const auto consume = [&] { return !monitor_.ShouldStop(thread_id_, true) && !PvMemoryBudget::LimitHit(); };
  const auto proof =
      ReadCurrentTtPvProofCertificate(n, tt_, max_len, consume, status, diagnostics, kPvProofCertificateNodeLimit);
  if (proof && HasCompletedPvProofRootContract(n, *proof, max_len, std::nullopt, kPvProofCertificateNodeLimit)) {
    const auto pv = MovesFromWitness(proof->resolution);
    if (validator(pv) && IsStrictPvTerminal(n, pv) && consume()) {
      *completed_on_stop = pv;
    }
  }
  if (reporter_) {
    reporter_->DiagStream() << "pv stop certificate completed=" << completed_on_stop->has_value()
                            << " reason=" << status.reason << " start_nodes=" << certificate_start_nodes;
  }
}

bool SearchCore::HasReachedRefinementGoal(const PvValidator& validator,
                                          Node& n,
                                          std::optional<MovesFromRoot>& last_successful_pv,
                                          std::optional<NodeValue>& selected_root_update) {
  if (!optional_pv_refinement_max_len_ || !selected_root_update || selected_root_update->effective_unused != 0 ||
      !last_successful_pv ||
      last_successful_pv->size() > static_cast<std::size_t>(optional_pv_refinement_max_len_->Len()) || !validator ||
      ShouldStop() || !validator(*last_successful_pv) || !ValidatePvSuffix(n, *last_successful_pv, nullptr)) {
    return false;
  }
  const auto undo = RollForwardScoped(
      n,
      Span<const Move>{last_successful_pv->empty() ? nullptr : &(*last_successful_pv)[0], last_successful_pv->size()});
  return n.GetNodeType() == NodeType::kAndNode && n.Pos().in_check() && n.Pos().is_mated() && Count(n.OrHand()) == 0;
}

void SearchCore::ExportOrdinaryPvResult(std::shared_ptr<const PvOrdinaryRuleResult>* ordinary_result,
                                        const PvValidator& validator,
                                        Node& n,
                                        PvConstructionSession& session,
                                        std::optional<MovesFromRoot>& last_successful_pv,
                                        std::optional<NodeValue>& selected_root_update,
                                        std::optional<MateResolution>& selected_root_result) {
  if (ordinary_result && validator && selected_root_update && selected_root_result &&
      selected_root_result->has_witness && selected_root_result->witness && last_successful_pv &&
      !last_successful_pv->empty() && !ShouldStop() && !session.resolve_mate_limit_hit &&
      !session.tt_witness_limit_hit && !PvMemoryBudget::LimitHit() && n.HasReceiptSupportedHistory() &&
      validator(*last_successful_pv) && ValidatePvSuffix(n, *last_successful_pv, nullptr) &&
      IsStrictPvTerminal(n, *last_successful_pv)) {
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

bool SearchCore::FinalizeRestoringDisplay(bool final_restoring_loop_display,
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
  if (!final_restoring_loop_display || ordinary_result || !last_successful_pv || !selected_root_update || !validator ||
      ShouldStop() || session.resolve_mate_limit_hit || session.tt_witness_limit_hit) {
    return false;
  }
  const auto started_nodes = monitor_.NodeCount();
  const auto started_time = monitor_.ElapsedMs();
  const bool finalization = session.root_work_owner && PvWorkBudget::Active();
  auto& spent_nodes = finalization ? session.finalization_audit_read_nodes : session.certified_repair_nodes;
  const auto node_limit =
      finalization ? PvWorkBudget::Get(PvLimit::kFinalizationNodes) : session.certified_repair_node_limit;
  const auto initial_nodes = spent_nodes;
  const auto initial_ms = session.certified_repair_ms;
  const auto account = Defer([&] {
    spent_nodes = PvWorkBudget::End(initial_nodes, monitor_.NodeCount() - started_nodes);
    session.certified_repair_ms = PvWorkBudget::End(initial_ms, monitor_.ElapsedMs() - started_time);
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
          (ShouldStop() ? 1U : 0U) | (PvMemoryBudget::LimitHit() ? 2U : 0U) |
          (reads >= session.certified_repair_certificate_limit ? 4U : 0U) |
          (!PvWorkBudget::HasNodeRoom(initial_nodes, monitor_.NodeCount() - started_nodes, node_limit) ? 8U : 0U) |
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
  if (reporter_) {
    reporter_->DiagStream()
        << "pv local restoring phase=begin enabled=1 root_h_required=0 selection_entry=before_refinement before="
        << last_successful_pv->size() << " unused=" << static_cast<unsigned>(actual_previous_unused);
  }
  // 通常callerはDispatchAllの合流後。以降のreader/Verifier/validatorはTTへ書かない。
  // cacheはこのpass内だけで破棄し、通常refinement/次のjob/Store/GCを越えて保持しない。
  PvRestoringGuideMemo guide_memo{tt_};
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
  if (reporter_) {
    reporter_->DiagStream()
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
        << " budget_nodes=" << PvWorkBudget::End(initial_nodes, monitor_.NodeCount() - started_nodes)
        << " budget_node_limit=" << node_limit
        << " budget_ms=" << PvWorkBudget::End(initial_ms, monitor_.ElapsedMs() - started_time)
        << " reason=" << status.reason << " failed_depth=" << status.failed_context[4]
        << " first_rule_failure=" << status.first_rule_failure;
  }
  if (accepted && display) {
    if (reporter_) {
      for (const auto& sample : status.selected) {
        reporter_->DiagStream() << "pv local restoring exclusion drop=" << sample.drop
                                << " parent_depth=" << sample.parent << " anchor_sample=" << sample.anchor
                                << " before_hand=" << static_cast<std::uint64_t>(sample.before)
                                << " after_hand=" << static_cast<std::uint64_t>(sample.after)
                                << " all_prefix_leaves_strict=1";
      }
    }
    last_successful_pv = display->moves;
    if (selected_unused) {
      *selected_unused = display->unused;
    }
  }
  return accepted;
}

std::optional<MovesFromRoot> SearchCore::TryLengthFirstPv(const std::vector<Move>* root_baseline,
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
      n.GetDepth() == 0 && n.GetNodeType() == NodeType::kOrNode && !ShouldStop() && !PvMemoryBudget::LimitHit() &&
      RemainingPvWork() > 0) {
    std::uint64_t steps = 0;
    const auto start_time = monitor_.ElapsedMs();
    const auto start_nodes = monitor_.NodeCount();
    const auto initial_nodes = session.certified_repair_nodes;
    const auto initial_ms = session.certified_repair_ms;
    const auto account = Defer([&] {
      session.certified_repair_nodes = PvWorkBudget::End(initial_nodes, monitor_.NodeCount() - start_nodes);
      session.certified_repair_ms = PvWorkBudget::End(initial_ms, monitor_.ElapsedMs() - start_time);
    });
    bool reader_exhausted = false;
    const auto consume = [&] {
      if (reader_exhausted || ShouldStop() || PvMemoryBudget::LimitHit() || RemainingPvWork() == 0 ||
          session.certified_repair_calls >= session.certified_repair_call_limit || steps >= kPvLengthFirstMaxSteps ||
          !PvWorkBudget::HasNodeRoom(initial_nodes, monitor_.NodeCount() - start_nodes,
                                     session.certified_repair_node_limit)) {
        return false;
      }
      ++steps;
      ++session.certified_repair_calls;
      return true;
    };
    const auto disproven = [&](const Node& current) {
      tt::PvLookup known{current.OrHand(), current.GetDepth()};
      const bool read_complete = tt_.ForEachEntryBudgeted(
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
    if (reporter_) {
      reporter_->DiagStream() << "pv length first proof start";
    }
    const auto receipt = proof.Improve(*root_baseline, held);
    if (reporter_) {
      reporter_->DiagStream() << "pv length first proof steps=" << steps << " completed=" << static_cast<bool>(receipt)
                              << " reason=" << proof.Reason() << " elapsed_ms=" << monitor_.ElapsedMs() - start_time
                              << " nodes=" << monitor_.NodeCount() - start_nodes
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
    if (preserves_held && !ShouldStop() && receipt->Matches(n, *root_baseline) && validator(receipt->Moves()) &&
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

// 初回も改善後も、元探索の上界以内のstrict・実余0表示を検証して取得方針へ渡す。
// 子H・全応手証明・最短性は作らず、通常比較と合駒後の子依存は引き続き取得する。
void SearchCore::UpdateStrictZeroSelection(MateLen max_len,
                                           Node& n,
                                           PvConstructionSession& session,
                                           std::optional<MovesFromRoot>& last_successful_pv,
                                           std::optional<NodeValue>& selected_root_update,
                                           bool& selected_line_validated,
                                           bool& selected_strict) {
  if (session.strict_zero_selected || !session.root_work_owner || !PvWorkBudget::NormalEnabled() ||
      !selected_line_validated || !selected_strict || !selected_root_update ||
      selected_root_update->effective_unused != 0 || max_len >= MateLen::MaxLen() ||
      selected_root_update->len > max_len || !last_successful_pv || ShouldStop()) {
    return;
  }
  const auto undo = RollForwardScoped(
      n,
      Span<const Move>{last_successful_pv->empty() ? nullptr : &(*last_successful_pv)[0], last_successful_pv->size()});
  session.strict_zero_selected = n.GetNodeType() == NodeType::kAndNode && n.Pos().in_check() && n.Pos().is_mated() &&
                                 Count(n.OrHand()) == 0 && !ShouldStop();
}

void SearchCore::ArmCompletedPvNodeEnd(bool completed_pv_work_cap,
                                       std::atomic<std::uint64_t>* shared_completed_node_end,
                                       PvConstructionSession& session) {
  if (!completed_pv_work_cap || completed_pv_node_end_ || !session.strict_zero_selected) {
    return;
  }
  const auto now = monitor_.NodeCount();
  const auto shared_node_end = PublishCompletedPvNodeEnd(
      shared_completed_node_end, PvWorkBudget::End(now, PvWorkBudget::Get(PvLimit::kRepairNodes)));
  // 完成PV以後のShortenMate追加仕事を、初回とrootで共有するnode枠に収める。
  completed_pv_node_end_ =
      std::min(shared_node_end, PvWorkBudget::End(now, PvWorkBudget::Get(PvLimit::kOptionalCompletedNodes)));
}

std::optional<MateResolution> SearchCore::ReconstructStrictDisplay(Node& n,
                                                                   MateLen max_len,
                                                                   PvConstructionSession& session,
                                                                   std::optional<MovesFromRoot>& last_successful_pv,
                                                                   bool& strict_display_reconstruct_attempted) {
  strict_display_reconstruct_attempted = true;
  const auto old_strict_display = std::exchange(strict_display_, StrictDisplayState{true, n.GetDepth(), max_len});
  session.complete_chain_failures.clear();
  session.tt_witness_materialized_lookups.clear();
  ++session.tt_witness_epoch;
  const auto restore = Defer([&] {
    strict_display_ = old_strict_display;
    session.complete_chain_failures.clear();
    session.tt_witness_materialized_lookups.clear();
    ++session.tt_witness_epoch;
  });
  auto resolution = ResolveMate(n, max_len, session);
  if (resolution && resolution->update.effective_unused == 0 &&
      HasStrictPvRuleDisplay(n, *resolution, [this] { return !ShouldStop(); })) {
    return resolution;
  }
  const auto original = certified_repair_state_.FindActualRoot(WitnessContext(n), max_len);
  if (!original || !last_successful_pv || ShouldStop() || session.resolve_mate_limit_hit ||
      session.tt_witness_limit_hit) {
    return resolution;
  }
  const auto started = monitor_.NodeCount();
  const auto initial = session.finalization_audit_read_nodes;
  const auto account = Defer(
      [&] { session.finalization_audit_read_nodes = PvWorkBudget::End(initial, monitor_.NodeCount() - started); });
  bool stopped = false;
  std::uint64_t reads = 0;
  const auto consume = [&] {
    stopped =
        stopped || reads >= session.certified_repair_certificate_limit || ShouldStop() || PvMemoryBudget::LimitHit() ||
        !PvWorkBudget::HasNodeRoom(initial, monitor_.NodeCount() - started,
                                   PvWorkBudget::Get(PvLimit::kFinalizationNodes)) ||
        session.certified_repair_calls >= session.certified_repair_call_limit || session.TtWitnessReadsExhausted();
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
      retained = verified && !stopped && certified_repair_state_.RetainRule(n, rule, consume);
      if (retained) {
        resolution = completed->resolution;
      }
    }
  }
  return resolution;
}

void SearchCore::EnablePvContinuation(std::optional<MovesFromRoot>& last_successful_pv,
                                      bool& continuation_active,
                                      bool validated) {
  if (continuation_active || !validated || !last_successful_pv || ShouldStop()) {
    return;
  }
  // 検証済み完成手順を保持できる場合だけ局所停止を有効にし、改善による時計延長はしない。
  continuation_active = true;
  if (reporter_) {
    reporter_->DiagStream() << "pv continuation budget global_remaining_ms=" << monitor_.RemainingMs(thread_id_);
  }
}

// 駒余り削減中の詰み探索は従来の予算を維持する。余りなしの保存候補だけ再構築枠を予約する。
void SearchCore::UpdateWitnessReconstructReady(PvConstructionSession& session,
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

void SearchCore::PrepareRefinementSlice(ConstructPvFrame& f, RefinementIteration& it) {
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
  tt_.AdvanceProtectionGeneration();
  ReportPvConstructionStage("advance_protection", iteration, true, false,
                            root_update ? root_update->len : MateLen::Zero(), session, stage_start_time,
                            stage_start_nodes);

  // 初回完成前も総枠をShortenMateと再構築に分け、ShortenMate中断後は元上界からTTを再読する。
  const auto iteration_limit = f.iteration_limit;
  const bool first_witness_reserve =
      !last_successful_pv && PvWorkBudget::Active() && iteration + 1 < iteration_limit && RemainingPvWork() > 1;
  session.shorten_budget_active = last_successful_pv.has_value() || first_witness_reserve;
  session.shorten_limit_hit = false;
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
    const auto scan_start = monitor_.NodeCount();
    const auto scan = [&](auto&& self, const PvNodePtr<const PvWitnessNode>& witness, unsigned depth) -> void {
      if (!witness) {
        return;
      }
      if (depth >= 128 || ShouldStop() || PvMemoryBudget::LimitHit() ||
          RemainingPvWork() <= session.certified_repair_witness_reserve ||
          monitor_.NodeCount() - scan_start >= kPvProbeLimit || witness->Context() != WitnessContext(n)) {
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
      if (ShouldStop() || RemainingPvWork() <= session.certified_repair_witness_reserve ||
          monitor_.NodeCount() - scan_start >= kPvProbeLimit) {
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
    session.refinement.shorten_reconstruct_node_end = PvWorkBudget::End(monitor_.NodeCount(), RemainingPvWork() / 2);
  } else if (consider_short_slice && !competing_defense && !uncertain_defense_scan) {
    session.refinement.shorten_reconstruct_node_end = PvWorkBudget::End(monitor_.NodeCount(), RemainingPvWork() / 8);
  } else if (PvWorkBudget::Active() && selected_line_validated && selected_root_update &&
             selected_root_update->effective_unused > 0 && iteration + 1 < iteration_limit) {
    session.refinement.shorten_reconstruct_node_end =
        PvWorkBudget::End(monitor_.NodeCount(), RemainingPvWork() / 2 / (iteration_limit - iteration));
  } else {
    session.refinement.shorten_reconstruct_node_end.reset();
  }
  session.finalization_ready =
      session.finalization_ready ||
      std::any_of(certified_repair_state_.rule_proofs.begin(), certified_repair_state_.rule_proofs.end(),
                  [](const auto& owned) { return owned.quality_admitted; });
  if (reporter_ && session.quality_config.requested) {
    auto stream = reporter_->DiagStream();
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
RefinementFlow SearchCore::RunRefinementShortenStage(ConstructPvFrame& f, RefinementIteration& it) {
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
      const auto stopped = [&] { return ShouldStop() || session.ShouldStop() || !session.Consume(); };
      const auto capture = [&](const PvWitnessNode* owner) {
        if (ShouldStop() || session.shorten_limit_hit || session.ShouldStop()) {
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
        return static_cast<bool>(TryCertifiedAndRepair(n, child->Update().len - 1, session, child.get()).admitted_rule);
      };
      VisitSelectedPvWitnessChildFirst(n, session.certified_frontier.selected.get(), stopped, capture);
    }
  };
  acquire_capture_dependencies();
  const bool deferred_proposal_repaired =
      !post_adoption_extra_shorten_finished &&
      (RepairDeferredOrProposals(n, session) || RepairSelectedDeepOrNodes(n, session));
  const auto selected_or_repair = post_adoption_extra_shorten_finished || deferred_proposal_repaired
                                      ? std::nullopt
                                      : RepairSelectedOrCandidates(n, session);
  session.refinement.certified_frontier_reconstruct_due = deferred_proposal_repaired;
  // 局所H/Rの完成だけでは根の品質改善を保証しない。通常比較を続け、既存総枠と予約で停止する。
  // 不採用の再構築だけで残り反復を使わず、保持した証明を通常ShortenMateと最終化の双方へ渡す。
  std::optional<ShortenResult> shorten_result;
  session.root_tied_alternative = false;
  session.stopped_root_proposal.reset();
  if (selected_or_repair) {
    shorten_result.emplace(ShortenResult{selected_or_repair->update, true, MateShorteningKind::kAdmittedRule});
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
                                                                        monitor_.NodeCount()};
    const auto old_shorten_active = completed_pv_shorten_active_;
    completed_pv_shorten_active_ = completed_pv_node_end_.has_value();
    session.shorten_root_depth = n.GetDepth();
    shorten_result = ShortenMate(n, attempt_max_len, session, session.certified_frontier.Expected(iteration_witness));
    session.shorten_root_depth = -1;
    const bool completed_pv_node_exhausted =
        completed_pv_shorten_active_ && monitor_.NodeCount() >= *completed_pv_node_end_;
    completed_pv_shorten_active_ = old_shorten_active;
    if (completed_pv_node_exhausted) {
      shorten_result.reset();
    }
    session.shorten_search_call_limit = old_shorten_limit;
    if (post_adoption_extra_shorten_phase.Finish(monitor_.NodeCount())) {
      session.witness_reconstruct_due = true;
      session.shorten_limit_hit = true;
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
  ReportPvConstructionStage("shorten", iteration, shorten_result.has_value(), false,
                            shorten_result ? shorten_result->update.len : MateLen::Zero(), session, stage_start_time,
                            stage_start_nodes);
  session.refinement.shorten_reconstruct_node_end.reset();
  session.shorten_budget_active = false;
  session.shorten_limit_hit = false;
  if (session.refinement.deferred_frontier_yielded && !session.post_adoption_extra_shorten.Exhausted()) {
    // 局所中断の結果やTT選択を採用せず、保持した検証済み手順のownerへ復帰する。
    root_result = selected_root_result;
    root_update = selected_root_update;
    iteration_witness = selected_root_result->witness;
    if (reporter_) {
      reporter_->DiagStream() << "pv deferred frontier yield iteration=" << iteration
                              << " remaining_ms=" << RemainingPvTimeMs()
                              << " selected_len=" << selected_root_update->len;
    }
    return RefinementFlow::kNextIteration;
  }
  finalizing = ((session.finalization_ready && session.finalization_due) || session.witness_reconstruct_due ||
                session.refinement.certified_frontier_reconstruct_due) &&
               !monitor_.ShouldStop(thread_id_, /*force_check=*/true) && !ShouldStop();
  if (!shorten_result && !finalizing) {
    if (last_successful_pv) {
      exit_reason = "shorten_failed_with_fallback";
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
       RootHasNoShorterMemoMate(n, session, static_cast<int>(last_successful_pv->size())))) {
    // 根の手ごとの構築では、反復を足さないと分かっていれば打ち切らずに代替手を読み足す(short1000 rank 349)。
    if (session.alternatives_incomplete && CanStartMemoExactProbe(f) && (n.GetDepth() == 0 || NeedsMemoExactProbe(f))) {
      // メモ定義の判定は、最初に収束した段で始めると短い手順へ届く。後の段へ遅らせない。
      if (reporter_) {
        reporter_->DiagStream() << "pv construction converged: iteration=" << iteration
                                << " reason=alternatives_incomplete len=" << shorten_result->update.len;
      }
      exit_reason = "alternatives_incomplete";
      return RefinementFlow::kExit;
    }
    if (session.alternatives_incomplete) {
      // 調べ残した代替手は次の段で読み足せる。反復上限か PV の node 予算まで収束とみなさない。
      return RefinementFlow::kNextIteration;
    }
    if (reporter_) {
      reporter_->DiagStream() << "pv construction converged: iteration=" << iteration
                              << " reason=unchanged_selection len=" << shorten_result->update.len;
    }
    exit_reason = "unchanged_selection";
    return RefinementFlow::kExit;
  }
  if (ShouldStop()) {
    exit_reason = "stop";
    return RefinementFlow::kExit;
  }
  return RefinementFlow::kProceed;
}

RefinementFlow SearchCore::ReconstructRefinementRoot(ConstructPvFrame& f, RefinementIteration& it) {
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
  session.resolve_mate_limit_hit = false;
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
  session.tt_witness_limit_hit = false;
  // ShortenMate により TT の選択候補が変わり得るため、前段の witness 構築失敗を持ち越さない。
  // 各段の探索量上限は別途維持し、同じ失敗の無制限な再探索は避ける。
  AdvanceTtWitnessEpoch(session);
  session.trace.stage = "improvement_resolve_mate";
  if (reporter_ && (session.finalization_ready || session.witness_reconstruct_ready)) {
    reporter_->DiagStream() << "pv finalization phase=begin reserved=" << finalizing << " root_depth=" << n.GetDepth()
                            << " query=" << attempt_max_len << " remaining_ms=" << RemainingPvTimeMs()
                            << " certified_repair_witness_reserve=" << session.certified_repair_witness_reserve;
  }
  // 同長候補の駒余りの再比較は表示再構築だけで行い、Shorten/隔離探索や短縮時の証拠選択を変えない。
  // 根の駒余りが 0 でも、途中の OR の保持 seed にある駒余りで親 AND の選択が変わるため再比較する。
  {
    const auto old_recompare = recompare_nonzero_unused_seeds_;
    recompare_nonzero_unused_seeds_ = selected_root_update && attempt_max_len == selected_root_update->len;
    const auto restore_recompare = Defer([&] { recompare_nonzero_unused_seeds_ = old_recompare; });
    auto old_seed_consume = std::move(certified_seed_recompare_consume_);
    certified_seed_recompare_consume_ = [&] {
      if (ShouldStop() || session.TtWitnessReadsExhausted()) {
        session.tt_witness_limit_hit = session.tt_witness_limit_hit || session.TtWitnessReadsExhausted();
        return false;
      }
      ++session.stats.tt_witness_read_calls;
      return true;
    };
    const auto restore_seed_consume = Defer([&] { certified_seed_recompare_consume_ = std::move(old_seed_consume); });
    const bool strict_reconstruct = session.quality_config.requested && !strict_display_reconstruct_attempted &&
                                    !strict_display_.reconstruct && session.root_work_owner &&
                                    selected_line_validated && !selected_strict && selected_root_update &&
                                    selected_root_update->effective_unused == 0 && iteration + 1 == f.iteration_limit;
    next_root_result = strict_reconstruct ? ReconstructStrictDisplay(n, max_len, session, last_successful_pv,
                                                                     strict_display_reconstruct_attempted)
                                          : ResolveMate(n, attempt_max_len, session);
    // 通常の再構築がshortenの根上界へ届かないときだけ、完成鎖に隠れた短い保護proofを子候補値へ戻して再構築する。
    // 入れ子の子手順構築では行わない。子PVだけが先に縮むと、根のshortenが根の別手へ届かなくなることがある。
    // 根の手を指した後の局面（深さ1）から始まる最上位の手順構築も根として扱う。
    const bool hidden_retry =
        !strict_reconstruct && (n.GetDepth() == 0 || session.root_work_owner) && !shorten_store_.hidden.empty() &&
        !ShouldStop() &&
        (!next_root_result || !next_root_result->has_witness || attempt_max_len < next_root_result->update.len);
    if (hidden_retry) {
      // 再構築は同じ段の残り予算だけを使う。採らなければ初回の結果と予算超過の状態へ戻す。
      const bool first_resolve_limit_hit = std::exchange(session.resolve_mate_limit_hit, false);
      const bool first_witness_limit_hit = std::exchange(session.tt_witness_limit_hit, false);
      std::optional<MateResolution> retried;
      {
        const auto old_use_hidden = std::exchange(shorten_store_.use_hidden, true);
        const auto restore_use_hidden = Defer([&] { shorten_store_.use_hidden = old_use_hidden; });
        retried = ResolveMate(n, attempt_max_len, session);
      }
      const bool adopt_retry =
          retried && retried->has_witness &&
          (!next_root_result || !next_root_result->has_witness || retried->update.len < next_root_result->update.len);
      if (adopt_retry) {
        next_root_result = std::move(retried);
      } else {
        session.resolve_mate_limit_hit = first_resolve_limit_hit;
        session.tt_witness_limit_hit = first_witness_limit_hit;
      }
    }
    // 止まった shorten の根の提案で元の上界以内に組めなければ、shorten 前の上界で組み直す。
    if (!strict_reconstruct && it.stopped_root_proposal_query && !ShouldStop() &&
        (!next_root_result || !next_root_result->has_witness || it.input_len < next_root_result->update.len)) {
      attempt_max_len = it.input_len;
      next_root_result = ResolveMate(n, attempt_max_len, session);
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
  ReportPvConstructionStage(
      "resolve_mate", iteration + 1, next_root_result.has_value(), next_root_result && next_root_result->has_witness,
      next_root_result ? next_root_result->update.len : MateLen::Zero(), session, stage_start_time, stage_start_nodes);
  if (!next_root_result || !next_root_result->has_witness) {
    // 検証済み PV がある場合、構築できなかった frontier を次段の ShortenMate へ渡しても
    // 品質改善を保証できず、同じ部分木の再探索だけが増えやすい。
    if (last_successful_pv) {
      exit_reason = "resolve_mate_failed_or_budget_with_fallback";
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
RefinementCandidateVerdict SearchCore::EvaluateRefinementCandidate(ConstructPvFrame& f, RefinementIteration& it) {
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
  if (candidate_valid && !certified_repair_state_.rule_proofs.empty()) {
    candidate_strict = HasStrictPvRuleDisplay(n, *next_root_result, [this] { return !ShouldStop(); });
    const auto owned = certified_repair_state_.FindRule(n, next_root_result->update.len, &*next_root_result);
    // 未認証のsoftは昇格しない。旧候補より短く、終端の全合駒を即取り詰みと認証できた表示だけを採る。
    // 規則の手数より短い候補には同じprojectionの所有規則がない。所有規則がなければ、根の手が旧候補と
    // 同じ候補に限る。根の手を替える短い候補は、所有規則の認証を経たものだけを採る。
    const bool same_root_move = last_successful_pv && !last_successful_pv->empty() && !next_pv.empty() &&
                                (*last_successful_pv)[0] == next_pv[0];
    candidate_capture_terminal = !candidate_strict && last_successful_pv &&
                                 next_pv.size() < last_successful_pv->size() &&
                                 ((owned && owned->capture_terminal) || same_root_move) &&
                                 HasCaptureMatePvRuleDisplay(n, *next_root_result, [this] { return !ShouldStop(); });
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
            n, next_pv, [this] { return !ShouldStop(); }, nullptr, enable_pv_redundant_interposition_);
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
    AuditCertifiedReselection(n, *next_root_result, *selected_root_result, session);
  }
  if (candidate_valid) {
    iteration_witness = next_root_result->witness;
  }
  // 応手間ではAND最長を選ぶが、改善世代間では完了した短い証明候補を保存する。
  // budget中のfallback結果やstop後の候補は旧候補を置き換えない。
  // ResolveMateは完成witnessの後のrepeatで局所予算を使い切っても、そのwitnessを返す。
  // 初回の完成候補だけは実際の停止とは分け、呼出元の手順検証を通して保持する。
  const bool first_completed_fallback =
      (!last_successful_pv || replacing_fallback_seed) && next_root_result->has_witness && !ShouldStop();
  const bool stopped_or_limit_hit =
      ShouldStop() || (!first_completed_fallback && (session.resolve_mate_limit_hit || session.tt_witness_limit_hit));
  const bool audited_match = selected_root_result && HasAuditedPvTie(*next_root_result, *selected_root_result);
  const bool audited_checked =
      audited_match && validator && next_pv.size() == static_cast<std::size_t>(next_root_result->update.len.Len());
  const bool audited_tie = audited_checked && ValidateAuditedPvTie(*next_root_result, *selected_root_result, validator);
  validator_checked = validator_checked || audited_checked;
  const auto terminal_tie = !stopped_or_limit_hit && selected_root_result
                                ? CompareStrictPvTie(n, *next_root_result, *selected_root_result, validator)
                                : PvTerminalTieQuality::kUnverified;
  validator_checked = validator_checked || terminal_tie != PvTerminalTieQuality::kUnverified;
  // 手数・駒余りが同じなら、最初に分かれる手が成・不成だけの違いのとき成を優先する。
  const bool promotion_tie = !replacing_fallback_seed && candidate_valid && last_successful_pv &&
                             PrefersPromotionAtFirstDifference(next_pv, *last_successful_pv);
  const std::optional<NodeValue> comparison_update = replacing_fallback_seed ? std::nullopt : selected_root_update;
  const bool eligible =
      !stopped_or_limit_hit &&
      (ShouldSelectImprovedPv(*next_root_result, next_pv.size(), candidate_valid, stopped_or_limit_hit,
                              comparison_update, audited_tie, terminal_tie, promotion_tie) ||
       strict_display_upgrade);
  bool line_valid = candidate_valid;
  if (eligible && validator && !validator_checked) {
    validator_checked = true;
    line_valid = validator(next_pv);
  }
  const bool final_stopped = stopped_or_limit_hit ||
                             ((session.finalization_ready || session.witness_reconstruct_due) &&
                              monitor_.ShouldStop(thread_id_, /*force_check=*/true)) ||
                             ShouldStop();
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
  TracePvSelectionCandidate(n, trace_enabled, "improvement", iteration_state.root_generation, *next_root_result,
                            next_pv, candidate_valid, accepted, selected_root_update);
  return RefinementCandidateVerdict{
      std::move(next_pv),        accepted, final_stopped, line_valid, validator_checked, candidate_strict,
      candidate_capture_terminal};
}

RefinementFlow SearchCore::AdoptRefinementCandidate(ConstructPvFrame& f,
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
    if (f.request.on_progress && !ShouldStop()) {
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
  if (reporter_ && session.quality_config.requested) {
    auto stream = reporter_->DiagStream();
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
    exit_reason = "refinement_goal";
    return RefinementFlow::kExit;
  }
  if (session.finalization_due || (session.witness_reconstruct_due && !continue_reconstruct)) {
    exit_reason = accepted ? "finalized_before_deadline" : "finalization_kept_validated_fallback";
    return RefinementFlow::kExit;
  }
  return RefinementFlow::kProceed;
}

void SearchCore::ReconstructStrictDisplayAfterRefinement(ConstructPvFrame& f) {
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
  if (!strict_display_reconstruct_attempted && !strict_display_.reconstruct && session.root_work_owner &&
      session.quality_config.requested && f.selected_line_validated && !selected_strict && selected_root_update &&
      selected_root_update->effective_unused == 0 && initial_validated_len &&
      refinement_iterations < f.iteration_limit && !session.resolve_mate_limit_hit && !session.tt_witness_limit_hit &&
      !ShouldStop() && !PvMemoryBudget::LimitHit()) {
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
                                       n, *last_successful_pv, [this] { return !ShouldStop(); }, nullptr,
                                       enable_pv_redundant_interposition_)));
      if (line.size() == static_cast<std::size_t>(reconstructed->update.len.Len()) &&
          line.size() <= *initial_validated_len && within_selected && validator && validator(line) &&
          IsStrictPvTerminal(n, line)) {
        bool actual_zero = false;
        {
          const auto scope = RollForwardScoped(n, Span<const Move>{line.empty() ? nullptr : &line[0], line.size()});
          actual_zero = Count(n.OrHand()) == 0;
        }
        accepted = actual_zero && !ShouldStop() && !session.resolve_mate_limit_hit && !session.tt_witness_limit_hit &&
                   !PvMemoryBudget::LimitHit();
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

void SearchCore::MeasureAndSeedCertificates(ConstructPvFrame& f) {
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
      refinement_iterations < f.iteration_limit && !session.resolve_mate_limit_hit && !session.tt_witness_limit_hit &&
      !ShouldStop() && !PvMemoryBudget::LimitHit() &&
      PvWorkBudget::HasNodeRoom(session.finalization_audit_read_nodes, 0,
                                PvWorkBudget::Get(PvLimit::kFinalizationNodes)) &&
      session.certified_repair_calls < session.certified_repair_call_limit && !session.TtWitnessReadsExhausted() &&
      RemainingPvWork() > session.certified_repair_witness_reserve) {
    const auto started_nodes = monitor_.NodeCount();
    const auto initial_audit_nodes = session.finalization_audit_read_nodes;
    // helperの履歴歩行も同じ枠へ精算する。reader内の課金分を再加算しない。
    const auto sync_nodes = [&] {
      session.finalization_audit_read_nodes =
          PvWorkBudget::End(initial_audit_nodes, monitor_.NodeCount() - started_nodes);
    };
    const auto account_walk = Defer(sync_nodes);
    const auto stopped = [&] {
      sync_nodes();
      return ShouldStop() || PvMemoryBudget::LimitHit() ||
             !PvWorkBudget::HasNodeRoom(session.finalization_audit_read_nodes, 0,
                                        PvWorkBudget::Get(PvLimit::kFinalizationNodes)) ||
             session.certified_repair_calls >= session.certified_repair_call_limit ||
             session.TtWitnessReadsExhausted() || RemainingPvWork() <= session.certified_repair_witness_reserve;
    };
    ++refinement_iterations;  // 失敗した取得も残り反復を消費し、補充しない。
    current_certificate_seeded = CompleteSamePvSelectedDefenses(
        n, *root_result, *selected_root_result,
        [&](const Node& current, MateLen limit) { return LookupCompletedPvDefense(current, limit, session, true); },
        stopped);
    sync_nodes();
  }
  if (current_certificate_seeded && selected_root_update && selected_root_result && !ShouldStop()) {
    session.trace.stage = "current_certificate_resolve_mate";
    session.resolve_mate_call_limit = PvWorkBudget::Get(PvLimit::kResolveCalls);
    session.resolve_mate_limit_hit = false;
    session.tt_witness_limit_hit = false;
    ++session.tt_witness_epoch;
    // 完成証明の追加前に物化した候補上界は再利用せず、既存lookupで再比較する。
    session.tt_witness_materialized_lookups.clear();
    std::optional<MateResolution> reconstructed;
    {
      auto old_consume = std::move(certified_seed_recompare_consume_);
      certified_seed_recompare_consume_ = [&] {
        if (ShouldStop() || session.TtWitnessReadsExhausted()) {
          session.tt_witness_limit_hit = session.tt_witness_limit_hit || session.TtWitnessReadsExhausted();
          return false;
        }
        ++session.stats.tt_witness_read_calls;
        return true;
      };
      const auto restore = Defer([&] { certified_seed_recompare_consume_ = std::move(old_consume); });
      reconstructed = ResolveMate(n, selected_root_update->len, session);
    }
    bool accepted = false;
    if (reconstructed && reconstructed->has_witness) {
      const auto pv = MovesFromWitness(*reconstructed);
      const bool valid = validator && validator(pv) && IsStrictPvTerminal(n, pv) &&
                         (certified_repair_state_.rule_proofs.empty() ||
                          HasStrictPvRuleDisplay(n, *reconstructed, [this] { return !ShouldStop(); }));
      if (valid) {
        AuditCertifiedReselection(n, *reconstructed, *selected_root_result, session);
      }
      const bool audit = valid && HasAuditedPvTie(*reconstructed, *selected_root_result) &&
                         ValidateAuditedPvTie(*reconstructed, *selected_root_result, validator);
      const auto terminal = CompareStrictPvTie(n, *reconstructed, *selected_root_result, validator);
      accepted =
          ShouldSelectImprovedPv(*reconstructed, pv.size(), valid,
                                 ((session.finalization_ready || session.witness_reconstruct_due) &&
                                  monitor_.ShouldStop(thread_id_, /*force_check=*/true)) ||
                                     ShouldStop() || session.resolve_mate_limit_hit || session.tt_witness_limit_hit,
                                 selected_root_update, audit, terminal);
      if (accepted) {
        if (audit && root_baseline && audited_root_pv && !ShouldStop() &&
            IsAuditedRootReselection(*reconstructed, *selected_root_result, *root_baseline, validator) &&
            !ShouldStop()) {
          *audited_root_pv = pv;
        }
        last_successful_pv = pv;
        selected_root_update = reconstructed->update;
        selected_root_result = reconstructed;
      }
    }
  }
}

PvNodePtr<const PvWitnessNode> SearchCore::FindEqualRootAlternative(Node& n,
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
    const auto entry = LookupProtectedEntryAfter(n, candidate.move);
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
    if (ShouldStop()) {
      break;
    }
    std::optional<MateResolution> child;
    {
      const auto move_scope = n.DoMoveScoped(move);
      child = ResolveMateAnd(n, entry.len, session, /*require_witness=*/true);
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

// 予算切れや返却局面の入れ子の打切りがあれば読み切っていないので、短い詰みがありうるとみなす。
// 読み切れなくても同じ手数では結果が変わらないので、手数ごとに1回だけ調べる。
memo_exact::ExactSolver SearchCore::MakeMemoExactSolver(std::uint64_t read_limit, memo_exact::Rule rule) {
  memo_exact::ExactSolver solver{read_limit, memo_exact::ExactSolver::Clock::time_point::max(), rule};
  solver.SetProgress([this] { monitor_.TickPvProgress(thread_id_); });
  solver.SetStopCheck([this](std::uint64_t reads) {
    return ShouldStopShared() || PvWorkBudget::TotalExhausted(PvWorkBudget::End(TotalPvNodes(), reads));
  });
  solver.SetTableByteLimit(PvMemoryBudget::kNestedAuxiliary);
  return solver;
}

std::optional<std::pair<int, Move>> SearchCore::FindMemoShortestRootMate(Node& n, int max_len) {
  if (n.GetDepth() > 0 || n.GetNodeType() != NodeType::kOrNode || max_len < 1) {
    return std::nullopt;
  }
  // 探索中に呼ぶので読みが局面数に入る。根の手を比べるだけなので、airsqv で予算を使い切りやすい根を避けて
  // 旧メモ定義で読む(airsqv では short1000 全問の局面数が 31% 増えた)。
  auto solver = MakeMemoExactSolver(kPvStageLimit, memo_exact::Rule::kMemo);
  const int len = solver.Shortest(n, max_len);
  if (len <= 0 || solver.Cutoffs() != 0) {
    return std::nullopt;
  }
  const Move move = solver.Within(n, len).best;
  return move == MOVE_NONE ? std::nullopt : std::optional{std::pair{len, move}};
}

bool SearchCore::RootHasNoShorterMemoMate(Node& n, PvConstructionSession& session, int len) {
  if (session.memo_root.tied_root_checked_len == len) {
    return session.memo_root.tied_root_no_shorter;
  }
  if (n.GetDepth() > 0 || n.GetNodeType() != NodeType::kOrNode || len < 3 || ShouldStop()) {
    return false;
  }
  auto solver = MakeMemoExactSolver(kPvProbeLimit, memo_exact::Rule::kMemo);
  const bool shorter = solver.Within(n, len - 2).ok;
  const bool no_shorter = !shorter && !solver.Exhausted() && solver.Cutoffs() == 0;
  session.memo_root.tied_root_checked_len = len;
  session.memo_root.tied_root_no_shorter = no_shorter;
  return no_shorter;
}

// 反復はメモ定義の短い詰みへ届かないまま長く読むことがあり、最後の表示候補の探索で初めて縮むことがある
// (short1000 rank 67)。メモ定義の最短手数がその表示候補の手数と確定したときだけ、反復の前に探す。
bool SearchCore::SearchMemoShortDisplay(ConstructPvFrame& f, std::optional<MovesFromRoot>& result) {
  auto& n = f.n;
  const auto& session = f.session;
  if (n.GetDepth() != 0 || n.GetNodeType() != NodeType::kOrNode || !session.root_work_owner ||
      !session.quality_config.requested || !f.selected_line_validated || !f.last_successful_pv ||
      f.last_successful_pv->size() <= static_cast<std::size_t>(kMemoShortDisplayLen) || ShouldStop()) {
    return false;
  }
  // 局面数は反復の予算から戻す。戻さないと、続く反復の打切りが変わる。
  auto* const thread_nodes = monitor_.ThreadCounter(thread_id_);
  const auto started_nodes = thread_nodes->load(std::memory_order_relaxed);
  auto solver = MakeMemoExactSolver(kPvSmallProbeLimit);
  // 詰みがあれば上限ちょうどの手数から読むほうが早く見つかる。2手短い詰みがないことは後から確かめる。
  bool within = solver.Within(n, kMemoShortDisplayLen).ok;
  // airsqv で読み切れなければ旧メモ定義で読み、その手順を airsqv で数え直しても延びないときだけ表示する
  // (short1000 rank 67)。
  bool memo_rule = false;
  if (!within && solver.Exhausted() && solver.Cutoffs() == 0) {
    solver.SwitchRule(memo_exact::Rule::kMemo);
    within = solver.Within(n, kMemoShortDisplayLen).ok;
    memo_rule = true;
  }
  bool exact = false;
  if (within) {
    solver.ResetBudget(kPvStageLimit, memo_exact::ExactSolver::Clock::time_point::max());
    exact = !solver.Within(n, kMemoShortDisplayLen - 2).ok && !solver.Exhausted() && solver.Cutoffs() == 0;
    if (exact && memo_rule) {
      exact = solver.LineLengthensUnderAirSq(n, kMemoShortDisplayLen) == std::optional<bool>{false} &&
              solver.Cutoffs() == 0;
    }
  }
  const auto spent_nodes = thread_nodes->load(std::memory_order_relaxed) - started_nodes;
  thread_nodes->fetch_sub(spent_nodes, std::memory_order_relaxed);
  monitor_.AddRolledBack(spent_nodes);
  if (!exact || !SearchDisplayOnlyShortCandidates(f, result, kMemoShortDisplayLen)) {
    return false;
  }
  f.exit_reason = "refinement_goal";
  return true;
}

// メモ定義の反復の前と、反復でもメモ定義の手数へ縮まなかった後に、厳密探索の根の手に限ってその手数の候補を全防御で調べる。
// TT に長い証明だけが残った子は、短縮でも certified repair でも縮まないことがある(short1000 rank 303)。
// SearchMemoShortDisplay も合駒を TT の手数で判定するので、7手以下のメモ手数でもこちらを使う(short1000 rank 90)。
bool SearchCore::SearchMemoForcedRootDisplay(ConstructPvFrame& f, std::optional<MovesFromRoot>& result) {
  const auto& session = f.session;
  if (!f.last_successful_pv) {
    return false;
  }
  const bool longer = session.memo_root.longer_len > static_cast<int>(f.last_successful_pv->size());
  const bool airsq = !longer && session.memo_root.root_move == MOVE_NONE && session.memo_root.airsq_len > 0;
  const auto memo_len = static_cast<std::size_t>(longer  ? session.memo_root.longer_len
                                                 : airsq ? session.memo_root.airsq_len
                                                         : session.memo_root.root_len);
  const Move root_move = longer  ? session.memo_root.longer_move
                         : airsq ? session.memo_root.airsq_root_moves.front()
                                 : session.memo_root.root_move;
  if (!IsMemoConstructionRoot(f) || f.n.GetNodeType() != NodeType::kOrNode || !session.quality_config.requested ||
      root_move == MOVE_NONE || (!longer && memo_len >= f.last_successful_pv->size()) ||
      memo_len > kMaxMemoForcedDisplayLen || ShouldStop()) {
    return false;
  }
  // airsqv の手数の手順は、打合も airsqv で判定しないと作れない。表示できなければ規則を戻す。
  // 旧メモ定義と食い違う手数なので、手順が各局面で airsqv の最短のときだけ表示する。手数だけ合い、最長でない応手の
  // 後を最短でなく詰ます手順がありうる(short1000 rank 455 の S*1g の後)。
  const auto rule = session.memo_exact_rule;
  const auto display = [&](Move m) {
    if (airsq) {
      f.session.memo_exact_rule = memo_exact::Rule::kAirSqValid;
    }
    if (SearchDisplayOnlyShortCandidates(f, result, memo_len, m) &&
        (!airsq || LineIsShortestUnderAirSq(f.n, *result))) {
      return true;
    }
    if (airsq) {
      result.reset();
      f.session.memo_exact_rule = rule;
    }
    return false;
  };
  if (display(root_move)) {
    return true;
  }
  if (!airsq) {
    return false;
  }
  for (const Move m : session.memo_root.airsq_root_moves) {
    if (m == root_move) {
      continue;
    }
    if (ShouldStop()) {
      return false;
    }
    if (display(m)) {
      return true;
    }
  }
  return false;
}

bool SearchCore::IsMemoConstructionRoot(const ConstructPvFrame& f) {
  return f.n.GetDepth() == 0 || (f.n.GetDepth() == 1 && f.session.root_work_owner);
}

bool SearchCore::CanStartMemoExactProbe(const ConstructPvFrame& f) {
  return IsMemoConstructionRoot(f) && !f.session.memo_exact_probe_active && f.session.memo_exact_probe_undecided_drop &&
         f.last_successful_pv && !ShouldStop();
}

// airsqv が尽き、旧メモ定義では手順より短い詰みが無い根は反復に入らないが、airsqv では短く詰むことがある
// (short1000 rank 776 は旧メモ定義 11 手、airsqv 9 手で、読み切りに 535 万読み・78 MB が要る)。広い上限で読み直し、
// 詰む手数と根の手を強制表示だけに渡す。反復の判定に使うと、旧メモ定義へ戻していた問題の手順が延びる。
// 広げた探索器の TT は PV の領域の予算から借りる。
void SearchCore::FindAirSqShorterRoot(ConstructPvFrame& f, int max_len) {
  const auto& memory_budget = PvMemoryBudget::Current();
  constexpr std::uint64_t kWideTableExtra = kMemoRootCheckTableBytes - PvMemoryBudget::kNestedAuxiliary;
  if (memory_budget && !memory_budget->CanReserve(kWideTableExtra)) {
    return;
  }
  const PvMemoryBudgetScope wide_table{nullptr, kWideTableExtra};
  auto solver = MakeMemoExactSolver(kPvLargeStageLimit);
  solver.SetTableByteLimit(kMemoRootCheckTableBytes);
  const int airsq_len = solver.Shortest(f.n, max_len);
  if (airsq_len <= 0 || solver.Cutoffs() != 0) {
    return;
  }
  auto& memo_root = f.session.memo_root;
  const Move best = solver.Within(f.n, airsq_len).best;
  memo_root.airsq_len = airsq_len;
  memo_root.airsq_root_moves.push_back(best);
  // 根の手の選択は捕獲の詰みの地平に依り、選んだ手では強制表示が作れないことがある(rank 776 は 1f1g と 3h2g が
  // ともに 9 手で、表示できるのは 3h2g だけ)。強制表示が失敗したときのために、ほかの手も集める。
  solver.ResetBudget(kPvStageLimit, memo_exact::ExactSolver::Clock::time_point::max());
  for (const Move m : solver.MovesWithin(f.n, airsq_len)) {
    if (m != best) {
      memo_root.airsq_root_moves.push_back(m);
    }
  }
}

// `line` の各局面で、残りの手数が airsqv の最短手数と一致するか。捕獲の詰みの地平は手順の終わりにそろう。
bool SearchCore::LineIsShortestUnderAirSq(Node& n, const MovesFromRoot& line) {
  auto solver = MakeMemoExactSolver(kPvStageLimit);
  const auto along = [&](const auto& self, std::uint32_t i) -> bool {
    if (i == line.size()) {
      return true;
    }
    const auto scope = n.DoMoveScoped(line[i]);
    const int rest = static_cast<int>(line.size() - i - 1);
    // 深い局面から読むと、浅い局面の読みが表を使える。
    return self(self, i + 1) && solver.Shortest(n, rest) == rest && solver.Cutoffs() == 0;
  };
  return along(along, 0);
}

// 同じ手数では結果が変わらないので、手数ごとに1回だけ調べる。
bool SearchCore::NeedsMemoExactProbe(ConstructPvFrame& f) {
  auto& session = f.session;
  const auto len = static_cast<int>(f.last_successful_pv->size());
  if (session.memo_root.checked_len == len) {
    return session.memo_root.probe_needed;
  }
  // 局面数は反復の予算から戻す。戻さないと、続く反復の打切りが変わる。
  auto* const thread_nodes = monitor_.ThreadCounter(thread_id_);
  const auto started_nodes = thread_nodes->load(std::memory_order_relaxed);
  auto solver = MakeMemoExactSolver(kPvStageLimit);
  // 浅い上限から順に調べる。手順の手数-2を直接調べるより少ない読みで結論が出やすく、メモ定義の手数も分かる。
  int memo_len = len >= 3 ? solver.Shortest(f.n, len - 2) : -1;
  bool exhausted = solver.Exhausted();
  // airsqv は同じ升の打合の L をすべて読むので、根の判定に旧メモ定義の数十倍の読みが要る問題がある
  // (short1000 rank 278, 394 は 1 億読み)。読み切れなければ、旧メモ定義で判定し直す。さらに旧メモ定義の最短手順の
  // 玉方の局面だけを airsqv で数え直し、延びれば最短手数+2 を手数の目安にする。同じ升の無効合へそろえた有効合は、
  // 捕獲と返却の 2 手だけ長くなることが多い。airsqv で読み切れた上限までは詰まないので、目安はその下限より短くしない。
  // 返却局面の入れ子を打ち切った airsqv の読みも判定し直す。その読みは手数を決められず、打ち切りのまま扱うと
  // 打合を判定し直す反復が残る(short1000 rank 612)。打ち切った読みの「詰まない」は確かでないので、下限には使わない。
  bool fallback = false;
  bool hint = false;
  bool hint_is_memo_len = false;
  Move hint_move = MOVE_NONE;
  int hint_floor = 0;
  bool hint_longer = false;
  std::uint64_t root_cutoffs = solver.Cutoffs();
  if (memo_len == -2 && len >= 3) {
    fallback = true;
    hint_floor = root_cutoffs == 0 ? solver.ShortestFloor() : 0;
    solver.SwitchRule(memo_exact::Rule::kMemo);
    memo_len = solver.Shortest(f.n, len - 2);
    exhausted = solver.Exhausted();
    root_cutoffs = solver.Cutoffs();
    if (memo_len > 0 && root_cutoffs == 0) {
      // 数え直しが予算を使い切っても根の手を引けるよう、先に引く。
      hint_move = solver.Within(f.n, memo_len).best;
      hint_longer = solver.LineLengthensUnderAirSq(f.n, memo_len).value_or(false);
      const int target = std::max(memo_len + (hint_longer ? 2 : 0), hint_floor);
      // 目安の手順は根の手の強制表示でしか作れない。表示できない長さなら旧メモ定義の手数のまま扱う
      // (short1000 rank 551 は目安が 13 手になるが、airsqv でも 11 手)。数え直しが返却局面の入れ子を
      // 打ち切ったときも同じく扱う(rank 710)。
      if (target <= static_cast<int>(kMaxMemoForcedDisplayLen) && solver.Cutoffs() == 0) {
        hint = target <= len - 2;
        hint_is_memo_len = target == memo_len;
        memo_len = hint ? target : -1;
      }
    }
  }
  // 旧メモ定義の読みは捕獲の詰みを根から L-2 手で打ち切り、その先で詰む無駄合を有効合と誤って、手順より短い詰みを
  // 見落とす(short1000 rank 729 は 11 手の手順で 9 手を見つけず、反復に入らない)。根では地平を手順の手数+2 にして
  // 読み直す。この読みは返却局面の入れ子を打ち切るが、手数は反復の目標と根の手にしか使わず、手順は反復が作る。
  // 旧メモ定義の手数は airsqv より短いことがあるので、airsqv で延びないと確かめた手数だけを使う(rank 394 の7手目の
  // 局面は旧メモ定義 7 手、airsqv 9 手)。
  Move wide_root_move = MOVE_NONE;
  if (fallback && memo_len == -1 && !exhausted && root_cutoffs == 0 && f.n.GetDepth() == 0 &&
      f.n.GetNodeType() == NodeType::kOrNode) {
    auto wide = MakeMemoExactSolver(kPvStageLimit, memo_exact::Rule::kMemo);
    wide.SetCaptureMateHorizon(len + 2);
    if (const int wide_len = wide.Shortest(f.n, len - 2); wide_len > 0) {
      const Move move = wide.Within(f.n, wide_len).best;
      if (wide.LineLengthensUnderAirSq(f.n, wide_len) == std::optional<bool>{false}) {
        memo_len = wide_len;
        wide_root_move = move;
      }
    }
  }
  const bool shorter = memo_len > 0;
  // 返却局面の入れ子を打ち切った読みは浅い上限の詰みを見落とすことがあるので、手数を目標にしない。
  session.memo_root.root_move = MOVE_NONE;
  session.memo_root.root_hint = hint;
  // 目安が立たないか、目安が旧メモ定義の手数のままなら、打合の判定も旧メモ定義で行う。根で読み切れない問題では、
  // airsqv の打合の判定も読み切れずに予算を使い切り(short1000 rank 147, 743)、判定し直す反復は短縮の道筋を
  // 見失う(rank 408, 729)。airsqv で延びる目安の手順は、同じ升の打合をそろえる airsqv の判定でしか作れない。
  session.memo_exact_rule =
      fallback && (!hint || hint_is_memo_len) ? memo_exact::Rule::kMemo : memo_exact::Rule::kAirSqValid;
  if (memo_len != -2 && root_cutoffs == 0) {
    session.memo_root.root_len = shorter ? memo_len : len;
    // 根で玉方が指す問題では、根の手ごとの構築の根(深さ1)でも同じ手を使う。
    if (shorter && f.n.GetNodeType() == NodeType::kOrNode) {
      // 直前の Shortest が表に残した結果を引くだけなので、読みはほとんど増えない。
      session.memo_root.root_move = hint                          ? hint_move
                                    : wide_root_move != MOVE_NONE ? wide_root_move
                                                                  : solver.Within(f.n, memo_len).best;
    }
  }
  // 通常の構築は打合を旧メモ定義に近い規則で捨てるので、根の手順が airsqv の最短より短いことがある
  // (short1000 rank 789 は 9 手、airsqv は 11 手)。縮める判定だけでは延ばせないので、表示できる長さに限り
  // airsqv の最短手数を求め、根の手の強制表示でその手数の手順を作らせる。airsqv で手順の手数の詰みを示す読みは
  // 重いので、旧メモ定義で手順より短く詰む根に限る。旧メモ定義と手数が同じ手順は、打合を正しく扱っていることが多い。
  session.memo_root.longer_len = 0;
  session.memo_root.longer_move = MOVE_NONE;
  if (!fallback && memo_len == -1 && root_cutoffs == 0 && f.n.GetDepth() == 0 &&
      f.n.GetNodeType() == NodeType::kOrNode && len < static_cast<int>(kMaxMemoForcedDisplayLen) &&
      MakeMemoExactSolver(kPvProbeLimit, memo_exact::Rule::kMemo).Within(f.n, len - 2).ok) {
    for (int cap = len; cap <= static_cast<int>(kMaxMemoForcedDisplayLen); cap += 2) {
      const auto within = solver.Within(f.n, cap);
      if (solver.Exhausted() || solver.Cutoffs() != 0) {
        break;
      }
      if (within.ok) {
        if (cap > len) {
          session.memo_root.longer_len = cap;
          session.memo_root.longer_move = within.best;
        }
        break;
      }
    }
  }
  session.memo_root.airsq_len = 0;
  session.memo_root.airsq_root_moves.clear();
  if (fallback && memo_len == -1 && !exhausted && root_cutoffs == 0 && f.n.GetDepth() == 0 &&
      f.n.GetNodeType() == NodeType::kOrNode && len - 2 <= static_cast<int>(kMaxMemoForcedDisplayLen)) {
    FindAirSqShorterRoot(f, len - 2);
  }
  const auto spent_nodes = thread_nodes->load(std::memory_order_relaxed) - started_nodes;
  thread_nodes->fetch_sub(spent_nodes, std::memory_order_relaxed);
  monitor_.AddRolledBack(spent_nodes);
  session.memo_root.checked_len = len;
  // 根の手ごとの構築では、より短い詰みを見つけたときだけ反復を足す。読み切れないまま縮めると、根の構築が
  // 別の根の手で縮める道筋を塞ぐことがある(short1000 rank 729)。
  const bool root = f.n.GetDepth() == 0;
  const bool reachable = root || len - memo_len <= kMemoExactProbeMaxRootMoveGap;
  session.memo_root.probe_needed = (shorter && reachable) || (exhausted && root);
  return session.memo_root.probe_needed;
}

// 根の構築と根の手ごとの構築で、通常の反復が終わった検証済み手順に、打合をメモ定義で判定し直す反復を足す。
// 始めから判定すると、TTの選択が変わって短縮の道筋が変わり、短い手順へ届かないまま止まる問題がある
// (short1000 rank 449, 716)。
bool SearchCore::StartMemoExactProbe(ConstructPvFrame& f,
                                     std::optional<MemoExactProbeSnapshot>& snapshot,
                                     std::uint32_t iteration,
                                     std::uint32_t& end_iteration) {
  auto& session = f.session;
  const std::string_view reason = f.exit_reason;
  const bool resumable = reason == "iteration_limit" || reason == "alternatives_incomplete" ||
                         reason == "unchanged_selection" || reason == "shorten_failed_with_fallback" ||
                         reason == "resolve_mate_failed_or_budget_with_fallback" || reason == "repeated_frontier";
  if (!resumable || !CanStartMemoExactProbe(f)) {
    return false;
  }
  // メモ定義の反復は、縮まなければ反復前の手順へ戻す。
  const bool needs_probe = NeedsMemoExactProbe(f);
  if (!needs_probe && session.memo_root.longer_len == 0 && session.memo_root.airsq_len == 0) {
    return false;
  }
  // 根の手を変える短い候補は、規則の証明があると反復で棄却され続ける。強制表示が見つければ反復を省く。
  // 延ばす表示は反復では作れないので、見つからなければ同じ手数で探し直さない。
  std::optional<MovesFromRoot> forced;
  const bool forced_found = SearchMemoForcedRootDisplay(f, forced);
  session.memo_root.longer_len = 0;
  session.memo_root.airsq_len = 0;
  if (!forced_found && !needs_probe) {
    return false;
  }
  if (forced_found) {
    session.memo_root.forced_display = std::move(forced);
    if (f.outputs.selected_unused) {
      session.memo_root.forced_display_unused = *f.outputs.selected_unused;
    }
    f.exit_reason = "refinement_goal";
    end_iteration = iteration + 1;  // 呼出し側の continue で反復を抜ける。
    return true;
  }
  snapshot.emplace(MemoExactProbeSnapshot{
      f.root_result, f.root_update, f.last_successful_pv, f.selected_root_update, f.selected_root_result,
      f.iteration_witness, f.selected_line_validated, f.selected_strict, f.selected_capture_terminal,
      f.restored_display, interposition_memo_.capture_dependent_drops, session.capture_dependence_probes});
  session.memo_exact_probe_active = true;
  memo_exact_probe_running_ = true;
  session.capture_dependence_probes.clear();
  f.exit_reason = "iteration_limit";
  if (iteration + 1 >= end_iteration) {
    end_iteration = iteration + 2;
    f.iteration_limit = end_iteration;
  }
  return true;
}

// メモ定義の反復は短い手順を探すためだけに使う。縮まなければ、同手数でも通常の規則で選んだ反復前の手順へ戻す。
void SearchCore::RestoreUnshortenedMemoExactProbe(ConstructPvFrame& f,
                                                  std::optional<MemoExactProbeSnapshot>& snapshot) {
  auto& session = f.session;
  auto& last_successful_pv = f.last_successful_pv;
  if (!snapshot || (last_successful_pv && (!snapshot->last_successful_pv ||
                                           last_successful_pv->size() < snapshot->last_successful_pv->size()))) {
    return;
  }
  f.root_result = std::move(snapshot->root_result);
  f.root_update = snapshot->root_update;
  last_successful_pv = std::move(snapshot->last_successful_pv);
  f.selected_root_update = snapshot->selected_root_update;
  f.selected_root_result = std::move(snapshot->selected_root_result);
  f.iteration_witness = std::move(snapshot->iteration_witness);
  f.selected_line_validated = snapshot->selected_line_validated;
  f.selected_strict = snapshot->selected_strict;
  f.selected_capture_terminal = snapshot->selected_capture_terminal;
  f.restored_display = snapshot->restored_display;
  // 以降の証明書の測定と seed も、メモ定義の打合の判定を使わない通常の規則で行う。
  session.memo_exact_probe_active = false;
  session.memo_root.probe_restored = true;
  memo_exact_probe_running_ = false;
  session.memo_invalid_capture_len.clear();
  session.memo_valid_capture_len.clear();
  session.memo_returned_capture_len.clear();
  session.memo_beyond_invalid_drops.clear();
  session.memo_beyond_probes.clear();
  interposition_memo_.capture_dependent_drops = std::move(snapshot->capture_dependent_drops);
  session.capture_dependence_probes = std::move(snapshot->capture_dependence_probes);
}

void SearchCore::RefinePvConstruction(ConstructPvFrame& f, std::uint32_t first_iteration, std::uint32_t end_iteration) {
  auto& n = f.n;
  auto& selected_unused = f.outputs.selected_unused;
  auto& final_restoring_loop_display = f.request.final_restoring_loop_display;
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
  auto& restoring_attempted = f.restoring_attempted;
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
  std::uint32_t memo_extra_iterations = 0;
  const std::uint32_t memo_extra_iterations_max =
      pre_pv_proof_shortened_ ? kMemoExactProbeExtraIterationsAfterPrePvProof : kMemoExactProbeExtraIterations;
  const auto restore_memo_probe_running =
      Defer([this, old = memo_exact_probe_running_] { memo_exact_probe_running_ = old; });
  const auto start_memo_exact_probe = [&](std::uint32_t iteration) {
    return StartMemoExactProbe(f, before_memo_probe, iteration, end_iteration);
  };
  // 根のメモ定義の手数が分かっていれば、届くまでメモ定義の反復を足し、届いた後は反復を延ばさない。
  const auto reached_memo_len = [&] { return MemoRootLenExcess(session, last_successful_pv).value_or(1) <= 0; };
  for (std::uint32_t iteration = first_iteration; iteration < end_iteration && !ShouldStop(); ++iteration) {
    if (extendable && !reached_memo_len() &&
        (previous_iteration_improved ||
         (session.alternatives_incomplete && !session.refinement.deferred_frontier_yielded &&
          !session.memo_exact_probe_undecided_drop)) &&
        iteration + 1 == end_iteration && end_iteration < pv_iteration_extend_max_) {
      ++end_iteration;
      f.iteration_limit = end_iteration;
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
    if (trace_enabled && reporter_) {
      reporter_->DiagStream() << "pv diagnostic policy phase=refine iteration=" << iteration
                              << " owner=" << work_scope.Owner() << " has_pv=" << static_cast<bool>(last_successful_pv)
                              << " validated=" << selected_line_validated
                              << " limited=" << session.limit_fixed_capture_reads;
    }
    ++refinement_iterations;
    session.BeginRefinementIteration();
    if (PvMemoryBudget::LimitHit()) {
      exit_reason = "pv_memory_cap";
      break;  // 最後に検証したPVと駒余りをそのまま返す。
    }
    const MateLen input_len = root_update ? root_update->len : max_len;
    std::vector<Move> frontier_pv;
    // 主探索のfrontierは手順が変われば改善余地を残す。専有refinementの収束抑止は維持する。
    if (is_main_thread_) {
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
      exit_reason = "repeated_frontier";
      break;
    }
  }

  RestoreUnshortenedMemoExactProbe(f, before_memo_probe);

  if (last_successful_pv) {
    ReconstructStrictDisplayAfterRefinement(f);
    MeasureAndSeedCertificates(f);
    if (selected_unused && selected_root_update) {
      *selected_unused = selected_root_update->effective_unused;
    }
    ExportOrdinaryPvResult(ordinary_result, validator, n, session, last_successful_pv, selected_root_update,
                           selected_root_result);
    restored_display =
        FinalizeRestoringDisplay(final_restoring_loop_display, ordinary_result, validator, n, selected_unused, session,
                                 last_successful_pv, selected_root_update, restoring_attempted);
  }
}

// 保持済みの実証拠を起点に、一部だけ検査できた合駒を表示用Rへ合成する。
// 未取得の候補は既存の実応手のまま残す。規則上界は通常TTへ書かない。
void SearchCore::PrepareRefinementEntry(Node& n,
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
  selected_strict = session.quality_config.requested && selected_line_validated && !ShouldStop() &&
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

// p99 しきい値導入時点で超過している既存関数 (nest=6)。分割は行わない。
// NOLINTNEXTLINE(readability-function-size)
bool SearchCore::ComposePartialInterpositionDisplay(ConstructPvFrame& f, std::optional<MovesFromRoot>& result) {
  auto& n = f.n;
  auto& selected_unused = f.outputs.selected_unused;
  auto& validator = f.request.validator;
  auto& trace_enabled = f.trace_enabled;
  auto& session = f.session;
  auto& last_successful_pv = f.last_successful_pv;
  auto& selected_root_update = f.selected_root_update;
  auto& selected_root_result = f.selected_root_result;
  auto& selected_line_validated = f.selected_line_validated;
  if (last_successful_pv && selected_root_result && selected_root_update && selected_line_validated && validator &&
      enable_pv_redundant_interposition_ && session.root_work_owner && PvWorkBudget::Active() && !ShouldStop() &&
      !PvMemoryBudget::LimitHit() && RemainingPvWork() > session.certified_repair_witness_reserve) {
    if (trace_enabled && reporter_) {
      reporter_->DiagStream() << "pv partial rule producer begin";
    }
    const detail::ScopedPvDisplayCaptureRule display_rule_scope;
    CertifiedRepairState display_state;
    const auto actual = certified_repair_state_.FindActualRoot(WitnessContext(n), MateLen::MaxLen());
    const auto existing = certified_repair_state_.FindRule(n, selected_root_update->len);
    bool retained = false;
    std::uint64_t virtual_calls = 0;
    PvRuleCompositionCoverage coverage;
    PvInterpositionVerificationStatus status;
    const auto start_nodes = monitor_.NodeCount();
    const auto initial_repair_nodes = session.certified_repair_nodes;
    const auto virtual_limit = PvWorkBudget::Get(PvLimit::kVirtualTotalNodes);
    // 各仮想読みは16MBの専有TTを確保・初期化する(約1ms)。探索nodeが少ない読みでも、
    // 初期化の時間をnode換算で枠へ課金し、仮想読みの回数を総枠の内に収める。
    constexpr std::uint64_t kVirtualTableNodeCharge = 1000;
    const auto virtual_used = [&] {
      return monitor_.NodeCount() - start_nodes + virtual_calls * kVirtualTableNodeCharge;
    };
    const auto consume = [&] {
      if (ShouldStop() || PvMemoryBudget::LimitHit() || RemainingPvWork() <= session.certified_repair_witness_reserve ||
          virtual_used() >= virtual_limit ||
          !PvWorkBudget::HasNodeRoom(initial_repair_nodes, monitor_.NodeCount() - start_nodes,
                                     session.certified_repair_node_limit) ||
          session.TtWitnessReadsExhausted() || session.certified_repair_calls >= session.certified_repair_call_limit) {
        return false;
      }
      ++session.stats.tt_witness_read_calls;
      ++session.certified_repair_calls;
      return true;
    };
    if (actual && consume()) {
      const PvVirtualProofProvider provider = [&](Node& native, Move drop, Move capture, const auto& completed,
                                                  MateLen cap) -> std::optional<PvVirtualCaptureEvidence> {
        if (!completed || !consume() || cap <= MateLen::Zero()) {
          return std::nullopt;
        }
        const auto piece = move_dropped_piece(drop);
        const auto before_path = native.GetPathKey();
        const auto before_history = native.MovesFromStart();
        native.Pos().steal_hand(piece);
        const auto restore = Defer([&] { native.Pos().give_hand(piece); });
        RootMoves moves;
        auto independent = std::make_unique<SearchCore>(monitor_, tt_, moves, thread_id_, false, false,
                                                        pv_construction_iteration_, false);
        independent->InheritPvSettings(*this);
        CertifiedRepairProbe status;
        ++virtual_calls;
        const auto used = virtual_used();
        const auto nodes = virtual_limit - std::min(virtual_limit, used);
        const auto reads = session.tt_witness_read_limit -
                           std::min(session.tt_witness_read_limit, session.stats.tt_witness_read_calls);
        const auto adjusted = independent->ReadFinitePvVirtualProof(
            native, CalcShortenSearchLen(cap), consume, 0,
            std::min<std::uint64_t>(nodes, PvWorkBudget::Get(PvLimit::kVirtualNodes)),
            std::min<std::uint64_t>(reads, 100000), status, nullptr, nullptr, cap, true, false);
        if (!adjusted || !status.context_restored || !consume()) {
          return std::nullopt;
        }
        const auto upper = status.rule_certificate ? status.rule_certificate->rule_upper : adjusted->root->Update().len;
        if (upper > cap) {
          return std::nullopt;
        }
        PvVirtualCaptureEvidence evidence{capture, completed, adjusted->root, upper};
        evidence.adjusted_rule_proof = status.rule_certificate;
        // nativeの手駒はscope終了後に復元される。pathと実指手列は調整中も変わらない。
        if (before_path != native.GetPathKey() || before_history.size() != native.MovesFromStart().size() ||
            !std::equal(before_history.begin(), before_history.end(), native.MovesFromStart().begin())) {
          return std::nullopt;
        }
        return evidence;
      };
      const auto rule = ReadComposedPvRuleProof(n, actual, consume, coverage, status,
                                                session.certified_repair_certificate_limit, provider);
      if (rule && coverage.complete && coverage.removed > 0 && consume()) {
        PvInterpositionVerificationStatus checked;
        detail::InterpositionProofReplay replay{n, session.certified_repair_certificate_limit, consume, checked};
        const auto verified = replay.ReadRule(rule);
        if (verified && *verified == rule->rule_upper && consume()) {
          retained = display_state.RetainRule(n, rule, consume);
        }
      }
    }
    session.certified_repair_nodes = PvWorkBudget::End(initial_repair_nodes, monitor_.NodeCount() - start_nodes);
    if (trace_enabled && reporter_) {
      reporter_->DiagStream() << "pv partial rule producer actual=" << static_cast<bool>(actual)
                              << " existing=" << static_cast<bool>(existing) << " retained=" << retained
                              << " removed=" << coverage.removed << " missing=" << coverage.missing_virtual
                              << " virtual_calls=" << virtual_calls << " reason=" << status.reason;
    }
    if (retained && !ShouldStop() && !PvMemoryBudget::LimitHit()) {
      const auto owned = display_state.FindRule(n, selected_root_update->len);
      if (owned) {
        const auto display = SelectPvCaptureRuleDisplay(n, *owned, *selected_root_result, consume);
        if (display) {
          const auto line = MovesFromWitness(*display);
          if (validator(line) && !ShouldStop() && consume()) {
            if (selected_unused) {
              *selected_unused = display->update.effective_unused;
            }
            result = line;
            return true;
          }
        }
      }
    }
  }
  return false;
}

// 表示専用の短い候補を全防御で検査し、通常TTへ保存しない。
// p99 しきい値導入時点で超過している既存関数 (複雑度=302, lines=263, statements=296, nest=6)。分割は行わない。
// NOLINTNEXTLINE(readability-function-cognitive-complexity,readability-function-size)
bool SearchCore::SearchDisplayOnlyShortCandidates(ConstructPvFrame& f,
                                                  std::optional<MovesFromRoot>& result,
                                                  std::size_t max_len,
                                                  Move forced_root,
                                                  const AirFutileAvoidance* avoid) {
  auto& n = f.n;
  auto& selected_unused = f.outputs.selected_unused;
  auto& validator = f.request.validator;
  auto& trace_enabled = f.trace_enabled;
  auto& session = f.session;
  auto& last_successful_pv = f.last_successful_pv;
  auto& selected_root_update = f.selected_root_update;
  auto& selected_line_validated = f.selected_line_validated;
  if (last_successful_pv && selected_root_update && selected_line_validated && validator &&
      n.GetNodeType() == NodeType::kOrNode &&
      (n.GetDepth() == 0 || (forced_root != MOVE_NONE && IsMemoConstructionRoot(f))) &&
      (avoid || last_successful_pv->size() >= 7) && n.HasReceiptSupportedHistory() && !n.RepetitionStartOrInferior() &&
      !ShouldStop() && !PvMemoryBudget::LimitHit() && RemainingPvWork() > 0) {
    const bool display_trace = trace_enabled;
    // 根の手を固定して今の手順より長い手数を求めるのは、airsqv の最短に届かない手順を延ばすときだけである。
    const bool longer = forced_root != MOVE_NONE && max_len > last_successful_pv->size();
    const PvDisplayProofContext display_context{n};
    std::uint64_t steps = 0;
    const std::uint64_t step_limit = forced_root != MOVE_NONE ? kPvStageLimit : 100000;
    bool stopped_or_limit_hit = false;
    // メモ定義の手数が確定した根の手は、反復で共有の呼出し枠を使い切った後にも調べる(short1000 rank 551)。
    // 読みは自前の step_limit と厳密探索の読取上限で抑える。
    const auto consume = [&] {
      const bool calls_exhausted = session.certified_repair_calls >= session.certified_repair_call_limit;
      stopped_or_limit_hit = stopped_or_limit_hit || ShouldStop() || PvMemoryBudget::LimitHit() ||
                             RemainingPvWork() == 0 || (calls_exhausted && forced_root == MOVE_NONE) ||
                             steps >= step_limit;
      if (stopped_or_limit_hit) {
        return false;
      }
      if (!calls_exhausted) {
        ++session.certified_repair_calls;
      }
      ++steps;
      if (steps == 10 && display_trace && reporter_) {
        reporter_->DiagStream() << "pv display proof active";
      }
      return true;
    };
    std::array<Move, kMaxMemoForcedDisplayLen> ordering_hint{};
    ordering_hint.fill(MOVE_NONE);
    bool unknown_root_candidate = false;
    std::optional<memo_exact::ExactSolver> memo_solver;
    if (forced_root != MOVE_NONE) {
      // 目安の手数と旧メモ定義の手数は、旧メモ定義の手順から探す。
      // 作り直すときに手順全体を airsqv で読むと予算が足りないので、骨格は旧メモ定義で読み、除く合は `avoid` で渡す。
      const auto rule = avoid || session.memo_root.root_hint ? memo_exact::Rule::kMemo : session.memo_exact_rule;
      memo_solver.emplace(MakeMemoExactSolver(kPvStageLimit, rule));
    }
    const auto keep_worst_defense = [](std::optional<DisplayLine>& worst, Move move, const DisplayLine& child) {
      MovesFromRoot line;
      line.Push(move);
      for (const Move m : child.moves) {
        line.Push(m);
      }
      if (!worst || ComparePvCandidate(PvSide::kDefender, line.size(), child.unused, worst->moves.size(),
                                       worst->unused) == PvOrder::kLhsBetter) {
        worst = DisplayLine{line, child.unused};
      }
    };
    const auto visit_memo_and = [&](auto&& visit, int left, const auto& responses) -> std::optional<DisplayLine> {
      // メモ定義で left 手以内に詰むなら、left 手で詰まない合駒は無効合なので防御から除く。
      // TT の手数で無効合を決めると、TT に長い詰みが残った合駒を有効合と誤る。
      if (!memo_solver->Within(n, left).ok || memo_solver->Exhausted()) {
        return std::nullopt;
      }
      std::optional<DisplayLine> worst;
      for (const auto& response : responses) {
        if (avoid && std::find(avoid->replies.begin(), avoid->replies.end(), std::pair{n.Pos().key(), response.move}) !=
                         avoid->replies.end()) {
          continue;
        }
        const bool drop_block = is_drop(response.move) && IsInterposition(n, response.move);
        std::optional<DisplayLine> child;
        {
          const auto scope = n.DoMoveScoped(response.move);
          // 無効合を全攻方手で読み切ってから捨てると、読みが step_limit を超える。
          if (drop_block) {
            const bool mated = memo_solver->Within(n, left - 1).ok;
            if (memo_solver->Exhausted()) {
              return std::nullopt;
            }
            if (!mated) {
              continue;
            }
          }
          child = visit(visit, left - 1);
        }
        if (stopped_or_limit_hit) {
          return std::nullopt;
        }
        if (!child) {
          if (drop_block) {
            continue;
          }
          return std::nullopt;
        }
        keep_worst_defense(worst, response.move, *child);
      }
      return worst;
    };
    // 攻方の候補を順に left 手で読む。読みを打ち切ったときは aborted を立てる。
    const auto attack_line = [&](auto&& visit, const auto& candidates, int left,
                                 bool& aborted) -> std::optional<DisplayLine> {
      for (const auto& c : candidates) {
        if (!consume()) {
          aborted = true;
          return std::nullopt;
        }
        if (c.lookup.repetition_start < kMaxDepthFromRoot || n.RepetitionStartOrInferiorAfter(c.move)) {
          continue;
        }
        const auto scope = n.DoMoveScoped(c.move);
        auto child = visit(visit, left - 1);
        if (!child || stopped_or_limit_hit) {
          continue;
        }
        if (static_cast<std::size_t>(left) < ordering_hint.size()) {
          ordering_hint[left] = c.move;
        }
        MovesFromRoot line;
        line.Push(c.move);
        for (const Move m : child->moves) {
          line.Push(m);
        }
        return DisplayLine{line, child->unused};
      }
      return std::nullopt;
    };
    const auto root_depth = n.GetDepth();
    // 作り直しで変えない範囲の局面なら、指す手を返す。
    const auto kept_move = [&]() -> std::optional<Move> {
      const auto ply = static_cast<std::size_t>(n.GetDepth() - root_depth);
      return avoid && ply < avoid->prefix_len ? std::optional{avoid->line[ply]} : std::nullopt;
    };
    const auto keep_only = [](auto& candidates, Move move) {
      candidates.erase(
          std::remove_if(candidates.begin(), candidates.end(), [move](const auto& c) { return c.move != move; }),
          candidates.end());
    };
    const auto visit_impl = [&](auto&& self, int left) -> std::optional<DisplayLine> {
      if (!consume()) {
        return std::nullopt;
      }
      if (detail::HasKnownPvDisplayDisproof(n, tt_)) {
        return std::nullopt;
      }
      if (n.GetNodeType() == NodeType::kAndNode) {
        const MoveList<LEGAL_ALL> legal{n.Pos()};
        if (legal.size() == 0 && n.Pos().in_check()) {
          return DisplayLine{{}, Count(n.OrHand())};
        }
        // 認証済み終端を先に検出し、祖先の防御を短縮後の長さで再比較する。
        if (HasCertifiedCaptureMateTerminal(n, {}, consume, nullptr, enable_pv_redundant_interposition_)) {
          return DisplayLine{{}, Count(n.OrHand())};
        }
        if (left == 0 || stopped_or_limit_hit) {
          return std::nullopt;
        }
        std::optional<DisplayLine> worst;
        auto responses = ResolveCandidates(n, session.scratch);
        bool all_legal = responses.size() == legal.size();
        for (const auto& response : responses) {
          if (!consume() || !legal.contains(response.move) || n.RepetitionStartOrInferiorAfter(response.move)) {
            return std::nullopt;
          }
          const auto child_scope = n.DoMoveScoped(response.move);
          if (detail::HasKnownPvDisplayDisproof(n, tt_)) {
            return std::nullopt;
          }
        }
        if (!all_legal) {
          return std::nullopt;
        }
        if (const auto kept = kept_move()) {
          keep_only(responses, *kept);
        }
        if (memo_solver) {
          return visit_memo_and(self, left, responses);
        }
        LookupResolveCandidatesFromTt(n, responses, session);
        MarkInvalidInterpositions(n, responses, session);
        if (!consume() || session.tt_witness_limit_hit || ShouldStop()) {
          return std::nullopt;
        }
        SortResolveCandidates(responses, PreferResolveMateAndCandidate);
        MateLen valid_len = MateLen::MaxLen();
        for (const auto& response : responses) {
          if (response.lookup.pn == 0 && !response.invalid_interposition) {
            valid_len = response.lookup.len + 1;
            break;
          }
        }
        const bool use_rule = valid_len <= MateLen{static_cast<std::uint32_t>(left)};
        if (use_rule) {
          RemoveRedundantInterpositions(responses);
        }
        for (const auto& response : responses) {
          const Move move = response.move;
          if (!consume() || n.RepetitionStartOrInferiorAfter(move)) {
            return std::nullopt;
          }
          const auto scope = n.DoMoveScoped(move);
          auto child = self(self, left - 1);
          if (!child || stopped_or_limit_hit) {
            return std::nullopt;
          }
          keep_worst_defense(worst, move, *child);
        }
        if (use_rule && (!worst || worst->moves.size() < valid_len.Len())) {
          return std::nullopt;
        }
        return worst;
      }
      if (left == 0) {
        return std::nullopt;
      }
      auto candidates = ResolveCandidates(n, session.scratch);
      const auto kept = kept_move();
      if (kept) {
        keep_only(candidates, *kept);
      }
      if (unknown_root_candidate) {
        for (const auto& candidate : candidates) {
          if (!consume()) {
            return std::nullopt;
          }
          if (candidate.lookup.repetition_start < kMaxDepthFromRoot ||
              n.RepetitionStartOrInferiorAfter(candidate.move)) {
            continue;
          }
          const auto scope = n.DoMoveScoped(candidate.move);
          if (!detail::HasKnownPvDisplayDisproof(n, tt_) && IsMatedForPv(n.Pos())) {
            MovesFromRoot line;
            line.Push(candidate.move);
            return DisplayLine{line, Count(n.OrHand())};
          }
        }
      }
      for (auto& c : candidates) {
        if (const auto e = LookupBestEntryAfter(n, c.move, false)) {
          c.lookup = *e;
        }
      }
      SortResolveCandidates(candidates, PreferResolveMateOrCandidate);
      Move hint = static_cast<std::size_t>(left) < ordering_hint.size() ? ordering_hint[left] : MOVE_NONE;
      int last_left = left;
      if (memo_solver && !kept) {
        // 攻方は最短の手数で読む。left 手まで読むと、最短でない攻めで手数を埋めた手順を返す。
        const auto memo_len = ShortestMemoWithin(*memo_solver, n, left);
        if (!memo_len) {
          return std::nullopt;
        }
        left = memo_len->first;
        hint = memo_len->second;
        // 旧メモ定義の手数は目安なので、届かなければ 2 手ずつ延ばす。
        if (!session.memo_root.root_hint) {
          last_left = left;
        }
      }
      if (hint != MOVE_NONE) {
        const auto found =
            std::find_if(candidates.begin(), candidates.end(), [hint](const auto& c) { return c.move == hint; });
        if (found != candidates.end()) {
          std::rotate(candidates.begin(), found, found + 1);
        }
      }
      for (; left <= last_left; left += 2) {
        bool aborted = false;
        auto line = attack_line(self, candidates, left, aborted);
        if (line || aborted) {
          return line;
        }
      }
      return std::nullopt;
    };
    auto roots = ResolveCandidates(n, session.scratch);
    for (auto& c : roots) {
      if (const auto e = LookupBestEntryAfter(n, c.move, false)) {
        c.lookup = *e;
      }
    }
    SortResolveCandidates(roots, PreferResolveMateOrCandidate);
    if (forced_root != MOVE_NONE) {
      // 根の手を1つに絞り、max_len 手の候補だけを調べる。
      roots.erase(
          std::remove_if(roots.begin(), roots.end(), [forced_root](const auto& c) { return c.move != forced_root; }),
          roots.end());
    }
    // 5手候補をすべて調べた後、共有上限の残りで7手候補を調べる。
    const std::size_t root_passes = forced_root != MOVE_NONE ? 1 : 2;
    for (std::size_t i = 0; i < root_passes * roots.size(); ++i) {
      const auto& c = roots[i % roots.size()];
      const int display_depth = forced_root != MOVE_NONE ? static_cast<int>(max_len) - 1 : i < roots.size() ? 4 : 6;
      if ((!longer && !avoid && static_cast<std::size_t>(display_depth + 1) >= last_successful_pv->size()) ||
          static_cast<std::size_t>(display_depth + 1) > max_len) {
        break;
      }
      if (!consume()) {
        break;
      }
      if (c.lookup.dn == 0 || c.lookup.pn >= kInfiniteThreshold || c.lookup.repetition_start < kMaxDepthFromRoot ||
          n.RepetitionStartOrInferiorAfter(c.move)) {
        continue;
      }
      std::optional<DisplayLine> child;
      unknown_root_candidate = c.lookup.pn != 0;
      {
        const auto scope = n.DoMoveScoped(c.move);
        child = visit_impl(visit_impl, display_depth);
      }
      if (!child || stopped_or_limit_hit) {
        continue;
      }
      MovesFromRoot line;
      line.Push(c.move);
      for (const Move m : child->moves) {
        line.Push(m);
      }
      const bool display_valid = validator(line);
      const bool display_same_context = display_context.Matches(n);
      if (display_trace && reporter_) {
        auto log = reporter_->DiagStream();
        log << "display candidate length=" << line.size() << " unused=" << static_cast<unsigned>(child->unused)
            << " old_unused=" << static_cast<unsigned>(selected_root_update->effective_unused)
            << " valid=" << display_valid << " context=" << display_same_context << " moves=";
        for (const auto move : line) {
          log << move << ",";
        }
      }
      if ((line.size() < last_successful_pv->size() || ((longer || avoid) && line.size() == max_len)) &&
          display_valid && display_same_context && !ShouldStop() && consume()) {
        if (unknown_root_candidate) {
          // root_moves_ は深さ0の手なので、深さ1の構築では証明済みの手だけを返す。
          if (n.GetDepth() != 0) {
            continue;
          }
          const auto root_index = root_moves_.GetIndex(c.move);
          if (!root_index) {
            continue;
          }
          const auto prior = root_moves_[*root_index].GetResult();
          if (prior && prior->Dn() == 0) {
            continue;
          }
          if (expansion_stack_.empty()) {
            continue;
          }
          bool disproven = false;
          const auto root_view = GetTopExpansion().GetView();
          for (std::uint32_t i = 0; i < root_view.Size(); ++i) {
            if (root_view.GetMove(i) == c.move && root_view.GetResult(i).Dn() == 0) {
              disproven = true;
            }
          }
          if (disproven) {
            continue;
          }
          const PvConstructionSession::ScopedShortenSlice slice_scope{
              session, PvWorkBudget::Share::Window(monitor_.NodeCount(), session.stats.shorten_search_calls,
                                                   PvWorkBudget::Get(PvLimit::kRetryCandidateNodes), kPvProbeLimit)};
          const auto move_scope = n.DoMoveScoped(c.move);
          const PnDn thpn = std::min<PnDn>(256, std::max<PnDn>(2, std::min<PnDn>(32, c.lookup.pn)) * 8);
          const MateLen probe_max_len{static_cast<std::uint32_t>(line.size() + 1)};
          const auto proof = ProbeAnd(n, CalcShortenSearchLen(probe_max_len),
                                      SearchThresholds{thpn, kInfiniteThreshold}, session, nullptr, true);
          if (proof.pn != 0 || session.shorten_slice_limit_hit || ShouldStop() ||
              tt_.Retrieve<LookupMode::kExactLen>(n).result.Pn() != 0) {
            continue;
          }
        }
        if (selected_unused) {
          *selected_unused = child->unused;
        }
        result = line;
        return true;
      }
    }
  }
  return false;
}

bool SearchCore::FindAirSqFutileDrop(Node& n, AirFutileAvoidance& avoid) {
  // 無駄合の判定は重いので、空中の合がある手順だけを読む。
  auto solver = MakeMemoExactSolver(kPvProbeLimit);
  const auto visit = [&](auto&& self, std::size_t ply) -> bool {
    if (ply >= avoid.line.size()) {
      return false;
    }
    const Move move = avoid.line[ply];
    int delta = 1;
    const bool rebuilt = !avoid.replies.empty() && ply >= avoid.prefix_len;
    if (n.GetNodeType() == NodeType::kAndNode && is_drop(move) && IsInterposition(n, move) &&
        (rebuilt || memo_exact::ExactSolver::IsAirDrop(n, move, delta))) {
      const auto futile = solver.FutileReplies(n, static_cast<int>(avoid.line.size() - ply));
      if (futile && std::find(futile->begin(), futile->end(), move) != futile->end()) {
        avoid.prefix_len = ply;
        for (const Move m : *futile) {
          avoid.replies.emplace_back(n.Pos().key(), m);
        }
        return true;
      }
    }
    const auto scope = n.DoMoveScoped(move);
    return self(self, ply + 1);
  };
  return visit(visit, 0);
}

// 通常の構築は打合を旧メモ定義に近い規則で捨てるので、同じ手数でも airsqv の空中の合の規則で無駄合になる合が
// 手順に残ることがある(short1000 rank 198)。
bool SearchCore::ReplaceAirSqFutileDrop(ConstructPvFrame& f, std::optional<MovesFromRoot>& result) {
  auto& n = f.n;
  if (!result || result->size() > kMaxMemoForcedDisplayLen || !IsMemoConstructionRoot(f) ||
      n.GetNodeType() != NodeType::kOrNode || !f.session.quality_config.requested || ShouldStop()) {
    return false;
  }
  AirFutileAvoidance avoid{*result, 0, {}};
  if (!FindAirSqFutileDrop(n, avoid)) {
    return false;
  }
  const auto unused = f.outputs.selected_unused ? std::optional{*f.outputs.selected_unused} : std::nullopt;
  // 作り直した手順の別の局面に無駄合が現れたら、それも除いて作り直す。
  for (int attempt = 0; attempt < 3; ++attempt) {
    std::optional<MovesFromRoot> replaced;
    if (!SearchDisplayOnlyShortCandidates(f, replaced, result->size(), (*result)[0], &avoid) || !replaced ||
        replaced->size() != result->size()) {
      break;
    }
    avoid.line = *replaced;
    if (!FindAirSqFutileDrop(n, avoid)) {
      result = replaced;
      return true;
    }
  }
  if (unused) {
    *f.outputs.selected_unused = *unused;
  }
  return false;
}

std::optional<MovesFromRoot> SearchCore::FinishPvConstruction(ConstructPvFrame& f) {
  auto& n = f.n;
  auto& audited_root_pv = f.outputs.audited_root_pv;
  auto& root_baseline = f.request.root_baseline;
  auto& selected_unused = f.outputs.selected_unused;
  auto& length_first = f.outputs.length_first;
  auto& validator = f.request.validator;
  auto& session = f.session;
  auto& display_reserved_calls = f.display_reserved_calls;
  auto& last_successful_pv = f.last_successful_pv;
  std::optional<MovesFromRoot> memo_display;
  const bool memo_display_found = SearchMemoShortDisplay(f, memo_display);
  RefinePvConstruction(f, 0, memo_display_found ? 0 : f.iteration_limit);
  // 予約枠を戻す前の上限で到達を記録する。
  if (session.certified_repair_calls >= session.certified_repair_call_limit) {
    session.refinement.certified_repair_calls_limit_hit = true;
  }
  const auto select = [&]() -> std::optional<MovesFromRoot> {
    if (session.memo_root.forced_display) {
      if (selected_unused) {
        *selected_unused = session.memo_root.forced_display_unused;
      }
      if (f.outputs.memo_rewritten) {
        *f.outputs.memo_rewritten =
            last_successful_pv && session.memo_root.forced_display->size() > last_successful_pv->size();
      }
      return session.memo_root.forced_display;
    }
    std::optional<MovesFromRoot> result;
    if (SearchMemoForcedRootDisplay(f, result)) {
      return result;
    }
    if (ComposePartialInterpositionDisplay(f, result)) {
      return result;
    }
    if (memo_display_found) {
      return memo_display;
    }
    session.certified_repair_call_limit += display_reserved_calls;
    if (SearchDisplayOnlyShortCandidates(f, result)) {
      return result;
    }
    if (const auto optimized = TryLengthFirstPv(root_baseline, audited_root_pv, length_first, validator, n,
                                                selected_unused, session, last_successful_pv)) {
      return optimized;
    }
    if (last_successful_pv) {
      return last_successful_pv;
    }
    return std::nullopt;
  };
  auto selected = select();
  if (ReplaceAirSqFutileDrop(f, selected) && f.outputs.memo_rewritten) {
    *f.outputs.memo_rewritten = true;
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
  std::optional<MateResolution> root_result = ResolveMate(n, max_len, session);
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
  // 初回の ResolveMate が PV 全体枠を使い切っても改善段が動けるよう、改善段の枠を残す。
  if (owns_work_scope) {
    PvWorkBudget::EnsureRemaining(monitor_.NodeCount(), PvWorkBudget::Get(PvLimit::kFallbackShortenNodes));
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
  const bool final_restoring_loop_display = request.final_restoring_loop_display;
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
    ResolveInterpositionDetours(n);
  }
  const auto& quality_scope = *scopes.quality;
  if (work_scope.Owner()) {
    SessionExitSink()->clear();
  }
  const auto start_rolled_back = monitor_.RolledBackCount();
  const bool trace_enabled = reporter_ && pv_env_.trace;
  // 改善反復へ入る前に戻る経路では、この値のまま kh_pv_quality へ出る。
  const char* exit_reason = "no_refinement";
  const auto old_certified_state = certified_repair_state_;
  certified_repair_state_ = {};
  auto old_hidden_short_proofs = std::exchange(shorten_store_.hidden, {});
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
  const auto record_quality = Defer([&] {
    last_pv_quality_.exit = ShouldStop() ? "stop" : exit_reason;
    last_pv_quality_.origin = repair_walk_seeded ? "repair_walk" : fallback_seeded ? "fallback" : "resolve_mate";
    auto& exits = *SessionExitSink();
    exits.push_back(last_pv_quality_.exit);
    last_pv_quality_.session_exits = exits;
    last_pv_quality_.rolled_back_nodes = monitor_.RolledBackCount() - start_rolled_back;
    if (!PvWorkBudget::NormalEnabled() || !session.quality_config.requested) {
      return;
    }
    // 修復は上限の手前に1局面分の予約を残して打ち切るので、予約分しか残らないときも上限到達とする。
    if (!PvWorkBudget::HasNodeRoom(session.certified_repair_nodes, 0, session.certified_repair_node_limit)) {
      last_pv_quality_.repair_budget_hit = "nodes";
    } else if (session.refinement.certified_repair_calls_limit_hit ||
               session.certified_repair_calls >= session.certified_repair_call_limit) {
      last_pv_quality_.repair_budget_hit = "calls";
    }
  });
  session.limit_fixed_capture_reads = work_scope.Owner() && n.GetDepth() > 0;
  session.root_construction = n.GetDepth() == 0;
  session.root_improvement = session.root_construction && root_baseline != nullptr;
  auto display_reserved_calls = n.GetDepth() == 0 && n.GetNodeType() == NodeType::kOrNode
                                    ? std::min<std::uint64_t>(30000, session.certified_repair_call_limit)
                                    : 0;
  session.certified_repair_call_limit -= display_reserved_calls;
  // 明示された通常Rの出力元では、この取得で作った専有TTも同じ補完比較へ使う。
  session.native_capture_tt_fallback = ordinary_result != nullptr && !is_main_thread_;
  session.tie_validator = validator ? &validator : nullptr;
  const auto restore_deadline = Defer([&] {
    certified_repair_state_ = old_certified_state;
    shorten_store_.hidden = std::move(old_hidden_short_proofs);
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
        const auto node_end = PublishCompletedPvNodeEnd(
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
    if (auto seed_result = ResolveSeedLineWitness(n, *seed_pv, session)) {
      root_result = std::move(seed_result);
      root_update = root_result->update;
      initial_witness = true;
      seed_pv = nullptr;
    }
  }
  const bool use_fallback_pv = seed_pv != nullptr;
  // 千日手候補つき OR の段上限で初回構築に失敗したら、改善段で残りの PV 全体枠を使わずに fallback へ任せる。
  // 完成手順がないまま改善段へ進んでも、上限で失敗した OR を含む根からは完成しにくい。
  if (work_scope.Owner() && session.repetition_or_stage_limit_hit && !initial_witness && !use_fallback_pv) {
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
    CapturePvStopCertificate(completed_on_stop, validator, n, max_len);
    if (request.on_progress && !ShouldStop()) {
      request.on_progress(*last_successful_pv);
    }
  }

  session.native_capture_repair = ordinary_result != nullptr && !is_main_thread_;

  bool restoring_attempted = false;
  if (FinalizeRestoringDisplay(final_restoring_loop_display, ordinary_result, validator, n, selected_unused, session,
                               last_successful_pv, selected_root_update, restoring_attempted)) {
    // 専用履歴束縛Rだけで閉じた表示。ordinary exportや通常改善へ逆流させない。
    return last_successful_pv;
  }
  if (selected_root_result && HasReachedRefinementGoal(validator, n, last_successful_pv, selected_root_update)) {
    if (selected_unused && selected_root_update) {
      *selected_unused = selected_root_update->effective_unused;
    }
    ExportOrdinaryPvResult(ordinary_result, validator, n, session, last_successful_pv, selected_root_update,
                           selected_root_result);
    FinalizeRestoringDisplay(final_restoring_loop_display, ordinary_result, validator, n, selected_unused, session,
                             last_successful_pv, selected_root_update, restoring_attempted);
    if (const auto optimized = TryLengthFirstPv(root_baseline, audited_root_pv, length_first, validator, n,
                                                selected_unused, session, last_successful_pv)) {
      return optimized;
    }
    return last_successful_pv;
  }

  // 初回の通常比較でも、検証済みstrict表示を短いsoft候補へ置き換えない。
  // repair取得より前の選択にも、規則証拠取得後と同じ終端品質を維持する。
  bool selected_line_validated = session.quality_config.requested && last_successful_pv && validator && !ShouldStop() &&
                                 validator(*last_successful_pv);
  ReserveDisplayCheckCalls(n, request.validator, session, last_successful_pv, selected_line_validated,
                           display_reserved_calls);
  bool selected_strict = false;
  bool selected_capture_terminal = false;
  std::optional<std::size_t> initial_validated_len;
  bool strict_display_reconstruct_attempted = false;
  bool continuation_active = false;
  RefinementEntryState entry_state{last_successful_pv,      selected_root_update, selected_root_result,
                                   selected_line_validated, selected_strict,      initial_validated_len,
                                   continuation_active};
  PrepareRefinementEntry(n, request, session, entry_state);
  std::vector<PvConstructionIterationState> iteration_states;
  std::uint64_t next_root_generation = 0;
  bool actual_progress_pending = false;
  bool previous_root_unimproved = false;
  std::uint32_t refinement_iterations = 0;
  std::uint32_t iteration_limit = pv_construction_iteration_;
  bool restored_display = false;
  exit_reason = "iteration_limit";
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
  return FinishPvConstruction(frame);
}

void SearchCore::StoreResolveMateEntry(const Node& n,
                                       MateLen resolved_len,
                                       Move move,
                                       const tt::SearchResult& result,
                                       const LookupEntry& lookup_entry,
                                       bool pv_chain_complete) {
  if (result.Pn() != 0 || resolved_len <= MateLen::Zero() || !IsUsablePvMove(n, move)) {
    return;
  }

  tt::SearchResult tree_result = WithPvMove(result, move);
  if (lookup_entry.len > MateLen::Zero() && hand_is_equal_or_superior(n.OrHand(), lookup_entry.hand)) {
    tree_result = tt::SearchResult::MakeProven(lookup_entry.hand, lookup_entry.len, lookup_entry.unused, move);
  }
  StoreProvenLookup(n, lookup_entry, move, !shorten_store_.unprotected);
  if (shorten_store_.unprotected) {
    tt_.StoreProvenForPv(n, tree_result, /*is_protected=*/false);
  } else {
    tt_.StoreProtected(n, tree_result, pv_chain_complete);
  }
  if (!pv_chain_complete) {
    RecordHiddenShortProof(n, tree_result);
  }
  MaybeCollectGarbage(n);
}

void SearchCore::StoreNodeValue(const Node& n,
                                Move move,
                                const NodeValue& update,
                                bool pv_chain_complete,
                                bool replace_complete) {
  if (update.pn != 0) {
    return;
  }

  const tt::SearchResult result = tt::SearchResult::MakeProven(update.hand, update.len, update.unused, move);
  if (shorten_store_.unprotected) {
    tt_.StoreProvenForPv(n, result, /*is_protected=*/false);
  } else {
    tt_.StoreProtected(n, result, pv_chain_complete, replace_complete);
  }
  if (!pv_chain_complete) {
    RecordHiddenShortProof(n, result);
  }
  MaybeCollectGarbage(n);
}

std::optional<LookupEntry> SearchCore::TryStoreOnePlyMate(Node& n, MateLen max_len, Move* mate_move) {
  if (max_len > MateLen{1} || n.Pos().in_check()) {
    return std::nullopt;
  }

  const Move move = Mate::mate_1ply_for_pv(n.Pos());
  if (move == MOVE_NONE || n.RepetitionStartAfter(move)) {
    return std::nullopt;
  }

  LookupEntry child_lookup;
  {
    const auto move_scope = n.DoMoveScoped<kSkipRepetitionJudge>(move);
    child_lookup = MakeTerminalEntry(n, /*proof_by_invalid_drop=*/false);
    StoreNodeValue(n, MOVE_NONE, child_lookup, /*pv_chain_complete=*/true);
  }

  const NodeValue parent_value = MakeProvenOrNodeValue(n, move, child_lookup);
  const tt::SearchResult parent_result = MakeSearchResult(parent_value, move);
  const LookupEntry parent_lookup{parent_value, child_lookup.resolved};
  StoreResolveMateEntry(n, MateLen{1}, move, parent_result, parent_lookup, /*pv_chain_complete=*/true);
  if (mate_move != nullptr) {
    *mate_move = move;
  }
  return parent_lookup;
}

void SearchCore::StoreProvenLookup(const Node& n, const LookupEntry& lookup_entry, Move move, bool is_protected) {
  const bool len_ok = lookup_entry.len > MateLen::Zero();
  const bool move_present = move != MOVE_NONE;
  const bool hand_ok = hand_is_equal_or_superior(n.OrHand(), lookup_entry.hand);
  const bool move_ok = move_present && IsUsablePvMove(n, move);
  if (!len_ok || !move_present || !hand_ok || !move_ok) {
    return;
  }

  const tt::SearchResult result =
      tt::SearchResult::MakeProven(lookup_entry.hand, lookup_entry.len, lookup_entry.unused, move);
  tt_.StoreProvenForPv(n, result, is_protected);
}

tt::SearchResult SearchCore::StoreResolveMateSearchResult(const Node& n, const tt::SearchResult& result) {
  if (result.Pn() == 0) {
    const tt::ProvenData& data = result.GetProvenData();
    if (data.len == MateLen::Zero() && data.pv_move == MOVE_NONE && IsTerminalMateNode(n)) {
      tt_.StoreProtected(n, result);
      return result;
    }

    const Move move = data.pv_move;
    if (IsUsablePvMove(n, move)) {
      const MateLen resolved_len = MateResolutionLen(result);
      std::optional<LookupEntry> lookup_entry;
      if (n.GetNodeType() == NodeType::kOrNode && resolved_len == MateLen{1}) {
        // constインターフェースの局面をRAIIで一時更新し、スコープ終了時に必ず復元する。
        Node& mutable_n = const_cast<Node&>(n);  // NOLINT(cppcoreguidelines-pro-type-const-cast)
        const auto move_scope = mutable_n.DoMoveScoped<kSkipRepetitionJudge>(move);
        if (IsTerminalMateNode(mutable_n)) {
          const LookupEntry terminal_child_lookup = MakeTerminalEntry(mutable_n, false);
          tt_.StoreProtected(mutable_n, MakeSearchResult(terminal_child_lookup));
          lookup_entry =
              LookupEntry{MakeProvenOrNodeValue(n, move, terminal_child_lookup), terminal_child_lookup.resolved};
        }
      }
      if (!lookup_entry) {
        lookup_entry = LookupFromFinalResult(n.OrHand(), result);
      }
      if (lookup_entry) {
        StoreProvenLookup(n, *lookup_entry, move, false);
      }
    }
    return result;
  }

  return result;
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
    if (const auto entry = session->core.LookupProtectedResolveMateEntry(mutable_n, result, child_max_len)) {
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

std::optional<LookupEntry> SearchCore::LookupBestEntry(const Node& n, bool resolved_from_protection) const {
  const Hand current_hand = n.OrHand();
  tt::PvLookup lookup{current_hand, n.GetDepth()};
  tt_.ForEachEntry(n, [&](const tt::Context& context, const tt::EntrySnapshot& entry, std::size_t) {
    lookup.Visit(entry, context.protection_generation);
  });

  return PickLookupEntry(current_hand, lookup, resolved_from_protection);
}

std::optional<LookupEntry> SearchCore::LookupBestEntryAfter(const Node& n,
                                                            Move move,
                                                            bool resolved_from_protection) const {
  const Hand current_hand = n.OrHandAfter(move);
  const Depth current_depth = n.GetDepth() + 1;
  tt::PvLookup lookup{current_hand, current_depth};
  tt_.ForEachEntryAfter(n, move, [&](const tt::Context& context, const tt::EntrySnapshot& entry, std::size_t) {
    lookup.Visit(entry, context.protection_generation);
  });

  return PickLookupEntry(current_hand, lookup, resolved_from_protection);
}

bool SearchCore::HasExactProtectedProofAfter(const Node& n, Move move) const {
  const Hand current_hand = n.OrHandAfter(move);
  bool found = false;
  tt_.ForEachEntryAfter(n, move, [&](const tt::Context& context, const tt::EntrySnapshot& entry, std::size_t) {
    found = found ||
            (entry.IsProven() && entry.GetHand() == current_hand && entry.IsProtected(context.protection_generation));
  });
  return found;
}

// NOLINTNEXTLINE(readability-function-size)
std::optional<MateResolution> SearchCore::LookupCertifiedRepairSeed(const Node& n, MateLen max_len) const {
  if (memo_exact_probe_running_) {
    return std::nullopt;
  }
  if (strict_display_.reconstruct) {
    if (n.GetDepth() < strict_display_.root_depth) {
      return std::nullopt;
    }
    const auto used = static_cast<std::uint32_t>(n.GetDepth() - strict_display_.root_depth);
    if (strict_display_.upper < MateLen{used}) {
      return std::nullopt;
    }
    max_len = strict_display_.upper - used;
  }
  const auto should_recompare = [&](const MateResolution& retained) {
    if (certified_seed_recompare_consume_) {
      bool stopped = false;
      const auto bounded = [&] {
        if (stopped) {
          return false;
        }
        stopped = !certified_seed_recompare_consume_();
        return !stopped;
      };
      const auto completed = [&](const Node& current, MateLen upper) -> std::optional<PvProofCertificate> {
        for (const auto& proof : certified_repair_state_.proofs) {
          if (!bounded()) {
            return std::nullopt;
          }
          if (proof.root->Context() == WitnessContext(current) && proof.resolution.update.len <= upper) {
            return proof;
          }
        }
        return std::nullopt;
      };
      Node& mutable_n = const_cast<Node&>(n);  // NOLINT(cppcoreguidelines-pro-type-const-cast)
      const auto completed_rule = [&](const Node& current, MateLen upper) {
        if (!bounded()) {
          return false;
        }
        const auto owned = certified_repair_state_.FindRule(current, upper);
        return owned && owned->strict && CanAdoptOwnedPvRuleProof(*owned, upper);
      };
      const auto shortened_hint = [&](const Node& current, MateLen upper) {
        if (!bounded()) {
          return false;
        }
        const auto hint = LookupBestEntry(current, false);
        const bool shortened =
            hint && hint->pn == 0 && hint->repetition_start == kMaxDepthFromRoot && hint->len <= upper;
        return shortened;
      };
      // 新しいTT短縮は旧owned seedを再比較へ戻す入口だけ。採用には別途全AND Hと選択監査が必要。
      if (HasShortenedPvSelectedDefense(mutable_n, retained, completed, bounded, completed_rule, shortened_hint)) {
        return true;
      }
    }
    if (!recompare_nonzero_unused_seeds_ || retained.update.effective_unused == 0) {
      return false;
    }
    const auto fresh = LookupBestEntry(n, /*resolved_from_protection=*/false);
    const bool recompare =
        fresh && fresh->pn == 0 && fresh->repetition_start == kMaxDepthFromRoot &&
        retained.update.effective_unused > 0 &&
        ComparePvCandidate(PvSide::kAttacker, fresh->len, fresh->effective_unused, retained.update.len,
                           retained.update.effective_unused) != PvOrder::kRhsBetter;
    // 駒余りのある保存証拠で通常TTの同長以下の候補を隠さない。
    // TTは再比較の入口だけ。新しい数値を証明として返さず、通常readerで実手順を検証する。
    return recompare;
  };
  if (const auto owned = certified_repair_state_.FindRule(n, max_len, nullptr, strict_display_.reconstruct);
      owned && !should_recompare(*owned->root->projection)) {
    if (reporter_) {
      const auto actual = certified_repair_state_.FindActualRoot(WitnessContext(n), max_len);
    }
    return owned->root->projection;
  }
  for (const auto& proof : certified_repair_state_.proofs) {
    if (proof.root->Context() != WitnessContext(n) || proof.root->NodeCount() > PvWorkBudget::ReadCapacity() ||
        proof.resolution.update.pn != 0 || proof.resolution.update.repetition_start != kMaxDepthFromRoot ||
        proof.resolution.update.len > max_len || !proof.resolution.has_witness || !proof.resolution.witness ||
        (strict_display_.reconstruct && proof.resolution.update.effective_unused != 0) ||
        !hand_is_equal_or_superior(n.OrHand(), proof.resolution.update.hand)) {
      continue;
    }
    if (!should_recompare(proof.resolution)) {
      return proof.resolution;
    }
  }
  return std::nullopt;
}

void SearchCore::RecordHiddenShortProof(const Node& n, const tt::SearchResult& result) {
  if (result.Pn() != 0) {
    return;
  }
  const tt::ProvenData& data = result.GetProvenData();
  if (data.len <= MateLen::Zero() || data.pv_move == MOVE_NONE) {
    return;
  }
  // 完成済みPVは未完成のproofで崩さない(Entry::UpdateProtectedProven)。同一持駒で拒否された短いproofだけを残す。
  bool hidden = false;
  tt_.ForEachEntry(n, [&](const tt::Context&, const tt::EntrySnapshot& entry, std::size_t) {
    if (entry.GetHand() == data.proof_hand && entry.IsProven() && entry.IsPvChainComplete() &&
        data.len < entry.ProvenLen()) {
      hidden = true;
      return false;
    }
    return true;
  });
  if (!hidden) {
    return;
  }
  const Key board_key = n.BoardKey();
  const auto [begin, end] = shorten_store_.hidden.equal_range(board_key);
  for (auto itr = begin; itr != end; ++itr) {
    const tt::ProvenData& recorded = itr->second.GetProvenData();
    if (recorded.proof_hand != data.proof_hand) {
      continue;
    }
    if (ComparePvCandidate(PvSide::kAttacker, data.len, data.unused, recorded.len, recorded.unused) ==
        PvOrder::kLhsBetter) {
      itr->second = result;
    }
    return;
  }
  shorten_store_.hidden.emplace(board_key, result);
}

std::optional<LookupEntry> SearchCore::LookupHiddenShortProof(Key board_key, Hand current_hand) const {
  std::optional<LookupEntry> best;
  const auto [begin, end] = shorten_store_.hidden.equal_range(board_key);
  for (auto itr = begin; itr != end; ++itr) {
    const tt::ProvenData& data = itr->second.GetProvenData();
    if (!hand_is_equal_or_superior(current_hand, data.proof_hand)) {
      continue;
    }
    LookupEntry entry = LookupFromSearchResult(current_hand, itr->second);
    if (!best || ComparePvCandidate(PvSide::kAttacker, entry.len, entry.effective_unused, best->len,
                                    best->effective_unused) == PvOrder::kLhsBetter) {
      best = entry;
    }
  }
  return best;
}

std::optional<LookupEntry> SearchCore::LookupProtectedEntryAfter(const Node& n, Move move) const {
  auto lookup = LookupProtectedEntryAfterInTt(n, move);
  if (shorten_store_.use_hidden && lookup && lookup->pn == 0 && !shorten_store_.hidden.empty()) {
    // 完成鎖に隠れた短いshorten結果を未保護の候補値として戻し、ResolveMateに全応手を再構築させる。
    if (auto hidden = LookupHiddenShortProof(n.BoardKeyAfter(move), n.OrHandAfter(move));
        hidden && ComparePvCandidate(PvSide::kAttacker, hidden->len, hidden->effective_unused, lookup->len,
                                     lookup->effective_unused) == PvOrder::kLhsBetter) {
      hidden->resolved = false;
      return hidden;
    }
  }
  return lookup;
}

std::optional<LookupEntry> SearchCore::LookupProtectedEntryAfterInTt(const Node& n, Move move) const {
  if ((!certified_repair_state_.proofs.empty() || !certified_repair_state_.rule_proofs.empty()) &&
      IsUsablePvMove(n, move)) {
    Node& mutable_n = const_cast<Node&>(n);  // NOLINT(cppcoreguidelines-pro-type-const-cast)
    const auto scope = mutable_n.DoMoveScoped(move);
    if (const auto proof = LookupCertifiedRepairSeed(mutable_n, MateLen::MaxLen())) {
      LookupEntry lookup;
      static_cast<NodeValue&>(lookup) = proof->update;
      lookup.resolved = true;
      return lookup;
    }
  }
  const Hand current_hand = n.OrHandAfter(move);
  const Depth current_depth = n.GetDepth() + 1;
  tt::PvLookup all_entries{current_hand, current_depth};
  tt::PvLookup complete_entries{current_hand, current_depth};
  tt_.ForEachEntryAfter(n, move, [&](const tt::Context& context, const tt::EntrySnapshot& entry, std::size_t) {
    if (entry.IsProven() && entry.IsPvChainComplete()) {
      complete_entries.Visit(entry, context.protection_generation);
    }
    all_entries.Visit(entry, context.protection_generation);
  });
  const auto found = all_entries.Pick();
  auto lookup = found ? std::optional{LookupFromPvLookup(current_hand, *found, /*resolved_from_protection=*/false)}
                      : std::nullopt;
  if (auto complete = PickLookupEntry(current_hand, complete_entries, /*resolved_from_protection=*/false);
      complete && complete->pn == 0) {
    // 短い未完成候補は保護を外して既存の全再構築へ渡す。完成フラグは変更しない。
    if (lookup && lookup->pn == 0 &&
        ComparePvCandidate(PvSide::kAttacker, lookup->len, lookup->effective_unused, complete->len,
                           complete->effective_unused) == PvOrder::kLhsBetter) {
      lookup->resolved = false;
      return lookup;
    }
    complete->resolved = true;
    return complete;
  }
  // 選ばれた詰みが同一持駒で TT の保護済みなら、その印だけを引き継ぐ。
  if (lookup && found && found->exact_hand && found->is_protected) {
    lookup->resolved = true;
  }
  return lookup;
}

std::optional<LookupEntry> SearchCore::LookupCompletePvEntry(const Node& n, MateLen len, bool exact_len) const {
  const Hand current_hand = n.OrHand();
  tt::PvLookup complete_lookup{current_hand, n.GetDepth()};
  tt_.ForEachEntry(n, [&](const tt::Context& context, const tt::EntrySnapshot& entry, std::size_t) {
    if (!entry.IsProven() || (exact_len ? entry.ProvenLen() != len : entry.ProvenLen() > len) ||
        !entry.IsPvChainComplete()) {
      return;
    }
    complete_lookup.Visit(entry, context.protection_generation);
  });
  auto lookup = PickLookupEntry(current_hand, complete_lookup, /*resolved_from_protection=*/false);
  if (lookup && lookup->pn == 0) {
    lookup->resolved = true;
  }
  return lookup;
}

std::optional<LookupEntry> SearchCore::LookupProtectedResolveMateEntry(const Node& n,
                                                                       const tt::SearchResult& result,
                                                                       MateLen max_len) const {
  if (result.Pn() != 0) {
    return std::nullopt;
  }

  const auto& data = result.GetProvenData();
  if (data.len <= MateLen::Zero() || data.len > max_len || !IsUsablePvMove(n, data.pv_move)) {
    return std::nullopt;
  }

  ProtectedResultLookupState state{n, max_len, data.len, data.pv_move};
  tt_.ForEachEntry(n, [&](const tt::Context& context, const tt::EntrySnapshot& entry, std::size_t) {
    VisitProtectedResultEntry(state, entry, context.protection_generation);
  });

  if (!state.best) {
    return std::nullopt;
  }

  return state.best;
}

void SearchCore::LookupResolveCandidatesFromTt(Node& n,
                                               std::vector<ResolveCandidate>& candidates,
                                               PvConstructionSession& session) {
  const NodeType parent_node_type = n.GetNodeType();
  for (auto& candidate : candidates) {
    if (const auto repetition_start = n.RepetitionStartOrInferiorAfter(candidate.move)) {
      candidate.lookup =
          LookupFromSearchResult(n.OrHandAfter(candidate.move),
                                 tt::SearchResult::MakeRepetition(n.OrHandAfter(candidate.move), *repetition_start));
      continue;
    }

    if (const auto entry = LookupProtectedEntryAfter(n, candidate.move)) {
      candidate.lookup = *entry;
    }
    if (const auto materialized = session.tt_witness_materialized_lookups.find(TtWitnessChildKey(n, candidate.move));
        materialized != session.tt_witness_materialized_lookups.end()) {
      candidate.lookup = materialized->second;
    }

    // 再比較時はcomplete-chain監査側でも同じ完成H上界を使う。
    if (parent_node_type == NodeType::kAndNode && certified_seed_recompare_consume_ &&
        !certified_repair_state_.proofs.empty() && candidate.lookup.pn == 0 && candidate.lookup.len > MateLen::Zero() &&
        IsUsablePvMove(n, candidate.move)) {
      if (!certified_seed_recompare_consume_()) {
        return;
      }
      std::optional<PvProofCertificate> completed;
      {
        const auto scope = n.DoMoveScoped(candidate.move);
        bool stopped = false;
        const auto* proof =
            certified_repair_state_.FindIndexedProofForHistory(n, certified_seed_recompare_consume_, stopped);
        if (stopped) {
          return;
        }
        if (proof && proof->resolution.update.len < candidate.lookup.len) {
          completed = *proof;
        }
      }
      if (completed) {
        const auto before = candidate.lookup.len;
        static_cast<void>(ApplyCompletedPvDefenseUpperBound(n, candidate.move, candidate.lookup, *completed, before,
                                                            certified_seed_recompare_consume_));
      }
    }
    if (parent_node_type == NodeType::kOrNode) {
      DeferFarDropCheck(n, candidate);
    }
  }
}

bool SearchCore::SearchAndUpdateCandidates(Node& n,
                                           std::vector<ResolveCandidate>& candidates,
                                           MateLen child_max_len,
                                           PvConstructionSession& session) {
  SortResolveCandidates(candidates, PreferResolveMateAndCandidate);
  while (!ShouldStop() && !candidates.empty()) {
    const auto skips = FindInferredDropSkips(n, candidates, session);
    if (ShouldStop()) {
      return false;
    }
    const auto selected = std::find_if(candidates.begin(), candidates.end(), [&](const auto& item) {
      return std::find(skips.begin(), skips.end(), item.move) == skips.end();
    });
    if (selected == candidates.end()) {
      return true;
    }
    ResolveCandidate& candidate = *selected;
    if (candidate.lookup.pn == 0) {
      return true;
    }
    if (candidate.lookup.dn == 0) {
      return false;
    }

    const Move move = candidate.move;
    const auto previous_pn = candidate.lookup.pn;
    const auto previous_dn = candidate.lookup.dn;
    const auto previous_len = candidate.lookup.len;
    const SearchThresholds thresholds{kInfinitePnDn, kInfinitePnDn};
    {
      const auto move_scope = n.DoMoveScoped(move);
      candidate.lookup = ProbeOr(n, child_max_len, thresholds, session);
    }
    const bool unchanged = candidate.lookup.pn == previous_pn && candidate.lookup.dn == previous_dn &&
                           candidate.lookup.len == previous_len;
    SortResolveCandidates(candidates, PreferResolveMateAndCandidate);
    if (unchanged) {
      break;
    }
  }

  return !ShouldStop() && !candidates.empty() && candidates.front().lookup.pn == 0;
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
    if (child_idx != 0) {
      const NodeType node_type = n.GetNodeType();
      const PnDn child_phi = view.GetResult(child_idx).Phi(node_type);
      const PnDn thphi = ::komori::Phi(thresholds.thpn, thresholds.thdn, node_type);
      const PnDn new_thphi = std::min<PnDn>(thphi, child_phi + 1 + child_phi / 4);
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
      // しきい値のまま深い局面に留まり、根へ戻らない。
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
    const auto stats = tt_.CollectGarbage(kGcRemovalRatio, or_color);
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
      tt_.CollectGarbage(kGcRemovalRatio, or_color, keep_proven_on_gc_);
    }
    monitor_.ResetNextHashfullCheck();
  }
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
