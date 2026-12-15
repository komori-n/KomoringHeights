#ifndef KOMORI_SEARCH_CONSTRUCT_PORT_PV_DIAGNOSTICS_HPP_
#define KOMORI_SEARCH_CONSTRUCT_PORT_PV_DIAGNOSTICS_HPP_

#include <algorithm>
#include <cstdint>
#include <functional>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "komori/search/construct/port/pv_construction_session.hpp"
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
inline std::string FormatChangedSelectionLens(const std::vector<ResolveCandidate>& candidates,
                                              Move old_move,
                                              Move new_move) {
  const auto proven_len = [&](Move move) -> std::optional<MateLen> {
    const auto it = std::find_if(candidates.begin(), candidates.end(), [&](const ResolveCandidate& candidate) {
      return candidate.move == move && candidate.lookup.pn == 0;
    });
    if (it == candidates.end()) {
      return std::nullopt;
    }
    return it->lookup.len + 1;
  };
  const std::optional<MateLen> old_len = proven_len(old_move);
  const std::optional<MateLen> new_len = proven_len(new_move);
  std::ostringstream oss;
  oss << " old_len=";
  if (old_len) {
    oss << *old_len;
  } else {
    oss << "none";
  }
  oss << " new_len=";
  if (new_len) {
    oss << *new_len;
  } else {
    oss << "none";
  }
  const char* direction = "unknown";
  if (old_len && new_len) {
    direction = *new_len > *old_len ? "longer" : (*new_len < *old_len ? "shorter" : "equal");
  }
  oss << " direction=" << direction;
  return oss.str();
}

inline void TracePvRootReturn(SearchInfoReporter* reporter,
                              const PvEnv& env,
                              const Node& n,
                              const char* function,
                              int line) {
  if (!reporter || n.GetDepth() != 1 || !env.trace) {
    return;
  }
  reporter->DiagStream() << "pv return function=" << function << " line=" << line;
}

}  // namespace komori::search
#endif  // KOMORI_SEARCH_CONSTRUCT_PORT_PV_DIAGNOSTICS_HPP_
