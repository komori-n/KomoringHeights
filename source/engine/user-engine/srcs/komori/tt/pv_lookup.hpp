#ifndef KOMORI_TT_PV_LOOKUP_HPP_
#define KOMORI_TT_PV_LOOKUP_HPP_

#include <algorithm>
#include <optional>

#include "komori/common/pv_candidate_order.hpp"
#include "komori/shogi/hands.hpp"
#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/typedefs.hpp"
#include "komori/tt/accessor.hpp"
#include "komori/tt/entry.hpp"
#include "komori/tt/search_result.hpp"

namespace komori::tt {

/// `PvLookup` が選んだ値。詰みの証明駒は現局面へ正規化しない。
struct PvLookupResult {
  SearchResult result;
  bool exact_hand{false};
  bool is_protected{false};  ///< 詰み以外は false
  bool in_tt{true};          ///< false は複数 entry の集約値で、TT に実体がない。使う前に探索が要る
};

/**
 * 1局面のPV用TT参照。同じ盤面キーのentryを1回の走査で畳み込み、現局面の持駒で使える値を1つ選ぶ。
 *
 * entry を `Visit()` で1件ずつ渡し、`Pick()` で値を取り出す。選ぶ順は次のとおり。
 *
 *   1. 優等持駒の詰み (同一持駒の詰みのほうが厳密に良いときだけ同一持駒を選ぶ)
 *   2. 劣等持駒の不詰
 *   3. 同一持駒の詰み
 *   4. 同一持駒の不詰
 *   5. 同一持駒かつ同一深さの未確定
 *   6. 未確定の pn/dn を集約した値
 *
 * 詰み同士は手数、実効余り、保護の有無の順で比べ、同点は優等持駒を選ぶ。それ以外の同点は先に見たものを残す。
 */
class PvLookup {
 public:
  PvLookup(Hand current_hand, Depth current_depth) : current_hand_{current_hand}, current_depth_{current_depth} {}

  /// entry を畳み込む。使えない entry は読み飛ばす。
  void Visit(const EntrySnapshot& entry, ProtectionGeneration protection_generation) {
    if (entry.IsNull()) {
      return;
    }

    const Hand hand = entry.GetHand();
    const bool exact = hand == current_hand_;
    const bool superior = !exact && hand_is_equal_or_superior(current_hand_, hand);
    const bool inferior = !exact && !superior && hand_is_equal_or_superior(hand, current_hand_);
    if (!exact && !superior && !inferior) {
      return;
    }

    if (entry.IsProven()) {
      if (!inferior) {
        VisitProven(entry, protection_generation, exact);
      }
    } else if (entry.IsDisproven()) {
      if (!superior) {
        VisitDisproven(entry, exact);
      }
    } else {
      VisitUnknown(entry, exact, superior);
    }
  }

  /// 現局面の持駒で使える不詰 (劣等持駒または同一持駒) を見たか。
  bool HasDisproof() const { return inferior_disproven_ || exact_disproven_; }

  std::optional<PvLookupResult> Pick() const {
    // 優等持駒の詰みがあるときだけ、劣等持駒の不詰より詰みを先に選ぶ。
    if (best_proven_ && has_superior_proven_) {
      return best_proven_;
    }
    if (inferior_disproven_) {
      return inferior_disproven_;
    }
    if (best_proven_) {
      return best_proven_;
    }
    if (exact_disproven_) {
      return exact_disproven_;
    }
    if (exact_unknown_) {
      return exact_unknown_;
    }
    if (saw_unknown_) {
      return PvLookupResult{SearchResult::MakeUnknown(unknown_pn_, unknown_dn_), true, false, false};
    }
    return std::nullopt;
  }

 private:
  void VisitProven(const EntrySnapshot& entry, ProtectionGeneration protection_generation, bool exact) {
    has_superior_proven_ = has_superior_proven_ || !exact;
    const PvLookupResult candidate{SearchResult::MakeProven(entry.GetHand(), entry.ProvenLen(), entry.Unused()), exact,
                                   entry.IsProtected(protection_generation), true};
    if (!best_proven_ || IsBetterProven(candidate, *best_proven_)) {
      best_proven_ = candidate;
    }
  }

  void VisitDisproven(const EntrySnapshot& entry, bool exact) {
    std::optional<PvLookupResult>& slot = exact ? exact_disproven_ : inferior_disproven_;
    if (!slot) {
      slot = PvLookupResult{SearchResult::MakeDisproven(entry.GetHand(), entry.DisprovenLen()), exact, false, true};
    }
  }

  void VisitUnknown(const EntrySnapshot& entry, bool exact, bool superior) {
    const PnDn pn = std::max<PnDn>(kPnDnStep, entry.Pn());
    const PnDn dn = std::max<PnDn>(kPnDnStep, entry.Dn());
    // 優等持駒の未確定は dn だけ、劣等持駒の未確定は pn だけを借りる。
    if (!superior) {
      unknown_pn_ = std::max(unknown_pn_, pn);
    }
    if (exact || superior) {
      unknown_dn_ = std::max(unknown_dn_, dn);
    }
    saw_unknown_ = true;
    if (exact && entry.MinDepth() == current_depth_ && !exact_unknown_) {
      exact_unknown_ = PvLookupResult{SearchResult::MakeUnknown(pn, dn, entry.SearchedLen()), true, false, true};
    }
  }

  PieceCount EffectiveUnusedOf(const PvLookupResult& value) const {
    const ProvenData& data = value.result.GetProvenData();
    return detail::EffectiveUnused(current_hand_, data.proof_hand, data.unused);
  }

  bool IsBetterProven(const PvLookupResult& candidate, const PvLookupResult& current) const {
    const ProvenData& candidate_data = candidate.result.GetProvenData();
    const ProvenData& current_data = current.result.GetProvenData();
    if (const auto order = ComparePvCandidate(PvSide::kAttacker, candidate_data.len, EffectiveUnusedOf(candidate),
                                              current_data.len, EffectiveUnusedOf(current));
        order != PvOrder::kEqual) {
      return order == PvOrder::kLhsBetter;
    }
    if (candidate.is_protected != current.is_protected) {
      return candidate.is_protected;
    }
    return !candidate.exact_hand && current.exact_hand;
  }

  Hand current_hand_;
  Depth current_depth_;
  std::optional<PvLookupResult> best_proven_;  ///< 優等・同一持駒の詰みのうち最良
  bool has_superior_proven_{false};
  std::optional<PvLookupResult> inferior_disproven_;
  std::optional<PvLookupResult> exact_disproven_;
  std::optional<PvLookupResult> exact_unknown_;
  PnDn unknown_pn_{kPnDnStep};
  PnDn unknown_dn_{kPnDnStep};
  bool saw_unknown_{false};
};

}  // namespace komori::tt

#endif  // KOMORI_TT_PV_LOOKUP_HPP_
