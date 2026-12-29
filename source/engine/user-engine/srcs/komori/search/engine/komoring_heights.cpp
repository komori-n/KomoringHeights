#include "komori/search/engine/komoring_heights.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <search.h>

#include "komori/common/span.hpp"
#include "komori/diagnostic/fixture_history.hpp"
#include "komori/search/construct/port/proof_cycle_repair.hpp"
#include "komori/search/construct/port/pv_construction_session.hpp"
#include "komori/search/construct/port/retsq_oracle.hpp"
#include "komori/search/engine/crash_context.hpp"
#include "komori/search/engine/final_pv_validation.hpp"
#include "komori/search/engine/komoring_heights_fixture.hpp"
#include "komori/search/engine/komoring_heights_root_retsq.hpp"
#include "komori/search/engine/pv_fixture.hpp"
#include "komori/search/engine/search_request.hpp"
#include "komori/search/expansion/edge_cost.hpp"
#include "komori/search/expansion/local_expansion.hpp"
#include "komori/search/expansion/search_thresholds.hpp"
#include "komori/search/monitor/search_monitor.hpp"
#include "komori/search/monitor/search_monitor_defs.hpp"
#include "komori/search/params/engine_option.hpp"
#include "komori/search/params/evaluation_parameters.hpp"
#include "komori/search/pv/budget/proof_limits.hpp"
#include "komori/search/pv/certificate/proof_certificate_reader.hpp"
#include "komori/search/pv/fail_safe_pv.hpp"
#include "komori/search/pv/length_first_poc.hpp"
#include "komori/search/pv/memo_line.hpp"
#include "komori/search/pv/rule/validation.hpp"
#include "komori/search/report/engine_output_interface.hpp"
#include "komori/search/report/score.hpp"
#include "komori/shogi/guess_node_type.hpp"
#include "komori/shogi/hands.hpp"
#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/moves.hpp"
#include "komori/shogi/node.hpp"
#include "komori/shogi/path_keys.hpp"
#include "komori/shogi/typedefs.hpp"
#include "komori/tt/search_result.hpp"

namespace {
// 経路ハッシュ表の一度だけの初期化をプロセス全体で同期する。
// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables)
std::mutex g_path_key_mutex;
std::atomic_bool g_path_key_initialized{false};
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)
}  // namespace

