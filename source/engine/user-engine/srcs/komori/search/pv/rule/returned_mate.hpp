#ifndef KOMORI_SEARCH_PV_RULE_RETURNED_MATE_HPP_
#define KOMORI_SEARCH_PV_RULE_RETURNED_MATE_HPP_

#include <cstdint>
#include <utility>

namespace komori::search {
/// 合駒を取り、取った駒を攻方の持駒から除いた局面(返却局面)の詰みの読み方。
/// 予算の取り方、TT を使うか、厳密探索器を使うかが違う。
enum class ReturnedMateRead : std::uint8_t {
  // pv/rule だけで読む。
  kFixedCapture,         ///< 合駒を即座に取る手を固定し、捕獲後の上界を読む
  kWithin,               ///< TT を使わない全幅探索で、手数以内の詰みを読む
  kCaptureTreeTerminal,  ///< 手順の終端の合駒を、実局面と返却局面の両方で strict終端と確かめる
  // SearchCore が TT、有限探索と短縮、メモ定義の厳密探索器で読む。
  kVirtualBlockerVariantLen,  ///< 王手駒の仮想捕獲1通りの後の手数を TT で読む
  kVirtualBlockerLen,         ///< 王手駒の仮想捕獲の後の最短の手数を TT で読む
  kCaptureFree,               ///< 実捕獲の返却局面を有限探索と短縮で読む
  kAnyCaptureFree,            ///< 王手で取る手のどれかで、返却局面が詰むかを読む
  kVirtualCaptureFree,        ///< 王手駒の仮想捕獲の返却局面を有限探索と短縮で読む
  kMemoRefutesCaptured,       ///< 返却局面の詰みを取った駒を持つ局面へ流用できないと厳密探索器で読む
  kMemoConfirmsProof,         ///< 取った駒を持つ局面が手数以内に詰むと厳密探索器で読む
  kMemoLen,                   ///< 返却局面のメモ定義の手数を厳密探索器で読む
  kMemoExceeds,               ///< 返却局面がメモ定義で手数以内に詰まないと厳密探索器で読む
};

namespace detail {
template <ReturnedMateRead kRead>
struct ReturnedMateKind {};
}  // namespace detail

/// SearchCore の読みへ窓口から入るための鍵。SearchCore はこの型だけを friend にする。
struct ReturnedMateAccess {
  template <typename Kind, typename Reader, typename... Args>
  static decltype(auto) Read(Kind kind, Reader& reader, Args&&... args) {
    return reader.ReadReturnedMateAs(kind, std::forward<Args>(args)...);
  }
};

/// 返却局面の詰みを読む窓口。読み方は `kRead` の名前で選ぶ。
/// pv/rule の読みは引数をそのまま渡し、SearchCore の読みは先頭に読み手の SearchCore を渡す。
template <ReturnedMateRead kRead, typename... Args>
decltype(auto) ReadReturnedMate(Args&&... args) {
  if constexpr (kRead <= ReturnedMateRead::kCaptureTreeTerminal) {
    return ReadReturnedMateAs(detail::ReturnedMateKind<kRead>{}, std::forward<Args>(args)...);
  } else {
    return ReturnedMateAccess::Read(detail::ReturnedMateKind<kRead>{}, std::forward<Args>(args)...);
  }
}
}  // namespace komori::search

#endif  // KOMORI_SEARCH_PV_RULE_RETURNED_MATE_HPP_
