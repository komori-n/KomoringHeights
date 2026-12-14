#ifndef KOMORI_SEARCH_PARAMS_THREAD_INITIALIZATION_HPP_
#define KOMORI_SEARCH_PARAMS_THREAD_INITIALIZATION_HPP_

#include "komori/search/params/evaluation_parameters.hpp"
#include "komori/shogi/typedefs.hpp"

namespace komori::search {
/// 探索開始前に呼び出すこと。
inline void InitializeThread(std::uint32_t id) {
  InitEvaluationParameters(id);
}
}  // namespace komori::search

#endif  // KOMORI_SEARCH_PARAMS_THREAD_INITIALIZATION_HPP_
