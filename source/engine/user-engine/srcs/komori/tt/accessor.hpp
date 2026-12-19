#ifndef KOMORI_TT_ACCESSOR_HPP_
#define KOMORI_TT_ACCESSOR_HPP_

#include <cstddef>
#include <mutex>
#include <optional>

#include "komori/common/pv_candidate_order.hpp"
#include "komori/shogi/hands.hpp"
#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/typedefs.hpp"
#include "komori/tt/entry.hpp"
#include "komori/tt/search_result.hpp"

// final 候補の順位値は比較規則そのものであり、分岐の近傍に保持する。
// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers)
namespace komori::tt {
/// `[begin_ptr, end_ptr)` の範囲で循環する `Entry*`。
// [begin_ptr, end_ptr) の循環範囲を保つ専用ポインタであり、境界内のポインタ演算を維持する。
// NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic)
class CircularEntryPointer {
 public:
  /// `curr_ptr` は `[begin_ptr, end_ptr)` の範囲内でなければならない。
  constexpr CircularEntryPointer(Entry* curr_ptr, Entry* begin_ptr, Entry* end_ptr) noexcept
      : curr_ptr_{curr_ptr}, begin_ptr_{begin_ptr}, end_ptr_{end_ptr} {}
  CircularEntryPointer() = default;
  constexpr CircularEntryPointer(const CircularEntryPointer&) noexcept = default;
  constexpr CircularEntryPointer(CircularEntryPointer&&) noexcept = default;
  constexpr CircularEntryPointer& operator=(const CircularEntryPointer&) noexcept = default;
  constexpr CircularEntryPointer& operator=(CircularEntryPointer&&) noexcept = default;
  ~CircularEntryPointer() = default;

  constexpr CircularEntryPointer& operator++() noexcept {
    ++curr_ptr_;
    if (curr_ptr_ == end_ptr_) {
      curr_ptr_ = begin_ptr_;
    }

    return *this;
  }

  constexpr CircularEntryPointer& operator--() noexcept {
    if (curr_ptr_ == begin_ptr_) {
      curr_ptr_ = end_ptr_ - 1;
    } else {
      --curr_ptr_;
    }

    return *this;
  }

  constexpr Entry& operator*() noexcept { return *curr_ptr_; }
  constexpr const Entry& operator*() const noexcept { return *curr_ptr_; }
  constexpr Entry* operator->() noexcept { return curr_ptr_; }
  constexpr const Entry* operator->() const noexcept { return curr_ptr_; }
  constexpr std::size_t RangeSize() const noexcept { return static_cast<std::size_t>(end_ptr_ - begin_ptr_); }

 private:
  Entry* curr_ptr_;
  Entry* begin_ptr_;
  Entry* end_ptr_;
};
// NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)

struct Context {
  Key board_key;
  Key path_key;
  Hand hand;
  Depth depth;
  const Position* position{};  ///< Move16 を Move へ復元できない場合は nullptr
  ProtectionGeneration protection_generation{kInitialProtectionGeneration};

