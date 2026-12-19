#ifndef KOMORI_SEARCH_CORE_SEARCH_CORE_HPP_
#define KOMORI_SEARCH_CORE_SEARCH_CORE_HPP_

#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "komori/common/inline_stack.hpp"
#include "komori/common/span.hpp"
#include "komori/search/construct/certified/certified_stage.hpp"
#include "komori/search/construct/display/display_stage.hpp"
#include "komori/search/construct/interposition/interposition_stage.hpp"
#include "komori/search/construct/port/pv_core_port.hpp"
#include "komori/search/construct/refine/refine_stage.hpp"
#include "komori/search/construct/resolve/resolve_stage.hpp"
#include "komori/search/construct/shorten/shorten_stage.hpp"
#include "komori/search/core/busy_table.hpp"
#include "komori/search/expansion/expansion_record.hpp"
#include "komori/search/expansion/local_expansion.hpp"
#include "komori/search/expansion/search_thresholds.hpp"
#include "komori/search/monitor/search_monitor.hpp"
#include "komori/search/params/engine_option.hpp"
#include "komori/search/pv/budget/memory_budget.hpp"
#include "komori/search/pv/budget/work_budget.hpp"
#include "komori/search/pv/memo_exact_solver.hpp"
#include "komori/search/pv/pv_env.hpp"
#include "komori/search/pv/types/certificate.hpp"
#include "komori/search/pv/types/fwd.hpp"
#include "komori/search/pv/types/repair_state.hpp"
#include "komori/search/pv/types/request_and_value.hpp"
#include "komori/search/pv/types/witness_context.hpp"
#include "komori/search/report/root_info.hpp"
#include "komori/search/report/search_info_reporter.hpp"
#include "komori/search/report/search_state.hpp"
#include "komori/tt/transposition_table.hpp"

namespace komori::search {
/// Shorten の局所 slice の既定時間上限(fixture の予算列が参照する)。
inline constexpr std::uint64_t kShortenSliceCandidateMs = 50;

class SearchCore;

/// `SearchCore` の展開スタックへ `LocalExpansion` を積み、破棄時に取り除く RAII ガード。
// コピーは禁止し、参照メンバを持つRAIIオブジェクトのムーブも暗黙に禁止する。
class ScopedExpansion {  // NOLINT(cppcoreguidelines-special-member-functions)
 public:
  template <LookupMode S = LookupMode::kExactLen>
  ScopedExpansion(SearchCore& core,
                  Node& n,
                  VisitState visit_state = VisitState::kRevisited,
                  MateLen len = MateLen::MaxLen(),
                  LookupModeTag<S> strategy = {},
                  const void* result_overlay_context = nullptr,
                  LocalExpansion::ResultOverlay result_overlay = nullptr);

  ScopedExpansion(const ScopedExpansion&) = delete;
  ScopedExpansion& operator=(const ScopedExpansion&) = delete;

  ~ScopedExpansion() noexcept;

  LocalExpansion& Get();

 private:
  SearchCore& core_;
  LocalExpansion& local_;
};

class alignas(64) SearchCore final : public PvCorePort {
 public:
  /// 手順構築の再開に必要な探索状態を値で写したもの。
  struct Snapshot {
    /// 旧 `observed_max_thpn_` の欄。保存済みfixtureのstate
    /// digestを保つため、読んだ値をそのまま書き戻すだけで探索には使わない。
    PnDn legacy_observed_max_thpn{};
    std::uint32_t inc_flag{};  ///< TCAの探索延長フラグ
  };

  Snapshot ToSnapshot() const { return {legacy_observed_max_thpn_, inc_flag_}; }

  /// `ToSnapshot()` の状態へ戻す。値の範囲は呼び出し側が検査する。
  void Restore(const Snapshot& snapshot) {
    legacy_observed_max_thpn_ = snapshot.legacy_observed_max_thpn;
    inc_flag_ = snapshot.inc_flag;
  }

  std::size_t ExpansionDepth() const override { return expansion_stack_.size(); }

  CertifiedStage& Certified() override { return certified_; }

  SearchCore(SearchMonitor& monitor,
             tt::TranspositionTable& tt,
             RootMoves& root_moves,
             std::uint32_t thread_id,
             bool is_main_thread,
             bool is_gc_thread,
             std::uint32_t pv_construction_iteration,
             bool enable_pv_redundant_interposition);

