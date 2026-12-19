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

/// 厳密な表示の再構築(`ReconstructStrictDisplay`)の間だけ使う、根の深さと手数の上限。
struct StrictDisplayState {
  bool reconstruct{false};
  Depth root_depth{};
  MateLen upper{MateLen::Zero()};
};

/// 手順構築だけが使う TT の読み書きと、その読み書きが参照する状態。段は窓口の仮想関数を経ずに直接呼ぶ。
class PvTtStore {
 public:
  explicit PvTtStore(tt::TranspositionTable& tt) : tt_{tt} {}
  PvTtStore(const PvTtStore&) = delete;
  PvTtStore(PvTtStore&&) = delete;
  PvTtStore& operator=(const PvTtStore&) = delete;
  PvTtStore& operator=(PvTtStore&&) = delete;
  virtual ~PvTtStore() = default;

  virtual void MaybeCollectGarbage(const Node& n) = 0;

  CertifiedRepairState& CertifiedRepair() { return certified_repair_state_; }
  const CertifiedRepairState& CertifiedRepair() const { return certified_repair_state_; }
  std::function<bool()>& CertifiedSeedRecompareConsume() { return certified_seed_recompare_consume_; }
  ShortenStoreState& ShortenStore() { return shorten_store_; }
  StrictDisplayState& StrictDisplay() { return strict_display_; }
  bool& RecompareNonzeroUnusedSeeds() { return recompare_nonzero_unused_seeds_; }
  bool& MemoExactProbeRunning() { return memo_exact_probe_running_; }

  /// `max_len == 1` のOR局面を高速1手詰ルーチンで解き、親子を TT へ保護付きで保存する。
  std::optional<LookupEntry> TryStoreOnePlyMate(Node& n, MateLen max_len, Move* mate_move = nullptr);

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

  /// ResolveMate 中の探索結果を TT へ保存する（1手詰め終端子も合わせて書く）。
  tt::SearchResult StoreResolveMateSearchResult(const Node& n, const tt::SearchResult& result);

  /// TT の entry から PV 用の値を選ぶ。
  /// protected は手数と駒余りが同じ entry の tie-break に使う。
  std::optional<LookupEntry> LookupBestEntry(const Node& n, bool resolved_from_protection = true) const;

  /// `move` 後の局面について、局面を進めずに TT の entry から PV 用の値を選ぶ。
  /// protected は手数と駒余りが同じ entry の tie-break に使う。
  std::optional<LookupEntry> LookupBestEntryAfter(const Node& n, Move move, bool resolved_from_protection = true) const;
  /// `move` 後の局面と同じ持駒の詰みの entry が、今のPV保護世代で保護されているか。
  bool HasExactProtectedProofAfter(const Node& n, Move move) const;

  std::optional<MateResolution> LookupCertifiedRepairSeed(const Node& n, MateLen max_len) const;

  /// 完成済みentryに隠れた短い保護proofを記録する。`result` は直前に `n` へ保存した値。
  void RecordHiddenShortProof(const Node& n, const tt::SearchResult& result);
  /// `board_key`・`current_hand` に使える、記録済みの最短の隠れた保護proofを返す。
  std::optional<LookupEntry> LookupHiddenShortProof(Key board_key, Hand current_hand) const;

  /// `move` 後について、同一持駒の保護済み証明だけを返す。
  std::optional<LookupEntry> LookupProtectedEntryAfter(const Node& n, Move move) const;
  /// `LookupProtectedEntryAfter` のうち、TT と完成証明書だけを見る部分。
  std::optional<LookupEntry> LookupProtectedEntryAfterInTt(const Node& n, Move move) const;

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

 protected:
  // KomoringHeights が所有する参照。
  tt::TranspositionTable& tt_;

