#ifndef KOMORI_COMMON_PV_CANDIDATE_ORDER_HPP_
#define KOMORI_COMMON_PV_CANDIDATE_ORDER_HPP_

namespace komori {

/// 候補を選ぶ側。攻方（OR局面）は手数の短い手順、玉方（AND局面）は手数の長い手順を良いとする。
enum class PvSide { kAttacker, kDefender };

enum class PvOrder { kLhsBetter, kEqual, kRhsBetter };

/// PV 候補を「手数優先、次に駒余り」で比べる。
/// 同等（`kEqual`）のときの tie-break（PV保護の有無、手の種類など）は呼び出し側で行う。
/// `len` と `unused` は同じ手順に由来する値を渡すこと。
template <typename Len, typename Unused>
constexpr PvOrder ComparePvCandidate(PvSide side, Len lhs_len, Unused lhs_unused, Len rhs_len, Unused rhs_unused) {
  if (lhs_len != rhs_len) {
    const bool lhs_shorter = lhs_len < rhs_len;
    return lhs_shorter == (side == PvSide::kAttacker) ? PvOrder::kLhsBetter : PvOrder::kRhsBetter;
  }
  if (lhs_unused != rhs_unused) {
    return lhs_unused < rhs_unused ? PvOrder::kLhsBetter : PvOrder::kRhsBetter;
  }
  return PvOrder::kEqual;
}

}  // namespace komori

#endif  // KOMORI_COMMON_PV_CANDIDATE_ORDER_HPP_
