#ifndef KOMORI_SEARCH_PARAMS_EVALUATION_PARAMETERS_DEFAULT_HPP_
#define KOMORI_SEARCH_PARAMS_EVALUATION_PARAMETERS_DEFAULT_HPP_

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "komori/search/expansion/initial_estimation.hpp"

// 既定評価値は調整データをリテラルで表し、宣言先の共有スナップショットは実行時に更新する。
// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,cppcoreguidelines-avoid-non-const-global-variables)
namespace komori::search {

inline constexpr std::array<double, 16> kDefaultPtRandMean{};
inline constexpr std::array<double, 16> kDefaultPtRandStddev{};
inline constexpr std::size_t kDfpnRandomThreadProfileCapacity = 64;
inline constexpr std::array<std::string_view, 1> kDfpnRandomThreadProfiles = {"flat"};

// 配列添字と分岐で通常の整数表現を使い、暗黙の拡張を増やさない。
enum class DfpnNodeType { kOr, kAnd };  // NOLINT(performance-enum-size)
enum class DfpnValueType { kPn, kDn };  // NOLINT(performance-enum-size)

struct DfpnParameterMetadata {
  std::string_view json_name;
  PnDn detail::DfpnPlusParameters::* member;
  DfpnNodeType node_type;
  DfpnValueType value_type;
};

inline constexpr std::array kDfpnParameterMetadata = {
    DfpnParameterMetadata{"or_pn_base", &detail::DfpnPlusParameters::or_pn_base, DfpnNodeType::kOr, DfpnValueType::kPn},
    DfpnParameterMetadata{"or_dn_base", &detail::DfpnPlusParameters::or_dn_base, DfpnNodeType::kOr, DfpnValueType::kDn},
    DfpnParameterMetadata{"or_defense", &detail::DfpnPlusParameters::or_defense, DfpnNodeType::kOr, DfpnValueType::kPn},
    DfpnParameterMetadata{"or_support", &detail::DfpnPlusParameters::or_support, DfpnNodeType::kOr, DfpnValueType::kDn},
    DfpnParameterMetadata{"or_capture_gold_silver", &detail::DfpnPlusParameters::or_capture_gold_silver,
                          DfpnNodeType::kOr, DfpnValueType::kDn},
    DfpnParameterMetadata{"or_capture_others", &detail::DfpnPlusParameters::or_capture_others, DfpnNodeType::kOr,
                          DfpnValueType::kPn},
    DfpnParameterMetadata{"or_others", &detail::DfpnPlusParameters::or_others, DfpnNodeType::kOr, DfpnValueType::kPn},
    DfpnParameterMetadata{"and_capture_pn", &detail::DfpnPlusParameters::and_capture_pn, DfpnNodeType::kAnd,
                          DfpnValueType::kPn},
    DfpnParameterMetadata{"and_capture_dn", &detail::DfpnPlusParameters::and_capture_dn, DfpnNodeType::kAnd,
                          DfpnValueType::kDn},
    DfpnParameterMetadata{"and_king_pn", &detail::DfpnPlusParameters::and_king_pn, DfpnNodeType::kAnd,
                          DfpnValueType::kPn},
    DfpnParameterMetadata{"and_king_dn", &detail::DfpnPlusParameters::and_king_dn, DfpnNodeType::kAnd,
                          DfpnValueType::kDn},
    DfpnParameterMetadata{"and_good_pn", &detail::DfpnPlusParameters::and_good_pn, DfpnNodeType::kAnd,
                          DfpnValueType::kPn},
    DfpnParameterMetadata{"and_good_dn", &detail::DfpnPlusParameters::and_good_dn, DfpnNodeType::kAnd,
                          DfpnValueType::kDn},
    DfpnParameterMetadata{"and_bad_pn", &detail::DfpnPlusParameters::and_bad_pn, DfpnNodeType::kAnd,
                          DfpnValueType::kPn},
    DfpnParameterMetadata{"and_bad_dn", &detail::DfpnPlusParameters::and_bad_dn, DfpnNodeType::kAnd,
                          DfpnValueType::kDn}};

inline constexpr PnDn kMinSafeInitialPnDn = 1;
inline constexpr PnDn kMaxSafeInitialPnDn = kInfinitePnDn - 1;

constexpr bool IsSafeInitialPnDn(PnDn value) {
  return kMinSafeInitialPnDn <= value && value <= kMaxSafeInitialPnDn;
}

constexpr bool IsSafeOrInitialPnDn(PnDn base, PnDn first, PnDn second) {
  return static_cast<std::uint64_t>(base) + first + second <= kMaxSafeInitialPnDn;
}

constexpr bool IsSafeDfpnPlusParameters(const detail::DfpnPlusParameters& parameters) {
  for (const auto& metadata : kDfpnParameterMetadata) {
    if (metadata.node_type == DfpnNodeType::kAnd && !IsSafeInitialPnDn(parameters.*(metadata.member))) {
      return false;
    }
  }

  return IsSafeInitialPnDn(parameters.or_pn_base) && IsSafeInitialPnDn(parameters.or_dn_base) &&
         IsSafeOrInitialPnDn(parameters.or_pn_base, parameters.or_defense, parameters.or_capture_others) &&
         IsSafeOrInitialPnDn(parameters.or_pn_base, parameters.or_defense, parameters.or_others) &&
         IsSafeOrInitialPnDn(parameters.or_dn_base, parameters.or_support, parameters.or_capture_gold_silver);
}

constexpr bool IsSafePtValue(int value) {
  return detail::kEvaluateRoughlyMinPtValue <= value && value <= detail::kEvaluateRoughlyMaxPtValue;
}

constexpr bool IsSafePtValues(const std::array<int, 16>& values) {
  for (const int value : values) {
    if (!IsSafePtValue(value)) {
      return false;
    }
  }
  return true;
}

using DfpnProbabilities = std::array<std::array<double, 3>, kDfpnParameterMetadata.size()>;

constexpr DfpnProbabilities MakeDefaultDfpnProbabilities() {
  DfpnProbabilities probabilities{};
  for (auto& probability : probabilities) {
    probability[0] = 0.475;
    probability[1] = 0.05;
    probability[2] = 0.475;
  }
  return probabilities;
}

inline constexpr DfpnProbabilities kDefaultDfpnProb = MakeDefaultDfpnProbabilities();

/// 全スレッドの初期評価に用いる検証済みパラメータ
struct EvaluationParameterSnapshot {
  std::array<int, 16> pt_values = detail::kDefaultPtValues;
  detail::DfpnPlusParameters dfpn_plus = detail::kDefaultDfpnPlusParameters;
  std::array<double, 16> pt_rand_mean = kDefaultPtRandMean;
  std::array<double, 16> pt_rand_stddev = kDefaultPtRandStddev;
  DfpnProbabilities dfpn_prob = kDefaultDfpnProb;
  std::array<char, kDfpnRandomThreadProfileCapacity> dfpn_random_thread_profile{"flat"};
};

extern EvaluationParameterSnapshot g_evaluation_parameters;

}  // namespace komori::search
// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,cppcoreguidelines-avoid-non-const-global-variables)

#endif  // KOMORI_SEARCH_PARAMS_EVALUATION_PARAMETERS_DEFAULT_HPP_
