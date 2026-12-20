#include "komori/ui/usi/usi_serializer.hpp"

#include <cstdlib>
#include <optional>

#include <gtest/gtest.h>
#include <types.h>

#include "komori/common/defer.hpp"
#include "komori/search/report/search_state.hpp"
#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/typedefs.hpp"

namespace komori::ui::usi {
using search::MultiPVInfo;
using search::PVInfo;
using search::Score;
using search::ScoreMaker;
using search::SearchState;
using std::string_literals::operator""s;

namespace {
Score MakeProvenScore(const ScoreMaker& maker, std::uint32_t len) {
  return maker.Make(komori::tt::SearchResult::MakeProven(HAND_ZERO, MateLen{len}, 0));
}
}  // namespace

TEST(ToUsiString, Unknown) {
  const ScoreMaker m{komori::ScoreCalculationMethod::kDn, komori::NodeType::kOrNode};
  const Score score = m.Make(komori::tt::SearchResult::MakeUnknown(33, 4));
  EXPECT_EQ(ToUsiString(score), "cp 4");
}

TEST(ToUsiString, Proven) {
  const ScoreMaker m{komori::ScoreCalculationMethod::kDn, komori::NodeType::kOrNode};
  const Score s1 = MakeProvenScore(m, 33);
  EXPECT_EQ(ToUsiString(s1), "mate 33");

  const Score s2 = MakeProvenScore(m, komori::kMaxDepthFromRoot);
  EXPECT_EQ(ToUsiString(s2), "mate 9999");
}

TEST(ToUsiString, Disproven) {
  const ScoreMaker m{komori::ScoreCalculationMethod::kDn, komori::NodeType::kAndNode};
  const Score s1 = MakeProvenScore(m, 33);
  EXPECT_EQ(ToUsiString(s1), "mate -33");

  const Score s2 = MakeProvenScore(m, komori::kMaxDepthFromRoot);
  EXPECT_EQ(ToUsiString(s2), "mate -9999");
}

TEST(UsiSerializer, MessageInfo) {
  std::string output;
  UsiSerializer serializer{[&output](const std::string& s) { output = s; }};

  SearchState state;
  const Move m1 = make_move(SQ_33, SQ_44, B_PAWN);  // 3c4d
  const Move m2 = make_move(SQ_34, SQ_43, W_PAWN);  // 3d4c
  state.best_move = m1;
  state.show_multipv = true;

  MultiPVInfo info;
  info.push_back(PVInfo{4, 33, std::nullopt, {m1, m2}});
  info.push_back(PVInfo{4, std::nullopt, std::nullopt, {m2, m1}});

  serializer(state, info);

  EXPECT_EQ(output,
            "info currmove 3c4d depth 4 seldepth 33 multipv 1 pv 3c4d 3d4c\n"
            "info currmove 3c4d depth 4 multipv 2 pv 3d4c 3c4d");
}

TEST(UsiSerializer, SinglePvAlignsCurrmoveWithPvFirstMove) {
  std::string output;
  UsiSerializer serializer{[&output](const std::string& s) { output = s; }};

  SearchState state;
  const Move m1 = make_move(SQ_33, SQ_44, B_PAWN);  // 3c4d
  const Move m2 = make_move(SQ_34, SQ_43, W_PAWN);  // 3d4c
  state.best_move = m2;
  state.show_multipv = false;

  MultiPVInfo info;
  info.push_back(PVInfo{4, 33, std::nullopt, {m1, m2}});

  serializer(state, info);

  EXPECT_EQ(output, "info currmove 3c4d depth 4 seldepth 33 pv 3c4d 3d4c");
}

TEST(UsiSerializer, MultiPvKeepsCurrmoveFromState) {
  std::string output;
  UsiSerializer serializer{[&output](const std::string& s) { output = s; }};

  SearchState state;
  const Move m1 = make_move(SQ_33, SQ_44, B_PAWN);  // 3c4d
  const Move m2 = make_move(SQ_34, SQ_43, W_PAWN);  // 3d4c
  state.best_move = m2;
  state.show_multipv = true;

  MultiPVInfo info;
  info.push_back(PVInfo{4, 33, std::nullopt, {m1, m2}});

  serializer(state, info);

  EXPECT_EQ(output, "info currmove 3d4c depth 4 seldepth 33 multipv 1 pv 3c4d 3d4c");
}

TEST(UsiSerializer, BestPvDepthModeSharesDepthWithoutMixingScoresOrMoves) {
  std::string output;
  UsiSerializer serializer{[&output](const std::string& s) { output = s; }, MultiPvDepthMode::kBestPv};
  const ScoreMaker maker{komori::ScoreCalculationMethod::kDn, komori::NodeType::kOrNode};
  const Move first = make_move(SQ_33, SQ_44, B_PAWN);
  const Move second = make_move(SQ_34, SQ_43, W_PAWN);
  MultiPVInfo info{PVInfo{4, 33, MakeProvenScore(maker, 3), {first}},
                   PVInfo{9, 99, MakeProvenScore(maker, 7), {second}}};
  SearchState multi_state;
  multi_state.show_multipv = true;
  serializer(multi_state, info);
  EXPECT_EQ(output,
            "info depth 4 seldepth 33 score mate 3 multipv 1 pv 3c4d\n"
            "info depth 4 seldepth 33 score mate 7 multipv 2 pv 3d4c");

  SearchState state;
  state = multi_state;
  info.front().depth.reset();
  info.front().sel_depth.reset();
  serializer(state, info);
  EXPECT_EQ(output.find("seldepth"), std::string::npos);
  EXPECT_EQ(output.find("depth"), std::string::npos);
}

TEST(UsiSerializer, PerPvModeKeepsDifferentDepthsAndBestPvModeKeepsSinglePv) {
  std::string output;
  UsiSerializer serializer{[&output](const std::string& s) { output = s; }, MultiPvDepthMode::kPerPv};
  MultiPVInfo info{PVInfo{4, 33, std::nullopt, {}}, PVInfo{9, 99, std::nullopt, {}}};
  SearchState multi_state;
  multi_state.show_multipv = true;
  serializer(multi_state, info);
  EXPECT_EQ(output, "info depth 4 seldepth 33 multipv 1\ninfo depth 9 seldepth 99 multipv 2");
  UsiSerializer android_serializer{[&output](const std::string& s) { output = s; }, MultiPvDepthMode::kBestPv};
  info.erase(info.begin());
  android_serializer(multi_state, info);
  EXPECT_EQ(output, "info depth 9 seldepth 99 multipv 1");
  android_serializer(SearchState{}, MultiPVInfo{});
  EXPECT_TRUE(output.empty());
}

TEST(UsiSerializer, MultiPvLabelIsOmittedUnlessRequested) {
  std::string output;
  UsiSerializer serializer{[&output](const std::string& s) { output = s; }};
  const Move m1 = make_move(SQ_33, SQ_44, B_PAWN);
  const MultiPVInfo info{PVInfo{4, 33, std::nullopt, {m1}}};

  // MultiPV=1 の go と、MultiPV の設定によらない go mate は show_multipv=false で ` multipv` を出さない。
  serializer(SearchState{}, info);
  EXPECT_EQ(output, "info depth 4 seldepth 33 pv 3c4d");
  EXPECT_EQ(output.find("multipv"), std::string::npos);

  // MultiPV>1 の go は、候補が1本でも従来通り出す。
  SearchState state;
  state.show_multipv = true;
  serializer(state, info);
  EXPECT_EQ(output, "info depth 4 seldepth 33 multipv 1 pv 3c4d");
}

TEST(UsiSerializer, MessageInfoWithEmptyPv) {
  std::string output;
  UsiSerializer serializer{[&output](const std::string& s) { output = s; }};

  SearchState state;
  MultiPVInfo info{PVInfo{4, std::nullopt, std::nullopt, {}}};
  serializer(state, info);
  EXPECT_EQ(output, "info depth 4");

  state.show_multipv = true;
  serializer(state, info);
  EXPECT_EQ(output, "info depth 4 multipv 1");
}

TEST(UsiSerializer, ProvisionalMateBoundsKeepEachMultiPvScore) {
  std::string output;
  UsiSerializer serializer{[&output](const std::string& s) { output = s; }};
  const ScoreMaker attacker{komori::ScoreCalculationMethod::kDn, komori::NodeType::kOrNode};
  const ScoreMaker defender{komori::ScoreCalculationMethod::kDn, komori::NodeType::kAndNode};
  MultiPVInfo info{
      PVInfo{1, 1, MakeProvenScore(attacker, 3), {}, false},
      PVInfo{1, 1, MakeProvenScore(attacker, 7), {}, true},
      PVInfo{1, 1, MakeProvenScore(defender, 9), {}, true},
  };
  SearchState multi_state;
  multi_state.show_multipv = true;
  serializer(multi_state, info);
  EXPECT_EQ(output,
            "info depth 1 seldepth 1 score mate 3 multipv 1\n"
            "info depth 1 seldepth 1 score mate 7 lowerbound multipv 2\n"
            "info depth 1 seldepth 1 score mate -9 upperbound multipv 3");
  info[1].score = attacker.Make(komori::tt::SearchResult::MakeUnknown(33, 4));
  serializer(multi_state, info);
  EXPECT_NE(output.find("score cp 4 multipv 2"), std::string::npos);
}

TEST(UsiSerializer, MessageOutput) {
  const ScoreMaker m{komori::ScoreCalculationMethod::kDn, komori::NodeType::kOrNode};
  std::string output;
  UsiSerializer serializer{[&output](const std::string& s) { output = s; }};

  SearchState state;
  state.score = MakeProvenScore(m, 33);
  state.best_move = make_move(SQ_33, SQ_44, B_PAWN);
  state.nps = 334;
  state.nodes = 334334;
  state.hashfull = 0.334;
  state.elapsed_time = 334334334;

  serializer(state, "Test");

  EXPECT_EQ(output,
            "info currmove 3c4d nps 334 nodes 334334 hashfull 334 time 334334334"
            " score mate 33 string Test");
}

TEST(UsiSerializer, MessageKeepsProvisionalScoreBounds) {
  std::string output;
  UsiSerializer serializer{[&output](const std::string& s) { output = s; }};
  SearchState state;
  state.score_is_bound = true;
  for (const auto& [root_type, expected] : {
           std::pair{NodeType::kOrNode, "score mate 7 lowerbound"},
           std::pair{NodeType::kAndNode, "score mate -7 upperbound"},
       }) {
    const ScoreMaker maker{komori::ScoreCalculationMethod::kDn, root_type};
    state.score = MakeProvenScore(maker, 7);
    serializer(state, "progress");
    EXPECT_EQ(output, "info "s + expected + " string progress");
    serializer(state, MultiPVInfo{PVInfo{}});
    EXPECT_EQ(output, root_type == NodeType::kOrNode ? "info score mate 7" : "info score mate -7");
    PVInfo suppressed{4, 7, MakeProvenScore(maker, 7), {make_move(SQ_33, SQ_44, B_PAWN)}};
    suppressed.suppress_score = true;
    state.nodes = 42;
    state.elapsed_time = 5;
    serializer(state, MultiPVInfo{suppressed});
    EXPECT_EQ(output, "info nodes 42 time 5 depth 4 seldepth 7 pv 3c4d");
    state.nodes.reset();
    state.elapsed_time.reset();
    state.node_state = NodeState::kProven;
    MovesFromRoot pv;
    pv.Push(make_move(SQ_33, SQ_44, B_PAWN));
    serializer.OutputResult(state, ToView(pv));
    EXPECT_EQ(output, "info "s + expected + " pv 3c4d");
    state.score_is_bound = false;
    serializer(state, "progress");
    EXPECT_EQ(output.find("bound"), std::string::npos);
    serializer.OutputResult(state, ToView(pv));
    EXPECT_EQ(output, root_type == NodeType::kOrNode ? "info score mate 7 pv 3c4d" : "info score mate -7 pv 3c4d");
    state.score_is_bound = true;
    state.score = maker.Make(komori::tt::SearchResult::MakeUnknown(33, 4));
    serializer(state, "progress");
    EXPECT_EQ(output.find("bound"), std::string::npos);
    state.score.reset();
    serializer(state, "progress");
    EXPECT_EQ(output, "info string progress");
    serializer.OutputResult(state, ToView(pv));
    EXPECT_EQ(output, "info pv 3c4d");
  }
}

TEST(UsiSerializer, OutputResultCheckmate) {
  std::vector<std::string> output;
  UsiSerializer serializer{[&output](const std::string& s) { output.push_back(s); }};

  serializer.SetMateSearch(true);
  search::SearchState s1{};
  s1.node_state = NodeState::kUnknown;
  serializer.OutputResult(s1, {});
  EXPECT_EQ(output, (std::vector<std::string>{"checkmate timeout"}));
  output.clear();

  search::SearchState s2{};
  s2.node_state = NodeState::kDisproven;
  serializer.OutputResult(s2, {});
  EXPECT_EQ(output, (std::vector<std::string>{"checkmate nomate"}));
  output.clear();

  const Move mv = make_move(SQ_33, SQ_44, B_PAWN);
  MovesFromRoot pv{mv};
  search::SearchState s3{};
  s3.node_state = NodeState::kProven;
  serializer.OutputResult(s3, {});
  EXPECT_EQ(output, (std::vector<std::string>{"info string mate 0 moves", "checkmate"}));
  output.clear();

  serializer.OutputResult(s3, ToView(pv));
  EXPECT_EQ(output, (std::vector<std::string>{"info score mate 1 pv 3c4d", "checkmate 3c4d"}));
  output.clear();
  MovesFromRoot pv2{mv, mv};
  serializer.OutputResult(s3, ToView(pv2));
  EXPECT_EQ(output, (std::vector<std::string>{"info score mate -2 pv 3c4d 3c4d", "checkmate 3c4d 3c4d"}));
}

TEST(UsiSerializer, ProvenWithoutCompletePvDoesNotAdvertiseMateLine) {
  std::vector<std::string> output;
  UsiSerializer serializer{[&output](const std::string& s) { output.push_back(s); }};
  serializer.SetMateSearch(true);
  SearchState state{};
  state.node_state = NodeState::kProven;
  state.nodes = 9;
  state.final_pv_status = search::FinalPvStatus::kDisabled;
  const MovesFromRoot pv{make_move(SQ_33, SQ_44, B_PAWN)};
  // PvMode=Off: 証明済みの初手だけを返し、詰み手数（score mate）は出さない。
  serializer.OutputResult(state, ToView(pv));
  EXPECT_EQ(output, (std::vector<std::string>{"info nodes 9 string kh_mate_proof status=proven pv=root_only root=3c4d",
                                              "checkmate 3c4d"}));
  output.clear();
  serializer.OutputResult(state, {});
  EXPECT_EQ(output,
            (std::vector<std::string>{"info nodes 9 string kh_mate_proof status=proven pv=unavailable reason=disabled",
                                      "checkmate notimplemented"}));
  output.clear();
  state.final_pv_status = search::FinalPvStatus::kIncomplete;
  serializer.OutputResult(state, ToView(pv));
  EXPECT_EQ(output, (std::vector<std::string>{
                        "info nodes 9 string kh_mate_proof status=proven pv=unavailable reason=incomplete root=3c4d",
                        "checkmate timeout"}));
  output.clear();
  state.node_state = NodeState::kUnknown;
  serializer.OutputResult(state, ToView(pv));
  EXPECT_EQ(output, (std::vector<std::string>{"checkmate timeout"}));
}

TEST(UsiSerializer, OutputResultPvQualityLine) {
  std::vector<std::string> output;
  UsiSerializer serializer{[&output](const std::string& s) { output.push_back(s); }};
  const MovesFromRoot pv{make_move(SQ_33, SQ_44, B_PAWN)};
  SearchState state{};
  state.node_state = NodeState::kProven;
  search::PvQualityInfo quality;
  quality.exit = "iteration_limit";
  quality.repair_budget_hit = "nodes";
  quality.unused = 2;
  quality.terminal = "strict";
  quality.origin = "fallback";
  quality.session_exits = {"iteration_limit", "repeated_frontier"};
  quality.rolled_back_nodes = 7;
  state.pv_quality = quality;

  // 詰将棋探索では、quality行は mate 行と checkmate 行の前に1行だけ出る。
  serializer.SetMateSearch(true);
  serializer.OutputResult(state, ToView(pv));
  EXPECT_EQ(output, (std::vector<std::string>{"info string kh_pv_quality exit=iteration_limit origin=fallback "
                                              "repair_budget_hit=nodes "
                                              "unused=2 terminal=strict rolled_back=7 "
                                              "session_exits=iteration_limit,repeated_frontier stopped=none",
                                              "info score mate 1 pv 3c4d", "checkmate 3c4d"}));
  output.clear();

  // 通常探索でも同じ形式で、bestmove の前に出る。
  serializer.SetMateSearch(false);
  serializer.OutputResult(state, ToView(pv));
  EXPECT_EQ(output, (std::vector<std::string>{"info string kh_pv_quality exit=iteration_limit origin=fallback "
                                              "repair_budget_hit=nodes "
                                              "unused=2 terminal=strict rolled_back=7 "
                                              "session_exits=iteration_limit,repeated_frontier stopped=none",
                                              "info pv 3c4d"}));
  output.clear();

  // 駒余り数を検証できないときは unknown、PVが不完全なときも kh_mate_proof と併せて出る。
  serializer.SetMateSearch(true);
  state.final_pv_status = search::FinalPvStatus::kIncomplete;
  state.nodes = 9;
  state.pv_quality->exit = "stop";
  state.pv_quality->stopped = "search";
  state.pv_quality->repair_budget_hit = "none";
  state.pv_quality->unused = std::nullopt;
  state.pv_quality->terminal = "invalid";
  state.pv_quality->origin = "none";
  state.pv_quality->session_exits.clear();
  state.pv_quality->rolled_back_nodes = 0;
  serializer.OutputResult(state, ToView(pv));
  EXPECT_EQ(
      output,
      (std::vector<std::string>{
          "info string kh_pv_quality exit=stop origin=none repair_budget_hit=none unused=unknown terminal=invalid "
          "rolled_back=0 "
          "session_exits=none stopped=search",
          "info nodes 9 string kh_mate_proof status=proven pv=unavailable reason=incomplete root=3c4d",
          "checkmate timeout"}));
  output.clear();

  // 情報がなければ行を増やさない。
  state.pv_quality.reset();
  serializer.OutputResult(state, ToView(pv));
  EXPECT_EQ(output, (std::vector<std::string>{
                        "info nodes 9 string kh_mate_proof status=proven pv=unavailable reason=incomplete root=3c4d",
                        "checkmate timeout"}));
}

TEST(UsiSerializer, OutputResultBestMove) {
  std::string output;
  UsiSerializer serializer{[&output](const std::string& s) { output = s; }};

  serializer.SetMateSearch(false);
  search::SearchState s4{};
  s4.node_state = NodeState::kUnknown;
  serializer.OutputResult(s4, {});
  EXPECT_EQ(output, "");
  serializer.OnSearchEnd();
  EXPECT_EQ(output, "bestmove resign");

  output = "";
  const Move mv = make_move(SQ_33, SQ_44, B_PAWN);
  MovesFromRoot pv{mv};
  search::SearchState s5{};
  s5.node_state = NodeState::kProven;
  serializer.OutputResult(s5, ToView(pv));
  EXPECT_EQ(output, "info pv 3c4d");
  serializer.OnSearchEnd();
  EXPECT_EQ(output, "bestmove 3c4d");

  output = "";
  MovesFromRoot even_pv{mv, mv};
  s5.score = MakeProvenScore(search::ScoreMaker{ScoreCalculationMethod::kPonanza, NodeType::kAndNode}, 2);
  serializer.OutputResult(s5, ToView(even_pv));
  EXPECT_EQ(output, "info score mate -2 pv 3c4d 3c4d");
  output = "";
  serializer.OutputResult(s4, ToView(pv));
  EXPECT_EQ(output, "");
  serializer.OnSearchEnd();
  EXPECT_EQ(output, "bestmove 3c4d");
}

TEST(UsiSerializer, NormalGoOmitsPvWhenFinalVerificationFails) {
  std::vector<std::string> output;
  UsiSerializer serializer{[&output](const std::string& s) { output.push_back(s); }};
  const MovesFromRoot pv{make_move(SQ_33, SQ_44, B_PAWN), make_move(SQ_33, SQ_44, B_PAWN)};
  SearchState state{};
  state.node_state = NodeState::kProven;
  search::PvQualityInfo quality;
  quality.terminal = "invalid";
  state.pv_quality = quality;
  serializer.SetMateSearch(false);
  serializer.OutputResult(state, ToView(pv));
  ASSERT_EQ(output.size(), 1U);
  EXPECT_EQ(output[0].rfind("info string kh_pv_quality", 0), 0U);
  serializer.OnSearchEnd();
  ASSERT_EQ(output.size(), 2U);
  EXPECT_EQ(output[1], "bestmove 3c4d");

  output.clear();
  state.pv_quality->terminal = "strict";
  serializer.OutputResult(state, ToView(pv));
  ASSERT_EQ(output.size(), 2U);
  EXPECT_EQ(output[1], "info pv 3c4d 3c4d");
  serializer.OnSearchEnd();
  EXPECT_EQ(output.back(), "bestmove 3c4d");
}
}  // namespace komori::ui::usi

namespace komori::ui::usi {
// 出力するかどうかは SearchInfoReporter が決める。serializer は受け取ったメッセージをそのまま出す。
TEST(UsiSerializer, MessagePassesThroughUnfiltered) {
  std::string output;
  UsiSerializer serializer{[&output](const std::string& s) { output = s; }};
  for (const auto* message :
       {"pv construction start: expected_child=5", "pv gc: used_before=1", "unclassified notice"}) {
    output.clear();
    serializer(SearchState{}, message);
    EXPECT_EQ(output, std::string{"info string "} + message);
  }
  serializer(SearchState{}, "");
  EXPECT_EQ(output, "info");
}
}  // namespace komori::ui::usi
