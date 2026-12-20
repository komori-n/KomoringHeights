#ifndef KOMORI_SEARCH_ENGINE_KOMORING_HEIGHTS_HPP_
#define KOMORI_SEARCH_ENGINE_KOMORING_HEIGHTS_HPP_

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <deque>
#include <optional>
#include <unordered_set>
#include <utility>

#include <search.h>

#include "komori/search/core/search_core.hpp"
#include "komori/search/engine/final_pv_validation.hpp"
#include "komori/search/engine/search_coordinator.hpp"
#include "komori/search/monitor/search_monitor.hpp"
#include "komori/search/params/engine_option.hpp"
#include "komori/search/report/engine_output_interface.hpp"
#include "komori/search/report/root_info.hpp"
#include "komori/search/report/search_info_reporter.hpp"
#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/node.hpp"
#include "komori/tt/transposition_table.hpp"

namespace komori::search {
namespace detail {
/// `Search::Limits` から探索時間上限を計算する。
TimePoint CalcSearchTimeLimit(const Search::LimitsType& limits);

/// `go mate` の期限から手順構築を止めるまでの余裕の下限(ms)と割合の分母。通常の `go` は構築中に時計を見ない。
inline constexpr TimePoint kPvDeadlineMinMarginMs = 2000;
inline constexpr TimePoint kPvDeadlineMarginDivisor = 20;

/// `go mate` の期限から、手順構築が止まるべき経過時間(ms)を返す。`go mate` でなければ無期限。
TimePoint CalcPvDeadline(const Search::LimitsType& limits);

/// fallback 手順は玉方の最長応手を捨てて短いため、表示だけに使い TT へ保存しない。
inline bool ShouldStoreRootChildResult(bool is_mate_search, bool fail_safe_used) {
  return !is_mate_search && !fail_safe_used;
}

/// final continuation で根の手 `move` を採用し直せるか。`move`
/// も、ほかの証明済みの手も固定されていないときだけ受け付ける。手順構築中の表示(`ShowConstructedPv`)が `move` を Freeze
/// するため、構築の前の状態で呼ぶ。
inline bool CanContinueFinalRootMove(const RootMoves& root_moves, Move move) {
  const auto root_index = root_moves.GetIndex(move);
  if (!root_index) {
    return false;
  }
  for (RootMoveIndex i = 0; i < root_moves.Size(); ++i) {
    const auto result = root_moves[i].GetResult();
    if (root_moves[i].IsFrozen() && (i == *root_index || (result && result->Pn() == 0))) {
      return false;
    }
  }
  return true;
}

/// 深さ上限で打ち切っただけの結果は不詰でなく未解決（timeout）にする。
inline NodeState RootReportState(const tt::SearchResult& best_child_result) {
  const auto state = best_child_result.GetNodeState();
  if (state == NodeState::kRepetition &&
      best_child_result.GetDisprovenData().repetition_start == kRepetitionStartDepthLimit) {
    return NodeState::kUnknown;
  }
  return state;
}
}  // namespace detail

class KomoringHeights {
 public:
  /// 固定状態の保存・照合のために記録する、探索根と履歴。
  struct FixtureRoot {
    std::string sfen;
    bool has_history{false};
    std::string history_sfen;
    std::vector<Move> history_moves;
    bool history_valid{false};
    NodeType type{NodeType::kOrNode};
  };

  KomoringHeights() = default;
  KomoringHeights(const KomoringHeights&) = delete;
  KomoringHeights(KomoringHeights&&) = delete;
  KomoringHeights& operator=(const KomoringHeights&) = delete;
  KomoringHeights& operator=(KomoringHeights&&) = delete;
  ~KomoringHeights() = default;

  void Init(const EngineOption& option);
  /// 置換表の内容をすべて削除する（ベンチマーク用）。
  void Clear();

  /// 全探索スレッド停止後、探索開始直前にメインスレッドから呼ぶ。
  /// node_limit 未指定時は初期化時の設定を使う。
  void NewSearch(Position& pos,
                 EngineOutputInterface& output,
                 const NodeCounters& nodes,
                 std::atomic_bool& stop,
                 std::optional<std::uint64_t> node_limit = std::nullopt);

  void SetFixtureHistory(const std::string& sfen, const std::vector<Move>& moves);

  void Search(Position& pos, std::uint32_t thread_id);

