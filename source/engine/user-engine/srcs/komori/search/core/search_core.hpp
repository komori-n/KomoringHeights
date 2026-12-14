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

/// `SearchCore::ResolveInterpositionDetours` の結果。診断行と test で使う。
struct DetourResolveStats {
  std::uint32_t walked{0};    ///< 通常TTの証明を辿った手数
  std::uint32_t branches{0};  ///< 取られる合駒の代わりに次点の応手から辿り直した回数
  std::uint32_t targets{0};   ///< 解き直した合駒の後の局面の数
  std::uint32_t proven{0};    ///< 専有TTで通常TTより短い詰みが出た数
  std::uint32_t exported{0};  ///< 証明木を写し終えた数
  std::uint64_t stored{0};    ///< 通常TTへ書いた局面の数
  std::uint64_t nodes{0};
  std::uint64_t peak_set_bytes{0};       ///< 写しの局面集合の領域の概算の最大
  std::uint32_t set_byte_limit_hits{0};  ///< 局面集合の領域の上限で写しを打ち切った数
};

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

class alignas(64) SearchCore {
  friend struct ReturnedMateAccess;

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

  /// 非終端Vの独立有限探索。実捕獲状態/補正状態は別々に渡す。
  std::optional<PvProofCertificate> ReadFinitePvVirtualProof(
      Node& n,
      MateLen actual_cap,
      const std::function<bool()>& consume,
      std::uint64_t time_ms,
      std::uint64_t requested_node_limit,
      std::uint64_t requested_read_limit,
      CertifiedRepairProbe& status,
      tt::TranspositionTable* guide_table = nullptr,
      std::unique_ptr<tt::TranspositionTable>* private_table = nullptr,
      std::optional<MateLen> rule_max_len = std::nullopt,
      bool expanded_budget = false,
      bool independent_leaf = false);

  /// 完成Hを保全し、一段・有限件のVを共通有限枠で取得する。
  std::shared_ptr<const PvRuleProofNode> ReadOneLevelPvRule(Node& n,
                                                            const PvNodePtr<const PvProofCertificateNode>& actual,
                                                            const std::shared_ptr<const PvRuleProofNode>& previous,
                                                            MateLen max_len,
                                                            const std::function<bool()>& consume,
                                                            std::uint64_t time_ms,
                                                            std::uint64_t node_limit,
                                                            std::uint64_t read_limit,
                                                            PvOneLevelStatus& status,
                                                            std::size_t request_limit = 1);

  /// 実捕獲直後の完成native Hから、max_len以下の完成Rを有限枠で構成する。未知はnullptrで元のHを保つ。
  /// nesting>0なら内側の合駒の捕獲直後Rと補正Rも同じ有限枠で1段ずつ組む。
  std::shared_ptr<const PvRuleProofNode> ReadVirtualNativeRule(
      Node& n,
      const PvNodePtr<const PvProofCertificateNode>& native,
      MateLen max_len,
      const std::function<bool()>& consume,
      PvWorkBudget::Share budget,
      std::uint64_t& spent_reads,
      const char*& reason,
      int nesting = 0,
      std::unique_ptr<tt::TranspositionTable>* leaf_table = nullptr);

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

  bool DiagnosticOutputEnabled() const { return reporter_ && reporter_->DiagnosticOutputEnabled(); }

