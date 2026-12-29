#include "komori/search/engine/komoring_heights.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <limits>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <ftw.h>
#include <gtest/gtest.h>
#include <pthread.h>
#include <search.h>
#include <unistd.h>

#include "komori/common/defer.hpp"
#include "komori/diagnostic/pv_build_provenance.hpp"
#include "komori/search/engine/komoring_heights_fixture.hpp"
#include "komori/search/engine/pv_fixture.hpp"
#include "komori/search/params/evaluation_parameters_default.hpp"
#include "komori/search/params/thread_initialization.hpp"
#include "komori/search/pv/repair/local_restoring_proof.hpp"
#include "komori/search/pv/resolve/resolve_mate_lookup.hpp"
#include "komori/search/pv/retsq_dfpn_table.hpp"
#include "komori/search/pv/rule/validation.hpp"
#include "komori/search/report/search_info_reporter.hpp"
#include "komori/tt/length_bound_table.hpp"
#include "komori/ui/usi/usi_options.hpp"
#include "test_lib.hpp"

namespace komori::diagnostic {
namespace {
bool g_has_provenance = false;
}

// 手順構築の前の状態は、来歴を埋め込んだ build だけが保存する。通常 build の弱い定義を置き換え、保存を試すテストの
// 間だけ来歴を持たせる。
const char* PvBuildSourceSha() noexcept {
  return g_has_provenance ? "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef" : "unrecorded";
}
}  // namespace komori::diagnostic

namespace komori::search {
namespace {
static_assert(sizeof(KomoringHeights) < 64 * 1024, "KomoringHeights は小さい call stack に収まること");

TEST(FinalPvReplayOptionTest, RejectsSettingsWithoutNormalRootImprovement) {
  EngineOption option{};
  option.multi_pv = 1;
  option.enable_final_pv_construction = true;
  option.enable_pv_validation = true;
  option.node_limit = std::numeric_limits<std::uint64_t>::max();
  EXPECT_TRUE(SupportsFinalPvReplay(option));
  auto unsupported = option;
  unsupported.multi_pv = 2;
  EXPECT_FALSE(SupportsFinalPvReplay(unsupported));
  unsupported = option;
  unsupported.enable_final_pv_construction = false;
  EXPECT_FALSE(SupportsFinalPvReplay(unsupported));
  unsupported = option;
  unsupported.enable_pv_validation = false;
  EXPECT_FALSE(SupportsFinalPvReplay(unsupported));
  unsupported = option;
  unsupported.node_limit = 1000;
  EXPECT_FALSE(SupportsFinalPvReplay(unsupported));
}

struct SmallStackConstructionContext {
  bool constructed{};
  std::uintptr_t address{};
};

void* ConstructKomoringHeights(void* arg) {
  auto& context = *static_cast<SmallStackConstructionContext*>(arg);
  KomoringHeights engine;
  context.address = reinterpret_cast<std::uintptr_t>(&engine);
  context.constructed = true;
  return nullptr;
}

struct CapturingOutput : EngineOutputInterface {
  std::optional<SearchState> progress_state;
  MultiPVInfo progress_multi_pv;
  std::optional<SearchState> result_state;
  std::uint32_t result_pv_size{};
  std::vector<Move> result_pv;
  std::vector<SearchState> message_states;
  std::vector<std::string> messages;
  std::string current_root_move;
  std::string failed_root_move;
  std::uint32_t failed_pv_construction_count{};

  void operator()(const SearchState& state, const MultiPVInfo& multi_pv) override {
    progress_state = state;
    progress_multi_pv = multi_pv;
  }

  void operator()(const SearchState& state, std::string_view message) override {
    message_states.push_back(state);
    messages.emplace_back(message);
    constexpr std::string_view kProvenResultPrefix = " {proven_hand=";
    const std::size_t result_begin = message.find(kProvenResultPrefix);
    if (result_begin != std::string_view::npos) {
      current_root_move = message.substr(0, result_begin);
    } else if (message.find("pv construction result: success=0") != std::string_view::npos) {
      ++failed_pv_construction_count;
      failed_root_move = current_root_move;
    }
  }

  void OutputResult(const SearchState& state, MovesFromRootView pv) override {
    result_state = state;
    result_pv_size = pv.size();
    result_pv.clear();
    for (const Move move : pv) {
      result_pv.push_back(move);
    }
  }

  void SetMateSearch(bool) override {}
};

struct ThreadRecordingOutput : EngineOutputInterface {
  mutable std::mutex mutex;
  std::vector<std::thread::id> caller_threads;

  void Record() {
    const std::lock_guard lock{mutex};
    caller_threads.push_back(std::this_thread::get_id());
  }

  void operator()(const SearchState&, const MultiPVInfo&) override { Record(); }

  void operator()(const SearchState&, std::string_view) override { Record(); }

  void OutputResult(const SearchState&, MovesFromRootView) override { Record(); }

  void SetMateSearch(bool) override { Record(); }
};

bool HasMessage(const CapturingOutput& output, std::string_view needle) {
  return std::any_of(output.messages.begin(), output.messages.end(),
                     [needle](const std::string& message) { return message.find(needle) != std::string::npos; });
}

EngineOption MakeTestOption() {
  EngineOption option{};
  option.hash_mb = 16;
  option.threads = 1;
  option.multi_pv = 1;
  option.node_limit = 1;
  option.pv_interval_ms = 0;
  option.score_calculation = ScoreCalculationMethod::kPonanza;
  option.pv_construction_iteration = 1;
  option.enable_final_pv_construction = true;
  option.enable_pv_redundant_interposition = false;
  option.enable_pv_validation = true;
  option.root_is_and_node_if_checked = true;
  option.diag.debug_output = true;  // 内部診断のメッセージを検査するテストが多いため有効にする。
  // 最初の証明から PV を作る経路を確かめるテストが多く、根の返却則の読みで構築を省くと検査が成り立たない。
  option.enable_root_retsq_line = false;
  option.enable_improvement_proof_without_read = false;
  return option;
}

// 期限の扱いを確かめないテストに渡す go mate の期限。短いと、遅い機械では期限で止まり、結果が変わる。
constexpr int kAmpleMateTimeMs = 3'600'000;

/// NewSearch の前に Position の node 数を探索の NodeCounters と同じカウンタへ向ける。
template <typename... Extra>
void NewCountedSearch(KomoringHeights& engine,
                      Position& pos,
                      EngineOutputInterface& output,
                      std::atomic_uint64_t& nodes,
                      std::atomic_bool& stop,
                      Extra&&... extra) {
  pos.set_nodes(&nodes);
  engine.NewSearch(pos, output, NodeCounters{&nodes}, stop, std::forward<Extra>(extra)...);
}

struct SearchLimitsScope {
  SearchLimitsScope() : saved{Search::Limits} {}

  ~SearchLimitsScope() { Search::Limits = saved; }

  Search::LimitsType saved;
};

}  // namespace

TEST(KomoringHeights, ConstructsOnSmallStack) {
  constexpr std::size_t kStackSize = 64 * 1024;
  pthread_attr_t attr;
  ASSERT_EQ(pthread_attr_init(&attr), 0);
  ASSERT_EQ(pthread_attr_setstacksize(&attr, kStackSize), 0);

  SmallStackConstructionContext context;
  pthread_t thread;
  ASSERT_EQ(pthread_create(&thread, &attr, ConstructKomoringHeights, &context), 0);
  EXPECT_EQ(pthread_attr_destroy(&attr), 0);
  ASSERT_EQ(pthread_join(thread, nullptr), 0);
  EXPECT_TRUE(context.constructed);
  EXPECT_NE(context.address, 0U);
}

// isready は thread を作り直すので、Init の後の tt_dump は前回の探索の node 計数を読んではならない。
TEST(KomoringHeights, InitDiscardsSearchStateReadByTtDump) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Position pos;
  StateInfo state_info;
  pos.set("4k4/9/2N1G1N2/9/9/9/9/9/4K4 b N 1", &state_info, Threads[0]);
  const EngineOption option = MakeTestOption();
  KomoringHeights engine;
  engine.Init(option);
  CapturingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);
  EXPECT_TRUE(engine.OutputTtDump(pos));
  EXPECT_TRUE(HasMessage(output, "tt_dump end"));

  engine.Init(option);
  EXPECT_FALSE(engine.OutputTtDump(pos));
}

TEST(KomoringHeights, ImprovesFirstMoveAfterConstructingInitialPv) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;
  Position pos;
  StateInfo state_info;
  pos.set("l5+R1l/4kS3/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL b 3GSP4p 93", &state_info, Threads[0]);
  EngineOption option = MakeTestOption();
  option.node_limit = std::numeric_limits<std::uint64_t>::max();
  option.enable_pv_validation = true;
  option.enable_pv_redundant_interposition = true;
  option.pv_construction_iteration = 4;
  KomoringHeights engine;
  engine.Init(option);
  CapturingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  ASSERT_TRUE(output.result_state.has_value());
  ASSERT_EQ(output.result_state->node_state, NodeState::kProven);
  ASSERT_EQ(output.result_pv.size(), 3U);
  EXPECT_EQ(output.result_pv.front(), USI::to_move(pos, "3a4a"));
  Node node{pos, NodeType::kOrNode};
  MovesFromRoot pv{output.result_pv.begin(), output.result_pv.end()};
  EXPECT_TRUE(ValidatePvSuffix(node, pv, nullptr));
}

// short1000 #311。手順構築の前の短い証明の探索が 7g7i の 8 手の子を見つけると、根の PV 改善はメモ定義の 7 手へ届かず 9
// 手を返した。
TEST(KomoringHeights, PrePvProofReachesMemoDefinitionMate) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 100000;
  Position pos;
  StateInfo state_info;
  pos.set("9/9/9/9/9/8+S/2+R2+R1+P1/5G3/8k b 2b3g3s4n4l17p 1", &state_info, Threads[0]);
  EngineOption option = MakeTestOption();
  option.hash_mb = 256;
  option.node_limit = std::numeric_limits<std::uint64_t>::max();
  option.enable_pv_redundant_interposition = true;
  option.pv_construction_iteration = 4;
  option.pre_pv_proof_factor = 4;
  KomoringHeights engine;
  engine.Init(option);
  CapturingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  ASSERT_TRUE(output.result_state.has_value());
  ASSERT_EQ(output.result_state->node_state, NodeState::kProven);
  EXPECT_EQ(output.result_pv.size(), 7U);
}

// short1000 rank 841。最初の PV は 13 手で、4e1e から始まる 11 手へは根の PV 改善の反復で届く。
TEST(KomoringHeights, PrePvProofReachesMemoDefinitionMateRank841) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 100000;
  Position pos;
  StateInfo state_info;
  pos.set("9/9/9/9/5+R3/5B3/6+L1k/8+r/9 b Gb3g4s4n3l18p 1", &state_info, Threads[0]);
  EngineOption option = MakeTestOption();
  option.hash_mb = 256;
  option.node_limit = std::numeric_limits<std::uint64_t>::max();
  option.enable_pv_redundant_interposition = true;
  option.pv_construction_iteration = 4;
  option.pre_pv_proof_factor = 4;
  KomoringHeights engine;
  engine.Init(option);
  CapturingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  ASSERT_TRUE(output.result_state.has_value());
  ASSERT_EQ(output.result_state->node_state, NodeState::kProven);
  EXPECT_EQ(output.result_pv.size(), 11U);
  ASSERT_FALSE(output.result_pv.empty());
  EXPECT_EQ(output.result_pv.front(), USI::to_move(pos, "4e1e"));
}

// 証明に最初の時計確認(100 ms)より長くかかる局面。gtest が Time を reset しないと時間切れで unknown になる。
// 確かめたいのは証明だけなので、手順構築は省く。
TEST(KomoringHeights, ProvesPositionWhoseProofOutlastsFirstClockCheck) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;
  ASSERT_LT(Time.elapsed_from_ponderhit(), 1000);
  Position pos;
  StateInfo state_info;
  pos.set("9/9/9/2+R6/5S3/5k1+P1/5B2R/9/9 b b4g3s4n4l17p 1", &state_info, Threads[0]);
  EngineOption option = MakeTestOption();
  option.node_limit = std::numeric_limits<std::uint64_t>::max();
  option.enable_final_pv_construction = false;
  KomoringHeights engine;
  engine.Init(option);
  CapturingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  ASSERT_TRUE(output.result_state.has_value());
  EXPECT_EQ(output.result_state->node_state, NodeState::kProven);
}

// 玉方の根でも、PvMode=Off と Fast は手順を構築しない。証明は約 1.5 万 node で終わり、構築すると node 上限で切れる。
TEST(KomoringHeights, ReturnsDefenderRootMateWithoutConstructionInOffAndFastModes) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = kAmpleMateTimeMs;
  for (const bool fast : {false, true}) {
    SCOPED_TRACE(fast ? "Fast" : "Off");
    Position pos;
    StateInfo state_info;
    pos.set("9/9/9/6+B2/2R6/5S3/6k2/6B2/4+Rg3 w G2g3s4n4l18p 2", &state_info, Threads[0]);
    EngineOption option = MakeTestOption();
    option.node_limit = 200'000;
    option.enable_pv_redundant_interposition = true;
    option.enable_final_pv_construction = fast;
    option.enable_pv_validation = !fast;
    KomoringHeights engine;
    engine.Init(option);
    CapturingOutput output;
    auto& nodes = ResetSearchNodes();
    std::atomic_bool stop{false};
    NewCountedSearch(engine, pos, output, nodes, stop);
    engine.Search(pos, 0);

    ASSERT_TRUE(output.result_state.has_value());
    EXPECT_EQ(output.result_state->node_state, NodeState::kProven);
    EXPECT_LT(nodes.load(), option.node_limit);
    EXPECT_FALSE(output.result_pv.empty());
  }
}

// 合駒を取り続けると、1 つの盤面に 400 種近い持駒が付く局面。
// TT が同じ盤面の持駒違いを互いに追い出すと、いつまでも証明できない。
TEST(KomoringHeights, ProvesPositionWithManyHandsOnOneBoard) {
  Position pos;
  StateInfo state_info;
  pos.set("9/9/9/2+R6/1R7/9/2B1k1+P2/9/5L3 b b4g4s4n3l17p 1", &state_info, Threads[0]);
  EngineOption option = MakeTestOption();
  option.node_limit = 500'000;
  option.enable_final_pv_construction = false;
  KomoringHeights engine;
  engine.Init(option);
  CapturingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  ASSERT_TRUE(output.result_state.has_value());
  EXPECT_EQ(output.result_state->node_state, NodeState::kProven);
}

// FormatFixtureResult が返す post_digest は、同じ状態を直接 Digest した値と JSON 出力の両方に一致する。
TEST(KomoringHeights, FormatFixtureResultReturnsPostDigestWithoutRecomputation) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;
  Position pos;
  StateInfo state_info;
  pos.set("l5+R1l/4kS3/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL b 3GSP4p 93", &state_info, Threads[0]);
  EngineOption option = MakeTestOption();
  option.node_limit = std::numeric_limits<std::uint64_t>::max();
  KomoringHeights engine;
  engine.Init(option);
  CapturingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  Node node{pos, NodeType::kOrNode};
  const auto expected = diagnostic::PvFixture::Digest(engine, node);
  ASSERT_NE(expected, 0U);
  std::uint64_t digest = 0;
  const auto result = detail::FormatFixtureResult(engine, node, std::nullopt, PieceCount{}, false, false, "none",
                                                  diagnostic::PvFixture::kMaxBytes, {}, nullptr, false, {}, &digest);
  EXPECT_EQ(digest, expected);
  EXPECT_NE(result.find("\"post_digest\":" + std::to_string(expected)), std::string::npos);
  // 出力先を渡さない従来の呼び出しでも、JSON は変わらない。
  EXPECT_EQ(detail::FormatFixtureResult(engine, node, std::nullopt, PieceCount{}, false, false, "none"), result);
}

namespace {
struct ProgressRecordingOutput : CapturingOutput {
  std::vector<MultiPVInfo> history;

  using CapturingOutput::operator();
  void operator()(const SearchState& state, const MultiPVInfo& multi_pv) override {
    CapturingOutput::operator()(state, multi_pv);
    history.push_back(multi_pv);
  }
};

bool IsValidMatePv(Position& pos, const PVInfo& line) {
  Node node{pos, NodeType::kOrNode};
  MovesFromRoot pv{line.pv.begin(), line.pv.end()};
  return line.pv.size() > 1 && ValidatePvSuffix(node, pv, nullptr);
}
}  // namespace

// 構築中の暫定PVは、有効なものだけが段階的に表示され、同じ根の手の表示は長くならない。
TEST(KomoringHeights, ReportsProvisionalPvAtEachConstructionIteration) {
  for (const std::uint32_t multi_pv : {1U, 2U}) {
    SearchLimitsScope limits_scope;
    Search::Limits = Search::LimitsType{};
    // go mate は MultiPV を無視するので、複数候補手順の検証は通常探索（mate なし）で行う。
    Search::Limits.mate = 0;
    Position pos;
    StateInfo state_info;
    pos.set("l5+R1l/4kS3/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL b 3GSP4p 93", &state_info, Threads[0]);
    EngineOption option = MakeTestOption();
    option.node_limit = std::numeric_limits<std::uint64_t>::max();
    option.enable_pv_validation = true;
    option.enable_pv_redundant_interposition = true;
    option.pv_construction_iteration = 4;
    option.multi_pv = multi_pv;
    KomoringHeights engine;
    engine.Init(option);
    ProgressRecordingOutput output;
    auto& nodes = ResetSearchNodes();
    std::atomic_bool stop{false};
    NewCountedSearch(engine, pos, output, nodes, stop);
    engine.Search(pos, 0);

    ASSERT_TRUE(output.result_state.has_value());
    ASSERT_FALSE(output.history.empty());
    std::map<Move, std::size_t> last_len;
    std::size_t valid_lines = 0;
    for (const auto& info : output.history) {
      EXPECT_LE(info.size(), multi_pv);
      for (const auto& line : info) {
        if (!IsValidMatePv(pos, line)) {
          continue;
        }
        ++valid_lines;
        const auto [it, inserted] = last_len.emplace(line.pv.front(), line.pv.size());
        if (!inserted) {
          EXPECT_LE(line.pv.size(), it->second) << "multi_pv=" << multi_pv;
          it->second = line.pv.size();
        }
      }
    }
    EXPECT_GE(valid_lines, 1U) << "multi_pv=" << multi_pv;
    // MultiPV が無視されず、multi_pv 行まで表示されたことを確かめる。
    std::size_t max_lines = 0;
    for (const auto& info : output.history) {
      max_lines = std::max(max_lines, info.size());
    }
    EXPECT_EQ(max_lines, multi_pv);
  }
}

// 左右対称な局面の根では、通常の MultiPV=2 で鏡映の1手詰を両方表示し、MultiPV=1 は1候補のままである。
TEST(KomoringHeights, ReportsBothMirrorMovesAtRootWithMultiPv) {
  for (const std::uint32_t multi_pv : {1U, 2U}) {
    SearchLimitsScope limits_scope;
    Search::Limits = Search::LimitsType{};
    Search::Limits.mate = 0;
    Position pos;
    StateInfo state_info;
    pos.set("4k4/9/2N1G1N2/9/9/9/9/9/4K4 b N 1", &state_info, Threads[0]);
    EngineOption option = MakeTestOption();
    option.node_limit = std::numeric_limits<std::uint64_t>::max();
    option.multi_pv = multi_pv;
    KomoringHeights engine;
    engine.Init(option);
    ProgressRecordingOutput output;
    auto& nodes = ResetSearchNodes();
    std::atomic_bool stop{false};
    NewCountedSearch(engine, pos, output, nodes, stop);
    engine.Search(pos, 0);

    std::set<Move> first_moves;
    for (const auto& info : output.history) {
      for (const auto& line : info) {
        if (line.pv.size() == 1) {
          first_moves.insert(line.pv.front());
        }
      }
    }
    const std::set<Move> both{USI::to_move(pos, "N*4c"), USI::to_move(pos, "N*6c")};
    if (multi_pv == 2) {
      EXPECT_EQ(first_moves, both);
    } else {
      EXPECT_EQ(first_moves.size(), 1U);
    }
  }
}

// sub thread の根が鏡映の手を落とすと、残りがその手だけになった時点で根を確定し、main の探索を止め続ける。
TEST(KomoringHeights, SubThreadsSearchMirrorMovesAtRootWithMultiPv) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 0;
  constexpr std::uint32_t kThreads = 4;
  std::size_t unpruned_moves = 0;
  for (const std::uint32_t multi_pv : {100U, 1U}) {
    std::deque<StateInfo> states(kThreads);
    std::deque<Position> positions(kThreads);
    std::array<std::atomic_uint64_t, kThreads> nodes{};
    NodeCounters counters;
    for (std::uint32_t i = 0; i < kThreads; ++i) {
      positions[i].set("9/3L1L3/4k4/9/9/9/9/9/9 b RNL 1", &states[i], Threads[0]);
      positions[i].set_nodes(&nodes[i]);
      counters.push_back(&nodes[i]);
    }
    EngineOption option = MakeTestOption();
    option.threads = kThreads;
    option.multi_pv = multi_pv;
    option.node_limit = std::numeric_limits<std::uint64_t>::max();
    option.diag.debug_output = false;
    KomoringHeights engine;
    engine.Init(option);
    CapturingOutput output;
    std::atomic_bool stop{false};
    engine.NewSearch(positions[0], output, counters, stop);

    const auto worker_root = engine.MakeSearchRootNode(positions[1]);
    const MovePicker worker_moves{*worker_root};
    if (multi_pv == 1) {
      // MultiPV=1 では鏡映の手の枝刈りが残る。
      EXPECT_LT(worker_moves.size(), unpruned_moves);
      EXPECT_EQ(worker_moves.size(), engine.GetRootMoves().Size());
      continue;
    }
    unpruned_moves = worker_moves.size();
    // 候補が欠けたまま探索すると終わるまでの時間が読めないので、ここで打ち切る。
    ASSERT_EQ(worker_moves.size(), engine.GetRootMoves().Size());

    std::vector<std::thread> workers;
    for (std::uint32_t i = 1; i < kThreads; ++i) {
      workers.emplace_back([&engine, &positions, i] { engine.Search(positions[i], i); });
    }
    engine.Search(positions[0], 0);
    for (auto& worker : workers) {
      worker.join();
    }

    const auto& root_moves = engine.GetRootMoves();
    ASSERT_GT(root_moves.Size(), 0U);
    for (std::uint32_t i = 0; i < root_moves.Size(); ++i) {
      const auto result = root_moves[i].GetResult();
      EXPECT_TRUE(result && result->IsFinal()) << USI::move(root_moves[i].FirstMove());
    }
  }
}

// MultiPV 1 の ImproveRootPv で別の手の短い詰みが見つかったとき、最終結果の前に暫定表示へ反映される。
// 最後の暫定表示と最終結果が一致することも確かめる。
TEST(KomoringHeights, ReportsShorterMateFromRootImprovementBeforeResult) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;
  Position pos;
  StateInfo state_info;
  pos.set("l5+R1l/4kS3/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL b 3GSP4p 93", &state_info, Threads[0]);
  EngineOption option = MakeTestOption();
  option.node_limit = std::numeric_limits<std::uint64_t>::max();
  option.enable_pv_validation = true;
  option.enable_pv_redundant_interposition = true;
  option.pv_construction_iteration = 4;
  KomoringHeights engine;
  engine.Init(option);
  ProgressRecordingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  ASSERT_TRUE(output.result_state.has_value());
  ASSERT_EQ(output.result_pv.size(), 3U);
  const Move shorter = USI::to_move(pos, "3a4a");
  // 初期PV(G*5a)の表示の後、結果の前に、3手詰の暫定表示が出る。
  std::size_t shown = 0;
  for (const auto& info : output.history) {
    if (info.size() == 1 && IsValidMatePv(pos, info[0]) && info[0].pv.front() == shorter && info[0].pv.size() == 3) {
      ++shown;
    }
  }
  EXPECT_GE(shown, 1U);
  ASSERT_FALSE(output.history.empty());
  ASSERT_EQ(output.history.back().size(), 1U);
  EXPECT_EQ(output.history.back()[0].pv, output.result_pv);
}

// 複数threadの1手詰めではImproveRootPvが何もせず戻るが、kh_pv_quality の exit は not_run にならず、
// 子の構築の品質を報告する。
TEST(KomoringHeights, ReportsChildConstructionQualityForOneMoveMateWithMultipleThreads) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;
  Position pos;
  StateInfo state_info;
  pos.set("4k4/9/4P4/9/9/9/9/9/9 b G2r2b3g4s4n4l17p 1", &state_info, Threads[0]);
  EngineOption option = MakeTestOption();
  // 複数threadと同様にImproveRootPvが何もせず戻る条件にする(Searchは1 threadだけ呼ぶ)。
  option.enable_pv_length_first = false;
  option.node_limit = std::numeric_limits<std::uint64_t>::max();
  KomoringHeights engine;
  engine.Init(option);
  ProgressRecordingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  ASSERT_TRUE(output.result_state.has_value());
  ASSERT_TRUE(output.result_state->pv_quality.has_value());
  EXPECT_NE(output.result_state->pv_quality->exit, "not_run");
  EXPECT_NE(output.result_state->pv_quality->exit, "fail_safe");
  EXPECT_EQ(output.result_state->pv_quality->terminal, "strict");
}

// 証明の直後に根を返却則で読み切れたら、構築を省いてその最短手順を返す。v6 unsound rank 2861 は構築だと19手を返す。
TEST(KomoringHeights, AdoptsRootRetSqLineWithoutConstruction) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;
  Position pos;
  StateInfo state_info;
  pos.set("9/9/9/9/9/+R8/2B+SgG3/4k4/9 b rb2g3s4n4l18p 1", &state_info, Threads[0]);
  EngineOption option = MakeTestOption();
  option.node_limit = std::numeric_limits<std::uint64_t>::max();
  option.enable_root_retsq_line = true;
  option.enable_pv_redundant_interposition = true;
  KomoringHeights engine;
  engine.Init(option);
  ProgressRecordingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);
  ASSERT_TRUE(output.result_state && output.result_state->pv_quality);
  EXPECT_EQ(output.result_pv_size, 15U);
  EXPECT_EQ(output.result_state->pv_quality->exit, "root_retsq_line");
  EXPECT_EQ(output.result_state->pv_quality->terminal, "strict");
}

// 根より前の棋譜は、3回現れた局面があるときだけ返却則の読みを止める。根へ戻る4手を cycles 回指してから探す。
namespace {
void SearchRootRetSqLineWithHistory(int cycles, ProgressRecordingOutput& output) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;
  Position pos;
  std::deque<StateInfo> states(1);
  pos.set("9/9/9/9/9/+R8/2B+SgG3/4k4/9 b rb2g3s4n4l18p 1", &states.front(), Threads[0]);
  for (int cycle = 0; cycle < cycles; ++cycle) {
    for (const char* text : {"9f9e", "5g5f", "9e9f", "5f5g"}) {
      const Move move = USI::to_move(pos, text);
      ASSERT_TRUE(MoveList<LEGAL_ALL>{pos}.contains(move));
      pos.do_move(move, states.emplace_back());
    }
  }
  EngineOption option = MakeTestOption();
  option.node_limit = std::numeric_limits<std::uint64_t>::max();
  option.enable_root_retsq_line = true;
  option.enable_pv_redundant_interposition = true;
  KomoringHeights engine;
  engine.Init(option);
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);
}
}  // namespace