  // このcoreの探索開始前に設定する。
  /// 所有者は SearchCoordinator（nullptr で無効）。
  void SetBusyTable(BusyTable* busy_table) { busy_table_ = busy_table; }
  void SetPvOptions(const EngineOption& option) {
    display_.SetLengthFirstEnabled(option.enable_pv_length_first);
    refine_.SetIterationExtendMax(option.pv_iteration_extend_max);
    tca_reset_min_depth_ = option.tca_reset_min_depth;
    pv_quality_ = {option.enable_pv_certified_repair};
    pv_diagnostics_ = option.diag;
  }
  void SetPvQualitySettings(const PvWorkBudget::Settings& settings) { pv_quality_ = settings; }
  void SetPvDiagnostics(const DiagnosticSettings& diag) { pv_diagnostics_ = diag; }
  std::unique_ptr<PvCorePort> MakePrivateCore(tt::TranspositionTable& tt, RootMoves& root_moves) const override;
  void InheritPvSettings(const SearchCore& parent) {
    pv_env_ = parent.pv_env_;
    busy_table_ = parent.busy_table_;
    display_.SetLengthFirstEnabled(parent.display_.LengthFirstEnabled());
    refine_.SetIterationExtendMax(parent.refine_.IterationExtendMax());
    refine_.SetPrePvProofShortened(parent.refine_.PrePvProofShortened());
    tca_reset_min_depth_ = parent.tca_reset_min_depth_;
    pv_quality_ = parent.pv_quality_;
    pv_diagnostics_ = parent.pv_diagnostics_;
    pv_session_exits_ = parent.SessionExitSink();
    pv_abort_ = parent.pv_abort_;
  }

  /// `reporter` は `nullptr` 可。GC サブスレッドには設定しない。
  void SetReporter(SearchInfoReporter* reporter) { reporter_ = is_gc_thread_ && !is_main_thread_ ? nullptr : reporter; }

  /// 単独で動く保存TT再生のfrontへ、停止中の末尾coreに代わる通常GCの責務を渡す。
  void EnableSingleThreadReplayGc() { is_gc_thread_ = true; }

  /// 通常 TT の GC で証明済み終端をできるだけ残すかを切り替える（手順構築の間だけ true）。
  /// 手順上の証明が GC で消えると、手順構築が同じ局面の再証明を繰り返して進まなくなる。
  void SetKeepProvenOnGc(bool keep) { keep_proven_on_gc_ = keep; }

  /// 手順構築の前の短い証明の探索が根の証明を縮めたことを伝える。メモ定義の反復に足す回数の上限を上げる。
  void MarkPrePvProofShortened() { refine_.SetPrePvProofShortened(true); }

  /// `n` に対して `LocalExpansion` が展開済みであること。
  /// 反復深化そのものではなく、定期的に探索情報を info string として出力するために用いる。
  tt::SearchResult IterativeDeepeningSearch(Node& n,
                                            const std::unordered_set<Move>& excluded_moves,
                                            MateLen len = MateLen::MaxLen());

  /// `n`（呼出し前後で同状態）を共有 monitor の停止条件に加えて `node_limit` node 以内だけ探索する。
  /// `explore_to_len` が true なら探索済み手数が `len` に達しても打ち切らず終端を確定させながら続ける。
  /// 開始時点で共有 monitor が停止要求中なら `std::nullopt`（証明済みなら `Pn() == 0`、`spent_nodes` へ加算）。
  /// `undo_byte_end` を渡すと、取消しの区間の領域（`TtWriteUndoPeakBytes`）がそれを超える前に止める。
  std::optional<tt::SearchResult> SearchWithinNodes(Node& n,
                                                    std::uint64_t node_limit,
                                                    std::uint64_t* spent_nodes = nullptr,
                                                    MateLen len = MateLen::MaxLen(),
                                                    bool explore_to_len = false,
                                                    std::optional<std::uint64_t> undo_byte_end = std::nullopt) override;