  /// 保存した固定状態から手順構築だけを実行する。外部stopは保存時計と独立して保持する。
  /// usi_optionのPV設定（pv_length_first/pv_certified_repair/diag_*）は保存形式に含めず、
  /// 再生時の値を使う。nullptrなら既定値。
  static bool ReplayPvFixture(const std::string& path,
                              EngineOutputInterface& output,
                              std::string* error,
                              bool diagnostics = false,
                              std::atomic_bool* replay_stop = nullptr,
                              const EngineOption* usi_option = nullptr,
                              bool final_continuation = false);

  /// 自然最終応答後の停止済みTTをv2診断形式で一度だけ保存する。
  bool CapturePostPvFixture(const std::string& path, std::string* message);

  /// 現局面と全子局面の TT lookup 結果を診断用に出力する。
  bool OutputTtDump(Position& pos);

  /// timeout・stop・不詰で終えた探索の TT を、diag_pv_capture 指定時だけ v6 fixture へ保存する。
  /// 完成 PV や pre-PV fixture 保存済みの探索では保存しない。
  /// 最終応答後、全探索スレッド終了後に探索スレッドから呼ぶこと。
  void CaptureTerminalFixture();

  /// 探索終了時の v6 fixture から TT を復元する（次の NewSearch は使用率による TT 消去を行わない）。
  /// isready 済み・停止中かつ保存時と同じ USI_Hash で呼び、非 null の message へ要約または失敗理由を返す。
  bool LoadTerminalFixture(const std::string& path, std::string* message);

  // 固定状態の保存・復元（`PvFixture`）が使う状態の入口。探索中は呼ばないこと。

  const FixtureRoot& GetFixtureRoot() const { return fixture_root_; }
  const EngineOption& Option() const { return option_; }
  tt::TranspositionTable& Tt() { return tt_; }
  const tt::TranspositionTable& Tt() const { return tt_; }
  const NodeCounters& Counters() const { return node_counters_; }
  RootMoves& GetRootMoves() { return root_moves_; }
  const RootMoves& GetRootMoves() const { return root_moves_; }
  bool HasMonitor() const { return monitor_.has_value(); }
  SearchMonitor& Monitor() { return *monitor_; }
  const SearchMonitor& Monitor() const { return *monitor_; }
  SearchCore& FrontCore() { return search_cores_.front(); }
  const SearchCore& FrontCore() const { return search_cores_.front(); }

  /// 現局面と全子局面の TT 上の pn/dn、および最良子の系列（最大 max_plies 手）を診断行として返す。TT は書き換えない。
  std::vector<std::string> DescribeTtState(Position& pos, std::uint32_t max_plies);

 private:
  /// 手順構築の開始時に時計による停止を外す。外部stopとnode上限は有効のまま。
  void IgnorePvClock();
  void RestorePvClock();

  void SearchMainThread(Node& n, std::uint32_t thread_id);

  bool RunMultiPvIteration(Node& n, std::uint32_t thread_id);

  /// `PvMode=Fast` 用。短縮をせず、TTの証明済み結果をたどった手順を作る。検証に失敗すれば `std::nullopt`。
  std::optional<MovesFromRoot> ConstructFastPv(Node& n, std::uint32_t thread_id, MateLen len, TimePoint* elapsed_ms);

  /// 完成済みの PV を保持しながら OR 根の別の初手も改善対象とする。
  void ImproveRootPv(Node& n, std::uint32_t thread_id);
  /// 通常の探索と保存状態の再生が共有する手順構築の流れの状態。`request` と `outputs` はこの中の値を指すので、
  /// 作った場所から動かさない。
  struct PvConstructionFlow {
    PvConstructionFlow(MateLen max_len, PvValidator validator) : request{max_len, std::move(validator)} {}
    PvConstructionFlow(const PvConstructionFlow&) = delete;
    PvConstructionFlow(PvConstructionFlow&&) = delete;
    PvConstructionFlow& operator=(const PvConstructionFlow&) = delete;
    PvConstructionFlow& operator=(PvConstructionFlow&&) = delete;
    ~PvConstructionFlow() = default;

    /// 返った手順が、初期の完成 PV として渡した fallback の手順のままか。
    bool ReturnedFallbackSeed(const MovesFromRoot& suffix) const {
      return fallback_pv_seeded && fail_safe_before_construction &&
             std::equal(suffix.begin(), suffix.end(), fail_safe_before_construction->begin(),
                        fail_safe_before_construction->end());
    }

