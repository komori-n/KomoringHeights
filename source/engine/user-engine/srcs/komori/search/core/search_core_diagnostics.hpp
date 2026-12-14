#ifndef KOMORI_SEARCH_CORE_SEARCH_CORE_DIAGNOSTICS_HPP_
#define KOMORI_SEARCH_CORE_SEARCH_CORE_DIAGNOSTICS_HPP_

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "komori/search/core/search_core.hpp"
#include "komori/search/core/search_core_internal.hpp"
#include "komori/search/pv/types/pv_diag.hpp"
#include "komori/search/report/search_info_reporter.hpp"
#include "komori/shogi/node.hpp"

namespace komori::search {
/// `reporter` が `nullptr` なら `nullptr`（出力しない）。
inline PvDiagSink MakePvDiagSink(SearchInfoReporter* reporter) {
  if (reporter == nullptr) {
    return nullptr;
  }
  return [reporter](const std::string& message) { reporter->DiagStream() << message; };
}

/// `changed_selection` 診断用の追記文字列(`old_len=... new_len=... direction=...`)を返す。
/// 親側の `MateLen`(子 `len + 1`、証明済み候補なしは `none`)と長短方向を `candidates` から求め、選択には使わない。
std::string FormatChangedSelectionLens(const std::vector<ResolveCandidate>& candidates, Move old_move, Move new_move);

void TracePvRootReturn(SearchInfoReporter* reporter, const PvEnv& env, const Node& n, const char* function, int line);

}  // namespace komori::search
#endif  // KOMORI_SEARCH_CORE_SEARCH_CORE_DIAGNOSTICS_HPP_