  /// OR局面 `n` の自局面の証明に保存された pv_move。合法な王手でなければ `MOVE_NONE`。
  /// 子の lookup は局面を渡さないので pv_move を戻せず、GCで玉方局面の証明が消えると手の選択の材料が残らない。
  Move LookupOwnPvMove(const Node& n) override;
  /// `n` の自局面の詰み手数。証明が無ければ `std::nullopt`。
  std::optional<MateLen> LookupOwnProvenLen(const Node& n) override;
  /// OR局面 `n` で `move` を指した後のANDの詰み手数。ANDの証明がTTに無ければ、全ての受けの後のORの証明
  /// （1手詰めを含む）から組み立てる。TTには書かない。`n` は呼出し前後で同状態。
  std::optional<MateLen> ProvenLenAfter(Node& n, Move move) override;
  /// OR局面 `n` で `move` を指した後の受けのうち、受けの後のORに証明も1手詰めも無いもの。ANDの証明があれば空。
  /// ANDの不詰がTTにあるか深さの上限に届くなら `std::nullopt`。`n` は呼出し前後で同状態。
  std::optional<std::vector<Move>> UnprovenRepliesAfter(Node& n, Move move);

  /// 以後の通常 TT の書込みを取り消せるよう記録する。他 thread が書き込まない区間だけで使う。
  /// 前の区間が GC の延期で止まっていたら、区間を開く前にその GC を済ませる。
  void BeginTtWriteUndo() override;
  /// 開いている取消しの区間がGCの延期で止まっているなら true。
  bool UndoGcStopped() const override { return undo_gc_stop_ && tt_.RegularGcDeferred(); }

  /// 共有停止と局所停止のどちらかが成立していれば true
  bool ShouldStop() override;
  /// `ShouldStop()` をk回続けて呼ぶ場合に全て偽になると確定できるときだけ、呼出し数をk進めて真を返す。
  /// 偽（逐次判定が必要）のときは状態を変えない。call数を数える局所予算が有効な間は常に偽。
  bool TryShouldNotStopBatch(std::uint64_t count) override;
  /// 共有停止（外部stop・時間・node上限・解発見・整合性失敗）。全スレッドで共有する monitor を見る。
  bool ShouldStopShared() override;
  /// 詰み探索の `ShouldStop()` がPV専用の停止条件を読み飛ばしてよい状態か。
  bool IsOrdinaryStopState() const;
  /// 診断設定 `diag_pv_work_limits` を反映した手順構築全体の node 上限。
  std::uint64_t PvTotalNodeLimit() const override;
  /// 手順構築の PV のメモリの予算。構築と並行に読む返却則の表もここへ数える。構築が予算を使わない設定なら nullptr。
  std::shared_ptr<PvMemoryBudget> SharedPvMemoryBudget();
  /// `abort` が真になったら、このcoreと作業用coreの探索を止める。nullptr で外す。
  void SetPvAbort(const std::atomic_bool* abort) { pv_abort_ = abort; }
  void SignalSolutionFound();
  void ResetSolutionFound();
  /// 先頭の応手が不詰と確認できたときだけ手を返す。停止や確定で抜けたときは `std::nullopt`。
  std::optional<Move> GetEvasion(Node& n);
  template <LookupMode S = LookupMode::kExactLen>
  LocalExpansion& PushExpansion(Node& n,
                                VisitState visit_state = VisitState::kRevisited,
                                MateLen len = MateLen::MaxLen(),
                                LookupModeTag<S> = {},
                                const void* result_overlay_context = nullptr,
                                LocalExpansion::ResultOverlay result_overlay = nullptr);
  void PopExpansion() override;
  LocalExpansion& PushExactLenExpansion(Node& n, VisitState visit_state, MateLen len) override {
    return PushExpansion(n, visit_state, len, ExactLenTag{});
  }
  LocalExpansion& GetTopExpansion() override { return expansion_stack_.back().GetExpansion(); }

  /// 確定済みの AND 根候補から無駄合を除外する。判定に必要な探索結果が揃っていれば true。
  bool FilterRootRedundantInterpositions(Node& n);

  /// 直近の `ConstructPv` の終了理由と修復予算の到達状況。`unused` と `terminal` は呼び出し側が埋める。
  const PvQualityInfo& LastPvQuality() const { return last_pv_quality_; }

  /// `n` からの PV suffix を構築する。
  std::optional<MovesFromRoot> ConstructPv(Node& n,
                                           const PvConstructionRequest& request,
                                           const PvConstructionOutputs& outputs = {}) override;