namespace komori::search {
using detail::FormatFixtureResult;
using detail::IsFixtureSfen;
using detail::kPrePvProofNodes;
using detail::kReadOffImprovementProofMaxNodes;
using detail::kRootRetSqLineExit;
using detail::kShorterProofNodeFactor;
using detail::PvOriginName;
using detail::VerifyUsiMatePv;

namespace {

/// 証明駒を「R B G2 S N L P4」のようなUSI駒種記号と枚数の並びにする。持駒がなければ `none`。
std::string ProofHandToString(Hand hand) {
  constexpr std::string_view kPieceLetters = "?PLNSBRG";
  std::string result;
  for (const PieceType pr : {ROOK, BISHOP, GOLD, SILVER, KNIGHT, LANCE, PAWN}) {
    const int count = hand_count(hand, pr);
    if (count == 0) {
      continue;
    }
    if (!result.empty()) {
      result += ' ';
    }
    result += kPieceLetters[pr];
    if (count > 1) {
      result += std::to_string(count);
    }
  }
  return result.empty() ? "none" : result;
}

constexpr MateLen kSingleThreadPvRepairMaxLen{128};
// 読みを切ったとき、根の手の子の構築がこの node 数を使ったら反復の境目で譲り、短い証明を探して根の PV の改善へ
// 進む。子の構築は短い証明のある別の根の手へ移れず、手数の変わらない反復に総枠を使う(mate9-02#13080)。
constexpr std::uint64_t kReadOffConstructionYieldNodes = 1'000'000;
/// 根の改善で、1回目の構築が収束した根の手の子を短縮し直さない根の手順の最小手数。
constexpr std::size_t kSettledRootMoveMinPlies = 31;
/// 根の手の子の構築の間、根の PV の改善へ取り置く総枠の割合(1/n)。
constexpr std::uint64_t kRootImprovementTotalReserveDivisor = 8;

// 盤上の駒による移動合は、最終検証が無効合と認証できない。根の PV がそれを省いた手順なら証明から作り直さない。
bool HasMoveInterpositionAtTerminal(Node& root, const MovesFromRoot& pv) {
  auto position = std::make_unique<Position>();
  auto state = std::make_unique<StateInfo>();
  std::atomic_uint64_t verification_nodes{0};
  position->set(root.Pos().sfen(), state.get(), nullptr);
  position->set_nodes(&verification_nodes);
  *state = *root.Pos().state();
  auto terminal = std::make_unique<Node>(*position, root.GetNodeType());
  const auto scope = RollForwardScoped(*terminal, Span<const Move>{pv.empty() ? nullptr : &pv[0], pv.size()});
  const Position& pos = terminal->Pos();
  const Square king = pos.king_square(pos.side_to_move());
  for (const auto& move : MoveList<LEGAL_ALL>(pos)) {
    if (!is_drop(move.move) && from_sq(move.move) != king) {
      return true;
    }
  }
  return false;
}

const char* PvTerminalName(diagnostic::FinalPvTerminal terminal) {
  switch (terminal) {
    case diagnostic::FinalPvTerminal::kStrict:
      return "strict";
    case diagnostic::FinalPvTerminal::kImmediate:
      return "immediate_capture";
    case diagnostic::FinalPvTerminal::kDescendingLongEffect:
      return "descending_long_effect";
    case diagnostic::FinalPvTerminal::kActualCaptureTree:
      return "actual_capture_tree";
    case diagnostic::FinalPvTerminal::kReturnRule:
      return "return_rule";
    default:
      return "invalid";
  }
}

PvQualityInfo MakePvQuality(PvQualityInfo base,
                            diagnostic::FinalPvTerminal terminal,
                            std::optional<std::uint32_t> unused) {
  base.terminal = PvTerminalName(terminal);
  base.unused = terminal == diagnostic::FinalPvTerminal::kInvalid ? std::nullopt : unused;
  if (terminal == diagnostic::FinalPvTerminal::kInvalid) {
    base.origin = "none";
  }
  return base;
}

bool PvWorkCapEnabled(const EngineOption& option) {
  return Search::Limits.mate == 0 && Search::Limits.nodes == 0 && Search::Limits.depth == 0 &&
         !Search::Limits.infinite && option.node_limit == std::numeric_limits<std::uint64_t>::max();
}

}  // namespace

diagnostic::FinalPvTerminal detail::VerifyUsiMatePv(Node& root,
                                                    const MovesFromRoot& pv,
                                                    const std::function<bool()>& consume,
                                                    std::optional<std::uint32_t>* unused) {
  auto position = std::make_unique<Position>();
  auto state = std::make_unique<StateInfo>();
  std::atomic_uint64_t verification_nodes{0};
  position->set(root.Pos().sfen(), state.get(), nullptr);
  position->set_nodes(&verification_nodes);
  *state = *root.Pos().state();
  auto verification_root = std::make_unique<Node>(*position, root.GetNodeType());
  const auto consume_history_safe = [&] { return consume() && !diagnostic::FourfoldReason(*position); };
  const auto terminal = diagnostic::VerifyFinalPv(*verification_root, pv, true, consume_history_safe, nullptr);
  if (terminal == diagnostic::FinalPvTerminal::kInvalid || !consume() ||
      !diagnostic::HistorySafePv(*verification_root, pv) || !consume()) {
    return diagnostic::FinalPvTerminal::kInvalid;
  }
  if (unused) {
    const auto scope =
        RollForwardScoped(*verification_root, Span<const Move>{pv.empty() ? nullptr : &pv[0], pv.size()});
    *unused = static_cast<std::uint32_t>(Count(verification_root->OrHand()));
  }
  return terminal;
}

TimePoint detail::CalcSearchTimeLimit(const Search::LimitsType& limits) {
  if (limits.mate > 0) {
    return limits.mate;
  }
  if (limits.movetime > 0) {
    return limits.movetime;
  }
  return std::numeric_limits<TimePoint>::max();
}

TimePoint detail::CalcPvDeadline(const Search::LimitsType& limits) {
  if (limits.mate <= 0) {
    return std::numeric_limits<TimePoint>::max();
  }
  const TimePoint mate = limits.mate;
  const TimePoint margin =
      std::min(std::max<TimePoint>(kPvDeadlineMinMarginMs, mate / kPvDeadlineMarginDivisor), mate / 2);
  return mate - margin;
}

void KomoringHeights::IgnorePvClock() {
  if (!pv_clock_ignored_ && monitor_) {
    monitor_->SetPvDeadline(detail::CalcPvDeadline(Search::Limits));
    // 手順構築はnode・work上限だけで有界にし、go時間制限や機械速度で結果が変わらないようにする。外部stopは有効。
    monitor_->SetClockIgnored(true);
    pv_clock_ignored_ = true;
  }
}

void KomoringHeights::RestorePvClock() {
  if (pv_clock_ignored_ && monitor_) {
    monitor_->SetClockIgnored(false);
    pv_clock_ignored_ = false;
  }
}

void KomoringHeights::Init(const EngineOption& option) {
  if (!g_path_key_initialized.load(std::memory_order_acquire)) {
    const std::lock_guard<std::mutex> lock{g_path_key_mutex};
    if (!g_path_key_initialized.load(std::memory_order_relaxed)) {
      komori::PathKeyInit();
      g_path_key_initialized.store(true, std::memory_order_release);
    }
  }

  assert(option.Verify());
  // isready は thread を作り直して node 計数の実体を解放するので、前回の探索状態を参照する側から順に捨てる。
  search_cores_.clear();
  reporter_.reset();
  coordinator_.reset();
  monitor_.reset();
  node_counters_.clear();
  fixture_post_state_.reset();
  fixture_post_capture_attempted_ = false;
  root_pv_improvement_started_ = false;
  completed_stop_pv_.reset();
  pv_quality_ = {};
  completed_pv_node_end_.store(0, std::memory_order_relaxed);
  option_ = option;
  search::detail::g_lazy_phi_open_threshold = option.lazy_phi_open_units * kPnDnUnit;
  configured_node_limit_ = option.node_limit;
  configured_multi_pv_ = option.multi_pv;
  tt_.Resize(option_.hash_mb);
  tt_prior_nodes_ = 0;
  restored_nodes_ = 0;

  if (!LoadEvaluationParametersFromFile(option_.search_parameter_file)) {
    std::cerr << "Failed to load evaluation parameters from " << option_.search_parameter_file << std::endl;
  }
}

void KomoringHeights::Clear() {
  fixture_post_state_.reset();
  fixture_post_capture_attempted_ = false;
  tt_.Clear();
  tt_prior_nodes_ = 0;
  restored_nodes_ = 0;
}

bool KomoringHeights::OutputTtDump(Position& pos) {
  if (tt_.PvIntegrityFailed()) {
    return false;
  }
  if (search_cores_.empty()) {
    return false;
  }
  const auto node_type = GuessNodeType(pos, option_.root_is_and_node_if_checked);
  Node n{pos, node_type};
  return search_cores_.front().OutputTtDump(n);
}

void KomoringHeights::SetFixtureHistory(const std::string& sfen, const std::vector<Move>& moves) {
  if (sfen.size() > 256 || moves.size() > diagnostic::FixtureHistory::kMaxMoves) {
    fixture_root_.history_sfen.clear();
    fixture_root_.history_moves.clear();
    return;
  }
  fixture_root_.history_sfen = sfen;
  fixture_root_.history_moves = moves;
}

void KomoringHeights::NewSearch(Position& pos,
                                EngineOutputInterface& output,
                                const NodeCounters& nodes,
                                std::atomic_bool& stop,
                                std::optional<std::uint64_t> node_limit,
                                PeriodicAlarm::Now now) {
  option_.node_limit = node_limit.value_or(configured_node_limit_);
  // go mate の応答は詰手順1本だけなので、MultiPV の設定を無視して1として扱う。
  option_.multi_pv = Search::Limits.mate != 0 ? 1 : configured_multi_pv_;
  fixture_root_.sfen = pos.sfen(pos.game_ply());
  fixture_root_.has_history = pos.state()->previous != nullptr;
  fixture_root_.history_valid = false;
  if (option_.diag.pv_capture_version == "5" && IsFixtureSfen(fixture_root_.history_sfen)) {
    auto history = std::make_unique<diagnostic::FixtureHistory>();
    fixture_root_.history_valid =
        history->Reconstruct(fixture_root_.history_sfen, fixture_root_.history_moves) && history->Matches(pos);
  }
  pre_pv_capture_attempted_ = false;
  pre_pv_capture_saved_ = false;
  fixture_terminal_ending_.clear();
  fixture_post_state_.reset();
  fixture_post_capture_attempted_ = false;
  root_pv_improvement_started_ = false;
  completed_stop_pv_.reset();
  pv_quality_ = {};
  completed_pv_node_end_.store(0, std::memory_order_relaxed);
  node_counters_ = nodes;
  const auto node_type = GuessNodeType(pos, option_.root_is_and_node_if_checked);
  fixture_root_.type = node_type;
  const auto root = MakeSearchRootNode(pos);
  Node& n = *root;
  tt_.NewSearch();

  monitor_.emplace(Span<std::atomic_uint64_t*>{node_counters_}, &stop, option_.pv_interval_ms,
                   detail::CalcSearchTimeLimit(Search::Limits), option_.node_limit, option_.threads, std::move(now));
  const MovePicker root_mp{n};
  root_moves_.NewSearch(ToSpan(root_mp));

  searched_moves_.clear();
  pv_failed_moves_.clear();
  pv_fallback_moves_.clear();
  pv_fast_moves_.clear();
  pv_settled_moves_.clear();
  proven_root_move_count_ = 0;
  best_child_result_.reset();
  longest_constructed_reply_.reset();
  best_move_ = ExtMove{MOVE_NONE, 0};
  pv_clock_ignored_ = false;
  root_move_filter_completed_ = false;
  pre_pv_proof_attempted_ = false;
  deferred_pre_pv_proof_nodes_.reset();
  yield_proof_searched_ = false;
  root_retsq_line_attempted_ = false;
  root_proof_plies_ = 0;
  root_retsq_floor_.reset();
  root_retsq_line_move_ = MOVE_NONE;
  root_bound_line_.reset();
  proof_searched_root_move_ = MOVE_NONE;

  coordinator_.emplace(option_.threads);
  coordinator_->SetConcurrentPhase(&monitor_->GetConcurrentPhase());
  search_cores_.clear();
  for (std::uint32_t i = 0; i < option_.threads; ++i) {
    search_cores_.emplace_back(*monitor_, tt_, root_moves_, static_cast<std::uint32_t>(i), i == 0,
                               option_.pv_construction_iteration, option_.enable_pv_redundant_interposition);
    search_cores_.back().SetPvOptions(option_);
    search_cores_.back().SetBusyTable(&coordinator_->GetBusyTable());
  }

  // reporter_ を構築するためにこのタイミングでroot nodeを展開しておく。Expansionは探索終了までずっと展開されたまま。
  {
    // 根の展開も詰みの本探索が使う。範囲の外で作ると、根の鍵の手が不成のときに公開されない。
    const search::EdgeCostScope edge_cost_scope;
    search_cores_[0].PushExpansion(n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
  }

  reporter_.emplace(output, *monitor_, tt_, search_cores_[0].GetTopExpansion(), option_, root_moves_,
                    ScoreMaker{option_.score_calculation, n.GetNodeType()}, &pv_failed_moves_);
  reporter_->SetRoot(pos.sfen(pos.game_ply()), node_type);
  monitor_->SetPvProgress([this, node_type] { reporter_->OutputNodeState(node_type); });
  for (auto& core : search_cores_) {
    core.SetReporter(&*reporter_);
  }

  reporter_->UpdateHashRate(tt_.CalculateHashRate());
}

std::unique_ptr<Node> KomoringHeights::MakeSearchRootNode(Position& pos) const {
  auto n = std::make_unique<Node>(pos, GuessNodeType(pos, option_.root_is_and_node_if_checked));
  if (option_.multi_pv > 1) {
    // 根の手の一覧と候補が食い違うと、sub thread が根を確定して main の探索を止め続ける。
    n->KeepRootMirrorMoves();
  }
  return n;
}

void KomoringHeights::Search(Position& pos, std::uint32_t thread_id) {
  const detail::CountDropsScope count_drops_scope{!option_.enable_pv_redundant_interposition};
  const auto n = MakeSearchRootNode(pos);
  if (thread_id == 0) {
    SearchMainThread(*n, thread_id);
  } else {
    SearchSubThread(*n, thread_id);
  }
}

// NewSearch() が member の optional を初期化してから呼び出す。局所 optional も直前の分岐で検証済みである。
// NOLINTBEGIN(bugprone-unchecked-optional-access)
void KomoringHeights::SearchMainThread(Node& n, std::uint32_t thread_id) {
  assert(thread_id == 0);
  const auto clear_pv_total_budget = Defer([this] { pv_total_budget_scope_.reset(); });

  do {
    while (!monitor_->ShouldStop(thread_id)) {
      const std::uint32_t num_legal = root_moves_.Size();
      const std::uint32_t max_win = std::min<std::uint32_t>(num_legal, option_.multi_pv);
      if ((proven_root_move_count_ >= max_win && !FindLongerUnsearchedReply(n, thread_id, MOVE_NONE)) ||
          searched_moves_.size() >= num_legal) {
        break;
      }
      if (!RunMultiPvIteration(n, thread_id)) {
        break;
      }
      if (option_.multi_pv > 1) {
        // 次の候補手の探索はgoの時間制限に従う。手順構築の時計無視と全体node上限は1候補手ごとに閉じる。
        RestorePvClock();
        pv_total_budget_scope_.reset();
      }
    }
    if (n.GetNodeType() == NodeType::kAndNode && Search::Limits.mate != 0 && option_.enable_final_pv_construction &&
        !ConfirmLongestReply(n, thread_id)) {
      reporter_->UserStream() << "warning: the mate sequence starting with " << best_move_.move
                              << " may not be the longest defense; discarding it";
      pv_failed_moves_.insert(best_move_.move);
    }
    // PvMode=Fast は証明後の短縮をしないので、根PVの改善も行わない。
    // fallback の手順は通常の構築が尽きた後に作ったものなので、同じ構築を重ねて改善しない。
    if (option_.multi_pv == 1 && option_.enable_final_pv_construction && option_.enable_pv_validation &&
        n.GetNodeType() == NodeType::kOrNode && best_child_result_ && best_child_result_->Pn() == 0 &&
        pv_failed_moves_.count(best_move_.move) == 0 && pv_fallback_moves_.count(best_move_.move) == 0) {
      if (!SkipsRootPvImprovement()) {
        ImproveRootPv(n, thread_id);
        if (RebuildFromShorterRootProof(n, thread_id)) {
          ImproveRootPv(n, thread_id);
        }
      }
      ShortenByReadback(n, thread_id);
    }
    AdoptRootBoundLine(n);
  } while (ExcludeUnverifiableBestMove(n, thread_id));
  FinalizeSearch(n);
  tt_prior_nodes_ += monitor_->NodeCount();
  restored_nodes_ = 0;
}

// AND 根の子の TT 手数は上界なので、構築で縮んだ手順より長い未構築の応手があれば、それも構築して比べる。
// 返却則で根を読み切った手順は、全応手を読んだ値なので比べない。
std::optional<std::pair<ExtMove, tt::SearchResult>> KomoringHeights::FindLongerUnsearchedReply(Node& n,
                                                                                               std::uint32_t thread_id,
                                                                                               Move preferred) {
  if (n.GetNodeType() != NodeType::kAndNode || !best_child_result_ || best_child_result_->Pn() != 0 ||
      root_retsq_line_move_ != MOVE_NONE) {
    return std::nullopt;
  }
  const MateLen best_len = best_child_result_->GetProvenData().len;
  const ExpansionView view = search_cores_[thread_id].GetTopExpansion().GetView();
  std::optional<std::pair<ExtMove, tt::SearchResult>> reply;
  for (std::uint32_t i = 0; i < view.Size(); ++i) {
    const Move move = view.GetMove(i);
    const tt::SearchResult result = view.GetResult(i);
    if (searched_moves_.count(move) == 0 && pv_failed_moves_.count(move) == 0 && result.Pn() == 0 &&
        best_len < result.GetProvenData().len && (!reply || move == preferred)) {
      reply.emplace(view.GetExtMove(i), result);
    }
  }
  return reply;
}

bool KomoringHeights::SkipsRootPvImprovement() const {
  return best_move_.move == proof_searched_root_move_ &&
         pv_quality_.exit == PvExitReasonName(PvExitReason::kIterationLimit);
}

namespace {
// ImproveRootPvの暫定表示で上書きする前の、根の手の表示内容。
struct ProgressSnapshot {
  std::uint32_t index;
  MovesFromRoot pv;
  std::optional<tt::SearchResult> result;

  ProgressSnapshot(std::uint32_t i, const RootMoveInfo& info) : index{i}, result{info.GetResult()} {
    for (const Move move : info.GetPV()) {
      pv.Push(move);
    }
  }

  void Restore(RootMoveInfo& info) const {
    if (result) {
      info.Freeze(ToView(pv), *result);
    } else {
      info.Reset(pv[0]);  // 未探索の手は初期状態へ戻す。
    }
  }
};

// 基準PVが最終検証を通らないと、終局時にPVを出せない。同手数の厳密な候補が最終検証を通るなら、
// 監査と一致しなくても置き換える（short1000 #482）。
bool ReplacesUnverifiedBaseline(Node& n, const std::vector<Move>& baseline, const MovesFromRoot& candidate) {
  return VerifyUsiMatePv(n, MovesFromRoot{baseline.begin(), baseline.end()}, [] { return true; }) ==
             diagnostic::FinalPvTerminal::kInvalid &&
         VerifyUsiMatePv(n, candidate, [] { return true; }) != diagnostic::FinalPvTerminal::kInvalid;
}
}  // namespace

std::optional<MovesFromRoot> KomoringHeights::ConstructFastPv(Node& n,
                                                              std::uint32_t thread_id,
                                                              MateLen len,
                                                              TimePoint* elapsed_ms) {
  const TimePoint start_time = monitor_->ElapsedMs();
  // 補修の探索と受けの差し替えは行わない。TTの証明が途切れていれば、通常の構築へ進む。
  auto suffix =
      ConstructFailSafePv(MakeStrictExpander(search_cores_[thread_id]), MakeLocalSearcher(search_cores_[thread_id]), n,
                          len, /*repair_nodes=*/0, /*audit_nodes=*/0);
  const bool valid =
      suffix && VerifyUsiMatePv(n, *suffix, [] { return true; }) != diagnostic::FinalPvTerminal::kInvalid;
  *elapsed_ms = monitor_->ElapsedMs() - start_time;
  reporter_->DiagStream() << "pv fast: constructed=" << suffix.has_value() << " valid=" << valid
                          << " len=" << (suffix ? suffix->size() + 1 : 0) << " expected_child=" << len
                          << " elapsed=" << *elapsed_ms;
  if (!valid) {
    return std::nullopt;
  }
  return suffix;
}

std::optional<tt::SearchResult> KomoringHeights::ShowConstructedPv(Node& n,
                                                                   Move move,
                                                                   RootMoveIndex root_index,
                                                                   const MovesFromRoot& candidate,
                                                                   MovesFromRoot& shown_pv) {
  if (candidate.empty() || candidate.size() + 1 >= kMaxDepthFromRoot || !ValidatePvSuffix(n, candidate, nullptr)) {
    return std::nullopt;
  }
  MovesFromRoot full;
  full.Push(move);
  for (const Move pv_move : candidate) {
    full.Push(pv_move);
  }
  if (!shown_pv.empty() && full.size() > shown_pv.size()) {
    return std::nullopt;
  }
  auto& info = root_moves_[root_index];
  const auto shown = tt::SearchResult::MakeProven(n.OrHand(), MateLen{full.size() - 1}, 0);
  // 固定して、構築中の探索が根の PV を探索中の経路で上書きしないようにする。
  info.Freeze(ToView(full), shown);
  shown_pv = full;
  return shown;
}

// 根の手の子の構築が総枠を使い切ると、根の PV の改善は TT にある別の根の手の短い詰みも読めない。
void KomoringHeights::PvConstructionFlow::ReserveForRootImprovement() {
  request.root_improvement_follows = true;
  root_improvement_reserve.emplace(PvWorkBudget::TotalLimit() / kRootImprovementTotalReserveDivisor);
}

void KomoringHeights::PreparePvConstruction(SearchCore& core,
                                            Node& n,
                                            PvConstructionFlow& flow,
                                            const PvValidator& accept_fail_safe,
                                            bool requested_repair_report) {
  const MateLen max_len = flow.request.max_len;
  if (IsPvFailSafeEnabled(option_)) {
    reporter_->TracePvEvent("fail_safe_start");
    flow.fail_safe_before_construction =
        ConstructFailSafePv(MakeStrictExpander(core), MakeLocalSearcher(core), n, max_len);
    if (flow.fail_safe_before_construction && !accept_fail_safe(*flow.fail_safe_before_construction)) {
      flow.fail_safe_before_construction.reset();
    }
    reporter_->TracePvEvent("fail_safe_end");
  }
  // TT の証明が循環していたり、子の証明が欠けていたりすると、ConstructPv の ResolveMate がその先で失敗する。
  // fallback の手順を作った後（fallback は循環を避けて手順を選ぶ）、ConstructPv の前に証明を検証して直す。
  if (IsPvProofCycleRepairEnabled(option_)) {
    const auto report = [this, requested_repair_report](const char* name, const ProofRepairStats& stats) {
      if (requested_repair_report) {
        reporter_->RequestedStream() << FormatProofRepairStats(name, stats);
      } else {
        reporter_->DiagStream() << FormatProofRepairStats(name, stats);
      }
    };
    auto& walker = flow.repair_walker.emplace(core, n, max_len);
    reporter_->TracePvEvent("proof_repair_start");
    flow.repair_walk_pv = walker.Walk();
    reporter_->TracePvEvent("proof_repair_end");
    report("pv proof repair", walker.Stats());
    if (flow.repair_walk_pv) {
      flow.request.repair_walk_pv = &*flow.repair_walk_pv;
      flow.request.rewalk_repair_pv = [report, &flow] {
        const auto pv = flow.repair_walker->Rewalk(*flow.repair_walk_pv);
        report("pv repair rewalk", flow.repair_walker->Stats());
        return pv;
      };
    }
  }
  flow.request.resolve_interposition_detours = true;
  // 初回の ResolveMate が完成手順を作れなければ、ConstructPv は fallback の手順を初期の完成 PV として改善する。
  flow.request.fallback_pv = flow.fail_safe_before_construction ? &*flow.fail_safe_before_construction : nullptr;
  flow.outputs.selected_unused = &flow.unused;
  flow.outputs.fallback_pv_seeded = &flow.fallback_pv_seeded;
  flow.outputs.repair_walk_pv_seeded = &flow.repair_walk_pv_seeded;
  flow.outputs.refinement_settled = &flow.refinement_settled;
}

std::optional<MovesFromRoot> KomoringHeights::ConstructPvInFlow(SearchCore& core, Node& n, PvConstructionFlow& flow) {
  return core.ConstructPv(n, flow.request, flow.outputs);
}

std::optional<MovesFromRoot> KomoringHeights::ConstructLastResortFailSafePv(SearchCore& core,
                                                                            Node& n,
                                                                            MateLen max_len,
                                                                            std::uint64_t* spent_nodes) {
  return ConstructFailSafePv(MakeStrictExpander(core), MakeLocalSearcher(core), n, max_len,
                             kFailSafeLastResortRepairNodes, kPvStageLimit, spent_nodes);
}

void KomoringHeights::ImproveRootPv(Node& n, std::uint32_t thread_id) {
  // 根の厳密探索の最短手順は、根の手を変えても縮まない。
  if (pv_quality_.exit == kRootRetSqLineExit || monitor_->ShouldStop(thread_id, true)) {
    return;
  }
  const SearchMonitor::PvPhaseScope pv_phase{*monitor_};
  const auto old_index = root_moves_.GetIndex(best_move_.move);
  if (!old_index) {
    return;
  }
  const auto old_size = root_moves_[*old_index].GetPV().size();
  // PoCは探索1 thread・PV直列でのみ検証済み。
  const bool length_first_active = option_.enable_pv_length_first && old_size <= kPvLengthFirstMaxPlies &&
                                   option_.threads == 1 && option_.multi_pv == 1;
  if (old_size <= 1 && !length_first_active) {
    return;
  }
  // 読みを切ると別の根の手の短い詰みを知れず、改善は総枠の中で届かないことがある。構築した手数より短い証明を
  // 探して TT に残し、改善に選ばせる。構築の前に探すと、縮めた根の手からの構築が長くなることがある。
  if (!option_.enable_root_retsq_line && option_.enable_improvement_proof_without_read && option_.threads == 1 &&
      old_size > 2 && !yield_proof_searched_) {
    SearchShorterRootProof(n, thread_id, search_cores_[thread_id].GetTopExpansion(),
                           MateLen{static_cast<std::uint16_t>(old_size - 1)},
                           std::min(monitor_->NodeCount() * kShorterProofNodeFactor, kReadOffImprovementProofMaxNodes),
                           detail::HalfwayToPvDeadline(*monitor_));
  }
  // 手順構築や最終検証に落ちた手は TT では詰みのままなので、改善した PV にも採らない。
  std::unordered_set<Move> rejected_moves{pv_failed_moves_};
  const auto view = search_cores_[thread_id].GetTopExpansion().GetView();
  for (std::uint32_t i = 0; i < view.Size(); ++i) {
    if (view.GetResult(i).Dn() == 0) {
      rejected_moves.insert(view.GetMove(i));
    }
  }
  const auto validator = [&n](const MovesFromRoot& pv) { return ValidatePvSuffix(n, pv, nullptr); };
  root_pv_improvement_started_ = true;
  if (const char* path = DiagnosticText(option_.diag.pv_capture)) {
    if (*path && option_.diag.pv_capture_version == "4" && !pre_pv_capture_attempted_) {
      pre_pv_capture_attempted_ = true;
      std::string message;
      const bool saved = diagnostic::PvFixture::Save(path, *this, n, MateLen{static_cast<std::uint32_t>(old_size)},
                                                     &message, diagnostic::PvFixture::kRootPreVersion);
      pre_pv_capture_saved_ = saved;
      reporter_->RequestedStream() << "pv root fixture " << (saved ? "saved " : "rejected ") << message;
    }
  }
  reporter_->DiagStream() << "root pv improvement start";
  reporter_->UserStream() << "searching for a shorter mate sequence";
  std::optional<MovesFromRoot> completed_root;
  // 上限停止は認証済みの手順しか返さないので、最初の構築の認証があっても改善の短い手順の認証を取る。
  const bool capture_stop_pv =
      Search::Limits.mate != 0 && option_.node_limit != std::numeric_limits<std::uint64_t>::max();
  MovesFromRoot audited_root_pv;
  std::shared_ptr<const PvLengthFirstReceipt> length_first;
  PvConstructionRequest request{MateLen{static_cast<std::uint32_t>(old_size)}, validator};
  // 暫定表示でrootの情報を上書きするため、基準PVはコピーを参照する。
  const std::vector<Move> root_baseline = root_moves_[*old_index].GetPV();
  request.root_baseline = &root_baseline;
  request.completed_pv_work_cap = PvWorkCapEnabled(option_);
  request.shared_completed_node_end = &completed_pv_node_end_;
  // 短い問題では、2回目の構築が同じ根の手のまま手数を縮めることが多いので、長い手順に限る(#1421)。
  if (old_size >= kSettledRootMoveMinPlies && pv_settled_moves_.count(best_move_.move) != 0) {
    request.settled_root_move = best_move_.move;
  }
  // 反復ごとの有効な短縮PVを根の手の暫定表示へ反映する。根は固定済みなのでFreezeで上書きし、不採用なら戻す。
  std::vector<ProgressSnapshot> progress_snapshots;
  std::size_t progress_size = old_size;
  const auto restore_progress = Defer{[&] {
    for (const auto& snapshot : progress_snapshots) {
      snapshot.Restore(root_moves_[snapshot.index]);
    }
  }};
  request.on_progress = [&](const MovesFromRoot& candidate) {
    if (candidate.empty() || candidate.size() >= progress_size || candidate.size() + 1 >= kMaxDepthFromRoot ||
        !validator(candidate)) {
      return;
    }
    const auto index = root_moves_.GetIndex(candidate[0]);
    if (!index || rejected_moves.count(candidate[0]) != 0) {
      return;
    }
    auto& info = root_moves_[*index];
    const auto prior = info.GetResult();
    if (prior && prior->Dn() == 0) {
      return;
    }
    const bool saved = std::any_of(progress_snapshots.begin(), progress_snapshots.end(),
                                   [&](const ProgressSnapshot& snapshot) { return snapshot.index == *index; });
    if (!saved) {
      progress_snapshots.emplace_back(static_cast<std::uint32_t>(*index), info);
    }
    info.Freeze(ToView(candidate), tt::SearchResult::MakeProven(n.OrHand(), MateLen{candidate.size() - 1}, 0));
    progress_size = candidate.size();
    reporter_->OutputNodeState(n.GetNodeType());
  };
  PvConstructionOutputs outputs;
  outputs.audited_root_pv = &audited_root_pv;
  outputs.completed_on_stop = capture_stop_pv ? &completed_root : nullptr;
  outputs.length_first = length_first_active ? &length_first : nullptr;
  // 直前のConstructPvが到達した修復上限は、この2回目のConstructPvの結果で消さない。
  const auto prior_budget_hit = search_cores_[thread_id].LastPvQuality().repair_budget_hit;
  const auto candidate = search_cores_[thread_id].ConstructPv(n, request, outputs);
  if (completed_root && (!completed_stop_pv_ || completed_root->size() < completed_stop_pv_->size())) {
    completed_stop_pv_ = std::move(completed_root);
  }
  pv_quality_ = search_cores_[thread_id].LastPvQuality();
  if (pv_quality_.repair_budget_hit == "none") {
    pv_quality_.repair_budget_hit = prior_budget_hit;
  }
  const bool valid_candidate =
      candidate && !candidate->empty() && candidate->size() <= old_size && validator(*candidate);
  if (!valid_candidate) {
    return;
  }
  const bool strict_candidate = IsStrictPvTerminal(n, *candidate);
  const bool length_first_valid = length_first && strict_candidate &&
                                  length_first->Matches(n, root_moves_[*old_index].GetPV()) &&
                                  length_first->Moves().size() == candidate->size() &&
                                  std::equal(candidate->begin(), candidate->end(), length_first->Moves().begin());
  if (length_first && !length_first_valid) {
    return;
  }
  const bool audit_allows =
      RootPvAuditAllows(*candidate, old_size, strict_candidate, length_first_valid, audited_root_pv);
  const bool replaces_baseline = !audit_allows && strict_candidate && candidate->size() == old_size &&
                                 ReplacesUnverifiedBaseline(n, root_baseline, *candidate);
  if (!audit_allows && !replaces_baseline) {
    return;
  }
  // 検証済みの手順で終えた構築の候補は、止まっても採る。ここまでは盤上の検査だけで済む。捨てると改善の短い手順を失う。
  if (pv_quality_.exit != "stop_with_validated" && monitor_->ShouldStop(thread_id, true)) {
    return;
  }
  const Move move = (*candidate)[0];
  const auto index = root_moves_.GetIndex(move);
  if (!index || rejected_moves.count(move) != 0) {
    return;
  }
  const auto prior = root_moves_[*index].GetResult();
  if (prior && prior->Dn() == 0) {
    return;
  }
  const auto move_scope = n.DoMoveScoped<kSkipRepetitionJudge>(move);
  const auto result = tt_.Retrieve<LookupMode::kExactLen>(n).result;
  if (result.Dn() == 0 || (result.Pn() != 0 && !length_first_valid)) {
    return;
  }
  const auto improved =
      length_first_valid ? tt::SearchResult::MakeProven(length_first->ChildHand(), MateLen{candidate->size() - 1},
                                                        length_first->Unused())
      : strict_candidate
          ? tt::SearchResult::MakeProven(result.GetProvenData().proof_hand, MateLen{candidate->size() - 1}, 0)
          : result;
  root_moves_[*index].Freeze(ToView(*candidate), improved);
  // 採用結果で上書き済みの手は巻き戻さない。
  progress_snapshots.erase(std::remove_if(progress_snapshots.begin(), progress_snapshots.end(),
                                          [&](const ProgressSnapshot& snapshot) { return snapshot.index == *index; }),
                           progress_snapshots.end());
  best_move_ = ExtMove{move, 0};
  best_child_result_ = improved;
  reporter_->SetBestResult(improved, false, move);
  fixture_post_state_.reset();
}

void KomoringHeights::AdaptConstructionToProof(int proof_plies) {
  // TT は go をまたいで残る。前の探索の証明を読むだけの探索を軽いとみなすと、重い証明の構築中の読みを減らしてしまう。
  const RootProofSize proof{proof_plies, tt_prior_nodes_ + monitor_->NodeCount()};
  root_proof_plies_ = proof_plies;
  const auto read_divisor = ConstructionReadDivisor(proof);
  const bool use_length_bounds = UsesLengthBounds(proof.plies);
  search_cores_.front().SetConstructionReadDivisor(read_divisor);
  search_cores_.front().SetUseLengthBounds(use_length_bounds);
  reporter_->DiagStream() << "root proof: plies=" << proof.plies << " nodes=" << proof.nodes
                          << " read_divisor=" << read_divisor << " length_bounds=" << use_length_bounds;
}

bool KomoringHeights::RunMultiPvIteration(Node& n, std::uint32_t thread_id) {
  LocalExpansion& local_expansion = search_cores_[thread_id].GetTopExpansion();
  const SearchRequest request{searched_moves_};
  const auto root_result = coordinator_->DispatchAll(n, search_cores_[thread_id], request);
  if (root_result.Pn() == 0) {
    // 全 worker の合流後に観測した証明時刻。最初の worker が証明した時刻とは区別する。
    reporter_->TracePvEvent("proof_observed");
    AdaptConstructionToProof(static_cast<int>(root_result.GetProvenData().len.Len()));
  }
  // 停止時でも root が証明済みなら、証明として扱って後続の PV 処理へ進む。
  if (root_result.Pn() != 0 && monitor_->ShouldStop(thread_id)) {
    return false;
  }
  // worker が根を確定しても main の根は未公開の後続手を merge しないので未確定で戻りうる。
  // この状態で子を選ぶと AND 根では何も選べず、結果なしで終わる。
  if (!root_result.IsFinal()) {
    return true;
  }

  // 防御側rootは一つの子の証明では足りないため、root全体の全応手を認証する。
  if (n.GetNodeType() == NodeType::kAndNode && root_result.Pn() == 0 && Search::Limits.mate != 0 &&
      option_.multi_pv == 1 && option_.node_limit != std::numeric_limits<std::uint64_t>::max() && !completed_stop_pv_ &&
      n.HasReceiptSupportedHistory() && !n.RepetitionStartOrInferior()) {
    PvProofCertificateReadStatus status;
    PvProofCertificateReadDiagnostics diagnostics;
    const auto consume = [&] { return !monitor_->ShouldStop(thread_id, true); };
    const auto proof = ReadCurrentTtPvProofCertificate(n, tt_, root_result.SearchedLen(), consume, status, diagnostics,
                                                       kPvProofCertificateNodeLimit);
    if (proof && HasCompletedPvProofRootContract(n, *proof, root_result.SearchedLen(), std::nullopt,
                                                 kPvProofCertificateNodeLimit)) {
      MovesFromRoot pv;
      for (auto witness = proof->resolution.witness; witness; witness = witness->Next()) {
        pv.Push(witness->GetMove());
      }
      if (IsStrictValidPv(n, pv) && consume()) {
        completed_stop_pv_ = pv;
      }
    }
    reporter_->DiagStream() << "root stop certificate completed=" << completed_stop_pv_.has_value()
                            << " reason=" << status.reason << " stop_reason=" << monitor_->StopReason()
                            << " elapsed=" << monitor_->ElapsedMs();
    if (monitor_->ShouldStop(thread_id, true)) {
      return false;
    }
  }

  // 玉方の根は応手の絞り込みと応手ごとの構築が重いので、その前に返却則で読み切れるかを試す。
  if (n.GetNodeType() == NodeType::kAndNode && root_result.Pn() == 0 && !root_retsq_line_attempted_ &&
      option_.multi_pv == 1 && option_.enable_final_pv_construction && option_.enable_pv_validation) {
    root_retsq_line_attempted_ = true;
    const int proof_len = static_cast<int>(root_result.GetProvenData().len.Len());
    const auto deadline = detail::HalfwayToPvDeadline(*monitor_);
    std::optional<detail::RootDfpnRead> dfpn;
    if (AdoptRootRetSqLine(n, thread_id, proof_len, deadline, dfpn) ||
        (dfpn && AdoptRootRetSqLine(n, thread_id, proof_len, deadline, dfpn))) {
      return true;
    }
  }

  // 絞り込みは根からの手順構築を伴うので、構築しない設定では行わない。
  if (!root_move_filter_completed_ && option_.enable_pv_redundant_interposition &&
      option_.enable_final_pv_construction && !IsPvFastPathEnabled(option_) && n.GetNodeType() == NodeType::kAndNode) {
    IgnorePvClock();
    reporter_->TracePvEvent("root_filter_start");
    const bool filter_completed = search_cores_[thread_id].FilterRootRedundantInterpositions(n);
    reporter_->TracePvEvent("root_filter_end");
    if (!filter_completed) {
      return ShouldContinueMateSearch(thread_id);
    }
    root_move_filter_completed_ = true;
    if (root_moves_.Size() == 0) {
      return false;
    }
  }

  ExtMove selected_move{MOVE_NONE, 0};
  tt::SearchResult selected_result{};
  const ExpansionView view = local_expansion.GetView();
  for (std::uint32_t i = 0; i < view.Size(); ++i) {
    const Move move = view.GetMove(i);
    const tt::SearchResult child_result = view.GetResult(i);
    if (!child_result.IsFinal() || searched_moves_.count(move) > 0 || pv_failed_moves_.count(move) > 0) {
      continue;
    }
    selected_move = view.GetExtMove(i);
    selected_result = child_result;
    break;
  }

  const auto selected_len = [&selected_result] {
    return static_cast<int>(selected_result.GetProvenData().len.Len()) + 1;
  };
  std::optional<detail::RootDfpnRead> dfpn;
  auto deadline = detail::HalfwayToPvDeadline(*monitor_);
  if (selected_move.move != MOVE_NONE && selected_result.Pn() == 0 && !root_retsq_line_attempted_ &&
      n.GetNodeType() == NodeType::kOrNode && option_.enable_final_pv_construction && option_.enable_pv_validation &&
      searched_moves_.empty()) {
    root_retsq_line_attempted_ = true;
    if (AdoptRootRetSqLine(n, thread_id, selected_len(), deadline, dfpn)) {
      return true;
    }
  }
  if (selected_move.move != MOVE_NONE && selected_result.Pn() == 0 && !pre_pv_proof_attempted_ &&
      n.GetNodeType() == NodeType::kOrNode && (option_.threads == 1 || dfpn) && option_.multi_pv == 1 &&
      option_.enable_final_pv_construction && option_.enable_pv_validation && searched_moves_.empty()) {
    const MateLen initial_len = selected_result.GetProvenData().len;
    const std::uint32_t factor = option_.pre_pv_proof_factor;
    // 難問では読みが小さな予算で必ず尽き、この探索が全体の約半分を使う。縮めても縮めなくても構築は同じ手数に
    // 届いた(#1623)。総枠で止まった後の構築し直しも行わない。
    if (root_retsq_floor_ && factor == 0 && selected_len() >= kLongProofMinPlies) {
      pre_pv_proof_attempted_ = true;
      reporter_->DiagStream() << "pre pv proof: skipped long first proof from=" << initial_len
                              << " floor=" << *root_retsq_floor_;
    } else if (!root_retsq_floor_ && factor == 0) {
      deferred_pre_pv_proof_nodes_ = monitor_->NodeCount();
    } else {
      pre_pv_proof_attempted_ = true;
      const std::uint64_t budget = root_retsq_floor_ ? kPrePvProofNodes : monitor_->NodeCount() * factor;
      // 1 回目の読みは期限まで続くことがある。この探索が動けるように、残りの時間から期限を決め直す。
      deadline = detail::HalfwayToPvDeadline(*monitor_);
      if (const auto shorter = SearchShorterRootProof(n, thread_id, local_expansion, initial_len, budget, deadline)) {
        selected_move = shorter->first;
        selected_result = shorter->second;
        search_cores_[thread_id].MarkPrePvProofShortened();
      }
      // 読みを切った根の探索は予算が小さく、期限で切れた探索は探し終えていない。
      if (root_retsq_floor_ && monitor_->Now() < deadline) {
        proof_searched_root_move_ = selected_move.move;
      }
    }
  }
  if (dfpn && AdoptRootRetSqLine(n, thread_id, selected_len(), deadline, dfpn)) {
    return true;
  }

  if (selected_move.move != MOVE_NONE) {
    HandleFinalizedChild(n, selected_move, selected_result, local_expansion, thread_id);
    return true;
  }
  return ShouldContinueMateSearch(thread_id);
}

// PV 確定後の状態遷移を順序どおりに保持する。
// p99 しきい値導入時点で超過している既存関数 (lines=272, statements=219, nest=6, 複雑度=154)。分割は行わない。
// NOLINTNEXTLINE(readability-function-size,readability-function-cognitive-complexity)
void KomoringHeights::HandleFinalizedChild(Node& n,
                                           ExtMove ext_move,
                                           tt::SearchResult child_result,
                                           LocalExpansion& local_expansion,
                                           std::uint32_t thread_id,
                                           bool reply_has_no_shorter_mate) {
  const Move move = ext_move.move;
  {
    std::ostringstream os;
    os << "finalized root_move=" << move << " result=" << child_result;
    SetCrashLogPv(os.str());
  }
  const auto root_index = root_moves_.GetIndex(move);
  if (!root_index) {
    searched_moves_.insert(move);
    return;
  }
  const NodeType root_node_type = n.GetNodeType();
  const Hand root_or_hand = n.OrHand();
  const auto root_retsq_line_quality = pv_quality_;
  // 利用者向けの証明駒表示用に、指し手を指す前の局面で取った駒を控えておく。
  const PieceType captured_piece = raw_type_of(n.Pos().piece_on(to_sq(move)));
  const PieceType best_captured_piece = best_child_result_ ? CapturedPieceType(n, best_move_.move) : NO_PIECE_TYPE;
  const MoveResultComparer root_comparer{root_or_hand, root_node_type};
  // 手順構築中の暫定評価値は、既存の最善手や直前の暫定値より厳密に良い詰み手数へ進んだときだけ更新する。
  std::optional<tt::SearchResult> provisional_best = best_child_result_;
  const auto is_strictly_better_mate = [root_node_type](const tt::SearchResult& lhs, const tt::SearchResult& rhs) {
    if (lhs.Pn() != 0) {
      return false;
    }
    if (rhs.Pn() != 0) {
      return root_node_type == NodeType::kOrNode;
    }
    const auto lhs_len = lhs.GetProvenData().len;
    const auto rhs_len = rhs.GetProvenData().len;
    return root_node_type == NodeType::kOrNode ? lhs_len < rhs_len : lhs_len > rhs_len;
  };
  const auto update_provisional_score = [&](const tt::SearchResult& result) {
    if (result.Pn() != 0) {
      return;
    }
    if (provisional_best && !is_strictly_better_mate(result, *provisional_best)) {
      return;
    }
    provisional_best = result;
    reporter_->SetBestResult(result, true, move);
  };
  // 返却則の読みの手順は根の全ての手を返却則で読んだ最短である。同手数の構築の手順は返却則では長いことがあるので、
  // 厳密に短いときだけ置き換える。
  const auto keeps_root_retsq_line = [&](const tt::SearchResult& result) {
    if (!best_child_result_ || best_move_.move != root_retsq_line_move_) {
      return false;
    }
    return result.Pn() != 0 || !(result.GetProvenData().len < best_child_result_->GetProvenData().len);
  };
  const auto update_best_score = [&](const tt::SearchResult& result, bool score_is_bound) {
    if (keeps_root_retsq_line(result)) {
      return;
    }
    if (!best_child_result_ || root_comparer(MoveResult{result, ext_move, captured_piece},
                                             MoveResult{*best_child_result_, best_move_, best_captured_piece})) {
      reporter_->SetBestResult(result, score_is_bound, move);
    }
  };
  if (child_result.Pn() == 0) {
    // PVを詰める前に、この候補自身の証明済み手数を表示へ渡す。
    root_moves_[*root_index].UpdateResult(child_result);
    update_provisional_score(child_result);
    reporter_->OutputNodeState(n);
  }
  const bool can_certify_root_move = n.GetNodeType() == NodeType::kOrNode && n.HasReceiptSupportedHistory() &&
                                     !n.RepetitionStartOrInferior() && !n.RepetitionStartOrInferiorAfter(move);
  const bool root_improvement_follows =
      option_.multi_pv == 1 && n.GetNodeType() == NodeType::kOrNode && option_.enable_pv_validation;
  MovesFromRoot pv_moves;
  pv_moves.Push(move);
  {
    const auto move_scope = n.DoMoveScoped<kSkipRepetitionJudge>(move);

    if (child_result.Pn() == 0) {
      reporter_->TracePvEvent("pv_candidate_start");
      TimePoint fast_pv_ms = 0;
      if (!option_.enable_final_pv_construction) {
        ++proven_root_move_count_;
        reporter_->DiagStream() << "pv construction skipped: root_move=" << move
                                << " expected_child=" << child_result.GetProvenData().len
                                << " nodes=" << monitor_->NodeCount();
      } else if (auto fast_suffix = IsPvFastPathEnabled(option_)
                                        ? ConstructFastPv(n, thread_id, child_result.GetProvenData().len, &fast_pv_ms)
                                        : std::nullopt) {
        for (const Move pv_move : *fast_suffix) {
          pv_moves.Push(pv_move);
        }
        pv_fallback_moves_.insert(move);
        pv_fast_moves_.insert(move);
        ++proven_root_move_count_;
        child_result = tt::SearchResult::MakeProven(n.OrHand(), MateLen{pv_moves.size() - 1}, 0);
        update_best_score(child_result, false);
        reporter_->UserStream() << "constructed the mate sequence starting with " << move << ": " << pv_moves.size()
                                << " plies in " << fast_pv_ms << " ms (fast)";
      } else if (auto retsq_suffix = root_node_type == NodeType::kAndNode && !reply_has_no_shorter_mate
                                         ? ReadShorterReplyRetSqLine(n, thread_id, child_result.GetProvenData().len,
                                                                     &reply_has_no_shorter_mate)
                                         : std::nullopt) {
        for (const Move pv_move : *retsq_suffix) {
          pv_moves.Push(pv_move);
        }
        ++proven_root_move_count_;
        child_result = tt::SearchResult::MakeProven(n.OrHand(), MateLen{pv_moves.size() - 1}, 0);
        update_best_score(child_result, false);
        reporter_->UserStream() << "constructed the mate sequence starting with " << move << ": " << pv_moves.size()
                                << " plies from the exact shortest-mate search";
      } else {
        // 手順構築(修復・短縮・ConstructPv・fallback)の間は、手順上の証明を追い出さないようにする。
        tt_.SetKeepProven(true);
        const auto restore_keep_proven = Defer{[this] { tt_.SetKeepProven(false); }};
        const SearchMonitor::PvPhaseScope pv_phase{*monitor_};
        // 短い証明の修復探索も go の時間では打ち切らない。手数が時間と機械の速さで変わらないようにする。
        // 短い証明の修復探索も go の時間では打ち切らない。手数が時間と機械の速さで変わらないようにする。
        IgnorePvClock();
        const MateLen original_len = child_result.GetProvenData().len;
        if (option_.threads > 1 && original_len <= kSingleThreadPvRepairMaxLen) {
          const ScopedExpansion repair_scope{search_cores_[thread_id], n, VisitState::kRevisited, MateLen::MaxLen(),
                                             ExactLenTag{}};
          reporter_->TracePvEvent("repair_start");
          reporter_->DiagStream() << "pv construction repair search: clock_ignored=" << pv_clock_ignored_;
          const tt::SearchResult repaired_result = search_cores_[thread_id].IterativeDeepeningSearch(n, {});
          reporter_->TracePvEvent("repair_end");
          if (repaired_result.Pn() == 0 && repaired_result.GetProvenData().len <= child_result.GetProvenData().len) {
            if (repaired_result.GetProvenData().len < child_result.GetProvenData().len) {
              reporter_->DiagStream() << "pv construction repair search: from=" << child_result.GetProvenData().len
                                      << " to=" << repaired_result.GetProvenData().len;
            }
            child_result = repaired_result;
            root_moves_[*root_index].UpdateResult(child_result);
            update_provisional_score(child_result);
          }
        }
        const tt::SearchResult tightened_result = search_cores_[thread_id].TightenProvenResult(n, child_result);
        if (tightened_result.Pn() == 0 && tightened_result.GetProvenData().len < child_result.GetProvenData().len) {
          child_result = tightened_result;
          root_moves_[*root_index].UpdateResult(child_result);
          update_provisional_score(child_result);
        }
        MateLen max_len = child_result.GetProvenData().len;
        reporter_->UpdateHashRate(tt_.CalculateHashRate());
        {
          std::ostringstream os;
          os << "constructing root_move=" << move << " expected_child=" << max_len;
          SetCrashLogPv(os.str());
        }
        if (!pv_total_budget_scope_) {
          pv_total_budget_scope_.emplace(search_cores_[thread_id].TotalPvNodes(),
                                         search_cores_[thread_id].PvTotalNodeLimit());
        }
        const TimePoint pv_construction_start_time = monitor_->ElapsedMs();
        const std::uint64_t pv_construction_start_nodes = monitor_->NodeCount();
        {
          // 証明駒: 詰みの証明に必要な持駒（この手を指す前の局面での駒）。
          const Hand proof_hand = BeforeHand(move, captured_piece, child_result.GetProvenData().proof_hand);
          reporter_->UserStream() << "constructing the mate sequence starting with " << move << " (proven within "
                                  << max_len.Len() + 1
                                  << " plies; pieces in hand required for the mate: " << ProofHandToString(proof_hand)
                                  << ")";
        }
        reporter_->DiagStream() << "pv construction start: expected_child=" << max_len
                                << " elapsed=" << pv_construction_start_time
                                << " nodes=" << pv_construction_start_nodes;
        std::optional<MovesFromRoot> suffix;
        MovesFromRoot progress_pv;
        bool pv_constructed = false;
        const auto validate_reporting = [&](const MovesFromRoot& candidate, const char* rejected) {
          std::string error;
          const bool valid = ValidatePvSuffix(n, candidate, &error);
          if (!valid) {
            reporter_->DiagStream() << rejected << ": root_move=" << move << " reason=" << error
                                    << " raw_len=" << candidate.size() + 1;
          }
          return valid;
        };
        const auto validate_pv_candidate = [&](const MovesFromRoot& candidate) {
          return validate_reporting(candidate, "pv construction candidate rejected");
        };
        reporter_->TracePvEvent("resolve_mate_start");
        const char* fixture_path = DiagnosticText(option_.diag.pv_capture);
        bool fixture_saved = false;
        const auto* version_text = DiagnosticText(option_.diag.pv_capture_version);
        const auto capture_version = !version_text || std::string{version_text} == "1" ? diagnostic::PvFixture::kVersion
                                     : std::string{version_text} == "3" ? diagnostic::PvFixture::kWidePreVersion
                                     : std::string{version_text} == "5" ? diagnostic::PvFixture::kHistoryVersion
                                                                        : 0U;
        if (fixture_path && *fixture_path && (!version_text || std::string{version_text} != "4") &&
            !pre_pv_capture_attempted_) {
          pre_pv_capture_attempted_ = true;
          std::string message;
          const auto capture_start = diagnostic::PvFixture::NowMs();
          fixture_saved = diagnostic::PvFixture::Save(fixture_path, *this, n, max_len, &message, capture_version);
          pre_pv_capture_saved_ = fixture_saved;
          reporter_->RequestedStream() << "pv fixture " << (fixture_saved ? "saved " : "rejected ") << message
                                       << " io_ms=" << diagnostic::PvFixture::NowMs() - capture_start;
        }
        fixture_post_state_ = PostPvCaptureState{
            move, max_len, static_cast<std::uint64_t>(std::max<TimePoint>(0, monitor_->ElapsedMs())), 0, 0, {}, {}};
        std::optional<MovesFromRoot> completed_suffix;
        const bool capture_stop_pv = Search::Limits.mate != 0 && option_.multi_pv == 1 &&
                                     option_.node_limit != std::numeric_limits<std::uint64_t>::max() &&
                                     can_certify_root_move;
        PvConstructionFlow flow{max_len, validate_pv_candidate};
        flow.request.final_restoring_loop_display =
            Search::Limits.mate != 0 && option_.node_limit == std::numeric_limits<std::uint64_t>::max();
        flow.request.completed_pv_work_cap = PvWorkCapEnabled(option_);
        flow.request.shared_completed_node_end = &completed_pv_node_end_;
        if (root_improvement_follows) {
          flow.ReserveForRootImprovement();
        }
        if (root_node_type == NodeType::kAndNode && longest_constructed_reply_ && best_child_result_) {
          // 玉方の根は手数、次に持駒で応手を選ぶ。根の最長と同じ手数で選ばれない応手は、そこまで縮めれば足りる。
          // 選ばれる応手も、返却則で短い詰みが無いと読み切れていれば、その手数で改善の目標に届けば足りる。
          const MateLen longest = *longest_constructed_reply_;
          const auto tied = tt::SearchResult::MakeProven(n.OrHand(), longest, 0);
          const bool tied_is_selected = root_comparer(MoveResult{tied, ext_move, captured_piece},
                                                      MoveResult{*best_child_result_, best_move_, best_captured_piece});
          const bool shorten_below_longest = tied_is_selected && !reply_has_no_shorter_mate;
          const int enough_len = static_cast<int>(longest.Len()) - (shorten_below_longest ? 2 : 0);
          flow.request.enough_len = static_cast<std::size_t>(std::max(enough_len, 0));
          flow.request.enough_len_needs_goal = tied_is_selected && !shorten_below_longest;
        }
        bool yielded = false;
        if (!option_.enable_root_retsq_line && option_.enable_improvement_proof_without_read && option_.threads == 1 &&
            root_improvement_follows && searched_moves_.empty()) {
          flow.request.yield_node_end = pv_construction_start_nodes + kReadOffConstructionYieldNodes;
          flow.outputs.yielded = &yielded;
        }
        // 反復ごとに採用された有効なPVを、この根の手だけの暫定表示へ反映する。確定済みの他行は変えない。
        flow.request.on_progress = [&](const MovesFromRoot& candidate) {
          if (const auto shown = ShowConstructedPv(n, move, *root_index, candidate, progress_pv)) {
            update_provisional_score(*shown);
            reporter_->OutputNodeState(root_node_type);
          }
        };
        flow.outputs.completed_on_stop = capture_stop_pv ? &completed_suffix : nullptr;
        PreparePvConstruction(
            search_cores_[thread_id], n, flow,
            [&n](const MovesFromRoot& pv) {
              return VerifyUsiMatePv(n, pv, [] { return true; }) != diagnostic::FinalPvTerminal::kInvalid;
            },
            false);
        suffix = ConstructPvInFlow(search_cores_[thread_id], n, flow);
        if (yielded) {
          // 短い証明が無くても構築をやり直さない。やり直すと総枠を使い切り、改善が縮められない(v6 unsound 3733)。
          // この手の子の短縮も根の PV の改善へ任せる。
          flow.request.yield_node_end = 0;
          flow.refinement_settled = false;
          if (suffix) {
            SearchShorterRootProofOnYield(n, move, thread_id, local_expansion, MateLen{suffix->size()});
          } else {
            suffix = ConstructPvInFlow(search_cores_[thread_id], n, flow);
          }
        }
        if (completed_suffix) {
          completed_stop_pv_.emplace();
          completed_stop_pv_->Push(move);
          for (const Move pv_move : *completed_suffix) {
            completed_stop_pv_->Push(pv_move);
          }
        }
        reporter_->TracePvEvent("resolve_mate_end");
        if (fixture_saved) {
          std::string fixture_validation_error;
          const bool fixture_valid =
              suffix && ValidatePvSuffix(n, *suffix, &fixture_validation_error) &&
              (capture_version != diagnostic::PvFixture::kHistoryVersion || diagnostic::HistorySafePv(n, *suffix));
          const bool fixture_strict = suffix && fixture_valid && IsStrictPvTerminal(n, *suffix);
          reporter_->RequestedStream() << FormatFixtureResult(
              *this, n, suffix, flow.unused, fixture_valid, fixture_strict,
              suffix ? PvOriginName(flow.fallback_pv_seeded, flow.repair_walk_pv_seeded) : "none",
              diagnostic::PvFixture::MaxBytes(capture_version), {}, nullptr,
              capture_version == diagnostic::PvFixture::kHistoryVersion);
        }
        pv_constructed =
            suffix && (!option_.enable_pv_validation || validate_reporting(*suffix, "pv validation failed"));
        if (!pv_constructed && option_.threads > 1 && max_len <= kSingleThreadPvRepairMaxLen) {
          const ScopedExpansion repair_scope{search_cores_[thread_id], n, VisitState::kRevisited, MateLen::MaxLen(),
                                             ExactLenTag{}};
          reporter_->TracePvEvent("repair_start");
          reporter_->DiagStream() << "pv construction repair search: clock_ignored=" << pv_clock_ignored_;
          const tt::SearchResult repaired_result = search_cores_[thread_id].IterativeDeepeningSearch(n, {});
          reporter_->TracePvEvent("repair_end");
          if (repaired_result.Pn() == 0 && repaired_result.GetProvenData().len < max_len) {
            reporter_->DiagStream() << "pv construction retry repair search: from=" << max_len
                                    << " to=" << repaired_result.GetProvenData().len;
            max_len = repaired_result.GetProvenData().len;
            reporter_->TracePvEvent("resolve_mate_start");
            flow.request.max_len = max_len;
            flow.outputs.completed_on_stop = nullptr;
            suffix = ConstructPvInFlow(search_cores_[thread_id], n, flow);
            reporter_->TracePvEvent("resolve_mate_end");
            pv_constructed =
                suffix && (!option_.enable_pv_validation || validate_reporting(*suffix, "pv validation failed"));
          }
        }
        if (pv_constructed && flow.refinement_settled) {
          pv_settled_moves_.insert(move);
        } else {
          pv_settled_moves_.erase(move);
        }
        if (pv_constructed) {
          for (const Move pv_move : *suffix) {
            pv_moves.Push(pv_move);
          }
          // 根のPV改善が走らない場合(複数threadの1手詰めなど)でも、構築の品質を報告に残す。
          // 改善が走った場合はImproveRootPvが上書きする。
          pv_quality_ = search_cores_[thread_id].LastPvQuality();
        }
        {
          auto result_stream = reporter_->DiagStream();
          result_stream << "pv construction result: success=" << pv_constructed << " len=" << pv_moves.size()
                        << " expected_child=" << max_len;
          if (pv_constructed) {
            result_stream << " pv_num_not_used=" << static_cast<unsigned>(flow.unused);
          }
          result_stream << " pv_elapsed=" << monitor_->ElapsedMs() - pv_construction_start_time
                        << " pv_nodes=" << monitor_->NodeCount() - pv_construction_start_nodes
                        << " elapsed=" << monitor_->ElapsedMs() << " nodes=" << monitor_->NodeCount();
        }
        bool fail_safe_used = false;
        if (pv_constructed && flow.ReturnedFallbackSeed(*suffix)) {
          // 改善段で縮まらず、fallback の手順がそのまま返った。玉方が最長の応手を選んだ保証のない手順なので、
          // 通常の fallback と同じく `fail_safe` として扱う(TT へ保存せず、根の PV 改善もしない)。
          reporter_->DiagStream() << "pv fail-safe fallback: root_move=" << move << " constructed=1 valid=1"
                                  << " len=" << pv_moves.size() << " expected_child=" << max_len << " source=seed";
          fail_safe_used = true;
          pv_fallback_moves_.insert(move);
        }
        if (!pv_constructed && IsPvFailSafeAfterConstructionEnabled(option_)) {
          // この後の fallback の手と失敗した手は根の PV を改善しないので、取り置いた分も fallback に使う。
          flow.root_improvement_reserve.reset();
          const bool before_construction = flow.fail_safe_before_construction.has_value();
          auto fail_safe = std::move(flow.fail_safe_before_construction);
          bool fail_safe_valid = before_construction;
          std::uint64_t fail_safe_spent_nodes = 0;
          if (!before_construction) {
            reporter_->TracePvEvent("fail_safe_start");
            fail_safe = ConstructLastResortFailSafePv(search_cores_[thread_id], n, max_len, &fail_safe_spent_nodes);
            fail_safe_valid = fail_safe && VerifyUsiMatePv(n, *fail_safe, [] { return true; }) !=
                                               diagnostic::FinalPvTerminal::kInvalid;
            reporter_->TracePvEvent("fail_safe_end");
          }
          reporter_->DiagStream() << "pv fail-safe fallback: root_move=" << move
                                  << " constructed=" << fail_safe.has_value() << " valid=" << fail_safe_valid
                                  << " len=" << (fail_safe ? fail_safe->size() + 1 : 0) << " expected_child=" << max_len
                                  << " source=" << (before_construction ? "before_construction" : "after_construction")
                                  << " used_nodes=" << fail_safe_spent_nodes;
          if (fail_safe_valid) {
            for (const Move pv_move : *fail_safe) {
              pv_moves.Push(pv_move);
            }
            pv_constructed = true;
            fail_safe_used = true;
            pv_fallback_moves_.insert(move);
          }
        }
        if (pv_constructed) {
          ++proven_root_move_count_;
          child_result = tt::SearchResult::MakeProven(n.OrHand(), MateLen{pv_moves.size() - 1}, 0);
          if (root_node_type == NodeType::kAndNode && !fail_safe_used) {
            longest_constructed_reply_ =
                std::max(longest_constructed_reply_.value_or(MateLen::Zero()), child_result.GetProvenData().len);
          }
          update_best_score(child_result, false);
          reporter_->UserStream() << "constructed the mate sequence starting with " << move << ": " << pv_moves.size()
                                  << " plies in " << monitor_->ElapsedMs() - pv_construction_start_time << " ms"
                                  << (fail_safe_used ? " (fail-safe fallback)" : "");
        }
        {
          std::ostringstream os;
          os << "constructed root_move=" << move << " success=" << pv_constructed << " len=" << pv_moves.size()
             << " expected_child=" << max_len;
          SetCrashLogPv(os.str());
        }
        reporter_->TracePvEvent(pv_constructed ? "pv_candidate_valid" : "pv_candidate_failed");
        if (!pv_constructed) {
          reporter_->UserStream() << "warning: could not construct a complete mate sequence starting with " << move
                                  << "; using a partial sequence of " << pv_moves.size() << " plies";
          reporter_->DiagStream() << "pv construction incomplete; fallback root_move=" << move
                                  << " len=" << pv_moves.size();
          pv_failed_moves_.insert(move);
          if (!progress_pv.empty()) {
            // 暫定表示済みの有効なPVがあれば、失敗した最終構築で壊さず維持する。
            pv_moves = progress_pv;
            child_result = tt::SearchResult::MakeProven(n.OrHand(), MateLen{pv_moves.size() - 1}, 0);
          }
          ++proven_root_move_count_;
        }
      }
    } else if (child_result.Dn() == 0) {
      if (n.GetNodeType() == NodeType::kAndNode) {
        if (const auto evasion = search_cores_[0].GetEvasion(n)) {
          pv_moves.Push(*evasion);
        }
      }
    }
  }

  searched_moves_.insert(move);
  if (child_result.IsFinal()) {
    root_moves_[*root_index].UpdateResult(child_result);
  }

  // fallback の手順は玉方の最長の応手を捨てており、長さが詰み手数より短い。表示だけに使い、TT へは保存しない。
  if (child_result.IsFinal() &&
      detail::ShouldStoreRootChildResult(Search::Limits.mate != 0, pv_fallback_moves_.count(move) > 0)) {
    const ExpansionView view = local_expansion.GetView();
    if (const auto i = view.GetOrderIndex(move)) {
      local_expansion.Update(&tt_, n, *i, child_result);
    }
  }

  root_moves_[*root_index].Freeze(ToView(pv_moves), child_result);

  const MoveResultComparer comparer{n.OrHand(), n.GetNodeType()};
  if (keeps_root_retsq_line(child_result)) {
    // 構築が上書きした品質は採らなかった手順のものなので、最善の手順の品質へ戻す。
    pv_quality_ = root_retsq_line_quality;
  } else if (!best_child_result_ ||
             comparer(MakeMoveResult(n, child_result, ext_move), MakeMoveResult(n, *best_child_result_, best_move_))) {
    best_child_result_ = child_result;
    best_move_ = ext_move;
    reporter_->SetBestResult(child_result, !option_.enable_final_pv_construction || pv_failed_moves_.count(move) != 0,
                             move);
  }
  if (Search::Limits.mate == 0 || option_.multi_pv > 1) {
    reporter_->OutputNodeState(n);
  }
}
// NOLINTEND(bugprone-unchecked-optional-access)

bool KomoringHeights::ShouldContinueMateSearch(std::uint32_t thread_id) {
  if (Search::Limits.mate == 0 || !monitor_ || monitor_->ShouldStop(thread_id)) {
    return false;
  }

  return Search::Limits.mate > 0 || Search::Limits.movetime > 0 || option_.node_limit > 0;
}

// NewSearch() が member の optional を初期化してから呼び出す。検索結果の optional も直前の分岐で検証済みである。
// NOLINTBEGIN(bugprone-unchecked-optional-access)
void KomoringHeights::FinalizeSearch(Node& n) {
  // 結果の決定と出力は OutputFinalResult() に集約し、探索の停止はここで1回だけ行う。
  const auto post_pv_plies = OutputFinalResult(n);
  coordinator_->Stop();
  if (post_pv_plies) {
    // 自然最終応答より前にTTの走査・複製・保存を行わない。
    CapturePostFinalState(*post_pv_plies);
  }
}

void KomoringHeights::OutputResult(NodeState state,
                                   MovesFromRootView pv,
                                   FinalPvStatus pv_status,
                                   std::optional<PvQualityInfo> pv_quality) {
  // UsiSerializer::OutputResult の checkmate 応答と同じ分類にする。
  if (state == NodeState::kProven) {
    fixture_terminal_ending_ = pv_status == FinalPvStatus::kComplete                  ? "proven"
                               : pv_status == FinalPvStatus::kDisabled && !pv.empty() ? "proven"
                               : pv_status == FinalPvStatus::kDisabled                ? "notimplemented"
                                                                                      : "timeout";
  } else if (state == NodeState::kDisproven || state == NodeState::kRepetition) {
    fixture_terminal_ending_ = "nomate";
  } else {
    fixture_terminal_ending_ = "timeout";
  }
  reporter_->OutputResult(state, pv, pv_status, std::move(pv_quality));
}

void KomoringHeights::CaptureTerminalFixture() {
  const char* path = DiagnosticText(option_.diag.pv_capture);
  // 完成PVで終えた探索は従来どおりpre-PV fixtureだけを扱う。
  if (!path || !*path || fixture_terminal_ending_.empty() || fixture_terminal_ending_ == "proven") {
    return;
  }
  if (pre_pv_capture_saved_) {
    reporter_->RequestedStream() << "tt fixture skipped ending=" << fixture_terminal_ending_
                                 << " reason=pre-pv fixture already saved at " << path;
    return;
  }
  // pre-PV fixtureが拒否されていればそのpathは空いているが、取り違えを避けて別名にする。
  const std::string target = pre_pv_capture_attempted_ ? std::string{path} + ".final" : std::string{path};
  std::string message;
  const auto start = diagnostic::PvFixture::NowMs();
  const bool saved = diagnostic::PvFixture::SaveTerminal(target, *this, fixture_terminal_ending_, &message);
  reporter_->RequestedStream() << "tt fixture " << (saved ? "saved" : "rejected")
                               << " ending=" << fixture_terminal_ending_ << ' ' << message
                               << " io_ms=" << diagnostic::PvFixture::NowMs() - start;
}

// 構築時の validator は終端の合駒が無駄合と認証できるかを見ないため、最終検証で落ちる PV が根に残りうる。
// その場合は TT から全合法応手を読んだ証明を取り直し、厳密な終端の手順だけを返す。
// 最終検証は PV 以外の応手が開始前の局面と千日手になるかを見ないが、reader がその応手を証明から落とす。
std::optional<MovesFromRoot> KomoringHeights::ReadFinalCertificatePv(Node& n) {
  if (n.GetNodeType() != NodeType::kOrNode || !best_child_result_ || best_child_result_->Pn() != 0 ||
      !n.HasReceiptSupportedHistory() || n.RepetitionStartOrInferior()) {
    return std::nullopt;
  }
  // 合駒を含む厳密な手順は TT の詰み手数より長いので、上限は TT の手数から決めない。
  const MateLen upper = MateLen::MaxLen();
  PvProofCertificateReadStatus status;
  PvProofCertificateReadDiagnostics diagnostics;
  const auto consume = [] { return true; };
  const auto proof =
      ReadCurrentTtPvProofCertificate(n, tt_, upper, consume, status, diagnostics, kPvProofCertificateNodeLimit);
  std::optional<MovesFromRoot> pv;
  if (proof && HasCompletedPvProofRootContract(n, *proof, upper, std::nullopt, kPvProofCertificateNodeLimit)) {
    MovesFromRoot moves;
    for (auto witness = proof->resolution.witness; witness; witness = witness->Next()) {
      moves.Push(witness->GetMove());
    }
    if (IsStrictValidPv(n, moves)) {
      pv = std::move(moves);
    }
  }
  return pv;
}

KomoringHeights::FinalMatePv KomoringHeights::ResolveFinalMatePv(Node& n, MovesFromRoot best_pv) {
  // 最終検証は call 数で有界なので、外部 stop では中断しない。stop で中断すると完成済みの PV を捨てる。
  FinalMatePv final_pv{};
  final_pv.terminal = VerifyUsiMatePv(n, best_pv, [] { return true; }, &final_pv.unused);
  if (final_pv.terminal == diagnostic::FinalPvTerminal::kInvalid && option_.enable_final_pv_construction &&
      !HasMoveInterpositionAtTerminal(n, best_pv)) {
    if (auto certified = ReadFinalCertificatePv(n)) {
      std::optional<std::uint32_t> certified_unused;
      const auto certified_terminal = VerifyUsiMatePv(n, *certified, [] { return true; }, &certified_unused);
      if (certified_terminal != diagnostic::FinalPvTerminal::kInvalid) {
        best_pv = std::move(*certified);
        final_pv.terminal = certified_terminal;
        final_pv.unused = certified_unused;
        final_pv.from_certificate = true;
      }
    }
  }
  final_pv.pv = std::move(best_pv);
  return final_pv;
}

// 根の手の証明は根より前の対局の局面との千日手を見ないので、その手の PV も TT の証明も最終検証に落ちることがある。
// そのときはその手を除いて残りの手を探す。最終出力が詰みの手順にならない場合だけ動くので、出力できる手順は変えない。
bool KomoringHeights::ExcludeUnverifiableBestMove(Node& n, std::uint32_t thread_id) {
  if (option_.multi_pv != 1 || !option_.enable_final_pv_construction || n.GetNodeType() != NodeType::kOrNode ||
      !best_child_result_ || best_child_result_->Pn() != 0 || best_move_.move == MOVE_NONE ||
      pv_failed_moves_.count(best_move_.move) > 0 || monitor_->ShouldStop(thread_id, true)) {
    return false;
  }
  const auto index = root_moves_.GetIndex(best_move_.move);
  if (!index) {
    return false;
  }
  const auto& stored_pv = root_moves_[*index].GetPV();
  const auto final_pv = ResolveFinalMatePv(n, MovesFromRoot{stored_pv.begin(), stored_pv.end()});
  // TT から読み直した証明が別の根の手で始まるなら、最善手は検証に落ちている。除かずに出力すると、
  // 残りの手を探さずにその証明を返し、より短い詰みを見落とす。
  if (final_pv.terminal != diagnostic::FinalPvTerminal::kInvalid && !final_pv.pv.empty() &&
      final_pv.pv[0] == best_move_.move) {
    return false;
  }
  reporter_->DiagStream() << "final pv unverifiable; excluding root_move=" << best_move_.move;
  pv_failed_moves_.insert(best_move_.move);
  --proven_root_move_count_;
  best_child_result_.reset();
  best_move_ = ExtMove{MOVE_NONE, 0};
  longest_constructed_reply_.reset();
  return true;
}

std::optional<std::size_t> KomoringHeights::OutputFinalResult(Node& n) {
  const auto root_node_type = n.GetNodeType();
  const bool stopped_by_node_limit =
      option_.node_limit > 0 && monitor_ &&
      ((monitor_->StopReason() & kNodeLimit) != 0 || monitor_->NodeCount() >= option_.node_limit);
  const bool finite_mate = Search::Limits.mate != 0 && option_.node_limit != std::numeric_limits<std::uint64_t>::max();
  // 通常の go は、node 上限で止まっても構築済みの手順があれば出力する。
  if (stopped_by_node_limit && (finite_mate || !best_child_result_ || best_child_result_->Pn() != 0)) {
    std::optional<std::uint32_t> unused;
    const auto terminal = completed_stop_pv_ ? VerifyUsiMatePv(
                                                   n, *completed_stop_pv_, [] { return true; }, &unused)
                                             : diagnostic::FinalPvTerminal::kInvalid;
    if (terminal != diagnostic::FinalPvTerminal::kInvalid) {
      OutputResult(NodeState::kProven, ToView(*completed_stop_pv_), FinalPvStatus::kComplete,
                   MakePvQuality(pv_quality_, terminal, unused));
    } else {
      OutputResult(NodeState::kUnknown, {});
    }
    return std::nullopt;
  }

  if (root_moves_.Size() == 0) {
    const NodeState state = root_node_type == NodeType::kOrNode ? NodeState::kDisproven : NodeState::kProven;
    OutputResult(state, {});
    return std::nullopt;
  }

  if (best_move_.move == MOVE_NONE || !best_child_result_) {
    OutputResult(NodeState::kUnknown, {});
    return std::nullopt;
  }
  if (pv_failed_moves_.count(best_move_.move) > 0) {
    OutputResult(NodeState::kUnknown, {});
    return std::nullopt;
  }
  // 手順を作れなかった手は詰むか分からないので、残りの手が全て不詰でも不詰とは言えない。
  if (root_node_type == NodeType::kOrNode && best_child_result_->Dn() == 0 && !pv_failed_moves_.empty()) {
    OutputResult(NodeState::kUnknown, {});
    return std::nullopt;
  }
  const auto i_raw = root_moves_.GetIndex(best_move_.move);
  if (!i_raw) {
    OutputResult(NodeState::kUnknown, {});
    return std::nullopt;
  }
  const auto& stored_pv = root_moves_[*i_raw].GetPV();
  MovesFromRoot best_pv{stored_pv.begin(), stored_pv.end()};

  auto pv_status = FinalPvStatus::kComplete;
  std::optional<PvQualityInfo> pv_quality;
  if (best_child_result_->GetNodeState() == NodeState::kProven) {
    const bool mate_search = Search::Limits.mate != 0;
    if (mate_search && !option_.enable_final_pv_construction && !best_pv.empty()) {
      reporter_->DiagStream() << "kh_mate_proof status=proven pv=checking root=" << best_pv[0];
    }
    auto final_pv = ResolveFinalMatePv(n, std::move(best_pv));
    best_pv = std::move(final_pv.pv);
    const auto terminal = final_pv.terminal;
    const auto unused = final_pv.unused;
    const bool from_certificate = final_pv.from_certificate;
    const bool complete = terminal != diagnostic::FinalPvTerminal::kInvalid;
    if (!best_pv.empty()) {
      auto base_quality = pv_quality_;
      if (from_certificate) {
        base_quality.exit = "final_certificate";
      } else if (pv_fast_moves_.count(best_move_.move) > 0) {
        base_quality.exit = "fast";
      } else if (pv_fallback_moves_.count(best_move_.move) > 0) {
        base_quality.exit = "fail_safe";
      }
      pv_quality = MakePvQuality(std::move(base_quality), terminal, unused);
    }
    const bool stopped = monitor_->IsExternalStopRequested();
    if (mate_search && !complete) {
      pv_status =
          !option_.enable_final_pv_construction && !stopped ? FinalPvStatus::kDisabled : FinalPvStatus::kIncomplete;
    }
    // 通常の go は、探し直せずに検証に落ちた手順が残ったら投了する。Off は検証できなくても初手を返す。
    if (!mate_search && !complete && option_.enable_final_pv_construction) {
      best_pv.clear();
    }
  }
  OutputResult(detail::RootReportState(*best_child_result_), ToView(best_pv), pv_status, std::move(pv_quality));
  return best_pv.size();
}

void KomoringHeights::CapturePostFinalState(std::size_t pv_plies) {
  if (fixture_post_state_ && fixture_post_state_->root_move == best_move_.move && best_child_result_->Pn() == 0 &&
      monitor_->StopReason() == 0) {
    std::ostringstream state;
    diagnostic::FixtureIo io{&state};
    diagnostic::PvFixture::Monitor(io, *monitor_, diagnostic::PvFixture::kPostVersion);
    std::ostringstream options;
    diagnostic::FixtureIo option_io{&options};
    diagnostic::PvFixture::Options(option_io, option_, diagnostic::PvFixture::kPostVersion);
    if (io.Good() && option_io.Good()) {
      fixture_post_state_->option_state = options.str();
      fixture_post_state_->monitor_state = state.str();
      std::istringstream clock_input{fixture_post_state_->monitor_state};
      diagnostic::FixtureIo clock_header{nullptr, &clock_input};
      fixture_post_state_->final_elapsed_ms = clock_header.Integer(0);
      fixture_post_state_->final_plies = static_cast<std::uint32_t>(pv_plies);
    } else {
      fixture_post_state_.reset();
    }
  } else {
    fixture_post_state_.reset();
  }
}

void KomoringHeights::SearchSubThread(Node& n, std::uint32_t thread_id) {
  assert(thread_id > 0);
  coordinator_->SearchSubThread(n, search_cores_[thread_id], thread_id);
}
// NOLINTEND(bugprone-unchecked-optional-access)

}  // namespace komori::search
