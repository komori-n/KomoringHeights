#ifndef KOMORI_SEARCH_CONSTRUCT_PORT_PV_CORE_PORT_HPP_
#define KOMORI_SEARCH_CONSTRUCT_PORT_PV_CORE_PORT_HPP_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>

#include "komori/search/expansion/local_expansion.hpp"
#include "komori/search/expansion/search_thresholds.hpp"
#include "komori/search/monitor/search_monitor.hpp"
#include "komori/search/pv/budget/work_budget.hpp"
#include "komori/search/pv/memo_exact_solver.hpp"
#include "komori/search/pv/pv_env.hpp"
#include "komori/search/pv/types/certificate.hpp"
#include "komori/search/pv/types/fwd.hpp"
#include "komori/search/pv/types/repair_state.hpp"
#include "komori/search/pv/types/request_and_value.hpp"
#include "komori/search/report/root_info.hpp"
#include "komori/search/report/search_info_reporter.hpp"
#include "komori/search/report/search_state.hpp"
#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/node.hpp"
#include "komori/tt/search_result.hpp"
#include "komori/tt/transposition_table.hpp"

namespace komori::search {
class CertifiedStage;
struct IsolatedProbeBudget;
struct PvConstructionSession;
struct ResolveCandidate;

/// ShortenMate の証明の保存だけが使う状態。
struct ShortenStoreState {
  // 同一持駒の完成済みentryが受け付けなかった、より短い保護proof。手順構築1回分だけ保持する。
  // TTの完成鎖は変えず、ResolveMateの子候補値としてだけ戻し、全応手の再構築で手順を作り直す。
  std::unordered_multimap<Key, tt::SearchResult> hidden;
  // 根の改善ResolveMateがshortenの上界へ届かず再構築する間だけ、`hidden` を子候補値へ戻す。
  bool use_hidden{false};
  // 僅差の最長応手の確認中だけ真。確認の証明を保護印なしで保存し、中断・失敗した確認が通常の短縮の再読を止めないようにする。
  bool unprotected{false};
};

/// 短縮の取消しの区間が探索前へ戻す、探索本体の状態。
struct PvCoreUndoState {
  std::uint32_t pv_stop_check_count;
  std::uint32_t inc_flag;
  CertifiedRepairState certified_repair_state;
  RootMoves root_moves;
};

/// 手順構築の段が詰み探索の本体(`SearchCore`)を使う窓口。段は `SearchCore` を直接読まず、この型だけを通す。
/// 共有の TT と監視は窓口が持ち、局所探索・TT の参照・停止の判定と、まだ `SearchCore` にある段は仮想関数で呼ぶ。
class PvCorePort {
 public:
  PvCorePort(SearchMonitor& monitor,
             tt::TranspositionTable& tt,
             std::uint32_t thread_id,
             bool enable_pv_redundant_interposition)
      : monitor_{monitor},
        tt_{tt},
        thread_id_{thread_id},
        enable_pv_redundant_interposition_{enable_pv_redundant_interposition} {}
  PvCorePort(const PvCorePort&) = delete;
  PvCorePort(PvCorePort&&) = delete;
  PvCorePort& operator=(const PvCorePort&) = delete;
  PvCorePort& operator=(PvCorePort&&) = delete;
  virtual ~PvCorePort() = default;

  SearchMonitor& Monitor() const { return monitor_; }
  tt::TranspositionTable& Tt() const { return tt_; }
  std::uint32_t ThreadId() const { return thread_id_; }
  const PvEnv& Env() const { return pv_env_; }
  SearchInfoReporter* Reporter() const { return reporter_; }
  bool RedundantInterpositionEnabled() const { return enable_pv_redundant_interposition_; }

  bool DiagnosticOutputEnabled() const { return reporter_ && reporter_->DiagnosticOutputEnabled(); }
  /// reporter が無いときは何も出力しない。
  DiagMessageStream DiagStream() const {
    return reporter_ ? reporter_->DiagStream() : DiagMessageStream{nullptr, SearchState{}};
  }

