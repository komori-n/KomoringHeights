#ifndef KOMORI_SEARCH_EXPANSION_EXPANSION_EVALUATOR_HPP_
#define KOMORI_SEARCH_EXPANSION_EXPANSION_EVALUATOR_HPP_

#include <algorithm>
#include <cstdint>

#include "komori/search/expansion/expansion_view.hpp"
#include "komori/search/expansion/search_thresholds.hpp"
#include "komori/shogi/node.hpp"
#include "komori/shogi/splitted_hand.hpp"
#include "komori/shogi/typedefs.hpp"
#include "komori/tt/search_result.hpp"

namespace komori::search {

namespace detail {

inline bool PreferAndProofChildByUnused(const Node& n,
                                        const tt::SearchResult& candidate,
                                        const tt::SearchResult& current) {
  const auto& candidate_data = candidate.GetProvenData();
  const auto& current_data = current.GetProvenData();
  const PieceCount candidate_effective_unused =
      candidate_data.unused + ExtraHandCount(n.OrHand(), candidate_data.proof_hand);
  const PieceCount current_effective_unused = current_data.unused + ExtraHandCount(n.OrHand(), current_data.proof_hand);
  const bool candidate_has_unused = candidate_effective_unused > 0;
  const bool current_has_unused = current_effective_unused > 0;

  if (candidate_has_unused != current_has_unused) {
    return !candidate_has_unused;
  }
  if (candidate_effective_unused != current_effective_unused) {
    return candidate_effective_unused < current_effective_unused;
  }
  if (candidate_data.len != current_data.len) {
    return candidate_data.len > current_data.len;
  }
  return false;
}

template <typename Comparer>
tt::SearchResult MakeProvenResult(const ExpansionView<Comparer>& view, const Node& n) {
  const auto [best_move, best_result] = view[0];
  if (n.GetNodeType() == NodeType::kOrNode) {
    const tt::ProvenData& data = best_result.GetProvenData();
    const auto proof_hand = BeforeHand(n.Pos(), best_move, data.proof_hand);
    PieceCount unused = data.unused;
    if (n.Pos().capture(best_move) && data.proof_hand == proof_hand) {
      unused++;
    }
    return tt::SearchResult::MakeProven(proof_hand, data.len + 1, unused, best_move);
  }
  const tt::DisprovenData& data = best_result.GetDisprovenData();
  auto disproof_hand = data.disproof_hand;
  if (is_drop(best_move)) {
    const auto pr = move_dropped_piece(best_move);
    const auto piece_count = hand_count(Merge(n.OrHand(), n.AndHand()), pr);
    const auto disproof_piece_count = hand_count(disproof_hand, pr);
    if (piece_count - disproof_piece_count <= 0) {
      sub_hand(disproof_hand, pr, disproof_piece_count - piece_count + 1);
    }
  }
  if (data.RepetitionStart()) {
    // kRepetitionStartDepthLimit は全深さで `depth < n.GetDepth()` を満たし、深さ上限の印として root まで伝わる。
    const auto depth = data.repetition_start;
    if (depth < n.GetDepth()) {
      return tt::SearchResult::MakeRepetition(n.OrHand(), depth);
    }
  }
  return tt::SearchResult::MakeDisproven(disproof_hand);
}

template <typename Comparer>
tt::SearchResult MakeDisprovenResult(const ExpansionView<Comparer>& view, const Node& n) {
  if (n.GetNodeType() == NodeType::kOrNode) {
    SplittedHand splitted_hand = SplittedHand::Full();
    for (const auto& [child_move, result] : view) {
      const auto child_disproof_hand = BeforeHand(n.Pos(), child_move, result.GetDisprovenData().disproof_hand);
      splitted_hand.MergeByMin(child_disproof_hand);
    }
    if (!view.Empty()) {
      const tt::SearchResult result = view.GetResult(0);
      const tt::DisprovenData data = result.GetDisprovenData();
      if (data.RepetitionStart()) {
        const auto depth = data.repetition_start;
        if (depth < n.GetDepth()) {
          return tt::SearchResult::MakeRepetition(n.OrHand(), depth);
        }
      }
    }
    const auto disproof_hand = RemoveIfHandGivesOtherChecks(n.Pos(), splitted_hand.ToHand());
    return tt::SearchResult::MakeDisproven(disproof_hand);
  }
  SplittedHand splitted_hand = SplittedHand::Zero();
  bool has_unused_child = false;
  Hand unused_child_hand = HAND_ZERO;
  PieceCount unused_child_unused = 0;
  tt::SearchResult unused_child_result{};
  MateLen mate_len = MateLen::Minus1();
  Move best_move = MOVE_NONE;
  for (const auto& [move, result] : view) {
    const tt::ProvenData& data = result.GetProvenData();
    splitted_hand.MergeByMax(data.proof_hand);
    if (!has_unused_child || PreferAndProofChildByUnused(n, result, unused_child_result)) {
      has_unused_child = true;
      unused_child_hand = data.proof_hand;
      unused_child_unused = data.unused;
      unused_child_result = result;
    }
    if (data.len > mate_len) {
      mate_len = data.len;
      best_move = move;
    }
  }
  const auto proof_hand = AddIfHandGivesOtherEvasions(n.Pos(), splitted_hand.ToHand());
  const PieceCount added_proof_hand_count = Count(proof_hand - unused_child_hand);
  const PieceCount unused = unused_child_unused + added_proof_hand_count;
  return tt::SearchResult::MakeProven(proof_hand, mate_len + 1, unused, best_move);
}

template <typename Comparer>
tt::SearchResult GetUnknownResult(const ExpansionView<Comparer>& view, NodeType type, PnDn phi, PnDn delta) {
  const auto best_result = view.GetResult(0);
  const auto pn = type == NodeType::kOrNode ? phi : delta;
  const auto dn = type == NodeType::kOrNode ? delta : phi;
  return tt::SearchResult::MakeUnknown(pn, dn, best_result.SearchedLen() + 1);
}

}  // namespace detail

template <typename Comparer>
PnDn Phi(const ExpansionView<Comparer>& view, NodeType type) {
  if (view.Empty()) {
    return kInfinitePnDn;
  }
  return view.GetResult(0).Phi(type);
}

namespace detail {

template <typename Comparer>
PnDn DeltaFromPhi(const ExpansionView<Comparer>& view, PnDn phi) {
  if (phi == 0) {
    return kInfinitePnDn;
  }
  if (phi == kInfinitePnDn) {
    return 0;
  }
  return view.Results().Delta();
}

}  // namespace detail

template <typename Comparer>
PnDn Delta(const ExpansionView<Comparer>& view, NodeType type) {
  return detail::DeltaFromPhi(view, Phi(view, type));
}

template <typename Comparer>
PnDn Pn(NodeType type, const ExpansionView<Comparer>& view) {
  return type == NodeType::kOrNode ? Phi(view, type) : Delta(view, type);
}

template <typename Comparer>
PnDn Dn(NodeType type, const ExpansionView<Comparer>& view) {
  return type == NodeType::kOrNode ? Delta(view, type) : Phi(view, type);
}

template <typename Comparer>
PnDn SecondPhi(const ExpansionView<Comparer>& view, NodeType type) {
  if (view.Size() <= 1) {
    return kInfinitePnDn;
  }
  return view.GetResult(1).Phi(type);
}

template <typename Comparer>
SearchThresholds CalcChildThresholds(const ExpansionView<Comparer>& view,
                                     NodeType type,
                                     const SearchThresholds& thresholds) {
  const PnDn thphi = ::komori::Phi(thresholds.thpn, thresholds.thdn, type);
  const PnDn thdelta = ::komori::Delta(thresholds.thpn, thresholds.thdn, type);
  const PnDn child_thphi = std::min<PnDn>(thphi, SecondPhi(view, type) + kPnDnStep);
  const PnDn child_thdelta = sub_sat<PnDn>(thdelta, view.Results().DeltaExceptMax());
  return type == NodeType::kOrNode ? SearchThresholds{child_thphi, child_thdelta}
                                   : SearchThresholds{child_thdelta, child_thphi};
}

template <typename Comparer>
tt::SearchResult Accumulate(const ExpansionView<Comparer>& view, const Node& n) {
  const NodeType type = n.GetNodeType();
  const auto phi = Phi(view, type);
  if (phi == 0) {
    return detail::MakeProvenResult(view, n);
  }
  const auto delta = detail::DeltaFromPhi(view, phi);
  if (delta == 0) {
    return detail::MakeDisprovenResult(view, n);
  }
  return detail::GetUnknownResult(view, type, phi, delta);
}

}  // namespace komori::search

#endif  // KOMORI_SEARCH_EXPANSION_EXPANSION_EVALUATOR_HPP_
