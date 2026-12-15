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
#include "komori/search/construct/interposition/interposition_stage.hpp"
#include "komori/search/construct/port/pv_core_port.hpp"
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

/// airsqv で無駄合になる合を含む手順の作り直し方。`line` の先頭 `prefix_len` 手は変えず、その先の防御から
/// `replies`(局面の key と応手の組)を除く。
struct AirFutileAvoidance {
  MovesFromRoot line;
  std::size_t prefix_len{0};
  std::vector<std::pair<Key, Move>> replies;
};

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

  std::size_t ExpansionDepth() const { return expansion_stack_.size(); }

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
    enable_pv_length_first_ = option.enable_pv_length_first;
    pv_iteration_extend_max_ = option.pv_iteration_extend_max;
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
    enable_pv_length_first_ = parent.enable_pv_length_first_;
    pv_iteration_extend_max_ = parent.pv_iteration_extend_max_;
    pre_pv_proof_shortened_ = parent.pre_pv_proof_shortened_;
    tca_reset_min_depth_ = parent.tca_reset_min_depth_;
    pv_quality_ = parent.pv_quality_;
    pv_diagnostics_ = parent.pv_diagnostics_;
    pv_session_exits_ = parent.SessionExitSink();
  }

  /// `reporter` は `nullptr` 可。GC サブスレッドには設定しない。
  void SetReporter(SearchInfoReporter* reporter) { reporter_ = is_gc_thread_ && !is_main_thread_ ? nullptr : reporter; }

  /// 単独で動く保存TT再生のfrontへ、停止中の末尾coreに代わる通常GCの責務を渡す。
  void EnableSingleThreadReplayGc() { is_gc_thread_ = true; }

  /// 通常 TT の GC で証明済み終端をできるだけ残すかを切り替える（手順構築の間だけ true）。
  /// 手順上の証明が GC で消えると、手順構築が同じ局面の再証明を繰り返して進まなくなる。
  void SetKeepProvenOnGc(bool keep) { keep_proven_on_gc_ = keep; }

  /// 手順構築の前の短い証明の探索が根の証明を縮めたことを伝える。メモ定義の反復に足す回数の上限を上げる。
  void MarkPrePvProofShortened() { pre_pv_proof_shortened_ = true; }
  /// 根 OR `n` のメモ定義の最短の詰みを `max_len` 手以内から読む。読み切れたら手数と最初の手を返す。
  std::optional<std::pair<int, Move>> FindMemoShortestRootMate(Node& n, int max_len);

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
  /// strict 選択の初期化、完成 PV の node 上限、continuation の準備を行い、改善の反復へ渡す状態を整える。
  void PrepareRefinementEntry(Node& n,
                              const PvConstructionRequest& request,
                              PvConstructionSession& session,
                              RefinementEntryState& st);
  void RefinePvConstruction(ConstructPvFrame& f, std::uint32_t first_iteration, std::uint32_t end_iteration);
  /// 打合をメモ定義で判定する反復を、いま始められるとき true。
  bool IsMemoConstructionRoot(const ConstructPvFrame& f);
  bool CanStartMemoExactProbe(const ConstructPvFrame& f);
  /// 構築の根でメモ定義の手数を調べ、打合をメモ定義で判定する反復を足すべきなら true。
  bool NeedsMemoExactProbe(ConstructPvFrame& f);
  void FindAirSqShorterRoot(ConstructPvFrame& f, int max_len);
  bool LineIsShortestUnderAirSq(Node& n, const MovesFromRoot& line);
  /// 通常の反復が止まったとき、打合をメモ定義で判定する反復を始める。始めたら true。
  bool StartMemoExactProbe(ConstructPvFrame& f,
                           std::optional<MemoExactProbeSnapshot>& snapshot,
                           std::uint32_t iteration,
                           std::uint32_t& end_iteration);
  void RestoreUnshortenedMemoExactProbe(ConstructPvFrame& f, std::optional<MemoExactProbeSnapshot>& snapshot);
  /// メモ定義の手数へ縮まないとき、厳密探索の根の手に限ってその手数の表示候補を探す。見つけたら true。
  bool SearchMemoForcedRootDisplay(ConstructPvFrame& f, std::optional<MovesFromRoot>& result);
  /// 完成した手順に airsqv で無駄合になる空中の合があれば、同じ手数の手順を作り直して置き換える。置き換えたら true。
  bool ReplaceAirSqFutileDrop(ConstructPvFrame& f, std::optional<MovesFromRoot>& result);
  /// `avoid.line` の玉方の合に airsqv で無駄合になるものがあれば、最初の局面を `avoid` へ足して true を返す。
  /// 読むのは、空中の合の局面と、作り直した範囲の合の局面である。
  bool FindAirSqFutileDrop(Node& n, AirFutileAvoidance& avoid);
  /// 根 OR `n` に `len` 手より 2 手以上短いメモ定義の詰みがないと読み切れたら true。
  /// 根の別の手の証明が選択手と並んでも、これが true なら反復しても根の手数は縮まない。
  /// 長く戻らない処理の途中から呼ぶ進捗表示。主スレッドの core だけが表示する。
  void TickBlockingProgress();
  /// 読みの途中でも `PvInterval` ごとの進捗表示が出るようにした solver を作る。
  memo_exact::ExactSolver MakeMemoExactSolver(std::uint64_t read_limit,
                                              memo_exact::Rule rule = memo_exact::Rule::kAirSqValid) override;
  bool RootHasNoShorterMemoMate(Node& n, PvConstructionSession& session, int len);
  /// 根 OR `n` で選んだ手と同手数の witness を組める別の手を1つ探し、その手から始まる witness を返す。
  /// 修復は選んだ witness の上だけで行うため、同じ frontier で止まった後に別の手の側も1段だけ修復する。
  PvNodePtr<const PvWitnessNode> FindEqualRootAlternative(Node& n,
                                                          PvConstructionSession& session,
                                                          const MateResolution& selected);
  // RefinePvConstruction の反復を工程ごとに分けた関数。
  void PrepareRefinementSlice(ConstructPvFrame& f, RefinementIteration& it);
  RefinementFlow RunRefinementShortenStage(ConstructPvFrame& f, RefinementIteration& it);
  RefinementFlow ReconstructRefinementRoot(ConstructPvFrame& f, RefinementIteration& it);
  RefinementCandidateVerdict EvaluateRefinementCandidate(ConstructPvFrame& f, RefinementIteration& it);
  RefinementFlow AdoptRefinementCandidate(ConstructPvFrame& f,
                                          RefinementIteration& it,
                                          const RefinementCandidateVerdict& v);
  void ReconstructStrictDisplayAfterRefinement(ConstructPvFrame& f);
  void MeasureAndSeedCertificates(ConstructPvFrame& f);
  std::optional<MovesFromRoot> FinishPvConstruction(ConstructPvFrame& f);
  // FinishPvConstruction の工程。`bool` を返す関数は、確定した表示を `result` へ書いたとき true を返す。
  bool ComposePartialInterpositionDisplay(ConstructPvFrame& f, std::optional<MovesFromRoot>& result);
  /// `max_len` を超える表示候補は探さない。`avoid` があれば、その作り直し方に従い、今の手順と同じ手数の候補も
  /// 受け付ける。
  bool SearchDisplayOnlyShortCandidates(ConstructPvFrame& f,
                                        std::optional<MovesFromRoot>& result,
                                        std::size_t max_len = std::numeric_limits<std::size_t>::max(),
                                        Move forced_root = MOVE_NONE,
                                        const AirFutileAvoidance* avoid = nullptr);
  /// 根のメモ定義の最短手数が表示候補の手数と分かれば、反復の前にその手数の表示候補を探す。
  bool SearchMemoShortDisplay(ConstructPvFrame& f, std::optional<MovesFromRoot>& result);
  void TracePvSelectionCandidate(Node& n,
                                 bool trace_enabled,
                                 const char* phase,
                                 std::uint64_t generation,
                                 const MateResolution& result,
                                 const MovesFromRoot& pv,
                                 bool valid,
                                 bool accepted,
                                 const std::optional<NodeValue>& previous);
  void UpdateWitnessReconstructReady(PvConstructionSession& session,
                                     std::optional<MovesFromRoot>& last_successful_pv,
                                     std::optional<MateResolution>& selected_root_result,
                                     bool& selected_line_validated,
                                     bool& continuation_active);
  void EnablePvContinuation(std::optional<MovesFromRoot>& last_successful_pv,
                            bool& continuation_active,
                            bool validated);
  std::optional<MateResolution> ReconstructStrictDisplay(Node& n,
                                                         MateLen max_len,
                                                         PvConstructionSession& session,
                                                         std::optional<MovesFromRoot>& last_successful_pv,
                                                         bool& strict_display_reconstruct_attempted);
  void ArmCompletedPvNodeEnd(bool completed_pv_work_cap,
                             std::atomic<std::uint64_t>* shared_completed_node_end,
                             PvConstructionSession& session);
  void UpdateStrictZeroSelection(MateLen max_len,
                                 Node& n,
                                 PvConstructionSession& session,
                                 std::optional<MovesFromRoot>& last_successful_pv,
                                 std::optional<NodeValue>& selected_root_update,
                                 bool& selected_line_validated,
                                 bool& selected_strict);
  std::optional<MovesFromRoot> TryLengthFirstPv(const std::vector<Move>* root_baseline,
                                                MovesFromRoot* audited_root_pv,
                                                std::shared_ptr<const PvLengthFirstReceipt>* length_first,
                                                const PvValidator& validator,
                                                Node& n,
                                                PieceCount* selected_unused,
                                                PvConstructionSession& session,
                                                std::optional<MovesFromRoot>& last_successful_pv);
  bool FinalizeRestoringDisplay(bool final_restoring_loop_display,
                                std::shared_ptr<const PvOrdinaryRuleResult>* ordinary_result,
                                const PvValidator& validator,
                                Node& n,
                                PieceCount* selected_unused,
                                PvConstructionSession& session,
                                std::optional<MovesFromRoot>& last_successful_pv,
                                std::optional<NodeValue>& selected_root_update,
                                bool& restoring_attempted);
  void ExportOrdinaryPvResult(std::shared_ptr<const PvOrdinaryRuleResult>* ordinary_result,
                              const PvValidator& validator,
                              Node& n,
                              PvConstructionSession& session,
                              std::optional<MovesFromRoot>& last_successful_pv,
                              std::optional<NodeValue>& selected_root_update,
                              std::optional<MateResolution>& selected_root_result);
  bool HasReachedRefinementGoal(const PvValidator& validator,
                                Node& n,
                                std::optional<MovesFromRoot>& last_successful_pv,
                                std::optional<NodeValue>& selected_root_update);
  void CapturePvStopCertificate(std::optional<MovesFromRoot>* completed_on_stop,
                                const PvValidator& validator,
                                Node& n,
                                MateLen max_len);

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
  /// 初回とrootの追加node上限を共有する。全体stop・時間制限は変更しない。
  static std::uint64_t PublishCompletedPvNodeEnd(std::atomic<std::uint64_t>* shared, std::uint64_t node_end);
  TimePoint RemainingPvTimeMs() const override;
  std::uint64_t RemainingPvWork() const override;
  std::optional<std::uint64_t> completed_pv_node_end_;
  bool completed_pv_shorten_active_ = false;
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
  CertifiedRepairState certified_repair_state_;
  /// ShortenMate の証明の保存だけが使う状態。
  ShortenStoreState shorten_store_;
  std::shared_ptr<PvMemoryBudget> pv_memory_budget_;  // sessionを越えて所有中のPV概算を数える。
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
  bool recompare_nonzero_unused_seeds_{false};
  /// 厳密な表示の再構築(`ReconstructStrictDisplay`)の間だけ使う、根の深さと手数の上限。
  struct StrictDisplayState {
    bool reconstruct{false};
    Depth root_depth{};
    MateLen upper{MateLen::Zero()};
  } strict_display_;
  std::function<bool()> certified_seed_recompare_consume_;
  bool StrictDisplayReconstructing() const override { return strict_display_.reconstruct; }
  CertifiedRepairState& CertifiedRepair() override { return certified_repair_state_; }
  std::function<bool()>& CertifiedSeedRecompareConsume() override { return certified_seed_recompare_consume_; }
  ShortenStoreState& ShortenStore() override { return shorten_store_; }
  PvCoreUndoState SaveUndoState() const override {
    return {pv_stop_check_count_, inc_flag_, certified_repair_state_, root_moves_};
  }
  void RestoreUndoState(PvCoreUndoState&& state) override {
    pv_stop_check_count_ = state.pv_stop_check_count;
    inc_flag_ = state.inc_flag;
    certified_repair_state_ = std::move(state.certified_repair_state);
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
  bool ProbeVirtualCaptureDrops(Node& n,
                                const std::vector<ResolveCandidate>& candidates,
                                bool on_pv,
                                PvConstructionSession& session) override {
    return shorten_.ProbeVirtualCaptureDrops(n, candidates, on_pv, session);
  }
  bool IsShortenStoppedOrMemoryLimitHit(PvConstructionSession& session) override {
    return shorten_.IsShortenStoppedOrMemoryLimitHit(session);
  }
  std::optional<MateResolution> LookupCertifiedRepairSeed(const Node& n, MateLen max_len) const override;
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
  std::size_t CoreBytes() const override { return sizeof(SearchCore); }
  tt::SearchResult SearchIsolatedProbe(Node& n,
                                       SearchThresholds thresholds,
                                       MateLen len,
                                       IsolatedProbeBudget& budget) override;
  friend class SearchCorePvLookupTest;
  friend class ResolveFailureReproveTest;
  friend class SearchCoreUndoGcTest;
  friend class SearchCoreCoverageTest;
  friend class SearchCoreInvalidInterpositionTest;

  /// `max_len == 1` のOR局面を高速1手詰ルーチンで解き、親子を TT へ保護付きで保存する。
  std::optional<LookupEntry> TryStoreOnePlyMate(Node& n, MateLen max_len, Move* mate_move = nullptr) override;

  void StoreResolveMateEntry(const Node& n,
                             MateLen resolved_len,
                             Move move,
                             const tt::SearchResult& result,
                             const LookupEntry& lookup_entry,
                             bool pv_chain_complete = false) override;

  /// ResolveMate の結果を現局面へ書き戻す。
  void StoreNodeValue(const Node& n,
                      Move move,
                      const NodeValue& update,
                      bool pv_chain_complete = false,
                      bool replace_complete = false) override;

  void StoreProvenLookup(const Node& n, const LookupEntry& lookup_entry, Move move, bool is_protected = true);

  /// ResolveMate 中の探索結果を TT へ保存する（1手詰め終端子も合わせて書く）。
  tt::SearchResult StoreResolveMateSearchResult(const Node& n, const tt::SearchResult& result);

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

  /// TT の entry から PV 用の値を選ぶ。
  /// protected は手数と駒余りが同じ entry の tie-break に使う。
  std::optional<LookupEntry> LookupBestEntry(const Node& n, bool resolved_from_protection = true) const override;

  /// `move` 後の局面について、局面を進めずに TT の entry から PV 用の値を選ぶ。
  /// protected は手数と駒余りが同じ entry の tie-break に使う。
  std::optional<LookupEntry> LookupBestEntryAfter(const Node& n,
                                                  Move move,
                                                  bool resolved_from_protection = true) const override;
  /// `move` 後の局面と同じ持駒の詰みの entry が、今のPV保護世代で保護されているか。
  bool HasExactProtectedProofAfter(const Node& n, Move move) const override;

  /// `move` 後について、同一持駒の保護済み証明だけを返す。
  std::optional<LookupEntry> LookupProtectedEntryAfter(const Node& n, Move move) const override;
  /// `LookupProtectedEntryAfter` のうち、TT と完成証明書だけを見る部分。
  std::optional<LookupEntry> LookupProtectedEntryAfterInTt(const Node& n, Move move) const;
  /// 完成済みentryに隠れた短い保護proofを記録する。`result` は直前に `n` へ保存した値。
  void RecordHiddenShortProof(const Node& n, const tt::SearchResult& result);
  /// `board_key`・`current_hand` に使える、記録済みの最短の隠れた保護proofを返す。
  std::optional<LookupEntry> LookupHiddenShortProof(Key board_key, Hand current_hand) const override;

  /// 現在局面から、指定手数の完成済み PV 鎖だけを参照する。
  std::optional<LookupEntry> LookupCompletePvEntry(const Node& n, MateLen len, bool exact_len = true) const override;

  /// 現在の持駒で使え、今のPV保護世代で保護された詰みの entry を、TT の取得結果に対応付けて取得する。
  std::optional<LookupEntry> LookupProtectedResolveMateEntry(const Node& n,
                                                             const tt::SearchResult& result,
                                                             MateLen max_len) const override;

  /// 診断・root無駄合判定用の候補の値を、千日手の判定、保護済みの証明、完成した証明書で上書きする。
  void LookupResolveCandidatesFromTt(Node& n,
                                     std::vector<ResolveCandidate>& candidates,
                                     PvConstructionSession& session) override;

  bool SearchAndUpdateCandidates(Node& n,
                                 std::vector<ResolveCandidate>& candidates,
                                 MateLen child_max_len,
                                 PvConstructionSession& session) override;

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
                                 std::uint64_t& stage_start_nodes);

  // KomoringHeights が所有する参照。
  RootMoves& root_moves_;
  InterpositionStage interposition_{*this};
  ResolveStage resolve_{*this, interposition_};
  ShortenStage shorten_{*this, interposition_};
  CertifiedStage certified_{*this, interposition_};

  bool is_main_thread_;
  bool is_gc_thread_;
  bool explore_to_len_{false};  ///< `SearchWithinNodes` の `explore_to_len`
  /// メモ定義の打合の判定で手順を作り直している間か。保持した完成証拠は通常の打合の判定で作ったものなので使わない。
  bool memo_exact_probe_running_{false};
  bool keep_proven_on_gc_{false};
  bool pre_pv_proof_shortened_{false};
  std::uint32_t pv_construction_iteration_;
  std::uint32_t pv_iteration_extend_max_{kDefaultPvIterationExtendMax};
  std::uint32_t tca_reset_min_depth_{kDefaultTcaResetMinDepth};
  BusyTable* busy_table_{nullptr};  ///< 非所有。nullptr なら無効
  bool enable_pv_length_first_{true};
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