  /// `n` の持駒で使える通常TTの詰みentryを取り除く。取り除いた数を返す。
  std::uint32_t InvalidateTtProven(const Node& n) { return tt_.InvalidateProven(n); }
  void StoreTt(const Node& n, const tt::SearchResult& result) { tt_.Store(n, result); }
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
  /// 呼出しthreadで取消しの区間が開いているなら true。
  bool TtWriteUndoActive() const { return tt_.WriteUndoActive(); }
  /// 巻き戻した探索を含めた累計 node 数。手順構築全体の上限（`PvWorkBudget::TotalScope`）はこれで数える。
  std::uint64_t TotalPvNodes() const { return monitor_.NodeCount() + monitor_.RolledBackCount(); }

  // probe が専有の探索本体へ渡す上限と状態
  void SetPvNodeEnd(std::uint64_t node_end) { pv_node_end_ = node_end; }
  std::optional<std::uint64_t> PvNodeEnd() const { return pv_node_end_; }
  void SetIsolatedSeedSource(const CertifiedRepairState* source) { isolated_seeds_.source = source; }
  std::uint64_t IsolatedSeedHits() const { return isolated_seeds_.hits; }
  void SetPrivateGcNextNodes(std::uint64_t nodes) { private_gc_next_nodes_ = nodes; }
  bool PrivateGcPressureStopped() const { return private_gc_pressure_stop_; }
  void SetOptionalPvRefinementMaxLen(MateLen max_len) { optional_pv_refinement_max_len_ = max_len; }
  std::shared_ptr<PvVirtualProofLedger>& VirtualProofLedger() { return virtual_proof_ledger_; }

  // 停止と予算
  virtual bool ShouldStop() = 0;
  virtual bool ShouldStopShared() = 0;
  virtual std::uint64_t PvTotalNodeLimit() const = 0;
  virtual std::uint64_t RemainingPvWork() const = 0;
  virtual bool UndoGcStopped() const = 0;
  virtual void BeginTtWriteUndo() = 0;

  // 局面の展開
  virtual LocalExpansion& PushExactLenExpansion(Node& n, VisitState visit_state, MateLen len) = 0;
  virtual void PopExpansion() = 0;
  virtual LocalExpansion& GetTopExpansion() = 0;

  // TT の参照
  virtual Move LookupOwnPvMove(const Node& n) = 0;
  virtual std::optional<MateLen> LookupOwnProvenLen(const Node& n) = 0;
  virtual std::optional<MateLen> ProvenLenAfter(Node& n, Move move) = 0;
  virtual std::optional<LookupEntry> LookupBestEntry(const Node& n, bool resolved_from_protection = true) const = 0;
  virtual std::optional<LookupEntry> LookupBestEntryAfter(const Node& n,
                                                          Move move,
                                                          bool resolved_from_protection = true) const = 0;
  virtual std::optional<LookupEntry> LookupProtectedResolveMateEntry(const Node& n,
                                                                     const tt::SearchResult& result,
                                                                     MateLen max_len) const = 0;

  // 局所探索
  virtual std::optional<tt::SearchResult> SearchWithinNodes(
      Node& n,
      std::uint64_t node_limit,
      std::uint64_t* spent_nodes = nullptr,
      MateLen len = MateLen::MaxLen(),
      bool explore_to_len = false,
      std::optional<std::uint64_t> undo_byte_end = std::nullopt) = 0;
  virtual LookupEntry ProbeAndWithNodeLimit(Node& n,
                                            MateLen len,
                                            SearchThresholds thresholds,
                                            PvConstructionSession& session,
                                            std::uint64_t node_limit) = 0;
  virtual memo_exact::ExactSolver MakeMemoExactSolver(std::uint64_t read_limit,
                                                      memo_exact::Rule rule = memo_exact::Rule::kAirSqValid) = 0;
  /// 専有の TT `tt` で読む、設定を引き継いだ別の探索本体を作る。
  virtual std::unique_ptr<PvCorePort> MakePrivateCore(tt::TranspositionTable& tt, RootMoves& root_moves) const = 0;