  /// reporter が無いときは何も出力しない。
  DiagMessageStream DiagStream() const {
    return reporter_ ? reporter_->DiagStream() : DiagMessageStream{nullptr, SearchState{}};
  }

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
                                                    std::optional<std::uint64_t> undo_byte_end = std::nullopt);

  /// OR局面 `n` の自局面の証明に保存された pv_move。合法な王手でなければ `MOVE_NONE`。
  /// 子の lookup は局面を渡さないので pv_move を戻せず、GCで玉方局面の証明が消えると手の選択の材料が残らない。
  Move LookupOwnPvMove(const Node& n);
  /// `n` の自局面の詰み手数。証明が無ければ `std::nullopt`。
  std::optional<MateLen> LookupOwnProvenLen(const Node& n);
  /// OR局面 `n` で `move` を指した後のANDの詰み手数。ANDの証明がTTに無ければ、全ての受けの後のORの証明
  /// （1手詰めを含む）から組み立てる。TTには書かない。`n` は呼出し前後で同状態。
  std::optional<MateLen> ProvenLenAfter(Node& n, Move move);
  /// OR局面 `n` で `move` を指した後の受けのうち、受けの後のORに証明も1手詰めも無いもの。ANDの証明があれば空。
  /// ANDの不詰がTTにあるか深さの上限に届くなら `std::nullopt`。`n` は呼出し前後で同状態。
  std::optional<std::vector<Move>> UnprovenRepliesAfter(Node& n, Move move);

  /// `n` の持駒で使える通常TTの詰みentryを取り除く。取り除いた数を返す。
  std::uint32_t InvalidateTtProven(const Node& n) { return tt_.InvalidateProven(n); }
  void StoreTt(const Node& n, const tt::SearchResult& result) { tt_.Store(n, result); }
  /// 以後の通常 TT の書込みを取り消せるよう記録する。他 thread が書き込まない区間だけで使う。
  /// 前の区間が GC の延期で止まっていたら、区間を開く前にその GC を済ませる。
  void BeginTtWriteUndo();
  void CommitTtWriteUndo() { tt_.CommitWriteUndo(); }
  void RollbackTtWriteUndo() { tt_.RollbackWriteUndo(); }
  tt::TranspositionTable::WriteUndoMark MarkTtWriteUndo() const { return tt_.MarkWriteUndo(); }
  /// `mark` 以後の書込みを取り消す。区間は開いたまま残す。
  void RollbackTtWriteUndoTo(const tt::TranspositionTable::WriteUndoMark& mark) { tt_.RollbackWriteUndoTo(mark); }
  /// `mark` 以後の書込みを残し、`mark` へ戻す必要が無くなったことを伝える。記録の重なりを減らす。
  void CommitTtWriteUndoTo(const tt::TranspositionTable::WriteUndoMark& mark) { tt_.CommitWriteUndoTo(mark); }
  std::size_t TtWriteUndoRecords() const { return tt_.WriteUndoRecords(); }
  std::uint64_t TtWriteUndoBytes() const { return tt_.WriteUndoBytes(); }
  /// 停止の判定から次の判定までに積む取消しの記録の件数の上限。探索は展開 1 回の子の参照（合法手の最大 593）と、
  /// 停止してから戻る間の深さの上限（`kMaxDepthFromRoot`）ぶんの結果の書込みを積む。
  static constexpr std::uint64_t kTtWriteUndoStepRecords = 16384;
  /// 取消しの記録が `kTtWriteUndoStepRecords` 件増えるまでに、取消しの区間が確保する領域の最大（byte）。
  std::uint64_t TtWriteUndoPeakBytes() const { return tt_.WriteUndoPeakBytesAfter(kTtWriteUndoStepRecords); }
  /// 開いている取消しの区間がGCの延期で止まっているなら true。
  bool UndoGcStopped() const { return undo_gc_stop_ && tt_.RegularGcDeferred(); }
  /// 呼出しthreadで取消しの区間が開いているなら true。
  bool TtWriteUndoActive() const { return tt_.WriteUndoActive(); }

  /// 共有停止と局所停止のどちらかが成立していれば true
  bool ShouldStop();
  /// `ShouldStop()` をk回続けて呼ぶ場合に全て偽になると確定できるときだけ、呼出し数をk進めて真を返す。
  /// 偽（逐次判定が必要）のときは状態を変えない。call数を数える局所予算が有効な間は常に偽。
  bool TryShouldNotStopBatch(std::uint64_t count);
  /// 共有停止（外部stop・時間・node上限・解発見・整合性失敗）。全スレッドで共有する monitor を見る。
  bool ShouldStopShared();
  /// 詰み探索の `ShouldStop()` がPV専用の停止条件を読み飛ばしてよい状態か。
  bool IsOrdinaryStopState() const;
  /// 巻き戻した探索を含めた累計 node 数。手順構築全体の上限（`PvWorkBudget::TotalScope`）はこれで数える。
  std::uint64_t TotalPvNodes() const { return monitor_.NodeCount() + monitor_.RolledBackCount(); }
  /// 診断設定 `diag_pv_work_limits` を反映した手順構築全体の node 上限。
  std::uint64_t PvTotalNodeLimit() const;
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
  void PopExpansion();
  LocalExpansion& GetTopExpansion() { return expansion_stack_.back().GetExpansion(); }

  /// 確定済みの AND 根候補から無駄合を除外する。判定に必要な探索結果が揃っていれば true。
  bool FilterRootRedundantInterpositions(Node& n);

  /// 直近の `ConstructPv` の終了理由と修復予算の到達状況。`unused` と `terminal` は呼び出し側が埋める。
  const PvQualityInfo& LastPvQuality() const { return last_pv_quality_; }

  /// `n` からの PV suffix を構築する。
  std::optional<MovesFromRoot> ConstructPv(Node& n,
                                           const PvConstructionRequest& request,
                                           const PvConstructionOutputs& outputs = {});

  // ConstructPv の段階関数。局所変数は引数で受け取る。
  // 予算 scope（作業予算、メモリ予算、canonical pool）を順に用意する。失敗したら false を返す。
  bool BeginPvConstructionScopes(PvConstructionScopes& scopes);
  // ConstructPv の初回構築・fallback seed・表示用予約の段。
  std::optional<MateResolution> RunInitialResolveMate(Node& n,
                                                      const PvConstructionRequest& request,
                                                      PvConstructionSession& session,
                                                      TimePoint& stage_start_time,
                                                      std::uint64_t& stage_start_nodes);
  /// 詰む手順 `seed` の末尾から、ResolveMate と同じ値で witness を組む。玉方局面で手順外の受けの方が長ければ、
  /// その枝だけを組み直して手順を切り替える。組めなければ nullopt。
  std::optional<MateResolution> ResolveSeedLineWitness(Node& n,
                                                       const MovesFromRoot& seed,
                                                       PvConstructionSession& session);
  /// 受け `target` が `len` 手以内で詰むかを `node_limit` node まで探す。詰めば `target` の値を更新して true。
  bool ProveSeedLineReplyWithin(Node& n, ResolveCandidate& target, MateLen len, std::uint64_t node_limit);
  /// 同長の先頭の受け `target` を2手短く証明し直す。縮めば true。縮まない確認は session に記録して繰り返さない。
  bool ShortenTiedReply(Node& n, ResolveCandidate& target, PvConstructionSession& session);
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
  /// 読みの途中でも `PvInterval` ごとの進捗表示が出るようにした solver を作る。
  memo_exact::ExactSolver MakeMemoExactSolver(std::uint64_t read_limit,
                                              memo_exact::Rule rule = memo_exact::Rule::kAirSqValid);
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
  /// `defense` を `capture` で取り、取った駒を攻方持駒から除いた局面を `max_len` 手以内で有限探索する。
  /// 詰みがあれば TT へ残し true（既存の長い証明や打切り時は短縮で探索）。
  /// `proven_len` には、上限を超えた証明も含めて、返した局面で得た証明の最短の手数を入れる。
  bool ReadReturnedMateAs(detail::ReturnedMateKind<ReturnedMateRead::kCaptureFree>,
                          Node& n,
                          Move defense,
                          Move capture,
                          MateLen max_len,
                          PvConstructionSession& session,
                          std::optional<MateLen>* proven_len = nullptr);
  /// `drop` を `capture` で取った局面が、取り駒を返した局面のメモ定義の手数(`max_len` 以下)で詰まず、
  /// 打合以外の応手がどれもその手数より短く詰むと読み切れれば true。
  bool ReadReturnedMateAs(detail::ReturnedMateKind<ReturnedMateRead::kMemoRefutesCaptured>,
                          Node& n,
                          Move drop,
                          Move capture,
                          MateLen max_len);
  /// 打合 `drop` を最短に詰む捕獲(`max_len` 手以内)のどれでも、取り駒を返すと同じ手数で詰まないと読み切れれば true。
  /// メモ定義では T(P) < T(P返却) なので有効合である。
  bool CapturedPieceShortensMate(Node& n, Move drop, MateLen max_len);
  /// `drop` を `capture` で取った局面が、メモ定義で `len` 手以内に詰むと読めれば true。
  bool ReadReturnedMateAs(detail::ReturnedMateKind<ReturnedMateRead::kMemoConfirmsProof>,
                          Node& n,
                          Move drop,
                          Move capture,
                          MateLen len);
  /// `drop` を `capture` で取り、取った駒を返した局面で使える詰みの TT entry を消す。
  void InvalidateReturnedProof(Node& n, Move drop, Move capture);
  /// 打合 `drop` を王手で取る手それぞれについて `ReturnedMateRead::kCaptureFree` で読む。`first_capture`
  /// があれば先に調べる。 どれかで詰みが見つかれば true。捕獲後の上界がTTに無い打合や、上界が除外に足りない打合に使う。
  bool ReadReturnedMateAs(detail::ReturnedMateKind<ReturnedMateRead::kAnyCaptureFree>,
                          Node& n,
                          Move drop,
                          std::optional<Move> first_capture,
                          MateLen max_len,
                          PvConstructionSession& session);
  /// 王手駒の仮想捕獲で無効合を決める打合 `drop` について、王手駒で取り駒を返した局面を `max_len`
  /// 手以内で有限探索する。 詰みが見つかれば true。見つけた詰みはTTに残り、MarkInvalidInterpositions
  /// の仮想捕獲の判定に使われる。
  bool ReadReturnedMateAs(detail::ReturnedMateKind<ReturnedMateRead::kVirtualCaptureFree>,
                          Node& n,
                          Move drop,
                          MateLen max_len,
                          PvConstructionSession& session);
  /// 先頭の応手が僅差の最長なら、次点より短く詰むかを確かめる。縮められれば先頭の応手を更新して true。
  bool VerifyNarrowLongestDefense(Node& n,
                                  std::vector<ResolveCandidate>& candidates,
                                  PnDn probe_thpn_max,
                                  PvConstructionSession& session);
  /// 分類probeを行うAND(`on_pv`)で、仮想捕獲で無効合を決める打合の取り駒を返した局面を有限探索する。
  /// 詰みが見つかれば true。中断したら false で、呼出側が中断を確かめる。
  bool ProbeVirtualCaptureDrops(Node& n,
                                const std::vector<ResolveCandidate>& candidates,
                                bool on_pv,
                                PvConstructionSession& session);
  /// 分類probeを行うAND(`on_pv`)で、無効合の印が付いた打合のうち、取った駒が詰みを短くするものを探す。
  /// 捕獲後の局面を全応手で詰ませる手数以内に、取り駒を返した局面が合駒を省いても、またはメモ定義でも
  /// 詰まない打合を記録し、記録があれば true。`include_merged` なら合流の印の付いた打合も調べる。
  bool ProbeCaptureDependentDrops(Node& n,
                                  const std::vector<ResolveCandidate>& all_candidates,
                                  bool on_pv,
                                  PvConstructionSession& session,
                                  bool include_merged = false);
  struct MemoDropJudgment {
    bool valid{false};
    bool invalid_len_shortened{false};
  };
  /// 打合の後の局面 `n` で、`to` の駒を取る手をメモ定義の厳密探索で `upper` 手以内に解いて打合を判定する。
  /// 判定した手数は session に記録する。読みの上限で決まらなければ両方 false を返す。
  MemoDropJudgment JudgeDropByMemoDefinition(Node& n,
                                             std::uint64_t key,
                                             Square to,
                                             PieceType captured,
                                             int upper,
                                             PvConstructionSession& session);
  /// 仮想捕獲で有効合とした打合 `drop` を、捕獲後の詰みを根からの地平まで探すメモ定義の厳密探索で判定し直す。
  /// 無効合なら捕獲と捕獲後の手数を session に記録して true を返す。
  bool JudgeVirtualValidDropByMemoDefinition(Node& n, Move drop, PvConstructionSession& session);
  /// 打合以外の応手のうち TT で詰む手について、メモ定義の詰み手数の最大+1。厳密探索で求めた手がなければ nullopt。
  std::optional<int> MemoNonDropReplyLen(Node& n,
                                         const std::vector<ResolveCandidate>& candidates,
                                         PvConstructionSession& session);
  /// 打合の後の局面 `n` で `capture` を指し、取り駒を返した局面がメモ定義で `cap` 手以内に詰めばその手数を返す。
  std::optional<int> ReadReturnedMateAs(detail::ReturnedMateKind<ReturnedMateRead::kMemoLen>,
                                        Node& n,
                                        Move capture,
                                        PieceType captured,
                                        int cap,
                                        PvConstructionSession& session);
  /// 打合の後の局面 `n` で `capture` を指し、取り駒を返した局面がメモ定義で `len` 手以内に詰まないと
  /// 読み切れれば true。
  bool ReadReturnedMateAs(detail::ReturnedMateKind<ReturnedMateRead::kMemoExceeds>,
                          Node& n,
                          Move capture,
                          PieceType captured,
                          int len,
                          PvConstructionSession& session);
  /// ProbeVirtualCaptureDrops と ProbeCaptureDependentDrops を両方行い、どちらかが true なら true。
  bool ProbeInterpositionDrops(Node& n,
                               const std::vector<ResolveCandidate>& candidates,
                               const std::vector<ResolveCandidate>& all_candidates,
                               bool on_pv,
                               PvConstructionSession& session);
  /// 保護済みか未解決の先頭 `candidate` が PV の応手なら、TryCertifiedAndRepair の上界を親へ返す。
  std::optional<MateShortening> RepairExpectedAndFront(Node& n,
                                                       const ResolveCandidate& candidate,
                                                       MateLen max_len,
                                                       PvConstructionSession& session,
                                                       const PvWitnessNode* expected_witness,
                                                       bool* selection_changed);
  /// `n` から通常TTの証明を辿り、合駒を取って戻る長い迂回（`IsInterpositionDetour`）の合駒の後を専有の空TTで解き、
  /// 通常TTより短い詰みなら証明木を通常TTへ写す。局面数は `detour_nodes` と `detour_session_nodes` までで、
  /// `pv_nodes` には数えない。手順構築が手順の entry を保護する前に呼ぶ。
  DetourResolveStats ResolveInterpositionDetours(Node& n);
  /// `n`（合駒の後のOR）を専有の空TTで `budget` の枠内で解き、通常TTより短ければ証明木を通常TTへ写す。
  void ResolveDetourAfterInterposition(Node& n, PvWorkBudget::Share& budget, DetourResolveStats& stats);
  /// 根の手順構築で最長の応手が次点より大きく長ければ、ANDを次点の手数+1以内で有限探索する。
  /// 詰めば all_candidates の評価をTTから引き直して true。見つけた詰みはTTに残る。
  bool ProbeWideLongestDefense(Node& n,
                               const std::vector<ResolveCandidate>& candidates,
                               std::vector<ResolveCandidate>& all_candidates,
                               PvConstructionSession& session);
  /// ANDの短縮で調べる応手の順。並列のpost_adoption_extra_shorten中は、同順位なら完成手順に沿う応手を先にする。
  bool PreferShortenAndWork(const ResolveCandidate& lhs,
                            const ResolveCandidate& rhs,
                            const PvConstructionSession& session,
                            const PvWitnessNode* expected_witness) const;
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
  void StopForPvHistoryFailure();
  /// 初回とrootの追加node上限を共有する。全体stop・時間制限は変更しない。
  static std::uint64_t PublishCompletedPvNodeEnd(std::atomic<std::uint64_t>* shared, std::uint64_t node_end);
  TimePoint RemainingPvTimeMs() const;
  std::uint64_t RemainingPvWork() const;
  std::optional<std::uint64_t> completed_pv_node_end_;
  bool completed_pv_shorten_active_ = false;
  std::optional<std::uint64_t> pv_node_end_;
  /// `SearchWithinNodes` の探索を止める、取消しの区間の領域の上限（byte）。
  std::optional<std::uint64_t> undo_byte_end_;
  // 専有TTだけの決定論的GC。共有monitorの保存GC状態は変更しない。
  std::optional<std::uint64_t> private_gc_next_nodes_;
  std::uint64_t private_gc_count_{};
  bool private_gc_pressure_stop_{false};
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
  // 専有refinementだけの取得ヒント。達成した線形手順は後続の全H/R readerで再認証する。
  std::optional<MateLen> optional_pv_refinement_max_len_;
  CertifiedRepairState certified_repair_state_;
  /// ShortenMate の証明の保存だけが使う状態。
  struct ShortenStoreState {
    // 同一持駒の完成済みentryが受け付けなかった、より短い保護proof。手順構築1回分だけ保持する。
    // TTの完成鎖は変えず、ResolveMateの子候補値としてだけ戻し、全応手の再構築で手順を作り直す。
    std::unordered_multimap<Key, tt::SearchResult> hidden;
    // 根の改善ResolveMateがshortenの上界へ届かず再構築する間だけ、`hidden` を子候補値へ戻す。
    bool use_hidden{false};
    // 僅差の最長応手の確認中だけ真。確認の証明を保護印なしで保存し、中断・失敗した確認が通常の短縮の再読を止めないようにする。
    bool unprotected{false};
  } shorten_store_;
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
  // 専有探索だけで有効。保持根は呼出中不変で、context/手数の照合後だけ使う。
  struct IsolatedCertifiedSeeds {
    const CertifiedRepairState* source{nullptr};
    std::uint64_t hits{};
  } isolated_seeds_;
  // ComposeProbeVirtualRule が使う仮想証明台帳。製品の通常経路（normal_rule）でも使う。
  // 初回使用時に作られ、ConstructPv 開始時に通常予算が有効なら reset、終了時に退避値へ戻す。
  std::shared_ptr<PvVirtualProofLedger> virtual_proof_ledger_;
  std::optional<MateResolution> LookupCertifiedRepairSeed(const Node& n, MateLen max_len) const;
  std::optional<PvProofCertificate> LookupCompletedPvDefense(const Node& current,
                                                             MateLen limit,
                                                             PvConstructionSession& session,
                                                             bool allow_unhinted);
  bool AuditCertifiedReselection(Node& n,
                                 MateResolution& candidate,
                                 const MateResolution& previous,
                                 PvConstructionSession& session);
  bool ConfirmCertifiedDefenseSelection(Node& n,
                                        Move chosen,
                                        MateLen length,
                                        Move previous,
                                        const PvProofCertificate& completed_previous,
                                        PvConstructionSession& session);
  /// 認証済み修復の probe。入力は context にまとめ、導出値は本関数が埋める。
  CertifiedRepairProbe ProbeCertifiedRepair(Node& n,
                                            const CertifiedRepairProbeContext& request,
                                            const std::function<bool()>& consume_input,
                                            std::unique_ptr<tt::TranspositionTable> private_table = nullptr);
  // ProbeCertifiedRepair の専有TTでの探索。probeをそのまま返すべきときtrueを返す。
  bool RunProbeIsolatedSearch(Node& n,
                              const CertifiedRepairProbeContext& ctx,
                              CertifiedRepairProbe& probe,
                              std::unique_ptr<SearchCore>& local_core);
  // 専有TTの圧力停止を確認し、停止していればprobeへ理由と復元状態を記録してtrueを返す。
  bool ProbePrivatePressureStopped(Node& n,
                                   const CertifiedRepairProbeContext& ctx,
                                   const SearchCore& local_core,
                                   CertifiedRepairProbe& probe);
  std::uint64_t ProbeCountedNodes(const CertifiedRepairProbeContext& ctx) const;
  TimePoint ProbeElapsed(const CertifiedRepairProbeContext& ctx) const;
  // ProbeCertifiedRepair の途中。親が保持する完成owner/子の完成Hと全AND応手を比較する。
  // probeをそのまま返すべきときtrueを返す。
  bool CompareAllAndDefenses(Node& n,
                             const CertifiedRepairProbeContext& ctx,
                             const std::function<std::optional<Move>(const Node&)>& local_guide,
                             CertifiedRepairProbe& probe,
                             std::uint64_t& owner_pool_reads);
  // ProbeCertifiedRepair の後半。完成Hから規則証明Rを合成してprobeへ載せる。
  void ComposeProbeVirtualRule(Node& n,
                               const CertifiedRepairProbeContext& ctx,
                               CertifiedRepairProbe& probe,
                               std::unique_ptr<SearchCore>& local_core,
                               PvProofCertificateReadStatus& status,
                               std::uint64_t& rule_diagnostic_reads);
  std::optional<MateResolution> RepairSelectedOrCandidates(Node& n, PvConstructionSession& session);
  bool RepairDeferredOrProposals(Node& n, PvConstructionSession& session);
  bool RepairSelectedDeepOrNodes(Node& n, PvConstructionSession& session);
  /// 子で採ったRの短縮量 `improvement` を親 `expected` へ伝える。親でも採れたら短縮量を更新して true を返す。
  bool PropagateCertifiedImprovement(Node& n,
                                     PvConstructionSession& session,
                                     const PvWitnessNode* expected,
                                     const PvWorkBudget::Share& work,
                                     MateLen& improvement);
  std::optional<MateShortening> CertifiedBoundForParent(const Node& n,
                                                        const CertifiedRepairOutcome& outcome,
                                                        MateLen max_len,
                                                        std::uint64_t logical_node_limit,
                                                        std::optional<Move> forced = std::nullopt);
  CertifiedRepairOutcome TryCertifiedAndRepair(Node& n,
                                               MateLen max_len,
                                               PvConstructionSession& session,
                                               const PvWitnessNode* expected_witness,
                                               std::optional<Move> forced_root_move = std::nullopt);
  friend class SearchCorePvLookupTest;
  friend class ResolveFailureReproveTest;
  friend class SearchCoreUndoGcTest;
  friend class SearchCoreCoverageTest;
  friend class SearchCoreInvalidInterpositionTest;

  /// TT 上の証明から最短・駒余り最小の手順を確定する再帰処理の入口。
  std::optional<MateResolution> ResolveMate(Node& n, MateLen max_len, PvConstructionSession& session);

  /// `max_len == 1` のOR局面を高速1手詰ルーチンで解き、親子を TT へ保護付きで保存する。
  std::optional<LookupEntry> TryStoreOnePlyMate(Node& n, MateLen max_len, Move* mate_move = nullptr);

  struct ShortenResult {
    NodeValue update;
    bool selection_changed{true};
    MateShorteningKind kind{MateShorteningKind::kOrdinaryBound};
  };

  /// ResolveMate で確定した手順を前提に、より短い証明を探す短縮。
  std::optional<ShortenResult> ShortenMate(Node& n,
                                           MateLen max_len,
                                           PvConstructionSession& session,
                                           const PvWitnessNode* expected_witness);

  void StoreResolveMateEntry(const Node& n,
                             MateLen resolved_len,
                             Move move,
                             const tt::SearchResult& result,
                             const LookupEntry& lookup_entry,
                             bool pv_chain_complete = false);

  /// ResolveMate の結果を現局面へ書き戻す。
  void StoreNodeValue(const Node& n,
                      Move move,
                      const NodeValue& update,
                      bool pv_chain_complete = false,
                      bool replace_complete = false);

  void StoreProvenLookup(const Node& n, const LookupEntry& lookup_entry, Move move, bool is_protected = true);

  /// `resolution` の値を `n` に書き戻して返す。`witness_required` で witness を作れていなければ nullopt。
  std::optional<MateResolution> StoreResolution(const Node& n,
                                                Move move,
                                                const MateResolution& resolution,
                                                bool witness_required);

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
  std::optional<LookupEntry> LookupBestEntry(const Node& n, bool resolved_from_protection = true) const;

  /// `move` 後の局面について、局面を進めずに TT の entry から PV 用の値を選ぶ。
  /// protected は手数と駒余りが同じ entry の tie-break に使う。
  std::optional<LookupEntry> LookupBestEntryAfter(const Node& n, Move move, bool resolved_from_protection = true) const;
  /// `move` 後の局面と同じ持駒の詰みの entry が、今のPV保護世代で保護されているか。
  bool HasExactProtectedProofAfter(const Node& n, Move move) const;

  /// `move` 後について、同一持駒の保護済み証明だけを返す。
  std::optional<LookupEntry> LookupProtectedEntryAfter(const Node& n, Move move) const;
  /// `LookupProtectedEntryAfter` のうち、TT と完成証明書だけを見る部分。
  std::optional<LookupEntry> LookupProtectedEntryAfterInTt(const Node& n, Move move) const;
  /// 完成済みentryに隠れた短い保護proofを記録する。`result` は直前に `n` へ保存した値。
  void RecordHiddenShortProof(const Node& n, const tt::SearchResult& result);
  /// `board_key`・`current_hand` に使える、記録済みの最短の隠れた保護proofを返す。
  std::optional<LookupEntry> LookupHiddenShortProof(Key board_key, Hand current_hand) const;

  /// 現在局面から、指定手数の完成済み PV 鎖だけを参照する。
  std::optional<LookupEntry> LookupCompletePvEntry(const Node& n, MateLen len, bool exact_len = true) const;

  /// 現在の持駒で使え、今のPV保護世代で保護された詰みの entry を、TT の取得結果に対応付けて取得する。
  std::optional<LookupEntry> LookupProtectedResolveMateEntry(const Node& n,
                                                             const tt::SearchResult& result,
                                                             MateLen max_len) const;

  /// 診断・root無駄合判定用の候補の値を、千日手の判定、保護済みの証明、完成した証明書で上書きする。
  void LookupResolveCandidatesFromTt(Node& n,
                                     std::vector<ResolveCandidate>& candidates,
                                     PvConstructionSession& session);

  bool SearchAndUpdateCandidates(Node& n,
                                 std::vector<ResolveCandidate>& candidates,
                                 MateLen child_max_len,
                                 PvConstructionSession& session);

  std::optional<MateResolution> ResolveMateOr(Node& n,
                                              MateLen max_len,
                                              PvConstructionSession& session,
                                              bool require_witness);
  std::optional<MateResolution> ResolveMateOrRecompare(Node& n,
                                                       MateLen max_len,
                                                       PvConstructionSession& session,
                                                       bool require_witness);
  /// OR `n` の候補のうち読んだ量の無い値を、子を読んだ TT の値に置き換える。
  void ProbeUnreadOrCandidates(Node& n,
                               std::vector<ResolveCandidate>& candidates,
                               const std::pair<Key, std::uint64_t>& failure_key,
                               PvConstructionSession& session);
  /// TT の自局面の詰みが `kResolveShortProofLen` より長い OR `n` で、その手数以内の詰みを経路つきで探して TT へ書く。
  void StoreShortOwnProof(Node& n, MateLen max_len, PvConstructionSession& session);
  /// 先頭の候補が witness つきで `kResolveShortProofLen` 以内に詰む OR `n` で、未解決の候補がより短く詰むか探して
  /// TT と候補を更新する。更新したら true。
  bool StoreShorterOrCandidateProofs(Node& n,
                                     std::vector<ResolveCandidate>& candidates,
                                     PvConstructionSession& session);
  /// AND `n` の受けのうち TT の詰みが `max_len - 1` より長いものを、その手数以内で詰むか探して TT と候補を更新する。
  /// `max_len` より長い子の証明が resolved のまま残ると、その受けが選ばれて AND が `max_len` を超えるため。
  void StoreShortAndChildProofs(Node& n,
                                MateLen max_len,
                                std::vector<ResolveCandidate>& candidates,
                                PvConstructionSession& session);

  std::optional<MateResolution> ResolveMateAnd(Node& n,
                                               MateLen max_len,
                                               PvConstructionSession& session,
                                               bool require_witness);
  std::optional<MateResolution> ResolveMateAndRecompare(Node& n,
                                                        MateLen max_len,
                                                        PvConstructionSession& session,
                                                        bool require_witness);

  std::optional<MateShortening> ShortenMateOr(Node& n,
                                              MateLen max_len,
                                              MateLen node_max_len,
                                              PnDn probe_thpn_max,
                                              PvConstructionSession& session,
                                              const PvWitnessNode* expected_witness = nullptr,
                                              bool* selection_changed = nullptr);

  std::optional<MateShortening> ShortenMateAnd(Node& n,
                                               MateLen max_len,
                                               PnDn probe_thpn_max,
                                               PvConstructionSession& session,
                                               const PvWitnessNode* expected_witness = nullptr,
                                               bool* selection_changed = nullptr);

  std::optional<MateShortening> StoreShortenOrParent(Node& n,
                                                     ResolveCandidate& candidate,
                                                     MateLen node_max_len,
                                                     PvConstructionSession& session,
                                                     const PvWitnessNode* expected_witness);

  /// ShortenMate 全体の予算切れ、局所 slice の期限切れ、探索停止のいずれかなら true。
  bool IsShortenStopped(PvConstructionSession& session);
  /// `IsShortenStopped` に加え、PVメモリ上限到達でも true。
  bool IsShortenStoppedOrMemoryLimitHit(PvConstructionSession& session);

  /// `ShortenMateOr` の候補ループが共有する入力と状態。
  struct ShortenOrLoop {
    Node& n;
    PvConstructionSession& session;
    std::vector<ResolveCandidate>& candidates;
    const PvWitnessNode* expected_witness;
    PnDn probe_thpn_max;
    MateLen node_max_len;
    bool can_limit_one_ply_probe;
    MateLen child_max_len;  ///< 子へ渡す探索長。採用した上界で縮む。
    bool and_attempted{false};
    std::optional<MateLen> best_and_len;
    int ancestor_limit_end_ply{0};  ///< 祖先の AND から渡された、詰み終端の根からの半手数の上限。0 は上限なし。
    bool stopped_by_ancestor_limit{
        false};  ///< 手順が祖先の上限 ancestor_limit_end_ply に収まり、それ以上縮めずに止めたか。

    void NoteAndLen(MateLen len) {
      child_max_len = std::min(child_max_len, len);
      best_and_len = best_and_len ? std::min(*best_and_len, len) : len;
    }
  };

  class ShortenWriteTrial;
  /// 証明済み (`pn == 0`) 候補の処理。旧証明の再読を行う。
  void ShortenOrProvenChild(ShortenOrLoop& loop, ResolveCandidate& candidate);
  /// `resolved` でない証明済み候補を `ShortenMateAnd` で再読する。値を採用したら true。
  bool ShortenExistingProof(ShortenOrLoop& loop, ResolveCandidate& candidate);

  /// 未確定 (`pn != 0`) 候補の処理。unknown probe と、証明できた子の再読を行う。
  void ShortenOrUnknownChild(ShortenOrLoop& loop, ResolveCandidate& candidate);
  /// unknown 候補を probe する。probe を打ち切って候補を skip するなら false。
  bool ProbeUnknownChild(ShortenOrLoop& loop,
                         ResolveCandidate& candidate,
                         PnDn probe_threshold,
                         std::uint64_t node_limit,
                         std::optional<MateLen> explicit_max_len = std::nullopt);
  /// 根の改善で、証明済みの別の初手より根を縮める子の詰み手数の上限。probe はこれに無駄合の幅を足して読む。
  /// 対象外(根の改善でない、手数の比べられる証明済みの初手が無い)なら nullopt。
  static std::optional<MateLen> RootShorterProbeLen(const ShortenOrLoop& loop, const ResolveCandidate& candidate);
  /// slack超過で除外する新しい子証明を、slack内の長さ上限で読み直す。上限内の証明が得られたら true。
  bool ReprobeLongNewProof(ShortenOrLoop& loop, ResolveCandidate& candidate);
  /// 根で probe 1回の後も未解決の初手を、pn の小さい順に残りの予算内で読み足す。
  void ExtendRootUnknownProbes(ShortenOrLoop& loop);
  /// 根の未解決の初手1つを、しきい値を倍々にして配分内で probe し、証明できたら `tightened_max_len` を目標に再読する。
  /// `pending` はこの手を含め、まだ読み足していない初手の数。
  void ExtendRootUnknownProbe(ShortenOrLoop& loop,
                              ResolveCandidate& candidate,
                              std::uint64_t pending,
                              MateLen tightened_max_len);
  /// probe で新たに証明できた子を `ShortenMateAnd` で再読する。
  /// `slice_calls` があれば、親sliceが無いとき既定の候補枠で呼出回数だけ `*slice_calls` 以下とする局所sliceを
  /// 必ず作る。無ければ従来どおり、長い証明だけに既定の枠を作る。
  void ShortenNewProof(ShortenOrLoop& loop,
                       ResolveCandidate& candidate,
                       std::optional<std::uint64_t> slice_calls = std::nullopt);
  /// `ShortenNewProof` の再読本体。`ordinarily_promising` でなければ局所sliceを作る。
  void RecurseNewProof(ShortenOrLoop& loop,
                       ResolveCandidate& candidate,
                       std::optional<std::uint64_t> slice_calls,
                       bool ordinarily_promising);

  /// 先頭候補のOR子を `ShortenMateOr` で再帰的に短縮する。再帰で候補の手数が縮んだら true。
  bool ShortenCandidate(Node& n,
                        PvConstructionSession& session,
                        ResolveCandidate& candidate,
                        MateLen& child_max_len,
                        PnDn probe_thpn_max,
                        const PvWitnessNode* expected_witness,
                        bool selected_defense_shortened,
                        int ancestor_limit_end_ply);
  /// 推論で省けない応手を `ProbeOr` で調べる。停止したら false。
  bool SearchInferredDrops(Node& n, std::vector<ResolveCandidate>& candidates, PvConstructionSession& session);
  /// 選択済み合駒の比較依存を、子孫の任意短縮より先に再検証する。
  std::optional<MateShortening> RepairSelectedAndComparison(Node& n,
                                                            const ResolveCandidate& selected,
                                                            MateLen max_len,
                                                            PvConstructionSession& session,
                                                            const PvWitnessNode* expected_witness,
                                                            bool* selection_changed);
  /// 応手なしの AND の詰み結果を保存する。
  std::optional<MateShortening> StoreShortenAndTerminal(Node& n,
                                                        bool proof_by_invalid_drop,
                                                        const PvWitnessNode* expected_witness,
                                                        bool* selection_changed);
  std::optional<MateShortening> StoreShortenAndParent(Node& n,
                                                      std::vector<ResolveCandidate>& candidates,
                                                      bool proof_by_invalid_drop,
                                                      bool* selection_changed);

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
                       std::uint64_t node_limit = 0);
  /// `ProbeAnd` を `node_limit` node で打ち切って呼ぶ。
  LookupEntry ProbeAndWithNodeLimit(Node& n,
                                    MateLen len,
                                    SearchThresholds thresholds,
                                    PvConstructionSession& session,
                                    std::uint64_t node_limit);

  LookupEntry ProbeOr(Node& n,
                      MateLen len,
                      SearchThresholds thresholds,
                      PvConstructionSession& session,
                      bool resolved_from_protection = true,
                      bool* made_progress = nullptr,
                      std::uint64_t node_limit = 0);

  /// 合駒を取り返した仮想局面の証明手数を返す。
  std::optional<MateLen> ReadReturnedMateAs(detail::ReturnedMateKind<ReturnedMateRead::kVirtualBlockerLen>,
                                            Node& n,
                                            Move drop,
                                            MateLen max_len,
                                            PvConstructionSession& session,
                                            Move* selected_capture = nullptr);

  std::optional<MateLen> ReadReturnedMateAs(detail::ReturnedMateKind<ReturnedMateRead::kVirtualBlockerVariantLen>,
                                            Node& n,
                                            Square capturer_sq,
                                            Square dest,
                                            bool promote,
                                            PieceType dropped_piece,
                                            MateLen max_len,
                                            PvConstructionSession& session);
  /// 捕獲後の局面で打った駒を返した局面が max_len 手以内に詰むかを、TTを使わず全応手で調べる。
  std::optional<MateLen> ReturnedMateWithinByFullWidth(Node& n,
                                                       PieceType dropped_piece,
                                                       MateLen max_len,
                                                       PvConstructionSession& session);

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
  void MaybeCollectGarbage(const Node& n);
  /// `MaybeCollectGarbage()` の本体。取消しの区間ではGCせず、要る量に達したら区間の探索を止める。
  void MaybeCollectGarbage(Color or_color);

  void MarkInvalidInterpositions(Node& n, std::vector<ResolveCandidate>& candidates, PvConstructionSession& session);
  /// `source` の写しを無効合の印付け、整列、冗長合の除去の順に整えて `ordered` へ入れる。
  /// `restore_materialized` なら、印付けで落ちた `source` の witness を戻してから整列する。
  RedundantInterpositionRemovalResult OrderAndCandidates(Node& n,
                                                         const std::vector<ResolveCandidate>& source,
                                                         std::vector<ResolveCandidate>& ordered,
                                                         PvConstructionSession& session,
                                                         bool restore_materialized);
  /// 飛び駒の王手に対する打合のうち、取られた後の局面が元の応手手順へ合流するものを印付ける(T1)。
  void MarkMergeInterpositions(Node& n,
                               std::vector<ResolveCandidate>& candidates,
                               const std::vector<std::tuple<std::size_t, Square, int>>& drop_blocks,
                               PvConstructionSession& session);
  std::vector<Move> FindInferredDropSkips(Node& n,
                                          const std::vector<ResolveCandidate>& candidates,
                                          PvConstructionSession& session);

  void ReportPvConstructionStage(const char* name,
                                 std::uint32_t iteration,
                                 bool success,
                                 bool witness,
                                 MateLen len,
                                 PvConstructionSession& session,
                                 TimePoint& stage_start_time,
                                 std::uint64_t& stage_start_nodes);

  struct ExactParentRecord {
    LookupEntry lookup;
    Move move;
  };
  void ConstructResolveMateAndCandidate(Node& n, ResolveCandidate& candidate, PvConstructionSession& session);
  bool EnsureResolveCandidateWitness(Node& n, ResolveCandidate& candidate, PvConstructionSession& session);
  std::optional<MateResolution> ReadCompletePvChain(Node& n,
                                                    const LookupEntry& expected_lookup,
                                                    PvConstructionSession& session);
  std::optional<MateResolution> ReadCompletePvChainCached(Node& n,
                                                          const LookupEntry& expected_lookup,
                                                          PvConstructionSession& session);
  std::optional<MateResolution> ReadPvWitnessFromTt(Node& n, MateLen len, PvConstructionSession& session);
  std::optional<MateResolution> ReadPvWitnessFromTtImpl(Node& n, MateLen len, PvConstructionSession& session);
  bool ReadPvWitnessThroughCandidate(Node& n, ResolveCandidate& candidate, PvConstructionSession& session);
  std::optional<ExactParentRecord> LookupCompleteExactParentRecord(const Node& n,
                                                                   const LookupEntry& expected_lookup) const;
  std::optional<ExactParentRecord> LookupExactParentRecord(const Node& n, MateLen max_len) const;
  std::optional<MateResolution> TryResolveMateAndWitness(Node& n,
                                                         MateLen max_len,
                                                         std::vector<ResolveCandidate>& candidates,
                                                         PvConstructionSession& session,
                                                         bool require_witness);

  bool UpdateVirtualBlockerCaptureMateLen(Node& n,
                                          Square capturer_sq,
                                          Square dest,
                                          PieceType dropped_piece,
                                          MateLen max_len,
                                          PvConstructionSession& session,
                                          std::optional<MateLen>& shortest_len,
                                          Move* selected_capture);

  // KomoringHeights が所有する参照。
  SearchMonitor& monitor_;
  tt::TranspositionTable& tt_;
  RootMoves& root_moves_;
  SearchInfoReporter* reporter_{};

  std::uint32_t thread_id_;
  bool is_main_thread_;
  bool is_gc_thread_;
  bool explore_to_len_{false};  ///< `SearchWithinNodes` の `explore_to_len`
  /// メモ定義の打合の判定で手順を作り直している間か。保持した完成証拠は通常の打合の判定で作ったものなので使わない。
  bool memo_exact_probe_running_{false};
  /// 合駒の分類の段が、手順構築の回やsessionをまたいで持つ読みの結果。
  struct InterpositionMemo {
    /// 取った駒で詰みが短くなると確かめた (ANDの局面key, 打合,
    /// 捕獲)。局面だけで決まるので、根の絞り込みなど別のsessionとも共有する。
    std::unordered_set<std::uint64_t> capture_dependent_drops;
    /// メモ定義の厳密探索の (捕獲後の手数, 取り駒を返した局面の手数)。手順構築の回をまたいで同じ打合を解き直さない。
    std::unordered_map<std::uint64_t, std::pair<int, int>> memo_exact_probe_cache;
    std::unordered_map<std::uint64_t, bool> memo_refutes_captured_mate_cache;
    std::unordered_map<std::uint64_t, bool> captured_piece_shortens_mate_cache;
    std::uint64_t captured_piece_shortens_mate_reads{0};
    std::uint64_t memo_refutes_captured_mate_reads{0};
    std::unordered_map<std::uint64_t, bool> memo_confirms_returned_proof_cache;
    std::uint64_t memo_confirms_returned_proof_reads{0};
  } interposition_memo_;
  bool keep_proven_on_gc_{false};
  bool pre_pv_proof_shortened_{false};
  std::uint32_t pv_construction_iteration_;
  std::uint32_t pv_iteration_extend_max_{kDefaultPvIterationExtendMax};
  std::uint32_t tca_reset_min_depth_{kDefaultTcaResetMinDepth};
  bool enable_pv_redundant_interposition_;
  BusyTable* busy_table_{nullptr};  ///< 非所有。nullptr なら無効
  bool enable_pv_length_first_{true};
  PvWorkBudget::Settings pv_quality_;
  DiagnosticSettings pv_diagnostics_;  ///< SearchParameterFileの診断設定
  // 手順構築の開始時に pv_diagnostics_ から作った診断設定。入れ子のSearchCoreには親の値をコピーする。
  PvEnv pv_env_;
  PnDn legacy_observed_max_thpn_{0};  ///< `Snapshot::legacy_observed_max_thpn` の保管場所。探索では読まない。

  InlineStack<ExpansionRecord, kMaxDepthFromRoot> expansion_stack_;
  /// TCA の探索延長フラグ
  std::uint32_t inc_flag_{0};
};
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
