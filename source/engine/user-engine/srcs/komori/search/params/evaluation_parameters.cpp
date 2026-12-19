#include "komori/search/params/evaluation_parameters.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <random>

#include "komori/search/params/evaluation_parameters_default.hpp"

// 評価値の係数は調整対象のデータであり、実行時に読み替える共有スナップショットを保持する。
// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,cppcoreguidelines-avoid-non-const-global-variables)
namespace komori::search {
EvaluationParameterSnapshot g_evaluation_parameters{};

namespace {

std::int64_t SafeIntegerDelta(double delta, int value) {
  const auto min_delta = static_cast<std::int64_t>(detail::kEvaluateRoughlyMinPtValue) - value;
  const auto max_delta = static_cast<std::int64_t>(detail::kEvaluateRoughlyMaxPtValue) - value;
  std::uint64_t bits{};
  std::memcpy(&bits, &delta, sizeof(bits));
  if ((bits & 0x7ff0000000000000ULL) == 0x7ff0000000000000ULL) {
    return delta < 0.0 ? min_delta : max_delta;
  }
  return static_cast<std::int64_t>(std::clamp(delta, static_cast<double>(min_delta), static_cast<double>(max_delta)));
}

}  // namespace

// 各ループの上限は対応する固定長配列から取得し、初期化処理にも不要な境界検査を追加しない。
// NOLINTBEGIN(cppcoreguidelines-pro-bounds-constant-array-index)
void InitEvaluationParameters(std::uint32_t thread_id) {
  const auto snapshot = g_evaluation_parameters;
  const auto parameters = IsSafePtValues(snapshot.pt_values) && IsSafeDfpnPlusParameters(snapshot.dfpn_plus)
                              ? snapshot
                              : EvaluationParameterSnapshot{};
  detail::tl_pt_values = parameters.pt_values;
  detail::tl_dfpn_plus_parameters = parameters.dfpn_plus;

  if (thread_id != 0) {
    std::mt19937 mt(thread_id);
    for (std::size_t i = 0; i < detail::tl_pt_values.size(); ++i) {
      const double delta =
          parameters.pt_rand_stddev[i] == 0.0
              ? parameters.pt_rand_mean[i]
              : std::normal_distribution<double>{parameters.pt_rand_mean[i], parameters.pt_rand_stddev[i]}(mt);
      const auto integer_delta = SafeIntegerDelta(delta, detail::tl_pt_values[i]);
      const auto value = static_cast<std::int64_t>(detail::tl_pt_values[i]) + integer_delta;
      detail::tl_pt_values[i] = static_cast<int>(
          std::clamp<std::int64_t>(value, detail::kEvaluateRoughlyMinPtValue, detail::kEvaluateRoughlyMaxPtValue));
    }

    for (std::size_t i = 0; i < kDfpnParameterMetadata.size(); ++i) {
      const auto& metadata = kDfpnParameterMetadata[i];
      auto& param = detail::tl_dfpn_plus_parameters.*(metadata.member);
      const auto& p = parameters.dfpn_prob[i];
      std::discrete_distribution<int> dist({p[0], p[1], p[2]});
      const int delta = (dist(mt) - 1) * static_cast<int>(kPnDnStep);
      const auto new_val = static_cast<std::int64_t>(param) + delta;
      param = static_cast<PnDn>(std::clamp<std::int64_t>(new_val, kMinSafeInitialPnDn, kMaxSafeInitialPnDn));
    }
  }

  if (!IsSafePtValues(detail::tl_pt_values) || !IsSafeDfpnPlusParameters(detail::tl_dfpn_plus_parameters)) {
    detail::tl_pt_values = detail::kDefaultPtValues;
    detail::tl_dfpn_plus_parameters = detail::kDefaultDfpnPlusParameters;
  }
}
// NOLINTEND(cppcoreguidelines-pro-bounds-constant-array-index)

}  // namespace komori::search
// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,cppcoreguidelines-avoid-non-const-global-variables)
