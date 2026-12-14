#include "komori/search/report/engine_output_interface.hpp"

#include <gtest/gtest.h>

namespace komori::search {
namespace {
struct DebugInterface : komori::search::EngineOutputInterface {
  std::optional<SearchState> last_state;
  std::optional<std::string> last_message;

  void OutputResult(const SearchState&, MovesFromRootView) override {}
  void SetMateSearch(bool) override {}

  void operator()(const SearchState&, const komori::search::MultiPVInfo&) override {
    // unreachable
  }

  void operator()(const SearchState& state, std::string_view message) override {
    last_state = state;
    last_message = message;
  }
};
}  // namespace

TEST(MessageStream, Output) {
  DebugInterface output{};

  SearchState state{};

  komori::search::MessageStream(&output, state) << 33 << "-" << 4;

  EXPECT_EQ(output.last_message, "33-4");
}

TEST(MessageStream, OutputEmpty) {
  SearchState state{};

  komori::search::MessageStream stream(nullptr, state);
  stream << 33 << "-" << 4;
  EXPECT_EQ(stream.str(), "33-4");
}
}  // namespace komori::search
