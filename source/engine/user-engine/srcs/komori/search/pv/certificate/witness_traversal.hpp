#ifndef KOMORI_SEARCH_PV_CERTIFICATE_WITNESS_TRAVERSAL_HPP_
#define KOMORI_SEARCH_PV_CERTIFICATE_WITNESS_TRAVERSAL_HPP_

#include <vector>

#include "komori/common/defer.hpp"
#include "komori/search/pv/types/certificate.hpp"
#include "komori/search/pv/types/repair_state.hpp"
#include "komori/search/pv/types/request_and_value.hpp"

namespace komori::search {
/// 採用witnessの実履歴を子から親へ訪問する。中断・成功時も呼出元の盤面と履歴へ戻す。
template <typename ShouldStop, typename Visitor>
bool VisitSelectedPvWitnessChildFirst(Node& n,
                                      const PvWitnessNode* expected,
                                      const ShouldStop& should_stop,
                                      const Visitor& visitor) {
  const auto root_depth = n.GetDepth();
  const auto restore = Defer([&] {
    while (n.GetDepth() > root_depth) {
      n.UndoMove();
    }
  });
  std::vector<const PvWitnessNode*> path;
  // 再帰の各段に大きな局所repair/履歴を保持しない。停止判定は従来と同じ下降時だけ行う。
  while (expected) {
    const PvWitnessContext context{n.BoardKey(), n.GetPathKey(), n.OrHand(),
                                   n.AndHand(),  n.GetDepth(),   n.GetNodeType()};
    if (expected->Context() != context || should_stop()) {
      // 訪問しなかった子の一手を戻し、既に通過した親から修復を続ける。
      if (!path.empty()) {
        n.UndoMove();
      }
      break;
    }
    path.push_back(expected);
    const auto move = expected->GetMove();
    if (!expected->Next() || move == MOVE_NONE || !n.Pos().template pseudo_legal_s<true>(move) ||
        !n.Pos().legal(move) || (n.GetNodeType() == NodeType::kOrNode && !n.Pos().gives_check(move))) {
      break;
    }
    n.DoMove(move);
    expected = expected->Next().get();
  }
  while (!path.empty()) {
    if (visitor(path.back())) {
      return true;
    }
    path.pop_back();
    if (!path.empty()) {
      n.UndoMove();
    }
  }
  return false;
}
}  // namespace komori::search

#endif  // KOMORI_SEARCH_PV_CERTIFICATE_WITNESS_TRAVERSAL_HPP_