TEST(KomoringHeights, AdoptsRootRetSqLineWithTwofoldHistory) {
  ProgressRecordingOutput output;
  SearchRootRetSqLineWithHistory(1, output);
  ASSERT_TRUE(output.result_state && output.result_state->pv_quality);
  EXPECT_EQ(output.result_pv_size, 15U);
  EXPECT_EQ(output.result_state->pv_quality->exit, "root_retsq_line");
}

TEST(KomoringHeights, SkipsRootRetSqLineWithThreefoldHistory) {
  ProgressRecordingOutput output;
  SearchRootRetSqLineWithHistory(2, output);
  ASSERT_TRUE(output.result_state && output.result_state->pv_quality);
  EXPECT_EQ(output.result_state->node_state, NodeState::kProven);
  EXPECT_NE(output.result_state->pv_quality->exit, "root_retsq_line");
}

// 玉方の根も、応手を絞り込んで応手ごとに構築する前に読む。無駄合を残す設定でも読む。
TEST(KomoringHeights, AdoptsRootRetSqLineAtDefenderRoot) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;
  for (const bool redundant_interposition : {true, false}) {
    SCOPED_TRACE(redundant_interposition);
    Position pos;
    StateInfo state_info;
    pos.set("9/5P1l1/5+R1Pk/9/9/5s1S1/9/9/8R w Sbp 1", &state_info, Threads[0]);
    ASSERT_TRUE(pos.in_check());
    EngineOption option = MakeTestOption();
    option.node_limit = std::numeric_limits<std::uint64_t>::max();
    option.enable_root_retsq_line = true;
    option.enable_pv_redundant_interposition = redundant_interposition;
    KomoringHeights engine;
    engine.Init(option);
    ProgressRecordingOutput output;
    auto& nodes = ResetSearchNodes();
    std::atomic_bool stop{false};
    NewCountedSearch(engine, pos, output, nodes, stop);
    engine.Search(pos, 0);
    ASSERT_TRUE(output.result_state && output.result_state->pv_quality);
    EXPECT_EQ(output.result_state->pv_quality->exit, "root_retsq_line");
    EXPECT_EQ(output.result_pv_size, 10U);
  }
}

void ExpectZeroUnusedRootRetSqLine(const char* sfen, std::size_t len) {
  SCOPED_TRACE(sfen);
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = kAmpleMateTimeMs;
  Position pos;
  StateInfo state_info;
  pos.set(sfen, &state_info, Threads[0]);
  EngineOption option = MakeTestOption();
  option.node_limit = std::numeric_limits<std::uint64_t>::max();
  option.enable_root_retsq_line = true;
  option.enable_pv_redundant_interposition = true;
  KomoringHeights engine;
  engine.Init(option);
  ProgressRecordingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);
  ASSERT_TRUE(output.result_state && output.result_state->pv_quality);
  EXPECT_EQ(output.result_pv_size, len);
  EXPECT_EQ(output.result_state->pv_quality->exit, "root_retsq_line");
  EXPECT_EQ(output.result_state->pv_quality->unused, 0U);
  EXPECT_TRUE(HasMessage(output, "zero_unused=adopted"));
}

// 読み切った最短手順で駒が余るときは、手順構築と同じく、同じ手数で駒の余らない手順を採る。
// 攻方の根(v6 unsound の11手詰)と、玉方の根(v6 unsound rank 2185 の初手の後の6手)で確かめる。
TEST(KomoringHeights, AdoptsZeroUnusedRootRetSqLine) {
  ExpectZeroUnusedRootRetSqLine("9/9/9/2R6/9/4B4/4+L4/4g1+P2/3Lkg3 b rb2g4s4n2l17p 1", 11);
  ExpectZeroUnusedRootRetSqLine("8+R/7G1/4+B4/8k/9/6R2/9/9/9 w Sb3g3s4n4l18p 2", 6);
}

// v6 default rank 4266。駒の余らない手順が見つかるまでに約20万読みかかる。10万読みで止めると、駒が1枚余る。
TEST(KomoringHeights, AdoptsZeroUnusedRootRetSqLineAfterManyReads) {
  ExpectZeroUnusedRootRetSqLine("9/9/9/5+Bl2/4R1+Ng1/2+B2k3/5l3/6g2/6G2 b rg4s3n2l18p 1", 19);
}

// 返却則は移動合を無駄合にしない。応手が移動合と無駄合の打合だけの局面(玉方の根では2手)を手順構築が0手と数えると、
// その証明が TT に残り、親の mate7-02#51540(5手)を続けて解くときに3手を返す。
TEST(KomoringHeights, KeepsMoveInterpositionsAcrossSearchesSharingTt) {
  struct Step {
    const char* sfen;
    std::size_t len;
  };
  constexpr Step kOnlyMoveInterposition{"4+B4/8k/9/7+R1/6r2/8+R/9/9/9 w N 15", 2};
  constexpr Step kChild{"lnk4+Rl/1rg1GbS2/6n2/p2Sppp1p/8b/P1p1P1P2/1+p1S1P2P/2G1G1S2/LN1K3NL w P5p 78", 2};
  constexpr Step kParent{"ln3S1+Rl/1rgk1b3/6n2/p2Sppp1p/8b/P1p1P1P2/1+p1S1P2P/2G1G1S2/LN1K3NL b GP5p 75", 5};
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;
  for (const bool root_retsq_line : {true, false}) {
    for (const auto& steps :
         {std::vector<Step>{kOnlyMoveInterposition}, std::vector<Step>{kParent}, std::vector<Step>{kChild, kParent}}) {
      EngineOption option = MakeTestOption();
      option.node_limit = std::numeric_limits<std::uint64_t>::max();
      option.enable_pv_redundant_interposition = true;
      option.pv_construction_iteration = 4;
      option.enable_root_retsq_line = root_retsq_line;
      KomoringHeights engine;
      engine.Init(option);
      for (const auto& [sfen, len] : steps) {
        SCOPED_TRACE(testing::Message() << sfen << " steps=" << steps.size() << " root_retsq_line=" << root_retsq_line);
        Position pos;
        StateInfo state_info;
        pos.set(sfen, &state_info, Threads[0]);
        CapturingOutput output;
        auto& nodes = ResetSearchNodes();
        std::atomic_bool stop{false};
        NewCountedSearch(engine, pos, output, nodes, stop);
        engine.Search(pos, 0);
        ASSERT_TRUE(output.result_state.has_value());
        EXPECT_EQ(output.result_state->node_state, NodeState::kProven);
        EXPECT_EQ(output.result_pv.size(), len);
      }
    }
  }
}

// yane mate11-09#34580。最初の証明は G*8d の 13 手で、短い証明の探索が N*7e の 11 手を見つける。返却則の下界の 9 手を
// 先に探すと、見つからなかった探索の影響で 11 手も見つからなかった。読みの上限で、測定の時間切れと同じ下界を作る。
// 確かめるのは短い証明の探索だけなので、node 上限で後の構築を止める。
TEST(KomoringHeights, PrePvProofFindsShorterRootMoveAboveFloor) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 600000;
  Position pos;
  StateInfo state_info;
  pos.set("l7+P/2pg5/1k3+Sn2/2Pp2ppp/Ps3p1l1/4P3P/1PBK1P3/4G1RP1/L6NL b RB2GS2N3Psp 121", &state_info, Threads[0]);
  EngineOption option = MakeTestOption();
  option.enable_pv_redundant_interposition = true;
  option.hash_mb = 256;
  option.node_limit = 9'000'000;
  option.root_is_and_node_if_checked = false;
  option.enable_root_retsq_line = true;
  option.diag.root_retsq_reads = 20480;
  KomoringHeights engine;
  engine.Init(option);
  CapturingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  EXPECT_TRUE(HasMessage(output, " length_bounds=1"));
  EXPECT_TRUE(HasMessage(output, "floor=9 result=exhausted"));
  EXPECT_TRUE(HasMessage(output, "pre pv proof: from=12 to=10 root_move=N*7e"));
  EXPECT_TRUE(HasMessage(output, "starting with N*7e"));
}

// MultiPV>1 では返却則の読みの後にほかの根の手も構築する。S*4a の構築は返却則の最短の S*2a と同じ9手で、指し手の
// 評価では S*4a が先になる。同手数では置き換えず、S*2a を bestmove と先頭の行に保つ。
TEST(KomoringHeights, MultiPvKeepsRootRetSqLineAheadOfSameLengthConstruction) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 0;  // go mate は MultiPV を1として扱う。
  Position pos;
  StateInfo state_info;
  pos.set("9/5nk2/9/4+B4/3R5/9/9/9/9 b GSrb3g3s3n4l18p 1", &state_info, Threads[0]);
  EngineOption option = MakeTestOption();
  option.node_limit = std::numeric_limits<std::uint64_t>::max();
  option.enable_root_retsq_line = true;
  option.enable_pv_redundant_interposition = true;
  option.multi_pv = 3;
  KomoringHeights engine;
  engine.Init(option);
  ProgressRecordingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);
  ASSERT_TRUE(output.result_state && output.result_state->pv_quality);
  const Move retsq_move = USI::to_move(pos, "S*2a");
  const Move constructed_move = USI::to_move(pos, "S*4a");
  ASSERT_FALSE(output.result_pv.empty());
  EXPECT_EQ(output.result_pv.front(), retsq_move);
  EXPECT_EQ(output.result_pv_size, 9U);
  EXPECT_EQ(output.result_state->pv_quality->exit, "root_retsq_line");
  ASSERT_FALSE(output.history.empty());
  const auto& last = output.history.back();
  ASSERT_GE(last.size(), 2U);
  ASSERT_FALSE(last[0].pv.empty());
  ASSERT_FALSE(last[1].pv.empty());
  EXPECT_EQ(last[0].pv.front(), retsq_move);
  EXPECT_EQ(last[0].pv.size(), 9U);
  EXPECT_EQ(last[1].pv.front(), constructed_move);
  EXPECT_EQ(last[1].pv.size(), 9U);
}

// Threads 2 以上の短い証明の修復探索は、go の時間制限を無視した状態で走る。
// 証明の速さに依存しないよう、証明後の最初の出力で止まって期限を切らす。
TEST(KomoringHeights, ShortProofRepairSearchIgnoresGoTimeLimitWithTwoThreads) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 1000;
  constexpr char kSfen[] = "8k/6+B2/7Gs/9/9/9/2n6/9/9 b P3p 1";
  Position pos;
  StateInfo state_info;
  pos.set(kSfen, &state_info, Threads[0]);
  EngineOption option = MakeTestOption();
  option.threads = 2;
  option.node_limit = std::numeric_limits<std::uint64_t>::max();
  option.diag.debug_output = true;
  option.diag.pv_trace = true;
  KomoringHeights engine;
  engine.Init(option);
  struct ExpiringOutput : CapturingOutput {
    using CapturingOutput::operator();
    void operator()(const SearchState& state, std::string_view message) override {
      CapturingOutput::operator()(state, message);
      if (!expired && message.find("event=pv_candidate_start") != std::string_view::npos) {
        expired = true;
        std::this_thread::sleep_for(std::chrono::milliseconds{Search::Limits.mate});
      }
    }
    bool expired{false};
  } output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  Position sub_pos;
  StateInfo sub_state_info;
  sub_pos.set(kSfen, &sub_state_info, Threads[0]);
  std::thread sub_thread{[&] {
    InitializeThread(1);
    engine.Search(sub_pos, 1);
  }};
  engine.Search(pos, 0);
  sub_thread.join();

  int repair_searches = 0;
  for (const auto& message : output.messages) {
    if (message.find("pv construction repair search: clock_ignored=") != std::string::npos) {
      ++repair_searches;
      EXPECT_NE(message.find("clock_ignored=1"), std::string::npos) << message;
    }
  }
  EXPECT_TRUE(output.expired);
  EXPECT_GT(repair_searches, 0);
}

// repair_calls が上限に達したとき、ImproveRootPv の2回目の構築や表示用予約の差し戻しで、
// kh_pv_quality の repair_budget_hit が none に戻らない。
TEST(KomoringHeights, ReportsRepairCallsCapInPvQuality) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;
  Position pos;
  StateInfo state_info;
  pos.set("l5+R1l/4kS3/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL b 3GSP4p 93", &state_info, Threads[0]);
  EngineOption option = MakeTestOption();
  option.node_limit = std::numeric_limits<std::uint64_t>::max();
  option.enable_pv_validation = true;
  option.enable_pv_redundant_interposition = true;
  option.pv_construction_iteration = 4;
  PvWorkBudget::Scope work{0, "repair_calls=1"};
  KomoringHeights engine;
  engine.Init(option);
  ProgressRecordingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  ASSERT_TRUE(output.result_state.has_value());
  ASSERT_TRUE(output.result_state->pv_quality.has_value());
  EXPECT_EQ(output.result_state->pv_quality->repair_budget_hit, "calls");
}

// 修復は repair_nodes の手前に1局面分の予約を残して打ち切る。予約分しか残らない上限も
// kh_pv_quality の repair_budget_hit=nodes と報告する。
TEST(KomoringHeights, ReportsRepairNodesCapWithinReserveInPvQuality) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;
  Position pos;
  StateInfo state_info;
  pos.set("l5+R1l/4kS3/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL b 3GSP4p 93", &state_info, Threads[0]);
  EngineOption option = MakeTestOption();
  option.node_limit = std::numeric_limits<std::uint64_t>::max();
  option.enable_pv_validation = true;
  option.enable_pv_redundant_interposition = true;
  option.pv_construction_iteration = 4;
  PvWorkBudget::Scope work{0, "repair_nodes=1"};
  KomoringHeights engine;
  engine.Init(option);
  ProgressRecordingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  ASSERT_TRUE(output.result_state.has_value());
  ASSERT_TRUE(output.result_state->pv_quality.has_value());
  EXPECT_EQ(output.result_state->pv_quality->repair_budget_hit, "nodes");
}

// go mate は MultiPV の設定を無視して1として扱う。MultiPV=3 の出力は MultiPV=1 と同じ形・同じ手順になる。
TEST(KomoringHeights, GoMateIgnoresMultiPvSetting) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;
  Position pos;
  StateInfo state_info;
  pos.set("l5+R1l/4kS3/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL b 3GSP4p 93", &state_info, Threads[0]);

  const auto run = [&pos](std::uint32_t multi_pv, ProgressRecordingOutput& output) {
    EngineOption option = MakeTestOption();
    option.node_limit = std::numeric_limits<std::uint64_t>::max();
    option.enable_pv_validation = true;
    option.enable_pv_redundant_interposition = true;
    option.pv_construction_iteration = 4;
    option.multi_pv = multi_pv;
    KomoringHeights engine;
    engine.Init(option);
    auto& nodes = ResetSearchNodes();
    std::atomic_bool stop{false};
    NewCountedSearch(engine, pos, output, nodes, stop);
    engine.Search(pos, 0);
  };

  ProgressRecordingOutput single;
  ProgressRecordingOutput triple;
  run(1, single);
  run(3, triple);

  ASSERT_TRUE(single.result_state.has_value());
  ASSERT_TRUE(triple.result_state.has_value());
  EXPECT_EQ(triple.result_pv, single.result_pv);
  EXPECT_FALSE(single.result_state->show_multipv);
  EXPECT_FALSE(triple.result_state->show_multipv);
  for (const auto& info : triple.history) {
    EXPECT_LE(info.size(), 1U);
  }
}

// MultiPV 2 で、2番目の行の構築中と構築後も、確定済みの行のPVと評価値は変わらない。
// 2番目の行がより短い詰みなら順位だけが入れ替わる。
TEST(KomoringHeights, KeepsSettledMultiPvLineStableWhileLaterLineIsConstructed) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  // go mate は MultiPV を無視するので、MultiPV の検証は通常探索（mate なし）で行う。
  Search::Limits.mate = 0;
  Position pos;
  StateInfo state_info;
  pos.set("l5+R1l/4kS3/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL b 3GSP4p 93", &state_info, Threads[0]);
  EngineOption option = MakeTestOption();
  option.node_limit = std::numeric_limits<std::uint64_t>::max();
  option.enable_pv_validation = true;
  option.enable_pv_redundant_interposition = true;
  option.pv_construction_iteration = 4;
  option.multi_pv = 2;
  KomoringHeights engine;
  engine.Init(option);
  ProgressRecordingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  ASSERT_TRUE(output.result_state.has_value());
  std::map<Move, PVInfo> settled;
  std::size_t checked = 0;
  for (const auto& info : output.history) {
    ASSERT_LE(info.size(), 2U);
    for (const auto& entry : settled) {
      const Move move = entry.first;
      const PVInfo& line = entry.second;
      const auto it = std::find_if(info.begin(), info.end(),
                                   [&](const PVInfo& l) { return !l.pv.empty() && l.pv.front() == move; });
      ASSERT_NE(it, info.end()) << "settled line disappeared";
      EXPECT_EQ(it->pv, line.pv);
      EXPECT_EQ(it->score, line.score);
      ++checked;
    }
    // 先頭行が有効で、別の手の行が現れた時点で先頭行を確定済みとみなす。
    if (info.size() == 2 && !info[0].pv.empty() && !info[1].pv.empty() && info[0].pv.front() != info[1].pv.front() &&
        IsValidMatePv(pos, info[0])) {
      settled.emplace(info[0].pv.front(), info[0]);
    }
  }
  EXPECT_FALSE(settled.empty());
  EXPECT_GE(checked, 1U);
}

// 手順構築の resolve 回数と TT 読取を 1 に絞り、通常の構築を確実に失敗させる。
// この harness は node 数を数えないため、pv_nodes では絞れない。
// 修復で根が健全になると修復の手順で構築が成功するので、修復も止める。
EngineOption MakeFailingPvConstructionOption() {
  EngineOption option = MakeTestOption();
  option.node_limit = std::numeric_limits<std::uint64_t>::max();
  option.enable_pv_validation = true;
  option.enable_pv_redundant_interposition = true;
  option.pv_construction_iteration = 4;
  option.diag.pv_work_limits =
      "initial_resolve_calls=1,resolve_calls=1,recovery_resolve_calls=1,initial_tt_reads=1,tt_reads=1,"
      "seed_witness_nodes=0";
  option.diag.pv_disable_proof_cycle_repair = true;
  return option;
}

// 初回の構築が失敗しても、修復で根が健全になれば、健全な証明をたどった手順を初期の完成 PV に使う。
TEST(KomoringHeights, RepairWalkSeedsPvWhenConstructionFails) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;
  Position pos;
  StateInfo state_info;
  pos.set("l5+R1l/4kS3/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL b 3GSP4p 93", &state_info, Threads[0]);
  EngineOption option = MakeFailingPvConstructionOption();
  option.diag.pv_disable_proof_cycle_repair = false;
  option.diag.pv_disable_fail_safe = true;
  KomoringHeights engine;
  engine.Init(option);
  CapturingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  EXPECT_EQ(output.failed_pv_construction_count, 0U);
  EXPECT_TRUE(HasMessage(output, "source=repair_walk"));
  EXPECT_FALSE(HasMessage(output, "could not construct a complete mate sequence"));
  ASSERT_TRUE(output.result_state.has_value());
  ASSERT_EQ(output.result_state->node_state, NodeState::kProven);
  ASSERT_GT(output.result_pv.size(), 1U);
  Node node{pos, NodeType::kOrNode};
  MovesFromRoot pv{output.result_pv.begin(), output.result_pv.end()};
  EXPECT_TRUE(ValidatePvSuffix(node, pv, nullptr));
  EXPECT_TRUE(IsStrictPvTerminal(node, pv));
}

TEST(KomoringHeights, FailSafeFallbackConstructsCompletePvWhenConstructionFails) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;
  Position pos;
  StateInfo state_info;
  pos.set("l5+R1l/4kS3/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL b 3GSP4p 93", &state_info, Threads[0]);
  KomoringHeights engine;
  engine.Init(MakeFailingPvConstructionOption());
  CapturingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  // 初回の構築は失敗するが、fallback の手順を初期の完成 PV として ConstructPv が返す。fallback
  // の採用はログで区別できる。
  EXPECT_EQ(output.failed_pv_construction_count, 0U);
  EXPECT_TRUE(HasMessage(output, "pv construction fallback seed: len="));
  EXPECT_TRUE(HasMessage(output, "pv fail-safe fallback: root_move="));
  EXPECT_TRUE(HasMessage(output, "constructed=1 valid=1"));
  EXPECT_FALSE(HasMessage(output, "could not construct a complete mate sequence"));
  ASSERT_TRUE(output.result_state.has_value());
  ASSERT_EQ(output.result_state->node_state, NodeState::kProven);
  EXPECT_EQ(output.result_state->final_pv_status, FinalPvStatus::kComplete);
  ASSERT_TRUE(output.result_state->pv_quality.has_value());
  EXPECT_EQ(output.result_state->pv_quality->exit, "fail_safe");
  EXPECT_EQ(output.result_state->pv_quality->terminal, "strict");
  ASSERT_GT(output.result_pv.size(), 1U);
  Node node{pos, NodeType::kOrNode};
  MovesFromRoot pv{output.result_pv.begin(), output.result_pv.end()};
  EXPECT_TRUE(ValidatePvSuffix(node, pv, nullptr));
  EXPECT_TRUE(IsStrictPvTerminal(node, pv));
}

// ConstructPv 中の TT の証明が追い出されると、構築失敗の後では fallback が手順を作れないことがある（dificulu 10）。
// fallback の手順は ConstructPv の前に作り、ConstructPv へ初期の完成 PV として渡す。
TEST(KomoringHeights, FailSafeFallbackUsesLineConstructedBeforePvConstruction) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;
  Position pos;
  StateInfo state_info;
  pos.set("l5+R1l/4kS3/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL b 3GSP4p 93", &state_info, Threads[0]);
  KomoringHeights engine;
  engine.Init(MakeFailingPvConstructionOption());
  CapturingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  EXPECT_EQ(output.failed_pv_construction_count, 0U);
  EXPECT_TRUE(HasMessage(output, "constructed=1 valid=1"));
  EXPECT_TRUE(HasMessage(output, "source=seed"));
  ASSERT_TRUE(output.result_state.has_value());
  ASSERT_TRUE(output.result_state->pv_quality.has_value());
  EXPECT_EQ(output.result_state->pv_quality->exit, "fail_safe");
}

TEST(KomoringHeights, FinalContinuationAcceptsOnlyUnfrozenRootMoves) {
  const std::vector<ExtMove> moves{ExtMove{static_cast<Move>(1), 0}, ExtMove{static_cast<Move>(2), 0}};
  const auto proven = tt::SearchResult::MakeProven(HAND_ZERO, MateLen{5}, 0);
  MovesFromRoot pv;
  pv.Emplace(moves[0].move);

  RootMoves root_moves;
  root_moves.NewSearch(moves);
  root_moves[0].UpdateResult(proven);
  root_moves[1].Freeze({}, tt::SearchResult::MakeUnknown(1, 1));
  EXPECT_TRUE(detail::CanContinueFinalRootMove(root_moves, moves[0].move));
  EXPECT_FALSE(detail::CanContinueFinalRootMove(root_moves, static_cast<Move>(3)));

  // 再生の PV 表示が根の手を Freeze した後は受け付けない。再生は構築の前に判定する。
  root_moves[0].Freeze(ToView(pv), proven);
  EXPECT_FALSE(detail::CanContinueFinalRootMove(root_moves, moves[0].move));

  root_moves.NewSearch(moves);
  root_moves[1].Freeze({}, proven);
  EXPECT_FALSE(detail::CanContinueFinalRootMove(root_moves, moves[0].move));
}

TEST(KomoringHeights, FailSafePvLengthIsNotStoredAsRootChildMateLength) {
  EXPECT_TRUE(detail::ShouldStoreRootChildResult(false, false));
  EXPECT_FALSE(detail::ShouldStoreRootChildResult(false, true));
  EXPECT_FALSE(detail::ShouldStoreRootChildResult(true, false));

  // 通常の go で fallback の手順（9 手）を使っても、表示は出て、TT の子は手順長（8）に置き換わらない。
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 0;
  Position pos;
  StateInfo state_info;
  pos.set("l5+R1l/4kS3/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL b 3GSP4p 93", &state_info, Threads[0]);
  KomoringHeights engine;
  engine.Init(MakeFailingPvConstructionOption());
  CapturingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  EXPECT_TRUE(HasMessage(output, "(fail-safe fallback)"));
  ASSERT_TRUE(output.result_state.has_value());
  EXPECT_EQ(output.result_state->node_state, NodeState::kProven);
  EXPECT_EQ(output.result_pv.size(), 9U);
  bool found = false;
  for (const auto& line : engine.DescribeTtState(pos, 1)) {
    if (line.find("tt_state child move=G*5a ") != std::string::npos) {
      found = true;
      EXPECT_NE(line.find("len=4 "), std::string::npos) << line;
    }
  }
  EXPECT_TRUE(found);
}

TEST(KomoringHeights, UserMessageReportsProofPiecesInHand) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;
  Position pos;
  StateInfo state_info;
  // 攻方は金2枚・銀2枚を持つが、5二金の1手詰みに必要な証明駒は金1枚だけである。
  pos.set("4k4/9/4P4/9/9/9/9/9/9 b 2G2S 1", &state_info, Threads[0]);
  KomoringHeights engine;
  EngineOption option = MakeTestOption();
  option.node_limit = std::numeric_limits<std::uint64_t>::max();
  engine.Init(option);
  CapturingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  EXPECT_TRUE(HasMessage(output,
                         "constructing the mate sequence starting with G*5b (proven within 1 plies; "
                         "pieces in hand required for the mate: G)"));
}

TEST(KomoringHeights, DisabledFailSafeReportsConstructionFailure) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;
  Position pos;
  StateInfo state_info;
  pos.set("l5+R1l/4kS3/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL b 3GSP4p 93", &state_info, Threads[0]);
  EngineOption option = MakeFailingPvConstructionOption();
  option.diag.pv_disable_fail_safe = true;
  KomoringHeights engine;
  engine.Init(option);
  CapturingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  EXPECT_EQ(output.failed_pv_construction_count, 1U);
  EXPECT_FALSE(HasMessage(output, "pv fail-safe fallback"));
  EXPECT_TRUE(HasMessage(output, "could not construct a complete mate sequence"));
  ASSERT_TRUE(output.result_state.has_value());
  EXPECT_NE(output.result_state->node_state, NodeState::kProven);
  EXPECT_TRUE(output.result_pv.empty());
}