  CircularEntryPointer range_begin;  ///< 現局面に対応する循環配列の先頭
};

struct RetrieveResult {
  SearchResult result;
  bool has_old_child;  ///< unproven old child の結果を使ったかどうか
};

namespace detail {
/// 返した TTエントリは呼び出し側で unlock する（占有 lock 済み）。
/// 詰み時は `context.hand` ではなく証明駒を渡すため、`hand` を別引数で受け取る。
template <bool PreserveProtected = false>
// p99 しきい値導入時点で超過している既存関数 (nest=6)。分割は行わない。
// NOLINTNEXTLINE(readability-function-size)
inline Entry* GetEntryToInsert(const Context& context, Hand hand) {
  for (;;) {
    Entry* reusable_entry = nullptr;
    bool restart = false;
    auto itr = context.range_begin;
    for (std::size_t scanned = 0; scanned < context.range_begin.RangeSize(); ++scanned, ++itr) {
      const auto header = itr->LoadHeader();
      if (!header.IsNull() && !header.IsFor(context.board_key, hand) && !header.IsFor(kInvalidKey)) {
        continue;
      }

      itr->lock();
      if (header.IsNull()) {
        if (!itr->IsNull()) {
          itr->unlock();
          restart = true;
          break;
        }
        if (reusable_entry != nullptr) {
          itr->unlock();
          break;
        }
        itr->Init(context.board_key, hand, context.depth);
        return &*itr;
      }

      if (header.IsFor(context.board_key, hand)) {
        if (!itr->IsFor(context.board_key, hand)) {
          itr->unlock();
          restart = true;
          break;
        }
        if constexpr (PreserveProtected) {
          if (itr->IsProtected(context.protection_generation)) {
            itr->unlock();
            continue;
          }
        }
        return &*itr;
      }

      if (!itr->IsFor(kInvalidKey)) {
        itr->unlock();
        restart = true;
        break;
      }
      if (reusable_entry == nullptr) {
        reusable_entry = &*itr;
      }
      itr->unlock();
    }

    if (restart) {
      continue;
    }
    if (reusable_entry == nullptr) {
      return nullptr;
    }

    reusable_entry->lock();
    if (!reusable_entry->IsFor(kInvalidKey)) {
      reusable_entry->unlock();
      continue;
    }
    reusable_entry->Init(context.board_key, hand, context.depth);
    return reusable_entry;
  }
}

inline bool IsMoreGeneralProofHand(Hand lhs, Hand rhs) {
  return lhs != rhs && hand_is_equal_or_superior(rhs, lhs);
}

inline PieceCount ExtraHandCount(Hand current_hand, Hand proof_hand) {
  PieceCount count = 0;
  KOMORI_HAND_LOOP_UNROLL for (PieceType pr = PIECE_HAND_ZERO; pr < PIECE_HAND_NB; ++pr) {
    const auto current_count = hand_count(current_hand, pr);
    const auto proof_count = hand_count(proof_hand, pr);
    if (current_count > proof_count) {
      count += current_count - proof_count;
    }
  }
  return count;
}

inline PieceCount EffectiveUnused(Hand current_hand, Hand proof_hand, PieceCount unused) {
  return unused + ExtraHandCount(current_hand, proof_hand);
}

// 証明持駒要求と上界の両方で支配する。同長時の実効余りは悪化させない。
inline bool ProofDominatesForStore(Hand lhs_hand,
                                   MateLen lhs_len,
                                   PieceCount lhs_unused,
                                   Hand rhs_hand,
                                   MateLen rhs_len,
                                   PieceCount rhs_unused) {
  return hand_is_equal_or_superior(rhs_hand, lhs_hand) &&
         ComparePvCandidate(PvSide::kAttacker, lhs_len,
                            static_cast<PieceCount>(lhs_unused + ExtraHandCount(rhs_hand, lhs_hand)), rhs_len,
                            rhs_unused) != PvOrder::kRhsBetter;
}

// 同持駒の証明手・余り更新は既存UpdateProvenへ任せる。
inline bool HasDominatingProof(const Context& context, Hand hand, MateLen len, PieceCount not_used) {
  auto itr = context.range_begin;
  for (std::size_t scanned = 0; scanned < context.range_begin.RangeSize(); ++scanned, ++itr) {
    EntrySnapshot entry;
    const auto probe_result = itr->ProbeSnapshot(context.board_key, entry);
    if (probe_result == Entry::ProbeResult::kNull) {
      break;
    }
    if (probe_result == Entry::ProbeResult::kHit && entry.IsProven() && entry.GetHand() != hand &&
        ProofDominatesForStore(entry.GetHand(), entry.ProvenLen(), entry.Unused(), hand, len, not_used)) {
      return true;
    }
  }
  return false;
}

inline bool IsBetterProtectedProof(const Context& context,
                                   const Entry& entry,
                                   Hand hand,
                                   MateLen len,
                                   PieceCount unused) {
  if (!entry.IsProven()) {
    return true;
  }
  const PieceCount new_unused = EffectiveUnused(context.hand, hand, unused);
  const PieceCount old_unused = EffectiveUnused(context.hand, entry.GetHand(), entry.Unused());
  if (const auto order = ComparePvCandidate(PvSide::kAttacker, len, new_unused, entry.SearchedLen(), old_unused);
      order != PvOrder::kEqual) {
    return order == PvOrder::kLhsBetter;
  }
  // 実効余り枚数が同じなら、局面固有の駒余りがない候補を優先する。
  if ((unused > 0) != (entry.Unused() > 0)) {
    return unused == 0;
  }
  return false;
}

inline void StoreProven(const Context& context, const SearchResult& result, bool is_protected = false) {
  if (result.GetProvenData().len == MateLen::Zero()) {
    return;
  }

  const MateLen len = result.GetProvenData().len;
  const PieceCount unused = result.GetProvenData().unused;
  const Move pv_move = result.GetProvenData().pv_move;
  const Hand hand = result.GetProvenData().proof_hand;
  if (HasDominatingProof(context, hand, len, unused)) {
    return;
  }
  bool updated = false;
  // 置き換える未確定 entry の min_depth を引き継ぎ、確定後も浅い経路の tier に残す。
  Depth inherited_min_depth = context.depth;

  auto write_proven = [&](Entry& entry, bool inherited_protection) {
    entry.UpdateProven(len, unused, pv_move, is_protected || inherited_protection, context.protection_generation);
    entry.LowerMinDepth(inherited_min_depth);
    updated = true;
  };

  for (;;) {
    bool has_reusable_entry = false;
    bool restart = false;
    auto itr = context.range_begin;
    for (std::size_t scanned = 0; scanned < context.range_begin.RangeSize(); ++scanned, ++itr) {
      const auto header = itr->LoadHeader();
      if (!header.IsNull() && !header.IsFor(kInvalidKey) && !header.IsFor(context.board_key)) {
        continue;
      }

      const std::unique_lock lock{*itr};
      if (header.IsNull()) {
        if (!itr->IsNull()) {
          restart = true;
          break;
        }
        if (!updated && !has_reusable_entry) {
          itr->Init(context.board_key, hand, context.depth);
          write_proven(*itr, /*inherited_protection=*/false);
        }
        break;
      }

      if (header.IsFor(kInvalidKey)) {
        if (!itr->IsFor(kInvalidKey)) {
          restart = true;
          break;
        }
        has_reusable_entry = true;
        continue;
      }

      if (!itr->IsFor(context.board_key)) {
        restart = true;
        break;
      }

      const Hand entry_hand = itr->GetHand();
      const bool inherited_protection = itr->IsProtected(context.protection_generation);
      // PV保護された entry は構築済み PV の参照先なので、詰み探索では変更しない。
      if (inherited_protection) {
        continue;
      }
      if (entry_hand == hand) {
        if (!updated) {
          write_proven(*itr, inherited_protection);
        } else {
          itr->InvalidateBoardKey();
          has_reusable_entry = true;
        }
        continue;
      }

      if ((entry_hand == context.hand || IsMoreGeneralProofHand(hand, entry_hand)) &&
          (!itr->IsProven() ||
           ProofDominatesForStore(hand, len, unused, entry_hand, itr->ProvenLen(), itr->Unused()))) {
        // 汎用的でも長いproofは、既存の短い上界を支配しない。
        inherited_min_depth = std::min(inherited_min_depth, itr->MinDepth());
        itr->InvalidateBoardKey();
        has_reusable_entry = true;
      }
    }

    if (restart) {
      // 先の走査で更新済みでも、再走査ではその entry を再び正本として選び直す。
      updated = false;
      continue;
    }
    if (!updated && has_reusable_entry) {
      if (Entry* const entry = GetEntryToInsert<true>(context, hand)) {
        const std::lock_guard lock{*entry, std::adopt_lock};
        write_proven(*entry, /*inherited_protection=*/false);
      }
    }
    return;
  }
}

inline void StoreProvenForPvEntry(const Context& context,
                                  const SearchResult& result,
                                  bool is_protected = true,
                                  bool replace_unprotected = false,
                                  bool pv_chain_complete = false,
                                  bool replace_complete = false) {
  const MateLen len = result.GetProvenData().len;
  const PieceCount unused = result.GetProvenData().unused;
  const Move pv_move = result.GetProvenData().pv_move;
  const Hand hand = result.GetProvenData().proof_hand;
  // 保護/完成PVの新recordは、数値だけの既存proofで置き換えられない。
  if (!is_protected && HasDominatingProof(context, hand, len, unused)) {
    return;
  }
  Entry* reusable_entry = nullptr;
  bool reusable_entry_protection = false;
  bool updated = false;

  auto write_proven = [&](Entry& entry, bool inherited_protection) {
    entry.UpdateProtectedProven(len, unused, pv_move, is_protected || inherited_protection, replace_unprotected,
                                context.protection_generation, pv_chain_complete, replace_complete);
    updated = true;
  };
  auto invalidate_entry = [&](Entry& entry) {
    const bool inherited_protection = entry.IsProtected(context.protection_generation);
    // 保護PVの昇格は完成tupleを優先し、未保護proofの短い数値上界で妨げない。
    if (!is_protected && entry.IsProven() &&
        !ProofDominatesForStore(hand, len, unused, entry.GetHand(), entry.ProvenLen(), entry.Unused())) {
      return;
    }
    if (inherited_protection) {
      if (!is_protected || !IsBetterProtectedProof(context, entry, hand, len, unused)) {
        return;
      }
    }
    entry.InvalidateBoardKey();
    if (reusable_entry == nullptr) {
      reusable_entry = &entry;
      reusable_entry_protection = inherited_protection;
    }
  };

  for (;;) {
    reusable_entry = nullptr;
    reusable_entry_protection = false;
    bool restart = false;
    auto itr = context.range_begin;
    for (std::size_t scanned = 0; scanned < context.range_begin.RangeSize(); ++scanned, ++itr) {
      const auto header = itr->LoadHeader();
      if (!header.IsNull() && !header.IsFor(kInvalidKey) && !header.IsFor(context.board_key)) {
        continue;
      }

      const std::unique_lock lock{*itr};
      if (header.IsNull()) {
        if (!itr->IsNull()) {
          restart = true;
          break;
        }
        if (!updated && reusable_entry == nullptr) {
          itr->Init(context.board_key, hand, context.depth);
          write_proven(*itr, /*inherited_protection=*/false);
          return;
        }
        break;
      }

      if (header.IsFor(kInvalidKey)) {
        if (!itr->IsFor(kInvalidKey)) {
          restart = true;
          break;
        }
        if (reusable_entry == nullptr) {
          reusable_entry = &*itr;
        }
        continue;
      }

      if (!itr->IsFor(context.board_key)) {
        restart = true;
        break;
      }

      const Hand entry_hand = itr->GetHand();
      const bool inherited_protection = itr->IsProtected(context.protection_generation);
      if (entry_hand == context.hand && entry_hand != hand) {
        invalidate_entry(*itr);
        continue;
      }

      if (entry_hand == hand) {
        write_proven(*itr, inherited_protection);
        continue;
      }

      if (IsMoreGeneralProofHand(hand, entry_hand)) {
        invalidate_entry(*itr);
      }
    }

    if (restart) {
      // 先の走査で更新した entry が並行 writer に再利用された可能性があるため、選び直す。
      updated = false;
      continue;
    }
    if (!updated && reusable_entry != nullptr) {
      const std::lock_guard lock{*reusable_entry};
      if (!reusable_entry->IsFor(kInvalidKey)) {
        continue;
      }
      reusable_entry->Init(context.board_key, hand, context.depth);
      write_proven(*reusable_entry, reusable_entry_protection);
    }
    return;
  }
}

// 不詰持駒に支配される未確定 entry を tombstone にする。後続の GetEntryToInsert が使い直す。
inline void InvalidateDominatedUnknown(const Context& context, Hand disproof_hand) {
  auto itr = context.range_begin;
  for (std::size_t scanned = 0; scanned < context.range_begin.RangeSize(); ++scanned, ++itr) {
    const auto header = itr->LoadHeader();
    if (header.IsNull()) {
      break;
    }
    if (!header.IsFor(context.board_key)) {
      continue;
    }

    const std::lock_guard lock{*itr};
    if (!itr->IsFor(context.board_key) || itr->IsNull() || itr->IsFinal() ||
        itr->IsProtected(context.protection_generation)) {
      continue;
    }
    const Hand entry_hand = itr->GetHand();
    if (entry_hand != disproof_hand && hand_is_equal_or_superior(disproof_hand, entry_hand)) {
      itr->InvalidateBoardKey();
    }
  }
}

template <typename RepetitionStore>
inline void StoreDisproven(const Context& context, const SearchResult& result, RepetitionStore&& repetition_store) {
  if (result.GetDisprovenData().len != MateLen::MaxLen()) {
    return;
  }

  const Hand hand = result.GetDisprovenData().disproof_hand;
  InvalidateDominatedUnknown(context, hand);
  Entry* const entry = GetEntryToInsert<true>(context, hand);
  if (entry == nullptr) {
    if (result.GetDisprovenData().RepetitionStart()) {
      std::forward<RepetitionStore>(repetition_store)(context.path_key, result.GetDisprovenData().repetition_start);
    }
    return;
  }

  const std::lock_guard lock{*entry, std::adopt_lock};
  if (!result.GetDisprovenData().RepetitionStart()) {
    entry->UpdateDisproven();
  } else {
    entry->SetPossibleRepetition();
    std::forward<RepetitionStore>(repetition_store)(context.path_key, result.GetDisprovenData().repetition_start);
  }
}

inline void StoreUnknown(const Context& context, const SearchResult& result) {
  const auto pn = result.Pn();
  const auto dn = result.Dn();
  const auto searched_len = result.GetUnknownData().searched_len;

  auto* const entry = GetEntryToInsert<true>(context, context.hand);
  if (entry == nullptr) {
    return;
  }
  const std::lock_guard lock{*entry, std::adopt_lock};
  entry->UpdateUnknown(context.depth, pn, dn, searched_len);
}

inline Move RestoreProvenMove(const Context& context, Move16 move16) {
  if (move16 == Move16{MOVE_NONE} || context.position == nullptr) {
    return MOVE_NONE;
  }
  return context.position->to_move(move16);
}

/// 現在の持駒に対する entry の使いやすさ。値が小さいほど優先する。
enum class FinalRank : std::uint8_t {
  kSuperiorProven,
  kInferiorDisproven,
  kExactProven,
  kExactDisproven,
  kNone,
};

struct SelectedFinal {
  bool proven{false};
  FinalRank rank{FinalRank::kNone};
  Hand hand{HAND_ZERO};
  MateLen len{MateLen::Zero()};
  PieceCount unused{};
  Move16 pv_move{MOVE_NONE};
};

struct StrictProvenFinalSelection {
  std::optional<SelectedFinal> selected;
  PieceCount effective_unused{};
  bool protected_entry{false};
  bool has_superior_proven{false};
};

inline FinalRank RankProvenEntry(Hand current_hand, Hand entry_hand) {
  if (hand_is_equal_or_superior(current_hand, entry_hand) && current_hand != entry_hand) {
    return FinalRank::kSuperiorProven;
  }
  if (current_hand == entry_hand) {
    return FinalRank::kExactProven;
  }
  return FinalRank::kNone;
}

inline FinalRank RankDisprovenEntry(Hand current_hand, Hand entry_hand) {
  if (hand_is_equal_or_superior(entry_hand, current_hand) && current_hand != entry_hand) {
    return FinalRank::kInferiorDisproven;
  }
  if (current_hand == entry_hand) {
    return FinalRank::kExactDisproven;
  }
  return FinalRank::kNone;
}

inline void SelectProvenFinal(Hand current_hand, const EntrySnapshot& entry, std::optional<SelectedFinal>& selected) {
  const FinalRank rank = RankProvenEntry(current_hand, entry.GetHand());
  if (rank == FinalRank::kNone) {
    return;
  }

  if (!selected || rank < selected->rank) {
    selected = SelectedFinal{true, rank, entry.GetHand(), entry.ProvenLen(), entry.Unused(), entry.PvMove16()};
    return;
  }

  if (selected->proven && selected->pv_move == Move16{MOVE_NONE} && entry.ProvenLen() == selected->len &&
      entry.PvMove16() != Move16{MOVE_NONE}) {
    selected->pv_move = entry.PvMove16();
  }

  if (!selected->proven || rank != selected->rank) {
    return;
  }

  if (rank == FinalRank::kSuperiorProven) {
    if (IsMoreGeneralProofHand(entry.GetHand(), selected->hand)) {
      selected = SelectedFinal{true, rank, entry.GetHand(), entry.ProvenLen(), entry.Unused(), entry.PvMove16()};
    }
    return;
  }

  MateLen len = selected->len;
  PieceCount unused = selected->unused;
  Move16 pv_move = selected->pv_move;
  if (entry.UpdateProvenLen(current_hand, len, unused, pv_move)) {
    selected = SelectedFinal{true, rank, entry.GetHand(), len, unused, pv_move};
  }
}

inline void SelectStrictProvenFinal(const Context& context,
                                    const EntrySnapshot& entry,
                                    StrictProvenFinalSelection& selection) {
  const FinalRank rank = RankProvenEntry(context.hand, entry.GetHand());
  if (rank == FinalRank::kNone) {
    return;
  }

  selection.has_superior_proven = selection.has_superior_proven || rank == FinalRank::kSuperiorProven;
  const PieceCount effective_unused = EffectiveUnused(context.hand, entry.GetHand(), entry.Unused());
  const bool protected_entry = entry.IsProtected(context.protection_generation);

  const auto order = selection.selected ? ComparePvCandidate(PvSide::kAttacker, entry.ProvenLen(), effective_unused,
                                                             selection.selected->len, selection.effective_unused)
                                        : PvOrder::kLhsBetter;
  const bool preferred =
      order == PvOrder::kLhsBetter || (order == PvOrder::kEqual && protected_entry && !selection.protected_entry);
  if (preferred) {
    selection.selected =
        SelectedFinal{true, rank, entry.GetHand(), entry.ProvenLen(), entry.Unused(), entry.PvMove16()};
    selection.effective_unused = effective_unused;
    selection.protected_entry = protected_entry;
    return;
  }

  if (selection.selected->pv_move == Move16{MOVE_NONE} && entry.ProvenLen() == selection.selected->len &&
      entry.PvMove16() != Move16{MOVE_NONE}) {
    selection.selected->pv_move = entry.PvMove16();
  }
}

inline void SelectDisprovenFinal(Hand current_hand,
                                 const EntrySnapshot& entry,
                                 std::optional<SelectedFinal>& selected) {
  const FinalRank rank = RankDisprovenEntry(current_hand, entry.GetHand());
  const MateLen len = entry.DisprovenLen();
  if (rank == FinalRank::kNone || len == MateLen::Minus1()) {
    return;
  }

  if (!selected || rank < selected->rank || (rank == selected->rank && !selected->proven && len > selected->len)) {
    selected = SelectedFinal{false, rank, entry.GetHand(), len};
  }
}

template <LookupMode S, typename RepetitionJudge, typename EvalFunc>
RetrieveResult RetrieveImpl(const Context& context,
                            std::optional<MateLen> len,
                            RepetitionJudge&& repetition_judge,
                            EvalFunc&& eval_func) {
  PnDn pn = kPnDnStep;
  PnDn dn = kPnDnStep;

  bool has_old_child = false;
  bool found_exact = false;
  MateLen searched_len = MateLen::Zero();
  std::optional<SearchResult> repetition_result;
  std::optional<SelectedFinal> selected_final;
  StrictProvenFinalSelection strict_proven_selection;

  auto itr = context.range_begin;
  std::size_t scanned = 0;
  for (; scanned < context.range_begin.RangeSize(); ++scanned, ++itr) {
    EntrySnapshot entry;
    const auto probe_result = itr->ProbeSnapshot(context.board_key, entry);
    if (probe_result == Entry::ProbeResult::kNull) {
      break;
    }
    if (probe_result == Entry::ProbeResult::kKeyMismatch) {
      continue;
    }

    if (entry.IsProven() && (!len || entry.ProvenLen() <= *len)) {
      if constexpr (S == LookupMode::kExactLen) {
        SelectStrictProvenFinal(context, entry, strict_proven_selection);
      } else {
        SelectProvenFinal(context.hand, entry, selected_final);
      }
    }
    if ((!len && entry.IsDisproven()) || (len && entry.IsDisproven() && *len <= entry.DisprovenLen())) {
      SelectDisprovenFinal(context.hand, entry, selected_final);
    }

    PnDn entry_pn = pn;
    PnDn entry_dn = dn;
    bool entry_has_old_child = false;
    const bool hit =
        len ? entry.LookUpWithLen(context.hand, context.depth, *len, entry_pn, entry_dn, entry_has_old_child)
            : entry.LookUp(context.hand, context.depth, entry_pn, entry_dn, entry_has_old_child);
    if (!hit) {
      continue;
    }

    if (entry_pn == 0 || entry_dn == 0) {
      continue;
    }

    pn = entry_pn;
    dn = entry_dn;
    has_old_child = has_old_child || entry_has_old_child;
    if (entry.GetHand() == context.hand) {
      // min_depth を変更するのは一致持駒の未確定 LookUp だけ。
      itr->TryUpdateMinDepth(entry);
      if (entry.IsPossibleRepetition()) {
        if (const auto maybe_depth = repetition_judge(context.path_key)) {
          repetition_result = SearchResult::MakeRepetition(context.hand, *maybe_depth);
        }
      }

      found_exact = true;
      // queryより長いproofの手数は上界であり、unknownの探索済み下界ではない。
      // 他slotの真正unknown SearchedLenは保持し、元proof自体は変更しない。
      if (!(len && entry.IsProven() && entry.ProvenLen() > *len)) {
        searched_len = entry.SearchedLen();
      }
    }
  }

  if constexpr (S == LookupMode::kExactLen) {
    if (strict_proven_selection.selected && (strict_proven_selection.has_superior_proven || !selected_final ||
                                             strict_proven_selection.selected->rank < selected_final->rank)) {
      selected_final = strict_proven_selection.selected;
    }
  }

  if (selected_final) {
    if (selected_final->proven) {
      // kStrict のテンプレート実体では直後に更新する。
      Hand proof_hand = selected_final->hand;      // NOLINT(misc-const-correctness)
      PieceCount unused = selected_final->unused;  // NOLINT(misc-const-correctness)
      if constexpr (S == LookupMode::kExactLen) {
        unused += Count(context.hand - proof_hand);
        proof_hand = context.hand;
      }
      return {SearchResult::MakeProven(proof_hand, selected_final->len, unused,
                                       RestoreProvenMove(context, selected_final->pv_move)),
              false};
    }

    return {SearchResult::MakeDisproven(selected_final->hand, selected_final->len), false};
  }

  if (repetition_result) {
    return {*repetition_result, false};
  }

  if (found_exact) {
    return {SearchResult::MakeUnknown(pn, dn, searched_len), has_old_child};
  }

  const auto [init_pn, init_dn] = std::forward<EvalFunc>(eval_func)();
  pn = std::max(pn, init_pn);
  dn = std::max(dn, init_dn);

  return {SearchResult::MakeFirstVisit(pn, dn), has_old_child};
}
}  // namespace detail

/// 置換表のアクセス戦略。モック差し替えがしやすいよう状態を持たず static メンバ関数だけで構成する。
struct AccessStrategy {
  template <LookupMode S, typename RepetitionJudge, typename EvalFunc>
  static RetrieveResult Retrieve(const Context& context, RepetitionJudge&& repetition_judge, EvalFunc&& eval_func) {
    return detail::RetrieveImpl<S>(context, std::nullopt, std::forward<RepetitionJudge>(repetition_judge),
                                   std::forward<EvalFunc>(eval_func));
  }

