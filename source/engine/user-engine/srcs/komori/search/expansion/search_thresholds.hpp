#ifndef KOMORI_SEARCH_EXPANSION_SEARCH_THRESHOLDS_HPP_
#define KOMORI_SEARCH_EXPANSION_SEARCH_THRESHOLDS_HPP_

#include "komori/shogi/typedefs.hpp"

namespace komori::search {
/// 置換表 GC で削除するエントリの割合
inline constexpr double kGcRemovalRatio = 0.4;
static_assert(kGcRemovalRatio > 0 && kGcRemovalRatio < 1.0, "kGcRemovalRatio must be greater than 0 and less than 1");
struct SearchThresholds {
  PnDn thpn;
  PnDn thdn;
};

inline bool IsThresholdsExceeded(PnDn pn, PnDn dn, const SearchThresholds& thresholds) {
  return pn >= thresholds.thpn || dn >= thresholds.thdn;
}

inline SearchThresholds ApplyTCA(const SearchThresholds& thresholds, PnDn pn, PnDn dn) {
  SearchThresholds new_thresholds = thresholds;
  if (pn > 0 && pn < kInfinitePnDn) {
    new_thresholds.thpn = std::max(thresholds.thpn, pn + kPnDnStep);
  }
  if (dn > 0 && dn < kInfinitePnDn) {
    new_thresholds.thdn = std::max(thresholds.thdn, dn + kPnDnStep);
  }
  return new_thresholds;
}

inline SearchThresholds NextThresholds(SearchThresholds curr, PnDn pn, PnDn dn, std::uint32_t thread_id) {
  const double ratio = 1.7 + 0.3 * thread_id;
  const auto expand = [ratio](PnDn value) {
    // 刻みの倍数に切り捨ててから伸ばし、刻みを変えても旧来の 1 単位の伸び方を保つ。
    const PnDn steps = value / kPnDnStep;
    const double expanded = static_cast<double>(steps) * ratio;
    return expanded * kPnDnStep >= kInfinitePnDn ? kInfinitePnDn : (static_cast<PnDn>(expanded) + 1) * kPnDnStep;
  };

  return {ClampPnDn(curr.thpn, expand(pn), kInfinitePnDn), ClampPnDn(curr.thdn, expand(dn), kInfinitePnDn)};
}
}  // namespace komori::search

#endif  // KOMORI_SEARCH_EXPANSION_SEARCH_THRESHOLDS_HPP_