// fixture の捕捉中は ConstructPv の前に fallback を作らないが、構築に失敗した後では作って返す（dificulu 09）。
TEST(KomoringHeights, FailSafeFallbackConstructsLineAfterConstructionWhileCapturingFixture) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;
  Position pos;
  StateInfo state_info;
  pos.set("l5+R1l/4kS3/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL b 3GSP4p 93", &state_info, Threads[0]);
  std::string dir_template = "/tmp/kh_fail_safe_capture_XXXXXX";
  ASSERT_NE(mkdtemp(dir_template.data()), nullptr);
  const auto remove_dir = Defer([&dir_template] {
    nftw(
        dir_template.c_str(), [](const char* path, const struct stat*, int, struct FTW*) { return std::remove(path); },
        8, FTW_DEPTH | FTW_PHYS);
  });
  const std::string capture_path = dir_template + "/fixture.bin";
  EngineOption option = MakeFailingPvConstructionOption();
  option.diag.pv_capture = capture_path;
  KomoringHeights engine;
  engine.Init(option);
  CapturingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  EXPECT_EQ(output.failed_pv_construction_count, 1U);
  EXPECT_TRUE(HasMessage(output, "constructed=1 valid=1"));
  EXPECT_TRUE(HasMessage(output, "source=after_construction"));
  EXPECT_FALSE(HasMessage(output, "could not construct a complete mate sequence"));
  ASSERT_TRUE(output.result_state.has_value());
  ASSERT_TRUE(output.result_state->pv_quality.has_value());
  EXPECT_EQ(output.result_state->pv_quality->exit, "fail_safe");
  Node node{pos, NodeType::kOrNode};
  MovesFromRoot pv{output.result_pv.begin(), output.result_pv.end()};
  EXPECT_TRUE(ValidatePvSuffix(node, pv, nullptr));
  EXPECT_TRUE(IsStrictPvTerminal(node, pv));
}

// `diag_pv_capture_user_result` を指定した捕捉では、通常の探索と同じく ConstructPv の前に fallback を作り、
// 初期の完成 PV として渡す。
TEST(KomoringHeights, CaptureUserResultSeedsFailSafeBeforeConstruction) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;
  Position pos;
  StateInfo state_info;
  pos.set("l5+R1l/4kS3/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL b 3GSP4p 93", &state_info, Threads[0]);
  std::string dir_template = "/tmp/kh_fail_safe_capture_XXXXXX";
  ASSERT_NE(mkdtemp(dir_template.data()), nullptr);
  const auto remove_dir = Defer([&dir_template] {
    nftw(
        dir_template.c_str(), [](const char* path, const struct stat*, int, struct FTW*) { return std::remove(path); },
        8, FTW_DEPTH | FTW_PHYS);
  });
  const std::string capture_path = dir_template + "/fixture.bin";
  EngineOption option = MakeFailingPvConstructionOption();
  option.diag.pv_capture = capture_path;
  option.diag.pv_capture_user_result = true;
  KomoringHeights engine;
  engine.Init(option);
  CapturingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  EXPECT_EQ(output.failed_pv_construction_count, 0U);
  EXPECT_TRUE(HasMessage(output, "constructed=1 valid=1"));
  EXPECT_TRUE(HasMessage(output, "source=seed"));
  ASSERT_TRUE(output.result_state.has_value());
  ASSERT_TRUE(output.result_state->pv_quality.has_value());
  EXPECT_EQ(output.result_state->pv_quality->exit, "fail_safe");
}

TEST(KomoringHeights, ConstructsInitialPvWithinSharedReadBudget) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 120000;
  Position pos;
  StateInfo state_info;
  pos.set("1k7/9/3+P5/9/N8/9/9/9/3R5 b SPr2b4g3s3n4l16p 1", &state_info, Threads[0]);
  EngineOption option = MakeTestOption();
  option.hash_mb = 256;
  option.node_limit = std::numeric_limits<std::uint64_t>::max();
  option.enable_pv_validation = true;
  option.enable_pv_redundant_interposition = true;
  option.pv_construction_iteration = 0;
  KomoringHeights engine;
  engine.Init(option);
  CapturingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  ASSERT_TRUE(output.result_state.has_value());
  ASSERT_EQ(output.result_state->node_state, NodeState::kProven);
  ASSERT_FALSE(output.result_pv.empty());
  Node node{pos, NodeType::kOrNode};
  MovesFromRoot pv{output.result_pv.begin(), output.result_pv.end()};
  EXPECT_TRUE(ValidatePvSuffix(node, pv, nullptr));
}

// 捕獲後上界(fcap)の無い打合も、捕獲後の局面を調べて無駄合なら除く。
// 期待値はどちらもメモ定義の厳密解(exact_memo_probe の shortest-line)と同じ3手。
// 1局面目は捕獲後局面の短縮の呼出数か局面数の上限が小さいと、9i9g B*9c から始まる5手が残る。
// 名前は tests/slow_gtests.txt の登録に合わせて旧名のままにしている。内容は無駄合の打合を除く確認。
TEST(KomoringHeights, RetainsLongerInterpositionWithoutFixedCaptureProof) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 120000;
  struct Case {
    const char* sfen;
    std::vector<std::string> expected_pv;
  };
  const std::vector<Case> cases{
      {"k8/9/9/1L7/9/9/r8/9/L8 b r2b4g4s4n2l18p 1", {"9i9g", "P*9b", "R*8a"}},
      {"k8/9/9/9/r8/LL7/9/9/9 b r2b4g4s4n2l18p 1", {"9f9e", "P*9b", "R*8a"}},
  };
  for (const auto& [sfen, expected_pv] : cases) {
    Position pos;
    StateInfo state_info;
    pos.set(sfen, &state_info, Threads[0]);
    EngineOption option = MakeTestOption();
    option.hash_mb = 16;
    option.node_limit = std::numeric_limits<std::uint64_t>::max();
    option.enable_pv_validation = true;
    option.enable_pv_redundant_interposition = true;
    option.pv_construction_iteration = 4;
    KomoringHeights engine;
    engine.Init(option);
    CapturingOutput output;
    auto& nodes = ResetSearchNodes();
    std::atomic_bool stop{false};
    NewCountedSearch(engine, pos, output, nodes, stop);
    engine.Search(pos, 0);

    ASSERT_TRUE(output.result_state.has_value());
    ASSERT_EQ(output.result_state->node_state, NodeState::kProven);
    std::vector<std::string> actual_pv;
    for (const Move move : output.result_pv) {
      actual_pv.push_back(USI::move(move));
    }
    EXPECT_EQ(actual_pv, expected_pv) << sfen;
    Node node{pos, NodeType::kOrNode};
    MovesFromRoot pv{output.result_pv.begin(), output.result_pv.end()};
    EXPECT_TRUE(ValidatePvSuffix(node, pv, nullptr));
    EXPECT_TRUE(IsStrictPvTerminal(node, pv));
  }
}

TEST(KomoringHeights, KeepsInitialPvWhenStoppedAtRootImprovement) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;
  Position pos;
  StateInfo state_info;
  pos.set("l5+R1l/4kS3/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL b 3GSP4p 93", &state_info, Threads[0]);
  EngineOption option = MakeTestOption();
  option.node_limit = std::numeric_limits<std::uint64_t>::max();
  option.enable_pv_validation = true;
  option.enable_pv_redundant_interposition = true;
  option.pv_construction_iteration = 4;
  KomoringHeights engine;
  engine.Init(option);
  std::atomic_bool stop{false};
  struct StopOutput : CapturingOutput {
    explicit StopOutput(std::atomic_bool& stop) : stop_{stop} {}
    void operator()(const SearchState& state, std::string_view message) override {
      CapturingOutput::operator()(state, message);
      if (message.find("root pv improvement start") != std::string_view::npos) {
        stop_.store(true);
      }
    }
    std::atomic_bool& stop_;
  } output{stop};
  auto& nodes = ResetSearchNodes();
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  ASSERT_TRUE(stop.load());
  ASSERT_TRUE(output.result_state.has_value());
  ASSERT_EQ(output.result_state->node_state, NodeState::kProven);
  ASSERT_EQ(output.result_pv.size(), 5U);
  EXPECT_EQ(output.result_pv.front(), USI::to_move(pos, "G*5a"));
  Node node{pos, NodeType::kOrNode};
  MovesFromRoot pv{output.result_pv.begin(), output.result_pv.end()};
  EXPECT_TRUE(ValidatePvSuffix(node, pv, nullptr));
}

// Position が数える Threads[0]->nodes を探索が読み、node 上限で止まる。
TEST(KomoringHeights, NodeLimitStopsSearchThroughPositionNodeCount) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;
  Position pos;
  StateInfo state_info;
  pos.set("l5+R1l/4kS3/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL b 3GSP4p 93", &state_info, Threads[0]);
  EngineOption option = MakeTestOption();
  option.node_limit = 200;
  KomoringHeights engine;
  engine.Init(option);
  CapturingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  EXPECT_NE(engine.Monitor().NodeCount(), 0U);
  EXPECT_GE(engine.Monitor().NodeCount(), option.node_limit);
  ASSERT_TRUE(output.result_state.has_value());
  EXPECT_EQ(output.result_state->node_state, NodeState::kUnknown);
}

// 図巧36番の4手目の後。8a8e の不成だけが詰み、成の不詰の証明には約20万 node かかる(打歩詰)。
// 根の展開でも、成の決着を待たずに不成を公開する。
TEST(KomoringHeights, OpensRootNonPromotionBeforePromotionIsDisproven) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 60000;
  Position pos;
  StateInfo state_info;
  pos.set("1R7/9/g1+P6/+P2s5/1+bk+pg4/1N1Rl4/Pn+p6/3S5/9 b 2N3Pb2g2s3lp 5", &state_info, Threads[0]);
  EngineOption option = MakeTestOption();
  option.node_limit = 150000;
  option.enable_final_pv_construction = false;
  KomoringHeights engine;
  engine.Init(option);
  CapturingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  ASSERT_TRUE(output.result_state.has_value());
  EXPECT_EQ(output.result_state->node_state, NodeState::kProven);
  ASSERT_FALSE(output.result_pv.empty());
  EXPECT_EQ(output.result_pv.front(), USI::to_move(pos, "8a8e"));
}

// 小さい Hash で通常表が埋まり、追い出しながらでも証明に至る。
TEST(KomoringHeights, SmallHashSolvesWhileEvicting) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;
  Position pos;
  StateInfo state_info;
  pos.set("9/9/9/2+R6/5S3/5k1+P1/5B2R/9/9 b b4g3s4n4l17p 1", &state_info, Threads[0]);
  EngineOption option = MakeTestOption();
  option.hash_mb = 1;
  option.node_limit = std::numeric_limits<std::uint64_t>::max();
  option.enable_final_pv_construction = false;
  KomoringHeights engine;
  engine.Init(option);
  CapturingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  EXPECT_GT(engine.Tt().GetRegularTable().CalculateHashRate(), 0.5);
  ASSERT_TRUE(output.result_state.has_value());
  EXPECT_EQ(output.result_state->node_state, NodeState::kProven);
}

TEST(KomoringHeights, KeepsValidatedPvWhenNodeLimitStopsInitialConstruction) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;
  Position pos;
  StateInfo state_info;
  pos.set("l5+R1l/4kS3/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL b 3GSP4p 93", &state_info, Threads[0]);
  EngineOption option = MakeTestOption();
  option.node_limit = 100000;
  option.enable_pv_validation = true;
  option.enable_pv_redundant_interposition = true;
  option.pv_construction_iteration = 4;
  KomoringHeights engine;
  engine.Init(option);
  auto& nodes = ResetSearchNodes();
  struct LimitOutput : CapturingOutput {
    LimitOutput(std::atomic_uint64_t& nodes, std::uint64_t limit) : nodes_{nodes}, limit_{limit} {}
    void operator()(const SearchState& state, std::string_view message) override {
      CapturingOutput::operator()(state, message);
      if (message.find("pv construction result: success=1") != std::string_view::npos) {
        nodes_.store(limit_);
      }
    }
    std::atomic_uint64_t& nodes_;
    std::uint64_t limit_;
  } output{nodes, option.node_limit};
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  ASSERT_GE(nodes.load(), option.node_limit);
  ASSERT_TRUE(output.result_state.has_value());
  ASSERT_EQ(output.result_state->node_state, NodeState::kProven);
  ASSERT_EQ(output.result_pv.size(), 5U);
  EXPECT_EQ(output.result_pv.front(), USI::to_move(pos, "G*5a"));
  Node node{pos, NodeType::kOrNode};
  MovesFromRoot pv{output.result_pv.begin(), output.result_pv.end()};
  EXPECT_TRUE(ValidatePvSuffix(node, pv, nullptr));
}

TEST(KomoringHeights, KeepsCompletedPvWhenExternalStopArrivesAfterProofWithoutNodesLimit) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;
  Position pos;
  StateInfo state_info;
  pos.set("l5+R1l/4kS3/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL b 3GSP4p 93", &state_info, Threads[0]);
  EngineOption option = MakeTestOption();
  option.node_limit = std::numeric_limits<std::uint64_t>::max();
  option.enable_pv_validation = true;
  option.enable_pv_redundant_interposition = true;
  option.pv_construction_iteration = 4;
  KomoringHeights engine;
  engine.Init(option);
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  // 完成 PV の構築成功を観測した直後に外部 stop を立て、最終検証の前に stop が届く状況を作る。
  struct StopOutput : CapturingOutput {
    explicit StopOutput(std::atomic_bool& stop) : stop_{stop} {}
    void operator()(const SearchState& state, std::string_view message) override {
      CapturingOutput::operator()(state, message);
      if (message.find("pv construction result: success=1") != std::string_view::npos) {
        stop_.store(true);
      }
    }
    std::atomic_bool& stop_;
  } output{stop};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  ASSERT_TRUE(stop.load());
  ASSERT_TRUE(output.result_state.has_value());
  EXPECT_EQ(output.result_state->node_state, NodeState::kProven);
  EXPECT_EQ(output.result_state->final_pv_status, FinalPvStatus::kComplete);
  ASSERT_EQ(output.result_pv.size(), 5U);
  Node node{pos, NodeType::kOrNode};
  const MovesFromRoot pv{output.result_pv.begin(), output.result_pv.end()};
  EXPECT_TRUE(ValidatePvSuffix(node, pv, nullptr));
}

TEST(KomoringHeights, RequiresStopCertificateWhenPvConstructionIsNotCompletedAtNodeLimit) {
  for (const auto& [construct_pv, validate_pv] :
       {std::pair{true, true}, std::pair{false, false}, std::pair{false, true}}) {
    SearchLimitsScope limits_scope;
    Search::Limits = Search::LimitsType{};
    Search::Limits.mate = 10000;
    Position pos;
    StateInfo state_info;
    pos.set("l5+R1l/4kS3/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL b 3GSP4p 93", &state_info, Threads[0]);
    EngineOption option = MakeTestOption();
    option.node_limit = 100000;
    option.enable_pv_validation = validate_pv;
    option.enable_final_pv_construction = construct_pv;
    KomoringHeights engine;
    engine.Init(option);
    auto& nodes = ResetSearchNodes();
    struct LimitOutput : CapturingOutput {
      LimitOutput(std::atomic_uint64_t& nodes, std::uint64_t limit, bool construct_pv)
          : nodes_{nodes}, limit_{limit}, construct_pv_{construct_pv} {}
      void operator()(const SearchState& state, std::string_view message) override {
        CapturingOutput::operator()(state, message);
        if (message.find(construct_pv_ ? "pv construction result: success=1" : "pv construction skipped:") !=
            std::string_view::npos) {
          nodes_.store(limit_);
        }
      }
      std::atomic_uint64_t& nodes_;
      std::uint64_t limit_;
      bool construct_pv_;
    } output{nodes, option.node_limit, construct_pv};
    std::atomic_bool stop{false};
    NewCountedSearch(engine, pos, output, nodes, stop);
    engine.Search(pos, 0);
    ASSERT_GE(nodes.load(), option.node_limit);
    ASSERT_TRUE(output.result_state.has_value());
    if (HasMessage(output, "pv stop certificate completed=1")) {
      EXPECT_EQ(output.result_state->node_state, NodeState::kProven);
      Node node{pos, NodeType::kOrNode};
      const MovesFromRoot pv{output.result_pv.begin(), output.result_pv.end()};
      EXPECT_TRUE(ValidatePvSuffix(node, pv, nullptr));
      EXPECT_TRUE(IsStrictPvTerminal(node, pv));
    } else {
      EXPECT_EQ(output.result_state->node_state, NodeState::kUnknown);
      EXPECT_TRUE(output.result_pv.empty());
    }
  }
}

TEST(KomoringHeights, KeepsInitialPvWhenNodeLimitStopsRootImprovement) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;
  Position pos;
  StateInfo state_info;
  pos.set("l5+R1l/4kS3/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL b 3GSP4p 93", &state_info, Threads[0]);
  EngineOption option = MakeTestOption();
  option.node_limit = 100000;
  option.enable_pv_validation = true;
  option.enable_pv_redundant_interposition = true;
  option.pv_construction_iteration = 4;
  KomoringHeights engine;
  engine.Init(option);
  auto& nodes = ResetSearchNodes();
  struct LimitOutput : CapturingOutput {
    LimitOutput(std::atomic_uint64_t& nodes, std::uint64_t limit) : nodes_{nodes}, limit_{limit} {}
    void operator()(const SearchState& state, std::string_view message) override {
      CapturingOutput::operator()(state, message);
      if (message.find("root pv improvement start") != std::string_view::npos) {
        nodes_.store(limit_);
      }
    }
    std::atomic_uint64_t& nodes_;
    std::uint64_t limit_;
  } output{nodes, option.node_limit};
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  ASSERT_GE(nodes.load(), option.node_limit);
  ASSERT_TRUE(output.result_state.has_value());
  ASSERT_EQ(output.result_state->node_state, NodeState::kProven);
  ASSERT_EQ(output.result_pv.size(), 5U);
  EXPECT_EQ(output.result_pv.front(), USI::to_move(pos, "G*5a"));
  Node node{pos, NodeType::kOrNode};
  MovesFromRoot pv{output.result_pv.begin(), output.result_pv.end()};
  EXPECT_TRUE(ValidatePvSuffix(node, pv, nullptr));
}

// 上限で止まった改善でも、検証済みの短い候補(3a4a からの3手)は採る。最初の構築は G*5a からの5手。
TEST(KomoringHeights, AdoptsValidatedImprovementWhenNodeLimitStopsRootImprovement) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 0;
  Position pos;
  StateInfo state_info;
  pos.set("l5+R1l/4kS3/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL b 3GSP4p 93", &state_info, Threads[0]);
  EngineOption option = MakeTestOption();
  option.node_limit = 100000;
  option.enable_pv_validation = true;
  option.enable_pv_redundant_interposition = true;
  option.pv_construction_iteration = 4;
  KomoringHeights engine;
  engine.Init(option);
  auto& nodes = ResetSearchNodes();
  struct LimitOutput : CapturingOutput {
    LimitOutput(std::atomic_uint64_t& nodes, std::uint64_t limit) : nodes_{nodes}, limit_{limit} {}
    void operator()(const SearchState& state, std::string_view message) override {
      CapturingOutput::operator()(state, message);
      if (message.find("root pv improvement start") != std::string_view::npos) {
        nodes_.store(limit_);
      }
    }
    std::atomic_uint64_t& nodes_;
    std::uint64_t limit_;
  } output{nodes, option.node_limit};
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  ASSERT_GE(nodes.load(), option.node_limit);
  ASSERT_TRUE(output.result_state.has_value());
  ASSERT_EQ(output.result_state->node_state, NodeState::kProven);
  ASSERT_EQ(output.result_pv.size(), 3U);
  EXPECT_EQ(output.result_pv.front(), USI::to_move(pos, "3a4a"));
  Node node{pos, NodeType::kOrNode};
  MovesFromRoot pv{output.result_pv.begin(), output.result_pv.end()};
  EXPECT_TRUE(ValidatePvSuffix(node, pv, nullptr));
  EXPECT_TRUE(IsStrictPvTerminal(node, pv));
}

// go mate でも、上限で止まった改善が認証した短い手順(3a4a からの3手)を返す。最初の構築の認証は G*5a からの5手。
// 改善の暫定表示に3手が出た時点で上限に達させる。
TEST(KomoringHeights, ReturnsCertifiedImprovementAtNodeLimitInMateSearch) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;
  Position pos;
  StateInfo state_info;
  pos.set("l5+R1l/4kS3/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL b 3GSP4p 93", &state_info, Threads[0]);
  EngineOption option = MakeTestOption();
  option.node_limit = 100000000;
  option.enable_pv_validation = true;
  option.enable_pv_redundant_interposition = true;
  option.pv_construction_iteration = 4;
  KomoringHeights engine;
  engine.Init(option);
  auto& nodes = ResetSearchNodes();
  struct LimitOutput : CapturingOutput {
    LimitOutput(std::atomic_uint64_t& nodes, std::uint64_t limit, Move improved)
        : nodes_{nodes}, limit_{limit}, improved_{improved} {}
    void operator()(const SearchState& state, const MultiPVInfo& multi_pv) override {
      CapturingOutput::operator()(state, multi_pv);
      if (improvement_started_ && !multi_pv.empty() && multi_pv.front().pv.size() == 3 &&
          multi_pv.front().pv.front() == improved_) {
        nodes_.store(limit_);
      }
    }
    void operator()(const SearchState& state, std::string_view message) override {
      CapturingOutput::operator()(state, message);
      improvement_started_ =
          improvement_started_ || message.find("root pv improvement start") != std::string_view::npos;
    }
    std::atomic_uint64_t& nodes_;
    std::uint64_t limit_;
    Move improved_;
    bool improvement_started_{false};
  } output{nodes, option.node_limit, USI::to_move(pos, "3a4a")};
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  ASSERT_GE(nodes.load(), option.node_limit);
  ASSERT_TRUE(output.result_state.has_value());
  ASSERT_EQ(output.result_state->node_state, NodeState::kProven);
  ASSERT_EQ(output.result_pv.size(), 3U);
  EXPECT_EQ(output.result_pv.front(), USI::to_move(pos, "3a4a"));
  Node node{pos, NodeType::kOrNode};
  const MovesFromRoot pv{output.result_pv.begin(), output.result_pv.end()};
  EXPECT_TRUE(ValidatePvSuffix(node, pv, nullptr));
  EXPECT_TRUE(IsStrictPvTerminal(node, pv));
}

TEST(KomoringHeights, RequiresStopCertificateAtRootImprovement) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;
  Position pos;
  StateInfo state_info;
  pos.set("l5+R1l/4kS3/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL b 3GSP4p 93", &state_info, Threads[0]);
  EngineOption option = MakeTestOption();
  option.node_limit = 100000;
  option.enable_pv_validation = true;
  option.enable_pv_redundant_interposition = true;
  option.pv_construction_iteration = 4;
  KomoringHeights engine;
  engine.Init(option);
  auto& nodes = ResetSearchNodes();
  struct LimitOutput : CapturingOutput {
    LimitOutput(std::atomic_uint64_t& nodes, std::uint64_t limit) : nodes_{nodes}, limit_{limit} {}
    void operator()(const SearchState& state, std::string_view message) override {
      CapturingOutput::operator()(state, message);
      if (message.find("root pv improvement start") != std::string_view::npos) {
        nodes_.store(limit_);
      }
    }
    std::atomic_uint64_t& nodes_;
    std::uint64_t limit_;
  } output{nodes, option.node_limit};
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  ASSERT_GE(nodes.load(), option.node_limit);
  ASSERT_TRUE(output.result_state.has_value());
  if (HasMessage(output, "pv stop certificate completed=1")) {
    EXPECT_EQ(output.result_state->node_state, NodeState::kProven);
    Node node{pos, NodeType::kOrNode};
    const MovesFromRoot pv{output.result_pv.begin(), output.result_pv.end()};
    EXPECT_TRUE(ValidatePvSuffix(node, pv, nullptr));
    EXPECT_TRUE(IsStrictPvTerminal(node, pv));
  } else {
    EXPECT_EQ(output.result_state->node_state, NodeState::kUnknown);
    EXPECT_TRUE(output.result_pv.empty());
  }
}

TEST(KomoringHeights, InitWithEmptyParameterPathUsesDefaults) {
  g_evaluation_parameters.pt_values.front() = 123;

  KomoringHeights engine;
  engine.Init(MakeTestOption());

  EXPECT_EQ(g_evaluation_parameters.pt_values, detail::kDefaultPtValues);
}

TEST(KomoringHeights, OutputsTimeoutWhenNodeLimitStopsBeforeBestMove) {
  Position pos;
  StateInfo state_info;
  pos.set("1R7/9/g1+P6/+P2s5/1+bk+pg4/GN1Rl4/Pn+p6/3S5/9 b B2N3Pg2s3l1p 1", &state_info, Threads[0]);

  KomoringHeights engine;
  engine.Init(MakeTestOption());

  CapturingOutput output;
  auto& nodes = ResetSearchNodes(1);
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  ASSERT_TRUE(output.result_state.has_value());
  EXPECT_EQ(output.result_state->node_state, NodeState::kUnknown);
  EXPECT_TRUE(output.result_state->best_move.has_value());
  EXPECT_EQ(output.result_pv_size, 0U);
}

TEST(KomoringHeights, NodeLimitReturnsOnlyCompletedProofAtBothPvStages) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;
  // 340 は、証明の修復と修復後の証明の先読みつき追跡 (約35 node) を終えた後に、stop 時の証明を完成できる node 上限。
  // 12000 は、最初の手順構築と証明の検証を終えて根の改善へ入れる node 上限。
  // 最初の手順構築は、代替手を探し残す間は段を重ねるので約1万 node を使う。
  // 同じ frontier を候補の採否によらず一度再実行するので、これより小さい上限では根の改善へ届かない。
  for (const std::uint64_t limit : {200U, 340U, 12000U}) {
    SCOPED_TRACE(limit);
    Position pos;
    StateInfo state_info;
    pos.set("l5+R1l/4kS3/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL b 3GSP4p 93", &state_info, Threads[0]);
    EngineOption option = MakeTestOption();
    option.node_limit = limit;
    option.enable_pv_validation = true;
    option.enable_pv_redundant_interposition = true;
    option.pv_construction_iteration = 4;
    KomoringHeights engine;
    engine.Init(option);
    CapturingOutput output;
    auto& nodes = ResetSearchNodes();
    std::atomic_bool stop{false};
    NewCountedSearch(engine, pos, output, nodes, stop);
    engine.Search(pos, 0);
    ASSERT_GE(nodes.load(), limit);
    ASSERT_TRUE(output.result_state);
    if (limit == 200) {
      EXPECT_EQ(output.result_state->node_state, NodeState::kUnknown);
      EXPECT_TRUE(output.result_pv.empty());
      EXPECT_FALSE(HasMessage(output, "pv stop certificate completed=1"));
      continue;
    }
    EXPECT_TRUE(HasMessage(output, "pv stop certificate completed=1"));
    EXPECT_EQ(HasMessage(output, "root pv improvement start"), limit == 12000);
    ASSERT_EQ(output.result_state->node_state, NodeState::kProven);
    ASSERT_FALSE(output.result_pv.empty());
    Node node{pos, NodeType::kOrNode};
    MovesFromRoot pv{output.result_pv.begin(), output.result_pv.end()};
    EXPECT_TRUE(ValidatePvSuffix(node, pv, nullptr));
    EXPECT_TRUE(IsStrictPvTerminal(node, pv));
  }
}