  // ShortenMate の段
  virtual std::optional<MateShortening> ShortenMateAnd(Node& n,
                                                       MateLen max_len,
                                                       PnDn probe_thpn_max,
                                                       PvConstructionSession& session,
                                                       const PvWitnessNode* expected_witness = nullptr,
                                                       bool* selection_changed = nullptr) = 0;
  virtual bool ProbeVirtualCaptureDrops(Node& n,
                                        const std::vector<ResolveCandidate>& candidates,
                                        bool on_pv,
                                        PvConstructionSession& session) = 0;
  virtual bool IsShortenStoppedOrMemoryLimitHit(PvConstructionSession& session) = 0;

  virtual void StoreNodeValue(const Node& n,
                              Move move,
                              const NodeValue& update,
                              bool pv_chain_complete = false,
                              bool replace_complete = false) = 0;
  virtual void LookupResolveCandidatesFromTt(Node& n,
                                             std::vector<ResolveCandidate>& candidates,
                                             PvConstructionSession& session) = 0;
  virtual std::optional<LookupEntry> LookupCompletePvEntry(const Node& n, MateLen len, bool exact_len = true) const = 0;
  virtual std::optional<MateResolution> LookupCertifiedRepairSeed(const Node& n, MateLen max_len) const = 0;
  virtual bool SearchAndUpdateCandidates(Node& n,
                                         std::vector<ResolveCandidate>& candidates,
                                         MateLen child_max_len,
                                         PvConstructionSession& session) = 0;
  virtual std::optional<LookupEntry> LookupProtectedEntryAfter(const Node& n, Move move) const = 0;
  virtual LookupEntry ProbeOr(Node& n,
                              MateLen len,
                              SearchThresholds thresholds,
                              PvConstructionSession& session,
                              bool resolved_from_protection = true,
                              bool* made_progress = nullptr,
                              std::uint64_t node_limit = 0) = 0;
  virtual LookupEntry ProbeAnd(Node& n,
                               MateLen len,
                               SearchThresholds thresholds,
                               PvConstructionSession& session,
                               bool* made_progress = nullptr,
                               bool retry_after_tca = false,
                               tt::SearchResult* diagnostic_raw_result = nullptr,
                               std::uint64_t node_limit = 0) = 0;
  virtual std::optional<LookupEntry> TryStoreOnePlyMate(Node& n, MateLen max_len, Move* mate_move = nullptr) = 0;
  // 段の間で共有する状態
  virtual bool StrictDisplayReconstructing() const = 0;
  virtual CertifiedRepairState& CertifiedRepair() = 0;
  virtual std::function<bool()>& CertifiedSeedRecompareConsume() = 0;
  virtual ShortenStoreState& ShortenStore() = 0;
  virtual PvCoreUndoState SaveUndoState() const = 0;
  virtual void RestoreUndoState(PvCoreUndoState&& state) = 0;
  virtual CertifiedRepairOutcome TryCertifiedAndRepair(Node& n,
                                                       MateLen max_len,
                                                       PvConstructionSession& session,
                                                       const PvWitnessNode* expected_witness,
                                                       std::optional<Move> forced_root_move = std::nullopt) = 0;
  virtual std::optional<MateShortening> CertifiedBoundForParent(const Node& n,
                                                                const CertifiedRepairOutcome& outcome,
                                                                MateLen max_len,
                                                                std::uint64_t logical_node_limit,
                                                                std::optional<Move> forced = std::nullopt) = 0;
  virtual void StoreResolveMateEntry(const Node& n,
                                     MateLen resolved_len,
                                     Move move,
                                     const tt::SearchResult& result,
                                     const LookupEntry& lookup_entry,
                                     bool pv_chain_complete = false) = 0;
  virtual bool HasExactProtectedProofAfter(const Node& n, Move move) const = 0;
  virtual std::optional<LookupEntry> LookupHiddenShortProof(Key board_key, Hand current_hand) const = 0;
  virtual std::optional<MateShortening> RepairSelectedAndComparison(Node& n,
                                                                    const ResolveCandidate& selected,
                                                                    MateLen max_len,
                                                                    PvConstructionSession& session,
                                                                    const PvWitnessNode* expected_witness,
                                                                    bool* selection_changed) = 0;
  // 認証付き修復と probe の段
  /// この探索本体の認証付き修復の段。probe が作った別の探索本体の段を呼ぶときに使う。
  virtual CertifiedStage& Certified() = 0;
  virtual bool IsMainThread() const = 0;
  virtual TimePoint RemainingPvTimeMs() const = 0;
  virtual void StopForPvHistoryFailure() = 0;
  virtual bool TryShouldNotStopBatch(std::uint64_t count) = 0;
  /// probe が専有の TT で読む別の探索本体を作る。設定は `MakePrivateCore` と同じく引き継ぐ。
  virtual std::unique_ptr<PvCorePort> MakeProbeCore(tt::TranspositionTable& tt,
                                                    RootMoves& root_moves,
                                                    std::uint32_t thread_id,
                                                    bool is_gc_thread,
                                                    bool enable_pv_redundant_interposition) const = 0;
  /// probe の作業量の見積りに数える、探索本体 1 つの大きさ(byte)。
  virtual std::size_t CoreBytes() const = 0;
  virtual void MaybeCollectGarbage(const Node& n) = 0;
  virtual tt::SearchResult SearchIsolatedProbe(Node& n,
                                               SearchThresholds thresholds,
                                               MateLen len,
                                               IsolatedProbeBudget& budget) = 0;
  virtual std::optional<MovesFromRoot> ConstructPv(Node& n,
                                                   const PvConstructionRequest& request,
                                                   const PvConstructionOutputs& outputs = {}) = 0;
  // @@PORT_INSERT@@

