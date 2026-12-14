#ifndef KOMORI_SEARCH_REPORT_SCORE_HPP_
#define KOMORI_SEARCH_REPORT_SCORE_HPP_

#include <cmath>

#include "komori/common/type_traits.hpp"
#include "komori/shogi/typedefs.hpp"
#include "komori/tt/search_result.hpp"

namespace komori::search {
class ScoreMaker;

class Score : DefineNotEqualByEqual<Score>, DefineComparisonOperatorsByLess<Score> {
  friend ScoreMaker;

 public:
  using ScoreValue = std::int64_t;

  /// 開始局面の手番から見た勝敗を表す。`operator<` で比較するため `kLose < kUnknown < kWin` の順に値を割り当てる。
  enum class Kind : std::int8_t {
    kUnknown = 0,
    kWin = 1,
    kLose = -1,
  };

  constexpr Score() noexcept = default;

  Kind GetKind() const { return kind_; }
  ScoreValue GetValue() const { return value_; }

  bool IsFinal() const { return kind_ != Kind::kUnknown; }

  /// 開始局面での出力時に生じる詰み手数の 1 手ズレを補正する。
  void AddOneIfFinal() {
    if (kind_ == Kind::kWin || kind_ == Kind::kLose) {
      value_ = std::min<ScoreValue>(value_ + 1, kMaxDepthFromRoot);
    }
  }

  Score operator-() const {
    switch (kind_) {
      case Kind::kWin:
        return Score{Kind::kLose, value_};
      case Kind::kLose:
        return Score{Kind::kWin, value_};
      default:
        return Score{Kind::kUnknown, -value_};
    }
  }

  friend bool operator==(const Score& lhs, const Score& rhs) noexcept {
    return lhs.kind_ == rhs.kind_ && lhs.value_ == rhs.value_;
  }

  friend bool operator<(const Score& lhs, const Score& rhs) noexcept {
    if (lhs.kind_ != rhs.kind_) {
      return lhs.kind_ < rhs.kind_;
    }

    if (lhs.kind_ == Kind::kWin) {
      // Win のときは手数が少ないほどえらい
      return lhs.value_ > rhs.value_;
    }
    // Loseのときは点数が多いほどえらい
    // Unknown のときは cp が大きいほどえらい
    return lhs.value_ < rhs.value_;
  }

 private:
  Score(Kind kind, ScoreValue value) : kind_{kind}, value_{value} {}

  Kind kind_{Kind::kUnknown};
  ScoreValue value_{};  ///< `kUnknown` 時は評価値、`kWin` / `kLose` 時は手数
};

class ScoreMaker {
 public:
  ScoreMaker(ScoreCalculationMethod method, NodeType root_node_type)
      : method_{method}, root_node_type_{root_node_type} {}
  ScoreMaker() = delete;
  ScoreMaker(const ScoreMaker& rhs) = default;
  ScoreMaker(ScoreMaker&& rhs) noexcept = default;
  ScoreMaker& operator=(const ScoreMaker& rhs) = default;
  ScoreMaker& operator=(ScoreMaker&& rhs) noexcept = default;
  ~ScoreMaker() = default;

  Score Make(const tt::SearchResult& result) const {
    using Kind = Score::Kind;
    using ScoreValue = Score::ScoreValue;
    constexpr double kPonanza = 600.0;

    Score score{};  // 開始局面が AND局面なら正負を反転したいので一旦変数に格納する
    if (result.Pn() == 0) {
      const auto mate_len = result.GetProvenData().len.Len();
      score = Score{Kind::kWin, static_cast<ScoreValue>(mate_len)};
    } else if (result.Dn() == 0) {
      score = Score{Kind::kLose, static_cast<ScoreValue>(kMaxDepthFromRoot)};
    } else {
      switch (method_) {
        case ScoreCalculationMethod::kDn:
          score = Score{Kind::kUnknown, static_cast<ScoreValue>(result.Dn())};
          break;
        case ScoreCalculationMethod::kMinusPn:
          score = Score{Kind::kUnknown, -static_cast<ScoreValue>(result.Pn())};
          break;
        case ScoreCalculationMethod::kPonanza: {
          const auto pn = static_cast<double>(result.Pn());
          const auto dn = static_cast<double>(result.Dn());
          const double r = dn / (pn + dn);
          const double val_real = -kPonanza * std::log((1 - r) / r);
          score = Score{Kind::kUnknown, static_cast<ScoreValue>(val_real)};
        } break;
        default:
          score = Score{Kind::kUnknown, 0};
      }
    }

    return root_node_type_ == NodeType::kOrNode ? score : -score;
  }

 private:
  ScoreCalculationMethod method_;
  NodeType root_node_type_;
};
}  // namespace komori::search

#endif  // KOMORI_SEARCH_REPORT_SCORE_HPP_
