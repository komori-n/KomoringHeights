/**
 * @brief 手順構築の witness・証明の小さな補助関数。探索コアに依存しない。
 */
#ifndef KOMORI_SEARCH_PV_TYPES_WITNESS_HELPERS_HPP_
#define KOMORI_SEARCH_PV_TYPES_WITNESS_HELPERS_HPP_

#include <array>
#include <cstdint>

#include "komori/search/pv/types/canonical_pool.hpp"
#include "komori/search/pv/types/certificate.hpp"
#include "komori/search/pv/types/request_and_value.hpp"
#include "komori/search/pv/types/witness_context.hpp"
#include "komori/shogi/moves.hpp"
#include "komori/shogi/node.hpp"

namespace komori::search {

// 大きい合法手配列を証明readerの子再帰まで保持せず、このframe内で破棄する。
[[gnu::noinline]] inline bool ContainsLegalPvMove(const Position& position, Move move) {
  return MoveList<LEGAL_ALL>{position}.contains(move);
}

[[gnu::noinline]] inline bool HasLegalPvMove(const Position& position) {
  return MoveList<LEGAL_ALL>{position}.size() != 0;
}

inline MateResolution MakeTerminalResolution(const NodeValue& update) {
  return MateResolution{update, nullptr, true};
}

inline MateResolution MakeNonWitnessResolution(const NodeValue& update) {
  return MateResolution{update, nullptr, false};
}

/// `value` の先の手順が `witness` で揃っているか。詰み上がりは続く手が無いので、空の証人で揃う。
inline bool HasCompleteWitness(const NodeValue& value, const PvNodePtr<const PvWitnessNode>& witness) {
  return witness != nullptr || (value.pn == 0 && value.len == MateLen::Zero());
}

inline PvWitnessContext WitnessContext(const Node& n) {
  return {n.BoardKey(), n.GetPathKey(), n.OrHand(), n.AndHand(), n.GetDepth(), n.GetNodeType()};
}

inline bool SamePvProof(const NodeValue& lhs, const NodeValue& rhs) {
  return lhs.pn == 0 && rhs.pn == 0 && lhs.repetition_start == kMaxDepthFromRoot &&
         rhs.repetition_start == kMaxDepthFromRoot && lhs.hand == rhs.hand && lhs.len == rhs.len &&
         lhs.unused == rhs.unused && lhs.effective_unused == rhs.effective_unused;
}

inline MateResolution PrependPvWitness(const Node& n,
                                       const NodeValue& update,
                                       Move move,
                                       const PvNodePtr<const PvWitnessNode>& child_witness) {
  const auto packed = PvCompletedState::TryPack(WitnessContext(n), update, move);
  if (!packed) {
    return MakeNonWitnessResolution(update);
  }
  const auto witness = MakePvCanonicalWitness(*packed, child_witness);
  return MateResolution{update, witness, static_cast<bool>(witness)};
}

inline MovesFromRoot MovesFromWitness(const MateResolution& result) {
  MovesFromRoot pv;
  for (auto witness = result.witness; witness != nullptr; witness = witness->Next()) {
    pv.Push(witness->GetMove());
  }
  return pv;
}

}  // namespace komori::search
#endif  // KOMORI_SEARCH_PV_TYPES_WITNESS_HELPERS_HPP_
