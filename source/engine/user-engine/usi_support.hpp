/**
 * @file usi_support.hpp
 * @brief USIプロトコルのサポート。KomoringHeights本体はできるだけUSIプロトコルに依存しないようにする。
 */
#ifndef KOMORI_USI_SUPPORT_HPP_
#define KOMORI_USI_SUPPORT_HPP_

#include <optional>

#include "engine_option.hpp"
#include "engine_output_interface.hpp"
#include "ranges.hpp"
#include "search_state.hpp"
#include "typedefs.hpp"

namespace komori {
namespace detail {
/**
 * @brief look up 時にキーが存在しない時はデフォルト値を返す ordered_map。
 *
 * @tparam K キー
 * @tparam V 値
 *
 * @note GUI側に渡すオプションに順序をつけたいので、ただの map ではなく ordered map として実装する。
 */
template <typename K, typename V>
class DefaultOrderedMap : private std::vector<std::pair<K, V>> {
  using Base = std::vector<std::pair<K, V>>;  ///< Base class

 public:
  /**
   * @brief コンストラクタ
   */
  explicit constexpr DefaultOrderedMap(K default_key, V default_value, std::initializer_list<std::pair<K, V>> list)
      : Base{std::move(list)}, default_key_{std::move(default_key)}, default_val_{std::move(default_value)} {}

  /**
   * @brief `key` に対応する値を取得する。`key` が存在しなければデフォルト値が返る。
   *
   * @param key キー
   * @return `key` に対応する値。`key` が存在しなければデフォルト値。
   */
  V Get(const K& key) const {
    for (const auto& [k, v] : *this) {
      if (k == key) {
        return v;
      }
    }

    return default_val_;
  }

  /// `map` の `key` 一覧。USIオプションの初期化時に必要
  std::vector<K> Keys() const {
    std::vector<K> keys;
    keys.reserve(this->size());
    for (const auto& [key, value] : *this) {
      keys.emplace_back(key);
    }

    return keys;
  }

  /// デフォルトキー。USIオプションの初期化時に必要
  const K& DefaultKey() const { return default_key_; }

 private:
  const K default_key_;  ///< デフォルトのキー
  const V default_val_;  ///< デフォルトの値
};

/// 評価値計算方法 `ScoreCalculationMethod` 用の Combo 定義。
inline const DefaultOrderedMap<std::string, ScoreCalculationMethod> score_caluclation_option{
    "Ponanza",
    ScoreCalculationMethod::kPonanza,
    {
        {"None", ScoreCalculationMethod::kNone},
        {"Dn", ScoreCalculationMethod::kDn},
        {"MinusPn", ScoreCalculationMethod::kMinusPn},
        {"Ponanza", ScoreCalculationMethod::kPonanza},
    },
};

/// 余詰探索方法 `PostSearchLevel` 用の Combo 定義。
inline const DefaultOrderedMap<std::string, PostSearchLevel> post_search_level{
    "MinLength",
    PostSearchLevel::kNone,
    {
        {"None", PostSearchLevel::kNone},
        {"UpperBound", PostSearchLevel::kUpperBound},
        {"MinLength", PostSearchLevel::kMinLength},
    },
};
}  // namespace detail

/**
 * @brief エンジンオプション `name` を読み込む
 * @param o エンジンオプション
 * @param name オプション名
 * @return 読み込んだ値。存在しない場合は `OutType{}`
 */
template <typename OutType = s64, Constraints<std::enable_if_t<std::is_integral_v<OutType>>> = nullptr>
inline OutType ReadInteger(const USI::OptionsMap& o, const char* name) {
  if (auto itr = o.find(name); itr != o.end()) {
    // やねうら王側で範囲チェックをしてくれているので、ここで `OutType` に変換できるかのチェックは省略できる
    return static_cast<OutType>(itr->second);
  }

  return OutType{};
}

/**
 * @brief エンジンオプション `name` を読み込む
 * @param o エンジンオプション
 * @param name オプション名
 * @return 読み込んだ値。存在しない場合は空文字列
 */
inline std::string ReadString(const USI::OptionsMap& o, const std::string& name) {
  if (auto itr = o.find(name); itr != o.end()) {
    return itr->second;
  }

  return {};
}

/**
 * @brief `o` に KomoringHeights のエンジンオプションを与える
 * @param o エンジンオプション
 */
inline void InitializeMap(USI::OptionsMap& o) {
  o["NodesLimit"] << USI::Option(0, 0, INT64_MAX);
  o["PvInterval"] << USI::Option(1000, 0, INT64_MAX);

  o["RootIsAndNodeIfChecked"] << USI::Option(true);

  o["ScoreCalculation"] << USI::Option(detail::score_caluclation_option.Keys(),
                                       detail::score_caluclation_option.DefaultKey());
  o["PostSearchLevel"] << USI::Option(detail::post_search_level.Keys(), detail::post_search_level.DefaultKey());
}

/**
 * @brief `o` をパースしてエンジンオプションを生成する
 * @param o エンジンオプション
 * @return パースしたエンジンオプション。不正な値の場合は `std::nullopt`
 */
inline std::optional<EngineOption> ParseEngineOption(const USI::OptionsMap& o) {
  EngineOption option{};

  option.hash_mb = ReadInteger(o, "USI_Hash");
  option.threads = ReadInteger<std::uint32_t>(o, "Threads");
  option.multi_pv = ReadInteger<std::uint32_t>(o, "MultiPV");

  option.nodes_limit = ReadInteger<std::uint64_t>(o, "NodesLimit");
  if (option.nodes_limit == 0) {
    option.nodes_limit = std::numeric_limits<std::uint64_t>::max();
  }
  option.pv_interval = ReadInteger<std::uint64_t>(o, "PvInterval");
  option.score_method = detail::score_caluclation_option.Get(ReadString(o, "ScoreCalculation"));
  option.post_search_level = detail::post_search_level.Get(ReadString(o, "PostSearchLevel"));

  if (option.Verify()) {
    return option;
  }
  return std::nullopt;
}

/**
 * @brief `score` を USI 形式の文字列に変換する
 * @param score 評価値
 * @return `score` の USI 形式の文字列表現
 */
inline std::string ToUsiString(Score score) {
  static constexpr Score::ScoreValue kMatePrintMax = 9999;

  const auto depth_max_to_print_max = [](Score::ScoreValue value) {
    return value >= kDepthMax ? kMatePrintMax : value;
  };
  switch (score.GetKind()) {
    case Score::Kind::kWin:
      return std::string{"mate "} + std::to_string(depth_max_to_print_max(score.GetValue()));
    case Score::Kind::kLose:
      return std::string{"mate -"} + std::to_string(depth_max_to_print_max(score.GetValue()));
    default:
      return std::string{"cp "} + std::to_string(score.GetValue());
  }
}

/**
 * @brief `EngineOutputInterface` の USI 実装
 * @note テストを簡単にするために、`sync_cout` で直接出力するのではなく、関数オブジェクトを受け取るようにしている
 */
class UsiSerializer : public EngineOutputInterface {
 public:
  /**
   * @brief Construct a new Usi Serializer object
   * @param fn 出力用の関数
   * @note fn は `UsiSerializer` のライフタイム中有効である必要がある
   */
  explicit UsiSerializer(std::function<void(const std::string&)> fn) : fn_{std::move(fn)} {}

