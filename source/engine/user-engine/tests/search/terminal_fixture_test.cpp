#include <atomic>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>
#include <search.h>
#include <thread.h>
#include <usi.h>

#include "komori/search/engine/komoring_heights.hpp"
#include "komori/search/engine/pv_fixture.hpp"
#include "komori/search/pv/budget/proof_limits.hpp"
#include "komori/search/report/engine_output_interface.hpp"
#include "test_lib.hpp"

namespace komori::search {
namespace {
using diagnostic::PvFixture;

const std::string kFakeSha(64, 'a');

struct TerminalOutput : EngineOutputInterface {
  std::optional<SearchState> result_state;
  std::vector<std::string> messages;
  void operator()(const SearchState&, const MultiPVInfo&) override {}
  void operator()(const SearchState&, std::string_view message) override { messages.emplace_back(message); }
  void OutputResult(const SearchState& state, MovesFromRootView) override { result_state = state; }
  void SetMateSearch(bool) override {}
  bool Has(std::string_view text) const {
    for (const auto& message : messages) {
      if (message.find(text) != std::string::npos) {
        return true;
      }
    }
    return false;
  }
};

EngineOption MakeOption(std::uint64_t node_limit) {
  EngineOption option{};
  option.hash_mb = 4;
  option.threads = 1;
  option.multi_pv = 1;
  option.node_limit = node_limit;
  option.pv_interval_ms = 0;
  option.score_calculation = ScoreCalculationMethod::kPonanza;
  option.pv_construction_iteration = 1;
  option.enable_final_pv_construction = true;
  option.root_is_and_node_if_checked = true;
  return option;
}

struct LimitsScope {
  LimitsScope() : saved{Search::Limits} {
    Search::Limits = Search::LimitsType{};
    Search::Limits.mate = 10000;
  }
  ~LimitsScope() { Search::Limits = saved; }
  Search::LimitsType saved;
};

struct TempPath {
  explicit TempPath(const std::string& name) : path{"/tmp/kh_terminal_fixture_" + name} { Remove(); }
  ~TempPath() { Remove(); }
  void Remove() const {
    for (const auto& file : {path, path + ".final", path + ".partial/payload", path + ".partial"}) {
      std::remove(file.c_str());
    }
  }
  std::string path;
};

bool Exists(const std::string& path) {
  return std::ifstream{path}.good();
}

struct Ending {
  const char* name;
  const char* sfen;
  std::uint64_t node_limit;
  NodeState state;
};

/// 今のTTのまま、探索を1回行う。
void SearchAgain(KomoringHeights& engine, const char* sfen, TerminalOutput& output) {
  Position pos;
  StateInfo state_info;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  pos.set(sfen, &state_info, Threads[0]);
  engine.NewSearch(pos, output, NodeCounters{&nodes}, stop);
  engine.Search(pos, 0);
}

void RunSearch(KomoringHeights& engine, const EngineOption& option, const char* sfen, TerminalOutput& output) {
  engine.Init(option);
  SearchAgain(engine, sfen, output);
}

std::vector<std::string> Describe(KomoringHeights& engine, const char* sfen) {
  Position pos;
  StateInfo state_info;
  pos.set(sfen, &state_info, Threads[0]);
  return engine.DescribeTtState(pos, 16);
}

class TerminalFixtureTest : public ::testing::TestWithParam<Ending> {};

TEST_P(TerminalFixtureTest, SavesAndRestoresTable) {
  const auto& ending = GetParam();
  LimitsScope limits;
  TempPath file{ending.name};
  const auto option = MakeOption(ending.node_limit);

  KomoringHeights engine;
  TerminalOutput output;
  RunSearch(engine, option, ending.sfen, output);
  ASSERT_TRUE(output.result_state.has_value());
  ASSERT_EQ(output.result_state->node_state, ending.state);

  std::string message;
  ASSERT_TRUE(PvFixture::SaveTerminal(file.path, engine, ending.name, &message, kFakeSha)) << message;
  EXPECT_NE(message.find("bytes="), std::string::npos);
  // 既存fileは置換しない。
  std::string again;
  EXPECT_FALSE(PvFixture::SaveTerminal(file.path, engine, ending.name, &again, kFakeSha));
  const auto expected = Describe(engine, ending.sfen);
  ASSERT_GE(expected.size(), 2U);
  // rootの値はroot探索が持つため、TTの記録は子局面で確かめる。
  const auto has_hit = [](const std::vector<std::string>& lines) {
    for (const auto& line : lines) {
      if (line.find("hit=1") != std::string::npos) {
        return true;
      }
    }
    return false;
  };
  EXPECT_TRUE(has_hit(expected)) << expected.front();
  // root候補はTTと別に保存し、復元後も同じ値を示す。
  ASSERT_GE(expected.size(), 3U);
  EXPECT_EQ(expected[1].rfind("tt_state root_move move=", 0), 0U) << expected[1];

  KomoringHeights restored;
  restored.Init(option);
  std::string load_message;
  ASSERT_TRUE(restored.LoadTerminalFixture(file.path, &load_message)) << load_message;
  EXPECT_NE(load_message.find(std::string{"ending="} + ending.name), std::string::npos) << load_message;
  const std::string_view sfen{ending.sfen};
  EXPECT_NE(load_message.find(std::string{"sfen "} + std::string{sfen.substr(0, sfen.find(' '))}), std::string::npos)
      << load_message;
  EXPECT_EQ(Describe(restored, ending.sfen), expected);

  // USI_Hashが異なるTTへは復元せず、理由を返す。
  auto other = option;
  other.hash_mb = 8;
  KomoringHeights mismatch;
  mismatch.Init(other);
  std::string mismatch_message;
  EXPECT_FALSE(mismatch.LoadTerminalFixture(file.path, &mismatch_message));
  EXPECT_NE(mismatch_message.find("hash_mb=4"), std::string::npos) << mismatch_message;
  EXPECT_FALSE(has_hit(Describe(mismatch, ending.sfen)));
}

INSTANTIATE_TEST_SUITE_P(
    Endings,
    TerminalFixtureTest,
    ::testing::Values(Ending{"proven", "l5+R1l/4kS3/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL b 3GSP4p 93",
                             std::numeric_limits<std::uint64_t>::max(), NodeState::kProven},
                      Ending{"timeout", "1R7/9/g1+P6/+P2s5/1+bk+pg4/GN1Rl4/Pn+p6/3S5/9 b B2N3Pg2s3l1p 1", 3000,
                             NodeState::kUnknown},
                      Ending{"nomate", "4k4/9/9/9/9/9/9/9/9 b G2r2b3g4s4n4l18p 1",
                             std::numeric_limits<std::uint64_t>::max(), NodeState::kDisproven}),
    [](const auto& info) { return std::string{info.param.name}; });

TEST(TerminalFixture, CaptureReportsRejectionOutsideProvenanceBuild) {
  if (std::string{KH_PV_SOURCE_SHA}.size() == 64) {
    GTEST_SKIP() << "provenance build saves the fixture";
  }
  LimitsScope limits;
  TempPath file{"capture_reject"};
  auto option = MakeOption(3000);
  option.diag.pv_capture = file.path;
  KomoringHeights engine;
  TerminalOutput output;
  RunSearch(engine, option, "1R7/9/g1+P6/+P2s5/1+bk+pg4/GN1Rl4/Pn+p6/3S5/9 b B2N3Pg2s3l1p 1", output);
  engine.CaptureTerminalFixture();
  EXPECT_TRUE(output.Has("tt fixture rejected ending=timeout build provenance missing")) << output.messages.size();
  EXPECT_FALSE(Exists(file.path));
}

TEST(TerminalFixture, ProvenSearchDoesNotWriteTerminalFixture) {
  LimitsScope limits;
  TempPath file{"capture_proven"};
  auto option = MakeOption(std::numeric_limits<std::uint64_t>::max());
  option.diag.pv_capture = file.path;
  KomoringHeights engine;
  TerminalOutput output;
  RunSearch(engine, option, "l5+R1l/4kS3/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL b 3GSP4p 93", output);
  ASSERT_EQ(output.result_state->node_state, NodeState::kProven);
  engine.CaptureTerminalFixture();
  EXPECT_FALSE(output.Has("tt fixture"));
  EXPECT_FALSE(Exists(file.path + ".final"));
}

TEST(TerminalFixture, ContinuesSearchFromRestoredTable) {
  LimitsScope limits;
  TempPath file{"continue"};
  const char* sfen = "l5+R1l/4kS3/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL b 3GSP4p 93";
  const auto option = MakeOption(std::numeric_limits<std::uint64_t>::max());
  KomoringHeights engine;
  TerminalOutput output;
  RunSearch(engine, option, sfen, output);
  std::string message;
  ASSERT_TRUE(PvFixture::SaveTerminal(file.path, engine, "proven", &message, kFakeSha)) << message;

  KomoringHeights restored;
  restored.Init(option);
  ASSERT_TRUE(restored.LoadTerminalFixture(file.path, &message)) << message;
  TerminalOutput continued;
  SearchAgain(restored, sfen, continued);
  ASSERT_TRUE(continued.result_state.has_value());
  EXPECT_EQ(continued.result_state->node_state, NodeState::kProven);
}

// 根の返却則の読みは、証明が重いと短く切る。復元した証明の重さは保存したときの node 数で、前の go の node
// 数は数えない。
TEST(TerminalFixture, RootReadLimitFollowsWeightOfOwnProof) {
  LimitsScope limits;
  TempPath file{"weight"};
  const char* sfen = "l5+R1l/4kS3/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL b 3GSP4p 93";
  auto option = MakeOption(std::numeric_limits<std::uint64_t>::max());
  option.enable_pv_validation = true;
  option.diag.debug_output = true;
  KomoringHeights engine;
  TerminalOutput output;
  RunSearch(engine, option, sfen, output);
  EXPECT_TRUE(output.Has(" solver=dfpn limit=3000000 "));
  ResetSearchNodes(kHeavyProofNodes);
  std::string message;
  ASSERT_TRUE(PvFixture::SaveTerminal(file.path, engine, "proven", &message, kFakeSha)) << message;

  KomoringHeights restored;
  restored.Init(option);
  ASSERT_TRUE(restored.LoadTerminalFixture(file.path, &message)) << message;
  for (const char* limit : {" solver=dfpn limit=1000000 ", " solver=dfpn limit=3000000 "}) {
    TerminalOutput next;
    SearchAgain(restored, sfen, next);
    EXPECT_TRUE(next.Has(limit)) << limit;
  }
}

TEST(TerminalFixture, PvReplayRejectsTerminalFixture) {
  LimitsScope limits;
  TempPath file{"replay"};
  const auto option = MakeOption(3000);
  KomoringHeights engine;
  TerminalOutput output;
  RunSearch(engine, option, "1R7/9/g1+P6/+P2s5/1+bk+pg4/GN1Rl4/Pn+p6/3S5/9 b B2N3Pg2s3l1p 1", output);
  std::string message;
  ASSERT_TRUE(PvFixture::SaveTerminal(file.path, engine, "timeout", &message, kFakeSha)) << message;
  TerminalOutput replay;
  std::string error;
  EXPECT_FALSE(KomoringHeights::ReplayPvFixture(file.path, replay, &error));
  EXPECT_NE(error.find("tt_load"), std::string::npos) << error;
}
}  // namespace
}  // namespace komori::search