TEST(KomoringHeights, ExternalStopReturnsCurrentBestWithoutReadingCapturedProof) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;
  for (const std::string_view event : {"pv construction start:", "pv stop certificate completed=1",
                                       "pv construction result: success=1", "root pv improvement start"}) {
    SCOPED_TRACE(event);
    Position pos;
    StateInfo state_info;
    pos.set("l5+R1l/4kS3/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL b 3GSP4p 93", &state_info, Threads[0]);
    EngineOption option = MakeTestOption();
    option.node_limit = 100000;
    option.enable_pv_validation = true;
    option.enable_pv_redundant_interposition = true;
    option.pv_construction_iteration = 4;
    KomoringHeights engine;
    engine.Init(option);
    auto& nodes = ResetSearchNodes();
    std::atomic_bool stop{false};
    struct StopAtEvent : CapturingOutput {
      StopAtEvent(std::atomic_bool& flag, std::string_view event) : flag{flag}, event{event} {}
      void operator()(const SearchState& state, std::string_view message) override {
        CapturingOutput::operator()(state, message);
        if (message.find(event) != std::string_view::npos) {
          flag.store(true);
        }
      }
      std::atomic_bool& flag;
      std::string_view event;
    } output{stop, event};
    NewCountedSearch(engine, pos, output, nodes, stop);
    engine.Search(pos, 0);
    ASSERT_TRUE(stop.load());
    ASSERT_LT(nodes.load(), option.node_limit);
    ASSERT_TRUE(output.result_state);
    // 外部stopは捕捉済みの証明を読み直さず、その時点で確定している最良PVをそのまま返す。
    if (event == "pv construction start:") {
      EXPECT_FALSE(HasMessage(output, "pv stop certificate completed="));
    }
    ASSERT_EQ(output.result_state->node_state, NodeState::kProven);
    EXPECT_EQ(output.result_state->final_pv_status, FinalPvStatus::kComplete);
    ASSERT_FALSE(output.result_pv.empty());
    Node node{pos, NodeType::kOrNode};
    MovesFromRoot pv{output.result_pv.begin(), output.result_pv.end()};
    EXPECT_TRUE(ValidatePvSuffix(node, pv, nullptr));
    EXPECT_TRUE(IsStrictPvTerminal(node, pv));
  }
}

TEST(KomoringHeights, CompletedStopProofIsClearedForNextSearch) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;
  Position pos;
  StateInfo state_info;
  pos.set("l5+R1l/4kS3/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL b 3GSP4p 93", &state_info, Threads[0]);
  EngineOption option = MakeTestOption();
  option.node_limit = 340;
  option.enable_pv_validation = true;
  option.enable_pv_redundant_interposition = true;
  option.pv_construction_iteration = 4;
  KomoringHeights engine;
  engine.Init(option);
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  CapturingOutput first;
  NewCountedSearch(engine, pos, first, nodes, stop);
  engine.Search(pos, 0);
  ASSERT_TRUE(first.result_state);
  ASSERT_EQ(first.result_state->node_state, NodeState::kProven);
  ASSERT_TRUE(HasMessage(first, "pv stop certificate completed=1"));

  nodes.store(option.node_limit);
  CapturingOutput second;
  NewCountedSearch(engine, pos, second, nodes, stop);
  engine.Search(pos, 0);
  ASSERT_TRUE(second.result_state);
  EXPECT_EQ(second.result_state->node_state, NodeState::kUnknown);
  EXPECT_TRUE(second.result_pv.empty());
}

TEST(KomoringHeights, DefenseRootProofCertificateIsUsedOnlyAtNodeLimit) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;
  Time.reset();
  Position pos;
  StateInfo state_info;
  StateInfo child_state;
  pos.set("l5+R1l/4kS3/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL b 3GSP4p 93", &state_info, Threads[0]);
  const Move attack = USI::to_move(pos, "G*5a");
  pos.do_move(attack, child_state);
  ASSERT_TRUE(pos.in_check());
  ASSERT_GT(MoveList<LEGAL_ALL>{pos}.size(), 1U);
  EngineOption option = MakeTestOption();
  option.node_limit = 100000;
  option.enable_pv_validation = true;
  option.enable_pv_redundant_interposition = true;
  option.pv_construction_iteration = 4;
  KomoringHeights engine;
  engine.Init(option);
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  struct StopOnRootProof : CapturingOutput {
    explicit StopOnRootProof(std::atomic_bool& flag) : flag{flag} {}
    void operator()(const SearchState& state, std::string_view message) override {
      CapturingOutput::operator()(state, message);
      if (message.find("root stop certificate completed=1") != std::string_view::npos) {
        flag.store(true);
      }
    }
    std::atomic_bool& flag;
  } output{stop};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);
  EXPECT_FALSE(HasMessage(output, "pv stop certificate completed="));
  ASSERT_TRUE(HasMessage(output, "root stop certificate completed=1"));
  ASSERT_TRUE(stop.load());
  ASSERT_TRUE(output.result_state);
  // 外部stopでは捕捉済みの証明を返さず、確定済みの子がなければ未解決として即時に返す。
  EXPECT_EQ(output.result_state->node_state, NodeState::kUnknown);
  EXPECT_TRUE(output.result_pv.empty());
  Node node{pos, NodeType::kAndNode};

  option.node_limit = nodes.load() + 1;
  KomoringHeights limited_engine;
  limited_engine.Init(option);
  nodes.store(0);
  stop.store(false);
  Time.reset();
  CapturingOutput limited_output;
  NewCountedSearch(limited_engine, pos, limited_output, nodes, stop);
  limited_engine.Search(pos, 0);
  ASSERT_GE(nodes.load(), option.node_limit);
  ASSERT_TRUE(HasMessage(limited_output, "root stop certificate completed=1"));
  ASSERT_TRUE(limited_output.result_state);
  EXPECT_EQ(limited_output.result_state->node_state, NodeState::kProven);
  MovesFromRoot limited_pv{limited_output.result_pv.begin(), limited_output.result_pv.end()};
  EXPECT_TRUE(ValidatePvSuffix(node, limited_pv, nullptr));
  EXPECT_TRUE(IsStrictPvTerminal(node, limited_pv));
}

TEST(KomoringHeights, OutputsAllSearchInfoOnMainThread) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};

  Position main_pos;
  StateInfo main_state_info;
  main_pos.set("4k4/4G4/4P4/9/9/9/9/9/9 w 2R2B3G4S4N4L17P 2", &main_state_info, Threads[0]);
  Position gc_pos;
  StateInfo gc_state_info;
  gc_pos.set("4k4/4G4/4P4/9/9/9/9/9/9 w 2R2B3G4S4N4L17P 2", &gc_state_info, Threads[0]);

  EngineOption option = MakeTestOption();
  option.hash_mb = 1;
  option.threads = 2;
  option.node_limit = 10;

  KomoringHeights engine;
  engine.Init(option);

  ThreadRecordingOutput output;
  std::atomic_uint64_t node_count{0};
  const NodeCounters nodes{&node_count};
  std::atomic_bool stop{false};
  main_pos.set_nodes(&node_count);
  engine.NewSearch(main_pos, output, nodes, stop);
  std::thread gc_thread{[&] {
    InitializeThread(1);
    engine.Search(gc_pos, 1);
  }};
  engine.Search(main_pos, 0);
  gc_thread.join();

  const auto owner_thread = std::this_thread::get_id();
  const std::lock_guard lock{output.mutex};
  ASSERT_FALSE(output.caller_threads.empty());
  for (const auto caller_thread : output.caller_threads) {
    EXPECT_EQ(caller_thread, owner_thread);
  }
}

TEST(KomoringHeights, HandlesOrRootWithoutCheckingMoves) {
  Position pos;
  StateInfo state_info;
  pos.set("lnsgkgsnl/1r5b1/ppppppppp/9/9/9/PPPPPPPPP/1B5R1/LNSGKGSNL b - 1", &state_info, Threads[0]);

  KomoringHeights engine;
  engine.Init(MakeTestOption());

  CapturingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  ASSERT_TRUE(output.result_state.has_value());
  EXPECT_EQ(output.result_state->node_state, NodeState::kDisproven);
  EXPECT_FALSE(output.result_state->best_move.has_value());
  EXPECT_EQ(output.result_pv_size, 0U);
}

TEST(KomoringHeights, HandlesAndRootWithoutLegalEvasions) {
  Position pos;
  StateInfo state_info;
  pos.set("4k4/4G4/4P4/9/9/9/9/9/9 w 2R2B3G4S4N4L17P 2", &state_info, Threads[0]);
  ASSERT_TRUE(pos.in_check());
  ASSERT_EQ(MoveList<LEGAL_ALL>(pos).size(), 0U);

  KomoringHeights engine;
  engine.Init(MakeTestOption());

  CapturingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  ASSERT_TRUE(output.result_state.has_value());
  EXPECT_EQ(output.result_state->node_state, NodeState::kProven);
  EXPECT_FALSE(output.result_state->best_move.has_value());
  EXPECT_EQ(output.result_pv_size, 0U);
}

TEST(KomoringHeights, CalculatesTimeLimitFromSearchLimits) {
  Search::LimitsType limits;
  EXPECT_EQ(detail::CalcSearchTimeLimit(limits), std::numeric_limits<TimePoint>::max());

  limits.movetime = 200;
  EXPECT_EQ(detail::CalcSearchTimeLimit(limits), 200);

  limits.mate = 100;
  EXPECT_EQ(detail::CalcSearchTimeLimit(limits), 100);
}

TEST(KomoringHeights, RemovesAllRedundantInterpositionsFromAndRoot) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;

  Position pos;
  StateInfo state_info;
  StateInfo child_state_info;
  pos.set("5r3/9/7np/6RBk/7p1/9/9/9/9 b b4g4s3n4l16p 1", &state_info, Threads[0]);
  const Move check = USI::to_move(pos, "2d3c+");
  ASSERT_NE(check, MOVE_NONE);
  pos.do_move(check, child_state_info);
  ASSERT_TRUE(pos.in_check());
  ASSERT_GT(MoveList<LEGAL_ALL>(pos).size(), 0U);

  EngineOption option = MakeTestOption();
  option.node_limit = std::numeric_limits<std::uint64_t>::max();
  option.enable_pv_redundant_interposition = true;
  option.enable_pv_validation = true;

  KomoringHeights engine;
  engine.Init(option);

  CapturingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  ASSERT_TRUE(output.result_state.has_value());
  EXPECT_EQ(output.result_state->node_state, NodeState::kProven);
  EXPECT_FALSE(output.result_state->best_move.has_value());
  EXPECT_TRUE(output.progress_multi_pv.empty());
  EXPECT_TRUE(output.result_pv.empty());
}

TEST(KomoringHeights, KeepsKingEscapeAfterFilteringAndRootInterpositions) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  // go mate は MultiPV を無視するので、MultiPV の検証は通常探索（mate なし）で行う。
  Search::Limits.mate = 0;

  Position pos;
  StateInfo state_info;
  pos.set("+R7k/6+P2/8p/9/9/9/9/9/9 w p 2", &state_info, Threads[0]);
  ASSERT_TRUE(pos.in_check());
  const Move king_escape = USI::to_move(pos, "1a1b");
  ASSERT_NE(king_escape, MOVE_NONE);

  EngineOption option = MakeTestOption();
  option.node_limit = std::numeric_limits<std::uint64_t>::max();
  option.enable_pv_redundant_interposition = true;
  option.multi_pv = kMaxMovesPerNode;

  KomoringHeights engine;
  engine.Init(option);

  CapturingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  ASSERT_TRUE(output.result_state.has_value());
  EXPECT_EQ(output.result_state->node_state, NodeState::kProven);
  EXPECT_EQ(output.result_state->best_move, king_escape);
  ASSERT_EQ(output.progress_multi_pv.size(), 1U);
  ASSERT_FALSE(output.progress_multi_pv.front().pv.empty());
  EXPECT_EQ(output.progress_multi_pv.front().pv.front(), king_escape);
  ASSERT_FALSE(output.result_pv.empty());
  EXPECT_EQ(output.result_pv.front(), king_escape);
}

TEST(KomoringHeights, KeepsAndRootInterpositionsWhenFilteringIsDisabled) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;

  Position pos;
  StateInfo state_info;
  StateInfo child_state_info;
  pos.set("5r3/9/7np/6RBk/7p1/9/9/9/9 b b4g4s3n4l16p 1", &state_info, Threads[0]);
  const Move check = USI::to_move(pos, "2d3c+");
  ASSERT_NE(check, MOVE_NONE);
  pos.do_move(check, child_state_info);

  EngineOption option = MakeTestOption();
  option.node_limit = std::numeric_limits<std::uint64_t>::max();
  option.enable_pv_redundant_interposition = false;

  KomoringHeights engine;
  engine.Init(option);

  CapturingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  ASSERT_TRUE(output.result_state.has_value());
  EXPECT_EQ(output.result_state->node_state, NodeState::kProven);
  EXPECT_TRUE(output.result_state->best_move.has_value());
  EXPECT_FALSE(output.result_pv.empty());
}

TEST(KomoringHeights, KeepsCheckerCaptureAtAndRoot) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;

  Position pos;
  StateInfo state_info;
  pos.set("4k4/4R4/9/9/9/9/9/9/4K4 w - 1", &state_info, Threads[0]);
  const Move checker_capture = USI::to_move(pos, "5a5b");
  ASSERT_NE(checker_capture, MOVE_NONE);

  EngineOption option = MakeTestOption();
  option.node_limit = std::numeric_limits<std::uint64_t>::max();
  option.enable_pv_redundant_interposition = true;

  KomoringHeights engine;
  engine.Init(option);

  CapturingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  ASSERT_TRUE(output.result_state.has_value());
  EXPECT_EQ(output.result_state->node_state, NodeState::kDisproven);
  ASSERT_FALSE(output.result_pv.empty());
  EXPECT_EQ(output.result_pv.front(), checker_capture);
}

TEST(KomoringHeights, KeepsValidMoveInterpositionInAndRootMultiPv) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  // go mate は MultiPV を無視するので、MultiPV の検証は通常探索（mate なし）で行う。
  Search::Limits.mate = 0;

  Position pos;
  StateInfo state_info;
  pos.set("4k4/9/5g3/4R4/9/9/9/9/4K4 w - 1", &state_info, Threads[0]);
  const Move move_block = USI::to_move(pos, "4c5c");
  ASSERT_NE(move_block, MOVE_NONE);

  EngineOption option = MakeTestOption();
  option.node_limit = std::numeric_limits<std::uint64_t>::max();
  option.enable_pv_redundant_interposition = true;
  option.multi_pv = kMaxMovesPerNode;

  KomoringHeights engine;
  engine.Init(option);

  CapturingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  ASSERT_TRUE(output.result_state.has_value());
  EXPECT_EQ(output.result_state->node_state, NodeState::kDisproven);
  bool found_move_block = false;
  for (const PVInfo& pv : output.progress_multi_pv) {
    found_move_block = found_move_block || (!pv.pv.empty() && pv.pv.front() == move_block);
  }
  EXPECT_TRUE(found_move_block);
}

TEST(SearchInfoReporter, OutputsProgressForEmptyRootExpansion) {
  Position pos;
  StateInfo state_info;
  pos.set("lnsgkgsnl/1r5b1/ppppppppp/9/9/9/PPPPPPPPP/1B5R1/LNSGKGSNL b - 1", &state_info, Threads[0]);
  Node node{pos, NodeType::kOrNode};

  tt::TranspositionTable tt;
  tt.Resize(16);
  auto& nodes = ResetSearchNodes();
  NodeCounters node_counters{&nodes};
  std::atomic_bool stop{false};
  SearchMonitor monitor{Span<std::atomic_uint64_t*>{node_counters}, &stop, 0,
                        std::numeric_limits<TimePoint>::max(),      1,     1};
  RootMoves root_moves;
  root_moves.NewSearch({});
  LocalExpansion root_expansion{ExactLenTag{}, {}, tt, node, VisitState::kFirstVisit, MateLen::MaxLen()};
  const EngineOption option = MakeTestOption();

  CapturingOutput output;
  SearchInfoReporter reporter{output,
                              monitor,
                              tt,
                              root_expansion,
                              option,
                              root_moves,
                              ScoreMaker{option.score_calculation, node.GetNodeType()}};
  reporter.OutputNodeState(node);

  ASSERT_TRUE(output.progress_state.has_value());
  EXPECT_FALSE(output.progress_state->best_move.has_value());
  EXPECT_TRUE(output.progress_multi_pv.empty());
}

TEST(SearchInfoReporter, OutputsRequestedMultiPvInScoreOrder) {
  Position pos;
  StateInfo state_info;
  pos.set("lnsgkgsnl/1r5b1/ppppppppp/9/9/9/PPPPPPPPP/1B5R1/LNSGKGSNL b - 1", &state_info, Threads[0]);
  Node node{pos, NodeType::kOrNode};

  tt::TranspositionTable tt;
  tt.Resize(16);
  auto& nodes = ResetSearchNodes();
  NodeCounters node_counters{&nodes};
  std::atomic_bool stop{false};
  SearchMonitor monitor{Span<std::atomic_uint64_t*>{node_counters}, &stop, 0,
                        std::numeric_limits<TimePoint>::max(),      1,     1};

  std::vector<ExtMove> moves;
  moves.reserve(kMaxMovesPerNode);
  for (std::uint32_t i = 0; i < kMaxMovesPerNode; ++i) {
    moves.push_back(ExtMove{static_cast<Move>(i + 1), 0});
  }

  RootMoves root_moves;
  root_moves.NewSearch(moves);
  for (std::uint32_t i = 0; i < kMaxMovesPerNode; ++i) {
    root_moves[i].UpdateResult(tt::SearchResult::MakeUnknown(1, i + 1));
  }
  root_moves[0].Freeze({}, tt::SearchResult::MakeUnknown(1, 1));

  MovesFromRoot long_pv;
  long_pv.Emplace(moves.back().move);
  for (std::uint32_t i = 0; i < kMaxMovesPerNode; ++i) {
    long_pv.Emplace(MOVE_NULL);
  }
  root_moves[kMaxMovesPerNode - 1].Freeze(ToView(long_pv), tt::SearchResult::MakeUnknown(1, kMaxMovesPerNode));

  LocalExpansion root_expansion{ExactLenTag{}, {}, tt, node, VisitState::kFirstVisit, MateLen::MaxLen()};
  EngineOption option = MakeTestOption();
  CapturingOutput output;
  SearchInfoReporter reporter{output,
                              monitor,
                              tt,
                              root_expansion,
                              option,
                              root_moves,
                              ScoreMaker{option.score_calculation, node.GetNodeType()}};

  reporter.OutputNodeState(node);
  ASSERT_EQ(output.progress_multi_pv.size(), 1U);
  EXPECT_EQ(output.progress_multi_pv.front().pv.size(), kMaxMovesPerNode + 1);

  option.multi_pv = kMaxMovesPerNode;
  reporter.OutputNodeState(node);
  ASSERT_EQ(output.progress_multi_pv.size(), kMaxMovesPerNode);
  EXPECT_EQ(output.progress_multi_pv.front().pv.size(), kMaxMovesPerNode + 1);
  EXPECT_TRUE(output.progress_multi_pv.back().pv.empty());
  for (std::uint32_t i = 0; i + 1 < kMaxMovesPerNode; ++i) {
    ASSERT_FALSE(output.progress_multi_pv[i].pv.empty());
    EXPECT_EQ(output.progress_multi_pv[i].pv.front(), moves[kMaxMovesPerNode - i - 1].move);
  }
}

TEST(SearchInfoReporter, ReusesHashRateSnapshotForConsecutiveMessages) {
  Position pos;
  StateInfo state_info;
  pos.set("lnsgkgsnl/1r5b1/ppppppppp/9/9/9/PPPPPPPPP/1B5R1/LNSGKGSNL b - 1", &state_info, Threads[0]);
  Node node{pos, NodeType::kOrNode};

  tt::TranspositionTable tt;
  tt.Resize(16);
  auto& nodes = ResetSearchNodes();
  NodeCounters node_counters{&nodes};
  std::atomic_bool stop{false};
  SearchMonitor monitor{Span<std::atomic_uint64_t*>{node_counters}, &stop, 0,
                        std::numeric_limits<TimePoint>::max(),      1,     1};
  RootMoves root_moves;
  root_moves.NewSearch({});
  LocalExpansion root_expansion{ExactLenTag{}, {}, tt, node, VisitState::kFirstVisit, MateLen::MaxLen()};
  const EngineOption option = MakeTestOption();

  CapturingOutput output;
  SearchInfoReporter reporter{output,
                              monitor,
                              tt,
                              root_expansion,
                              option,
                              root_moves,
                              ScoreMaker{option.score_calculation, node.GetNodeType()}};

  reporter.UpdateHashRate(0.25);
  reporter.UserStream() << "first message";
  reporter.UserStream() << "second message";

  ASSERT_EQ(output.message_states.size(), 2U);
  EXPECT_DOUBLE_EQ(output.message_states[0].hashfull.value(), 0.25);
  EXPECT_DOUBLE_EQ(output.message_states[1].hashfull.value(), 0.25);

  reporter.OutputNodeState(node);
  ASSERT_TRUE(output.progress_state.has_value());
  EXPECT_DOUBLE_EQ(output.progress_state->hashfull.value(), 0.0);

  reporter.UserStream() << "third message";
  ASSERT_EQ(output.message_states.size(), 3U);
  EXPECT_DOUBLE_EQ(output.message_states[2].hashfull.value(), 0.0);

  reporter.OutputResult(NodeState::kUnknown, {});
  ASSERT_TRUE(output.result_state.has_value());
  EXPECT_DOUBLE_EQ(output.result_state->hashfull.value(), 0.0);
}

TEST(KomoringHeights, RemovesRedundantDropsBeforeKingEscapeWithRepairOff) {
  // 追加修復を無効にした従来比較経路の契約を検証する。
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;

  auto& nodes = ResetSearchNodes();
  Position pos;
  StateInfo state_info;
  pos.set("8k/6+P2/8p/9/9/9/9/9/R8 b r 1", &state_info, Threads[0]);

  EngineOption option = MakeTestOption();
  option.enable_pv_certified_repair = false;
  // 固定捕獲比較と停止時の全応手証明を含む探索枠。
  option.node_limit = 1024;
  option.pv_construction_iteration = 1;
  option.enable_pv_redundant_interposition = true;
  option.enable_pv_validation = true;

  KomoringHeights engine;
  engine.Init(option);

  CapturingOutput output;
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  ASSERT_TRUE(output.result_state.has_value());
  EXPECT_EQ(output.result_state->node_state, NodeState::kProven);
  ASSERT_EQ(output.result_pv.size(), 3U);
  EXPECT_EQ(to_usi_string(output.result_pv[0]), "9i9a+");
  EXPECT_EQ(to_usi_string(output.result_pv[1]), "1a1b");
  EXPECT_EQ(to_usi_string(output.result_pv[2]), "9a2a");
  EXPECT_LT(nodes.load(), option.node_limit);
  EXPECT_TRUE(HasMessage(output, "pv_num_not_used="));
}

namespace {
/// `pv` を独立に再生し、攻方の手が合法な王手の連続で、最後に詰んでいることを確かめる。
::testing::AssertionResult IsLegalCheckingMateLine(const std::string& sfen, const std::vector<Move>& pv) {
  Position pos;
  StateInfo root_state;
  pos.set(sfen, &root_state, Threads[0]);
  std::vector<StateInfo> states(pv.size());
  for (std::size_t i = 0; i < pv.size(); ++i) {
    if (!pos.pseudo_legal(pv[i]) || !pos.legal(pv[i])) {
      return ::testing::AssertionFailure() << "illegal move at " << i << ": " << to_usi_string(pv[i]);
    }
    const bool attacker = i % 2 == 0;
    if (attacker && !pos.gives_check(pv[i])) {
      return ::testing::AssertionFailure() << "attacker move without check at " << i << ": " << to_usi_string(pv[i]);
    }
    pos.do_move(pv[i], states[i], pos.gives_check(pv[i]));
  }
  if (pv.size() % 2 == 0 || !pos.is_mated()) {
    return ::testing::AssertionFailure() << "line does not end with a checkmate";
  }
  return ::testing::AssertionSuccess();
}
}  // namespace

TEST(KomoringHeights, FastModeReturnsLegalCheckingMateLineWithoutExtraSearch) {
  const std::vector<std::string> sfens{
      "l6nl/5+P1k1/p2ppsp1p/2p3Gp1/3n1P3/P1P1S1P1P/3GP3N/2K6/L4s2L b RBgs3p 1",
      "l3+Rpknl/9/4G1pg1/pP+B2Ssp1/1npnP4/4KP2P/P2P4L/2GS4G/LR7 b SN6Pbp 151",
      "l5+R1l/4kS3/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL b 3GSP4p 93",
  };
  for (const auto& sfen : sfens) {
    SCOPED_TRACE(sfen);
    SearchLimitsScope limits_scope;
    Search::Limits = Search::LimitsType{};
    Search::Limits.mate = 10000;
    Position pos;
    StateInfo state_info;
    pos.set(sfen, &state_info, Threads[0]);

    EngineOption option = MakeTestOption();
    option.node_limit = std::numeric_limits<std::uint64_t>::max();
    option.pv_construction_iteration = 4;
    option.enable_pv_validation = false;  // PvMode=Fast
    KomoringHeights engine;
    engine.Init(option);
    CapturingOutput output;
    auto& nodes = ResetSearchNodes();
    std::atomic_bool stop{false};
    NewCountedSearch(engine, pos, output, nodes, stop);
    engine.Search(pos, 0);

    ASSERT_TRUE(output.result_state.has_value());
    EXPECT_EQ(output.result_state->node_state, NodeState::kProven);
    EXPECT_EQ(output.result_state->final_pv_status, FinalPvStatus::kComplete);
    EXPECT_TRUE(IsLegalCheckingMateLine(sfen, output.result_pv));
    // 証明後は、TTをたどるだけにする。短縮・根の改善・通常の構築は行わない。
    EXPECT_TRUE(HasMessage(output, "pv fast: constructed=1 valid=1"));
    EXPECT_FALSE(HasMessage(output, "name=shorten"));
    EXPECT_FALSE(HasMessage(output, "root pv improvement start"));
    EXPECT_FALSE(HasMessage(output, "pv construction start"));
  }
}