  /// 詰み探索の hot path を遅くしないため、`len` なし版と分離した `len` 付き探索の入口。
  /// `len >= MaxLen` は `len` なし版へ委譲し、`MaxLen` 超の証明（根では 4000 手超になりうる）も見える。
  template <LookupMode S, typename RepetitionJudge, typename EvalFunc>
  static RetrieveResult Retrieve(const Context& context,
                                 MateLen len,
                                 RepetitionJudge&& repetition_judge,
                                 EvalFunc&& eval_func) {
    if (len >= MateLen::MaxLen()) {
      return Retrieve<S>(context, std::forward<RepetitionJudge>(repetition_judge), std::forward<EvalFunc>(eval_func));
    }
    return detail::RetrieveImpl<S>(context, len, std::forward<RepetitionJudge>(repetition_judge),
                                   std::forward<EvalFunc>(eval_func));
  }

  /// `pr` が 1 枚余っても詰むなら最短の詰み手数、詰まなければ `std::nullopt`。
  static std::optional<MateLen> JudgeIfProvenWithout(Context context, PieceType pr) {
    Hand hand = context.hand;
    sub_hand(hand, pr);

    std::optional<MateLen> res;
    auto itr = context.range_begin;
    std::size_t scanned = 0;
    for (; scanned < context.range_begin.RangeSize(); ++scanned, ++itr) {
      EntrySnapshot entry;
      const auto probe_result = itr->ProbeSnapshot(context.board_key, entry);
      if (probe_result == Entry::ProbeResult::kNull) {
        break;
      }
      if (probe_result == Entry::ProbeResult::kKeyMismatch) {
        continue;
      }
      if (hand_is_equal_or_superior(hand, entry.GetHand()) && entry.ProvenLen() < MateLen::MaxLen()) {
        res = std::min(res.value_or(MateLen::MaxLen()), entry.ProvenLen());
      }
    }
    return res;
  }