  // ConstructPv の段階関数。局所変数は引数で受け取る。
  // 予算 scope（作業予算、メモリ予算、canonical pool）を順に用意する。失敗したら false を返す。
  bool BeginPvConstructionScopes(PvConstructionScopes& scopes);
  // ConstructPv の初回構築・fallback seed・表示用予約の段。
  std::optional<MateResolution> RunInitialResolveMate(Node& n,
                                                      const PvConstructionRequest& request,
                                                      PvConstructionSession& session,
                                                      TimePoint& stage_start_time,
                                                      std::uint64_t& stage_start_nodes);
  /// 初回の完成手順を検証して採用する。採用できたら true。
  bool AdoptInitialWitness(Node& n,
                           bool trace_enabled,
                           const MateResolution& root_result,
                           std::optional<MovesFromRoot>& last_successful_pv,
                           std::optional<NodeValue>& selected_root_update,
                           std::optional<MateResolution>& selected_root_result,
                           PvNodePtr<const PvWitnessNode>& iteration_witness);
  void SeedFallbackPv(Node& n,
                      const PvConstructionRequest& request,
                      const PvConstructionOutputs& outputs,
                      const MovesFromRoot& seed,
                      bool owns_work_scope,
                      std::optional<MovesFromRoot>& last_successful_pv,
                      std::optional<NodeValue>& selected_root_update,
                      std::optional<NodeValue>& root_update);
  void ReserveDisplayCheckCalls(Node& n,
                                const PvValidator& validator,
                                PvConstructionSession& session,
                                const std::optional<MovesFromRoot>& last_successful_pv,
                                bool selected_line_validated,
                                std::uint64_t& display_reserved_calls);
  /// 長く戻らない処理の途中から呼ぶ進捗表示。主スレッドの core だけが表示する。
  void TickBlockingProgress();
  /// 読みの途中でも `PvInterval` ごとの進捗表示が出るようにした solver を作る。
  memo_exact::ExactSolver MakeMemoExactSolver(std::uint64_t read_limit,
                                              memo_exact::Rule rule = memo_exact::Rule::kAirSqValid) override;
  std::optional<MovesFromRoot> FinishPvConstruction(ConstructPvFrame& f);
  void TracePvSelectionCandidate(Node& n,
                                 bool trace_enabled,
                                 const char* phase,
                                 std::uint64_t generation,
                                 const MateResolution& result,
                                 const MovesFromRoot& pv,
                                 bool valid,
                                 bool accepted,
                                 const std::optional<NodeValue>& previous) override;

  /// 終了済みPVの保持量とpool操作回数を観測する。探索判定には使わない。
  std::string PvStorageSummary() const;

  /// 手順構築前に len 制限探索で proven 手数を短縮する。
  tt::SearchResult TightenProvenResult(Node& n, tt::SearchResult result);

  /// `n` と全子局面の TT lookup 結果を診断用に出力する。
  bool OutputTtDump(Node& n);