 protected:
  // KomoringHeights が所有する参照。
  SearchMonitor& monitor_;
  tt::TranspositionTable& tt_;
  SearchInfoReporter* reporter_{};
  std::uint32_t thread_id_;
  bool enable_pv_redundant_interposition_;
  // 手順構築の開始時に診断設定から作る。入れ子の探索本体には親の値をコピーする。
  PvEnv pv_env_;
  std::optional<std::uint64_t> pv_node_end_;
  // 専有TTだけの決定論的GC。共有monitorの保存GC状態は変更しない。
  std::optional<std::uint64_t> private_gc_next_nodes_;
  bool private_gc_pressure_stop_{false};
  // 専有refinementだけの取得ヒント。達成した線形手順は後続の全H/R readerで再認証する。
  std::optional<MateLen> optional_pv_refinement_max_len_;
  // 専有探索だけで有効。保持根は呼出中不変で、context/手数の照合後だけ使う。
  struct IsolatedCertifiedSeeds {
    const CertifiedRepairState* source{nullptr};
    std::uint64_t hits{};
  } isolated_seeds_;
  // ComposeProbeVirtualRule が使う仮想証明台帳。製品の通常経路（normal_rule）でも使う。
  // 初回使用時に作られ、ConstructPv 開始時に通常予算が有効なら reset、終了時に退避値へ戻す。
  std::shared_ptr<PvVirtualProofLedger> virtual_proof_ledger_;
};

/// `PvCorePort` の展開スタックへ `LocalExpansion` を積み、破棄時に取り除く。
class ScopedPortExpansion {
 public:
  ScopedPortExpansion(PvCorePort& core, Node& n, VisitState visit_state, MateLen len)
      : core_{core}, local_{core.PushExactLenExpansion(n, visit_state, len)} {}
  ScopedPortExpansion(const ScopedPortExpansion&) = delete;
  ScopedPortExpansion(ScopedPortExpansion&&) = delete;
  ScopedPortExpansion& operator=(const ScopedPortExpansion&) = delete;
  ScopedPortExpansion& operator=(ScopedPortExpansion&&) = delete;
  ~ScopedPortExpansion() noexcept { core_.PopExpansion(); }

  LocalExpansion& Get() { return local_; }

 private:
  PvCorePort& core_;
  LocalExpansion& local_;
};
}  // namespace komori::search

#endif  // KOMORI_SEARCH_CONSTRUCT_PORT_PV_CORE_PORT_HPP_
