#ifndef KOMORI_SEARCH_PV_PV_ENV_HPP_
#define KOMORI_SEARCH_PV_PV_ENV_HPP_

#include <optional>
#include <string>

#include "komori/search/params/engine_option.hpp"

namespace komori::search {

/// 手順構築が参照する診断設定を、手順構築の開始時に1回だけ取り込んだ値。
/// 元は SearchParameterFile の `diag_*` キー（`DiagnosticSettings`）。既定値は未指定のときの値と同じ。
struct PvEnv {
  bool trace{false};                       // diag_pv_trace。
  std::optional<std::string> work_limits;  // diag_pv_work_limits。

  static PvEnv FromSettings(const DiagnosticSettings& settings) {
    PvEnv env;
    env.trace = settings.pv_trace;
    env.work_limits = settings.pv_work_limits;
    return env;
  }
};

}  // namespace komori::search

#endif  // KOMORI_SEARCH_PV_PV_ENV_HPP_
