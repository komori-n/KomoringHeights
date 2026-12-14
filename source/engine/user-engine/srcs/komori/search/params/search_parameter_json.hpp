#ifndef KOMORI_SEARCH_PARAMS_SEARCH_PARAMETER_JSON_HPP_
#define KOMORI_SEARCH_PARAMS_SEARCH_PARAMETER_JSON_HPP_

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace komori::search::detail {

enum class JsonKind { kArray, kObject, kString, kBool, kNumber, kOther };

struct TopLevelKey {
  std::string name;
  JsonKind kind;
  std::string value;  ///< 文字列は引用符を外した内容、bool・数値は字面。配列・オブジェクトは空。
};

/// 最上位オブジェクト直下のキーと値の型を出現順に返す。入れ子の中のキーは見ない。
/// 不正な JSON でも例外を出さず、読めた範囲だけを返す。
std::vector<TopLevelKey> ScanTopLevelKeys(std::string_view text);

/// 探索設定キー（診断キーと `EngineOption` へ入るキー）の期待型。設定キーでなければ `std::nullopt`。
std::optional<JsonKind> SettingKeyKind(std::string_view name);

}  // namespace komori::search::detail

#endif  // KOMORI_SEARCH_PARAMS_SEARCH_PARAMETER_JSON_HPP_