  /**
   * @brief 探索情報を出力する
   * @param state 探索情報
   * @param multi_pv MultiPV 情報
   */
  void operator()(const SearchState& state, const MultiPVInfo& multi_pv) override {
    std::ostringstream oss_header;
    Output(oss_header, state);

    const std::string header = oss_header.str();
    std::ostringstream oss;

    const std::size_t len = multi_pv.size();
    for (const auto& [i, pv_info] : WithIndex(multi_pv)) {
      oss << header;
      if (pv_info.depth.has_value() || state.depth.has_value()) {
        oss << " depth " << pv_info.depth.value_or(state.depth.value_or(0));
        // seldepth は depth があるときだけ出力する
        if (pv_info.sel_depth.has_value() || state.sel_depth.has_value()) {
          oss << " seldepth " << pv_info.sel_depth.value_or(state.sel_depth.value_or(0));
        }
      }
      if (pv_info.score.has_value() || state.score.has_value()) {
        oss << " score " << ToUsiString(pv_info.score.value_or(state.score.value_or(Score{})));
      }
      oss << " multipv " << i + 1;
      if (!pv_info.pv.empty()) {
        // USI::move() は先頭にスペースを入れるので注意
        oss << " pv" << USI::move(pv_info.pv);
      }
      if (i < len - 1) {
        oss << '\n';
      }
    }

    fn_(oss.str());
  }

  /**
   * @brief 探索メッセージを出力する
   * @param state 探索情報
   * @param message 探索メッセージ
   */
  void operator()(const SearchState& state, std::string_view message) override {
    std::ostringstream oss;
    Output(oss, state);

    if (state.depth.has_value()) {
      oss << " depth " << *state.depth;
      // seldepth は depth があるときだけ出力する
      if (state.sel_depth.has_value()) {
        oss << " seldepth " << *state.sel_depth;
      }
    }
    if (state.score.has_value()) {
      oss << " score " << ToUsiString(*state.score);
    }
    if (!message.empty()) {
      oss << " string " << message;
    }
    fn_(oss.str());
  }

 private:
  /**
   * @brief `state` を文字列化して `os` に出力する
   * @param os 出力先
   * @param state 探索状態
   * @note depth, seldepth, score は出力しない
   */
  void Output(std::ostream& os, const SearchState& state) {
    os << "info";
    if (state.best_move.has_value()) {
      os << " currmove " << USI::move(*state.best_move);
    }
    if (state.nps.has_value()) {
      os << " nps " << static_cast<std::uint64_t>(*state.nps);
    }
    if (state.nodes.has_value()) {
      os << " nodes " << *state.nodes;
    }
    if (state.hashfull.has_value()) {
      os << " hashfull " << static_cast<std::int32_t>(std::round(*state.hashfull * 1000));
    }
    if (state.elapsed_time.has_value()) {
      os << " time " << *state.elapsed_time;
    }
  }

  std::function<void(const std::string&)> fn_;
};
}  // namespace komori

#endif  // KOMORI_USI_SUPPORT_HPP_
