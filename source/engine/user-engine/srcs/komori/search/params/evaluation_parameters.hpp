#ifndef KOMORI_SEARCH_PARAMS_EVALUATION_PARAMETERS_HPP_
#define KOMORI_SEARCH_PARAMS_EVALUATION_PARAMETERS_HPP_

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "komori/search/params/engine_option.hpp"

namespace komori::search {

/// 空文字列または読み込み失敗時は既定値に戻す。
bool LoadEvaluationParametersFromFile(std::string_view path);
/// `SearchParameterFile` の設定キー（`diag_*`、`pv_*`）を `option` へ反映する。
/// ファイルが無い・読めない場合は何も反映しない。不正な値は `warnings` に追加する。
void LoadSearchSettings(std::string_view path, EngineOption& option, std::vector<std::string>* warnings = nullptr);
void InitEvaluationParameters(std::uint32_t thread_id);

}  // namespace komori::search

#endif  // KOMORI_SEARCH_PARAMS_EVALUATION_PARAMETERS_HPP_
