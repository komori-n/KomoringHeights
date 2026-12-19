#include "komori/search/pv/resolve/resolve_mate_lookup.hpp"

#include <algorithm>
#include <limits>
#include <optional>
#include <vector>

#include "komori/search/pv/resolve/resolve_candidate.hpp"
#include "komori/shogi/splitted_hand.hpp"
#include "komori/tt/pv_lookup.hpp"
#include "komori/tt/transposition_table.hpp"

namespace komori::search {

MateLen MateResolutionLen(const tt::SearchResult& result) {
  if (result.Pn() == 0) {
    return result.GetProvenData().len;
  }
  if (result.Dn() == 0) {
    return result.GetDisprovenData().len;
  }
  return result.GetUnknownData().searched_len;
}

bool IsTooLongResolveMateProven(const tt::SearchResult& result, MateLen max_len) {
  return result.Pn() == 0 && MateResolutionLen(result) > max_len;
}

tt::SearchResult ResolveMateLookupMissUnknown() {
  return tt::SearchResult::MakeUnknown(kPnDnStep, kPnDnStep);
}

tt::SearchResult MakeSearchResult(const NodeValue& entry, Move pv_move) {
  if (entry.pn == 0) {
    return tt::SearchResult::MakeProven(entry.hand, entry.len, entry.unused, pv_move);
  }
  if (entry.dn == 0) {
    if (entry.repetition_start < kMaxDepthFromRoot) {
      return tt::SearchResult::MakeRepetition(entry.hand, entry.repetition_start, entry.len);
    }
    return tt::SearchResult::MakeDisproven(entry.hand, entry.len);
  }
  return tt::SearchResult::MakeUnknown(std::max<PnDn>(kPnDnStep, entry.pn), std::max<PnDn>(kPnDnStep, entry.dn),
                                       entry.len);
}

NodeValue MakeProvenValue(Hand current_hand, Hand proof_hand, MateLen len, PieceCount unused) {
  NodeValue value;
  value.hand = proof_hand;
  value.len = len;
  value.unused = unused;
  value.effective_unused = unused + ExtraHandCount(current_hand, proof_hand);
  return value;
}

LookupEntry MakeLookupEntry(Hand current_hand, Hand proof_hand, MateLen len, PieceCount unused, bool resolved) {
  return LookupEntry{MakeProvenValue(current_hand, proof_hand, len, unused), resolved};
}

bool IsSameProvenEntry(const LookupEntry& lhs, const LookupEntry& rhs) {
  return lhs.pn == 0 && rhs.pn == 0 && lhs.dn == rhs.dn && lhs.hand == rhs.hand && lhs.len == rhs.len &&
         lhs.unused == rhs.unused;
}

std::optional<LookupEntry> LookupFromFinalResult(Hand current_hand, const tt::SearchResult& result, bool resolved) {
  if (result.Pn() != 0) {
    return std::nullopt;
  }

  const tt::ProvenData& data = result.GetProvenData();
  return MakeLookupEntry(current_hand, data.proof_hand, data.len, data.unused, resolved);
}

LookupEntry LookupFromSearchResult(Hand current_hand, const tt::SearchResult& result, bool in_tt) {
  if (result.Pn() == 0) {
    // result.Pn() == 0 なら LookupFromFinalResult() は必ず値を返す。
    LookupEntry entry = *LookupFromFinalResult(current_hand, result);  // NOLINT(bugprone-unchecked-optional-access)
    entry.in_tt = in_tt;
    return entry;
  }
  if (result.Dn() == 0) {
    LookupEntry entry;
    const tt::DisprovenData& data = result.GetDisprovenData();
    entry.hand = data.disproof_hand;
    entry.len = data.len;
    entry.pn = kInfinitePnDn;
    entry.dn = 0;
    entry.in_tt = in_tt;
    entry.repetition_start = data.repetition_start;
    return entry;
  }

  LookupEntry entry;
  entry.hand = current_hand;
  entry.len = result.GetUnknownData().searched_len;
  entry.pn = std::max<PnDn>(kPnDnStep, result.Pn());
  entry.dn = std::max<PnDn>(kPnDnStep, result.Dn());
  entry.in_tt = in_tt;
  return entry;
}

NodeValue MakeProvenOrNodeValue(const Node& node, Move move, const LookupEntry& child_lookup) {
  const Hand proof_hand = BeforeHand(node.Pos(), move, child_lookup.hand);
  PieceCount unused = child_lookup.unused;
  if (node.Pos().capture(move) && child_lookup.hand == proof_hand) {
    ++unused;
  }
  NodeValue value = MakeProvenValue(node.OrHand(), proof_hand, child_lookup.len + 1, unused);
  value.pn = child_lookup.pn;
  value.dn = child_lookup.dn;
  return value;
}

namespace {

MateLen ParentDisproofLen(MateLen child_len) {
  return child_len >= MateLen::MaxLen() ? MateLen::MaxLen() : child_len + 1;
}

Hand RemoveAbsentPieceTypes(Hand hand, Hand available_hand) {
  KOMORI_HAND_LOOP_UNROLL for (PieceType pr = PIECE_HAND_ZERO; pr < PIECE_HAND_NB; ++pr) {
    if (!hand_exists(available_hand, pr)) {
      RemoveAll(hand, pr);
    }
  }
  return hand;
}

Hand MakeOrNodeDisproofHand(const Node& node, const std::vector<ResolveCandidate>& candidates) {
  SplittedHand disproof_hand{BeforeHand(node.Pos(), candidates.front().move, candidates.front().lookup.hand)};
  for (std::size_t i = 1; i < candidates.size(); ++i) {
    disproof_hand.MergeByMin(BeforeHand(node.Pos(), candidates[i].move, candidates[i].lookup.hand));
  }
  return RemoveAbsentPieceTypes(disproof_hand.ToHand(), node.OrHand());
}

template <typename MakeDisproofHand>
NodeValue MakeOrDisproofUpdateWith(const Node& node,
                                   const ResolveCandidate& selected_candidate,
                                   MakeDisproofHand&& make_disproof_hand) {
  const bool propagate_repetition = selected_candidate.lookup.repetition_start < node.GetDepth();
  const Hand disproof_hand = propagate_repetition ? node.OrHand() : make_disproof_hand();
  return NodeValue{disproof_hand,
                   ParentDisproofLen(selected_candidate.lookup.len),
                   0,
                   0,
                   selected_candidate.lookup.pn,
                   selected_candidate.lookup.dn,
                   propagate_repetition ? selected_candidate.lookup.repetition_start : kMaxDepthFromRoot};
}

}  // namespace

NodeValue MakeOrDisproofUpdate(const Node& node,
                               const ResolveCandidate& selected_candidate,
                               const std::vector<ResolveCandidate>& candidates) {
  return MakeOrDisproofUpdateWith(node, selected_candidate, [&] { return MakeOrNodeDisproofHand(node, candidates); });
}

NodeValue MakeOrDisproofUpdate(const Node& node, const ResolveCandidate& selected_candidate) {
  return MakeOrDisproofUpdateWith(node, selected_candidate, [&] {
    return RemoveAbsentPieceTypes(
        SplittedHand{BeforeHand(node.Pos(), selected_candidate.move, selected_candidate.lookup.hand)}.ToHand(),
        node.OrHand());
  });
}

NodeValue MakeAndDisproofUpdate(const Node& node, const ResolveCandidate& selected_candidate) {
  const bool propagate_repetition = selected_candidate.lookup.repetition_start < node.GetDepth();
  Hand disproof_hand = selected_candidate.lookup.hand;
  if (is_drop(selected_candidate.move)) {
    const PieceType pr = move_dropped_piece(selected_candidate.move);
    const int available_count = hand_count(Merge(node.OrHand(), node.AndHand()), pr);
    const int disproof_count = hand_count(disproof_hand, pr);
    if (available_count - disproof_count <= 0) {
      sub_hand(disproof_hand, pr, disproof_count - available_count + 1);
    }
  }
  if (propagate_repetition) {
    disproof_hand = node.OrHand();
  }
  return NodeValue{disproof_hand,
                   ParentDisproofLen(selected_candidate.lookup.len),
                   0,
                   0,
                   selected_candidate.lookup.pn,
                   selected_candidate.lookup.dn,
                   propagate_repetition ? selected_candidate.lookup.repetition_start : kMaxDepthFromRoot};
}

NodeValue MakeAndNodeValue(const Node& node,
                           const LookupEntry& selected_child_lookup,
                           Hand proof_hand,
                           MateLen len,
                           bool proof_by_invalid_drop) {
  // 無効合駒だけで証明するときの証明駒は現局面の持駒で、実効余りは駒余りと一致する。
  const Hand adjusted_hand = proof_by_invalid_drop ? node.OrHand() : proof_hand;
  const PieceCount unused = selected_child_lookup.unused + Count(adjusted_hand - selected_child_lookup.hand);
  NodeValue value = MakeProvenValue(node.OrHand(), adjusted_hand, len, unused);
  value.dn = selected_child_lookup.dn;
  return value;
}

LookupEntry MakeTerminalEntry(const Node& terminal_node, bool proof_by_invalid_drop) {
  const Hand proof_hand =
      proof_by_invalid_drop ? terminal_node.OrHand() : AddIfHandGivesOtherEvasions(terminal_node.Pos(), HAND_ZERO);
  return MakeLookupEntry(terminal_node.OrHand(), proof_hand, MateLen::Zero(), Count(proof_hand));
}

std::optional<Hand> MakeAndProofHand(const Node& parent,
                                     const std::vector<ResolveCandidate>& candidates,
                                     bool proof_by_invalid_drop) {
  for (const auto& candidate : candidates) {
    if (candidate.lookup.pn != 0) {
      return std::nullopt;
    }
  }

  if (proof_by_invalid_drop) {
    return parent.OrHand();
  }

  SplittedHand proof_hand = SplittedHand::Zero();
  for (const auto& candidate : candidates) {
    proof_hand.MergeByMax(candidate.lookup.hand);
  }
  return AddIfHandGivesOtherEvasions(parent.Pos(), proof_hand.ToHand());
}

std::optional<Hand> MakeAndProofHand(const Node& parent,
                                     const ResolveCandidate& candidate,
                                     bool proof_by_invalid_drop) {
  if (candidate.lookup.pn != 0) {
    return std::nullopt;
  }
  if (proof_by_invalid_drop) {
    return parent.OrHand();
  }
  return AddIfHandGivesOtherEvasions(parent.Pos(), candidate.lookup.hand);
}

namespace {

std::optional<LookupEntry> MakeLookupEntryFromEntry(const Node& n,
                                                    const tt::EntrySnapshot& entry,
                                                    tt::ProtectionGeneration protection_generation,
                                                    MateLen max_len,
                                                    bool require_searched_len,
                                                    bool require_usable_move,
                                                    bool require_protected) {
  if (!entry.IsProven()) {
    return std::nullopt;
  }
  if (require_protected && !entry.IsProtected(protection_generation)) {
    return std::nullopt;
  }
  if (!hand_is_equal_or_superior(n.OrHand(), entry.GetHand())) {
    return std::nullopt;
  }

  const MateLen entry_len = entry.SearchedLen() > MateLen::Zero() ? entry.SearchedLen() : entry.ProvenLen();
  if ((require_searched_len && entry.SearchedLen() <= MateLen::Zero()) || entry_len > max_len) {
    return std::nullopt;
  }

  const Move pv_move = entry.PvMove16() != Move16{MOVE_NONE} ? n.Pos().to_move(entry.PvMove16()) : MOVE_NONE;
  if (require_usable_move && !IsUsablePvMove(n, pv_move)) {
    return std::nullopt;
  }

  LookupEntry lookup_entry =
      MakeLookupEntry(n.OrHand(), entry.GetHand(), entry_len, entry.Unused(), entry.IsProtected(protection_generation));
  lookup_entry.in_tt = true;
  return lookup_entry;
}

}  // namespace

LookupEntry LookupFromPvLookup(Hand current_hand, const tt::PvLookupResult& found, bool resolved_from_protection) {
  LookupEntry entry = LookupFromSearchResult(current_hand, found.result, found.in_tt);
  if (resolved_from_protection) {
    entry.resolved = found.is_protected;
  }
  return entry;
}

std::optional<LookupEntry> PickLookupEntry(Hand current_hand,
                                           const tt::PvLookup& lookup,
                                           bool resolved_from_protection) {
  if (const auto found = lookup.Pick()) {
    return LookupFromPvLookup(current_hand, *found, resolved_from_protection);
  }
  return std::nullopt;
}

bool detail::HasKnownPvDisplayDisproof(const Node& n, tt::TranspositionTable& tt) {
  tt::PvLookup known{n.OrHand(), n.GetDepth()};
  tt.ForEachEntry(n, [&](const tt::Context& context, const tt::EntrySnapshot& entry, std::size_t) {
    known.Visit(entry, context.protection_generation);
  });
  return known.HasDisproof();
}

void VisitProtectedResultEntry(ProtectedResultLookupState& state,
                               const tt::EntrySnapshot& entry,
                               tt::ProtectionGeneration protection_generation) {
  auto candidate = MakeLookupEntryFromEntry(state.n, entry, protection_generation, state.max_len,
                                            /*require_searched_len=*/true,
                                            /*require_usable_move=*/true,
                                            /*require_protected=*/true);
  const Move entry_move = entry.PvMove16() != Move16{MOVE_NONE} ? state.n.Pos().to_move(entry.PvMove16()) : MOVE_NONE;
  if (!candidate || candidate->len != state.result_len || entry_move != state.result_move) {
    return;
  }

  const PieceCount extra_hand = ExtraHandCount(state.n.OrHand(), candidate->hand);
  if (!state.best || extra_hand < state.best_extra_hand ||
      (extra_hand == state.best_extra_hand && entry_move < state.best_move)) {
    state.best = *candidate;
    state.best_extra_hand = extra_hand;
    state.best_move = entry_move;
  }
}

}  // namespace komori::search