 private:
  friend struct PvConstructionSession;
  friend class SearchCorePvFinalizationTest;
  friend class SearchCoreGetEvasionTest;
  void StopForPvHistoryFailure() override;
  TimePoint RemainingPvTimeMs() const override;
  std::uint64_t RemainingPvWork() const override;
  /// `SearchWithinNodes` の探索を止める、取消しの区間の領域の上限（byte）。
  std::optional<std::uint64_t> undo_byte_end_;
  std::uint64_t private_gc_count_{};
  /// 取消しの区間でGCが要る量に達したら真。区間の探索を止め、区間の外の最初のGC判定で確認の時期を待たずにGCする。
  bool undo_gc_stop_{false};
  /// `undo_gc_stop_` を立てたときの攻方の手番。区間を開く前のGCに使う。
  Color undo_gc_or_color_{BLACK};
  /// PV scope内（または詰み探索と確認できない状態）の局所停止（PV予算系）。`shared_stopped` は共有停止の結果。
  bool ShouldStopLocal(bool shared_stopped);
  // 詰み探索中だけ真。ShouldStop() がPV専用のthread_localとoptional_*を読まずに共有monitorへ直行する。
  // 既定は偽で、PV scopeに入る経路は常に完全な判定を使う。
  bool ordinary_stop_{false};
  // PV scope内の `ShouldStop()` を `kPvStopCheckInterval` 回に1回だけ完全判定するための呼出し数。
  // 偽の応答だけを間引く。停止応答の遅れは最大 `kPvStopCheckInterval - 1` 回の呼出し分に限る。
  static constexpr std::uint32_t kPvStopCheckInterval = 16;
  std::uint32_t pv_stop_check_count_{0};
  std::shared_ptr<PvMemoryBudget> pv_memory_budget_;  // sessionを越えて所有中のPV概算を数える。
  const std::atomic_bool* pv_abort_{nullptr};
  bool PvAborted() const { return pv_abort_ && pv_abort_->load(std::memory_order_relaxed); }
  // 最終応答の kh_pv_quality 用。探索判定へ戻さない。
  PvQualityInfo last_pv_quality_;
  // 入れ子sessionを持つ作業用coreと共有する。外側のsessionが開始時に空にする。
  mutable std::shared_ptr<std::vector<std::string>> pv_session_exits_;
  const std::shared_ptr<std::vector<std::string>>& SessionExitSink() const {
    if (!pv_session_exits_) {
      pv_session_exits_ = std::make_shared<std::vector<std::string>>();
    }
    return pv_session_exits_;
  }
  std::string last_pv_canonical_pool_summary_;  // fixtureの終了後観測だけに使い、探索判定へ戻さない。
  PvCoreUndoState SaveUndoState() const override {
    return {pv_stop_check_count_, inc_flag_, CertifiedRepair(), root_moves_};
  }
  void RestoreUndoState(PvCoreUndoState&& state) override {
    pv_stop_check_count_ = state.pv_stop_check_count;
    inc_flag_ = state.inc_flag;
    CertifiedRepair() = std::move(state.certified_repair_state);
    root_moves_ = state.root_moves;
  }
  std::optional<MateShortening> ShortenMateAnd(Node& n,
                                               MateLen max_len,
                                               PnDn probe_thpn_max,
                                               PvConstructionSession& session,
                                               const PvWitnessNode* expected_witness = nullptr,
                                               bool* selection_changed = nullptr) override {
    return shorten_.ShortenMateAnd(n, max_len, probe_thpn_max, session, expected_witness, selection_changed);
  }
  std::optional<MateShortening> ShortenMateOr(Node& n,
                                              MateLen max_len,
                                              MateLen node_max_len,
                                              PnDn probe_thpn_max,
                                              PvConstructionSession& session) override {
    return shorten_.ShortenMateOr(n, max_len, node_max_len, probe_thpn_max, session);
  }
  bool ProbeVirtualCaptureDrops(Node& n,
                                const std::vector<ResolveCandidate>& candidates,
                                bool on_pv,
                                PvConstructionSession& session) override {
    return shorten_.ProbeVirtualCaptureDrops(n, candidates, on_pv, session);
  }
  bool IsShortenStoppedOrMemoryLimitHit(PvConstructionSession& session) override {
    return shorten_.IsShortenStoppedOrMemoryLimitHit(session);
  }
  std::optional<MateShortening> CertifiedBoundForParent(const Node& n,
                                                        const CertifiedRepairOutcome& outcome,
                                                        MateLen max_len,
                                                        std::uint64_t logical_node_limit,
                                                        std::optional<Move> forced = std::nullopt) override {
    return certified_.CertifiedBoundForParent(n, outcome, max_len, logical_node_limit, forced);
  }
  CertifiedRepairOutcome TryCertifiedAndRepair(Node& n,
                                               MateLen max_len,
                                               PvConstructionSession& session,
                                               const PvWitnessNode* expected_witness,
                                               std::optional<Move> forced_root_move = std::nullopt) override {
    return certified_.TryCertifiedAndRepair(n, max_len, session, expected_witness, forced_root_move);
  }
  bool IsMainThread() const override { return is_main_thread_; }
  std::unique_ptr<PvCorePort> MakeProbeCore(tt::TranspositionTable& tt,
                                            RootMoves& root_moves,
                                            std::uint32_t thread_id,
                                            bool is_gc_thread,
                                            bool enable_pv_redundant_interposition) const override;
  tt::SearchResult SearchIsolatedProbe(Node& n,
                                       SearchThresholds thresholds,
                                       MateLen len,
                                       IsolatedProbeBudget& budget) override;
  friend class SearchCorePvLookupTest;
  friend class ResolveFailureReproveTest;
  friend class SearchCoreUndoGcTest;
  friend class SearchCoreCoverageTest;
  friend class SearchCoreInvalidInterpositionTest;

  /// ResolveMate 中の `LocalExpansion` 用に、通常 TT 結果へ保護済み証明を重ねる。
  static tt::SearchResult ApplyMateResolutionOverlay(const void* self,
                                                     const Node& n,
                                                     Move move,
                                                     MateLen len,
                                                     const tt::RetrieveResult& retrieved);