TEST(KomoringHeights, QualityModeDoesNotUseFastPath) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;

  auto& nodes = ResetSearchNodes();
  Position pos;
  StateInfo state_info;
  pos.set("8k/6+P2/8p/9/9/9/9/9/R8 b r 1", &state_info, Threads[0]);

  EngineOption option = MakeTestOption();
  option.node_limit = std::numeric_limits<std::uint64_t>::max();
  option.pv_construction_iteration = 1;
  option.enable_pv_redundant_interposition = true;
  option.enable_pv_validation = true;

  KomoringHeights engine;
  engine.Init(option);

  CapturingOutput output;
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  ASSERT_TRUE(output.result_state.has_value());
  EXPECT_EQ(output.result_state->node_state, NodeState::kProven);
  EXPECT_FALSE(HasMessage(output, "pv fast:"));
  EXPECT_TRUE(HasMessage(output, "pv construction start"));
}

TEST(KomoringHeights, RemovesRedundantDropCapturedByNonChecker) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;

  Position pos;
  StateInfo state_info;
  pos.set("5r3/9/7np/6RBk/7p1/9/9/9/9 b b4g4s3n4l16p 1", &state_info, Threads[0]);

  EngineOption option = MakeTestOption();
  option.node_limit = std::numeric_limits<std::uint64_t>::max();
  option.pv_construction_iteration = 1;
  option.enable_pv_redundant_interposition = true;

  KomoringHeights engine;
  engine.Init(option);

  CapturingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  ASSERT_TRUE(output.result_state.has_value());
  EXPECT_EQ(output.result_state->node_state, NodeState::kProven);
  ASSERT_EQ(output.result_pv.size(), 1U);
  EXPECT_EQ(output.result_pv.front(), USI::to_move(pos, "2d3c+"));
}

TEST(KomoringHeights, KeepsMoveInterpositionVacatingKingSquare) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;

  Position pos;
  StateInfo state_info;
  pos.set("7l1/7lk/7l1/7r1/nn5N1/sss4R1/nlg6/bgg5p/bgs6 b 17p 1", &state_info, Threads[0]);

  EngineOption option = MakeTestOption();
  option.node_limit = std::numeric_limits<std::uint64_t>::max();
  option.pv_construction_iteration = 1;
  option.enable_pv_redundant_interposition = true;
  option.enable_pv_validation = true;

  KomoringHeights engine;
  engine.Init(option);

  CapturingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  ASSERT_TRUE(output.result_state.has_value());
  EXPECT_EQ(output.result_state->node_state, NodeState::kProven);
  ASSERT_EQ(output.result_pv.size(), 3U);
  EXPECT_EQ(output.result_pv.front(), USI::to_move(pos, "2f1f"));
}

TEST(KomoringHeights, KeepsDisprovenResult) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;

  Position pos;
  StateInfo state_info;
  pos.set("3pkp3/3ppp3/9/9/9/9/9/9/K8 b 2N 1", &state_info, Threads[0]);

  EngineOption option = MakeTestOption();
  option.node_limit = std::numeric_limits<std::uint64_t>::max();

  KomoringHeights engine;
  engine.Init(option);

  CapturingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  ASSERT_TRUE(output.result_state.has_value());
  EXPECT_EQ(output.result_state->node_state, NodeState::kDisproven);
}

TEST(KomoringHeights, CanSkipFinalPvConstruction) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;

  Position pos;
  StateInfo state_info;
  pos.set("8k/6+P2/8p/9/9/9/9/9/R8 b r2b4g4s4n4l16p 1", &state_info, Threads[0]);

  EngineOption option = MakeTestOption();
  option.node_limit = std::numeric_limits<std::uint64_t>::max();
  option.enable_final_pv_construction = false;

  KomoringHeights engine;
  engine.Init(option);

  CapturingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  ASSERT_TRUE(output.result_state.has_value());
  EXPECT_EQ(output.result_state->node_state, NodeState::kProven);
  EXPECT_EQ(output.result_pv.size(), 1U);
}

TEST(KomoringHeights, SkippedFinalPvDoesNotClaimIncompleteRootMoveIsComplete) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;
  Position pos;
  StateInfo states[3];
  pos.set("k8/9/3+R5/9/9/9/8+B/9/9 b Rb4g4s4n4l18p 1", &states[0], Threads[0]);
  for (int i = 0; i < 2; ++i) {
    const Move move = USI::to_move(pos, i == 0 ? "6c9c" : "9a8a");
    ASSERT_NE(move, MOVE_NONE);
    pos.do_move(move, states[i + 1]);
  }
  const auto sfen = pos.sfen();
  const auto* state = pos.state();
  EngineOption option = MakeTestOption();
  option.node_limit = std::numeric_limits<std::uint64_t>::max();
  option.enable_final_pv_construction = false;
  KomoringHeights engine;
  engine.Init(option);
  CapturingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);
  ASSERT_TRUE(output.result_state.has_value());
  EXPECT_EQ(output.result_state->node_state, NodeState::kProven);
  EXPECT_EQ(output.result_state->final_pv_status, FinalPvStatus::kDisabled);
  EXPECT_EQ(output.result_pv.size(), 1U);
  EXPECT_EQ(pos.sfen(), sfen);
  EXPECT_EQ(pos.state(), state);
}

namespace {
struct LocalRestoringDigestOutput : CapturingOutput {
  KomoringHeights* engine{};
  std::optional<std::uint64_t> before, after;
  void operator()(const SearchState& state, std::string_view message) override {
    CapturingOutput::operator()(state, message);
    const bool begin = message.find("pv local restoring phase=begin") != std::string_view::npos;
    const bool finish = message.find("pv local restoring phase=finish") != std::string_view::npos;
    if (begin || finish) {
      diagnostic::FixtureIo io{nullptr, nullptr, std::numeric_limits<std::uint64_t>::max()};
      diagnostic::PvFixture::Table(io, *engine);
      EXPECT_TRUE(io.Good());
      if (begin) {
        before = io.Hash();
      } else {
        after = io.Hash();
      }
    }
  }
};
}  // namespace

TEST(KomoringHeights, ParsedUnlimitedMateActivatesLocalRestoringProofWithoutTtMutation) {
  SearchLimitsScope limits_scope;
  for (const auto mode : {0, 1, 2, 3}) {
    // 0=通常mate、1=有限NodesLimitのmate、2=通常go、3=打合を全て数えるmate。0正規化から実入口までを結ぶ。
    // 時計で証明や手順構築が切れると負荷で結果が変わるので、時間は実質無限にし node 上限で打ち切る。
    Search::Limits = Search::LimitsType{};
    Search::Limits.mate = mode == 2 ? 0 : INT32_MAX;
    Search::Limits.movetime = mode == 2 ? INT32_MAX : 0;
    USI::OptionsMap options;
    USI::init(options);
    ui::usi::InitializeMap(options);
    options["USI_Hash"] = std::string{"16"};
    options["Threads"] = std::string{"1"};
    options["NodesLimit"] = mode == 1 ? std::string{"10000000"} : std::string{"0"};
    options["PvInterval"] = std::string{"0"};
    options["PvMode"] = std::string{"Quality"};
    options["PvRedundantInterposition"] = std::string{mode == 3 ? "false" : "true"};
    auto option = ui::usi::ParseEngineOption(options);
    ASSERT_TRUE(option);
    option->diag.debug_output = true;        // 内部診断のメッセージを検査する。
    option->enable_root_retsq_line = false;  // 読み切ると構築を省くので止める。
    // 局所修復は最初の構築で済むので、後の改善は手順構築全体の node 上限で早めに打ち切る。
    option->diag.pv_work_limits = "pv_total_nodes=4000000";
    if (mode != 1) {
      EXPECT_EQ(option->node_limit, std::numeric_limits<std::uint64_t>::max());
    }
    Position pos;
    StateInfo initial;
    constexpr char sfen[] = "8k/6+B2/7Gs/9/9/9/2n6/9/9 b P3p 1";
    pos.set(sfen, &initial, Threads[0]);
    KomoringHeights engine;
    engine.Init(*option);
    LocalRestoringDigestOutput output;
    output.engine = &engine;
    auto& nodes = ResetSearchNodes();
    std::atomic_bool stop{false};
    NewCountedSearch(engine, pos, output, nodes, stop);
    engine.Search(pos, 0);
    ASSERT_TRUE(output.result_state);
    ASSERT_EQ(output.result_state->node_state, NodeState::kProven);
    ASSERT_TRUE(HasMessage(output, "pv construction result: success=1"));
    EXPECT_EQ(HasMessage(output, "pv local restoring phase=begin"), mode == 0);
    if (mode == 0) {
      ASSERT_TRUE(HasMessage(output, "phase=finish enabled=1 accepted=1"));
      EXPECT_TRUE(HasMessage(output, "all_prefix_leaves_strict=1"));
      ASSERT_TRUE(output.before);
      ASSERT_TRUE(output.after);
      EXPECT_EQ(*output.before, *output.after);
      // 実探索が生成したTTをguideにし、必要なprefixを持つ新readerの最終checkpointも確認する。
      TestNode fixture{sfen, NodeType::kOrNode};
      Node current{fixture.Pos(), NodeType::kOrNode};
      current.DoMove<kSkipRepetitionJudge>(output.result_pv[0]);
      std::stringstream saved_table;
      diagnostic::FixtureIo save{&saved_table};
      diagnostic::PvFixture::Table(save, engine);
      ASSERT_TRUE(save.Good());
      tt::TranspositionTable table;
      table.Resize(option->hash_mb);
      saved_table.seekg(0);
      diagnostic::FixtureIo load{nullptr, &saved_table};
      diagnostic::PvFixture::Table(load, table);
      ASSERT_TRUE(load.Good());
      std::vector<std::pair<PvWitnessContext, Move>> hints;
      for (std::size_t i = 1; i < output.result_pv.size(); ++i) {
        hints.emplace_back(detail::InterpositionProofContext(current), output.result_pv[i]);
        current.DoMove(output.result_pv[i]);
      }
      for (std::size_t i = 1; i < output.result_pv.size(); ++i) {
        current.UndoMove();
      }
      const auto guide = [&](const Node& n) -> std::optional<Move> {
        for (const auto& hint : hints) {
          if (hint.first == detail::InterpositionProofContext(n)) {
            return hint.second;
          }
        }
        tt::detail::StrictProvenFinalSelection selection;
        table.ForEachEntryBudgeted(n, kAlwaysTrue,
                                   [&](const tt::Context& context, const tt::EntrySnapshot& entry, std::size_t) {
                                     if (entry.IsProven()) {
                                       tt::detail::SelectStrictProvenFinal(context, entry, selection);
                                     }
                                     return true;
                                   });
        if (!selection.selected || selection.selected->pv_move == Move16{MOVE_NONE}) {
          return std::nullopt;
        }
        return n.Pos().to_move(selection.selected->pv_move);
      };
      PvLocalRestoringStatus local_status;
      std::size_t calls = 0;
      const auto display = ReadPvLocalRestoringDisplay(
          current, 84, 4, guide,
          [&] {
            ++calls;
            return true;
          },
          local_status, 100000);
      ASSERT_TRUE(display) << local_status.reason;
      ASSERT_GT(local_status.selected_exclusions, 0U);
      const auto all = calls;
      const auto saved = current.RepetitionSnapshot();
      const auto before_sfen = current.Pos().sfen();
      calls = 0;
      local_status = {};
      EXPECT_FALSE(
          ReadPvLocalRestoringDisplay(current, 84, 4, guide, [&] { return ++calls < all; }, local_status, 100000));
      EXPECT_EQ(calls, all);
      EXPECT_EQ(current.Pos().sfen(), before_sfen);
      EXPECT_TRUE(current.HasRepetitionSnapshot(saved));
      local_status = {};
      const auto proof = AcquirePvLocalRestoringRule(current, 83, guide, kAlwaysTrue, local_status, 100000);
      ASSERT_TRUE(proof);
      ASSERT_TRUE(VerifyPvLocalRestoringRule(current, proof, kAlwaysTrue, local_status, 100000));
      EXPECT_GT(local_status.verified_exclusions, 0U);
      Node other_owner{current.Pos(), current.GetNodeType(), current.GetPathKey(), current.GetDepth()};
      EXPECT_FALSE(VerifyPvLocalRestoringRule(other_owner, proof, kAlwaysTrue, local_status, 100000));
      for (bool cutoff : {false, true}) {
        bool changed = false;
        std::function<std::shared_ptr<const PvLocalRestoringNode>(const std::shared_ptr<const PvLocalRestoringNode>&)>
            corrupt;
        corrupt = [&](const auto& original) -> std::shared_ptr<const PvLocalRestoringNode> {
          if (!original || changed) {
            return original;
          }
          auto copy = std::make_shared<PvLocalRestoringNode>(*original);
          for (auto& edge : copy->children) {
            if (edge.excluded) {
              auto prefix = std::make_shared<PvLocalReturnProof>(*edge.excluded);
              if (cutoff) {
                ++prefix->drop_parent_depth;
              } else {
                auto history = std::make_shared<PvRestoringLoopHistory>(*prefix->history);
                history->repetitions.clear();
                prefix->history = history;
              }
              edge.excluded = prefix;
              changed = true;
            } else {
              edge.child = corrupt(edge.child);
            }
            if (changed) {
              return copy;
            }
          }
          return original;
        };
        auto broken = std::make_shared<PvLocalRestoringRule>(*proof);
        broken->root = corrupt(proof->root);
        ASSERT_TRUE(changed);
        local_status = {};
        EXPECT_FALSE(VerifyPvLocalRestoringRule(current, broken, kAlwaysTrue, local_status, 100000));
      }
      current.UndoMove<kSkipRepetitionJudge>();
      current.DoMove(output.result_pv[0]);
      local_status = {};
      EXPECT_FALSE(VerifyPvLocalRestoringRule(current, proof, kAlwaysTrue, local_status, 100000));
      current.UndoMove();
      current.DoMove<kSkipRepetitionJudge>(output.result_pv[0]);
      local_status = {};
      EXPECT_TRUE(VerifyPvLocalRestoringRule(current, proof, kAlwaysTrue, local_status, 100000));
    } else {
      EXPECT_FALSE(output.before);
      EXPECT_FALSE(output.after);
    }
    TestNode check{sfen, NodeType::kOrNode};
    MovesFromRoot line;
    for (const auto move : output.result_pv) {
      line.Push(move);
    }
    EXPECT_TRUE(ValidatePvSuffix(*check, line, nullptr));
    EXPECT_TRUE(IsStrictPvTerminal(*check, line));
  }
}
TEST(KomoringHeights, LengthFirstStopKeepsCompletedRootPv) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;
  Position pos;
  StateInfo state;
  pos.set("9/9/4+R4/9/6+P2/9/5R3/4S2k1/7B1 b 2Gb2g3s4n4l17p 1", &state, Threads[0]);
  EngineOption option = MakeTestOption();
  option.enable_pv_length_first = true;
  option.hash_mb = 16;
  option.node_limit = 10000000;
  option.enable_pv_validation = true;
  KomoringHeights engine;
  engine.Init(option);
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  struct StopOnProof : CapturingOutput {
    explicit StopOnProof(std::atomic_bool& stop) : stop{stop} {}
    void operator()(const SearchState& state, std::string_view message) override {
      CapturingOutput::operator()(state, message);
      if (message.find("pv length first proof start") != std::string_view::npos) {
        reached = true;
        stop.store(true);
      }
    }
    std::atomic_bool& stop;
    bool reached{};
  } output{stop};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);
  ASSERT_TRUE(output.reached);
  ASSERT_TRUE(output.result_state);
  ASSERT_EQ(output.result_state->node_state, NodeState::kProven);
  ASSERT_FALSE(output.result_pv.empty());
  Node node{pos, NodeType::kOrNode};
  const MovesFromRoot pv{output.result_pv.begin(), output.result_pv.end()};
  EXPECT_TRUE(ValidatePvSuffix(node, pv, nullptr));
  EXPECT_TRUE(IsStrictPvTerminal(node, pv));
}

TEST(KomoringHeights, LengthFirstRootResultUsesActualUnusedOnSamePly) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;
  for (unsigned mode : {0U, 1U}) {
    Position pos;
    StateInfo state;
    pos.set("8k/6R2/7G1/9/9/9/9/9/9 b R 1", &state, Threads[0]);
    EngineOption option = MakeTestOption();
    option.enable_pv_length_first = mode != 0;
    option.hash_mb = 16;
    option.node_limit = std::numeric_limits<std::uint64_t>::max();
    option.enable_pv_validation = true;
    KomoringHeights engine;
    engine.Init(option);
    CapturingOutput output;
    auto& nodes = ResetSearchNodes();
    std::atomic_bool stop{false};
    NewCountedSearch(engine, pos, output, nodes, stop);
    engine.Search(pos, 0);
    ASSERT_TRUE(output.result_state);
    ASSERT_EQ(output.result_state->node_state, NodeState::kProven);
    ASSERT_EQ(output.result_pv.size(), 1U);
    EXPECT_EQ(HasMessage(output, "pv length first proof steps="), mode == 1);
    Node node{pos, NodeType::kOrNode};
    const MovesFromRoot pv{output.result_pv.begin(), output.result_pv.end()};
    ASSERT_TRUE(ValidatePvSuffix(node, pv, nullptr));
    ASSERT_TRUE(IsStrictPvTerminal(node, pv));
    const auto scope = RollForwardScoped(node, Span<const Move>{&pv[0], pv.size()});
    EXPECT_EQ(Count(node.OrHand()), mode == 1 ? 0 : 1);
  }
}

TEST(KomoringHeights, RootImprovementShortensNinePlyRootToSevenPly) {
  // 通常探索が先に見つける3b3i始まりの9手より、S*2h始まりの全物理応手7手を返す。
  // 手数優先の有無によらず、根の改善で7手に縮む。
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 60000;
  for (const bool enabled : {false, true}) {
    Position pos;
    StateInfo state;
    pos.set("9/6+R2/9/9/9/7s1/7+P1/9/8k b BSrb4g2s4n4l17p 1", &state, Threads[0]);
    EngineOption option = MakeTestOption();
    option.enable_pv_length_first = enabled;
    // 既定のUSI設定に合わせる。
    option.node_limit = std::numeric_limits<std::uint64_t>::max();
    option.enable_pv_validation = true;
    option.enable_pv_redundant_interposition = true;
    option.pv_construction_iteration = 4;
    KomoringHeights engine;
    engine.Init(option);
    CapturingOutput output;
    auto& nodes = ResetSearchNodes();
    std::atomic_bool stop{false};
    NewCountedSearch(engine, pos, output, nodes, stop);
    engine.Search(pos, 0);
    ASSERT_TRUE(output.result_state);
    ASSERT_EQ(output.result_state->node_state, NodeState::kProven);
    Node node{pos, NodeType::kOrNode};
    const MovesFromRoot pv{output.result_pv.begin(), output.result_pv.end()};
    ASSERT_TRUE(ValidatePvSuffix(node, pv, nullptr));
    ASSERT_TRUE(IsStrictPvTerminal(node, pv));
    EXPECT_EQ(pv.size(), 7U);
    EXPECT_EQ(pv[0], USI::to_move(pos, "S*2h"));
  }
}

TEST(KomoringHeights, LengthFirstSkipsMultipleSearchThreads) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;
  Position main_pos;
  Position worker_pos;
  StateInfo main_state;
  StateInfo worker_state;
  constexpr const char* sfen = "8k/6R2/7G1/9/9/9/9/9/9 b R 1";
  main_pos.set(sfen, &main_state, Threads[0]);
  worker_pos.set(sfen, &worker_state, Threads[0]);
  EngineOption option = MakeTestOption();
  option.enable_pv_length_first = true;
  option.threads = 2;
  option.node_limit = 10000000;
  option.enable_pv_validation = true;
  KomoringHeights engine;
  engine.Init(option);
  CapturingOutput output;
  auto& main_nodes = ResetSearchNodes();
  std::atomic_uint64_t worker_nodes{0};
  worker_pos.set_nodes(&worker_nodes);
  std::atomic_bool stop{false};
  main_pos.set_nodes(&main_nodes);
  engine.NewSearch(main_pos, output, NodeCounters{&main_nodes, &worker_nodes}, stop);
  std::thread worker{[&] {
    InitializeThread(1);
    engine.Search(worker_pos, 1);
  }};
  engine.Search(main_pos, 0);
  worker.join();
  // counter の配線の誤りを、ハングではなく毎回の実行で検出する。
  EXPECT_GT(main_nodes.load(), 0U);
  ASSERT_TRUE(output.result_state);
  ASSERT_EQ(output.result_state->node_state, NodeState::kProven);
  ASSERT_FALSE(output.result_pv.empty());
  EXPECT_FALSE(HasMessage(output, "pv length first proof start"));
  Node node{main_pos, NodeType::kOrNode};
  const MovesFromRoot pv{output.result_pv.begin(), output.result_pv.end()};
  EXPECT_TRUE(ValidatePvSuffix(node, pv, nullptr));
  EXPECT_TRUE(IsStrictPvTerminal(node, pv));
}

TEST(KomoringHeights, LengthFirstRootReceiptRetainsNonzeroUnused) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;
  for (bool enabled : {false, true}) {
    Position pos;
    StateInfo state;
    pos.set("8k/6R2/7G1/9/9/9/9/9/9 b RN 1", &state, Threads[0]);
    EngineOption option = MakeTestOption();
    option.enable_pv_length_first = enabled;
    option.hash_mb = 64;
    option.node_limit = std::numeric_limits<std::uint64_t>::max();
    option.enable_pv_validation = true;
    KomoringHeights engine;
    engine.Init(option);
    CapturingOutput output;
    auto& nodes = ResetSearchNodes();
    std::atomic_bool stop{false};
    NewCountedSearch(engine, pos, output, nodes, stop);
    engine.Search(pos, 0);
    ASSERT_TRUE(output.result_state);
    ASSERT_EQ(output.result_state->node_state, NodeState::kProven);
    ASSERT_EQ(output.result_pv.size(), 1U);
    Node node{pos, NodeType::kOrNode};
    const MovesFromRoot pv{output.result_pv.begin(), output.result_pv.end()};
    ASSERT_TRUE(ValidatePvSuffix(node, pv, nullptr));
    ASSERT_TRUE(IsStrictPvTerminal(node, pv));
    const auto scope = node.DoMoveScoped(pv[0]);
    EXPECT_EQ(Count(node.OrHand()), enabled ? 1 : 2);
  }
}

namespace {
// k8/3S5/9/1P7/9/1R7/9/9/9 b BNrb4g3s3n4l17p 1 の5手詰は、9a の玉への斜めの筋に角を打つ6通りある(打つ升だけが
// 違い、合はどれも無駄合)。同じ長さの候補のどれを選ぶかは候補順で決まるので、どれも受け入れる。
bool IsFiveMateBishopDrop(const Position& pos, Move move) {
  constexpr std::array<const char*, 6> kDrops{"B*6d", "B*5e", "B*4f", "B*3g", "B*2h", "B*1i"};
  return std::any_of(kDrops.begin(), kDrops.end(), [&](const char* usi) { return move == USI::to_move(pos, usi); });
}
}  // namespace

TEST(KomoringHeights, LengthFirstKnownDisproofRejectsCandidate) {
  // この局面には B*6d などからの5手詰がある。通常の手順構築が5手を先に採用するので、
  // 長さ優先の証明（pv length first proof start）に届かず、既知の不詰が候補を弾く経路は通らない。
  // その経路を通す局面への差し替えはまだできていない。
  // 時間上限が10秒だと、負荷が高いときに手順構築の時間が尽きて7手の PV が残るので、上限を広げる。
  struct InjectDisproof : CapturingOutput {
    InjectDisproof(KomoringHeights& value, bool enabled) : engine{value}, enabled{enabled} {}
    void operator()(const SearchState& state, std::string_view message) override {
      CapturingOutput::operator()(state, message);
      if (reached || message.find("pv length first proof start") == std::string_view::npos) {
        return;
      }
      reached = true;
      if (!enabled) {
        return;
      }
      std::ostringstream saved;
      diagnostic::FixtureIo save_io{&saved};
      diagnostic::PvFixture::Table(save_io, engine);
      if (!save_io.Good()) {
        failure = "save";
        return;
      }
      tt::TranspositionTable table;
      table.Resize(32);
      std::istringstream original{saved.str()};
      diagnostic::FixtureIo load_io{nullptr, &original};
      diagnostic::PvFixture::Table(load_io, table);
      if (!load_io.Good()) {
        failure = "load";
        return;
      }
      Position target_pos;
      StateInfo target_state;
      target_pos.set("k8/3S5/9/1P7/9/1R7/9/9/9 b BNrb4g3s3n4l17p 1", &target_state, Threads[0]);
      Node target{target_pos, NodeType::kOrNode};
      const Move candidate = USI::to_move(target.Pos(), "B*8b");
      if (!MoveList<LEGAL_ALL>{target.Pos()}.contains(candidate)) {
        failure = "move";
        return;
      }
      target.DoMove(candidate);
      if (target.GetDepth() != 1 || target.MovesFromStart().size() != 1) {
        failure = "history";
        return;
      }
      Hand stronger = target.OrHand();
      add_hand(stronger, PAWN);
      table.Store(target, tt::SearchResult::MakeDisproven(stronger));
      if (!detail::HasKnownPvDisplayDisproof(target, table)) {
        failure = "lookup";
        return;
      }
      std::ostringstream patched;
      diagnostic::FixtureIo patch_io{&patched};
      diagnostic::PvFixture::Table(patch_io, table);
      if (!patch_io.Good()) {
        failure = "patch";
        return;
      }
      std::istringstream modified{patched.str()};
      diagnostic::FixtureIo restore_io{nullptr, &modified};
      diagnostic::PvFixture::Table(restore_io, engine);
      injected = restore_io.Good();
      if (!injected) {
        failure = "restore";
      }
    }
    KomoringHeights& engine;
    bool enabled{};
    const char* failure = "none";
    bool reached{};
    bool injected{};
  };
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 100000;
  std::vector<Move> baseline;
  for (unsigned mode : {0U, 1U}) {
    const bool inject = mode == 2;
    Position pos;
    StateInfo state;
    pos.set("k8/3S5/9/1P7/9/1R7/9/9/9 b BNrb4g3s3n4l17p 1", &state, Threads[0]);
    EngineOption option = MakeTestOption();
    option.enable_pv_length_first = mode != 0;
    option.hash_mb = 32;
    option.node_limit = std::numeric_limits<std::uint64_t>::max();
    option.enable_pv_validation = true;
    option.pv_construction_iteration = 4;
    option.enable_pv_redundant_interposition = true;
    KomoringHeights engine;
    engine.Init(option);
    InjectDisproof output{engine, inject};
    auto& nodes = ResetSearchNodes();
    std::atomic_bool stop{false};
    NewCountedSearch(engine, pos, output, nodes, stop);
    engine.Search(pos, 0);
    EXPECT_FALSE(output.reached);
    if (inject) {
      ASSERT_TRUE(output.injected) << output.failure;
      EXPECT_TRUE(std::any_of(output.messages.begin(), output.messages.end(), [](const auto& message) {
        return message.find("disproof_callback_rejects=") != std::string::npos &&
               message.find("disproof_callback_rejects=0") == std::string::npos;
      }));
    }
    ASSERT_TRUE(output.result_state);
    ASSERT_EQ(output.result_state->node_state, NodeState::kProven);
    ASSERT_EQ(output.result_pv.size(), 5U) << "mode=" << mode;
    EXPECT_TRUE(IsFiveMateBishopDrop(pos, output.result_pv[0])) << USI::move(output.result_pv[0]);
    if (mode == 0) {
      baseline = output.result_pv;
    }
    if (mode == 2) {
      EXPECT_EQ(output.result_pv, baseline);
    }
    Node root{pos, NodeType::kOrNode};
    const MovesFromRoot pv{output.result_pv.begin(), output.result_pv.end()};
    ASSERT_TRUE(ValidatePvSuffix(root, pv, nullptr));
    EXPECT_TRUE(IsStrictPvTerminal(root, pv));
    const auto scope = RollForwardScoped(root, Span<const Move>{&pv[0], pv.size()});
    EXPECT_EQ(Count(root.OrHand()), 0);
  }
}

