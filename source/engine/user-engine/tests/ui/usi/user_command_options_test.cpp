#include "komori/ui/usi/user_command_options.hpp"

#include <sstream>
#include <string>
#include <utility>

#include <gtest/gtest.h>

namespace komori::ui::usi {
namespace {

bool ParseMate1(const std::string& input, Mate1ScanOption* option, std::string* error = nullptr) {
  std::istringstream is{input};
  std::string local_error;
  return ParseMate1ScanOption(is, *option, error != nullptr ? *error : local_error);
}

TEST(ParseMate1ScanOptionTest, AcceptsOnlyExplicitBooleans) {
  for (const auto& [value, expected] :
       {std::pair{"0", false}, std::pair{"1", true}, std::pair{"false", false}, std::pair{"true", true}}) {
    Mate1ScanOption option;
    EXPECT_TRUE(ParseMate1("dump_legal " + std::string{value}, &option));
    EXPECT_EQ(option.dump_legal, expected);
  }

  Mate1ScanOption option;
  EXPECT_FALSE(ParseMate1("dump_legal typo", &option));
}

}  // namespace
TEST(ParsePvReplayOptionTest, KeepsDefaultAndRejectsUnknownOrExtraArguments) {
  for (const std::string input :
       {"fixture.bin", "fixture.bin final", "fixture.bin diagnostics", "fixture.bin diagnostics final"}) {
    PvReplayOption option;
    std::string error;
    std::istringstream stream{input};
    ASSERT_TRUE(ParsePvReplayOption(stream, option, error)) << input << " " << error;
    EXPECT_EQ(option.path, "fixture.bin");
    EXPECT_EQ(option.diagnostics, input.find(" diagnostics") != std::string::npos);
    EXPECT_EQ(option.final_continuation, input.find(" final") != std::string::npos);
  }
  for (const std::string input :
       {"", "fixture.bin final diagnostics", "fixture.bin final extra", "fixture.bin ledger_capacity=512",
        "fixture.bin typo", "fixture.bin diagnostics ledger_capacity=256", "fixture.bin diagnostics final final",
        "fixture.bin diagnostics final extra"}) {
    PvReplayOption option;
    std::string error;
    std::istringstream stream{input};
    EXPECT_FALSE(ParsePvReplayOption(stream, option, error)) << input;
  }
}
}  // namespace komori::ui::usi
