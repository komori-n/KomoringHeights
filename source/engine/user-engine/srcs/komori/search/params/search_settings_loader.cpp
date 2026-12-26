#include <algorithm>
#include <array>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "komori/search/params/engine_option.hpp"
#include "komori/search/params/search_parameter_json.hpp"

namespace komori::search {
namespace {

using detail::JsonKind;
using detail::ScanTopLevelKeys;
using detail::TopLevelKey;

bool IsUnsignedInteger(std::string_view text) {
  return !text.empty() && std::all_of(text.begin(), text.end(), [](char c) { return c >= '0' && c <= '9'; });
}

void AddWarning(std::vector<std::string>* warnings, std::string message) {
  if (warnings != nullptr) {
    warnings->push_back(std::move(message));
  }
}

// 型の検査は呼び出し側が済ませているので、各関数は値の中身だけを見る。
using ApplyFn = bool (*)(const TopLevelKey& key, EngineOption& option);

struct SettingKey {
  std::string_view name;
  JsonKind kind;
  ApplyFn apply;
};

template <bool EngineOption::* Member>
bool ApplyBool(const TopLevelKey& key, EngineOption& option) {
  if (key.value != "true" && key.value != "false") {
    return false;
  }
  option.*Member = key.value == "true";
  return true;
}

template <bool DiagnosticSettings::* Member>
bool ApplyDiagBool(const TopLevelKey& key, EngineOption& option) {
  if (key.value != "true" && key.value != "false") {
    return false;
  }
  option.diag.*Member = key.value == "true";
  return true;
}

/// 数値キーは符号なし整数だけを受け付け、文字列として保持する。
template <std::optional<std::string> DiagnosticSettings::* Member, bool kNumeric>
bool ApplyDiagText(const TopLevelKey& key, EngineOption& option) {
  if (kNumeric && !IsUnsignedInteger(key.value)) {
    return false;
  }
  option.diag.*Member = key.value;
  return true;
}

template <std::uint32_t EngineOption::* Member>
bool ApplyUnsigned(const TopLevelKey& key, EngineOption& option) {
  if (!IsUnsignedInteger(key.value) || key.value.size() > 4) {
    return false;
  }
  option.*Member = static_cast<std::uint32_t>(std::stoul(key.value));
  return true;
}

bool ApplyDiagRootRetSqReads(const TopLevelKey& key, EngineOption& option) {
  // 19 桁までなら std::uint64_t に収まる。
  if (!IsUnsignedInteger(key.value) || key.value.size() > 19) {
    return false;
  }
  option.diag.root_retsq_reads = std::stoull(key.value);
  return true;
}

/// 設定キーの正本。キーを足すときはここだけを変える。
constexpr std::array<SettingKey, 18> kSettingKeys{{
    {"diag_debug_output", JsonKind::kBool, &ApplyDiagBool<&DiagnosticSettings::debug_output>},
    {"diag_pv_trace", JsonKind::kBool, &ApplyDiagBool<&DiagnosticSettings::pv_trace>},
    {"diag_pv_disable_fail_safe", JsonKind::kBool, &ApplyDiagBool<&DiagnosticSettings::pv_disable_fail_safe>},
    {"diag_pv_disable_proof_cycle_repair", JsonKind::kBool,
     &ApplyDiagBool<&DiagnosticSettings::pv_disable_proof_cycle_repair>},
    {"diag_pv_capture_user_result", JsonKind::kBool, &ApplyDiagBool<&DiagnosticSettings::pv_capture_user_result>},
    {"diag_pv_work_limits", JsonKind::kString, &ApplyDiagText<&DiagnosticSettings::pv_work_limits, false>},
    {"diag_pv_capture", JsonKind::kString, &ApplyDiagText<&DiagnosticSettings::pv_capture, false>},
    {"diag_pv_capture_version", JsonKind::kNumber, &ApplyDiagText<&DiagnosticSettings::pv_capture_version, true>},
    {"diag_pv_fixture_pndn_step", JsonKind::kNumber, &ApplyDiagText<&DiagnosticSettings::pv_fixture_pndn_step, true>},
    {"diag_pv_fixture_spill_flags", JsonKind::kString,
     &ApplyDiagText<&DiagnosticSettings::pv_fixture_spill_flags, false>},
    {"diag_root_retsq_reads", JsonKind::kNumber, &ApplyDiagRootRetSqReads},
    {"pv_length_first", JsonKind::kBool, &ApplyBool<&EngineOption::enable_pv_length_first>},
    {"pv_certified_repair", JsonKind::kBool, &ApplyBool<&EngineOption::enable_pv_certified_repair>},
    {"root_retsq_line", JsonKind::kBool, &ApplyBool<&EngineOption::enable_root_retsq_line>},
    {"pv_iteration_extend_max", JsonKind::kNumber, &ApplyUnsigned<&EngineOption::pv_iteration_extend_max>},
    {"pre_pv_proof_factor", JsonKind::kNumber, &ApplyUnsigned<&EngineOption::pre_pv_proof_factor>},
    {"tca_reset_min_depth", JsonKind::kNumber, &ApplyUnsigned<&EngineOption::tca_reset_min_depth>},
    {"lazy_phi_open_units", JsonKind::kNumber, &ApplyUnsigned<&EngineOption::lazy_phi_open_units>},
}};
// 要素数が初期化子より多いと、名前が空で apply が nullptr の要素が末尾に残る。
static_assert(kSettingKeys.back().apply != nullptr);

const SettingKey* FindSettingKey(std::string_view name) {
  const auto it = std::find_if(kSettingKeys.begin(), kSettingKeys.end(), [&](const auto& k) { return k.name == name; });
  return it == kSettingKeys.end() ? nullptr : &*it;
}

}  // namespace

void LoadSearchSettings(std::string_view path, EngineOption& option, std::vector<std::string>* warnings) {
  if (path.empty()) {
    return;
  }
  std::ifstream ifs(std::string{path});
  if (!ifs) {
    return;  // 読めないことは LoadEvaluationParametersFromFile() が報告する。
  }
  const std::string text((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
  for (const auto& key : ScanTopLevelKeys(text)) {
    const auto* known = FindSettingKey(key.name);
    if (known == nullptr) {
      continue;
    }
    if (key.kind != known->kind || !known->apply(key, option)) {
      AddWarning(warnings, "Invalid value for search parameter key (ignored): " + key.name);
    }
  }
}

namespace detail {

std::optional<JsonKind> SettingKeyKind(std::string_view name) {
  const auto* known = FindSettingKey(name);
  return known == nullptr ? std::nullopt : std::optional<JsonKind>{known->kind};
}

}  // namespace detail

}  // namespace komori::search
