#include "komori/ui/usi/usi_options.hpp"

#include "komori/search/params/evaluation_parameters.hpp"

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers)
namespace komori::ui::usi {
namespace detail {

const DefaultOrderedMap<std::string, ScoreCalculationMethod>& ScoreCalculationOption() {
  static const DefaultOrderedMap<std::string, ScoreCalculationMethod> kOption{
      "Ponanza",
      {
          {"None", ScoreCalculationMethod::kNone},
          {"Dn", ScoreCalculationMethod::kDn},
          {"MinusPn", ScoreCalculationMethod::kMinusPn},
          {"Ponanza", ScoreCalculationMethod::kPonanza},
      },
  };
  return kOption;
}

const DefaultOrderedMap<std::string, PvModeChoice>& PvModeOption() {
  static const DefaultOrderedMap<std::string, PvModeChoice> kOption{
      "Quality",
      {
          {"Off", {false, true}},
          {"Fast", {true, false}},
          {"Quality", {true, true}},
      },
  };
  return kOption;
}

}  // namespace detail

namespace {
constexpr std::int64_t kMaxPvConstructionIteration = 1000000;
// upstream の下限 1 MB は使わない。wasm/adapter.cpp の kHashMinMb と揃える。
constexpr std::int64_t kHashMinMb = 16;
// 置換表は確保した分の全頁に触れるので、メモリの少ない端末では小さくする。
#ifdef __ANDROID__
constexpr std::int64_t kHashDefaultMb = 256;
#else
constexpr std::int64_t kHashDefaultMb = 2048;
#endif
constexpr std::int64_t kHashMaxMb = Is64Bit ? 33554432 : 2048;
}  // namespace

void InitializeMap(USI::OptionsMap& o) {
  o["USI_Hash"].overwrite(USI::Option(kHashDefaultMb, kHashMinMb, kHashMaxMb));
  o["NodesLimit"] << USI::Option(0, 0, INT64_MAX);
  o["PvInterval"] << USI::Option(1000, 0, INT64_MAX);
  o["PvMode"] << USI::Option(detail::PvModeOption().Keys(), detail::PvModeOption().DefaultKey());
  o["PvConstructionIteration"] << USI::Option(4, 0, kMaxPvConstructionIteration);
  o["PvRedundantInterposition"] << USI::Option(true);
  o["SearchParameterFile"] << USI::Option("");

  o["ScoreCalculation"] << USI::Option(detail::ScoreCalculationOption().Keys(),
                                       detail::ScoreCalculationOption().DefaultKey());
  o["RootIsAndNodeIfChecked"] << USI::Option(true);
}

namespace {

template <typename V>
V ReadChoice(const USI::OptionsMap& o,
             const char* name,
             const detail::DefaultOrderedMap<std::string, V>& map,
             std::vector<std::string>* warnings) {
  const auto value = ReadString(o, name);
  if (!map.Contains(value) && warnings != nullptr) {
    warnings->push_back("Unknown value for option " + std::string{name} + " (default used): " + value);
  }
  return map.Get(value);
}

}  // namespace

std::optional<search::EngineOption> ParseEngineOption(const USI::OptionsMap& o, std::vector<std::string>* warnings) {
  search::EngineOption option{};

  option.hash_mb = ReadInteger(o, "USI_Hash");
  option.threads = ReadInteger<std::uint32_t>(o, "Threads");
  option.multi_pv = ReadInteger<std::uint32_t>(o, "MultiPV");

  option.node_limit = ReadInteger<std::uint64_t>(o, "NodesLimit");
  if (option.node_limit == 0) {
    option.node_limit = std::numeric_limits<std::uint64_t>::max();
  }
  option.pv_interval_ms = ReadInteger<std::uint64_t>(o, "PvInterval");
  option.score_calculation = ReadChoice(o, "ScoreCalculation", detail::ScoreCalculationOption(), warnings);
  option.search_parameter_file = ReadString(o, "SearchParameterFile");
  option.pv_construction_iteration = ReadInteger<std::uint32_t>(o, "PvConstructionIteration");
  const auto pv_mode = ReadChoice(o, "PvMode", detail::PvModeOption(), warnings);
  option.enable_final_pv_construction = pv_mode.final_construction;
  option.enable_pv_validation = pv_mode.validation;
  option.enable_pv_redundant_interposition = ReadInteger<bool>(o, "PvRedundantInterposition");
  option.enable_pv_length_first = true;
  option.root_is_and_node_if_checked = ReadInteger<bool>(o, "RootIsAndNodeIfChecked");

  search::LoadSearchSettings(option.search_parameter_file, option, warnings);

  if (option.Verify()) {
    return option;
  }
  return std::nullopt;
}

}  // namespace komori::ui::usi
// NOLINTEND(cppcoreguidelines-avoid-magic-numbers)
