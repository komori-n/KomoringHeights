#include <algorithm>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <usi.h>

#include "komori/diagnostic/fixture_history.hpp"
#include "komori/search/core/search_core.hpp"
#include "komori/search/engine/final_pv_validation.hpp"
#include "komori/search/pv/certificate/selection_compare.hpp"
#include "komori/search/pv/rule/validation.hpp"
#include "search/pv_completed_state_test_helper.hpp"
#include "test_lib.hpp"

namespace komori::search {
namespace {
MovesFromRoot ParseValidatedMoves(Node& node, const std::string& text) {
  MovesFromRoot moves;
  std::istringstream input{text};
  std::string token;
  while (input >> token) {
    const Move move = USI::to_move(node.Pos(), token);
    EXPECT_TRUE(MoveList<LEGAL_ALL>{node.Pos()}.contains(move)) << token;
    moves.Push(move);
    node.DoMove<kSkipRepetitionJudge>(move);
  }
  for (std::size_t i = 0; i < moves.size(); ++i) {
    node.UndoMove<kSkipRepetitionJudge>();
  }
  return moves;
}
MateResolution TestWitness(Node& n, const MovesFromRoot& moves) {
  NodeValue update;
  update.len = MateLen{static_cast<std::uint32_t>(moves.size())};
  const PvWitnessContext context{n.BoardKey(), n.GetPathKey(), n.OrHand(), n.AndHand(), n.GetDepth(), n.GetNodeType()};
  const auto packed = PvCompletedUpdate::TryPack(update);
  EXPECT_TRUE(packed);
  if (!packed) {
    return MateResolution{update, nullptr, false};
  }
  PvNodePtr<const PvWitnessNode> witness;
  for (std::size_t i = moves.size(); i > 0; --i) {
    witness = std::make_shared<PvWitnessNode>(
        PvWitnessNode{*PvCompletedState::TryPack(context, update, moves[i - 1]), witness, nullptr});
  }
  return MateResolution{update, witness, true};
}
}  // namespace

TEST(PvValidation, FinalVerifierDistinguishesCertifiedStrictInvalidAndStopped) {
  using diagnostic::FinalPvTerminal;
  const std::string sfen = "9/5+B3/1S7/p8/k8/9/2G6/9/9 b 2Rb3g3s4n4l17p 1";
  ::TestNode n{sfen, NodeType::kOrNode};
  const auto certified = ParseValidatedMoves(*n, "R*8e 9e8e R*8f 8e9e 4b5a");
  const auto strict = ParseValidatedMoves(*n, "7g8f 9e8d R*8e 8d7c R*7d 7c6b 7d7b+");
  const auto incomplete = ParseValidatedMoves(*n, "R*8e 9e8e R*8f");
  auto* state = n.Pos().state();
  const auto path = n->GetPathKey();
  const auto verify = [&](const MovesFromRoot& moves, bool allow, const std::function<bool()>& consume) {
    return diagnostic::VerifyFinalPv(*n, moves, allow, consume, nullptr);
  };
  EXPECT_EQ(verify(certified, true, kAlwaysTrue), FinalPvTerminal::kDescendingLongEffect);
  EXPECT_EQ(verify(certified, false, kAlwaysTrue), FinalPvTerminal::kInvalid);
  EXPECT_EQ(verify(strict, false, kAlwaysTrue), FinalPvTerminal::kStrict);
  EXPECT_EQ(verify(strict, true, kAlwaysTrue), FinalPvTerminal::kStrict);
  EXPECT_EQ(verify(incomplete, true, kAlwaysTrue), FinalPvTerminal::kInvalid);
  EXPECT_EQ(verify(MovesFromRoot{MOVE_NONE}, true, kAlwaysTrue), FinalPvTerminal::kInvalid);
  unsigned total = 0;
  ASSERT_EQ(verify(certified, true,
                   [&] {
                     ++total;
                     return true;
                   }),
            FinalPvTerminal::kDescendingLongEffect);
  for (unsigned cap : {0U, 1U, total / 2, total - 1}) {
    unsigned used = 0;
    EXPECT_EQ(verify(certified, true, [&] { return used++ < cap; }), FinalPvTerminal::kInvalid);
  }
  unsigned calls = 0;
  EXPECT_EQ(verify(certified, true, [&] { return calls++ != 4; }), FinalPvTerminal::kInvalid);
  EXPECT_EQ(n.Pos().sfen(), sfen);
  EXPECT_EQ(n.Pos().state(), state);
  EXPECT_EQ(n->GetPathKey(), path);
}

// 打合を全て数える区間では、打合だけが残る局面を終端と認めない。
TEST(PvValidation, FinalVerifierAcceptsOnlyRealMateWhenDropsCount) {
  using diagnostic::FinalPvTerminal;
  struct Case {
    const char* sfen;
    const char* line;
    FinalPvTerminal terminal;
  };
  constexpr const char* kDescending = "9/5+B3/1S7/p8/k8/9/2G6/9/9 b 2Rb3g3s4n4l17p 1";
  for (const Case& c : {
           Case{kDescending, "7g8f 9e8d R*8e 8d7c R*7d 7c6b 7d7b+", FinalPvTerminal::kStrict},
           Case{kDescending, "R*8e 9e8e R*8f 8e9e 4b5a", FinalPvTerminal::kDescendingLongEffect},
           Case{"9/9/9/2+R6/5S3/5k1+P1/5B2R/9/9 b b4g3s4n4l17p 1",
                "2f3f 4f5g 4g6i 5g4h 7d7h 4h3i 1g3g 3i2i 7h3h 2i1i 3g1g", FinalPvTerminal::kImmediate},
           Case{"l5k1l/4B4/r3n+B3/ppsg1G1p1/4P4/4sP3/PPN1g1p2/2G4Rp/L1K5L b N6P2sn3p 145", "N*2c 3a2b 4d3c 2b1b 2h1h",
                FinalPvTerminal::kActualCaptureTree},
       }) {
    SCOPED_TRACE(c.line);
    ::TestNode n{c.sfen, NodeType::kOrNode};
    const auto pv = ParseValidatedMoves(*n, c.line);
    const auto verify = [&] { return diagnostic::VerifyFinalPv(*n, pv, true, kAlwaysTrue, nullptr); };
    EXPECT_EQ(verify(), c.terminal);
    const detail::CountDropsScope count_drops_scope{true};
    EXPECT_EQ(verify(), c.terminal == FinalPvTerminal::kStrict ? c.terminal : FinalPvTerminal::kInvalid);
  }
}

// 返却則は移動合を無駄合にしない。応手が移動合だけでも、無駄合の打合が混ざっても、移動合を取るまで手順は終わらない。
// 後の4局面は取り返しても詰まない。5b へ寄る4駒はほかの3駒が 5b を守り、3d3e を 5e3e と取ると飛車が角の利きを塞ぎ、
// 3e3f を取る王手駒は角に pin され、P*6a を竜で取ると玉が取り返せる。
TEST(PvValidation, FinalVerifierRejectsMoveInterpositionTerminal) {
  using diagnostic::FinalPvTerminal;
  struct Case {
    const char* sfen;
    NodeType node_type;
    const char* line;
  };
  const auto verify = [](const Case& c) {
    ::TestNode n{c.sfen, c.node_type};
    const auto pv = ParseValidatedMoves(*n, c.line);
    EXPECT_TRUE(ValidatePvSuffix(*n, pv, nullptr));
    return diagnostic::VerifyFinalPv(*n, pv, true, kAlwaysTrue, nullptr);
  };
  constexpr const char* kOnlyMove = "7l1/7lk/7l1/7r1/nn5N1/sss4R1/nlg6/bgg5p/bgs6 b 17p 1";
  constexpr const char* kMixed = "ln3S1+Rl/1rgk1b3/6n2/p2Sppp1p/8b/P1p1P1P2/1+p1S1P2P/2G1G1S2/LN1K3NL b GP5p 75";
  for (const Case& c : {
           Case{kOnlyMove, NodeType::kOrNode, "2f1f"},
           Case{kMixed, NodeType::kOrNode, "G*5b 6b7a 4a3b"},
           Case{"3sks3/3g1g3/9/9/9/9/9/8R/K8 b - 1", NodeType::kOrNode, "1h5h"},
           Case{"9/9/8G/4R1p2/8k/9/4B2PP/9/9 b - 1", NodeType::kOrNode, "5d5e"},
           Case{"3B5/4r4/9/7GG/6p2/4R3k/9/7GG/4K4 w - 1", NodeType::kAndNode, ""},
           Case{"lnk2S1+Rl/1rg2b3/3P2n2/p2Sppp1p/8b/P1p1P1P2/1+p1S1P2P/2G1G1S2/LN1K3NL b P5p 1", NodeType::kOrNode,
                "4a3b"},
       }) {
    SCOPED_TRACE(c.sfen);
    EXPECT_EQ(verify(c), FinalPvTerminal::kInvalid);
  }
  EXPECT_EQ(verify({kOnlyMove, NodeType::kOrNode, "2f1f 2d1d 1f1d"}), FinalPvTerminal::kStrict);
  EXPECT_EQ(verify({kMixed, NodeType::kOrNode, "G*5b 6b7a 4a3b 4b3a 2a3a"}), FinalPvTerminal::kImmediate);
}

// short1000 #267 の 11 手 PV(メモ定義の最短)。終端に残る 1h の打合は飛車か竜で取れば詰む無駄合なので、
// strict終端でなく即時捕獲の認証で通る。
TEST(PvValidation, Short1000No267EndsWithOnlyRedundantInterpositionsAt1h) {
  using diagnostic::FinalPvTerminal;
  ::TestNode n{"9/9/9/2+R6/5S3/5k1+P1/5B2R/9/9 b b4g3s4n4l17p 1", NodeType::kOrNode};
  const auto pv = ParseValidatedMoves(*n, "2f3f 4f5g 4g6i 5g4h 7d7h 4h3i 1g3g 3i2i 7h3h 2i1i 3g1g");
  ASSERT_TRUE(ValidatePvSuffix(*n, pv, nullptr));
  EXPECT_FALSE(IsStrictPvTerminal(*n, pv));
  EXPECT_TRUE(HasImmediateCaptureMateTerminal(*n, pv, kAlwaysTrue));
  EXPECT_EQ(diagnostic::VerifyFinalPv(*n, pv, true, kAlwaysTrue, nullptr), FinalPvTerminal::kImmediate);

  const auto scope = RollForwardScoped(*n, Span<const Move>{&pv[0], pv.size()});
  const MoveList<LEGAL_ALL> evasions{n.Pos()};
  EXPECT_EQ(evasions.size(), 5U);  // 歩香銀金角の打ち。桂は行き所がなく、飛車は手駒にない。
  for (const Move evasion : evasions) {
    EXPECT_TRUE(is_drop(evasion));
    EXPECT_EQ(to_sq(evasion), SQ_18);
  }
  // 合駒を取った後、玉方は手駒の残りを使えない。取る駒が飛車でも竜でも詰む。
  for (const char* line : {"P*1h 1g1h", "P*1h 3h1h", "G*1h 1g1h", "G*1h 3h1h"}) {
    const auto extended = ParseValidatedMoves(*n, line);
    const auto extended_scope = RollForwardScoped(*n, Span<const Move>{&extended[0], extended.size()});
    EXPECT_TRUE(n.Pos().is_mated()) << line;
  }
}

TEST(PvValidation, FinalVerifierUsesExistingHistoryForCertification) {
  using diagnostic::FinalPvTerminal;
  const std::string sfen = "6pk1/6l1P/8+P/9/9/9/9/9/7R1 w r2b4g4s4n3l15p 1";
  ::TestNode n{sfen, NodeType::kAndNode};
  ASSERT_EQ(diagnostic::VerifyFinalPv(*n, {}, true, kAlwaysTrue, nullptr), FinalPvTerminal::kDescendingLongEffect);
  Position past;
  StateInfo past_state;
  past.set("6pk1/6l1P/8+P/9/9/9/9/7R1/9 w r2b4g4s4n3l15p 1", &past_state, nullptr);
  auto* previous = n.Pos().state()->previous;
  n.Pos().state()->previous = &past_state;
  // 形の判定だけを見る。返却則の問いは終端の局面の値を読み、履歴は前提の検査が受け持つ。
  diagnostic::FinalPvOptions shape_only;
  shape_only.return_rule_reads = 1;
  EXPECT_EQ(diagnostic::VerifyFinalPv(*n, {}, true, kAlwaysTrue, nullptr, shape_only), FinalPvTerminal::kInvalid);
  EXPECT_EQ(n.Pos().state()->previous, &past_state);
  n.Pos().state()->previous = previous;
}

TEST(PvValidation, CaptureTerminalsCheckFourfoldInHiddenDefense) {
  using diagnostic::FinalPvTerminal;
  for (int cycles = 0; cycles <= 2; ++cycles) {
    ::TestNode n{"5+R1pk/7P1/6S2/6Br1/9/9/2K6/9/r8 b - 1", NodeType::kOrNode};
    const auto play = [&](const char* text) {
      const auto move = USI::to_move(n.Pos(), text);
      ASSERT_TRUE(MoveList<LEGAL_ALL>{n.Pos()}.contains(move)) << text;
      n->DoMove<kSkipRepetitionJudge>(move);
      ASSERT_FALSE(diagnostic::FourfoldReason(n.Pos()));
    };
    for (int i = 0; i < cycles; ++i) {
      for (const auto* move : {"4a4b", "2d2e", "4b4a", "2e2d"}) {
        play(move);
      }
    }
    for (const auto* move : {"2b2a+", "2d2a", "4a4b", "2a2d", "P*2b", "9i8i", "4b4c", "8i9i"}) {
      play(move);
    }

    Node root{n.Pos(), NodeType::kOrNode};
    const auto line = ParseValidatedMoves(root, "4c4a");
    const auto before = root.Pos().sfen();
    const auto* state = root.Pos().state();
    const auto path = root.GetPathKey();
    const auto history_safe = [&] { return !diagnostic::FourfoldReason(root.Pos()); };
    {
      const auto attack = root.DoMoveScoped(line[0]);
      const auto defense = USI::to_move(root.Pos(), "P*2a");
      ASSERT_TRUE(MoveList<LEGAL_ALL>{root.Pos()}.contains(defense));
      const auto block = root.DoMoveScoped(defense);
      EXPECT_EQ(diagnostic::FourfoldReason(root.Pos()) != nullptr, cycles == 2);
    }
    EXPECT_EQ(diagnostic::VerifyFinalPv(root, line, true, kAlwaysTrue, nullptr), FinalPvTerminal::kImmediate);
    EXPECT_EQ(diagnostic::VerifyFinalPv(root, line, true, history_safe, nullptr),
              cycles == 2 ? FinalPvTerminal::kInvalid : FinalPvTerminal::kImmediate);
    EXPECT_EQ(HasActualCaptureTreeTerminal(root, line, history_safe), cycles != 2);
    if (cycles == 1) {
      unsigned total = 0;
      ASSERT_TRUE(HasActualCaptureTreeTerminal(root, line, [&] {
        ++total;
        return history_safe();
      }));
      for (const unsigned cap : {0U, 1U, total / 2, total - 1}) {
        unsigned used = 0;
        PvCaptureTerminalStatus status;
        EXPECT_FALSE(HasActualCaptureTreeTerminal(root, line, [&] { return used++ < cap && history_safe(); }, &status));
        EXPECT_EQ(status.kind, PvCaptureTerminalKind::kNone);
        EXPECT_EQ(root.Pos().state(), state);
        EXPECT_EQ(root.GetPathKey(), path);
      }
    }
    EXPECT_EQ(root.Pos().sfen(), before);
    EXPECT_EQ(root.Pos().state(), state);
    EXPECT_EQ(root.GetPathKey(), path);
  }
}

TEST(PvValidation, ConsecutiveCaptureTreeChecksFourfoldInHiddenDefense) {
  ::TestNode n{"9/1s7/9/5B3/5Bg2/5+R3/8k/9/6S2 b r3g2s4n4l18p 7", NodeType::kOrNode};
  for (const auto* text : {"4d5e", "3e2e", "5e4d", "2e3e", "4d5e", "3e2e", "5e4d", "2e3e", "4f3e", "8b9a", "G*1f",
                           "1g1f", "4d5e", "1f1g", "3e4f", "9a8b"}) {
    const auto move = USI::to_move(n.Pos(), text);
    ASSERT_TRUE(MoveList<LEGAL_ALL>{n.Pos()}.contains(move)) << text;
    n->DoMove<kSkipRepetitionJudge>(move);
    ASSERT_FALSE(diagnostic::FourfoldReason(n.Pos()));
  }
  Node root{n.Pos(), NodeType::kOrNode};
  const auto line = ParseValidatedMoves(root, "5e4d");
  const auto before = root.Pos().sfen();
  const auto* state = root.Pos().state();
  {
    const auto attack = root.DoMoveScoped(line[0]);
    const auto defense = USI::to_move(root.Pos(), "G*3e");
    ASSERT_TRUE(MoveList<LEGAL_ALL>{root.Pos()}.contains(defense));
    const auto block = root.DoMoveScoped(defense);
    ASSERT_TRUE(diagnostic::FourfoldReason(root.Pos()));
  }
  EXPECT_FALSE(HasCertifiedCaptureMateTerminal(root, line, kAlwaysTrue));
  EXPECT_TRUE(HasActualCaptureTreeTerminal(root, line, kAlwaysTrue));
  EXPECT_FALSE(HasActualCaptureTreeTerminal(root, line, [&] { return !diagnostic::FourfoldReason(root.Pos()); }));
  detail::ReturnedCaptureTerminalStats rejected;
  EXPECT_FALSE(ReadReturnedMate<ReturnedMateRead::kCaptureTreeTerminal>(root, line, kAlwaysTrue, rejected));
  EXPECT_EQ(root.Pos().sfen(), before);
  EXPECT_EQ(root.Pos().state(), state);
  Position without_history;
  StateInfo fresh_state;
  without_history.set(before, &fresh_state, Threads[0]);
  Node fresh{without_history, NodeType::kOrNode};
  const auto fresh_line = ParseValidatedMoves(fresh, "5e4d");
  detail::ReturnedCaptureTerminalStats accepted;
  EXPECT_TRUE(ReadReturnedMate<ReturnedMateRead::kCaptureTreeTerminal>(fresh, fresh_line, kAlwaysTrue, accepted));
}

// 以前は履歴を1局面ずつ課金し、長い棋譜の後の正しい詰みを内部の作業上限で落としていた。
// 作業量は履歴の長さによらないので、上限を超える長さの履歴でも認証する。
TEST(PvValidation, FinalVerifierWorkDoesNotGrowWithHistory) {
  using diagnostic::FinalPvTerminal;
  ::TestNode n{"6pk1/6l1P/8+P/9/9/9/9/9/7R1 w r2b4g4s4n3l15p 1", NodeType::kAndNode};
  Position foreign;
  StateInfo foreign_state;
  foreign.set("4k4/9/9/9/9/9/9/9/4K4 w - 1", &foreign_state, nullptr);
  // 診断用の人工履歴で長さを増やす。合法手順の再現ではない。
  std::vector<StateInfo> history(50001, foreign_state);
  for (std::size_t i = 1; i < history.size(); ++i) {
    history[i].previous = &history[i - 1];
  }
  history[0].previous = nullptr;
  auto* state = n.Pos().state();
  auto* previous = state->previous;
  const auto count_calls = [&](StateInfo* past) {
    state->previous = past;
    std::uint64_t calls = 0;
    EXPECT_EQ(diagnostic::VerifyFinalPv(
                  *n, {}, true,
                  [&] {
                    ++calls;
                    return true;
                  },
                  nullptr),
              FinalPvTerminal::kDescendingLongEffect);
    EXPECT_EQ(state->previous, past);
    return calls;
  };
  EXPECT_EQ(count_calls(&history.back()), count_calls(&history[0]));
  EXPECT_EQ(n.Pos().state(), state);
  state->previous = previous;
}

TEST(PvValidation, FinalVerifierCertifiesDistantCheckAfterLongHistory) {
  using diagnostic::FinalPvTerminal;
  Position foreign;
  StateInfo foreign_state;
  foreign.set("4k4/9/9/9/9/9/9/9/4K4 w - 1", &foreign_state, nullptr);
  // 診断用の人工履歴。合法手順の再現ではない。
  std::vector<StateInfo> history(1000, foreign_state);
  for (std::size_t i = 0; i < history.size(); ++i) {
    history[i].previous = i == 0 ? nullptr : &history[i - 1];
  }
  for (int distance = 3; distance <= 8; ++distance) {
    // 飛車が3筋の distance+1 段目から2筋へ回り、2一の玉に王手する。
    std::string sfen = "g5pk1/6l1P/8+P";
    for (int rank = 3; rank < 9; ++rank) {
      sfen += rank == distance ? (rank == 8 ? "/G5R2" : "/6R2") : (rank == 8 ? "/G8" : "/9");
    }
    sfen += " b r2b2g4s4n3l15p 1";
    ::TestNode n{sfen, NodeType::kOrNode};
    const std::string rank(1, static_cast<char>('a' + distance));
    const auto pv = ParseValidatedMoves(*n, "3" + rank + "2" + rank);
    auto* state = n.Pos().state();
    auto* previous = state->previous;
    for (const std::size_t length : {0, 100, 130, 200, 300, 400, 600, 1000}) {
      state->previous = length == 0 ? nullptr : &history[length - 1];
      EXPECT_EQ(diagnostic::VerifyFinalPv(*n, pv, true, kAlwaysTrue, nullptr), FinalPvTerminal::kDescendingLongEffect)
          << "distance=" << distance << " history=" << length;
    }
    state->previous = previous;
  }
}

TEST(PvValidation, FixedSoftAndStrictEndpointsWithoutSearch) {
  const std::string sfen = "1pG1B4/Gs+P6/pP7/n1ls5/3k5/nL4+r1b/1+p1p+R4/1S7/2N6 b SP2gn2l11p 1";
  const std::string saved =
      "S*5d 6e7e 7i8g 7e8f 5g6f 3f6f 5a9e+ 8f7f P*7g 6f7g 9e7g 7f8e R*1e R*2e 1e2e 1f2e 7g9e 8e7f R*2f R*3f 2f3f 2e3f "
      "9e7g 7f8e R*3e L*4e 7g9e 8e7f 3e3f P*4f 9e7g 7f8e B*7f 7d7f 7g9e 8e7d 9e9f B*8e N*6f 7d8c 9b8b 8a8b 3f3c+ P*7c "
      "P*8d 8c9b S*8a 9b9a 7b8b 9a8b 3c2b G*4b 7a7b 8b9a 7b8b 9a8b 2b4b P*5b 6f7d 8e7d G*7b 8b9a P*9b 7d9b 8a9b+ 9a9b "
      "B*8c 9b9a 4b5a";
  const std::string generated =
      "S*5d 6e7e 7i8g 7e8f 5g6f 3f6f 5a9e+ 8f7f P*7g 6f7g 9e7g 7f8e R*1e R*2e 1e2e 1f2e 7g9e 8e7f R*2f R*3f 2f3f 2e3f "
      "9e7g 7f8e R*3e R*4e 3e4e 3f4e 7g9e 8e7f R*4f R*5f 4f5f 4e5f 9e7g 7f8e R*8d 8e8d 7g9e 8d8c 9b8b 8a8b 8g7e 7d7e "
      "P*8d 8c9b S*8a 9b9a 7b8b 9a8b 7a7b 8b9a P*9b 5f9b 8a9b+ 9a9b B*7d 9b9a 7b8b 9a8b 8d8c+ 8b7a 9e6b 7a6b 5d6c+ "
      "6b6a 8c7b 6a5a 6c5b";
  ::TestNode root{sfen, NodeType::kOrNode};
  auto soft = TestWitness(*root, ParseValidatedMoves(*root, saved));
  auto strict_result = TestWitness(*root, ParseValidatedMoves(*root, generated));
  const auto validator = [&](const MovesFromRoot& moves) { return ValidatePvSuffix(*root, moves, nullptr); };
  EXPECT_EQ(CompareStrictPvTie(*root, strict_result, soft, validator), PvTerminalTieQuality::kUpgrade);
  EXPECT_EQ(CompareStrictPvTie(*root, soft, strict_result, validator), PvTerminalTieQuality::kDowngrade);
  EXPECT_EQ(CompareStrictPvTie(*root, strict_result, strict_result, validator), PvTerminalTieQuality::kEqual);
  EXPECT_EQ(CompareStrictPvTie(*root, soft, soft, validator), PvTerminalTieQuality::kEqual);
  EXPECT_EQ(CompareStrictPvTie(*root, strict_result, soft, {}), PvTerminalTieQuality::kUnverified);
  EXPECT_EQ(CompareStrictPvTie(*root, strict_result, soft, kAlwaysFalse), PvTerminalTieQuality::kUnverified);
  for (const int variant : {0, 1, 2, 3, 4, 5, 6, 7}) {
    auto bad = strict_result;
    if (variant == 0) {
      bad.has_witness = false;
    }
    if (variant == 1) {
      bad.update.effective_unused = 1;
    }
    if (variant == 2) {
      bad.update.pn = 1;
    }
    if (variant == 3) {
      bad.update.repetition_start = 0;
    }
    if (variant == 4) {
      bad.update.unused = 1;
    }
    if (variant == 5) {
      auto head = std::make_shared<PvWitnessNode>(*bad.witness);
      MutatePvCompletedContextForTest(*head, [&](auto& value) { value.path_key ^= 1; });
      bad.witness = head;
    }
    if (variant == 6 || variant == 7) {
      auto head = std::make_shared<PvWitnessNode>(*bad.witness);
      if (variant == 6) {
        MutatePvCompletedUpdateForTest(*head, [&](auto& value) { value.unused = 1; });
      }
      if (variant == 7) {
        MutatePvCompletedContextForTest(*head, [&](auto& value) {
          value.or_hand = Hand{static_cast<std::uint32_t>(head->Context().or_hand) ^ 1U};
        });
      }
      bad.witness = head;
    }
    EXPECT_EQ(CompareStrictPvTie(*root, bad, soft, validator), PvTerminalTieQuality::kUnverified) << variant;
  }
  EXPECT_FALSE(ShouldSelectImprovedPv(strict_result, 69, true, false, soft.update));
  EXPECT_TRUE(
      ShouldSelectImprovedPv(strict_result, 69, true, false, soft.update, false, PvTerminalTieQuality::kUpgrade));
  EXPECT_FALSE(
      ShouldSelectImprovedPv(strict_result, 68, true, false, soft.update, false, PvTerminalTieQuality::kUpgrade));
  EXPECT_FALSE(
      ShouldSelectImprovedPv(strict_result, 69, false, false, soft.update, false, PvTerminalTieQuality::kUpgrade));
  EXPECT_FALSE(
      ShouldSelectImprovedPv(strict_result, 69, true, true, soft.update, false, PvTerminalTieQuality::kUpgrade));
  EXPECT_FALSE(
      ShouldSelectImprovedPv(soft, 69, true, false, strict_result.update, true, PvTerminalTieQuality::kDowngrade));
  EXPECT_TRUE(ShouldSelectImprovedPv(strict_result, 69, true, false, soft.update, true, PvTerminalTieQuality::kEqual));
  bool stopped = false;
  const auto quality = CompareStrictPvTie(*root, strict_result, soft, [&](const MovesFromRoot& moves) {
    stopped = true;
    return validator(moves);
  });
  EXPECT_EQ(quality, PvTerminalTieQuality::kUpgrade);
  EXPECT_FALSE(ShouldSelectImprovedPv(strict_result, 69, true, stopped, soft.update, false, quality));
  EXPECT_EQ(root->Pos().sfen(), sfen);
  for (const bool strict : {false, true}) {
    ::TestNode n{sfen, NodeType::kOrNode};
    const auto moves = ParseValidatedMoves(*n, strict ? generated : saved);
    ASSERT_EQ(moves.size(), 69);
    std::string error;
    EXPECT_TRUE(ValidatePvSuffix(*n, moves, &error)) << error;
    EXPECT_EQ(n->Pos().sfen(), sfen);
    EXPECT_EQ(IsStrictPvTerminal(*n, moves), strict);
    EXPECT_EQ(n->Pos().sfen(), sfen);
    const auto undo = RollForwardScoped(*n, Span<const Move>{&moves[0], moves.size()});
    EXPECT_EQ(n->OrHand(), HAND_ZERO);
    const MoveList<LEGAL_ALL> evasions{n->Pos()};
    EXPECT_EQ(evasions.size(), strict ? 0U : 16U);
    EXPECT_TRUE(HasOnlyInterpositionEvasions(*n, evasions));
    for (const Move move : evasions) {
      EXPECT_TRUE(is_drop(move));
    }
  }
}

TEST(PvValidation, AlreadyMatedPositionHasValidStrictEmptySuffix) {
  ::TestNode n{"4k4/2+P1+S4/p8/n1Bs5/2l6/n8/3p5/1S7/9 w 2rb4gs2n3l15p 70", NodeType::kAndNode};
  const auto before = n.Pos().sfen();
  const auto path = n->GetPathKey();
  ASSERT_TRUE(n.Pos().in_check());
  ASSERT_TRUE(n.Pos().is_mated());
  const MovesFromRoot empty{};
  std::string error;
  EXPECT_TRUE(ValidatePvSuffix(*n, empty, &error)) << error;
  EXPECT_TRUE(IsStrictPvTerminal(*n, empty));
  EXPECT_EQ(n.Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
  EXPECT_TRUE(n->MovesFromStart().empty());
}

TEST(PvValidation, RejectsIllegalLineAndRestoresPosition) {
  ::TestNode n{"8k/8p/7G+P/7r1/9/9/9/9/9 b Gr2b2g4s4n4l16p 1", NodeType::kOrNode};
  const auto sfen = n->Pos().sfen();
  const auto key = n->GetKey();
  const auto path = n->GetPathKey();
  const auto depth = n->GetDepth();
  const Move legal_prefix = USI::to_move(n->Pos(), "G*2b");
  ASSERT_TRUE(MoveList<LEGAL_ALL>{n->Pos()}.contains(legal_prefix));
  ASSERT_TRUE(n->Pos().gives_check(legal_prefix));
  for (const bool with_prefix : {false, true}) {
    MovesFromRoot moves;
    if (with_prefix) {
      moves.Push(legal_prefix);
    }
    moves.Push(MOVE_NONE);
    std::string error;
    EXPECT_FALSE(ValidatePvSuffix(*n, moves, &error));
    EXPECT_EQ(error, with_prefix ? "illegal ply=1" : "illegal ply=0");
    EXPECT_EQ(n->Pos().sfen(), sfen);
    EXPECT_EQ(n->GetKey(), key);
    EXPECT_EQ(n->GetPathKey(), path);
    EXPECT_EQ(n->GetDepth(), depth);
    EXPECT_TRUE(n->MovesFromStart().empty());
  }
}
}  // namespace komori::search

// cold探索の短いchainを元fixtureのprefix/historyで検証する。solverの手順優先には使わない。
namespace komori::search {
TEST(PvValidation, ColdShortLanceWitnessIsLegalAndStrictInOriginalFixtureHistory) {
  Position position;
  StateInfo state;
  position.set("1pG1B4/Gs+P6/pP7/n1ls5/3k5/nL4+r1b/1+p1p+R4/1S7/2N6 b SP2gn2l11p 1", &state, Threads[0]);
  Node node{position, NodeType::kOrNode};
  const std::string prefix =
      "S*5d 6e7e 7i8g 7e8f 5g6f 3f6f 5a9e+ 8f7f P*7g 6f7g 9e7g 7f8e R*1e R*2e 1e2e 1f2e "
      "7g9e 8e7f R*2f R*3f 2f3f 2e3f 9e7g 7f8e R*3e R*4e 3e4e 3f4e 7g9e 8e7f R*4f L*5f 9e7g 7f8e 4f4e";
  std::istringstream input{prefix};
  std::string token;
  while (input >> token) {
    const Move move = USI::to_move(node.Pos(), token);
    ASSERT_TRUE(MoveList<LEGAL_ALL>{node.Pos()}.contains(move)) << token;
    if (node.GetDepth() == 0) {
      node.DoMove<kSkipRepetitionJudge>(move);
    } else {
      node.DoMove(move);
    }
  }
  ASSERT_EQ(node.BoardKey(), 447315547226354175ULL);
  ASSERT_EQ(node.GetPathKey(), 4701765520669353582ULL);
  ASSERT_EQ(node.OrHand(), 1048577U);
  ASSERT_EQ(node.AndHand(), 553652748U);
  ASSERT_EQ(node.GetDepth(), 35);
  ASSERT_EQ(node.GetNodeType(), NodeType::kAndNode);
  const auto original_sfen = node.Pos().sfen();
  const auto moves =
      ParseValidatedMoves(node,
                          "L*5e B*7f 7d7f 7g9e 8e7d 9e9f B*8e N*6f 7d8c 9b8b 8a8b 4e4c+ P*7c P*8d 8c9b S*8a "
                          "9b9a 7b8b 9a8b 6f7d 8e7d 8a7b+ 8b9b 9f7d 7c7d 8d8c+ 9b9a B*8b");
  ASSERT_EQ(moves.size(), 28U);
  std::string error;
  ASSERT_TRUE(ValidatePvSuffix(node, moves, &error)) << error;
  EXPECT_TRUE(IsStrictPvTerminal(node, moves));
  EXPECT_EQ(node.Pos().sfen(), original_sfen);
  for (const Move move : moves) {
    ASSERT_FALSE(node.RepetitionStartOrInferiorAfter(move)) << move;
    if (node.GetNodeType() == NodeType::kOrNode) {
      ASSERT_TRUE(node.Pos().gives_check(move));
    }
    node.DoMove(move);
  }
  EXPECT_TRUE(node.Pos().in_check());
  EXPECT_EQ(MoveList<LEGAL_ALL>{node.Pos()}.size(), 0U);
  EXPECT_EQ(Count(node.OrHand()), 1);
  for (std::size_t i = 0; i < moves.size(); ++i) {
    node.UndoMove();
  }
  EXPECT_EQ(node.Pos().sfen(), original_sfen);
  EXPECT_EQ(node.GetPathKey(), 4701765520669353582ULL);
}
}  // namespace komori::search

namespace komori::search {
TEST(PvValidation, ImmediateCaptureTerminalRequiresEveryEvasionAndRestoresHistory) {
  const std::string complete = "9/9/l+L7/k1+R6/5S3/pS3p3/1P1Pp2P1/P8/9 w r2b4g2s4n2l11p 70";
  const std::string incomplete = "9/9/l8/k1+R6/5S3/pS3p3/1P1Pp2P1/P8/9 w r2b4g2s4n2l11p 70";
  for (const auto& sfen : {complete, incomplete}) {
    ::TestNode n{sfen, NodeType::kAndNode};
    const auto path = n->GetPathKey();
    const auto hand = n->OrHand();
    const auto depth = n->GetDepth();
    ASSERT_TRUE(ValidatePvSuffix(*n, {}, nullptr));
    ASSERT_FALSE(IsStrictPvTerminal(*n, {}));
    ASSERT_EQ(MoveList<LEGAL_ALL>{n->Pos()}.size(), 7U);
    unsigned complete_calls = 0;
    EXPECT_EQ(HasImmediateCaptureMateTerminal(*n, {},
                                              [&] {
                                                ++complete_calls;
                                                return true;
                                              }),
              sfen == complete);
    // 捕獲候補の走査・合駒後を含む各中断点でも必ず復元する。
    for (unsigned cap = 0; cap < complete_calls; ++cap) {
      unsigned calls = 0;
      EXPECT_FALSE(HasImmediateCaptureMateTerminal(*n, {}, [&] { return calls++ < cap; }));
      EXPECT_EQ(n->Pos().sfen(), sfen);
      EXPECT_EQ(n->GetPathKey(), path);
      EXPECT_EQ(n->OrHand(), hand);
      EXPECT_EQ(n->GetDepth(), depth);
    }
    EXPECT_EQ(n->Pos().sfen(), sfen);
    EXPECT_EQ(n->GetPathKey(), path);
    EXPECT_EQ(n->OrHand(), hand);
    EXPECT_EQ(n->GetDepth(), depth);
  }
}

TEST(PvValidation, ImmediateCaptureTerminalRestoresNonemptySuffixOnSuccessAndStop) {
  ::TestNode n{"9/9/l+L7/k8/2+R2S3/pS3p3/1P1Pp2P1/P8/9 b r2b4g2s4n2l11p 69", NodeType::kOrNode};
  const auto sfen = n->Pos().sfen();
  const auto path = n->GetPathKey();
  const auto hand = n->OrHand();
  const auto depth = n->GetDepth();
  const auto moves = ParseValidatedMoves(*n, "7e7d");
  ASSERT_TRUE(ValidatePvSuffix(*n, moves, nullptr));
  unsigned complete_calls = 0;
  EXPECT_TRUE(HasImmediateCaptureMateTerminal(*n, moves, [&] {
    ++complete_calls;
    return true;
  }));
  for (unsigned cap = 0; cap < complete_calls; ++cap) {
    unsigned calls = 0;
    EXPECT_FALSE(HasImmediateCaptureMateTerminal(*n, moves, [&] { return calls++ < cap; }));
    EXPECT_EQ(n->Pos().sfen(), sfen);
    EXPECT_EQ(n->GetPathKey(), path);
    EXPECT_EQ(n->OrHand(), hand);
    EXPECT_EQ(n->GetDepth(), depth);
  }
  EXPECT_EQ(n->Pos().sfen(), sfen);
  EXPECT_EQ(n->GetPathKey(), path);
}

TEST(PvValidation, ImmediateCaptureTerminalRejectsOtherEvasionsAndIllegalSuffix) {
  ::TestNode n{"k8/9/R8/9/9/9/9/9/9 w p 1", NodeType::kAndNode};
  const auto sfen = n->Pos().sfen();
  EXPECT_FALSE(HasImmediateCaptureMateTerminal(*n, {}, kAlwaysTrue));
  EXPECT_FALSE(HasImmediateCaptureMateTerminal(*n, MovesFromRoot{MOVE_NONE}, kAlwaysTrue));
  EXPECT_EQ(n->Pos().sfen(), sfen);
}
}  // namespace komori::search

namespace komori::search {
TEST(PvValidation, ImmediateCaptureTerminalRejectsDepthOverflowBeforeApplyingSuffix) {
  for (const auto depth : {kMaxDepthFromRoot - 2, kMaxDepthFromRoot - 1, kMaxDepthFromRoot}) {
    Position pos;
    StateInfo state;
    const std::string sfen = "9/9/l+L7/k1+R6/5S3/pS3p3/1P1Pp2P1/P8/9 w r2b4g2s4n2l11p 70";
    pos.set(sfen, &state, Threads[0]);
    Node n{pos, NodeType::kAndNode, 33, depth};
    EXPECT_EQ(HasImmediateCaptureMateTerminal(n, {}, kAlwaysTrue), depth == kMaxDepthFromRoot - 2);
    EXPECT_FALSE(HasImmediateCaptureMateTerminal(n, MovesFromRoot{MOVE_NONE}, kAlwaysTrue));
    EXPECT_EQ(pos.sfen(), sfen);
    EXPECT_EQ(n.GetDepth(), depth);
    EXPECT_EQ(n.GetPathKey(), 33U);
  }
}

TEST(PvValidation, ImmediateCaptureTerminalRejectsRepetitionInExistingAncestorHistory) {
  ::TestNode n{"ln1gkg1nl/6+P2/2sppps1p/2p3p2/p8/P1P1P3P/2NP1PP2/3s1KSR1/L1+b2G1NL w R2Pbgp 1", NodeType::kOrNode};
  for (const auto& token : {"B*3i", "4h3i", "G*4h"}) {
    const Move move = USI::to_move(n->Pos(), token);
    ASSERT_TRUE(MoveList<LEGAL_ALL>{n->Pos()}.contains(move));
    n->DoMove(move);
  }
  const Move repeat = USI::to_move(n->Pos(), "3i4h");
  ASSERT_TRUE(MoveList<LEGAL_ALL>{n->Pos()}.contains(repeat));
  ASSERT_TRUE(n->RepetitionStartOrInferiorAfter(repeat));
  const auto before = n->Pos().sfen();
  const auto path = n->GetPathKey();
  const auto depth = n->GetDepth();
  EXPECT_FALSE(HasImmediateCaptureMateTerminal(*n, MovesFromRoot{repeat}, kAlwaysTrue));
  EXPECT_EQ(n->Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
  EXPECT_EQ(n->GetDepth(), depth);
  EXPECT_TRUE(n->RepetitionStartOrInferiorAfter(repeat));
}
}  // namespace komori::search

namespace komori::search {
TEST(PvValidation, DescendingCaptureTerminalCertifiesAllStatesAndRestoresRealHistory) {
  const std::string sfen = "6p1k/6l2/8+P/9/9/9/9/9/2R6 b Pr2b4g4s4n3l15p 1";
  ::TestNode n{sfen, NodeType::kOrNode};
  const auto moves = ParseValidatedMoves(*n, "P*1b 1a2a 7i2i");
  ASSERT_TRUE(ValidatePvSuffix(*n, moves, nullptr));
  ASSERT_FALSE(IsStrictPvTerminal(*n, moves));
  EXPECT_FALSE(HasImmediateCaptureMateTerminal(*n, moves, kAlwaysTrue));
  const auto path = n->GetPathKey();
  const auto hand = n->OrHand();
  const auto depth = n->GetDepth();
  PvCaptureTerminalStatus status;
  unsigned calls = 0;
  EXPECT_TRUE(HasCertifiedCaptureMateTerminal(
      *n, moves,
      [&] {
        ++calls;
        return true;
      },
      &status));
  EXPECT_EQ(status.kind, PvCaptureTerminalKind::kDescendingLongEffect);
  EXPECT_EQ(status.states, 16U);
  EXPECT_EQ(status.evasions, 390U);
  EXPECT_EQ(n->Pos().sfen(), sfen);
  EXPECT_EQ(n->GetPathKey(), path);
  EXPECT_EQ(n->OrHand(), hand);
  EXPECT_EQ(n->GetDepth(), depth);
  // 原履歴・手駒・状態pointerは各中断点でも復元し、未完了証拠を返さない。
  for (unsigned cap = 0; cap < calls; ++cap) {
    unsigned used = 0;
    EXPECT_FALSE(HasCertifiedCaptureMateTerminal(*n, moves, [&] { return used++ < cap; }, &status));
    EXPECT_EQ(status.kind, PvCaptureTerminalKind::kNone);
    EXPECT_EQ(n->Pos().sfen(), sfen);
    EXPECT_EQ(n->GetPathKey(), path);
    EXPECT_EQ(n->OrHand(), hand);
    EXPECT_EQ(n->GetDepth(), depth);
  }
}

TEST(PvValidation, DescendingCaptureTerminalRejectsEscapeMovingBlockAndAttackingKing) {
  for (const auto& sfen :
       {"6pk1/6l1P/9/9/9/9/9/9/7R1 w r2b4g4s4n3l15p 1", "6pk1/6b1P/8+P/9/9/9/9/9/7R1 w rb4g4s4n3l15p 1",
        "6pk1/6l1P/8+P/9/9/9/9/9/K6R1 w r2b4g4s4n3l15p 1"}) {
    ::TestNode n{sfen, NodeType::kAndNode};
    EXPECT_FALSE(HasCertifiedCaptureMateTerminal(*n, {}, kAlwaysTrue));
    EXPECT_EQ(n->Pos().sfen(), sfen);
  }
}

TEST(PvValidation, DescendingCaptureTerminalWorksWithoutThreadAndIsolatesScratchCounter) {
  const std::string sfen = "6p1k/6l2/8+P/9/9/9/9/9/2R6 b Pr2b4g4s4n3l15p 1";
  Position position;
  StateInfo state;
  std::atomic_uint64_t source_nodes{0};
  position.set(sfen, &state, nullptr);
  position.set_nodes(&source_nodes);
  Node n{position, NodeType::kOrNode};
  const auto moves = ParseValidatedMoves(n, "P*1b 1a2a 7i2i");
  PvCaptureTerminalStatus status;
  ASSERT_TRUE(HasCertifiedCaptureMateTerminal(n, moves, kAlwaysTrue, &status));
  EXPECT_EQ(status.kind, PvCaptureTerminalKind::kDescendingLongEffect);
  EXPECT_EQ(status.evasions, 390U);
  EXPECT_LT(source_nodes.load(), 200U);  // 195合駒と195捕獲はscratch専用counter。
  EXPECT_EQ(position.sfen(), sfen);
  EXPECT_EQ(n.GetDepth(), 0);
}

TEST(PvValidation, DescendingCaptureCertificateMatchesSmallHandCompleteActualTree) {
  ::TestNode n{"6pk1/6l1P/8+P/9/9/9/9/9/7R1 w bp 1", NodeType::kAndNode};
  const auto sfen = n->Pos().sfen();
  const auto path = n->GetPathKey();
  ASSERT_TRUE(HasCertifiedCaptureMateTerminal(*n, {}, kAlwaysTrue));
  unsigned nodes = 0;
  std::function<std::optional<int>(Node&)> visit = [&](Node& current) -> std::optional<int> {
    ++nodes;
    const auto checker = current.Pos().checkers().pop();
    const MoveList<LEGAL_ALL> evasions{current.Pos()};
    if (evasions.size() == 0) {
      return current.Pos().is_mated() ? std::optional{0} : std::nullopt;
    }
    int height = 0;
    for (const auto evasion : evasions) {
      if (!is_drop(evasion) || current.RepetitionStartOrInferiorAfter(evasion)) {
        return std::nullopt;
      }
      const auto drop = current.DoMoveScoped(evasion);
      ++nodes;
      const auto capture = current.Pos().to_move(make_move16(checker, to_sq(evasion)));
      if (!MoveList<LEGAL_ALL>{current.Pos()}.contains(capture) || !current.Pos().gives_check(capture) ||
          current.RepetitionStartOrInferiorAfter(capture)) {
        return std::nullopt;
      }
      const auto take = current.DoMoveScoped(capture);
      const auto child = visit(current);
      if (!child) {
        return std::nullopt;
      }
      height = std::max(height, *child + 2);
    }
    return height;
  };
  const auto height = visit(*n);
  ASSERT_TRUE(height);
  EXPECT_EQ(*height, 4);
  EXPECT_EQ(nodes, 113U);
  EXPECT_EQ(n->Pos().sfen(), sfen);
  EXPECT_EQ(n->GetPathKey(), path);
}

TEST(PvValidation, DescendingCaptureTerminalRejectsForeignPastBoardWithoutChangingIt) {
  const std::string sfen = "6pk1/6l1P/8+P/9/9/9/9/9/7R1 w r2b4g4s4n3l15p 1";
  ::TestNode n{sfen, NodeType::kAndNode};
  Position past;
  StateInfo past_state;
  past.set("6pk1/6l1P/8+P/9/9/9/9/7R1/9 w r2b4g4s4n3l15p 1", &past_state, nullptr);
  auto* before = n->Pos().state()->previous;
  n->Pos().state()->previous = &past_state;
  EXPECT_FALSE(HasCertifiedCaptureMateTerminal(*n, {}, kAlwaysTrue));
  EXPECT_EQ(n->Pos().state()->previous, &past_state);
  n->Pos().state()->previous = before;
  EXPECT_EQ(n->Pos().sfen(), sfen);
}

TEST(PvValidation, DescendingCaptureTerminalRejectsTransientStopAndActiveEnteringRule) {
  ::TestNode n{"6pk1/6l1P/8+P/9/9/9/9/9/7R1 w r2b4g4s4n3l15p 1", NodeType::kAndNode};
  unsigned calls = 0;
  EXPECT_FALSE(HasCertifiedCaptureMateTerminal(*n, {}, [&] { return calls++ != 4; }));
  const auto rule = ::Search::Limits.enteringKingRule;
  const int black = ::Search::Limits.enteringKingPoint[BLACK], white = ::Search::Limits.enteringKingPoint[WHITE];
  ::Search::Limits.enteringKingRule = EKR_24_POINT;
  EXPECT_FALSE(HasCertifiedCaptureMateTerminal(*n, {}, kAlwaysTrue));
  EXPECT_EQ(::Search::Limits.enteringKingPoint[BLACK], black);
  EXPECT_EQ(::Search::Limits.enteringKingPoint[WHITE], white);
  ::Search::Limits.enteringKingRule = rule;
}
}  // namespace komori::search

namespace komori::search {
TEST(PvValidation, ActualCaptureTreeCertifiesConsecutiveBlocksWithHistory) {
  Position pos;
  StateInfo initial;
  pos.set("9/9/9/9/4B4/5+R3/7+b1/7Sk/6S2 b r4g2s4n4l18p 1", &initial, Threads[0]);
  auto n = std::make_unique<Node>(pos, NodeType::kOrNode);
  const Move root = USI::to_move(n->Pos(), "2h2g");
  n->DoMove<kSkipRepetitionJudge>(root);
  const auto moves = ParseValidatedMoves(*n, "1h2g B*4e 2g1g 5e4d");
  const auto before = n->Pos().sfen();
  const auto path = n->GetPathKey();
  PvCaptureTerminalStatus status;
  EXPECT_FALSE(detail::HasDescendingLongEffectCaptureTerminal(*n, moves, kAlwaysTrue, status));
  EXPECT_FALSE(HasCertifiedCaptureMateTerminal(*n, moves, kAlwaysTrue));
  ASSERT_TRUE(HasCertifiedCaptureMateTerminal(*n, moves, kAlwaysTrue, &status, true));
  EXPECT_EQ(status.kind, PvCaptureTerminalKind::kReturnedCaptureTree);
  EXPECT_EQ(status.states, 25U);
  EXPECT_EQ(status.evasions, 83U);
  EXPECT_EQ(diagnostic::VerifyFinalPv(*n, moves, true, kAlwaysTrue, nullptr),
            diagnostic::FinalPvTerminal::kActualCaptureTree);
  unsigned final_checks = 0;
  EXPECT_EQ(diagnostic::VerifyFinalPv(
                *n, moves, true, [&] { return final_checks++ < 2500; }, nullptr),
            diagnostic::FinalPvTerminal::kActualCaptureTree);
  EXPECT_EQ(diagnostic::VerifyFinalPv(*n, moves, false, kAlwaysTrue, nullptr), diagnostic::FinalPvTerminal::kInvalid);
  {
    const auto line = RollForwardScoped(*n, Span<const Move>{&moves[0], moves.size()});
    unsigned first_blocks = 0, second_blocks = 0;
    for (const auto defense : MoveList<LEGAL_ALL>{n->Pos()}) {
      ASSERT_TRUE(is_drop(defense));
      if (USI::move(defense).substr(2) != "3e") {
        continue;
      }
      ++first_blocks;
      ASSERT_FALSE(n->RepetitionStartOrInferiorAfter(defense));
      const auto first = n->DoMoveScoped(defense);
      const auto bishop = USI::to_move(n->Pos(), "4d3e");
      ASSERT_TRUE(MoveList<LEGAL_ALL>{n->Pos()}.contains(bishop));
      ASSERT_FALSE(n->RepetitionStartOrInferiorAfter(bishop));
      const auto take = n->DoMoveScoped(bishop);
      for (const auto next : MoveList<LEGAL_ALL>{n->Pos()}) {
        ASSERT_TRUE(is_drop(next));
        ASSERT_EQ(USI::move(next).substr(2), "2f");
        ASSERT_FALSE(n->RepetitionStartOrInferiorAfter(next));
        ++second_blocks;
        const auto second = n->DoMoveScoped(next);
        const auto dragon = USI::to_move(n->Pos(), "4f2f");
        ASSERT_TRUE(MoveList<LEGAL_ALL>{n->Pos()}.contains(dragon));
        ASSERT_FALSE(n->RepetitionStartOrInferiorAfter(dragon));
        const auto finish = n->DoMoveScoped(dragon);
        ASSERT_TRUE(n->Pos().is_mated());
      }
    }
    EXPECT_EQ(first_blocks, 6U);
    EXPECT_EQ(second_blocks, 35U);
  }
  unsigned calls = 0;
  ASSERT_TRUE(HasActualCaptureTreeTerminal(
      *n, moves,
      [&] {
        ++calls;
        return true;
      },
      &status));
  EXPECT_EQ(status.kind, PvCaptureTerminalKind::kActualCaptureTree);
  EXPECT_GE(status.evasions, 47U);
  EXPECT_EQ(n->Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
  for (const unsigned cap : {0U, 10U, calls / 2, calls - 1}) {
    unsigned used = 0;
    EXPECT_FALSE(HasActualCaptureTreeTerminal(*n, moves, [&] { return used++ < cap; }, &status));
    EXPECT_EQ(status.kind, PvCaptureTerminalKind::kNone);
    EXPECT_EQ(n->Pos().sfen(), before);
    EXPECT_EQ(n->GetPathKey(), path);
  }
  n->UndoMove<kSkipRepetitionJudge>();
}

TEST(PvValidation, ReturnedCaptureTerminalRejectsEffectiveAndIncompleteInterpositions) {
  for (const auto* sfen : {
           "9/9/9/5B3/5B3/5+R3/8k/9/6S2 w p 6",
           "8k/6BR1/6B2/8R/9/9/9/9/9 w p 1",
           "8k/6BR1/6B2/8R/9/9/9/9/9 w 2p 1",
           "8k/9/9/8R/9/9/9/9/7R1 w p 1",
           "9/9/9/5B3/5B3/5R3/8k/9/6S2 w r4g3s4n4l18p 6",
           "7l1/7l1/7n1/6R1k/7Pp/nn5p1/ssg5N/bss6/rbg6 w 2GP2l14p 1",
           "7nl/9/5+P1n1/6R1k/7Pp/5RPL1/nns2L1p1/sss6/bb7 w L4g13p 1",
           "7nl/9/5+P1n1/6R1k/7Pp/5RPp1/gn1g1L2N/bsss5/gbsg5 w Ll13p 1",
       }) {
    SCOPED_TRACE(sfen);
    ::TestNode n{sfen, NodeType::kAndNode};
    const auto before = n.Pos().sfen();
    const auto* state = n.Pos().state();
    const auto history = n->RepetitionSnapshot();
    detail::ReturnedCaptureTerminalStats stats;
    EXPECT_FALSE(ReadReturnedMate<ReturnedMateRead::kCaptureTreeTerminal>(*n, MovesFromRoot{}, kAlwaysTrue, stats));
    EXPECT_EQ(n.Pos().sfen(), before);
    EXPECT_EQ(n.Pos().state(), state);
    EXPECT_TRUE(n->HasRepetitionSnapshot(history));
  }
}

TEST(PvValidation, ReturnedCaptureTerminalCertifiesAnotherBoardWithDifferentDefenders) {
  ::TestNode n{"9/9/9/5B3/9/5+R3/8k/7P1/6SS1 w 2p 6", NodeType::kAndNode};
  const auto before = n.Pos().sfen();
  const auto* state = n.Pos().state();
  const auto history = n->RepetitionSnapshot();
  detail::ReturnedCaptureTerminalStats stats;
  ASSERT_TRUE(ReadReturnedMate<ReturnedMateRead::kCaptureTreeTerminal>(*n, MovesFromRoot{}, kAlwaysTrue, stats));
  EXPECT_TRUE(stats.other_capture);
  EXPECT_EQ(stats.states, 5U);
  EXPECT_EQ(stats.evasions, 4U);
  EXPECT_EQ(n.Pos().sfen(), before);
  EXPECT_EQ(n.Pos().state(), state);
  EXPECT_TRUE(n->HasRepetitionSnapshot(history));
}

TEST(PvValidation, ReturnedCaptureTerminalRejectsStopBudgetAndUnsupportedHistory) {
  Position pos;
  StateInfo initial;
  pos.set("9/9/9/9/4B4/5+R3/7+b1/7Sk/6S2 b r4g2s4n4l18p 1", &initial, Threads[0]);
  std::atomic_uint64_t nodes{0};
  pos.set_nodes(&nodes);
  auto n = std::make_unique<Node>(pos, NodeType::kOrNode);
  n->DoMove<kSkipRepetitionJudge>(USI::to_move(n->Pos(), "2h2g"));
  const auto moves = ParseValidatedMoves(*n, "1h2g B*4e 2g1g 5e4d");
  const auto before = n->Pos().sfen();
  const auto* state = n->Pos().state();
  const auto history = n->RepetitionSnapshot();
  unsigned total = 0;
  detail::ReturnedCaptureTerminalStats complete;
  const auto nodes_before = nodes.load();
  ASSERT_TRUE(ReadReturnedMate<ReturnedMateRead::kCaptureTreeTerminal>(
      *n, moves,
      [&] {
        ++total;
        return true;
      },
      complete));
  EXPECT_GT(nodes.load(), nodes_before);
  EXPECT_LE(nodes.load() - nodes_before, total);
  ASSERT_GT(complete.states, 0U);
  for (const auto cap : {0U, 1U, total / 2, total - 1}) {
    unsigned calls = 0;
    auto stats = complete;
    const auto previous_nodes = nodes.load();
    EXPECT_FALSE(
        ReadReturnedMate<ReturnedMateRead::kCaptureTreeTerminal>(*n, moves, [&] { return calls++ < cap; }, stats));
    EXPECT_EQ(stats.states, 0U);
    EXPECT_LE(nodes.load() - previous_nodes, cap);
    EXPECT_EQ(n->Pos().sfen(), before);
    EXPECT_EQ(n->Pos().state(), state);
    EXPECT_TRUE(n->HasRepetitionSnapshot(history));
  }
  unsigned calls = 0;
  detail::ReturnedCaptureTerminalStats returned;
  EXPECT_FALSE(ReadReturnedMate<ReturnedMateRead::kCaptureTreeTerminal>(
      *n, moves, [&] { return ++calls != total / 2; }, returned));
  EXPECT_EQ(n->Pos().sfen(), before);
  EXPECT_EQ(n->Pos().state(), state);
  const auto entering_rule = ::Search::Limits.enteringKingRule;
  ::Search::Limits.enteringKingRule = EKR_24_POINT;
  detail::ReturnedCaptureTerminalStats entering;
  EXPECT_FALSE(ReadReturnedMate<ReturnedMateRead::kCaptureTreeTerminal>(*n, moves, kAlwaysTrue, entering));
  ::Search::Limits.enteringKingRule = entering_rule;
  n->DoMove<kSkipRepetitionJudge>(moves[0]);
  detail::ReturnedCaptureTerminalStats unsupported;
  EXPECT_FALSE(ReadReturnedMate<ReturnedMateRead::kCaptureTreeTerminal>(*n, MovesFromRoot{}, kAlwaysTrue, unsupported));
  n->UndoMove<kSkipRepetitionJudge>();
  n->UndoMove<kSkipRepetitionJudge>();
}

// short10000 rank 6471。6d の角の開き王手に 4 升の合駒があり、2h の合駒だけは角でなく龍で取る。
// 攻方の持駒が多く、合駒を取らない手まで仕事量に数えると、最終検証の上限で落ちていた。
TEST(PvValidation, FinalVerifierCertifiesLongDiscoveredCheckWithManyAttackerDrops) {
  ::TestNode n{"9/9/9/3B5/9/5+R3/6G2/5S1k1/9 b rb3g3s4n4l18p 1", NodeType::kOrNode};
  const auto pv = ParseValidatedMoves(*n, "4f2f 2h1h 2f2g 1h1i 3g2f");
  EXPECT_FALSE(HasCertifiedCaptureMateTerminal(*n, pv, kAlwaysTrue));
  EXPECT_EQ(diagnostic::VerifyFinalPv(*n, pv, true, kAlwaysTrue, nullptr),
            diagnostic::FinalPvTerminal::kActualCaptureTree);
}

// やねうら王 mate9-09#93600。1筋の5升への合を飛車が取り返し続けて詰む。取り返しを4段で打ち切ると不詰とし、
// 根の返却則の5手を捨てて15手を返していた。
TEST(PvValidation, FinalVerifierCertifiesFiveInterpositionCaptures) {
  ::TestNode n{"l5k1l/4B4/r3n+B3/ppsg1G1p1/4P4/4sP3/PPN1g1p2/2G4Rp/L1K5L b N6P2sn3p 145", NodeType::kOrNode};
  const auto pv = ParseValidatedMoves(*n, "N*2c 3a2b 4d3c 2b1b 2h1h");
  PvCaptureTerminalStatus status;
  ASSERT_TRUE(HasActualCaptureTreeTerminal(*n, pv, kAlwaysTrue, &status));
  EXPECT_EQ(status.kind, PvCaptureTerminalKind::kActualCaptureTree);
  EXPECT_EQ(diagnostic::VerifyFinalPv(*n, pv, true, kAlwaysTrue, nullptr),
            diagnostic::FinalPvTerminal::kActualCaptureTree);
}

// 合と取り返しの木の段数上限を 4 に戻しても、形の判定に当たらない終端は返却則の問いで認める。
TEST(PvValidation, FinalVerifierAcceptsFiveInterpositionCapturesByReturnRule) {
  ::TestNode n{"l5k1l/4B4/r3n+B3/ppsg1G1p1/4P4/4sP3/PPN1g1p2/2G4Rp/L1K5L b N6P2sn3p 145", NodeType::kOrNode};
  const auto pv = ParseValidatedMoves(*n, "N*2c 3a2b 4d3c 2b1b 2h1h");
  diagnostic::FinalPvOptions options;
  options.max_capture_pairs = 4;
  EXPECT_EQ(diagnostic::VerifyFinalPv(*n, pv, true, kAlwaysTrue, nullptr, options),
            diagnostic::FinalPvTerminal::kReturnRule);
  options.return_rule_reads = 1;
  EXPECT_EQ(diagnostic::VerifyFinalPv(*n, pv, true, kAlwaysTrue, nullptr, options),
            diagnostic::FinalPvTerminal::kInvalid);
  EXPECT_EQ(diagnostic::VerifyFinalPv(*n, pv, true, kAlwaysFalse, nullptr, options),
            diagnostic::FinalPvTerminal::kInvalid);
}

// 返却則で値が 0 でない終端(手順が伸びる合が残る)は捨てる。
TEST(PvValidation, FinalVerifierRejectsReturnRuleNonZeroTerminal) {
  ::TestNode n{"9/5+B3/1S7/p8/k8/9/2G6/9/9 b 2Rb3g3s4n4l17p 1", NodeType::kOrNode};
  const auto pv = ParseValidatedMoves(*n, "R*8e 9e8e R*8f");
  EXPECT_EQ(diagnostic::VerifyFinalPv(*n, pv, true, kAlwaysTrue, nullptr), diagnostic::FinalPvTerminal::kInvalid);
}

// やねうら王 mate7-05#87013。玉まで6升空く王手は合の組み合わせが多く、形の判定の歩数が尽きる。
// 尽きた時点で不合格にすると、根の返却則の1手を捨てて7手を返していた。
TEST(PvValidation, FinalVerifierAsksReturnRuleWhenShapeStepsRunOut) {
  ::TestNode n{"1k6l/1Bn1p2+R1/P1+N5p/2p3p2/lSs5P/1P4P2/+p2SG4/2G6/L1K5L b Prb2gs2n8p 173", NodeType::kOrNode};
  EXPECT_EQ(diagnostic::VerifyFinalPv(*n, ParseValidatedMoves(*n, "2b1a"), true, kAlwaysTrue, nullptr),
            diagnostic::FinalPvTerminal::kReturnRule);
}

// 歩数の上限は形の判定だけに掛け、返却則の問いは値が 0 の終端だけを認める。
TEST(PvValidation, FinalVerifierWithoutShapeStepsAcceptsOnlyReturnRuleTerminal) {
  ::TestNode n{"9/5+B3/1S7/p8/k8/9/2G6/9/9 b 2Rb3g3s4n4l17p 1", NodeType::kOrNode};
  diagnostic::FinalPvOptions options;
  options.shape_steps = 0;
  const auto mate = ParseValidatedMoves(*n, "R*8e 9e8e R*8f 8e9e 4b5a");
  EXPECT_EQ(diagnostic::VerifyFinalPv(*n, mate, true, kAlwaysTrue, nullptr, options),
            diagnostic::FinalPvTerminal::kReturnRule);
  EXPECT_EQ(diagnostic::VerifyFinalPv(*n, mate, true, kAlwaysFalse, nullptr, options),
            diagnostic::FinalPvTerminal::kInvalid);
  const auto incomplete = ParseValidatedMoves(*n, "R*8e 9e8e R*8f");
  EXPECT_EQ(diagnostic::VerifyFinalPv(*n, incomplete, true, kAlwaysTrue, nullptr, options),
            diagnostic::FinalPvTerminal::kInvalid);
}

TEST(PvValidation, ActualCaptureTreeRejectsEscapeAndRepetition) {
  ::TestNode escape{"6pk1/6b1P/8+P/9/9/9/9/9/7R1 w rb4g4s4n3l15p 1", NodeType::kAndNode};
  EXPECT_FALSE(HasActualCaptureTreeTerminal(*escape, {}, kAlwaysTrue));
  ::TestNode n{"ln1gkg1nl/6+P2/2sppps1p/2p3p2/p8/P1P1P3P/2NP1PP2/3s1KSR1/L1+b2G1NL w R2Pbgp 1", NodeType::kOrNode};
  for (const auto* text : {"B*3i", "4h3i", "G*4h"}) {
    n->DoMove(USI::to_move(n.Pos(), text));
  }
  const Move repeat = USI::to_move(n.Pos(), "3i4h");
  ASSERT_TRUE(n->RepetitionStartOrInferiorAfter(repeat));
  EXPECT_FALSE(HasActualCaptureTreeTerminal(*n, MovesFromRoot{repeat}, kAlwaysTrue));
}
TEST(PvValidation, DisplayProofContextRejectsCertificateFromDifferentActualHistory) {
  ::TestNode n{"9/5+B3/1S7/p8/k8/9/2G6/9/9 b 2Rb3g3s4n4l17p 1", NodeType::kOrNode};
  const auto play = [&](const char* text) {
    const Move move = USI::to_move(n.Pos(), text);
    EXPECT_TRUE(MoveList<LEGAL_ALL>{n.Pos()}.contains(move)) << text;
    n->DoMove(move);
  };
  for (const char* move : {"4b5a", "9e9f", "5a4b", "9f9e"}) {
    play(move);
  }
  for (const char* move : {"R*8e", "9e8e", "R*8f", "8e9e", "4b5a"}) {
    play(move);
  }
  ASSERT_TRUE(HasCertifiedCaptureMateTerminal(*n, {}, kAlwaysTrue));
  const PvDisplayProofContext evidence_context{*n};
  const auto sfen = n.Pos().sfen();
  const auto board = n->BoardKey();
  const auto hand = n->OrHand();
  const auto type = n->GetNodeType();
  EXPECT_TRUE(evidence_context.Matches(*n));
  for (int i = 0; i < 9; ++i) {
    n->UndoMove();
  }
  for (const char* move : {"4b3a", "9e9f", "3a4b", "9f9e"}) {
    play(move);
  }
  for (const char* move : {"R*8e", "9e8e", "R*8f", "8e9e", "4b5a"}) {
    play(move);
  }
  EXPECT_EQ(n.Pos().sfen(), sfen);
  EXPECT_EQ(n->BoardKey(), board);
  EXPECT_EQ(n->OrHand(), hand);
  EXPECT_EQ(n->GetNodeType(), type);
  EXPECT_FALSE(evidence_context.Matches(*n));
}
}  // namespace komori::search
