#ifndef KOMORI_SEARCH_REPORT_SEARCH_STATE_HPP_
#define KOMORI_SEARCH_REPORT_SEARCH_STATE_HPP_

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "komori/search/report/score.hpp"
#include "komori/shogi/typedefs.hpp"

namespace komori::search {
enum class FinalPvStatus { kComplete, kDisabled, kIncomplete };

/// 最終PVの品質情報。`info string kh_pv_quality` の各項目に対応する。
struct PvQualityInfo {
  std::string exit{"not_run"};
  std::string stopped{"none"};  ///< 止まった原因。none/search/pv_budget。終了理由とは別
  /// 手順の由来。resolve_mate/repair_walk/fallback/line_readback/root_retsq_line/root_retsq_bound/none。終了理由とは別
  std::string origin{"none"};
  std::string repair_budget_hit{"none"};   ///< nodes/calls/none
  std::optional<std::uint32_t> unused;     ///< 検証できないとき空
  std::string terminal{"invalid"};         ///< strict/immediate_capture/...
  std::vector<std::string> session_exits;  ///< 終了順の各sessionの終了理由。根sessionが最後
  std::uint64_t rolled_back_nodes{};       ///< 全幅probeなどで戻したnode数。thread counterから引かれる
};

struct SearchState {
  NodeState node_state{NodeState::kUnknown};
  std::optional<Move> best_move;
  std::optional<std::uint64_t> nps;
  std::optional<std::uint64_t> nodes;
  std::optional<double> hashfull;  ///< [0, 1]
  std::optional<TimePoint> elapsed_time;
  std::optional<Score> score;
  bool score_is_bound{};
  bool show_multipv{};  ///< `info` に `multipv N` を出すか（MultiPV > 1 のときだけ true）

  FinalPvStatus final_pv_status{FinalPvStatus::kComplete};
  std::optional<PvQualityInfo> pv_quality;
};

struct PVInfo {
  std::optional<Depth> depth;
  std::optional<Depth> sel_depth;
  std::optional<Score> score;
  std::vector<Move> pv;
  bool score_is_bound{};  ///< 手順構築中の詰み手数による評価値の片側境界
  bool suppress_score{};  ///< 根全体の境界を保証できない場合、共通 score にも fallback しない
};

using MultiPVInfo = std::vector<PVInfo>;
}  // namespace komori::search

#endif  // KOMORI_SEARCH_REPORT_SEARCH_STATE_HPP_
