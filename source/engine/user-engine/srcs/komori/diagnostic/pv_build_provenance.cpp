#include "komori/diagnostic/pv_build_provenance.hpp"

#ifdef KH_PV_PROVENANCE_OBJECT
#include "pv_build_tags.hpp"
#else
/// 通常build用の未記録source tag。診断buildの専用objectは生成headerの値を使う。
#define KH_PV_BUILT_SOURCE_SHA "unrecorded"
#endif

#ifdef KH_PV_PROVENANCE_OBJECT
/// 診断buildのcompiler識別。再現性のため時刻は埋め込まない。
#define KH_PV_BUILT_INFO __VERSION__
#else
#define KH_PV_BUILT_INFO "unrecorded"
#endif

#ifdef KH_PV_PROVENANCE_OBJECT
#define KH_PV_PROVENANCE_LINKAGE
#else
/// 通常build用の既定値は弱シンボルにし、診断buildが別objectで差し替える強シンボルと二重定義にしない。
#define KH_PV_PROVENANCE_LINKAGE __attribute__((weak))
#endif

namespace komori::diagnostic {
KH_PV_PROVENANCE_LINKAGE const char* PvBuildSourceSha() noexcept {
  return KH_PV_BUILT_SOURCE_SHA;
}
KH_PV_PROVENANCE_LINKAGE const char* PvBuildInfo() noexcept {
  return KH_PV_BUILT_INFO;
}
}  // namespace komori::diagnostic