TEST(KomoringHeights, ShorterUnauditedRootAlternativeIsAdopted) {
  // 根の構築の結果は7手だが、B*6d などからの5手詰がある。監査の receipt が無くても、短い別の根の手を採用する。
  // 時間上限が10秒だと、負荷が高いときに手順構築の時間が尽きることがあるので、上限を広げる。
  // 同じ長さの候補（余り1と余り0）を比べて監査なしの候補を採用しない経路は、この局面では通らない。
  // その経路を通す局面への差し替えはまだできていない。
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 100000;
  Position pos;
  StateInfo state;
  pos.set("k8/3S5/9/1P7/9/1R7/9/9/9 b BNrb4g3s3n4l17p 1", &state, Threads[0]);
  EngineOption option = MakeTestOption();
  option.enable_pv_length_first = false;
  option.hash_mb = 32;
  option.node_limit = std::numeric_limits<std::uint64_t>::max();
  option.enable_pv_validation = true;
  option.pv_construction_iteration = 4;
  option.enable_pv_redundant_interposition = true;
  KomoringHeights engine;
  engine.Init(option);
  CapturingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);
  ASSERT_TRUE(output.result_state);
  ASSERT_EQ(output.result_state->node_state, NodeState::kProven);
  ASSERT_EQ(output.result_pv.size(), 5U);
  EXPECT_TRUE(IsFiveMateBishopDrop(pos, output.result_pv[0])) << USI::move(output.result_pv[0]);
  Node root{pos, NodeType::kOrNode};
  const MovesFromRoot line{output.result_pv.begin(), output.result_pv.end()};
  ASSERT_TRUE(ValidatePvSuffix(root, line, nullptr));
  ASSERT_TRUE(IsStrictPvTerminal(root, line));
  const auto scope = RollForwardScoped(root, Span<const Move>{&line[0], line.size()});
  EXPECT_EQ(Count(root.OrHand()), 0);
}

TEST(KomoringHeights, ShorterRootReceiptWithMoreUnusedRejectsUnsafeCandidates) {
  // 余りを悪化させない制約を外したため、通常の手順構築が3手の短い手順を先に採用する。
  // 長さ優先の証明（pv length first proof start）には到達しないので、長さ優先の有無によらず結果は同じになる。
  // 長さ優先の候補棄却（履歴・中断・千日手）は pv_length_first_test.cpp の単体テストで確認する。
  constexpr const char* kSfen = "9/5G2k/7R1/9/5B3/9/9/9/9 b N 1";
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;
  for (const bool length_first : {false, true}) {
    Position pos;
    StateInfo state;
    pos.set(kSfen, &state, Threads[0]);
    EngineOption option = MakeTestOption();
    option.enable_pv_length_first = length_first;
    option.hash_mb = 32;
    option.node_limit = std::numeric_limits<std::uint64_t>::max();
    option.enable_pv_validation = true;
    option.pv_construction_iteration = 4;
    option.enable_pv_redundant_interposition = true;
    KomoringHeights engine;
    engine.Init(option);
    auto& nodes = ResetSearchNodes();
    std::atomic_bool stop{false};
    CapturingOutput output;
    NewCountedSearch(engine, pos, output, nodes, stop);
    engine.Search(pos, 0);
    ASSERT_TRUE(output.result_state) << length_first;
    ASSERT_EQ(output.result_state->node_state, NodeState::kProven) << length_first;
    ASSERT_EQ(output.result_pv.size(), 3U) << length_first;
    EXPECT_FALSE(HasMessage(output, "pv length first proof start")) << length_first;
    Node root{pos, NodeType::kOrNode};
    const MovesFromRoot line{output.result_pv.begin(), output.result_pv.end()};
    ASSERT_TRUE(ValidatePvSuffix(root, line, nullptr)) << length_first;
    ASSERT_TRUE(IsStrictPvTerminal(root, line)) << length_first;
    const auto scope = RollForwardScoped(root, Span<const Move>{&line[0], line.size()});
    EXPECT_EQ(Count(root.OrHand()), 1) << length_first;
  }
}

TEST(KomoringHeights, LengthFirstStopDuringProofKeepsCompletedRootPv) {
  struct StopOnProgress : CapturingOutput {
    StopOnProgress(std::atomic_bool& stop, std::atomic_uint64_t& nodes) : stop{stop}, nodes{nodes} {}
    void operator()(const SearchState& state, std::string_view message) override {
      CapturingOutput::operator()(state, message);
      if (enabled && message.find("pv length first proof start") != std::string_view::npos) {
        reached = true;
        nodes_at_stop = nodes.load();
        stop.store(true);
      }
    }
    std::atomic_bool& stop;
    std::atomic_uint64_t& nodes;
    std::uint64_t nodes_at_stop{};
    bool enabled{};
    bool reached{};
  };
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;
  std::vector<Move> baseline;
  std::uint64_t progress_nodes = 0;
  for (unsigned mode : {0U, 1U, 2U, 3U}) {
    Search::Limits.nodes = mode == 2 ? progress_nodes : 0;
    Position pos;
    StateInfo state;
    pos.set("9/9/4+R4/9/6+P2/9/5R3/4S2k1/7B1 b 2Gb2g3s4n4l17p 1", &state, Threads[0]);
    EngineOption option = MakeTestOption();
    option.enable_pv_length_first = mode != 0;
    option.hash_mb = 16;
    option.node_limit = mode == 2 ? progress_nodes : 10000000;
    option.enable_pv_validation = true;
    KomoringHeights engine;
    engine.Init(option);
    auto& nodes = ResetSearchNodes();
    std::atomic_bool stop{false};
    StopOnProgress output{stop, nodes};
    output.enabled = mode == 1 || mode == 3;
    NewCountedSearch(engine, pos, output, nodes, stop, mode == 2 ? std::optional{progress_nodes} : std::nullopt);
    engine.Search(pos, 0);
    ASSERT_TRUE(output.result_state);
    ASSERT_EQ(output.result_state->node_state, NodeState::kProven);
    ASSERT_EQ(output.result_pv.size(), 5U);
    if (mode == 0) {
      baseline = output.result_pv;
    } else if (mode == 1 || mode == 3) {
      ASSERT_TRUE(output.reached);
      EXPECT_EQ(output.result_pv, baseline);
      ASSERT_GE(nodes.load(), output.nodes_at_stop);
      EXPECT_TRUE(stop.load());
      progress_nodes = output.nodes_at_stop;
      ASSERT_GT(progress_nodes, 0U);
    } else {
      EXPECT_TRUE(HasMessage(output, "pv length first proof start"));
      EXPECT_GE(nodes.load(), progress_nodes);
      EXPECT_EQ(output.result_pv, baseline);
    }
    Node root{pos, NodeType::kOrNode};
    const MovesFromRoot pv{output.result_pv.begin(), output.result_pv.end()};
    ASSERT_TRUE(ValidatePvSuffix(root, pv, nullptr));
    EXPECT_TRUE(IsStrictPvTerminal(root, pv));
    const auto scope = RollForwardScoped(root, Span<const Move>{&pv[0], pv.size()});
    EXPECT_EQ(Count(root.OrHand()), 0);
  }
}

TEST(KomoringHeights, LengthFirstOnePlyStopAndRepairBudgetPreserveRoot) {
  struct StopOnProof : CapturingOutput {
    explicit StopOnProof(std::atomic_bool& flag) : flag{flag} {}
    void operator()(const SearchState& state, std::string_view message) override {
      CapturingOutput::operator()(state, message);
      if (stop_on_proof && message.find("pv length first proof start") != std::string_view::npos) {
        reached = true;
        flag.store(true);
      }
    }
    std::atomic_bool& flag;
    bool stop_on_proof{};
    bool reached{};
  };
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 10000;
  std::vector<Move> baseline;
  for (unsigned mode = 0; mode < 3; ++mode) {
    Position pos;
    StateInfo state;
    pos.set("8k/6R2/7G1/9/9/9/9/9/9 b R 1", &state, Threads[0]);
    EngineOption option = MakeTestOption();
    if (mode == 2) {
      option.diag.pv_work_limits = "repair_nodes=0";
    }
    option.enable_pv_length_first = mode != 0;
    option.hash_mb = 16;
    option.node_limit = 10000000;
    option.enable_pv_validation = true;
    KomoringHeights engine;
    engine.Init(option);
    auto& nodes = ResetSearchNodes();
    std::atomic_bool stop{false};
    StopOnProof output{stop};
    output.stop_on_proof = mode == 1;
    NewCountedSearch(engine, pos, output, nodes, stop);
    engine.Search(pos, 0);
    ASSERT_TRUE(output.result_state) << mode;
    ASSERT_EQ(output.result_state->node_state, NodeState::kProven) << mode;
    ASSERT_EQ(output.result_pv.size(), 1U) << mode;
    if (mode == 0) {
      baseline = output.result_pv;
    } else {
      EXPECT_EQ(output.result_pv, baseline) << mode;
    }
    if (mode == 1) {
      EXPECT_TRUE(output.reached);
    }
    if (mode == 2) {
      EXPECT_TRUE(HasMessage(output, "pv length first proof steps=0 completed=0 reason=interrupted"));
      EXPECT_FALSE(stop.load());
    }
  }
}

TEST(KomoringHeights, LengthFirstKeepsExistingCertifiedShortRuleTerminal) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = kAmpleMateTimeMs;
  std::vector<Move> previous;
  for (const bool enabled : {false, true}) {
    Position pos;
    StateInfo state;
    pos.set("9/5+B3/1S7/p8/k8/9/2G6/9/9 b 2Rb3g3s4n4l17p 1", &state, Threads[0]);
    EngineOption option = MakeTestOption();
    option.enable_pv_length_first = enabled;
    option.hash_mb = 16;
    option.node_limit = std::numeric_limits<std::uint64_t>::max();
    option.enable_pv_validation = true;
    option.enable_pv_redundant_interposition = true;
    option.pv_construction_iteration = 4;
    KomoringHeights engine;
    engine.Init(option);
    CapturingOutput output;
    auto& nodes = ResetSearchNodes();
    std::atomic_bool stop{false};
    NewCountedSearch(engine, pos, output, nodes, stop);
    engine.Search(pos, 0);
    ASSERT_TRUE(output.result_state);
    ASSERT_EQ(output.result_state->node_state, NodeState::kProven);
    ASSERT_EQ(output.result_pv.size(), 5U);
    Node node{pos, NodeType::kOrNode};
    const MovesFromRoot pv{output.result_pv.begin(), output.result_pv.end()};
    EXPECT_TRUE(ValidatePvSuffix(node, pv, nullptr));
    EXPECT_TRUE(HasCertifiedCaptureMateTerminal(node, pv, kAlwaysTrue));
    if (enabled) {
      EXPECT_EQ(output.result_pv, previous);
      EXPECT_FALSE(HasMessage(output, "pv length first proof start"));
    } else {
      previous.assign(output.result_pv.begin(), output.result_pv.end());
    }
  }
}

}  // namespace komori::search

namespace komori::search {

// 合駒を含む人工局面。参照手順を与えず、認証終端を7手目に発見する。
struct DisplayRuleCertifiedCase {
  const char* name;
  const char* sfen;
  std::size_t pv_size;
};

class DisplayRuleCertifiedTest : public testing::TestWithParam<DisplayRuleCertifiedCase> {};

TEST_P(DisplayRuleCertifiedTest, IsCertified) {
  const auto& c = GetParam();
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = kAmpleMateTimeMs;
  Position pos;
  StateInfo state_info;
  pos.set(c.sfen, &state_info, Threads[0]);
  EngineOption option = MakeTestOption();
  option.hash_mb = 16;
  option.node_limit = std::numeric_limits<std::uint64_t>::max();
  option.enable_pv_validation = true;
  option.enable_pv_redundant_interposition = true;
  option.pv_construction_iteration = 4;
  KomoringHeights engine;
  engine.Init(option);
  CapturingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);
  ASSERT_TRUE(output.result_state);
  ASSERT_EQ(output.result_state->node_state, NodeState::kProven);
  ASSERT_EQ(output.result_pv.size(), c.pv_size);
  Node node{pos, NodeType::kOrNode};
  MovesFromRoot pv{output.result_pv.begin(), output.result_pv.end()};
  EXPECT_TRUE(ValidatePvSuffix(node, pv, nullptr));
  EXPECT_TRUE(HasCertifiedCaptureMateTerminal(node, pv, kAlwaysTrue));
}

INSTANTIATE_TEST_SUITE_P(
    Cases,
    DisplayRuleCertifiedTest,
    testing::Values(DisplayRuleCertifiedCase{"SevenPly", "6R2/9/9/9/5+R3/9/7+S1/5+L3/8k b 2b4g3s4n3l17p 1", 7U},
                    DisplayRuleCertifiedCase{"FivePly", "9/5+B3/1S7/p8/k8/9/2G6/9/9 b 2Rb3g3s4n4l17p 1", 5U}),
    [](const testing::TestParamInfo<DisplayRuleCertifiedCase>& info) { return std::string{info.param.name}; });

// 短手数集の局面をHash16・PV改善4段で解き、返したPVの手数と合法性を検査する。
void ExpectShortCasePv(const DisplayRuleCertifiedCase& c) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = kAmpleMateTimeMs;
  Position pos;
  StateInfo state_info;
  pos.set(c.sfen, &state_info, Threads[0]);
  EngineOption option = MakeTestOption();
  option.hash_mb = 16;
  option.node_limit = std::numeric_limits<std::uint64_t>::max();
  option.enable_pv_validation = true;
  option.enable_pv_redundant_interposition = true;
  option.pv_construction_iteration = 4;
  KomoringHeights engine;
  engine.Init(option);
  CapturingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);
  ASSERT_TRUE(output.result_state);
  ASSERT_EQ(output.result_state->node_state, NodeState::kProven);
  EXPECT_EQ(output.result_pv.size(), c.pv_size);
  Node node{pos, NodeType::kOrNode};
  MovesFromRoot pv{output.result_pv.begin(), output.result_pv.end()};
  EXPECT_TRUE(ValidatePvSuffix(node, pv, nullptr));
}

class ShortCertifiedTerminalTest : public testing::TestWithParam<DisplayRuleCertifiedCase> {};

// 短手数集のDB手順と同じ長さの、認証済み省略終端の短いPVを、長いstrict表示より優先して返す。
// 旧版は短い候補を作っても、strict・駒余り0の選択を落とさない規則で棄却し、より長いPVを返していた。
TEST_P(ShortCertifiedTerminalTest, PrefersShorterCertifiedTerminal) {
  ExpectShortCasePv(GetParam());
}

class HiddenShortProofTest : public testing::TestWithParam<DisplayRuleCertifiedCase> {};

// shortenが根で得た短い上界は、同じ持駒の完成済みentry(旧PVの鎖)に書き込めない。
// 旧版はResolveMateがその旧鎖を読み直し、shorten前と同じ長さのPVを返していた。
TEST_P(HiddenShortProofTest, ReconstructsShortenBoundHiddenByCompleteChain) {
  ExpectShortCasePv(GetParam());
}

class RuleProofCaptureTerminalTest : public testing::TestWithParam<DisplayRuleCertifiedCase> {};

// 規則証明を持つ根でも、旧PVより短い認証済み即取り終端の候補を採る。
// 旧版は同じprojectionの所有規則がない候補を棄却し、より長いPVを返していた。
TEST_P(RuleProofCaptureTerminalTest, AdoptsShorterCaptureTerminalWithoutOwnedRule) {
  ExpectShortCasePv(GetParam());
}

INSTANTIATE_TEST_SUITE_P(
    Cases,
    RuleProofCaptureTerminalTest,
    // 短手数集#797。DB手順は11手で、旧版は15手を返した。
    testing::Values(DisplayRuleCertifiedCase{"Short797", "9/9/9/2+R1RB3/5k3/9/9/4G4/9 b b3g4s4n4l18p 1", 11U}),
    [](const testing::TestParamInfo<DisplayRuleCertifiedCase>& info) { return std::string{info.param.name}; });

class StaleCaptureBoundTest : public testing::TestWithParam<DisplayRuleCertifiedCase> {};

// 合駒の詰み手順が別の手で取るとき、無駄合判定に使う捕獲後上界は古いまま残る。
// 旧版はその上界で合駒を最長応手として残し、より長いPVを返していた。
TEST_P(StaleCaptureBoundTest, TightensCaptureBoundOfRetainedInterposition) {
  ExpectShortCasePv(GetParam());
}

INSTANTIATE_TEST_SUITE_P(
    Cases,
    StaleCaptureBoundTest,
    // 短手数集#511。DB手順は9手で、旧版は11手を返した。
    testing::Values(DisplayRuleCertifiedCase{"Short511", "9/9/3+R2+R2/9/6+B2/5S3/3S5/5kg2/9 b b3g2s4n4l18p 1", 9U}),
    [](const testing::TestParamInfo<DisplayRuleCertifiedCase>& info) { return std::string{info.param.name}; });

class VirtualCaptureInterpositionTest : public testing::TestWithParam<DisplayRuleCertifiedCase> {};

// 玉の隣の打合は、王手駒で取って駒を返した局面の短い詰みがTTに無いと無効合にならない。
// 旧版はその局面に長い証明しか持たず、無駄合を最長応手として残し、より長いPVを返していた。
TEST_P(VirtualCaptureInterpositionTest, ProbesReturnedHandPositionOfAdjacentDrop) {
  ExpectShortCasePv(GetParam());
}

INSTANTIATE_TEST_SUITE_P(
    Cases,
    VirtualCaptureInterpositionTest,
    // 玉の移動で長い問 rank 205・747。205 は初期局面で、DB手順は9手、旧版は11手を返した。
    // 747 は初期局面の探索が重いため、DB手順 3h2g 1h2i の後の局面を使う。残り9手で、旧版は11手を返した。
    testing::Values(DisplayRuleCertifiedCase{"Rank205", "9/9/9/9/9/3B5/4R1GS1/6Sk1/9 b rb3g2s4n4l18p 1", 9U},
                    DisplayRuleCertifiedCase{"Rank747", "9/9/9/9/9/9/2R3+SS1/9/7k1 b Gr2b3g2s4n4l18p 3", 9U}),
    [](const testing::TestParamInfo<DisplayRuleCertifiedCase>& info) { return std::string{info.param.name}; });

class DefendedFarDropInterpositionTest : public testing::TestWithParam<DisplayRuleCertifiedCase> {};

// 玉方の利きがある距離2以上の打合も、取って駒を返した局面の詰みが候補長以下なら無効合になる。
// 旧版は利きのある遠い打合を常に有効合とし、無駄合を最長応手として残していた。
TEST_P(DefendedFarDropInterpositionTest, ComparesReturnedHandPositionOfDefendedFarDrop) {
  ExpectShortCasePv(GetParam());
}

INSTANTIATE_TEST_SUITE_P(
    Cases,
    DefendedFarDropInterpositionTest,
    // 玉の移動で長い問 rank 916 の DB 外の手順 1c2d+ 1e2d 4g2g S*2e 2b2c 2d1d の後。
    // 4i4d への B*3d(2e の銀が守る)は無駄合で、4i4d 1d1e 1g1f 2e1f 2g2d の5手。旧版は B*3d を残し7手を返した。
    testing::Values(DisplayRuleCertifiedCase{"Rank916KingTo1d", "9/6S2/7G1/8k/7s1/9/7+RP/9/5R3 b P2b3g2s4n4l16p 7",
                                             5U}),
    [](const testing::TestParamInfo<DisplayRuleCertifiedCase>& info) { return std::string{info.param.name}; });

INSTANTIATE_TEST_SUITE_P(
    Cases,
    HiddenShortProofTest,
    // 短手数集#270・#688。DB手順はともに9手で、旧版はHash16で11手・13手を返した。
    // #270 はメモ定義の手数の7手を返す。
    testing::Values(DisplayRuleCertifiedCase{"Short270", "9/9/9/9/9/9/1R+R4+S1/6G2/8k b 2b3g3s4n4l18p 1", 7U},
                    DisplayRuleCertifiedCase{"Short688", "5+R3/9/9/6B2/5Sk2/4R1B2/9/9/9 b 4g3s4n4l18p 1", 9U}),
    [](const testing::TestParamInfo<DisplayRuleCertifiedCase>& info) { return std::string{info.param.name}; });

INSTANTIATE_TEST_SUITE_P(
    Cases,
    ShortCertifiedTerminalTest,
    // 短手数集#947・#521。DB手順はともに11手で、旧版はHash16でともに13手を返した。
    testing::Values(DisplayRuleCertifiedCase{"Short947", "9/9/9/3R5/9/8+B/2+R4G1/9/8k b b3g4s4n4l18p 1", 11U},
                    DisplayRuleCertifiedCase{"Short521", "9/9/9/9/9/8+R/1+R4G2/9/6k2 b 2b3g4s4n4l18p 1", 11U}),
    [](const testing::TestParamInfo<DisplayRuleCertifiedCase>& info) { return std::string{info.param.name}; });

struct DisplayRuleStopCase {
  const char* name;
  const char* sfen;
  const char* trigger;
  std::size_t pv_size;
};

class DisplayRuleStopTest : public testing::TestWithParam<DisplayRuleStopCase> {};

TEST_P(DisplayRuleStopTest, KeepsCompletedPv) {
  const auto& c = GetParam();
  struct StopOnTrigger : CapturingOutput {
    StopOnTrigger(std::atomic_bool& flag, std::string_view trigger) : flag{flag}, trigger{trigger} {}
    void operator()(const SearchState& state, std::string_view message) override {
      CapturingOutput::operator()(state, message);
      if (message.find(trigger) != std::string_view::npos) {
        reached = true;
        flag.store(true);
      }
    }
    std::atomic_bool& flag;
    std::string_view trigger;
    bool reached{};
  };
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 60000;
  Position pos;
  StateInfo state_info;
  pos.set(c.sfen, &state_info, Threads[0]);
  EngineOption option = MakeTestOption();
  option.diag.pv_trace = true;
  option.hash_mb = 16;
  option.node_limit = std::numeric_limits<std::uint64_t>::max();
  option.enable_pv_validation = true;
  option.enable_pv_redundant_interposition = true;
  option.pv_construction_iteration = 4;
  KomoringHeights engine;
  engine.Init(option);
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  StopOnTrigger output{stop, c.trigger};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);
  ASSERT_TRUE(output.reached);
  ASSERT_TRUE(output.result_state);
  ASSERT_EQ(output.result_state->node_state, NodeState::kProven);
  ASSERT_EQ(output.result_pv.size(), c.pv_size);
  Node node{pos, NodeType::kOrNode};
  MovesFromRoot pv{output.result_pv.begin(), output.result_pv.end()};
  EXPECT_TRUE(ValidatePvSuffix(node, pv, nullptr));
  EXPECT_TRUE(IsStrictPvTerminal(node, pv));
}

INSTANTIATE_TEST_SUITE_P(
    Cases,
    DisplayRuleStopTest,
    // 旧SevenPly(`6R2/.../8k b 2b4g3s4n3l17p 1`)は、T1合流判定で最初から7手になり
    // 「display candidate length=7」の途中状態を経由しなくなったため外した。
    // 旧ProofActive(`9/5+B3/.../9 b 2Rb3g3s4n4l17p 1`)は、改善反復で5手の認証済み即取り終端を
    // 採るようになり、7手以上を前提とする表示探索へ入らなくなったため、短手数集の7手strict局面へ替えた。
    testing::Values(DisplayRuleStopCase{"ProofActive", "6kg1/5g3/7B1/5SN2/9/9/9/9/7L1 b N2rb2g3s2n3l18p 1",
                                        "pv display proof active", 7U}),
    [](const testing::TestParamInfo<DisplayRuleStopCase>& info) { return std::string{info.param.name}; });

TEST(KomoringHeights, DisplayRuleSearchesBothActualHistories) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = kAmpleMateTimeMs;
  constexpr const char* kSfen = "9/5+B3/1S7/p8/k8/9/2G6/9/9 b 2Rb3g3s4n4l17p 1";
  std::optional<PvDisplayProofContext> first_context;
  for (int history = 0; history < 2; ++history) {
    ::TestNode node{kSfen, NodeType::kOrNode};
    const std::array<const char*, 4> moves = history == 0 ? std::array<const char*, 4>{"4b5a", "9e9f", "5a4b", "9f9e"}
                                                          : std::array<const char*, 4>{"4b3a", "9e9f", "3a4b", "9f9e"};
    for (const char* text : moves) {
      const Move move = USI::to_move(node.Pos(), text);
      ASSERT_TRUE(MoveList<LEGAL_ALL>{node.Pos()}.contains(move));
      node->DoMove(move);
    }
    if (history == 0) {
      first_context.emplace(*node);
    } else {
      ASSERT_FALSE(first_context->Matches(*node));
    }
    EngineOption option = MakeTestOption();
    option.hash_mb = 16;
    option.node_limit = std::numeric_limits<std::uint64_t>::max();
    option.enable_pv_validation = true;
    option.enable_pv_redundant_interposition = true;
    option.pv_construction_iteration = 4;
    KomoringHeights engine;
    engine.Init(option);
    CapturingOutput output;
    auto& nodes = ResetSearchNodes();
    std::atomic_bool stop{false};
    node.Pos().set_nodes(&nodes);
    engine.NewSearch(node.Pos(), output, NodeCounters{&nodes}, stop);
    engine.Search(node.Pos(), 0);
    ASSERT_TRUE(output.result_state);
    ASSERT_EQ(output.result_state->node_state, NodeState::kProven);
    ASSERT_EQ(output.result_pv.size(), 5U);
    MovesFromRoot pv{output.result_pv.begin(), output.result_pv.end()};
    EXPECT_TRUE(ValidatePvSuffix(*node, pv, nullptr));
    EXPECT_TRUE(HasCertifiedCaptureMateTerminal(*node, pv, kAlwaysTrue));
  }
}