  /// ResolveMate / len 制限クエリ中の LocalExpansion 用に、通常 TT 結果へ一時的な補正を重ねる。
  static tt::SearchResult ApplySearchResultOverlay(const void* self,
                                                   const Node& n,
                                                   Move move,
                                                   MateLen len,
                                                   const tt::RetrieveResult& retrieved);

  std::optional<MateShortening> RepairSelectedAndComparison(Node& n,
                                                            const ResolveCandidate& selected,
                                                            MateLen max_len,
                                                            PvConstructionSession& session,
                                                            const PvWitnessNode* expected_witness,
                                                            bool* selection_changed) override {
    return certified_.RepairSelectedAndComparison(n, selected, max_len, session, expected_witness, selection_changed);
  }

  /// `ProbeAnd` と `ProbeOr` の共通部分。`search(budget_policy)` が探索結果を返す。
  template <typename SearchFn>
  LookupEntry ProbeWithNodeLimit(Node& n,
                                 MateLen len,
                                 PvConstructionSession& session,
                                 std::uint64_t node_limit,
                                 bool resolved_from_protection,
                                 bool* made_progress,
                                 SearchFn&& search);

  /// AND局面をしきい値つきで探索し、探索後の値を返す。`node_limit` が 0 でなければ、その node 数で打ち切る。
  /// `retry_after_tca` なら、TCA による中断後に同じしきい値でもう一度探索する。
  LookupEntry ProbeAnd(Node& n,
                       MateLen len,
                       SearchThresholds thresholds,
                       PvConstructionSession& session,
                       bool* made_progress = nullptr,
                       bool retry_after_tca = false,
                       tt::SearchResult* diagnostic_raw_result = nullptr,
                       std::uint64_t node_limit = 0) override;
  /// `ProbeAnd` を `node_limit` node で打ち切って呼ぶ。
  LookupEntry ProbeAndWithNodeLimit(Node& n,
                                    MateLen len,
                                    SearchThresholds thresholds,
                                    PvConstructionSession& session,
                                    std::uint64_t node_limit) override;

  LookupEntry ProbeOr(Node& n,
                      MateLen len,
                      SearchThresholds thresholds,
                      PvConstructionSession& session,
                      bool resolved_from_protection = true,
                      bool* made_progress = nullptr,
                      std::uint64_t node_limit = 0) override;

  tt::SearchResult SearchImpl(Node& n, SearchThresholds thresholds, MateLen len);

  /// PV更新時に現在局面までの経路が既存PVから連続しているかどうか。
  enum class PvUpdateMode : bool {
    kIncremental,
    kResync,
  };

  /// 手順構築中のmax_len入口。逐次探索へ直行する。
  template <typename BudgetPolicy>
  tt::SearchResult SearchPvQuery(Node& n,
                                 SearchThresholds thresholds,
                                 MateLen len,
                                 BudgetPolicy& budget,
                                 bool* progress,
                                 std::optional<RootMoveIndex> root_index,
                                 PvConstructionSession& session);

  /// `BudgetPolicy` は `bool Consume()` と `bool ShouldStop() const` を持つこと。
  template <typename BudgetPolicy>
  tt::SearchResult SearchImplCore(Node& n,
                                  SearchThresholds thresholds,
                                  MateLen len,
                                  BudgetPolicy& budget_policy,
                                  bool* made_progress = nullptr,
                                  std::optional<RootMoveIndex> root_index = std::nullopt,
                                  PvUpdateMode pv_update_mode = PvUpdateMode::kIncremental,
                                  PvConstructionSession* session = nullptr);
  /// 呼び出し側で main thread 判定を行うこと。
  void UpdateRootAndReport(const Node& n, std::optional<RootMoveIndex> root_index, PvUpdateMode pv_update_mode);
  /// 現在の局面がroot直下でない場合に、root手の添字を1回だけ求める。
  std::optional<RootMoveIndex> FindRootMoveIndex(const Node& n) const;
  void MaybeCollectGarbage(const Node& n) override;
  /// `MaybeCollectGarbage()` の本体。取消しの区間ではGCせず、要る量に達したら区間の探索を止める。
  void MaybeCollectGarbage(Color or_color);

  void ReportPvConstructionStage(const char* name,
                                 std::uint32_t iteration,
                                 bool success,
                                 bool witness,
                                 MateLen len,
                                 PvConstructionSession& session,
                                 TimePoint& stage_start_time,
                                 std::uint64_t& stage_start_nodes) override;

