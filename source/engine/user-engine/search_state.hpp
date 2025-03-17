/**
 * @file search_state.hpp
 */
#ifndef KOMORI_SEARCH_STATE_HPP_
#define KOMORI_SEARCH_STATE_HPP_

#include <optional>
#include <vector>

#include "score.hpp"
#include "typedefs.hpp"

namespace komori {
/**
 * @brief 探索状態を表す構造体
 */
struct SearchState {
  std::optional<Move> best_move;          ///< 現在の最善手
  std::optional<std::uint64_t> nps;       ///< NPS
  std::optional<std::uint64_t> nodes;     ///< 探索ノード数
  std::optional<double> hashfull;         ///< ハッシュ使用率 [0, 1]
  std::optional<Depth> depth;             ///< 現在の探索深さ
  std::optional<Depth> sel_depth;         ///< 選択的探索深さ
  std::optional<TimePoint> elapsed_time;  ///< 探索時間
  std::optional<Score> score;             ///< 探索評価値
};

/**
 * @brief Principal Variation の情報を表す構造体
 */
struct PVInfo {
  std::optional<Depth> depth;      ///< 現在の探索深さ
  std::optional<Depth> sel_depth;  ///< 選択的探索深さ
  std::optional<Score> score;      ///< 探索評価値
  std::vector<Move> pv;            ///< Principal Variation
};

/// MultiPV の情報を表す構造体
using MultiPVInfo = std::vector<PVInfo>;
}  // namespace komori

#endif  // KOMORI_SEARCH_STATE_HPP_
