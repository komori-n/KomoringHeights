#include <gtest/gtest.h>
#include <usi.h>

#include "komori/search/pv/length_first_poc.hpp"
#include "test_lib.hpp"

namespace komori::search {
namespace {
constexpr const char* kSfen = "8k/6R2/7G1/9/9/9/9/9/9 b R 1";

std::vector<Move> Baseline(Node& n) {
  return {USI::to_move(n.Pos(), "3b3a")};
}
}  // namespace

TEST(PvLengthFirst, SelectsSameLengthWithFewerUnusedPieces) {
  ::TestNode root{kSfen, NodeType::kOrNode};
  const auto baseline = Baseline(*root);
  const auto original_state = root.Pos().state();
  unsigned calls = 0;
  PvLengthFirstProof proof{*root,
                           [&] {
                             ++calls;
                             return true;
                           },
                           kAlwaysFalse};
  const auto receipt = proof.Improve(baseline);
  ASSERT_TRUE(receipt);
  ASSERT_EQ(receipt->Moves().size(), 1U);
  EXPECT_TRUE(is_drop(receipt->Moves()[0]));
  EXPECT_EQ(receipt->Unused(), 0);
  EXPECT_TRUE(receipt->Matches(*root, baseline));
  EXPECT_TRUE(ValidatePvSuffix(*root, receipt->Moves(), nullptr));
  EXPECT_TRUE(IsStrictPvTerminal(*root, receipt->Moves()));
  {
    const auto scope = root->DoMoveScoped(receipt->Moves()[0]);
    EXPECT_EQ(receipt->ChildHand(), root->OrHand());
    EXPECT_EQ(Count(root->OrHand()), receipt->Unused());
    EXPECT_FALSE(receipt->Matches(*root, baseline));
  }
  EXPECT_EQ(root.Pos().state(), original_state);
  EXPECT_TRUE(receipt->Matches(*root, baseline));
  const auto original_board = root->BoardKey();
  for (const char* text : {"3b3c", "1a2a", "3c3b", "2a1a"}) {
    const Move move = USI::to_move(root.Pos(), text);
    ASSERT_TRUE(MoveList<LEGAL_ALL>{root.Pos()}.contains(move)) << text;
    root->DoMove(move);
  }
  EXPECT_EQ(root->BoardKey(), original_board);
  EXPECT_FALSE(receipt->Matches(*root, baseline));
  for (int i = 0; i < 4; ++i) {
    root->UndoMove();
  }
  EXPECT_TRUE(receipt->Matches(*root, baseline));
  ASSERT_GT(calls, 1U);
  unsigned stopped_calls = 0;
  PvLengthFirstProof stopped{*root, [&] { return ++stopped_calls < calls; }, kAlwaysFalse};
  EXPECT_FALSE(stopped.Improve(baseline));
  EXPECT_STREQ(stopped.Reason(), "interrupted");
  EXPECT_EQ(root.Pos().state(), original_state);
}

TEST(PvLengthFirst, KnownDisproofAndBudgetExhaustionDoNotReplaceBaseline) {
  ::TestNode root{kSfen, NodeType::kOrNode};
  const auto baseline = Baseline(*root);
  const auto original_sfen = root.Pos().sfen();
  const auto original_state = root.Pos().state();
  PvLengthFirstProof disproven{*root, kAlwaysTrue, [](const Node& child) { return Count(child.OrHand()) == 0; }};
  EXPECT_FALSE(disproven.Improve(baseline));
  PvLengthFirstProof baseline_disproven{*root, kAlwaysTrue, kAlwaysTrue};
  EXPECT_FALSE(baseline_disproven.Improve(baseline));
  EXPECT_STREQ(baseline_disproven.Detail(), "baseline_no_completed_proof");
  EXPECT_GT(baseline_disproven.DisproofCallbackRejects(), 0U);
  for (unsigned cap : {0U, 1U, 10U, 100U}) {
    unsigned calls = 0;
    PvLengthFirstProof limited{*root, [&] { return calls++ < cap; }, kAlwaysFalse};
    EXPECT_FALSE(limited.Improve(baseline)) << cap;
    EXPECT_EQ(root.Pos().sfen(), original_sfen);
    EXPECT_EQ(root.Pos().state(), original_state);
  }
}

TEST(PvLengthFirst, ShortLineWithoutAllDefensesIsNotACompletedProof) {
  ::TestNode root{"9/9/4+R4/9/6+P2/9/5R3/4S2k1/7B1 b 2Gb2g3s4n4l17p 1", NodeType::kOrNode};
  std::vector<Move> baseline;
  for (const char* text : {"5c2c", "2h1i", "G*1h"}) {
    const Move move = USI::to_move(root.Pos(), text);
    ASSERT_TRUE(MoveList<LEGAL_ALL>{root.Pos()}.contains(move));
    baseline.push_back(move);
    root->DoMove<kSkipRepetitionJudge>(move);
  }
  for (std::size_t i = 0; i < baseline.size(); ++i) {
    root->UndoMove<kSkipRepetitionJudge>();
  }
  const MovesFromRoot line{baseline.begin(), baseline.end()};
  ASSERT_TRUE(ValidatePvSuffix(*root, line, nullptr));
  ASSERT_TRUE(IsStrictPvTerminal(*root, line));
  {
    const auto attack = root->DoMoveScoped(baseline[0]);
    const Move defense = USI::to_move(root.Pos(), "L*2d");
    ASSERT_TRUE(MoveList<LEGAL_ALL>{root.Pos()}.contains(defense));
    const auto defend = root->DoMoveScoped(defense);
    for (const Move move : MoveList<LEGAL_ALL>{root.Pos()}) {
      if (!root.Pos().gives_check(move)) {
        continue;
      }
      const auto reply = root->DoMoveScoped(move);
      EXPECT_FALSE(root.Pos().in_check() && MoveList<LEGAL_ALL>{root.Pos()}.size() == 0);
    }
  }
  unsigned calls = 0;
  PvLengthFirstProof proof{*root, [&] { return calls++ < 100000; }, kAlwaysFalse};
  EXPECT_FALSE(proof.Improve(baseline));
  EXPECT_STREQ(proof.Reason(), "baseline_unverified");
  EXPECT_STREQ(proof.Detail(), "baseline_no_completed_proof");
  EXPECT_GT(proof.DepthCutoffs(), 0U);
}

TEST(PvLengthFirst, HeldShortLineWithLongerDefenseIsNotCertified) {
  ::TestNode root{"9/9/4+R4/9/6+P2/9/5R3/4S2k1/7B1 b 2Gb2g3s4n4l17p 1", NodeType::kOrNode};
  const auto parse = [&](std::initializer_list<const char*> texts) {
    MovesFromRoot result;
    for (const char* text : texts) {
      const Move move = USI::to_move(root.Pos(), text);
      EXPECT_TRUE(MoveList<LEGAL_ALL>{root.Pos()}.contains(move)) << text;
      result.Push(move);
      root->DoMove<kSkipRepetitionJudge>(move);
    }
    for (std::size_t i = 0; i < result.size(); ++i) {
      root->UndoMove<kSkipRepetitionJudge>();
    }
    return result;
  };
  const auto baseline_line = parse({"G*1h", "2h2i", "G*2h", "2i3i", "4g4i"});
  const std::vector<Move> baseline{baseline_line.begin(), baseline_line.end()};
  const auto held = parse({"5c2c", "2h1i", "G*1h"});
  ASSERT_TRUE(ValidatePvSuffix(*root, baseline_line, nullptr));
  ASSERT_TRUE(ValidatePvSuffix(*root, held, nullptr));
  ASSERT_TRUE(IsStrictPvTerminal(*root, held));
  const auto before = root.Pos().sfen();
  const auto history = root->RepetitionSnapshot();
  unsigned calls = 0;
  PvLengthFirstProof proof{*root, [&] { return calls++ < 100000; }, kAlwaysFalse};
  const auto result = proof.Improve(baseline, &held);
  EXPECT_STRNE(proof.Reason(), "completed_held");
  if (result) {
    EXPECT_NE(result->Moves()[0], held[0]);
  }
  EXPECT_EQ(root.Pos().sfen(), before);
  EXPECT_TRUE(root->HasRepetitionSnapshot(history));
}

TEST(PvLengthFirst, ShorterCompletedProofMayLeaveMorePieces) {
  ::TestNode root{"8k/5BR2/7G1/9/9/9/9/9/9 b N 1", NodeType::kOrNode};
  std::vector<Move> baseline;
  for (const char* text : {"3b1b", "1a2a", "N*3c"}) {
    const Move move = USI::to_move(root.Pos(), text);
    ASSERT_TRUE(MoveList<LEGAL_ALL>{root.Pos()}.contains(move));
    baseline.push_back(move);
    root->DoMove<kSkipRepetitionJudge>(move);
  }
  for (std::size_t i = 0; i < baseline.size(); ++i) {
    root->UndoMove<kSkipRepetitionJudge>();
  }
  const MovesFromRoot old{baseline.begin(), baseline.end()};
  ASSERT_TRUE(ValidatePvSuffix(*root, old, nullptr));
  ASSERT_TRUE(IsStrictPvTerminal(*root, old));
  PvLengthFirstProof proof{*root, kAlwaysTrue, kAlwaysFalse};
  const auto receipt = proof.Improve(baseline);
  ASSERT_TRUE(receipt) << proof.Reason();
  EXPECT_EQ(receipt->Moves().size(), 1U);
  EXPECT_EQ(receipt->Unused(), 1);
  EXPECT_FALSE(is_drop(receipt->Moves()[0]));
  EXPECT_TRUE(IsStrictPvTerminal(*root, receipt->Moves()));
  const MovesFromRoot held{USI::to_move(root.Pos(), "3b3a+")};
  unsigned held_calls = 0;
  PvLengthFirstProof held_proof{*root,
                                [&] {
                                  ++held_calls;
                                  return true;
                                },
                                kAlwaysFalse};
  const auto held_receipt = held_proof.Improve(baseline, &held);
  ASSERT_TRUE(held_receipt) << held_proof.Reason();
  EXPECT_STREQ(held_proof.Reason(), "completed_held");
  EXPECT_EQ(held_receipt->Moves().size(), 1U);
  EXPECT_EQ(held_receipt->Unused(), 1);
  unsigned stopped_calls = 0;
  PvLengthFirstProof stopped{*root, [&] { return ++stopped_calls < held_calls; }, kAlwaysFalse};
  EXPECT_FALSE(stopped.Improve(baseline, &held));
  EXPECT_STREQ(stopped.Reason(), "interrupted");
}

TEST(PvLengthFirst, CompletesEveryLegalDefenseBeforeKeepingThreePly) {
  ::TestNode root{"4k4/9/2+P6/9/9/4B4/9/4R4/9 b R 1", NodeType::kOrNode};
  std::vector<Move> baseline;
  for (const char* text : {"5f2c+", "5a4b", "R*4a"}) {
    const Move move = USI::to_move(root.Pos(), text);
    ASSERT_TRUE(MoveList<LEGAL_ALL>{root.Pos()}.contains(move));
    baseline.push_back(move);
    root->DoMove<kSkipRepetitionJudge>(move);
  }
  for (std::size_t i = 0; i < baseline.size(); ++i) {
    root->UndoMove<kSkipRepetitionJudge>();
  }
  Move escape;
  {
    const auto attack = root->DoMoveScoped(baseline[0]);
    const MoveList<LEGAL_ALL> defenses{root.Pos()};
    ASSERT_EQ(defenses.size(), 2U);
    escape = USI::to_move(root.Pos(), "5a6a");
    ASSERT_TRUE(defenses.contains(escape));
    ASSERT_TRUE(defenses.contains(baseline[1]));
  }
  bool saw_baseline_defense = false;
  bool saw_other_defense = false;
  unsigned calls = 0;
  PvLengthFirstProof proof{*root, [&] { return calls++ < 100000; },
                           [&](const Node& n) {
                             const auto& moves = n.MovesFromStart();
                             if (moves.size() == 2 && moves[0] == baseline[0]) {
                               saw_baseline_defense |= moves[1] == baseline[1];
                               saw_other_defense |= moves[1] == escape;
                             }
                             return false;
                           }};
  EXPECT_FALSE(proof.Improve(baseline));
  EXPECT_STREQ(proof.Reason(), "no_improvement");
  EXPECT_TRUE(saw_baseline_defense);
  EXPECT_TRUE(saw_other_defense);
}

TEST(PvLengthFirst, RejectsPriorHistoryFourfoldInHiddenDefense) {
  ::TestNode root{"4k4/9/2+P6/9/9/4B4/9/4R4/9 b R 1", NodeType::kOrNode};
  std::vector<Move> baseline;
  for (const char* text : {"5f2c+", "5a4b", "R*4a"}) {
    const Move move = USI::to_move(root.Pos(), text);
    ASSERT_TRUE(MoveList<LEGAL_ALL>{root.Pos()}.contains(move));
    baseline.push_back(move);
    root->DoMove<kSkipRepetitionJudge>(move);
  }
  for (std::size_t i = 0; i < baseline.size(); ++i) {
    root->UndoMove<kSkipRepetitionJudge>();
  }

  StateInfo repeated;
  {
    const auto attack = root->DoMoveScoped(baseline[0]);
    const Move hidden = USI::to_move(root.Pos(), "5a6a");
    ASSERT_TRUE(MoveList<LEGAL_ALL>{root.Pos()}.contains(hidden));
    const auto defense = root->DoMoveScoped(hidden);
    repeated = *root.Pos().state();
  }
  // 表示線とは異なる防御局面の過去3回を人工的に注入する。
  std::array<StateInfo, 3> history{repeated, repeated, repeated};
  history[0].previous = nullptr;
  history[1].previous = &history[0];
  history[2].previous = &history[1];
  auto* const root_state = root.Pos().state();
  auto* const previous = root_state->previous;
  root_state->previous = &history[2];
  const auto restore = Defer{[&] { root_state->previous = previous; }};
  ASSERT_FALSE(diagnostic::FourfoldReason(root.Pos()));
  ASSERT_TRUE(diagnostic::HistorySafePv(*root, MovesFromRoot{baseline.begin(), baseline.end()}));
  {
    const auto attack = root->DoMoveScoped(baseline[0]);
    const auto defense = root->DoMoveScoped(USI::to_move(root.Pos(), "5a6a"));
    ASSERT_TRUE(diagnostic::FourfoldReason(root.Pos()));
    ASSERT_FALSE(root->RepetitionStartOrInferior());
  }
  unsigned calls = 0;
  PvLengthFirstProof proof{*root, [&] { return calls++ < 100000; }, kAlwaysFalse};
  EXPECT_FALSE(proof.Improve(baseline));
  EXPECT_STREQ(proof.Reason(), "baseline_unverified");
  EXPECT_GT(proof.RepetitionRejects(), 0U);
  EXPECT_EQ(root.Pos().state(), root_state);
}

TEST(PvLengthFirst, PriorHistoryLimitAndStopKeepBaseline) {
  ::TestNode root{kSfen, NodeType::kOrNode};
  const auto baseline = Baseline(*root);
  Position foreign;
  StateInfo foreign_state;
  foreign.set("4k4/9/9/9/9/9/9/9/4K4 w - 1", &foreign_state, nullptr);
  std::vector<StateInfo> history(128, foreign_state);
  history[0].previous = nullptr;
  for (std::size_t i = 1; i < history.size(); ++i) {
    history[i].previous = &history[i - 1];
  }
  auto* const state = root.Pos().state();
  auto* const previous = state->previous;
  const auto restore = Defer{[&] { state->previous = previous; }};
  state->previous = &history[126];
  PvLengthFirstProof allowed{*root, kAlwaysTrue, kAlwaysFalse};
  ASSERT_TRUE(allowed.Improve(baseline));
  unsigned steps = 0;
  PvLengthFirstProof stopped{*root, [&] { return ++steps < 64; }, kAlwaysFalse};
  EXPECT_FALSE(stopped.Improve(baseline));
  EXPECT_STREQ(stopped.Reason(), "interrupted");
  state->previous = &history[127];
  PvLengthFirstProof too_long{*root, kAlwaysTrue, kAlwaysFalse};
  EXPECT_FALSE(too_long.Improve(baseline));
  EXPECT_EQ(root.Pos().state(), state);
}

TEST(PvLengthFirst, EqualLengthDefenseWithMoreUnusedIsNotTreatedAsWorstCase) {
  // 同長の防御で余りが増える応手があっても、証明値は余り最小の応手を採る（以前は余り最大を採っていた）。
  ::TestNode root{"4k4/7B1/2+PG5/5P3/9/4B4/9/4R4/9 b N 1", NodeType::kOrNode};
  std::vector<Move> baseline;
  for (const char* text : {"5f2c+", "5a4b", "N*3d"}) {
    const Move move = USI::to_move(root.Pos(), text);
    ASSERT_TRUE(MoveList<LEGAL_ALL>{root.Pos()}.contains(move));
    baseline.push_back(move);
    root->DoMove<kSkipRepetitionJudge>(move);
  }
  for (std::size_t i = 0; i < baseline.size(); ++i) {
    root->UndoMove<kSkipRepetitionJudge>();
  }
  const MovesFromRoot line{baseline.begin(), baseline.end()};
  ASSERT_TRUE(ValidatePvSuffix(*root, line, nullptr));
  ASSERT_TRUE(IsStrictPvTerminal(*root, line));
  {
    const auto attack = root->DoMoveScoped(baseline[0]);
    const Move defense = USI::to_move(root.Pos(), "5a6a");
    ASSERT_TRUE(MoveList<LEGAL_ALL>{root.Pos()}.contains(defense));
    const auto defend = root->DoMoveScoped(defense);
    for (const Move move : MoveList<LEGAL_ALL>{root.Pos()}) {
      if (!is_drop(move) || !root.Pos().gives_check(move)) {
        continue;
      }
      const auto reply = root->DoMoveScoped(move);
      EXPECT_FALSE(root.Pos().in_check() && MoveList<LEGAL_ALL>{root.Pos()}.size() == 0);
    }
    const Move mate = USI::to_move(root.Pos(), "6c6b");
    ASSERT_TRUE(MoveList<LEGAL_ALL>{root.Pos()}.contains(mate));
    const auto finish = root->DoMoveScoped(mate);
    EXPECT_TRUE(root.Pos().in_check());
    EXPECT_EQ(MoveList<LEGAL_ALL>{root.Pos()}.size(), 0U);
    EXPECT_EQ(Count(root->OrHand()), 1);
  }
  PvLengthFirstProof proof{*root, kAlwaysTrue, kAlwaysFalse};
  const auto receipt = proof.Improve(baseline);
  EXPECT_EQ(proof.BaselineLineUnused(), 0);
  EXPECT_EQ(proof.BaselineProofUnused(), 0);
  if (receipt) {
    EXPECT_LT(receipt->Moves().size(), baseline.size());
    EXPECT_TRUE(IsStrictPvTerminal(*root, receipt->Moves()));
  } else {
    EXPECT_STREQ(proof.Reason(), "no_improvement");
  }
}

TEST(PvLengthFirst, SameLengthRealPositionComparesAgainstDisplayedUnused) {
  ::TestNode root{"k8/3S5/9/1P7/9/1R7/9/9/9 b BNrb4g3s3n4l17p 1", NodeType::kOrNode};
  const auto parse = [&](std::initializer_list<const char*> texts) {
    std::vector<Move> moves;
    for (const char* text : texts) {
      const Move move = USI::to_move(root.Pos(), text);
      EXPECT_TRUE(MoveList<LEGAL_ALL>{root.Pos()}.contains(move)) << text;
      moves.push_back(move);
      root->DoMove<kSkipRepetitionJudge>(move);
    }
    for (std::size_t i = 0; i < moves.size(); ++i) {
      root->UndoMove<kSkipRepetitionJudge>();
    }
    return moves;
  };
  const auto baseline = parse({"B*7c", "9a8a", "7c8b+", "8a8b", "8d8c+", "8b8a", "8c8b"});
  const MovesFromRoot line{baseline.begin(), baseline.end()};
  ASSERT_TRUE(ValidatePvSuffix(*root, line, nullptr));
  ASSERT_TRUE(IsStrictPvTerminal(*root, line));
  unsigned calls = 0;
  PvLengthFirstProof proof{*root, [&] { return calls++ < 1000000; }, kAlwaysFalse};
  const auto receipt = proof.Improve(baseline);
  ASSERT_TRUE(receipt) << proof.Reason() << " " << proof.Detail();
  // 同長のtieは余り最小を選ぶので、基準の完成証明の余りは表示手順の余りと一致する。
  EXPECT_STREQ(proof.Detail(), "none");
  EXPECT_EQ(proof.BaselineLineUnused(), 1);
  EXPECT_EQ(proof.BaselineProofUnused(), 1);
  EXPECT_EQ(receipt->Moves().size(), 7U);
  EXPECT_EQ(receipt->Unused(), 0);
  EXPECT_TRUE(receipt->Matches(*root, baseline));
  EXPECT_TRUE(ValidatePvSuffix(*root, receipt->Moves(), nullptr));
  EXPECT_TRUE(IsStrictPvTerminal(*root, receipt->Moves()));
  unsigned stop_calls = 0;
  PvLengthFirstProof stopped_proof{*root, [&] { return ++stop_calls < calls; }, kAlwaysFalse};
  EXPECT_FALSE(stopped_proof.Improve(baseline));
  EXPECT_STREQ(stopped_proof.Reason(), "interrupted");
  const auto scope = root->DoMoveScoped(receipt->Moves()[0]);
  EXPECT_EQ(receipt->ChildHand(), root->OrHand());
}

TEST(PvLengthFirst, SameRootCompletedProofCanImproveDisplayedUnused) {
  ::TestNode root{"k8/3S5/9/1P7/9/1R7/9/9/9 b BNrb4g3s3n4l17p 1", NodeType::kOrNode};
  std::vector<Move> baseline;
  for (const char* text : {"B*8b", "9a8a", "6b7a+", "8a8b", "8d8c", "8b9a", "8c8b+"}) {
    const Move move = USI::to_move(root.Pos(), text);
    ASSERT_TRUE(MoveList<LEGAL_ALL>{root.Pos()}.contains(move)) << text;
    baseline.push_back(move);
    root->DoMove<kSkipRepetitionJudge>(move);
  }
  for (std::size_t i = 0; i < baseline.size(); ++i) {
    root->UndoMove<kSkipRepetitionJudge>();
  }
  unsigned calls = 0;
  PvLengthFirstProof proof{*root, [&] { return calls++ < 1000000; }, kAlwaysFalse};
  const auto receipt = proof.Improve(baseline);
  ASSERT_TRUE(receipt) << proof.Reason() << " " << proof.Detail();
  EXPECT_STREQ(proof.Reason(), "completed_baseline_move");
  EXPECT_EQ(proof.BaselineLineUnused(), 1);
  EXPECT_EQ(proof.BaselineProofUnused(), 0);
  EXPECT_EQ(receipt->Moves().size(), 7U);
  EXPECT_EQ(receipt->Unused(), 0);
  EXPECT_EQ(receipt->Moves()[0], baseline[0]);
  EXPECT_TRUE(receipt->Matches(*root, baseline));
  EXPECT_TRUE(IsStrictPvTerminal(*root, receipt->Moves()));
}

TEST(PvLengthFirst, SameLengthPrefersFewerUnusedForBothNodeTypes) {
  PvLengthFirstLine unused_one{{MOVE_NONE}, 1};
  PvLengthFirstLine unused_zero{{MOVE_NONE}, 0};
  EXPECT_TRUE(PvLengthFirstBetter(unused_zero, unused_one, NodeType::kOrNode));
  EXPECT_TRUE(PvLengthFirstBetter(unused_zero, unused_one, NodeType::kAndNode));
  EXPECT_FALSE(PvLengthFirstBetter(unused_one, unused_zero, NodeType::kAndNode));
  PvLengthFirstLine longer{{MOVE_NONE, MOVE_NONE, MOVE_NONE}, 0};
  EXPECT_TRUE(PvLengthFirstBetter(unused_one, longer, NodeType::kOrNode));
  EXPECT_TRUE(PvLengthFirstBetter(longer, unused_one, NodeType::kAndNode));
}

TEST(PvLengthFirst, NineBaselineFindsSevenPlyCompletedProof) {
  // 基準手順が9手でも、全物理応手を閉じた7手があれば優先する（基準自体の完成証明は求めない）。
  ::TestNode root{"9/6+R2/9/9/9/7s1/7+P1/9/8k b BSrb4g2s4n4l17p 1", NodeType::kOrNode};
  std::vector<Move> baseline;
  for (const char* text : {"3b3i", "G*2i", "S*2h", "1i1h", "3i2i", "1h2i", "G*3i", "2i1h", "B*2i"}) {
    const Move move = USI::to_move(root.Pos(), text);
    ASSERT_TRUE(MoveList<LEGAL_ALL>{root.Pos()}.contains(move)) << text;
    baseline.push_back(move);
    root->DoMove<kSkipRepetitionJudge>(move);
  }
  for (std::size_t i = 0; i < baseline.size(); ++i) {
    root->UndoMove<kSkipRepetitionJudge>();
  }
  const MovesFromRoot line{baseline.begin(), baseline.end()};
  ASSERT_TRUE(ValidatePvSuffix(*root, line, nullptr));
  ASSERT_TRUE(IsStrictPvTerminal(*root, line));
  std::uint64_t calls = 0;
  PvLengthFirstProof proof{*root, [&] { return calls++ < kPvLengthFirstMaxSteps; }, kAlwaysFalse};
  const auto receipt = proof.Improve(baseline);
  ASSERT_TRUE(receipt) << proof.Reason() << " " << proof.Detail();
  EXPECT_STREQ(proof.Reason(), "completed");
  ASSERT_EQ(receipt->Moves().size(), 7U);
  EXPECT_EQ(receipt->Moves()[0], USI::to_move(root.Pos(), "S*2h"));
  EXPECT_TRUE(receipt->Matches(*root, baseline));
  EXPECT_TRUE(ValidatePvSuffix(*root, receipt->Moves(), nullptr));
  EXPECT_TRUE(IsStrictPvTerminal(*root, receipt->Moves()));
}

TEST(PvLengthFirst, SevenPlyProofPrefersZeroUnusedOverUnusedOne) {
  // 7手の最短手順には余り0と余り1が両方あり、ANDの同長tieで余り最小を選ぶと余り0の手順になる。
  ::TestNode root{"9/2+R6/9/9/9/9/1+R7/5k1+L1/9 b G2b3g4s4n3l18p 1", NodeType::kOrNode};
  std::vector<Move> baseline;
  for (const char* text : {"8g3g", "4h5i", "7b7i", "S*6i", "G*4i", "5i4i", "3g3h", "4i5i", "7i6h"}) {
    const Move move = USI::to_move(root.Pos(), text);
    ASSERT_TRUE(MoveList<LEGAL_ALL>{root.Pos()}.contains(move)) << text;
    baseline.push_back(move);
    root->DoMove<kSkipRepetitionJudge>(move);
  }
  for (std::size_t i = 0; i < baseline.size(); ++i) {
    root->UndoMove<kSkipRepetitionJudge>();
  }
  std::uint64_t calls = 0;
  PvLengthFirstProof proof{*root, [&] { return calls++ < kPvLengthFirstMaxSteps; }, kAlwaysFalse};
  const auto receipt = proof.Improve(baseline);
  ASSERT_TRUE(receipt) << proof.Reason() << " " << proof.Detail();
  ASSERT_EQ(receipt->Moves().size(), 7U);
  EXPECT_EQ(receipt->Unused(), 0);
  EXPECT_TRUE(ValidatePvSuffix(*root, receipt->Moves(), nullptr));
  EXPECT_TRUE(IsStrictPvTerminal(*root, receipt->Moves()));
}

TEST(PvLengthFirst, BaselineLongerThanLimitIsNotImproved) {
  ::TestNode root{kSfen, NodeType::kOrNode};
  const std::vector<Move> baseline(kPvLengthFirstMaxPlies + 2, USI::to_move(root.Pos(), "3b3a"));
  PvLengthFirstProof proof{*root, kAlwaysTrue, kAlwaysFalse};
  EXPECT_FALSE(proof.Improve(baseline));
}
}  // namespace komori::search
