#ifndef KOMORI_SEARCH_PV_BUDGET_STOP_REASON_HPP_
#define KOMORI_SEARCH_PV_BUDGET_STOP_REASON_HPP_

#include <cstdint>

namespace komori::search {

/// 手順構築の工程が上限に達して止まった理由。
enum class PvStopReason : std::uint8_t {
  kResolveMateCalls,      ///< ResolveMate の呼び出しの数
  kTtWitnessReads,        ///< TT から witness を読む数
  kShorten,               ///< ShortenMate の予算か、予約・最終化のための打切り
  kShortenSlice,          ///< ShortenMate の局所の枠
  kRepetitionOrStage,     ///< 千日手候補つき OR の段の上限
  kCertifiedRepairCalls,  ///< 改善反復の certified repair の calls
  kCertificateReads,      ///< 証明書の reader が読む数
  kCertificateLogical,    ///< 証明書の reader の論理上限
  kLocalNodes,            ///< 専有の探索本体の局面数
  kRepairMemory,          ///< 証明の閉路の修復が使う byte 数
  kRepairMemo,            ///< 修復の先読みメモの件数かメモリ
  kStateSetBytes,         ///< 局面集合の領域の byte 数
};

/// 上限に達した理由の集合。理由ごとに立てて戻せる。
class PvStopReasons {
 public:
  constexpr bool Has(PvStopReason reason) const { return (bits_ & Bit(reason)) != 0; }
  template <typename... Reasons>
  constexpr bool HasAny(Reasons... reasons) const {
    return (bits_ & (Bit(reasons) | ...)) != 0;
  }
  constexpr bool Empty() const { return bits_ == 0; }
  constexpr void Set(PvStopReason reason, bool hit = true) { bits_ = hit ? bits_ | Bit(reason) : bits_ & ~Bit(reason); }
  /// `hit` なら `reason` を立てる。立っている理由は戻さない。
  constexpr void SetIf(PvStopReason reason, bool hit) { bits_ |= hit ? Bit(reason) : 0U; }

 private:
  static constexpr std::uint32_t Bit(PvStopReason reason) { return 1U << static_cast<std::uint32_t>(reason); }

  std::uint32_t bits_{0};
};

}  // namespace komori::search

#endif  // KOMORI_SEARCH_PV_BUDGET_STOP_REASON_HPP_
