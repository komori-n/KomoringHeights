#ifndef KOMORI_DIAGNOSTIC_PV_BUILD_PROVENANCE_HPP_
#define KOMORI_DIAGNOSTIC_PV_BUILD_PROVENANCE_HPP_

namespace komori::diagnostic {
/// 診断 build 時の source 入力 SHA を返す（通常 build は unrecorded、静的寿命）。
const char* PvBuildSourceSha() noexcept;
/// fixture へ保存する compiler 識別文字列を返す（時刻なし、通常 build は unrecorded）。
const char* PvBuildInfo() noexcept;
}  // namespace komori::diagnostic

#define KH_PV_SOURCE_SHA (::komori::diagnostic::PvBuildSourceSha())

#endif  // KOMORI_DIAGNOSTIC_PV_BUILD_PROVENANCE_HPP_
