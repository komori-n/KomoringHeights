/**
 * @brief 手順構築のTT参照結果とResolveMate更新量の組み立て。TTのentryからlookup結果を作る。
 */
#ifndef KOMORI_SEARCH_PV_RESOLVE_RESOLVE_MATE_LOOKUP_HPP_
#define KOMORI_SEARCH_PV_RESOLVE_RESOLVE_MATE_LOOKUP_HPP_

#include <optional>
#include <vector>

#include "komori/search/pv/resolve/resolve_candidate.hpp"
#include "komori/search/pv/types/certificate.hpp"
#include "komori/search/pv/types/repair_state.hpp"
#include "komori/search/pv/types/request_and_value.hpp"
#include "komori/shogi/hands.hpp"
#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/node.hpp"
#include "komori/tt/entry.hpp"
#include "komori/tt/pv_lookup.hpp"
#include "komori/tt/search_result.hpp"

namespace komori::search {
namespace detail {
// 表示候補は詰みと不詰が共存するTT状態でも不詰を優先して棄却する。
bool HasKnownPvDisplayDisproof(const Node& n, tt::TranspositionTable& tt);
}  // namespace detail

MateLen MateResolutionLen(const tt::SearchResult& result);

bool IsTooLongResolveMateProven(const tt::SearchResult& result, MateLen max_len);

tt::SearchResult ResolveMateLookupMissUnknown();

tt::SearchResult MakeSearchResult(const NodeValue& entry, Move pv_move = MOVE_NONE);

/// 詰みの値 (pn=0, dn=無限大) を作る。実効余りは現局面の持駒との差から求める。
NodeValue MakeProvenValue(Hand current_hand, Hand proof_hand, MateLen len, PieceCount unused);

LookupEntry MakeLookupEntry(Hand current_hand, Hand proof_hand, MateLen len, PieceCount unused, bool resolved = false);

bool IsSameProvenEntry(const LookupEntry& lhs, const LookupEntry& rhs);

std::optional<LookupEntry> LookupFromFinalResult(Hand current_hand,
                                                 const tt::SearchResult& result,
                                                 bool resolved = false);

LookupEntry LookupFromSearchResult(Hand current_hand, const tt::SearchResult& result, bool in_tt = true);

NodeValue MakeProvenOrNodeValue(const Node& node, Move move, const LookupEntry& child_lookup);

NodeValue MakeOrDisproofUpdate(const Node& node,
                               const ResolveCandidate& selected_candidate,
                               const std::vector<ResolveCandidate>& candidates);

NodeValue MakeOrDisproofUpdate(const Node& node, const ResolveCandidate& selected_candidate);

NodeValue MakeAndDisproofUpdate(const Node& node, const ResolveCandidate& selected_candidate);

NodeValue MakeAndNodeValue(const Node& node,
                           const LookupEntry& selected_child_lookup,
                           Hand proof_hand,
                           MateLen len,
                           bool proof_by_invalid_drop);

LookupEntry MakeTerminalEntry(const Node& terminal_node, bool proof_by_invalid_drop);

std::optional<Hand> MakeAndProofHand(const Node& parent,
                                     const std::vector<ResolveCandidate>& candidates,
                                     bool proof_by_invalid_drop);

std::optional<Hand> MakeAndProofHand(const Node& parent, const ResolveCandidate& candidate, bool proof_by_invalid_drop);

/// PV 用 TT 参照の結果から `LookupEntry` を作る。`resolved` は `resolved_from_protection` のときだけ TT の保護を写す。
LookupEntry LookupFromPvLookup(Hand current_hand, const tt::PvLookupResult& found, bool resolved_from_protection);

std::optional<LookupEntry> PickLookupEntry(Hand current_hand,
                                           const tt::PvLookup& lookup,
                                           bool resolved_from_protection);

struct ProtectedResultLookupState {
  ProtectedResultLookupState(const Node& n_in, MateLen max_len_in, MateLen result_len_in, Move result_move_in)
      : n{n_in}, max_len{max_len_in}, result_len{result_len_in}, result_move{result_move_in} {}

  // VisitProtectedResultEntry() の実行中だけ有効な局面を参照する非所有view。
  const Node& n;  // NOLINT(cppcoreguidelines-avoid-const-or-ref-data-members)
  MateLen max_len{MateLen::Zero()};
  MateLen result_len{MateLen::Zero()};
  Move result_move{MOVE_NONE};
  std::optional<LookupEntry> best;
  PieceCount best_extra_hand{std::numeric_limits<PieceCount>::max()};
  Move best_move{MOVE_NONE};
};

void VisitProtectedResultEntry(ProtectedResultLookupState& state,
                               const tt::EntrySnapshot& entry,
                               tt::ProtectionGeneration protection_generation);

}  // namespace komori::search
#endif  // KOMORI_SEARCH_PV_RESOLVE_RESOLVE_MATE_LOOKUP_HPP_
