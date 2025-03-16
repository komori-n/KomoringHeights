/**
 * @file engine_option.hpp
 */
#ifndef KOMORI_ENGINE_OPTION_HPP_
#define KOMORI_ENGINE_OPTION_HPP_

#include <limits>
#include <map>
#include <string>

#include "../../usi.h"
#include "type_traits.hpp"

namespace komori {
/**
 * @brief 評価値の計算方法。詰将棋エンジンでは評価値を計算する決まった方法がないので選べるようにしておく。
 */
enum class ScoreCalculationMethod {
  kNone,     ///< 詰み／不詰が確定するまで評価値を表示しない
  kDn,       ///< dnをそのまま評価値として出す
  kMinusPn,  ///< -pnをそのまま評価値として出す
  kPonanza,  ///< ポナンザ定数を用いた勝率 <-> 評価値変換
};

/**
 * @brief 余詰探索の度合い。
 */
enum class PostSearchLevel {
  kNone,        ///< 余詰探索なし
  kUpperBound,  ///< Upper bound に一致する長さの手順を見つけるまで
  kMinLength,   ///< 最短手順を探す
};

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

/**
 * @brief エンジンオプション `name` を読み込む
 * @param o エンジンオプション
 * @param name オプション名
 * @param default_value デフォルト値
 * @return 読み込んだ値。存在しない場合は `default_value`
 */
template <typename OutType = s64, Constraints<std::enable_if_t<std::is_integral_v<OutType>>> = nullptr>
inline OutType ReadInteger(const USI::OptionsMap& o, const char* name, OutType default_value) {
  if (auto itr = o.find(name); itr != o.end()) {
    // やねうら王側で範囲チェックをしてくれているので、ここで `OutType` に変換できるかのチェックは省略できる
    return static_cast<OutType>(itr->second);
  }

  return default_value;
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
}  // namespace detail

/**
 * @brief エンジンオプションの事前読み込みおよび提供を行うクラス。
 *
 * エンジン起動時に `Init()` によりエンジン独自定義のオプションを設定する。ここでは、 `NodesLimit`などの
 * 詰めエンジン独自のオプションを使えるようにする。設定したオプションは `Reload()` により読み込むことができる。
 */
struct EngineOption {
  // NOLINTBEGIN(misc-non-private-member-variables-in-classes)
  std::uint64_t hash_mb;   ///< ハッシュサイズ[MB]
  int threads;             ///< スレッド数
  std::uint32_t multi_pv;  ///< MultiPV

  std::uint64_t nodes_limit;         ///< 探索局面数制限。探索量に制限がないとき、2^64-1。
  std::uint64_t pv_interval;         ///< 探索進捗を表示する間隔[ms]。0 ならば全く出力しない。
  bool root_is_and_node_if_checked;  ///< 開始局面が王手されているとき、玉方手番として扱うフラグ。

  ScoreCalculationMethod score_method;  ///< スコアの計算法
  PostSearchLevel post_search_level;    ///< 余詰探索の度合い

  std::string tt_read_path;   ///< TTを読み込むファイル名
  std::string tt_write_path;  ///< TTを書き込むファイル名

  /// 探索結果を info string で出さない。ベンチマーク用のため `USI::OptionsMap` には登録しない
  bool silent{false};
  // NOLINTEND(misc-non-private-member-variables-in-classes)

  /**
   * @brief 詰めエンジン独自のエンジンオプションを設定する
   * @param[out] o エンジンオプション
   */
  static void Init(USI::OptionsMap& o) {
    o["NodesLimit"] << USI::Option(0, 0, INT64_MAX);
    o["PvInterval"] << USI::Option(1000, 0, 1000000);

    o["RootIsAndNodeIfChecked"] << USI::Option(true);

    o["ScoreCalculation"] << USI::Option(detail::score_caluclation_option.Keys(),
                                         detail::score_caluclation_option.DefaultKey());
    o["PostSearchLevel"] << USI::Option(detail::post_search_level.Keys(), detail::post_search_level.DefaultKey());

#if defined(USE_TT_SAVE_AND_LOAD)
    o["TTReadPath"] << USI::Option("");
    o["TTWritePath"] << USI::Option("");
#endif  // defined(USE_TT_SAVE_AND_LOAD)
  }

  /**
   * @brief エンジンオプションをメンバ変数に読み込む
   * @param[in] o エンジンオプション
   */
  void Reload(const USI::OptionsMap& o) {
    using detail::ReadInteger;
    using detail::ReadString;

    hash_mb = std::max(ReadInteger(o, "USI_Hash", 1), 1);
    threads = std::max(ReadInteger<int>(o, "Threads", 1), 1);
    multi_pv = std::max<std::uint32_t>(ReadInteger<std::uint32_t>(o, "MultiPV", 1), 1);

    nodes_limit = ReadInteger<std::uint64_t>(o, "NodesLimit", std::numeric_limits<std::uint64_t>::max());
    if (nodes_limit == 0) {
      nodes_limit = std::numeric_limits<std::uint64_t>::max();
    }
    pv_interval = ReadInteger<std::uint64_t>(o, "PvInterval", std::numeric_limits<std::uint64_t>::max());
    if (pv_interval == 0) {
      pv_interval = std::numeric_limits<std::uint64_t>::max();
    }
    root_is_and_node_if_checked = ReadInteger<bool>(o, "RootIsAndNodeIfChecked", true);

    score_method = detail::score_caluclation_option.Get(ReadString(o, "ScoreCalculation"));
    post_search_level = detail::post_search_level.Get(ReadString(o, "PostSearchLevel"));

#if defined(USE_TT_SAVE_AND_LOAD)
    tt_read_path = ReadString(o, "TTReadPath");
    tt_write_path = ReadString(o, "TTWritePath");
#endif  // defined(USE_TT_SAVE_AND_LOAD)
  }
};
}  // namespace komori

#endif  // KOMORI_ENGINE_OPTION_HPP_
