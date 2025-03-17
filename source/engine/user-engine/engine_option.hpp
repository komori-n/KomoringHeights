/**
 * @file engine_option.hpp
 */
#ifndef KOMORI_ENGINE_OPTION_HPP_
#define KOMORI_ENGINE_OPTION_HPP_

#include <cstdint>

namespace komori {
/**
 * @brief 評価値の計算方法。詰将棋エンジンでは評価値を計算する決まった方法がないので選べるようにしておく。
 */
enum class ScoreCalculationMethod {
  kNone,     ///< 詰み／不詰が確定するまで評価値を表示しない
  kDn,       ///< dnをそのまま評価値として出す
  kMinusPn,  ///< -pnをそのまま評価値として出す
  kPonanza,  ///< ポナンザ定数を用いた勝率 <-> 評価値変換
};

/**
 * @brief 余詰探索の度合い。
 */
enum class PostSearchLevel {
  kNone,        ///< 余詰探索なし
  kUpperBound,  ///< Upper bound に一致する長さの手順を見つけるまで
  kMinLength,   ///< 最短手順を探す
};

struct EngineOption {
  // NOLINTBEGIN(misc-non-private-member-variables-in-classes)
  std::uint64_t hash_mb;   ///< ハッシュサイズ[MB]
  std::uint32_t threads;   ///< スレッド数
  std::uint32_t multi_pv;  ///< MultiPV

  std::uint64_t nodes_limit;  ///< 探索局面数制限。探索量に制限がないとき、2^64-1。
  std::uint64_t pv_interval;  ///< 探索進捗を表示する間隔[ms]

  ScoreCalculationMethod score_method;  ///< スコアの計算法
  PostSearchLevel post_search_level;    ///< 余詰探索の度合い
  // NOLINTEND(misc-non-private-member-variables-in-classes)

  /**
   * @brief エンジンオプションが正しいかどうかを検証する
   * @return 正しい場合は true、そうでない場合は false
   */
  bool Verify() const;
};

inline bool EngineOption::Verify() const {
  return hash_mb > 0 && threads > 0 && multi_pv > 0 && nodes_limit > 0;
}
}  // namespace komori

#endif  // KOMORI_ENGINE_OPTION_HPP_