TEST(KomoringHeights, UnknownRootCandidateCanProduceVerifiedShortPv) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = kAmpleMateTimeMs;
  Position pos;
  StateInfo state_info;
  pos.set("9/9/9/+B8/9/9/4+R4/9/7k1 b RGb3g4s4n4l18p 1", &state_info, Threads[0]);
  EngineOption option = MakeTestOption();
  option.hash_mb = 16;
  option.node_limit = std::numeric_limits<std::uint64_t>::max();
  option.enable_pv_validation = true;
  option.enable_pv_redundant_interposition = true;
  option.pv_construction_iteration = 4;
  KomoringHeights engine;
  engine.Init(option);
  CapturingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);
  ASSERT_TRUE(output.result_state);
  ASSERT_EQ(output.result_state->node_state, NodeState::kProven);
  ASSERT_EQ(output.result_pv.size(), 5U);
  Node node{pos, NodeType::kOrNode};
  MovesFromRoot pv{output.result_pv.begin(), output.result_pv.end()};
  EXPECT_TRUE(ValidatePvSuffix(node, pv, nullptr));
  EXPECT_TRUE(IsStrictPvTerminal(node, pv));
}

namespace {
struct MemoProbeTtSelection {
  std::vector<std::string> pv;
  std::string selected;
};

// 1スレッドの go mate で解いた後、根から moves だけ進めた局面で TT が選ぶ手を返す。
MemoProbeTtSelection SearchAndDumpTtSelection(const char* sfen, const std::vector<std::string>& moves) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 60000;
  USI::OptionsMap options;
  USI::init(options);
  ui::usi::InitializeMap(options);
  options["USI_Hash"] = std::string{"64"};
  options["Threads"] = std::string{"1"};
  options["PvInterval"] = std::string{"0"};
  const auto option = ui::usi::ParseEngineOption(options);
  MemoProbeTtSelection result;
  if (!option) {
    ADD_FAILURE() << "ParseEngineOption failed";
    return result;
  }
  Position pos;
  StateInfo state_info;
  pos.set(sfen, &state_info, Threads[0]);
  KomoringHeights engine;
  engine.Init(*option);
  CapturingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);
  for (const Move move : output.result_pv) {
    result.pv.push_back(USI::move(move));
  }

  std::vector<StateInfo> states(moves.size());
  for (std::size_t i = 0; i < moves.size(); ++i) {
    pos.do_move(USI::to_move(pos, moves[i]), states[i]);
  }
  output.messages.clear();
  EXPECT_TRUE(engine.OutputTtDump(pos));
  constexpr std::string_view kKey = "selected=";
  for (const auto& message : output.messages) {
    if (message.rfind("tt_dump parent ", 0) != 0) {
      continue;
    }
    const auto begin = message.find(kKey) + kKey.size();
    result.selected = message.substr(begin, message.find(' ', begin) - begin);
  }
  return result;
}
}  // namespace

// short1000 rank 449。根の手ごとの構築でメモ定義の判定を使っても、深さ3の合駒のTTの選択は G*5f へ移らず11手に届く。
TEST(KomoringHeights, MemoDefinitionProbeKeepsTtSelectionOfDeepInterposition) {
  constexpr const char* kSfen = "9/9/9/2S3B2/4kg3/5R3/4P1+R2/9/9 b b3g3s4n4l17p 1";
  const std::vector<std::string> moves{"4f4e", "5e6f", "3g4f"};
  const auto with_probe = SearchAndDumpTtSelection(kSfen, moves);
  EXPECT_EQ(with_probe.pv.size(), 11U);
  EXPECT_FALSE(with_probe.selected.empty());
  EXPECT_NE(with_probe.selected, "G*5f");
}

// short1000 rank 320 の 3e4f 3g3h の後。7e7h への遠い合駒 B*6h は、角を持つと10手かかるので KH の規則では有効合に
// 数える。取った角を返した局面は合駒以外の最長の応手 3h2g と同じ6手で詰むので、exact_memo_probe は最長の応手から外す。
TEST(KomoringHeights, MemoDefinitionProbeRemovesFarInterpositionCoveredByReturnedMate) {
  constexpr const char* kSfen = "9/9/9/6+B2/2R6/5S3/9/6k2/4+Rg3 b Gb2g3s4n4l18p 3";
  const auto result = SearchAndDumpTtSelection(kSfen, {});
  const std::vector<std::string> expected{"7e7h", "3h2g", "G*3g", "2g1g", "3d3e", "1g1f", "3e2f"};
  EXPECT_EQ(result.pv, expected);
}

// short1000 rank 303。5c4b+ の子は TT に長い詰みだけが残り、反復でも certified repair でもメモ定義の9手へ縮まない。
// 4h1h の後の1筋の合駒を TT の手数で有効合と数えると、表示候補の探索も9手を作れず、4h4d の11手を返した。
TEST(KomoringHeights, MemoDefinitionRootMoveDisplayReachesMemoLen) {
  const auto result = SearchAndDumpTtSelection("9/9/4B1k2/9/9/9/8+B/5+R3/9 b Gr3g4s4n4l18p 1", {});
  ASSERT_EQ(result.pv.size(), 9U);
  EXPECT_EQ(result.pv.front(), "5c4b+");
}

TEST(KomoringHeights, PvConstructionScoreDoesNotRegressOnCompletion) {
  struct TimelineOutput : EngineOutputInterface {
    struct Entry {
      std::optional<Score> score;
      bool score_is_bound{};
      std::string label;
    };
    std::vector<Entry> timeline;
    std::optional<SearchState> result_state;
    std::vector<Move> result_pv;

    void operator()(const SearchState&, const MultiPVInfo& multi_pv) override {
      if (!multi_pv.empty() && !multi_pv.front().suppress_score && multi_pv.front().score.has_value()) {
        timeline.push_back({multi_pv.front().score, multi_pv.front().score_is_bound, "pv"});
      }
    }

    void operator()(const SearchState& state, std::string_view message) override {
      timeline.push_back({state.score, state.score_is_bound, std::string{message}});
    }

    void OutputResult(const SearchState& state, MovesFromRootView pv) override {
      result_state = state;
      result_pv.assign(pv.begin(), pv.end());
    }

    void SetMateSearch(bool) override {}
  };

  const auto parse_number = [](std::string_view text) -> std::optional<Score::ScoreValue> {
    if (text.empty()) {
      return std::nullopt;
    }
    Score::ScoreValue value = 0;
    for (const char ch : text) {
      if (ch < '0' || ch > '9') {
        return std::nullopt;
      }
      value = value * 10 + (ch - '0');
    }
    return value;
  };

  const auto parse_constructed_plies = [&](std::string_view message) -> std::optional<Score::ScoreValue> {
    constexpr std::string_view kPrefix = "constructed the mate sequence starting with ";
    if (message.rfind(kPrefix, 0) != 0) {
      return std::nullopt;
    }
    const std::size_t colon = message.find(": ", kPrefix.size());
    if (colon == std::string_view::npos) {
      return std::nullopt;
    }
    const std::size_t plies_pos = message.find(" plies", colon + 2);
    if (plies_pos == std::string_view::npos) {
      return std::nullopt;
    }
    return parse_number(message.substr(colon + 2, plies_pos - (colon + 2)));
  };

  const auto parse_proven_within = [&](std::string_view message) -> std::optional<Score::ScoreValue> {
    constexpr std::string_view kMarker = "(proven within ";
    const std::size_t pos = message.find(kMarker);
    if (pos == std::string_view::npos) {
      return std::nullopt;
    }
    const std::size_t plies_pos = message.find(" plies", pos + kMarker.size());
    if (plies_pos == std::string_view::npos) {
      return std::nullopt;
    }
    return parse_number(message.substr(pos + kMarker.size(), plies_pos - (pos + kMarker.size())));
  };

  const auto run_case = [&](const char* sfen, bool fast_mode, std::uint32_t multi_pv, TimePoint mate_limit,
                            TimelineOutput& output) {
    SearchLimitsScope limits_scope;
    Search::Limits = Search::LimitsType{};
    Search::Limits.mate = mate_limit;
    USI::OptionsMap options;
    USI::init(options);
    ui::usi::InitializeMap(options);
    options["USI_Hash"] = std::string{"64"};
    options["Threads"] = std::string{"1"};
    options["PvInterval"] = std::string{"0"};
    options["MultiPV"] = std::to_string(multi_pv);
    auto option = ui::usi::ParseEngineOption(options);
    ASSERT_TRUE(option.has_value());
    // 証明長より短い PV を構築する場面を作るので、根の返却則の読みで構築を省かない。
    option->enable_root_retsq_line = false;
    option->enable_improvement_proof_without_read = false;
    if (fast_mode) {
      option->enable_pv_validation = false;
    }
    Position pos;
    StateInfo state_info;
    pos.set(sfen, &state_info, Threads[0]);
    KomoringHeights engine;
    engine.Init(*option);
    auto& nodes = ResetSearchNodes();
    std::atomic_bool stop{false};
    NewCountedSearch(engine, pos, output, nodes, stop);
    engine.Search(pos, 0);
  };

  // 通常パス: TT の証明長より短い PV を構築する小さい局面で、手順構築の前後を通して score が悪化しないこと。
  {
    TimelineOutput output;
    run_case("l5+R1l/4kS3/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL b 3GSP4p 93", false, 1, 60000, output);
    ASSERT_TRUE(output.result_state.has_value());
    ASSERT_EQ(output.result_state->node_state, NodeState::kProven);
    std::optional<Score::ScoreValue> best_mate;
    std::optional<Score::ScoreValue> proven_within;
    std::optional<Score::ScoreValue> constructed_plies;
    for (const auto& entry : output.timeline) {
      if (const auto within = parse_proven_within(entry.label)) {
        proven_within = *within;
      }
      if (entry.score && entry.score->GetKind() == Score::Kind::kWin) {
        if (best_mate) {
          EXPECT_LE(entry.score->GetValue(), *best_mate) << "regressed at: " << entry.label;
        }
        best_mate = best_mate ? std::min(*best_mate, entry.score->GetValue()) : entry.score->GetValue();
      }
      if (const auto plies = parse_constructed_plies(entry.label)) {
        constructed_plies = *plies;
        ASSERT_TRUE(entry.score.has_value()) << entry.label;
        EXPECT_EQ(entry.score->GetKind(), Score::Kind::kWin) << entry.label;
        EXPECT_EQ(entry.score->GetValue(), *plies) << entry.label;
        EXPECT_FALSE(entry.score_is_bound) << entry.label;
      }
    }
    ASSERT_TRUE(proven_within.has_value());
    ASSERT_TRUE(constructed_plies.has_value());
    EXPECT_GT(*proven_within, *constructed_plies);
  }

  // fast パス: 構築完了行の score が手順の手数と一致し、より長い mate に戻らないこと。
  {
    TimelineOutput output;
    run_case("l5+R1l/4kS3/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL b 3GSP4p 93", true, 1, 60000, output);
    ASSERT_TRUE(output.result_state.has_value());
    ASSERT_EQ(output.result_state->node_state, NodeState::kProven);
    std::optional<Score::ScoreValue> best_mate;
    bool saw_constructed = false;
    for (const auto& entry : output.timeline) {
      if (entry.score && entry.score->GetKind() == Score::Kind::kWin) {
        if (best_mate) {
          EXPECT_LE(entry.score->GetValue(), *best_mate) << "regressed at: " << entry.label;
        }
        best_mate = best_mate ? std::min(*best_mate, entry.score->GetValue()) : entry.score->GetValue();
      }
      if (const auto plies = parse_constructed_plies(entry.label)) {
        saw_constructed = true;
        ASSERT_TRUE(entry.score.has_value()) << entry.label;
        EXPECT_EQ(entry.score->GetKind(), Score::Kind::kWin) << entry.label;
        EXPECT_EQ(entry.score->GetValue(), *plies) << entry.label;
        EXPECT_FALSE(entry.score_is_bound) << entry.label;
      }
    }
    EXPECT_TRUE(saw_constructed);
  }

  // MultiPV: 2手目の構築完了で、1手目の最善手数より長い mate に悪化しないこと。
  {
    TimelineOutput output;
    run_case("4k4/9/3PPP3/9/9/9/9/9/9 b 2G 1", false, 2, 0, output);
    ASSERT_TRUE(output.result_state.has_value());
    ASSERT_EQ(output.result_state->node_state, NodeState::kProven);
    std::optional<Score::ScoreValue> best_mate;
    int constructed_count = 0;
    for (const auto& entry : output.timeline) {
      if (entry.score && entry.score->GetKind() == Score::Kind::kWin) {
        if (best_mate) {
          EXPECT_LE(entry.score->GetValue(), *best_mate) << "regressed at: " << entry.label;
        }
        best_mate = best_mate ? std::min(*best_mate, entry.score->GetValue()) : entry.score->GetValue();
      }
      if (parse_constructed_plies(entry.label).has_value()) {
        ++constructed_count;
        ASSERT_TRUE(entry.score.has_value()) << entry.label;
        EXPECT_EQ(entry.score->GetKind(), Score::Kind::kWin) << entry.label;
        EXPECT_EQ(entry.score->GetValue(), *best_mate) << entry.label;
        EXPECT_FALSE(entry.score_is_bound) << entry.label;
      }
    }
    EXPECT_GE(constructed_count, 2);
  }
}

namespace {

// 1 thread の go mate で、`go_time` まで探索する。`now` を渡せば、期限を実時計の代わりにその時計で測る。
void SearchForGoTime(const char* sfen,
                     EngineOption option,
                     CapturingOutput& output,
                     std::atomic_bool& stop,
                     std::chrono::milliseconds go_time,
                     PeriodicAlarm::Now now = {}) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = static_cast<int>(go_time.count());
  Time.reset();
  Position pos;
  StateInfo state_info;
  pos.set(sfen, &state_info, Threads[0]);
  option.node_limit = std::numeric_limits<std::uint64_t>::max();
  KomoringHeights engine;
  engine.Init(option);
  auto& nodes = ResetSearchNodes();
  NewCountedSearch(engine, pos, output, nodes, stop, std::nullopt, std::move(now));
  engine.Search(pos, 0);
}

void SearchWithOneThread(const char* sfen, EngineOption option, CapturingOutput& output, std::atomic_bool& stop) {
  SearchForGoTime(sfen, std::move(option), output, stop, std::chrono::milliseconds{kAmpleMateTimeMs});
}

// 2 thread で探索し、main thread の出力を返す。`mate_ms` が 0 なら通常 go、それ以外なら go mate にする。
void SearchWithTwoThreadsFor(TimePoint mate_ms,
                             const char* sfen,
                             EngineOption option,
                             CapturingOutput& output,
                             std::atomic_bool& stop) {
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = mate_ms;
  Time.reset();
  Position main_pos;
  Position worker_pos;
  StateInfo main_state;
  StateInfo worker_state;
  main_pos.set(sfen, &main_state, Threads[0]);
  worker_pos.set(sfen, &worker_state, Threads[0]);
  option.threads = 2;
  option.node_limit = std::numeric_limits<std::uint64_t>::max();
  KomoringHeights engine;
  engine.Init(option);
  auto& main_nodes = ResetSearchNodes();
  std::atomic_uint64_t worker_nodes{0};
  worker_pos.set_nodes(&worker_nodes);
  main_pos.set_nodes(&main_nodes);
  engine.NewSearch(main_pos, output, NodeCounters{&main_nodes, &worker_nodes}, stop);
  std::thread worker{[&] {
    InitializeThread(1);
    engine.Search(worker_pos, 1);
  }};
  engine.Search(main_pos, 0);
  worker.join();
  // monitor の counter が main の Position で進まないと、node 予算で止まる手順構築が終わらずハングしうる。
  // ハングは時々しか起きないので、配線の誤りは毎回の実行でここで検出する。
  EXPECT_GT(main_nodes.load(), 0U);
}

void SearchWithTwoThreads(const char* sfen, EngineOption option, CapturingOutput& output, std::atomic_bool& stop) {
  SearchWithTwoThreadsFor(0, sfen, std::move(option), output, stop);
}

/// 手順構築の経過。根の読み直しの診断と、構築ごとの作業量を、出た順に並べる。
std::vector<std::string> ConstructionSteps(const std::vector<std::string>& messages) {
  std::vector<std::string> steps;
  for (const auto& message : messages) {
    if (message.find("pv memo root retsq: ") == 0) {
      steps.push_back(message);
    } else if (const auto begin = message.find("\"work_nodes\":"); begin != std::string::npos) {
      steps.push_back(message.substr(begin, message.find(',', begin) - begin));
    }
  }
  return steps;
}

// `mate_search` に go mate で解かせ、手順構築の前に保存した状態を再生して、同じ手順に着くことを確かめる。
// `final_continuation` なら `diagnostics final` で再生し、経過が同じことも確かめる。`search` は go mate の出力。
template <typename MateSearch>
void ExpectReplayRepeats(const char* sfen,
                         const EngineOption& option,
                         MateSearch mate_search,
                         CapturingOutput& search,
                         bool final_continuation = true) {
  const auto path = testing::TempDir() + "kh_mate_capture_" + std::to_string(::getpid());
  const auto cleanup = Defer{[&path] { std::remove(path.c_str()); }};
  EngineOption capture_option = option;
  capture_option.diag.pv_capture = path;
  capture_option.diag.pv_capture_version = "3";
  capture_option.diag.pv_capture_user_result = true;
  std::atomic_bool stop{false};
  {
    const auto restore = Defer{[] { diagnostic::g_has_provenance = false; }};
    diagnostic::g_has_provenance = true;
    mate_search(sfen, capture_option, search, stop);
  }
  EXPECT_TRUE(HasMessage(search, "pv fixture saved "));

  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  CapturingOutput replay;
  std::string error;
  EXPECT_TRUE(KomoringHeights::ReplayPvFixture(path, replay, &error, true, nullptr, &option, final_continuation))
      << error;
  std::string line;
  for (const Move move : search.result_pv) {
    line += (line.empty() ? "\"moves\":[\"" : "\",\"") + USI::move(move);
  }
  EXPECT_FALSE(line.empty());
  EXPECT_TRUE(HasMessage(replay, line + "\"]"));
  if (!final_continuation) {
    return;
  }
  EXPECT_EQ(ConstructionSteps(replay.messages), ConstructionSteps(search.messages));
  const bool has_quality = search.result_state && search.result_state->pv_quality;
  EXPECT_TRUE(has_quality &&
              HasMessage(replay, "pv replay final quality exit=" + search.result_state->pv_quality->exit + " "));
}

}  // namespace

// worker が根を確定しても main の根は未確定で戻りうる。このとき子を選ばず再 dispatch し、
// 結果なしの bestmove resign で終わらない。競合の発生は乱数的なので、複数回の実行で確かめる。
// 根の B*1d、B*1e などはどれもメモ定義で 6 手の有効な応手なので、根の手は1つに決めず、手順の正しさを確かめる。
TEST(KomoringHeights, TwoThreadAndRootNormalGoReportsMateWhenWorkerFinishesRoot) {
  constexpr const char* kSfen = "9/6G2/5+B2k/7p1/9/9/9/9/8+R w Srb3g3s4n4l17p 2";
  constexpr int kRuns = 6;
  // exact_memo_probe で、メモ定義の L=6 の有効な応手(無効合でも予算切れでもないもの)。
  constexpr std::array<std::string_view, 14> kMemoLongestReplies = {
      "P*1d", "N*1d", "S*1d", "G*1d", "B*1d", "R*1d", "B*1e", "R*1e", "B*1f", "R*1f", "B*1g", "R*1g", "B*1h", "R*1h",
  };
  EngineOption option = MakeTestOption();
  option.pv_construction_iteration = 4;
  option.enable_pv_length_first = true;
  option.enable_pv_redundant_interposition = true;
  for (int run = 0; run < kRuns; ++run) {
    CapturingOutput output;
    std::atomic_bool stop{false};
    SearchWithTwoThreads(kSfen, option, output, stop);
    ASSERT_TRUE(output.result_state.has_value()) << "run=" << run;
    ASSERT_EQ(output.result_state->node_state, NodeState::kProven) << "run=" << run;
    ASSERT_EQ(output.result_pv.size(), 6U) << "run=" << run;
    Position pos;
    StateInfo state_info;
    pos.set(kSfen, &state_info, Threads[0]);
    Node root{pos, NodeType::kAndNode};
    const MovesFromRoot pv{output.result_pv.begin(), output.result_pv.end()};
    EXPECT_TRUE(ValidatePvSuffix(root, pv, nullptr)) << "run=" << run;
    const std::string first = USI::move(output.result_pv.front());
    EXPECT_NE(std::find(kMemoLongestReplies.begin(), kMemoLongestReplies.end(), first), kMemoLongestReplies.end())
        << "run=" << run << " first=" << first;
  }
}

/// 根の返却則の読みの記録。
struct RootReadOutput : CapturingOutput {
  std::atomic_bool stop{false};
  std::size_t stop_after{0};  ///< この回数だけ読んだら探索を止める。0 なら止めない
  std::vector<std::string> reads;

  void operator()(const SearchState& state, std::string_view message) override {
    CapturingOutput::operator()(state, message);
    if (message.find("root retsq line: ") == 0) {
      reads.emplace_back(message);
      stop = reads.size() == stop_after;
    }
  }
};

// 1 回目の読みが尽きても、短い証明を探した後に、同じ表で続きを読んで最短手順を採る。1 つ目は最初の証明が最短の局面。
// 2 つ目は 15 手の証明を 9 手まで縮める局面。3 つ目は玉方の根で、短い証明は探さない。
// 2 thread では置換表に残る知識が実行ごとに変わり、2 つ目の局面は約 750 読みで最短が決まることがある。上限は
// それより小さくする。
TEST(KomoringHeights, SecondRootReadContinuesFirst) {
  struct Case {
    const char* sfen;
    std::uint64_t reads;
    std::size_t len;
    const char* pre_search;
  };
  EngineOption option = MakeTestOption();
  option.enable_root_retsq_line = true;
  option.enable_pv_redundant_interposition = true;
  for (const auto& [sfen, reads, len, pre_search] :
       {Case{"9/2b6/9/2RB1g3/9/4k1+N2/9/3G5/9 b Grg4s3n4l18p 1", 1500, 11, "pre pv proof: from=10 to=10 "},
        Case{"3kl4/1+pl2p+B2/1NL1ps3/1P3PB2/2S6/4L4/9/9/9 b NP2r4g2s2n12p 1", 500, 9, "pre pv proof: from=14 to=8 "},
        Case{"9/9/9/3B5/2R4k1/5+B3/9/2N3G2/9 w Gr2g4s3n4l18p 12", 2000, 8, nullptr}}) {
    option.diag.root_retsq_reads = reads;
    for (const auto& search : {SearchWithOneThread, SearchWithTwoThreads}) {
      const bool two_threads = search == SearchWithTwoThreads;
      SCOPED_TRACE(testing::Message() << sfen << " two_threads=" << two_threads);
      RootReadOutput output;
      search(sfen, option, output, output.stop);
      ASSERT_TRUE(output.result_state && output.result_state->pv_quality);
      EXPECT_EQ(output.result_pv.size(), len);
      EXPECT_EQ(output.result_state->pv_quality->exit, "root_retsq_line");
      ASSERT_EQ(output.reads.size(), 2U);
      EXPECT_NE(output.reads[0].find(" result=exhausted"), std::string::npos) << output.reads[0];
      EXPECT_NE(output.reads[1].find(" result=adopted"), std::string::npos) << output.reads[1];
      EXPECT_EQ(HasMessage(output, "pre pv proof: from="), pre_search != nullptr);
      // 2 thread では、最初の証明の手数が実行ごとに変わる。
      EXPECT_TRUE(pre_search == nullptr || two_threads || HasMessage(output, pre_search));
    }
  }
}

// 玉方の根で、2 回目の読みが 18 手の証明より短い 16 手の詰みを示して尽きる。構築の前に止められても、その手順を返す。
TEST(KomoringHeights, ReturnsRootBoundLineIfStoppedBeforeConstruction) {
  EngineOption option = MakeTestOption();
  option.enable_root_retsq_line = true;
  option.enable_pv_redundant_interposition = true;
  option.diag.root_retsq_reads = 10'000;
  RootReadOutput output;
  output.stop_after = 2;
  SearchWithOneThread("3s5/2gG5/3Gk4/5p3/3B1+R3/9/9/9/9 w Grb3s4n4l17p 2", option, output, output.stop);
  ASSERT_TRUE(output.result_state && output.result_state->pv_quality);
  EXPECT_EQ(output.result_pv.size(), 16U);
  EXPECT_EQ(output.result_state->pv_quality->exit, "not_run");
  EXPECT_EQ(output.result_state->pv_quality->origin, "root_retsq_bound");
}

