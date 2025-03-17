/**
 * @file engine_output_interface.hpp
 */
#ifndef KOMORI_ENGINE_OUTPUT_INTERFACE_HPP_
#define KOMORI_ENGINE_OUTPUT_INTERFACE_HPP_

#include "search_state.hpp"

namespace komori {
/**
 * @brief 探索情報および探索メッセージを出力するためのインターフェースクラス
 */
class EngineOutputInterface {
 public:
  EngineOutputInterface() = default;
  EngineOutputInterface(const EngineOutputInterface&) = delete;
  EngineOutputInterface& operator=(const EngineOutputInterface&) = delete;
  EngineOutputInterface(EngineOutputInterface&&) = delete;
  EngineOutputInterface& operator=(EngineOutputInterface&&) = delete;
  virtual ~EngineOutputInterface() = default;

  /**
   * @brief 探索情報を出力する
   * @param state 探索情報
   * @param multi_pv MultiPV 情報
   */
  virtual void operator()(const SearchState& state, const MultiPVInfo& multi_pv) = 0;

  /**
   * @brief 探索メッセージを出力する
   * @param state 探索情報
   * @param message 探索メッセージ
   */
  virtual void operator()(const SearchState& state, std::string_view message) = 0;
};
}  // namespace komori

#endif  // KOMORI_ENGINE_OUTPUT_INTERFACE_HPP_
