#ifndef KOMORI_TT_EVICTION_PRIORITY_HPP_
#define KOMORI_TT_EVICTION_PRIORITY_HPP_

#include <algorithm>
#include <cstddef>
#include <cstdint>

#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/typedefs.hpp"
#include "komori/tt/entry.hpp"

namespace komori::tt::detail {
enum class EntryKind : std::uint8_t { kUnknown, kDisproven, kProven };
inline constexpr std::size_t kEntryKinds = 3;

inline EntryKind KindOf(const Entry& entry) noexcept {
  if (entry.IsProven()) {
    return EntryKind::kProven;
  }
  return entry.IsDisproven() ? EntryKind::kDisproven : EntryKind::kUnknown;
}

/// 同じ種別の entry から追い出す 1 件を選ぶための値。
struct EvictionPriority {
  EntryKind kind{};
  Key board_key;
  Hand hand;
  Depth min_depth;
  MateLen searched_len;
  MateLen disproven_len;
  MateLen proven_len;
  PieceCount unused;
  bool is_or;
  PnDn pn;
  PnDn dn;
};

inline EvictionPriority MakeEvictionPriority(const Entry& entry, EntryKind kind, Color or_color) noexcept {
  return EvictionPriority{kind,
                          entry.BoardKey(),
                          entry.GetHand(),
                          entry.MinDepth(),
                          entry.SearchedLen(),
                          entry.DisprovenLen(),
                          entry.ProvenLen(),
                          entry.Unused(),
                          entry.IsBlack() == (or_color == BLACK),
                          entry.Pn(),
                          entry.Dn()};
}

inline bool EvictsUnknownBefore(const EvictionPriority& lhs, const EvictionPriority& rhs) noexcept {
  // AND局面の未解決エントリを先に削除し、OR局面は pn/dn が小さいものを優先する。
  if (lhs.is_or != rhs.is_or) {
    return !lhs.is_or;
  }
  if (lhs.is_or) {
    const PnDn lhs_min_pn_dn = std::min(lhs.pn, lhs.dn);
    const PnDn rhs_min_pn_dn = std::min(rhs.pn, rhs.dn);
    if (lhs_min_pn_dn != rhs_min_pn_dn) {
      return lhs_min_pn_dn < rhs_min_pn_dn;
    }
  }
  if (lhs.min_depth != rhs.min_depth) {
    return lhs.min_depth > rhs.min_depth;
  }
  const bool lhs_has_disproven = lhs.disproven_len >= MateLen::Zero();
  const bool rhs_has_disproven = rhs.disproven_len >= MateLen::Zero();
  if (lhs_has_disproven != rhs_has_disproven) {
    return !lhs_has_disproven;
  }
  if (lhs_has_disproven && lhs.disproven_len != rhs.disproven_len) {
    return lhs.disproven_len < rhs.disproven_len;
  }
  const bool lhs_has_searched_len = lhs.searched_len > MateLen::Zero();
  const bool rhs_has_searched_len = rhs.searched_len > MateLen::Zero();
  if (lhs_has_searched_len != rhs_has_searched_len) {
    return !lhs_has_searched_len;
  }
  if (lhs_has_searched_len && lhs.searched_len != rhs.searched_len) {
    return lhs.searched_len > rhs.searched_len;
  }
  if (lhs.board_key != rhs.board_key) {
    return lhs.board_key < rhs.board_key;
  }
  return lhs.hand < rhs.hand;
}

inline bool EvictsDisprovenBefore(const EvictionPriority& lhs, const EvictionPriority& rhs) noexcept {
  // OR局面の不詰を先に削除する。AND局面は短く再探索しやすい結果から削除する。
  if (lhs.is_or != rhs.is_or) {
    return lhs.is_or;
  }
  if (!lhs.is_or && lhs.disproven_len != rhs.disproven_len) {
    return lhs.disproven_len < rhs.disproven_len;
  }
  if (lhs.min_depth != rhs.min_depth) {
    return lhs.min_depth > rhs.min_depth;
  }
  if (lhs.disproven_len != rhs.disproven_len) {
    return lhs.disproven_len < rhs.disproven_len;
  }
  if (lhs.board_key != rhs.board_key) {
    return lhs.board_key < rhs.board_key;
  }
  return lhs.hand < rhs.hand;
}

inline bool EvictsProvenBefore(const EvictionPriority& lhs, const EvictionPriority& rhs) noexcept {
  // OR/AND を分けず手数の短い証明から削除する。1 手詰の OR は PV 修復で作り直せるので穴にならず、
  // AND の証明や長い証明を消すと親の証明に穴があく。
  if (lhs.proven_len != rhs.proven_len) {
    return lhs.proven_len < rhs.proven_len;
  }
  if (lhs.min_depth != rhs.min_depth) {
    return lhs.min_depth > rhs.min_depth;
  }
  if (lhs.unused != rhs.unused) {
    return lhs.unused > rhs.unused;
  }
  if (lhs.board_key != rhs.board_key) {
    return lhs.board_key < rhs.board_key;
  }
  return lhs.hand < rhs.hand;
}

/// `lhs` を先に追い出すなら true。`lhs` と `rhs` は同じ種別であること。
inline bool EvictsBefore(const EvictionPriority& lhs, const EvictionPriority& rhs) noexcept {
  switch (lhs.kind) {
    case EntryKind::kUnknown:
      return EvictsUnknownBefore(lhs, rhs);
    case EntryKind::kDisproven:
      return EvictsDisprovenBefore(lhs, rhs);
    case EntryKind::kProven:
      return EvictsProvenBefore(lhs, rhs);
  }
  return false;
}
}  // namespace komori::tt::detail

#endif  // KOMORI_TT_EVICTION_PRIORITY_HPP_