// 2 回目の読みが、証明より短い詰みを示して尽きる。
// 構築した手順がそれより長いか、構築が失敗したときだけ、その手順に替える。
TEST(KomoringHeights, ReplacesConstructionWithShorterRootBoundLine) {
  struct Case {
    const char* name;
    const char* sfen;
    std::uint64_t reads;
    std::size_t len;
    bool construction_fails;
    const char* origin;
  };
  constexpr const char* kSameLength = "1+B1pg+P3/4kp1g1/3P1P3/9/5B3/9/9/9/9 b G2rg4s4n4l13p 1";
  EngineOption option = MakeTestOption();
  option.enable_root_retsq_line = true;
  option.enable_pv_redundant_interposition = true;
  for (const auto& [name, sfen, reads, len, construction_fails, origin] :
       {Case{"longer construction", "9/4+R4/8R/9/7k1/9/7B1/8+B/9 b 4g4s4n4l18p 1", 2'000, 9, false, "root_retsq_bound"},
        Case{"construction of the same length", kSameLength, 8'000, 19, false, "resolve_mate"},
        Case{"failed construction", kSameLength, 8'000, 19, true, "root_retsq_bound"}}) {
    SCOPED_TRACE(name);
    option.diag.root_retsq_reads = reads;
    option.diag.pv_disable_proof_cycle_repair = construction_fails;
    option.diag.pv_disable_fail_safe = construction_fails;
    RootReadOutput output;
    output.stop_after = construction_fails ? 2 : 0;
    SearchWithOneThread(sfen, option, output, output.stop);
    ASSERT_TRUE(output.result_state && output.result_state->pv_quality);
    EXPECT_EQ(output.result_pv.size(), len);
    EXPECT_EQ(output.result_state->pv_quality->origin, origin);
  }
}

/// 止まったままの時計を持ち、`steps` の先頭の `at` で始まる記録を受けるたびに `advance` だけ進めて、次の段へ移る。
/// そこまでの工程が期限まで続いたことになる。
struct ManualClockOutput : CapturingOutput {
  struct Step {
    std::string_view at;
    std::chrono::milliseconds advance;
  };
  std::deque<Step> steps;
  std::atomic_bool* stop{nullptr};  ///< `steps` を終えたら立てる外部 stop
  std::chrono::milliseconds now{0};

  void operator()(const SearchState& state, std::string_view message) override {
    CapturingOutput::operator()(state, message);
    if (!steps.empty() && message.find(steps.front().at) == 0) {
      now += steps.front().advance;
      steps.pop_front();
      if (steps.empty() && stop != nullptr) {
        stop->store(true);
      }
    }
  }

  PeriodicAlarm::Now Clock() const {
    return [this] { return static_cast<std::uint64_t>(now.count()); };
  }
};

// 1 回目の根の読みが期限まで続いても、短い証明の探索は 15 手の証明を 9 手まで縮め、2 回目の読みが最短と決める。
// 手順構築の期限は 2 秒で、1 回目の読みの期限はその半分の 1 秒である。
TEST(KomoringHeights, SearchesShorterProofAfterReadDeadline) {
  using std::chrono_literals::operator""ms;
  EngineOption option = MakeTestOption();
  option.enable_pv_redundant_interposition = true;
  option.enable_root_retsq_line = true;
  option.diag.root_retsq_reads = 1500;
  ManualClockOutput output;
  output.steps = {{"root retsq line: ", 1'000ms}};
  std::atomic_bool stop{false};
  SearchForGoTime("3kl4/1+pl2p+B2/1NL1ps3/1P3PB2/2S6/4L4/9/9/9 b NP2r4g2s2n12p 1", option, output, stop, 4'000ms,
                  output.Clock());
  EXPECT_TRUE(HasMessage(output, "pre pv proof: from=14 to=8 "));
  ASSERT_TRUE(output.result_state && output.result_state->pv_quality);
  EXPECT_EQ(output.result_pv.size(), 9U);
  EXPECT_EQ(output.result_state->pv_quality->exit, "root_retsq_line");
}

// 根の読みが尽き、構築の前に短い証明を探し終えた根では、根の PV の改善を省く。読みを切った根、期限で探索が切れた根、
// 作業枠で構築が切れた根では省かない。期限は、探索の記録を受けたところで時計を進めて過ぎさせる。
TEST(KomoringHeights, SkipsRootImprovementAfterProofSearch) {
  struct Case {
    const char* name;
    bool read;
    std::chrono::milliseconds go_time;
    std::chrono::milliseconds search_time;
    std::optional<std::string> work_limits;
    bool improves;
  };
  using std::chrono_literals::operator""ms;
  EngineOption option = MakeTestOption();
  option.enable_pv_redundant_interposition = true;
  option.diag.root_retsq_reads = 60;
  for (const auto& [name, read, go_time, search_time, work_limits, improves] :
       {Case{"searched", true, 3'600'000ms, 0ms, std::nullopt, false},
        Case{"read off", false, 3'600'000ms, 0ms, std::nullopt, true},
        Case{"search cut by the deadline", true, 3'000ms, 800ms, std::nullopt, true},
        Case{"construction cut by its budget", true, 3'600'000ms, 0ms, "pv_nodes=10000", true}}) {
    SCOPED_TRACE(name);
    option.enable_root_retsq_line = read;
    option.diag.pv_work_limits = work_limits;
    ManualClockOutput output;
    output.steps = {{"pre pv proof: ", search_time}};
    std::atomic_bool stop{false};
    SearchForGoTime("9/5nk2/9/4+B4/3R5/9/9/9/9 b GSrb3g3s3n4l18p 1", option, output, stop, go_time, output.Clock());
    ASSERT_TRUE(output.result_state && output.result_state->pv_quality);
    EXPECT_EQ(output.result_pv.size(), 9U);
    EXPECT_NE(output.result_state->pv_quality->exit, "not_run");
    EXPECT_EQ(HasMessage(output, "pre pv proof: from="), read);
    EXPECT_EQ(HasMessage(output, "root pv improvement start"), improves);
  }
}

// やねうら王 mate9-03#127 の初手の後の玉方の根。証明は 6a7b が 10 手、6a5a が 8 手で、6a7b から構築するが、最長は
// 6a5a の 8 手で、6a7b の手順は 6 手である。
constexpr const char* kLongestReplyIsBuiltSecond =
    "ls1kR4/3r4p/p1pp+B1+P2/4s1p2/1P7/P1P1P1P2/2BP1P1G1/3K3+s1/L3N4 w 3GS3NL5Pl 98";

/// 構築の前の根の読みだけを省く。読むと上の根はすぐに決まり、応手を構築しない。
/// 検証を省くだけでは Fast になるので、fallback も止める。
void SkipRootReadBeforeConstruction(EngineOption& option) {
  option.enable_pv_validation = false;
  option.diag.pv_disable_fail_safe = true;
}

// 最初の応手の構築が期限で切れたら、6 手以内には詰まないと読んで、それを示した応手を残りの時間で構築する。
TEST(KomoringHeights, BuildsLongerReplyAfterDeadlineAtDefenderRoot) {
  using std::chrono_literals::operator""ms;
  EngineOption option = MakeTestOption();
  option.enable_root_retsq_line = true;
  SkipRootReadBeforeConstruction(option);
  ManualClockOutput output;
  output.steps = {{"pv construction stage: name=resolve_mate", 2'000ms}};
  std::atomic_bool stop{false};
  SearchForGoTime(kLongestReplyIsBuiltSecond, option, output, stop, 4'000ms, output.Clock());
  EXPECT_TRUE(HasMessage(output, "constructed the mate sequence starting with 6a7b: 6 plies"));
  EXPECT_TRUE(HasMessage(output, "root floor read: len=6 "));
  ASSERT_TRUE(output.result_state);
  EXPECT_EQ(output.result_state->node_state, NodeState::kProven);
  ASSERT_EQ(output.result_pv.size(), 8U);
  EXPECT_EQ(USI::move(output.result_pv.front()), "6a5a");
}

// 期限で切れなければ、どちらの応手も構築して比べるので、根が詰む手数を確かめ直さない。
TEST(KomoringHeights, ComparesDefenderRepliesWithoutReadingRootBeforeDeadline) {
  using std::chrono_literals::operator""ms;
  EngineOption option = MakeTestOption();
  option.enable_root_retsq_line = true;
  SkipRootReadBeforeConstruction(option);
  ManualClockOutput output;
  std::atomic_bool stop{false};
  SearchForGoTime(kLongestReplyIsBuiltSecond, option, output, stop, 4'000ms, output.Clock());
  EXPECT_TRUE(HasMessage(output, "constructed the mate sequence starting with 6a7b: 6 plies"));
  EXPECT_FALSE(HasMessage(output, "root floor read: "));
  ASSERT_EQ(output.result_pv.size(), 8U);
  EXPECT_EQ(USI::move(output.result_pv.front()), "6a5a");
}

// 構築した手順が最長の応手だと確かめられないまま止まったら、手順を返さず、詰み手数が分からないものとして終える。
TEST(KomoringHeights, DropsDefenderReplyNotConfirmedLongest) {
  using std::chrono_literals::operator""ms;
  struct Case {
    const char* name;
    bool reads_root;
    std::optional<std::uint64_t> max_reads;
    bool second_reply_fails;
    bool stops_externally;
  };
  for (const auto& [name, reads_root, max_reads, second_reply_fails, stops_externally] :
       {Case{"read off", false, std::nullopt, false, false}, Case{"read exhausted", true, 1, false, false},
        Case{"longer reply not built", true, std::nullopt, true, false},
        Case{"external stop", true, std::nullopt, false, true}}) {
    SCOPED_TRACE(name);
    EngineOption option = MakeTestOption();
    option.enable_root_retsq_line = reads_root;
    SkipRootReadBeforeConstruction(option);
    option.diag.root_retsq_reads = max_reads;
    option.diag.pv_disable_proof_cycle_repair = second_reply_fails;
    std::atomic_bool stop{false};
    ManualClockOutput output;
    output.steps = {{"pv construction stage: name=resolve_mate", stops_externally ? 0ms : 2'000ms}};
    if (second_reply_fails) {
      output.steps.push_back({"pv construction start: ", 1'000ms});
    }
    if (stops_externally) {
      output.stop = &stop;
    }
    SearchForGoTime(kLongestReplyIsBuiltSecond, option, output, stop, 4'000ms, output.Clock());
    EXPECT_TRUE(HasMessage(output, "constructed the mate sequence starting with 6a7b: 6 plies"));
    EXPECT_TRUE(output.steps.empty());
    EXPECT_EQ(HasMessage(output, "root floor read: "), reads_root);
    ASSERT_TRUE(output.result_state);
    EXPECT_EQ(output.result_state->node_state, NodeState::kUnknown);
  }
}

// 根の読みの表か手数の下界の表が PV のメモリの予算に入らなくても、残りの手段で詰み手順を返す。
TEST(KomoringHeights, RootReadsFitInPvMemoryBudget) {
  EngineOption option = MakeTestOption();
  option.enable_pv_redundant_interposition = true;
  option.enable_root_retsq_line = true;
  option.diag.root_retsq_reads = 1500;
  for (const std::uint64_t live_bytes :
       {memo_exact::RetSqDfpnTable::kMinBytes - 1, std::uint64_t{tt::LengthBoundTable::kBytes} + 100'000}) {
    SCOPED_TRACE(live_bytes);
    option.diag.pv_work_limits = "live_bytes=" + std::to_string(live_bytes);
    RootReadOutput output;
    SearchWithOneThread("3kl4/1+pl2p+B2/1NL1ps3/1P3PB2/2S6/4L4/9/9/9 b NP2r4g2s2n12p 1", option, output, output.stop);
    ASSERT_TRUE(output.result_state && output.result_state->pv_quality);
    EXPECT_EQ(output.result_pv.size(), 9U);
    EXPECT_EQ(output.reads.size(), 2U);
  }
}

// go の期限があるとき、1 回目の読みは、最初の証明の時点で残る時間の半分で終える。間の短い証明の探索と 2 回目の読みは、
// その後に残る時間の半分を分け合い、残りを構築に渡す。この局面は、期限が無ければ 1 回目の読みが 300 万読みで尽き、間の
// 探索が 700 万 node を超える。1 回目の読みが期限で止まる場合と、上限で尽きる場合を確かめる。どちらでも間の探索は期限で
// 止まり、2 回目の読みは最初に時計を見たところで終わる。
TEST(KomoringHeights, GoDeadlineCutsRootReadsAndProofSearch) {
  constexpr const char* kSfen = "ln4k1l/6s2/+P4g3/4pBpPp/1+r7/2SK4P/1P2P4/2G4+n1/LN6L w 2Prb2g2sn8p 150";
  constexpr std::chrono::milliseconds kGoTime{1000};
  constexpr TimePoint kPvDeadlineMs = 500;
  // 読みは 1024 回ごとに時計を見る。この局面では 1024 回で約 8 ms 進む。
  constexpr TimePoint kReadCheckMs = 20;
  const auto halfway = [](TimePoint start) { return start + (kPvDeadlineMs - start) / 2; };
  EngineOption option = MakeTestOption();
  option.enable_pv_redundant_interposition = true;
  option.hash_mb = 64;
  option.root_is_and_node_if_checked = false;
  option.enable_root_retsq_line = true;
  for (const std::optional<std::uint64_t> limit : {std::optional<std::uint64_t>{}, {20'000}}) {
    SCOPED_TRACE(limit.value_or(0));
    option.diag.root_retsq_reads = limit;
    NodeClock clock{ResetSearchNodes()};
    RootReadOutput output;
    output.stop_after = 2;
    SearchForGoTime(kSfen, option, output, output.stop, kGoTime, [&clock] { return clock.NowMs(); });
    std::vector<std::string> steps;
    std::vector<TimePoint> ends;
    for (std::size_t i = 0; i < output.messages.size(); ++i) {
      for (const char* step : {"root proof: ", "root retsq line: ", "pre pv proof: "}) {
        if (output.messages[i].find(step) == 0) {
          steps.emplace_back(step);
          ends.push_back(output.message_states[i].elapsed_time.value_or(-1));
        }
      }
    }
    ASSERT_EQ(steps,
              (std::vector<std::string>{"root proof: ", "root retsq line: ", "pre pv proof: ", "root retsq line: "}));
    for (const auto& read : output.reads) {
      EXPECT_NE(read.find(" result=exhausted"), std::string::npos) << read;
    }
    if (limit) {
      EXPECT_LT(ends[1], halfway(ends[0]));
    } else {
      EXPECT_GE(ends[1], halfway(ends[0]));
      EXPECT_LT(ends[1], halfway(ends[0]) + kReadCheckMs);
    }
    EXPECT_GE(ends[2], halfway(ends[1]));
    EXPECT_LT(ends[3], ends[2] + kReadCheckMs);
    EXPECT_LT(ends[3], kPvDeadlineMs);
  }
}

// 根の返却則の読みが決まらずに終わると、go mate も再生も、構築の根の読み直しを 25万読みで打ち切り、根の PV の
// 改善を省く。どちらの局面も、読みの上限を下げないと最短が決まり、構築へ進まない。
TEST(KomoringHeights, FinalReplayRepeatsUndecidedMateSearch) {
  EngineOption option = MakeTestOption();
  option.hash_mb = 128;  // TT があふれると、再生の作業量がわずかにずれることがある。
  option.pv_construction_iteration = 4;
  option.enable_pv_length_first = true;
  option.enable_pv_redundant_interposition = true;
  option.enable_root_retsq_line = true;
  {
    // 2 thread では、子の構築が根を読み直さない回がある。
    SCOPED_TRACE("zukou 17, 1 thread");
    option.diag.root_retsq_reads = 500'000;
    CapturingOutput search;
    ExpectReplayRepeats(
        "l2B2+r2/s1s3+L2/k2s1g3/5B3/l+p1s+l4/1N+R2N3/2p6/9/9 b NP3gn15p 1", option,
        [](const char* sfen, const EngineOption& capture_option, CapturingOutput& output, std::atomic_bool& stop) {
          SearchForGoTime(sfen, capture_option, output, stop, std::chrono::hours{1});
        },
        search);
    const auto steps = ConstructionSteps(search.messages);
    EXPECT_TRUE(std::any_of(steps.begin(), steps.end(),
                            [](const std::string& step) { return step.find(" reads=253952") != std::string::npos; }));
    EXPECT_FALSE(HasMessage(search, "root pv improvement start"));
  }
  {
    SCOPED_TRACE("2 threads");
    option.diag.root_retsq_reads = 60;
    CapturingOutput search;
    ExpectReplayRepeats(
        "3kl4/1+pl2p+B2/1NL1ps3/1P3PB2/2S6/4L4/9/9/9 b NP2r4g2s2n12p 1", option,
        [](const char* sfen, const EngineOption& capture_option, CapturingOutput& output, std::atomic_bool& stop) {
          SearchWithTwoThreadsFor(3'600'000, sfen, capture_option, output, stop);
        },
        search);
    EXPECT_FALSE(HasMessage(search, "root pv improvement start"));
  }
}

TEST(KomoringHeights, FinalReplayRepeatsOneThreadMateSearch) {
  EngineOption option = MakeTestOption();
  option.pv_construction_iteration = 4;
  option.enable_pv_redundant_interposition = true;
  {
    // 構築した根の子の結果を TT へ書くと、根の PV の改善の作業量が変わる。
    SCOPED_TRACE("yane mate11-00#9385");
    CapturingOutput search;
    ExpectReplayRepeats("ln1g1k2l/6gs1/p2p+L1np1/1pP2+P3/2sS4p/P4Pn2/L1NP5/bPKS5/r1G3+pP1 b RB5Pg 125", option,
                        SearchWithOneThread, search);
  }
  {
    // 短い証明は、最初の証明と別の根の手から始まる。根の frame には、その手の詰みが無い。
    SCOPED_TRACE("short1000 #841");
    option.pre_pv_proof_factor = 4;
    CapturingOutput search;
    ExpectReplayRepeats("9/9/9/9/5+R3/5B3/6+L1k/8+r/9 b Gb3g4s4n3l18p 1", option, SearchWithOneThread, search);
    EXPECT_TRUE(HasMessage(search, "pre pv proof: from=18 to=12 root_move=G*2g"));
    EXPECT_TRUE(HasMessage(search, "root pv improvement start"));
  }
}

// 再生は `Search` を通らないので、打合を数えるかどうかを自分で決める。
// 決めないと、G*5b を無駄合として除いた 5 手になる。
TEST(KomoringHeights, FinalReplayCountsEveryDropInPlainSetting) {
  EngineOption option = MakeTestOption();
  option.pv_construction_iteration = 4;
  option.enable_pv_redundant_interposition = false;
  CapturingOutput search;
  ExpectReplayRepeats("7n1/7P1/5kl2/3+R4P/5+B3/5PpSr/4l2s1/9/9 b Lb4g2s3nl14p 1", option, SearchWithOneThread, search);
  EXPECT_EQ(search.result_pv.size(), 7U);
}

// 根の返却則の読みが進めた node 数を戻してから、構築の前の状態を保存する。読みの間に進捗を表示していても、保存でき、
// 再生できる。
TEST(KomoringHeights, ReplaysStateCapturedAfterRootReadRollback) {
  EngineOption option = MakeTestOption();
  option.pv_interval_ms = 5;
  option.pv_construction_iteration = 0;
  option.enable_pv_redundant_interposition = true;
  option.enable_root_retsq_line = true;
  // 5 ms の表示が何度か入る読み数。どちらの局面も、もっと読むと最短が決まり、構築へ進まない。
  option.diag.root_retsq_reads = 15'000;
  {
    SCOPED_TRACE("v6 unsound rank 2584, 1 thread");
    CapturingOutput search;
    ExpectReplayRepeats("9/9/9/8R/4+B1+P2/5g+sk1/9/6G2/8L b rb2g3s4n3l17p 1", option, SearchWithOneThread, search);
    EXPECT_TRUE(HasMessage(search, "root retsq line: "));
  }
  {
    SCOPED_TRACE("v6 unsound rank 2584 after 3e3f, 2 threads");
    CapturingOutput search;
    ExpectReplayRepeats(
        "9/9/9/8R/4+B4/5g+Pk1/9/6G2/8L w Srb2g3s4n3l17p 2", option,
        [](const char* sfen, const EngineOption& capture_option, CapturingOutput& output, std::atomic_bool& stop) {
          SearchWithTwoThreadsFor(3'600'000, sfen, capture_option, output, stop);
        },
        search, /*final_continuation=*/false);
    EXPECT_TRUE(HasMessage(search, "root retsq line: "));
  }
}

// Threads=2、PvRedundantInterposition=false の AND 根で、不詰の根に対して詰みを報告しない。
TEST(KomoringHeights, TwoThreadAndRootReportsNoMateWhenDisproven) {
  constexpr const char* kSfen = "9/6G2/5+B2k/7p1/9/9/9/9/8+R w rb3g3s4n4l17p 2";
  constexpr int kRuns = 3;
  EngineOption option = MakeTestOption();
  option.enable_pv_redundant_interposition = false;
  // 不詰を確定する前に詰む子(R*1h など)の手順構築が走り、子によっては数十万 node かかる。
  // 検査するのは根の結果なので、構築の総 node を絞って所要時間を負荷に依らず小さく抑える。
  option.diag.pv_work_limits = "pv_total_nodes=20000";
  for (int run = 0; run < kRuns; ++run) {
    CapturingOutput output;
    std::atomic_bool stop{false};
    SearchWithTwoThreads(kSfen, option, output, stop);
    ASSERT_TRUE(output.result_state.has_value()) << "run=" << run;
    EXPECT_EQ(output.result_state->node_state, NodeState::kDisproven) << "run=" << run;
  }
}

// 最初の証明が 100 手以上なら、根は従来どおり深さ優先で 1 回だけ読み、df-pn では読まない。読みが尽きても、短い証明は
// 探さず、構築の後に手順を改善して、終わりから読み戻す。無双75番(225手)。
TEST(KomoringHeights, LongFirstProofKeepsDepthFirstRootRead) {
  constexpr const char* kSfen = "1pg2p1l1/3gG1n2/6S2/1Sbp5/2p2s2L/1l2P1+p2/LR4+R2/k6P1/2+p+s1G1+p1 b B6P3n3p 1";
  EngineOption option = MakeTestOption();
  option.enable_pv_redundant_interposition = true;
  option.enable_root_retsq_line = true;
  option.diag.root_retsq_reads = 4096;
  option.diag.pv_work_limits = "pv_total_nodes=20000";
  for (const auto& search : {SearchWithOneThread, SearchWithTwoThreads}) {
    RootReadOutput output;
    search(kSfen, option, output, output.stop);
    ASSERT_TRUE(output.result_state.has_value());
    EXPECT_EQ(output.result_state->node_state, NodeState::kProven);
    EXPECT_TRUE(HasMessage(output, " length_bounds=0"));
    ASSERT_EQ(output.reads.size(), 1U);
    EXPECT_NE(output.reads[0].find(" solver=dfs "), std::string::npos) << output.reads[0];
    EXPECT_NE(output.reads[0].find(" result=exhausted"), std::string::npos) << output.reads[0];
    EXPECT_FALSE(HasMessage(output, "pre pv proof: from="));
    EXPECT_TRUE(HasMessage(output, "root pv improvement start"));
    EXPECT_TRUE(HasMessage(output, "pv readback: from="));
  }
}

// 手順構築全体の node 上限は、pv_nodes や反復上限より小さい値でも守られ、既存の打ち切り経路で有効な手順を返す。
// short1000 rank 284 に大きい反復上限を与えても、pv_total_nodes で打ち切って詰み手順を返す。
TEST(KomoringHeights, TotalPvNodeLimitCapsRefinementIterationsAndReturnsValidPv) {
  constexpr const char* kRank284Sfen = "9/9/6R2/9/9/9/9/9/5+RB1k b b4g4s4n4l18p 1";
  constexpr std::uint64_t kTotalLimit = 200000;
  SearchLimitsScope limits_scope;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = 3600000;  // 期限ではなく node 上限で止まることを確かめるため、期限は実質無限にする。
  Position pos;
  StateInfo state_info;
  pos.set(kRank284Sfen, &state_info, Threads[0]);
  EngineOption option = MakeTestOption();
  option.node_limit = std::numeric_limits<std::uint64_t>::max();
  option.enable_pv_validation = true;
  option.enable_pv_redundant_interposition = true;
  option.pv_construction_iteration = 100;
  option.pv_iteration_extend_max = 100;
  option.diag.pv_work_limits = "pv_total_nodes=" + std::to_string(kTotalLimit);
  KomoringHeights engine;
  engine.Init(option);
  CapturingOutput output;
  auto& nodes = ResetSearchNodes();
  std::atomic_bool stop{false};
  NewCountedSearch(engine, pos, output, nodes, stop);
  engine.Search(pos, 0);

  ASSERT_TRUE(output.result_state.has_value());
  ASSERT_EQ(output.result_state->node_state, NodeState::kProven);
  ASSERT_FALSE(output.result_pv.empty());
  Node root{pos, NodeType::kOrNode};
  const MovesFromRoot pv{output.result_pv.begin(), output.result_pv.end()};
  EXPECT_TRUE(ValidatePvSuffix(root, pv, nullptr));
  EXPECT_TRUE(HasMessage(output, "\"pv_total_node_limit_hit\":true"));
  // 証明自体は数万 node で終わり、手順構築の反復も pv_total_nodes で打ち切られる。
  // 既定の pv_nodes(32M) よりはるかに小さい node 数で終了することを node 数で確かめる。
  EXPECT_LT(nodes.load(std::memory_order_relaxed), kTotalLimit * 4);
}

// 通常の go が node 上限に達しても、構築した手順があれば返す。MultiPV=1 は根の PV の改善を始める前に、
// MultiPV=2 は2番目の手の処理中に上限へ達する。詰みを見つける前に止まった場合は結果不明のままである。
TEST(KomoringHeights, ReturnsConstructedMateWhenNormalSearchHitsNodeLimit) {
  struct Case {
    std::uint32_t multi_pv;
    std::uint64_t node_limit;
    bool mate_found;
  };
  for (const Case c : {Case{1, 3000, true}, Case{2, 10000, true}, Case{1, 300, false}, Case{2, 300, false}}) {
    SCOPED_TRACE(testing::Message() << "multi_pv=" << c.multi_pv << " node_limit=" << c.node_limit);
    SearchLimitsScope limits_scope;
    Search::Limits = Search::LimitsType{};
    Position pos;
    StateInfo state_info;
    pos.set("4k4/9/9/9/9/9/9/9/4K4 b RBGSNL 1", &state_info, Threads[0]);
    EngineOption option = MakeTestOption();
    option.multi_pv = c.multi_pv;
    option.node_limit = c.node_limit;
    option.enable_pv_redundant_interposition = true;
    KomoringHeights engine;
    engine.Init(option);
    CapturingOutput output;
    auto& nodes = ResetSearchNodes();
    std::atomic_bool stop{false};
    NewCountedSearch(engine, pos, output, nodes, stop);
    engine.Search(pos, 0);

    EXPECT_GE(nodes.load(std::memory_order_relaxed), c.node_limit);
    EXPECT_FALSE(HasMessage(output, "root pv improvement start"));
    ASSERT_TRUE(output.result_state.has_value());
    if (c.mate_found) {
      EXPECT_EQ(output.result_state->node_state, NodeState::kProven);
      EXPECT_FALSE(output.result_pv.empty());
      Node root{pos, NodeType::kOrNode};
      const MovesFromRoot pv{output.result_pv.begin(), output.result_pv.end()};
      EXPECT_TRUE(ValidatePvSuffix(root, pv, nullptr));
    } else {
      EXPECT_EQ(output.result_state->node_state, NodeState::kUnknown);
      EXPECT_TRUE(output.result_pv.empty());
    }
  }
}

// 通常の go が node 上限以上で不詰の確定に至っても、反証した手を出力せず結果不明(resign)のままにする。
// 停止判定は node 数の確認を間引くので、不詰の確定に使う node 数と同じ上限なら、止まらずに子を選ぶ。
TEST(KomoringHeights, ReportsUnknownWhenNodeLimitedNormalSearchHasNoMate) {
  const auto run = [](std::uint32_t multi_pv, std::uint64_t node_limit, CapturingOutput& output) {
    SearchLimitsScope limits_scope;
    Search::Limits = Search::LimitsType{};
    Position pos;
    StateInfo state_info;
    pos.set("4k4/9/9/9/9/9/9/9/4K4 b G 1", &state_info, Threads[0]);
    EngineOption option = MakeTestOption();
    option.multi_pv = multi_pv;
    option.node_limit = node_limit;
    KomoringHeights engine;
    engine.Init(option);
    auto& nodes = ResetSearchNodes();
    std::atomic_bool stop{false};
    NewCountedSearch(engine, pos, output, nodes, stop);
    engine.Search(pos, 0);
    return nodes.load(std::memory_order_relaxed);
  };
  for (const std::uint32_t multi_pv : {1U, 2U}) {
    SCOPED_TRACE(testing::Message() << "multi_pv=" << multi_pv);
    CapturingOutput unlimited;
    const std::uint64_t node_limit = run(multi_pv, std::numeric_limits<std::uint64_t>::max(), unlimited);
    ASSERT_TRUE(unlimited.result_state.has_value());
    ASSERT_EQ(unlimited.result_state->node_state, NodeState::kDisproven);

    CapturingOutput output;
    EXPECT_GE(run(multi_pv, node_limit, output), node_limit);
    ASSERT_TRUE(output.result_state.has_value());
    EXPECT_EQ(output.result_state->node_state, NodeState::kUnknown);
    EXPECT_TRUE(output.result_pv.empty());
  }
}

}  // namespace komori::search
