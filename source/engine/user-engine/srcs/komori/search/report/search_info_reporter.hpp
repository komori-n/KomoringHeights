#ifndef KOMORI_SEARCH_REPORT_SEARCH_INFO_REPORTER_HPP_
#define KOMORI_SEARCH_REPORT_SEARCH_INFO_REPORTER_HPP_

#include <atomic>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

#include "komori/search/expansion/local_expansion.hpp"
#include "komori/search/monitor/search_monitor.hpp"
#include "komori/search/params/engine_option.hpp"
#include "komori/search/report/engine_output_interface.hpp"
#include "komori/search/report/root_info.hpp"
#include "komori/search/report/score.hpp"
#include "komori/search/report/search_state.hpp"
#include "komori/tt/transposition_table.hpp"

namespace komori::search {

class SearchInfoReporter {
 public:
  SearchInfoReporter(EngineOutputInterface& output,
                     SearchMonitor& monitor,
                     tt::TranspositionTable& tt,
                     LocalExpansion& root_expansion,
                     const EngineOption& option,
                     const RootMoves& moves,
                     const ScoreMaker& maker,
                     const std::unordered_set<Move>* failed_pvs = nullptr)
      : output_{output},
        monitor_{monitor},
        tt_{tt},
        option_{option},
        moves_{moves},
        root_expansion_{root_expansion},
        score_maker_{maker},
        failed_pvs_{failed_pvs} {}

  /// `diag_pv_trace` が true のとき工程境界の時刻・停止理由を出力する。
  void TracePvEvent(const char* event) const;

  /// `move` は評価値の元になった根の手。同じ評価値の候補が並ぶとき、途中出力の先頭PVにこの手を選ぶ。
  void SetBestResult(const tt::SearchResult& result, bool score_is_bound = false, Move move = MOVE_NONE);

  bool DiagnosticOutputEnabled() const { return option_.diag.debug_output || option_.diag.pv_trace; }

  /// 利用者向けのメッセージ。常に出力する。内部名を含めず、読んで意味が分かる文言にする。
  MessageStream UserStream() const { return {&output_, BuildState()}; }

  /// 内部診断のメッセージ。診断出力が有効なときだけ出力する。
  DiagMessageStream DiagStream() const {
    return DiagnosticOutputEnabled() ? DiagMessageStream{&output_, BuildState()}
                                     : DiagMessageStream{nullptr, SearchState{}};
  }

  /// `diag_*` の個別キーまたは `user` コマンドで明示的に要求した診断・応答。`diag_debug_output` とは独立に出力する。
  /// 呼び出し側が要求の有無を確認してから使う。
  MessageStream RequestedStream() const { return {&output_, BuildState()}; }

  /// 機械可読JSONは状態を付けず、診断出力が有効なときだけUSIのinfo stringで出力する。
  MessageStream StructuredStream() const { return {DiagnosticOutputEnabled() ? &output_ : nullptr, SearchState{}}; }

  /// 進捗PVをTTから辿る開始局面を設定する。未設定または MultiPV > 1 では探索中の手順をそのまま表示する。
  void SetRoot(std::string root_sfen, NodeType root_node_type) {
    root_sfen_ = std::move(root_sfen);
    root_node_type_ = root_node_type;
  }

  void UpdateHashRate(double hash_rate) { hash_rate_.store(hash_rate, std::memory_order_relaxed); }

  void OutputNodeState(const Node& n) { OutputNodeState(n.RootNodeType()); }

  /// 入れ子のPV探索から、開始局面の攻守で探索情報を表示する。
  void OutputNodeState(NodeType root_node_type);

  void OutputResult(NodeState state,
                    MovesFromRootView pv,
                    FinalPvStatus pv_status = FinalPvStatus::kComplete,
                    std::optional<PvQualityInfo> pv_quality = std::nullopt);

 private:
  void UpdateHashRate();

  SearchState BuildState() const;

  /// 全root候補に証明上界がある場合だけ、防御側rootの最大手数を返す。
  std::optional<Score::ScoreValue> ProvenDefenseRootUpperBound() const;

  /// `first` から、TT上の最善の子を辿った進捗PVを返す。未探索の局面（その手まで）・千日手手前で止める。
  std::vector<Move> ConstructProgressPv(Move first) const;

  MultiPVInfo BuildMultiPVInfo(NodeType root_node_type) const;
  EngineOutputInterface& output_;

  SearchMonitor& monitor_;
  tt::TranspositionTable& tt_;
  const EngineOption& option_;
  const RootMoves& moves_;
  const LocalExpansion& root_expansion_;

  Score score_;
  bool score_is_bound_{};
  Move best_move_{MOVE_NONE};
  ScoreMaker score_maker_;
  const std::unordered_set<Move>* failed_pvs_;
  std::atomic<double> hash_rate_{};
  std::string root_sfen_;
  NodeType root_node_type_{NodeType::kOrNode};
};

}  // namespace komori::search

#endif  // KOMORI_SEARCH_REPORT_SEARCH_INFO_REPORTER_HPP_