    PvConstructionRequest request;
    PvConstructionOutputs outputs;
    /// `ConstructPv` 中の GC で TT の証明が消えても使えるよう、構築の前に作って検証した fallback の手順。
    std::optional<MovesFromRoot> fail_safe_before_construction;
    std::optional<MovesFromRoot> repair_walk_pv;
    PieceCount unused{};
    bool fallback_pv_seeded{false};
    bool repair_walk_pv_seeded{false};
    bool refinement_settled{false};
  };
  /// 構築の前に fallback の手順を作り(`accept_fail_safe` が偽なら捨てる)、TT の証明を修復して `flow` の要求へ渡す。
  /// `requested_repair_report` なら修復の集計を診断の設定によらず出力する。
  void PreparePvConstruction(SearchCore& core,
                             Node& n,
                             PvConstructionFlow& flow,
                             const PvValidator& accept_fail_safe,
                             bool requested_repair_report);
  /// `flow` の要求で手順を作る。`PreparePvConstruction` の後に呼ぶ。
  static std::optional<MovesFromRoot> ConstructPvInFlow(SearchCore& core, Node& n, PvConstructionFlow& flow);
  /// 構築が失敗し、構築の前の fallback の手順も無いときに、有限の探索で fallback の手順を作り直す。
  static std::optional<MovesFromRoot> ConstructLastResortFailSafePv(SearchCore& core,
                                                                    Node& n,
                                                                    MateLen max_len,
                                                                    std::uint64_t* spent_nodes);
  /// 完成した PV を根の手の表示へ反映する。探索中の経路は出さない。表示を更新したときだけ、その結果を返す。
  std::optional<tt::SearchResult> ShowConstructedPv(Node& n,
                                                    Move move,
                                                    RootMoveIndex root_index,
                                                    const MovesFromRoot& candidate,
                                                    MovesFromRoot& shown_pv);

  /// 最初のroot証明の後、手順構築の前に、`initial_len` より短い子の証明を `node_budget`(最小 1 万)の node 数で探す。
  /// root の手の変更も許す。返却則の読みが尽きていれば、その下界の手数から探す。見つかれば最短の子の手と結果を返す。
  std::optional<std::pair<ExtMove, tt::SearchResult>> SearchShorterRootProof(Node& n,
                                                                             std::uint32_t thread_id,
                                                                             LocalExpansion& local_expansion,
                                                                             MateLen initial_len,
                                                                             std::uint64_t node_budget);

  /// 根の手 `move` の子の構築が譲った後、`n` を根へ戻し、構築した子の手順 `constructed_child_len` より短い
  /// 子の証明を探して TT に残す。根の PV の改善の前の探索の代わりになる。
  void SearchShorterRootProofOnYield(Node& n,
                                     Move move,
                                     std::uint32_t thread_id,
                                     LocalExpansion& local_expansion,
                                     MateLen constructed_child_len);

  /// 最初の証明からの構築が総枠で止まったら、構築の前に省いた短い証明の探索を行い、見つかった根の手から構築し直す。
  /// 構築し直したら true。
  bool RebuildFromShorterRootProof(Node& n, std::uint32_t thread_id);

  /// 根 OR を返却則で `max_len` 手以内まで読み、読み切れた最短手順が検査を通れば根の手の手順として採る。採ったら true。
  bool AdoptRootRetSqLine(Node& n, std::uint32_t thread_id, int max_len);
  bool AdoptRootMoveRetSqLine(Node& n, Move move, int floor, std::uint32_t thread_id);
  bool CanReadRootRetSqLine(Node& n) const;
  /// 根の手 `move` の構築と並行に、返却則の読みを sub thread で行う。読み切った手順が検査を通ればその時点で構築を
  /// 止めてその手順を採り、通らなければ構築の手順を採る。読みを始められなければ何もせず false。
  bool ConstructWithRootRetSqLine(Node& n,
                                  ExtMove move,
                                  tt::SearchResult result,
                                  LocalExpansion& local_expansion,
                                  std::uint32_t thread_id,
                                  int max_len);
  /// 検査済みの `line` を根の手の手順として確定し、`exit` を構築の出口として報告する。
  void FreezeRootLine(Node& n, const MovesFromRoot& line, const char* exit);

  void HandleFinalizedChild(Node& n,
                            ExtMove ext_move,
                            tt::SearchResult child_result,
                            LocalExpansion& local_expansion,
                            std::uint32_t thread_id);

  bool ShouldContinueMateSearch(std::uint32_t thread_id);

