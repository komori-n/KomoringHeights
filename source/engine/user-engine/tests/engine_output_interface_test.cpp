#include "../engine_output_interface.hpp"
#include <gtest/gtest.h>

using komori::SearchState;

namespace {
struct DebugInterface : komori::EngineOutputInterface {
  std::optional<SearchState> last_state;
  std::optional<std::string> last_message;

  void operator()(const SearchState&, const komori::MultiPVInfo&) override {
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
  state.depth = 4;
  state.sel_depth = 33;

  komori::MessageStream(&output, state) << 33 << "-" << 4;

  EXPECT_EQ(output.last_state->depth, 4);
  EXPECT_EQ(output.last_state->sel_depth, 33);
  EXPECT_EQ(output.last_message, "33-4");
}

TEST(MessageStream, OutputEmpty) {
  SearchState state{};
  state.depth = 4;
  state.sel_depth = 33;

  komori::MessageStream(nullptr, state) << 33 << "-" << 4;
}
