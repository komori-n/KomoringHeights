#ifndef KOMORI_UI_USI_USI_OPTIONS_HPP_
#define KOMORI_UI_USI_USI_OPTIONS_HPP_

#include <algorithm>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "komori/common/type_traits.hpp"
#include "komori/search/params/engine_option.hpp"
#include "komori/shogi/typedefs.hpp"

namespace komori::ui::usi {
namespace detail {

/// 存在しないキーの参照時にデフォルト値を返す順序付きマップ。
/// GUI 側へ渡すオプション順序を保つため vector で保持する。
template <typename K, typename V>
class DefaultOrderedMap {
  using Entry = std::pair<K, V>;

 public:
  explicit constexpr DefaultOrderedMap(K default_key, std::initializer_list<Entry> list)
      : entries_{list}, default_key_{std::move(default_key)} {}

  V Get(const K& key) const {
    const auto itr = std::find_if(entries_.begin(), entries_.end(), [&](const Entry& e) { return e.first == key; });
    if (itr != entries_.end()) {
      return itr->second;
    }

    const auto def_itr =
        std::find_if(entries_.begin(), entries_.end(), [&](const Entry& e) { return e.first == default_key_; });
    return def_itr != entries_.end() ? def_itr->second : V{};
  }

  bool Contains(const K& key) const {
    return std::any_of(entries_.begin(), entries_.end(), [&](const Entry& e) { return e.first == key; });
  }

  std::vector<K> Keys() const {
    std::vector<K> keys;
    keys.reserve(entries_.size());
    for (const auto& [key, value] : entries_) {
      keys.emplace_back(key);
    }
    return keys;
  }

  const K& DefaultKey() const { return default_key_; }

 private:
  std::vector<Entry> entries_{};
  // 構築後にデフォルト値を変更しない不変条件を型で表す。
  const K default_key_;  // NOLINT(cppcoreguidelines-avoid-const-or-ref-data-members)
};

extern const DefaultOrderedMap<std::string, ScoreCalculationMethod> score_calculation_option;
/// `PvMode` の値が決める最終手順構築の設定
struct PvModeChoice {
  bool final_construction;
  bool validation;
};

extern const DefaultOrderedMap<std::string, PvModeChoice> pv_mode_option;

}  // namespace detail

template <typename OutType = s64, Constraints<std::enable_if_t<std::is_integral_v<OutType>>> = nullptr>
OutType ReadInteger(const USI::OptionsMap& o, const char* name) {
  if (auto itr = o.find(name); itr != o.end()) {
    // やねうら王側で範囲チェックをしてくれているので、ここで `OutType` に変換できるかのチェックは省略できる
    return static_cast<OutType>(itr->second);
  }
  return OutType{};
}

inline std::string ReadString(const USI::OptionsMap& o, const std::string& name) {
  if (auto itr = o.find(name); itr != o.end()) {
    return itr->second;
  }
  return {};
}

void InitializeMap(USI::OptionsMap& o);
/// USI オプションと `SearchParameterFile` の設定キーから `EngineOption` を作る。
/// 不正な設定値は `warnings` に追加する。
std::optional<search::EngineOption> ParseEngineOption(const USI::OptionsMap& o,
                                                      std::vector<std::string>* warnings = nullptr);

}  // namespace komori::ui::usi

#endif  // KOMORI_UI_USI_USI_OPTIONS_HPP_