  void FinalizeSearch(Node& n);
  std::optional<MovesFromRoot> ReadFinalCertificatePv(Node& n);
  struct FinalMatePv {
    MovesFromRoot pv;
    diagnostic::FinalPvTerminal terminal{diagnostic::FinalPvTerminal::kInvalid};
    std::optional<std::uint32_t> unused;
    bool from_certificate{};
  };
  /// 根の PV が最終検証に落ちたら、TT から読み直した証明の手順に替える。
  FinalMatePv ResolveFinalMatePv(Node& n, MovesFromRoot best_pv, bool mate_search);
  bool ExcludeUnverifiableBestMove(Node& n, std::uint32_t thread_id);
  /// 最終結果を決定して出力する。停止は呼び出し側が行う。最終応答後にPost fixtureを取得する場合だけPVの手数を返す。
  std::optional<std::size_t> OutputFinalResult(Node& n);
  void CapturePostFinalState(std::size_t pv_plies);
  /// 最終結果を出力し、v6 fixture用に終了の分類を記録する。
  void OutputResult(NodeState state,
                    MovesFromRootView pv,
                    FinalPvStatus pv_status = FinalPvStatus::kComplete,
                    std::optional<PvQualityInfo> pv_quality = std::nullopt);

  void SearchSubThread(Node& n, std::uint32_t thread_id);
  EngineOption option_;
  std::uint64_t configured_node_limit_{};  ///< goごとの上書き前の設定
  std::uint32_t configured_multi_pv_{1};   ///< go mate での上書き前の MultiPV 設定
  tt::TranspositionTable tt_;

  NodeCounters node_counters_;
  FixtureRoot fixture_root_;
  bool pre_pv_capture_attempted_{false};
  bool pre_pv_capture_saved_{false};
  std::string fixture_terminal_ending_;  ///< 最終出力の分類。空なら未出力
  bool tt_loaded_from_fixture_{false};   ///< v6 fixtureから復元した直後か
  struct PostPvCaptureState {
    Move root_move{MOVE_NONE};
    MateLen max_len{};
    std::uint64_t pre_construction_elapsed_ms{};
    std::uint64_t final_elapsed_ms{};
    std::uint32_t final_plies{};
    std::string monitor_state;
    std::string option_state;
  };
  std::optional<PostPvCaptureState> fixture_post_state_;
  bool fixture_post_capture_attempted_{false};
  bool root_pv_improvement_started_{false};
  /// go mate でnode上限が有限のときだけ構築中に捕捉する完成PV。外部stopと時間切れでは使わない。
  std::optional<MovesFromRoot> completed_stop_pv_;
  PvQualityInfo pv_quality_;
  std::atomic<std::uint64_t> completed_pv_node_end_{0};

  std::optional<SearchMonitor> monitor_;

  RootMoves root_moves_;
  std::deque<SearchCore> search_cores_;
  std::optional<SearchInfoReporter> reporter_;
  std::optional<SearchCoordinator> coordinator_;

  std::unordered_set<Move> searched_moves_;
  std::unordered_set<Move> pv_failed_moves_;    ///< 詰み証明済みだが手順構築に失敗した根の指し手
  std::unordered_set<Move> pv_fallback_moves_;  ///< PV が fallback 由来の根の指し手
  std::unordered_set<Move> pv_fast_moves_;      ///< `PvMode=Fast` 由来の根の指し手（`pv_fallback_moves_` の部分集合）
  std::unordered_set<Move> pv_settled_moves_;   ///< 1回目の構築の改善反復が収束した根の指し手
  std::uint32_t proven_root_move_count_{};
  std::optional<tt::SearchResult> best_child_result_;
  ExtMove best_move_{MOVE_NONE, 0};
  bool pv_clock_ignored_{false};
  std::optional<PvWorkBudget::TotalScope> pv_total_budget_scope_;
  bool root_move_filter_completed_{false};
  bool pre_pv_proof_attempted_{false};
  std::optional<std::uint64_t> deferred_pre_pv_proof_nodes_;  ///< 構築の前の探索を省いた最初の証明の node 数
  bool yield_proof_searched_{false};                          ///< 構築が譲った後に、根の PV の改善の前の探索を済ませた
  bool root_retsq_line_attempted_{false};
  std::optional<int> root_retsq_floor_;   ///< 返却則の読みが尽きたときの最短手数の下界
  Move root_retsq_line_move_{MOVE_NONE};  ///< 返却則の読みで手順を確定した根の手
};
}  // namespace komori::search

#endif  // KOMORI_SEARCH_ENGINE_KOMORING_HEIGHTS_HPP_