  InterpositionStage interposition_{*this};
  ResolveStage resolve_{*this, interposition_};
  ShortenStage shorten_{*this, interposition_};
  CertifiedStage certified_{*this, interposition_};
  DisplayStage display_{*this, interposition_};
  RefineStage refine_{*this, resolve_, shorten_, display_};

  bool is_main_thread_;
  bool is_gc_thread_;
  bool explore_to_len_{false};  ///< `SearchWithinNodes` の `explore_to_len`
  bool keep_proven_on_gc_{false};
  std::uint32_t pv_construction_iteration_;
  std::uint32_t tca_reset_min_depth_{kDefaultTcaResetMinDepth};
  BusyTable* busy_table_{nullptr};  ///< 非所有。nullptr なら無効
  PvWorkBudget::Settings pv_quality_;
  DiagnosticSettings pv_diagnostics_;  ///< SearchParameterFileの診断設定
  PnDn legacy_observed_max_thpn_{0};   ///< `Snapshot::legacy_observed_max_thpn` の保管場所。探索では読まない。

  InlineStack<ExpansionRecord, kMaxDepthFromRoot> expansion_stack_;
  /// TCA の探索延長フラグ
  std::uint32_t inc_flag_{0};
};
inline std::unique_ptr<PvCorePort> SearchCore::MakePrivateCore(tt::TranspositionTable& tt,
                                                               RootMoves& root_moves) const {
  auto private_core = std::make_unique<SearchCore>(monitor_, tt, root_moves, thread_id_, false, false,
                                                   pv_construction_iteration_, enable_pv_redundant_interposition_);
  private_core->InheritPvSettings(*this);
  return private_core;
}
inline std::unique_ptr<PvCorePort> SearchCore::MakeProbeCore(tt::TranspositionTable& tt,
                                                             RootMoves& root_moves,
                                                             std::uint32_t thread_id,
                                                             bool is_gc_thread,
                                                             bool enable_pv_redundant_interposition) const {
  auto probe_core = std::make_unique<SearchCore>(monitor_, tt, root_moves, thread_id, false, is_gc_thread,
                                                 pv_construction_iteration_, enable_pv_redundant_interposition);
  probe_core->InheritPvSettings(*this);
  return probe_core;
}
static_assert(alignof(SearchCore) >= 64);
static_assert(sizeof(SearchCore) % 64 == 0);
static_assert(sizeof(SearchCore) <= PvMemoryBudget::kProbeCoreEstimate);

/// `ConstructFailSafePv` に渡す、`core` で局面を展開して子の一覧を `use` に渡す callable。
/// ORの手は自局面の pv_move を先に試すため、`OwnPvMove` と `ProvenLenAfter` も持つ。pv_move の先で証明の欠けた
/// 孫を有限探索で補うため、`UnprovenRepliesAfter` と `StoreProof` も持つ。
class StrictExpander {
 public:
  explicit StrictExpander(SearchCore& core) : core_{core} {}

  template <typename Use>
  void operator()(Node& n, Use&& use) const {
    const ScopedExpansion scope{core_, n, VisitState::kRevisited, MateLen::MaxLen(), ExactLenTag{}};
    std::forward<Use>(use)(core_.GetTopExpansion().GetView());
  }

  Move OwnPvMove(const Node& n) const { return core_.LookupOwnPvMove(n); }
  std::optional<MateLen> ProvenLenAfter(Node& n, Move move) const { return core_.ProvenLenAfter(n, move); }
  std::optional<std::vector<Move>> UnprovenRepliesAfter(Node& n, Move move) const {
    return core_.UnprovenRepliesAfter(n, move);
  }
  void StoreProof(const Node& n, const tt::SearchResult& proof) const { core_.StoreTt(n, proof); }

 private:
  SearchCore& core_;
};

inline StrictExpander MakeStrictExpander(SearchCore& core) {
  return StrictExpander{core};
}

/// `ConstructFailSafePv` に渡す、`core.SearchWithinNodes` を呼ぶ callable。
inline auto MakeLocalSearcher(SearchCore& core) {
  return [&core](Node& n, std::uint64_t node_limit, std::uint64_t* spent_nodes) {
    return core.SearchWithinNodes(n, node_limit, spent_nodes);
  };
}

}  // namespace komori::search

#endif  // KOMORI_SEARCH_CORE_SEARCH_CORE_HPP_