 private:
  CertifiedRepairState certified_repair_state_;
  ShortenStoreState shorten_store_;
  std::function<bool()> certified_seed_recompare_consume_;
  StrictDisplayState strict_display_;
  bool memo_exact_probe_running_{false};
  bool recompare_nonzero_unused_seeds_{false};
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
class PvCorePort : public PvTtStore {
 public:
  PvCorePort(SearchMonitor& monitor,
             tt::TranspositionTable& tt,
             RootMoves& root_moves,
             std::uint32_t thread_id,
             bool enable_pv_redundant_interposition)
      : PvTtStore{tt},
        monitor_{monitor},
        root_moves_{root_moves},
        thread_id_{thread_id},
        enable_pv_redundant_interposition_{enable_pv_redundant_interposition} {}
  PvCorePort(const PvCorePort&) = delete;
  PvCorePort(PvCorePort&&) = delete;
  PvCorePort& operator=(const PvCorePort&) = delete;
  PvCorePort& operator=(PvCorePort&&) = delete;
  ~PvCorePort() override = default;

  SearchMonitor& Monitor() const { return monitor_; }
  tt::TranspositionTable& Tt() const { return tt_; }
  const RootMoves& RootMoveList() const { return root_moves_; }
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
  const std::optional<MateLen>& OptionalPvRefinementMaxLen() const { return optional_pv_refinement_max_len_; }
  // 改善反復の段と停止の判定が共有する状態
  std::optional<std::uint64_t>& CompletedPvNodeEnd() { return completed_pv_node_end_; }
  bool& CompletedPvShortenActive() { return completed_pv_shorten_active_; }
  std::shared_ptr<PvVirtualProofLedger>& VirtualProofLedger() { return virtual_proof_ledger_; }
  PvTtStore& PvTt() { return *this; }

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
  virtual std::size_t ExpansionDepth() const = 0;

  // TT の参照
  virtual Move LookupOwnPvMove(const Node& n) = 0;
  virtual std::optional<MateLen> LookupOwnProvenLen(const Node& n) = 0;
  virtual std::optional<MateLen> ProvenLenAfter(Node& n, Move move) = 0;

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
  virtual std::optional<MateShortening> ShortenMateOr(Node& n,
                                                      MateLen max_len,
                                                      MateLen node_max_len,
                                                      PnDn probe_thpn_max,
                                                      PvConstructionSession& session) = 0;
  virtual bool ProbeVirtualCaptureDrops(Node& n,
                                        const std::vector<ResolveCandidate>& candidates,
                                        bool on_pv,
                                        PvConstructionSession& session) = 0;
  virtual bool IsShortenStoppedOrMemoryLimitHit(PvConstructionSession& session) = 0;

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
  // 段の間で共有する状態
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
  virtual tt::SearchResult SearchIsolatedProbe(Node& n,
                                               SearchThresholds thresholds,
                                               MateLen len,
                                               IsolatedProbeBudget& budget) = 0;
  virtual std::optional<MovesFromRoot> ConstructPv(Node& n,
                                                   const PvConstructionRequest& request,
                                                   const PvConstructionOutputs& outputs = {}) = 0;
  // 改善反復の段
  virtual void ReportPvConstructionStage(const char* name,
                                         std::uint32_t iteration,
                                         bool success,
                                         bool witness,
                                         MateLen len,
                                         PvConstructionSession& session,
                                         TimePoint& stage_start_time,
                                         std::uint64_t& stage_start_nodes) = 0;
  virtual void TracePvSelectionCandidate(Node& n,
                                         bool trace_enabled,
                                         const char* phase,
                                         std::uint64_t generation,
                                         const MateResolution& result,
                                         const MovesFromRoot& pv,
                                         bool valid,
                                         bool accepted,
                                         const std::optional<NodeValue>& previous) = 0;
  // @@PORT_INSERT@@

 protected:
  // KomoringHeights が所有する参照。
  SearchMonitor& monitor_;
  RootMoves& root_moves_;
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
  std::optional<std::uint64_t> completed_pv_node_end_;
  bool completed_pv_shorten_active_ = false;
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
