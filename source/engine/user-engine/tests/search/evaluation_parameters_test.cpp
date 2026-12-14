#include "komori/search/params/evaluation_parameters.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <unistd.h>

#include "komori/search/params/evaluation_parameters_default.hpp"

namespace fs = std::filesystem;

namespace komori::search {
namespace {

class TempParameterFile {
 public:
  explicit TempParameterFile(std::string_view contents) {
    static std::uint64_t serial = 0;
    path_ = fs::temp_directory_path() /
            ("eval_param_test_" + std::to_string(::getpid()) + "_" + std::to_string(++serial) + ".json");
    std::ofstream ofs(path_);
    ofs << contents;
  }

  ~TempParameterFile() { fs::remove(path_); }

  std::string Path() const { return path_.string(); }

 private:
  fs::path path_;
};

std::string ValidJson(std::string_view profile = "flat", std::string_view probability = "[0,1,0]") {
  std::ostringstream json;
  json << R"({"pt_values":[1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16],)"
       << R"("pt_random_mean":[0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0],)"
       << R"("pt_random_stddev":[0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0],)" << R"("dfpn_plus":{)";
  for (std::size_t i = 0; i < kDfpnParameterMetadata.size(); ++i) {
    json << (i == 0 ? "" : ",") << '"' << kDfpnParameterMetadata[i].json_name << "\":" << i % 10 + 1;
  }
  json << R"(},"dfpn_plus_random":{)";
  for (std::size_t i = 0; i < kDfpnParameterMetadata.size(); ++i) {
    json << (i == 0 ? "" : ",") << '"' << kDfpnParameterMetadata[i].json_name << '"' << ':' << probability;
  }
  json << R"(},"dfpn_random_thread_profile":")" << profile << R"("})";
  return json.str();
}

std::string ReplaceOnce(std::string text, std::string_view from, std::string_view to) {
  const auto pos = text.find(from);
  EXPECT_NE(pos, std::string::npos);
  if (pos != std::string::npos) {
    text.replace(pos, from.size(), to);
  }
  return text;
}

std::array<PnDn, 15> CurrentDfpnValues() {
  std::array<PnDn, 15> values{};
  for (std::size_t i = 0; i < values.size(); ++i) {
    values[i] = detail::tl_dfpn_plus_parameters.*(kDfpnParameterMetadata[i].member);
  }
  return values;
}

void ExpectInvalid(std::string_view json) {
  TempParameterFile file{json};
  EXPECT_FALSE(LoadEvaluationParametersFromFile(file.Path()));
  EXPECT_EQ(g_evaluation_parameters.pt_values, detail::kDefaultPtValues);
}

void ExpectInvalidWithDiagnostic(std::string_view json, std::string_view expected_diagnostic) {
  TempParameterFile file{json};
  testing::internal::CaptureStderr();
  const bool loaded = LoadEvaluationParametersFromFile(file.Path());
  const std::string diagnostic = testing::internal::GetCapturedStderr();

  EXPECT_FALSE(loaded);
  EXPECT_NE(diagnostic.find(expected_diagnostic), std::string::npos) << diagnostic;
}

class EvaluationParametersTest : public ::testing::Test {
 protected:
  void SetUp() override { ASSERT_TRUE(LoadEvaluationParametersFromFile("")); }
  void TearDown() override { ASSERT_TRUE(LoadEvaluationParametersFromFile("")); }
};

TEST_F(EvaluationParametersTest, LoadsValidatedSnapshot) {
  TempParameterFile file{ValidJson()};

  ASSERT_TRUE(LoadEvaluationParametersFromFile(file.Path()));
  InitEvaluationParameters(0);

  EXPECT_EQ(detail::tl_pt_values.front(), 1);
  EXPECT_EQ(detail::tl_pt_values.back(), 16);
  EXPECT_EQ(detail::tl_dfpn_plus_parameters.or_pn_base, 1U);
  EXPECT_EQ(detail::tl_dfpn_plus_parameters.and_bad_dn, 5U);
  EXPECT_STREQ(g_evaluation_parameters.dfpn_random_thread_profile.data(), "flat");
}

std::string LoadAndCaptureStderr(std::string_view json, bool expected_loaded) {
  TempParameterFile file{json};
  testing::internal::CaptureStderr();
  const bool loaded = LoadEvaluationParametersFromFile(file.Path());
  std::string diagnostic = testing::internal::GetCapturedStderr();
  EXPECT_EQ(loaded, expected_loaded) << diagnostic;
  return diagnostic;
}

TEST_F(EvaluationParametersTest, WarnsAboutUnknownTopLevelKeyAndStillLoads) {
  const auto json = ReplaceOnce(ValidJson(), R"({"pt_values")", R"({"no_such_key":true,"pt_values")");

  const auto diagnostic = LoadAndCaptureStderr(json, true);

  EXPECT_NE(diagnostic.find("Unknown search parameter key (ignored): no_such_key"), std::string::npos) << diagnostic;
  EXPECT_EQ(g_evaluation_parameters.pt_values.front(), 1);
}

TEST_F(EvaluationParametersTest, DoesNotWarnForKnownKeysOrNestedKeys) {
  EXPECT_EQ(LoadAndCaptureStderr(ValidJson(), true), "");
}

TEST_F(EvaluationParametersTest, UnknownKeyInsideStringOrNestedValueIsNotTopLevelKey) {
  const auto json = ReplaceOnce(ValidJson(), R"({"pt_values")", R"({"note":"\"fake\":1","pt_values")");

  const auto diagnostic = LoadAndCaptureStderr(json, true);

  EXPECT_NE(diagnostic.find("Unknown search parameter key (ignored): note"), std::string::npos) << diagnostic;
  EXPECT_EQ(diagnostic.find("fake"), std::string::npos) << diagnostic;
}

TEST_F(EvaluationParametersTest, WarnsAboutValueTypeMismatchOfOptionalKey) {
  const auto json =
      ReplaceOnce(ValidJson(), R"("dfpn_random_thread_profile":"flat")", R"("dfpn_random_thread_profile":1)");

  const auto diagnostic = LoadAndCaptureStderr(json, true);

  EXPECT_NE(diagnostic.find("Unexpected value type for search parameter key: dfpn_random_thread_profile"),
            std::string::npos)
      << diagnostic;
}

TEST_F(EvaluationParametersTest, AcceptsSettingsOnlyFileWithoutEvaluationKeys) {
  // 設定キーだけのファイルは、評価パラメータを既定値のまま読み込み成功とする。
  const auto diagnostic = LoadAndCaptureStderr(R"({"diag_pv_trace": true, "pv_length_first": true})", true);

  EXPECT_EQ(diagnostic, "");
  EXPECT_EQ(g_evaluation_parameters.pt_values, detail::kDefaultPtValues);
  EXPECT_EQ(g_evaluation_parameters.dfpn_plus.and_bad_dn, detail::kDefaultDfpnPlusParameters.and_bad_dn);
}

TEST_F(EvaluationParametersTest, SettingsOnlyFileStillWarnsAboutUnknownKeys) {
  const auto diagnostic = LoadAndCaptureStderr(R"({"diag_pv_trace": true, "no_such_key": 1})", true);

  EXPECT_NE(diagnostic.find("Unknown search parameter key (ignored): no_such_key"), std::string::npos) << diagnostic;
}

TEST_F(EvaluationParametersTest, SettingsKeysDoNotChangeEvaluationParameterResult) {
  const auto with_settings = ReplaceOnce(ValidJson(), R"({"pt_values")", R"({"diag_pv_trace":true,"pt_values")");

  EXPECT_EQ(LoadAndCaptureStderr(with_settings, true), "");

  EXPECT_EQ(g_evaluation_parameters.pt_values.front(), 1);
}

TEST_F(EvaluationParametersTest, EvaluationKeysStillRequireBothPtValuesAndDfpnPlus) {
  // 評価パラメータのキーを書くなら、従来どおり pt_values と dfpn_plus は必須。設定キーを足しても緩和しない。
  ExpectInvalid(R"({"diag_pv_trace": true, "pt_values":[1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16]})");
  ExpectInvalid(R"({"diag_pv_trace": true, "dfpn_random_thread_profile":"flat"})");
}

TEST_F(EvaluationParametersTest, EmptyOrUnrelatedObjectIsStillInvalid) {
  ExpectInvalid("{}");
  ExpectInvalid(R"({"no_such_key": 1})");
  ExpectInvalid("not json");
}

TEST_F(EvaluationParametersTest, LoadsEveryDfpnRandomThreadProfile) {
  for (const auto profile : kDfpnRandomThreadProfiles) {
    SCOPED_TRACE(std::string{profile});
    TempParameterFile file{ValidJson(profile)};

    ASSERT_TRUE(LoadEvaluationParametersFromFile(file.Path()));
    EXPECT_STREQ(g_evaluation_parameters.dfpn_random_thread_profile.data(), profile.data());
  }
}

TEST_F(EvaluationParametersTest, LoadsRequiredBlocksWithRandomDefaults) {
  std::ostringstream json;
  json << R"({"pt_values":[1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16],"dfpn_plus":{)";
  for (std::size_t i = 0; i < kDfpnParameterMetadata.size(); ++i) {
    json << (i == 0 ? "" : ",") << '"' << kDfpnParameterMetadata[i].json_name << "\":" << i + 1;
  }
  json << "}}";
  TempParameterFile file{json.str()};

  ASSERT_TRUE(LoadEvaluationParametersFromFile(file.Path()));

  EXPECT_EQ(g_evaluation_parameters.pt_rand_mean, kDefaultPtRandMean);
  EXPECT_EQ(g_evaluation_parameters.pt_rand_stddev, kDefaultPtRandStddev);
  EXPECT_EQ(g_evaluation_parameters.dfpn_prob, kDefaultDfpnProb);
}

TEST_F(EvaluationParametersTest, RejectsWrongArrayLengthsAndConversions) {
  const std::vector<std::pair<std::string, std::string>> cases = {
      {"short pt_values", ReplaceOnce(ValidJson(), "1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16", "1,2,3")},
      {"long pt_values",
       ReplaceOnce(ValidJson(), "1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16", "1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17")},
      {"invalid pt_values", ReplaceOnce(ValidJson(), "[1,2,3,4", "[x,2,3,4")},
      {"overflow pt_values", ReplaceOnce(ValidJson(), "[1,2,3,4", "[999999999999999999999,2,3,4")},
      {"short mean",
       ReplaceOnce(ValidJson(), R"("pt_random_mean":[0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0])", R"("pt_random_mean":[0])")},
      {"short probability row", ReplaceOnce(ValidJson(), R"("or_pn_base":[0,1,0])", R"("or_pn_base":[0,1])")},
      {"long probability row", ReplaceOnce(ValidJson(), R"("or_pn_base":[0,1,0])", R"("or_pn_base":[0,1,0,0])")},
  };

  for (const auto& [name, json] : cases) {
    SCOPED_TRACE(name);
    ExpectInvalid(json);
  }
}

TEST_F(EvaluationParametersTest, RequiresEachDfpnKeyExactlyOnce) {
  const std::vector<std::pair<std::string, std::string>> cases = {
      {"missing", ReplaceOnce(ValidJson(), R"("or_pn_base":1,)", "")},
      {"duplicate", ReplaceOnce(ValidJson(), R"("or_pn_base":1,)", R"("or_pn_base":1,"or_pn_base":1,)")},
  };

  for (const auto& [name, json] : cases) {
    SCOPED_TRACE(name);
    ExpectInvalid(json);
  }
}

TEST_F(EvaluationParametersTest, RejectsUnknownDfpnKeysWithDiagnostic) {
  const std::vector<std::pair<std::string, std::string>> cases = {
      {"dfpn_plus", ReplaceOnce(ValidJson(), R"("dfpn_plus":{)", R"("dfpn_plus":{"misspelled":0,)")},
      {"dfpn_plus_random",
       ReplaceOnce(ValidJson(), R"("dfpn_plus_random":{)", R"("dfpn_plus_random":{"misspelled":[0,1,0],)")},
  };

  for (const auto& [block, json] : cases) {
    SCOPED_TRACE(block);
    ExpectInvalidWithDiagnostic(json, "Unknown " + block + " key: misspelled");
  }
}

TEST_F(EvaluationParametersTest, RejectsUnknownAndLongDfpnProfilesWithDiagnostic) {
  ExpectInvalidWithDiagnostic(ValidJson("misspelled"), "Unknown dfpn_random_thread_profile: misspelled");
  ExpectInvalidWithDiagnostic(ValidJson(std::string(kDfpnRandomThreadProfileCapacity, 'x')),
                              "dfpn_random_thread_profile is too long");
}

TEST_F(EvaluationParametersTest, RejectsOutOfRangeAndNonFiniteValues) {
  const auto too_large_dfpn = std::to_string(static_cast<std::uint64_t>(kInfinitePnDn) + 1);
  const std::vector<std::pair<std::string, std::string>> cases = {
      {"negative dfpn", ReplaceOnce(ValidJson(), R"("or_pn_base":1)", R"("or_pn_base":-1)")},
      {"zero dfpn", ReplaceOnce(ValidJson(), R"("or_defense":3)", R"("or_defense":0)")},
      {"large dfpn", ReplaceOnce(ValidJson(), R"("or_pn_base":1)", "\"or_pn_base\":" + too_large_dfpn)},
      {"non-finite mean", ReplaceOnce(ValidJson(), R"("pt_random_mean":[0,)", R"("pt_random_mean":[1e9999,)")},
      {"negative stddev", ReplaceOnce(ValidJson(), R"("pt_random_stddev":[0,)", R"("pt_random_stddev":[-1,)")},
      {"non-finite stddev", ReplaceOnce(ValidJson(), R"("pt_random_stddev":[0,)", R"("pt_random_stddev":[1e9999,)")},
  };

  for (const auto& [name, json] : cases) {
    SCOPED_TRACE(name);
    ExpectInvalid(json);
  }
}

TEST_F(EvaluationParametersTest, RejectsUnsafeDfpnInitialValuesAndOrOverflow) {
  const auto infinite = std::to_string(kInfinitePnDn);
  const auto cases = std::vector<std::pair<std::string, std::string>>{
      {"zero and initial value", ReplaceOnce(ValidJson(), R"("and_capture_pn":8)", R"("and_capture_pn":0)")},
      {"sentinel and initial value",
       ReplaceOnce(ValidJson(), R"("and_capture_pn":8)", "\"and_capture_pn\":" + infinite)},
      {"zero or initial value", ReplaceOnce(ValidJson(), R"("or_pn_base":1)", R"("or_pn_base":0)")},
      {"sentinel or initial value", ReplaceOnce(ValidJson(), R"("or_pn_base":1)", "\"or_pn_base\":" + infinite)},
      {"or pn addition overflow",
       ReplaceOnce(ReplaceOnce(ReplaceOnce(ReplaceOnce(ValidJson(), R"("or_pn_base":1)",
                                                       "\"or_pn_base\":" + std::to_string(kInfinitePnDn - 1)),
                                           R"("or_defense":3)", R"("or_defense":1)"),
                               R"("or_capture_others":6)", R"("or_capture_others":1)"),
                   R"("or_others":7)", R"("or_others":1)")},
      {"or dn addition overflow",
       ReplaceOnce(ReplaceOnce(ReplaceOnce(ValidJson(), R"("or_dn_base":2)",
                                           "\"or_dn_base\":" + std::to_string(kInfinitePnDn - 1)),
                               R"("or_support":4)", R"("or_support":1)"),
                   R"("or_capture_gold_silver":5)", R"("or_capture_gold_silver":1)")},
  };

  for (const auto& [name, json] : cases) {
    SCOPED_TRACE(name);
    ExpectInvalid(json);
  }
}

TEST_F(EvaluationParametersTest, AcceptsMaximumSafeOrInitialValues) {
  auto json = ValidJson();
  json = ReplaceOnce(json, R"("or_pn_base":1)", "\"or_pn_base\":" + std::to_string(kInfinitePnDn - 3));
  json = ReplaceOnce(json, R"("or_dn_base":2)", "\"or_dn_base\":" + std::to_string(kInfinitePnDn - 3));
  json = ReplaceOnce(json, R"("or_defense":3)", R"("or_defense":1)");
  json = ReplaceOnce(json, R"("or_support":4)", R"("or_support":1)");
  json = ReplaceOnce(json, R"("or_capture_gold_silver":5)", R"("or_capture_gold_silver":1)");
  json = ReplaceOnce(json, R"("or_capture_others":6)", R"("or_capture_others":1)");
  json = ReplaceOnce(json, R"("or_others":7)", R"("or_others":1)");

  TempParameterFile file{json};
  EXPECT_TRUE(LoadEvaluationParametersFromFile(file.Path()));
  EXPECT_TRUE(IsSafeDfpnPlusParameters(g_evaluation_parameters.dfpn_plus));
}

TEST_F(EvaluationParametersTest, RejectsUnsafePtValues) {
  const std::vector<std::pair<std::string, std::string>> cases = {
      {"int min", ReplaceOnce(ValidJson(), R"("pt_values":[1,)",
                              "\"pt_values\":[" + std::to_string(std::numeric_limits<int>::min()) + ",")},
      {"below safe lower bound",
       ReplaceOnce(ValidJson(), R"("pt_values":[1,)",
                   "\"pt_values\":[" + std::to_string(detail::kEvaluateRoughlyMinPtValue - 1) + ",")},
  };

  for (const auto& [name, json] : cases) {
    SCOPED_TRACE(name);
    ExpectInvalid(json);
  }
}

TEST_F(EvaluationParametersTest, AcceptsPtValueSafetyBoundaries) {
  auto json = ValidJson();
  json = ReplaceOnce(json, R"("pt_values":[1,)",
                     "\"pt_values\":[" + std::to_string(detail::kEvaluateRoughlyMinPtValue) + ",");
  json = ReplaceOnce(json, R"(15,16],)",
                     std::to_string(detail::kEvaluateRoughlyMaxPtValue - 1) + "," +
                         std::to_string(detail::kEvaluateRoughlyMaxPtValue) + "],");

  TempParameterFile file{json};
  ASSERT_TRUE(LoadEvaluationParametersFromFile(file.Path()));
  InitEvaluationParameters(0);

  EXPECT_EQ(detail::tl_pt_values.front(), detail::kEvaluateRoughlyMinPtValue);
  EXPECT_EQ(detail::tl_pt_values.back(), detail::kEvaluateRoughlyMaxPtValue);
}

TEST_F(EvaluationParametersTest, RandomizedPtValuesStayWithinSafeRange) {
  auto json = ValidJson();
  json = ReplaceOnce(json, R"("pt_values":[1,)",
                     "\"pt_values\":[" + std::to_string(detail::kEvaluateRoughlyMinPtValue) + ",");
  json = ReplaceOnce(json, R"("pt_random_mean":[0,)",
                     "\"pt_random_mean\":[" + std::to_string(std::numeric_limits<int>::min() + 1) + ",");

  TempParameterFile file{json};
  ASSERT_TRUE(LoadEvaluationParametersFromFile(file.Path()));
  InitEvaluationParameters(1);

  EXPECT_EQ(detail::tl_pt_values.front(), detail::kEvaluateRoughlyMinPtValue);
  EXPECT_TRUE(IsSafePtValues(detail::tl_pt_values));
}

TEST_F(EvaluationParametersTest, RandomizedDfpnValuesStayWithinSafeRange) {
  const auto json =
      ReplaceOnce(ValidJson(), R"("and_capture_pn":8)", "\"and_capture_pn\":" + std::to_string(kInfinitePnDn - 1));
  TempParameterFile file{json};
  ASSERT_TRUE(LoadEvaluationParametersFromFile(file.Path()));

  InitEvaluationParameters(0);
  EXPECT_EQ(detail::tl_dfpn_plus_parameters.and_capture_pn, kInfinitePnDn - 1);
  EXPECT_TRUE(IsSafeDfpnPlusParameters(detail::tl_dfpn_plus_parameters));

  InitEvaluationParameters(1);
  EXPECT_EQ(detail::tl_dfpn_plus_parameters.and_capture_pn, kInfinitePnDn - 1);
  EXPECT_TRUE(IsSafeDfpnPlusParameters(detail::tl_dfpn_plus_parameters));
}

TEST_F(EvaluationParametersTest, RejectsInvalidProbabilities) {
  const std::vector<std::pair<std::string, std::string>> cases = {
      {"negative", ReplaceOnce(ValidJson(), R"("or_pn_base":[0,1,0])", R"("or_pn_base":[-1,1,0])")},
      {"non-finite", ReplaceOnce(ValidJson(), R"("or_pn_base":[0,1,0])", R"("or_pn_base":[0,1e9999,0])")},
      {"zero sum", ReplaceOnce(ValidJson(), R"("or_pn_base":[0,1,0])", R"("or_pn_base":[0,0,0])")},
  };

  for (const auto& [name, json] : cases) {
    SCOPED_TRACE(name);
    ExpectInvalid(json);
  }
}

TEST_F(EvaluationParametersTest, NormalizesDfpnProbabilityRows) {
  TempParameterFile file{ValidJson("flat", "[47.5,5,47.5]")};

  ASSERT_TRUE(LoadEvaluationParametersFromFile(file.Path()));

  for (const auto& row : g_evaluation_parameters.dfpn_prob) {
    EXPECT_DOUBLE_EQ(row[0], 0.475);
    EXPECT_DOUBLE_EQ(row[1], 0.05);
    EXPECT_DOUBLE_EQ(row[2], 0.475);
  }
}

TEST_F(EvaluationParametersTest, ScaledDfpnProbabilityRowsPreserveResults) {
  constexpr std::array thread_ids = {1U, 5U, 9U, 15U};

  for (const auto thread_id : thread_ids) {
    SCOPED_TRACE(std::to_string(thread_id));
    TempParameterFile normalized_file{ValidJson("flat", "[0.475,0.05,0.475]")};
    ASSERT_TRUE(LoadEvaluationParametersFromFile(normalized_file.Path()));
    InitEvaluationParameters(thread_id);
    const auto normalized_values = CurrentDfpnValues();

    TempParameterFile scaled_file{ValidJson("flat", "[47.5,5,47.5]")};
    ASSERT_TRUE(LoadEvaluationParametersFromFile(scaled_file.Path()));
    InitEvaluationParameters(thread_id);
    EXPECT_EQ(CurrentDfpnValues(), normalized_values);
  }
}

TEST_F(EvaluationParametersTest, FailedLoadReplacesPreviousSnapshotWithDefaults) {
  TempParameterFile valid_file{ValidJson()};
  ASSERT_TRUE(LoadEvaluationParametersFromFile(valid_file.Path()));

  TempParameterFile invalid_file{ReplaceOnce(ValidJson(), R"("and_bad_dn":5)", "")};
  EXPECT_FALSE(LoadEvaluationParametersFromFile(invalid_file.Path()));

  EXPECT_EQ(g_evaluation_parameters.pt_values, detail::kDefaultPtValues);
  EXPECT_EQ(g_evaluation_parameters.dfpn_plus.and_bad_dn, detail::kDefaultDfpnPlusParameters.and_bad_dn);
}

TEST_F(EvaluationParametersTest, MissingFileReplacesPreviousSnapshotWithDefaults) {
  TempParameterFile valid_file{ValidJson()};
  ASSERT_TRUE(LoadEvaluationParametersFromFile(valid_file.Path()));

  EXPECT_FALSE(LoadEvaluationParametersFromFile((fs::temp_directory_path() / "no_such_eval_param.json").string()));

  EXPECT_EQ(g_evaluation_parameters.pt_values, detail::kDefaultPtValues);
}

TEST_F(EvaluationParametersTest, EmptyPathReplacesPreviousSnapshotWithDefaults) {
  TempParameterFile valid_file{ValidJson()};
  ASSERT_TRUE(LoadEvaluationParametersFromFile(valid_file.Path()));

  EXPECT_TRUE(LoadEvaluationParametersFromFile(""));

  EXPECT_EQ(g_evaluation_parameters.pt_values, detail::kDefaultPtValues);
}

TEST_F(EvaluationParametersTest, DefaultPtValuesAreDeterministicForEveryThread) {
  InitEvaluationParameters(0);
  const auto thread0 = detail::tl_pt_values;

  InitEvaluationParameters(1);
  const auto thread1 = detail::tl_pt_values;

  EXPECT_EQ(thread0, detail::kDefaultPtValues);
  EXPECT_EQ(thread1, detail::kDefaultPtValues);
}

TEST_F(EvaluationParametersTest, EveryThreadUsesTheSameValidatedSnapshot) {
  TempParameterFile file{ValidJson()};
  ASSERT_TRUE(LoadEvaluationParametersFromFile(file.Path()));

  InitEvaluationParameters(0);
  const auto thread0_pt = detail::tl_pt_values;
  const auto thread0_dfpn = CurrentDfpnValues();
  InitEvaluationParameters(7);

  EXPECT_EQ(detail::tl_pt_values, thread0_pt);
  EXPECT_EQ(CurrentDfpnValues(), thread0_dfpn);
}

}  // namespace
}  // namespace komori::search