  template <typename RepetitionStore>
  static void Store(const Context& context, const SearchResult& result, RepetitionStore&& repetition_store) {
    if (result.Pn() == 0) {
      detail::StoreProven(context, result);
    } else if (result.Dn() == 0) {
      detail::StoreDisproven(context, result, std::forward<RepetitionStore>(repetition_store));
    } else {
      detail::StoreUnknown(context, result);
    }
  }

  /// `pv_chain_complete` は採用手から terminal までの PV 鎖が完成済みか、
  /// `replace_complete` は選択監査による再構築で既存の完成済み結果を置換するかを表す。
  static void StoreProtected(const Context& context,
                             const SearchResult& result,
                             bool pv_chain_complete = false,
                             bool replace_complete = false) {
    if (result.Pn() == 0) {
      detail::StoreProvenForPvEntry(context, result, /*is_protected=*/true, /*replace_unprotected=*/true,
                                    pv_chain_complete, replace_complete);
    }
  }

  /// `is_protected` が true なら PV保護付きで保存する。既存の保護なし結果より長い手数への置換は行わない。
  static void StoreProvenForPv(const Context& context, const SearchResult& result, bool is_protected) {
    if (result.Pn() == 0) {
      detail::StoreProvenForPvEntry(context, result, is_protected);
    }
  }
};
}  // namespace komori::tt
// NOLINTEND(cppcoreguidelines-avoid-magic-numbers)

#endif  // KOMORI_TT_ACCESSOR_HPP_
