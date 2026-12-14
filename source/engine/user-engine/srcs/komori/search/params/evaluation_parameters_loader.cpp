#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <limits>
#include <optional>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "komori/search/params/engine_option.hpp"
#include "komori/search/params/evaluation_parameters.hpp"
#include "komori/search/params/evaluation_parameters_default.hpp"
#include "komori/search/params/search_parameter_json.hpp"

// IEEE 754 の指数部マスクをビット表現どおりに記述する。
// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers)
namespace komori::search {
namespace {

using detail::JsonKind;
using detail::ScanTopLevelKeys;
using detail::SettingKeyKind;

template <typename T>
bool ParseNumber(std::string_view text, T& out) {
  std::istringstream iss(std::string{text});
  iss >> out;
  if (!iss) {
    return false;
  }
  iss >> std::ws;
  return iss.eof();
}

// 配列添字は N またはメタデータ件数と照合してから使うため、直接アクセスを維持する。
// NOLINTBEGIN(cppcoreguidelines-pro-bounds-constant-array-index)
template <typename T, std::size_t N>
bool ParseArray(std::string_view text, std::array<T, N>& out) {
  std::size_t begin = 0;
  std::size_t index = 0;
  while (begin <= text.size()) {
    if (index == N) {
      return false;
    }
    const auto comma = text.find(',', begin);
    const auto length = comma == std::string_view::npos ? text.size() - begin : comma - begin;
    if (!ParseNumber(text.substr(begin, length), out[index])) {
      return false;
    }
    ++index;
    if (comma == std::string_view::npos) {
      break;
    }
    begin = comma + 1;
  }
  return index == N;
}

std::size_t FindDfpnParam(std::string_view key) {
  const auto it = std::find_if(kDfpnParameterMetadata.begin(), kDfpnParameterMetadata.end(),
                               [key](const auto& metadata) { return metadata.json_name == key; });
  return static_cast<std::size_t>(std::distance(kDfpnParameterMetadata.begin(), it));
}

bool ValidateDfpnKeys(std::string_view text, std::string_view block_name) {
  const std::string s{text};
  const std::regex key_re(R"key("([^"]+)"\s*:)key");  // NOLINT
  for (std::sregex_iterator it(s.begin(), s.end(), key_re), end; it != end; ++it) {
    const auto key = (*it)[1].str();
    if (FindDfpnParam(key) == kDfpnParameterMetadata.size()) {
      std::cerr << "Unknown " << block_name << " key: " << key << std::endl;
      return false;
    }
  }
  return true;
}

bool IsFinite(double value) {
  static_assert(sizeof(value) == sizeof(std::uint64_t));
  static_assert(std::numeric_limits<double>::is_iec559);
  std::uint64_t bits{};
  std::memcpy(&bits, &value, sizeof(bits));
  return (bits & 0x7ff0000000000000ULL) != 0x7ff0000000000000ULL;
}

bool ParseDfpnPlus(std::string_view text, detail::DfpnPlusParameters& dfpn) {
  if (!ValidateDfpnKeys(text, "dfpn_plus")) {
    return false;
  }
  const std::string s{text};
  const std::regex pair_re(R"pair("([a-zA-Z_]+)"\s*:\s*([^,]+)(?:,|$))pair");  // NOLINT
  std::array<bool, kDfpnParameterMetadata.size()> found{};
  for (std::sregex_iterator it(s.begin(), s.end(), pair_re), end; it != end; ++it) {
    const auto key = (*it)[1].str();
    const auto index = FindDfpnParam(key);
    if (index == kDfpnParameterMetadata.size()) {
      continue;
    }
    std::int64_t value{};
    if (found[index] || !ParseNumber((*it)[2].str(), value) || value < static_cast<std::int64_t>(kMinSafeInitialPnDn) ||
        value > static_cast<std::int64_t>(kMaxSafeInitialPnDn)) {
      return false;
    }
    found[index] = true;
    dfpn.*(kDfpnParameterMetadata[index].member) = static_cast<PnDn>(value);
  }
  return std::all_of(found.begin(), found.end(), [](bool value) { return value; });
}

bool NormalizeProbabilityRow(std::array<double, 3>& row) {
  double sum = 0.0;
  for (const double value : row) {
    if (!IsFinite(value) || value < 0.0) {
      return false;
    }
    sum += value;
  }
  if (!IsFinite(sum) || sum <= 0.0) {
    return false;
  }
  for (double& value : row) {
    value /= sum;
  }
  return true;
}

bool ParseDfpnProb(std::string_view text, DfpnProbabilities& prob) {
  if (!ValidateDfpnKeys(text, "dfpn_plus_random")) {
    return false;
  }
  const std::string s{text};
  const std::regex pair_re(R"pair("([a-zA-Z_]+)"\s*:\s*\[([^\]]*)\]\s*(?:,|$))pair");  // NOLINT
  std::array<bool, kDfpnParameterMetadata.size()> found{};
  for (std::sregex_iterator it(s.begin(), s.end(), pair_re), end; it != end; ++it) {
    const auto key = (*it)[1].str();
    const auto index = FindDfpnParam(key);
    if (index == kDfpnParameterMetadata.size()) {
      continue;
    }
    std::array<double, 3> row{};
    if (found[index] || !ParseArray((*it)[2].str(), row) || !NormalizeProbabilityRow(row)) {
      return false;
    }
    found[index] = true;
    prob[index] = row;
  }
  return std::all_of(found.begin(), found.end(), [](bool value) { return value; });
}
// NOLINTEND(cppcoreguidelines-pro-bounds-constant-array-index)

bool ExtractUnique(std::string_view text, const std::regex& pattern, std::string& out, bool required, bool& found) {
  const std::string s{text};
  const std::sregex_iterator begin(s.begin(), s.end(), pattern);
  const std::sregex_iterator end;
  if (begin == end) {
    found = false;
    return !required;
  }
  const auto next = std::next(begin);
  if (next != end) {
    return false;
  }
  found = true;
  out = (*begin)[1].str();
  return true;
}

bool ValidateMean(const std::array<double, 16>& values) {
  return std::all_of(values.begin(), values.end(), [](double value) {
    return IsFinite(value) && value >= std::numeric_limits<int>::min() && value <= std::numeric_limits<int>::max();
  });
}

bool ValidatePtValues(const std::array<int, 16>& values) {
  return IsSafePtValues(values);
}

bool ValidateStddev(const std::array<double, 16>& values) {
  return std::all_of(values.begin(), values.end(), [](double value) {
    return IsFinite(value) && value >= 0.0 && value <= std::numeric_limits<int>::max();
  });
}

bool SetDfpnRandomThreadProfile(std::string_view profile, EvaluationParameterSnapshot& parameters) {
  if (profile.size() >= parameters.dfpn_random_thread_profile.size()) {
    std::cerr << "dfpn_random_thread_profile is too long: " << profile.size() << std::endl;
    return false;
  }
  if (std::find(kDfpnRandomThreadProfiles.begin(), kDfpnRandomThreadProfiles.end(), profile) ==
      kDfpnRandomThreadProfiles.end()) {
    std::cerr << "Unknown dfpn_random_thread_profile: " << profile << std::endl;
    return false;
  }
  parameters.dfpn_random_thread_profile.fill('\0');
  std::copy(profile.begin(), profile.end(), parameters.dfpn_random_thread_profile.begin());
  return true;
}

/// JSON の最上位に置けるキーとその値の型。キーを足すときはここに 1 行足し、`LoadAndValidate()` で値を読む。
struct KnownKey {
  std::string_view name;
  JsonKind kind;
};

constexpr std::array<KnownKey, 6> kKnownKeys{{
    {"pt_values", JsonKind::kArray},
    {"dfpn_plus", JsonKind::kObject},
    {"pt_random_mean", JsonKind::kArray},
    {"pt_random_stddev", JsonKind::kArray},
    {"dfpn_plus_random", JsonKind::kObject},
    {"dfpn_random_thread_profile", JsonKind::kString},
}};

std::optional<JsonKind> ExpectedKind(std::string_view name) {
  for (const auto& known : kKnownKeys) {
    if (known.name == name) {
      return known.kind;
    }
  }
  return SettingKeyKind(name);
}

/// 未知のキーと型の違うキーを警告する。警告だけで、読み込みの成否は変えない。
void WarnUnexpectedKeys(std::string_view text) {
  for (const auto& key : ScanTopLevelKeys(text)) {
    const auto expected = ExpectedKind(key.name);
    if (!expected) {
      std::cerr << "Unknown search parameter key (ignored): " << key.name << std::endl;
    } else if (*expected != key.kind) {
      std::cerr << "Unexpected value type for search parameter key: " << key.name << std::endl;
    }
  }
}

bool IsEvaluationKey(std::string_view name) {
  return std::any_of(kKnownKeys.begin(), kKnownKeys.end(),
                     [name](const KnownKey& known) { return known.name == name; });
}

bool IsSettingKey(std::string_view name) {
  return !IsEvaluationKey(name) && SettingKeyKind(name).has_value();
}

/// 評価パラメータのキーを 1 つも持たず、設定キーだけを持つか。そうなら評価パラメータは既定値のまま読み込み成功とする。
/// 評価パラメータのキーが 1 つでもあれば、従来どおり `pt_values` と `dfpn_plus` を必須とする。
bool IsSettingsOnly(std::string_view text) {
  bool has_setting = false;
  for (const auto& key : ScanTopLevelKeys(text)) {
    if (IsEvaluationKey(key.name)) {
      return false;
    }
    has_setting = has_setting || IsSettingKey(key.name);
  }
  return has_setting;
}

bool LoadAndValidate(std::string_view text, EvaluationParameterSnapshot& parameters) {
  WarnUnexpectedKeys(text);
  if (IsSettingsOnly(text)) {
    return true;
  }
  std::string value;
  bool found = false;
  if (!ExtractUnique(text, std::regex(R"pt("pt_values"\s*:\s*\[([^\]]*)\])pt"), value, true, found) ||
      !ParseArray(value, parameters.pt_values) || !ValidatePtValues(parameters.pt_values)) {
    return false;
  }

  if (!ExtractUnique(text, std::regex(R"dfpn("dfpn_plus"\s*:\s*\{([^}]*)\})dfpn"), value, true, found) ||
      !ParseDfpnPlus(value, parameters.dfpn_plus) || !IsSafeDfpnPlusParameters(parameters.dfpn_plus)) {
    return false;
  }

  value.clear();
  if (!ExtractUnique(text, std::regex(R"ptm("pt_random_mean"\s*:\s*\[([^\]]*)\])ptm"), value, false, found)) {
    return false;
  }
  if (found && (!ParseArray(value, parameters.pt_rand_mean) || !ValidateMean(parameters.pt_rand_mean))) {
    return false;
  }

  value.clear();
  if (!ExtractUnique(text, std::regex(R"pts("pt_random_stddev"\s*:\s*\[([^\]]*)\])pts"), value, false, found)) {
    return false;
  }
  if (found && (!ParseArray(value, parameters.pt_rand_stddev) || !ValidateStddev(parameters.pt_rand_stddev))) {
    return false;
  }

  value.clear();
  if (!ExtractUnique(text, std::regex(R"dfpnr("dfpn_plus_random"\s*:\s*\{([^}]*)\})dfpnr"), value, false, found)) {
    return false;
  }
  if (found && !ParseDfpnProb(value, parameters.dfpn_prob)) {
    return false;
  }

  value.clear();
  if (!ExtractUnique(text, std::regex(R"dfpnp("dfpn_random_thread_profile"\s*:\s*"([^"]*)")dfpnp"), value, false,
                     found)) {
    return false;
  }
  if (found && !SetDfpnRandomThreadProfile(value, parameters)) {
    return false;
  }

  return true;
}

}  // namespace

bool LoadEvaluationParametersFromFile(std::string_view path) {
  EvaluationParameterSnapshot parameters{};
  if (path.empty()) {
    g_evaluation_parameters = parameters;
    return true;
  }

  std::ifstream ifs(std::string{path});
  if (!ifs) {
    std::cerr << "Failed to open parameter file: " << path << std::endl;
    g_evaluation_parameters = parameters;
    return false;
  }

  const std::string text((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
  if (!LoadAndValidate(text, parameters)) {
    std::cerr << "Invalid parameter file: " << path << std::endl;
    g_evaluation_parameters = EvaluationParameterSnapshot{};
    return false;
  }

  g_evaluation_parameters = parameters;
  return true;
}

}  // namespace komori::search
// NOLINTEND(cppcoreguidelines-avoid-magic-numbers)
