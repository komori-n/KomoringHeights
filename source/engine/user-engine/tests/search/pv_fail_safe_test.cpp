#include <algorithm>
#include <atomic>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <usi.h>

#include "komori/search/core/search_core.hpp"
#include "komori/search/pv/fail_safe_pv.hpp"
#include "komori/search/pv/rule/validation.hpp"
#include "test_lib.hpp"

namespace komori::search {
namespace {

constexpr const char* kMateInThree = "l5+R1l/4kS3/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL b 3GSP4p 93";
constexpr const char* kMateInOne = "8k/8p/7G+P/7r1/9/9/9/9/9 b Gr2b2g4s4n4l16p 1";
constexpr const char* kMateInNine = "7k1/9/8R/9/9/9/9/9/K8 b B 1";

class FailSafePvTest : public testing::Test {
 protected:
  FailSafePvTest()
      : monitor_{Span<std::atomic_uint64_t*>{node_counters_},
                 &stop_,
                 /*pv_interval_ms=*/1000,
                 /*time_limit_ms=*/std::numeric_limits<TimePoint>::max(),
                 std::numeric_limits<std::uint64_t>::max(),
                 /*num_threads=*/1},
        core_{monitor_, tt_, root_moves_, 0, false, 1, false} {
    tt_.Resize(16);
  }

  // 証明してTTに入れ、証明の詰み手数を返す。
  MateLen ProveAndStore(::TestNode& n) {
    n.Pos().set_nodes(&nodes_);
    core_.PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
    const auto proof = core_.IterativeDeepeningSearch(*n, {});
    core_.PopExpansion();
    EXPECT_EQ(proof.Pn(), 0U);
    tt_.Store(*n, proof);
    return proof.GetProvenData().len;
  }

  // 玉方局面の証明が追い出され、攻方局面の証明だけが残った状態を作る。根の手の先のANDの証明を全て取り除き、
  // 根の pv_move の先の受けの後のORを証明してTTに入れる。根の pv_move を返す。
  Move DropAndProofsAfterRoot(::TestNode& n) {
    const Move pv_move = core_.LookupOwnPvMove(*n);
    EXPECT_NE(pv_move, MOVE_NONE);
    for (const Move check : MoveList<CHECKS_ALL>{n.Pos()}) {
      n->DoMove(check);
      core_.InvalidateTtProven(*n);
      if (check == pv_move) {
        for (const Move evasion : MoveList<LEGAL_ALL>{n.Pos()}) {
          n->DoMove(evasion);
          ProveAndStore(n);
          n->UndoMove();
        }
      }
      n->UndoMove();
    }
    return pv_move;
  }

  // `pv_move` の先の受けのうち、1手詰めでない最初の受けの後のORの証明を消す。消した受けを返す。
  Move DropOneGrandchildProof(::TestNode& n, Move pv_move) {
    Move dropped = MOVE_NONE;
    n->DoMove(pv_move);
    for (const Move evasion : MoveList<LEGAL_ALL>{n.Pos()}) {
      n->DoMove(evasion);
      if (dropped == MOVE_NONE && FindMateInOne(*n) == MOVE_NONE) {
        core_.InvalidateTtProven(*n);
        dropped = evasion;
      }
      n->UndoMove();
    }
    n->UndoMove();
    return dropped;
  }

  std::atomic_uint64_t& nodes_{ResetSearchNodes()};
  NodeCounters node_counters_{&nodes_};
  std::atomic_bool stop_{false};
  tt::TranspositionTable tt_{};
  RootMoves root_moves_{};
  SearchMonitor monitor_;
  SearchCore core_;
};

TEST_F(FailSafePvTest, FollowsProvenResultsToCheckmate) {
  ::TestNode n{kMateInThree, NodeType::kOrNode};
  const auto len = ProveAndStore(n);
  const auto sfen = n.Pos().sfen();
  const auto depth = n->GetDepth();

  const auto pv = ConstructFailSafePv(MakeStrictExpander(core_), MakeLocalSearcher(core_), *n, len);
  ASSERT_TRUE(pv.has_value());
  EXPECT_FALSE(pv->empty());
  EXPECT_LE(pv->size(), len.Len());
  EXPECT_TRUE(ValidatePvSuffix(*n, *pv, nullptr));
  EXPECT_TRUE(IsStrictPvTerminal(*n, *pv));
  EXPECT_EQ(n.Pos().sfen(), sfen);  // 呼出し前の局面と履歴に戻る。
  EXPECT_EQ(n->GetDepth(), depth);
}

// ConstructPv の初回の ResolveMate が完成手順を作れないときの、呼出し側の完成手順 (fallback を想定) の扱い。
// 3 手詰めの局面で、最短より 2 手長い 5 手の詰み手順を渡す。ResolveMate は呼出し上限の診断設定で失敗させる。
class FailSafeSeedTest : public FailSafePvTest {
 protected:
  void SetUp() override {
    proof_len_ = ProveAndStore(test_node_);
    root_depth_ = n_.GetDepth();

    fallback_ = MakeLine({"4b4a", "5b6c", "G*7c", "6c5c", "S*4b"});
    // 証明の手数は手順より長い。dificulu 09 の fallback (523 手) と証明 (1113 手) の関係と同じ。
    ASSERT_GT(proof_len_, MateLen{static_cast<std::uint32_t>(fallback_.size())});
  }

  MovesFromRoot MakeLine(const std::vector<const char*>& moves) {
    MovesFromRoot line;
    for (const char* usi : moves) {
      const Move move = USI::to_move(n_.Pos(), usi);
      EXPECT_TRUE(n_.Pos().pseudo_legal(move) && n_.Pos().legal(move)) << usi;
      line.Push(move);
      n_.DoMove<kSkipRepetitionJudge>(move);
    }
    for (std::size_t i = 0; i < line.size(); ++i) {
      n_.UndoMove<kSkipRepetitionJudge>();
    }
    EXPECT_TRUE(ValidatePvSuffix(n_, line, nullptr));
    EXPECT_TRUE(IsStrictPvTerminal(n_, line));
    return line;
  }

  void LimitResolveCalls(const char* limits) {
    DiagnosticSettings diag;
    diag.pv_work_limits = limits;
    core_.SetPvDiagnostics(diag);
  }

  ::TestNode test_node_{kMateInThree, NodeType::kOrNode};
  Node& n_{*test_node_};
  MateLen proof_len_{};
  Depth root_depth_{};
  MovesFromRoot fallback_;
};

// 初回と回復段の ResolveMate を失敗させる。渡した手順がなければ構築は失敗する。
// 渡した手順は初期の完成 PV として改善段が縮め、最短の 3 手詰めを返す。
TEST_F(FailSafeSeedTest, RefinementShortensSeed) {
  LimitResolveCalls("initial_resolve_calls=1,recovery_resolve_calls=1");

  EXPECT_FALSE(core_.ConstructPv(n_, PvConstructionRequest{proof_len_}).has_value());

  PvConstructionRequest request{proof_len_};
  request.fallback_pv = &fallback_;

  const auto pv = core_.ConstructPv(n_, request);

  ASSERT_TRUE(pv.has_value());
  EXPECT_TRUE(ValidatePvSuffix(n_, *pv, nullptr));
  EXPECT_TRUE(IsStrictPvTerminal(n_, *pv));
  EXPECT_EQ(pv->size(), 3U);
  EXPECT_EQ(n_.GetDepth(), root_depth_);
}

// 改善段の ResolveMate も失敗させる。渡した手順がなければ構築は失敗し、あればその手順を返す。
TEST_F(FailSafeSeedTest, ReturnsSeedWhenRefinementFails) {
  LimitResolveCalls("initial_resolve_calls=1,resolve_calls=1,recovery_resolve_calls=1");

  EXPECT_FALSE(core_.ConstructPv(n_, PvConstructionRequest{proof_len_}).has_value());

  PvConstructionRequest request{proof_len_};
  request.fallback_pv = &fallback_;
  const auto pv = core_.ConstructPv(n_, request);

  ASSERT_TRUE(pv.has_value());
  EXPECT_TRUE(std::equal(pv->begin(), pv->end(), fallback_.begin(), fallback_.end()));
  EXPECT_EQ(n_.GetDepth(), root_depth_);
}

// 修復の手順は、fallback の手順より先に使う。証明つきの手順を組めなければ、たどり直した手順に替えてから使う。
TEST_F(FailSafeSeedTest, RewalksRepairWalkWithoutWitness) {
  LimitResolveCalls("initial_resolve_calls=1,resolve_calls=1,recovery_resolve_calls=1,seed_witness_nodes=0");
  const MovesFromRoot walked = fallback_;
  const MovesFromRoot rewalked = MakeLine({"3a5a", "5b6c", "G*7c"});
  PvConstructionRequest request{proof_len_};
  request.fallback_pv = &fallback_;
  request.repair_walk_pv = &walked;
  request.rewalk_repair_pv = [&] { return rewalked; };
  bool fallback_seeded = false;
  bool repair_walk_seeded = false;
  PvConstructionOutputs outputs{};
  outputs.fallback_pv_seeded = &fallback_seeded;
  outputs.repair_walk_pv_seeded = &repair_walk_seeded;

  const auto pv = core_.ConstructPv(n_, request, outputs);

  ASSERT_TRUE(pv.has_value());
  EXPECT_TRUE(std::equal(pv->begin(), pv->end(), rewalked.begin(), rewalked.end()));
  EXPECT_TRUE(repair_walk_seeded);
  EXPECT_FALSE(fallback_seeded);
}

// たどり直しには時間がかかるので、修復の手順か初回の ResolveMate から証明つきの手順を組めれば、たどり直さない。
TEST_F(FailSafeSeedTest, SkipsRewalkWithWitness) {
  int rewalks = 0;
  PvConstructionRequest request{proof_len_};
  request.repair_walk_pv = &fallback_;
  request.rewalk_repair_pv = [&] {
    ++rewalks;
    return fallback_;
  };

  LimitResolveCalls("initial_resolve_calls=1,recovery_resolve_calls=1");
  EXPECT_FALSE(core_.ConstructPv(n_, PvConstructionRequest{proof_len_}).has_value());
  EXPECT_TRUE(core_.ConstructPv(n_, request).has_value());
  EXPECT_EQ(rewalks, 0);

  LimitResolveCalls("");
  EXPECT_TRUE(core_.ConstructPv(n_, request).has_value());
  EXPECT_EQ(rewalks, 0);
}

// 初回の ResolveMate が失敗して、最長防御を省いた短い fallback 手順を種にした場合でも、
// 改善段の ResolveMate が完成 witness を作れたら、手数が長くても必ずそちらへ置き換えて種フラグを下ろす。
TEST_F(FailSafeSeedTest, RefinementReplacesShorterSeedWithLongerWitness) {
  ::TestNode and_node{"l4S+R1l/4k4/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL w 3GSP4p 94", NodeType::kAndNode};
  const auto and_proof_len = ProveAndStore(and_node);
  const auto depth = and_node->GetDepth();

  MovesFromRoot short_seed;
  for (const char* usi : {"5b5a", "G*5b"}) {
    const Move move = USI::to_move(and_node.Pos(), usi);
    ASSERT_TRUE(and_node.Pos().pseudo_legal(move) && and_node.Pos().legal(move)) << usi;
    short_seed.Push(move);
    and_node->DoMove<kSkipRepetitionJudge>(move);
  }
  for (std::size_t i = 0; i < short_seed.size(); ++i) {
    and_node->UndoMove<kSkipRepetitionJudge>();
  }
  ASSERT_TRUE(ValidatePvSuffix(*and_node, short_seed, nullptr));
  ASSERT_TRUE(IsStrictPvTerminal(*and_node, short_seed));

  LimitResolveCalls("initial_resolve_calls=1,recovery_resolve_calls=1");
  PvConstructionRequest request{and_proof_len};
  request.fallback_pv = &short_seed;
  bool fallback_seeded = true;
  PvConstructionOutputs outputs{};
  outputs.fallback_pv_seeded = &fallback_seeded;

  const auto pv = core_.ConstructPv(*and_node, request, outputs);

  ASSERT_TRUE(pv.has_value());
  EXPECT_FALSE(fallback_seeded);
  EXPECT_GT(pv->size(), short_seed.size());
  EXPECT_NE(USI::move(pv->front()), "5b5a");
  EXPECT_TRUE(ValidatePvSuffix(*and_node, *pv, nullptr));
  EXPECT_TRUE(IsStrictPvTerminal(*and_node, *pv));
  EXPECT_EQ(and_node->GetDepth(), depth);
}

// 詰みの判定を深さの判定より先に行うので、深さ kMaxDepthFromRoot - 1 の詰みまで受け付ける。
TEST_F(FailSafePvTest, FailSafePvAcceptsMateAtLastDepthBeforeSearchHorizon) {
  for (const Depth depth : {kMaxDepthFromRoot - 3, kMaxDepthFromRoot - 2, kMaxDepthFromRoot - 1}) {
    Position pos;
    StateInfo state;
    pos.set(kMateInOne, &state, Threads[0]);
    pos.set_nodes(&nodes_);
    Node n{pos, NodeType::kOrNode, 33, depth};
    const auto pv = ConstructFailSafePv(MakeStrictExpander(core_), MakeLocalSearcher(core_), n, MateLen{1});
    // 詰ませる手で深さ kMaxDepthFromRoot - 1 の局面に着く。それより深いORからは進めない。
    EXPECT_EQ(pv.has_value(), depth <= kMaxDepthFromRoot - 2) << depth;
    EXPECT_EQ(n.GetDepth(), depth);
  }
}

TEST_F(FailSafePvTest, FindsMateInOneWithoutStoredProof) {
  ::TestNode n{kMateInOne, NodeType::kOrNode};
  const auto pv = ConstructFailSafePv(MakeStrictExpander(core_), MakeLocalSearcher(core_), *n, MateLen{1});
  ASSERT_TRUE(pv.has_value());
  EXPECT_EQ(pv->size(), 1U);
  EXPECT_TRUE(ValidatePvSuffix(*n, *pv, nullptr));
  EXPECT_TRUE(IsStrictPvTerminal(*n, *pv));
}

TEST_F(FailSafePvTest, ReturnsNothingWithoutProofInTt) {
  ::TestNode n{kMateInThree, NodeType::kOrNode};
  const auto sfen = n.Pos().sfen();
  const auto depth = n->GetDepth();
  EXPECT_FALSE(
      ConstructFailSafePv(MakeStrictExpander(core_), MakeLocalSearcher(core_), *n, MateLen{3}, /*repair_nodes=*/0)
          .has_value());
  EXPECT_EQ(n.Pos().sfen(), sfen);
  EXPECT_EQ(n->GetDepth(), depth);
}

TEST_F(FailSafePvTest, RejectsLengthThatTheProofDoesNotSupport) {
  ::TestNode n{kMateInThree, NodeType::kOrNode};
  const auto len = ProveAndStore(n);
  ASSERT_GT(len.Len(), 1U);
  // 証明より短い手数を要求すると、手数が減らない手しか見つからず諦める。
  EXPECT_FALSE(ConstructFailSafePv(MakeStrictExpander(core_), MakeLocalSearcher(core_), *n, MateLen{len.Len() - 2},
                                   /*repair_nodes=*/0)
                   .has_value());
}

TEST_F(FailSafePvTest, RepairsMissingProofWithLocalSearch) {
  ::TestNode n{kMateInThree, NodeType::kOrNode};
  const auto len = ProveAndStore(n);
  const auto sfen = n.Pos().sfen();
  const auto depth = n->GetDepth();

  tt_.Clear();  // 証明がすべて消えた状態。
  EXPECT_FALSE(ConstructFailSafePv(MakeStrictExpander(core_), MakeLocalSearcher(core_), *n, len, /*repair_nodes=*/0)
                   .has_value());

  const auto pv = ConstructFailSafePv(MakeStrictExpander(core_), MakeLocalSearcher(core_), *n, len);
  ASSERT_TRUE(pv.has_value());
  EXPECT_TRUE(ValidatePvSuffix(*n, *pv, nullptr));
  EXPECT_TRUE(IsStrictPvTerminal(*n, *pv));
  EXPECT_EQ(n.Pos().sfen(), sfen);
  EXPECT_EQ(n->GetDepth(), depth);
}

TEST_F(FailSafePvTest, RepairIsBoundedByNodeBudget) {
  ::TestNode n{kMateInThree, NodeType::kOrNode};
  const auto len = ProveAndStore(n);
  tt_.Clear();
  const auto before = nodes_.load();
  // 予算が足りなければ諦め、予算を大きく超えて探索しない。
  EXPECT_FALSE(ConstructFailSafePv(MakeStrictExpander(core_), MakeLocalSearcher(core_), *n, len, /*repair_nodes=*/1)
                   .has_value());
  EXPECT_LT(nodes_.load() - before, 1000U);
}

TEST_F(FailSafePvTest, LastResortNeedsReleasedRootImprovementReserve) {
  constexpr std::uint64_t kTotal = 76000000;
  ::TestNode n{"7k1/9/8R/9/9/9/9/9/K8 b B 1", NodeType::kOrNode};
  const auto len = ProveAndStore(n);
  tt_.Clear();
  const PvWorkBudget::TotalScope total{core_.TotalPvNodes(), kTotal};
  std::optional<PvWorkBudget::TotalReserveScope> root_improvement_reserve;
  root_improvement_reserve.emplace(kTotal / 8);
  monitor_.AddRolledBack(kTotal / 8 * 7);  // 子の構築が使った分
  const auto last_resort = [&] {
    return ConstructFailSafePv(MakeStrictExpander(core_), MakeLocalSearcher(core_), *n, len,
                               kFailSafeLastResortRepairNodes);
  };

  EXPECT_FALSE(last_resort().has_value());
  root_improvement_reserve.reset();
  const auto pv = last_resort();
  ASSERT_TRUE(pv.has_value());
  EXPECT_TRUE(IsStrictPvTerminal(*n, *pv));
}

TEST_F(FailSafePvTest, RepairHonorsExternalStop) {
  ::TestNode n{kMateInThree, NodeType::kOrNode};
  const auto len = ProveAndStore(n);
  tt_.Clear();
  stop_.store(true);
  EXPECT_FALSE(ConstructFailSafePv(MakeStrictExpander(core_), MakeLocalSearcher(core_), *n, len).has_value());
}

// ANDの証明が無くても、ORの自局面の証明の pv_move を受けの後のORの証明から組み立てて指す。
TEST_F(FailSafePvTest, FollowsOwnPvMoveWhenAndProofIsMissing) {
  ::TestNode n{kMateInThree, NodeType::kOrNode};
  const auto len = ProveAndStore(n);
  const Move pv_move = core_.LookupOwnPvMove(*n);
  ASSERT_NE(pv_move, MOVE_NONE);
  const auto and_len = tt_.RetrieveAfter<LookupMode::kExactLen>(*n, pv_move).result;
  ASSERT_EQ(and_len.Pn(), 0U);
  ASSERT_EQ(DropAndProofsAfterRoot(n), pv_move);
  const auto sfen = n.Pos().sfen();
  const auto depth = n->GetDepth();

  const auto composed = core_.ProvenLenAfter(*n, pv_move);
  ASSERT_TRUE(composed.has_value());
  EXPECT_EQ(composed->Len(), and_len.GetProvenData().len.Len());
  EXPECT_EQ(n.Pos().sfen(), sfen);
  EXPECT_EQ(n->GetDepth(), depth);

  const auto pv = ConstructFailSafePv(MakeStrictExpander(core_), MakeLocalSearcher(core_), *n, len, /*repair_nodes=*/0);
  ASSERT_TRUE(pv.has_value());
  EXPECT_EQ(pv->front(), pv_move);
  EXPECT_EQ(pv->size(), len.Len());
  EXPECT_TRUE(ValidatePvSuffix(*n, *pv, nullptr));
  EXPECT_TRUE(IsStrictPvTerminal(*n, *pv));
  EXPECT_EQ(n.Pos().sfen(), sfen);
  EXPECT_EQ(n->GetDepth(), depth);
}

// 手順構築でも、ANDの証明が無い自局面の pv_move を、同じ手数の手の中で先に試す。
// この局面の3手詰めの初手は 3a4a と 3a5a で、pv_move が無ければ 3a5a を選ぶ。
TEST_F(FailSafePvTest, ConstructPvTriesOwnPvMoveAmongEqualLengths) {
  ::TestNode n{kMateInThree, NodeType::kOrNode};
  n.Pos().set_nodes(&nodes_);
  const auto depth = n->GetDepth();
  const auto construct = [&](const char* pv_move) {
    tt_.Clear();
    const Move move = USI::to_move(n.Pos(), pv_move);
    tt_.Store(*n, tt::SearchResult::MakeProven(n->OrHand(), MateLen{3}, 0, move));
    EXPECT_EQ(core_.LookupOwnPvMove(*n), move);
    const auto pv = core_.ConstructPv(*n, PvConstructionRequest{MateLen{3}});
    EXPECT_TRUE(pv.has_value());
    if (!pv) {
      return std::string{};
    }
    EXPECT_EQ(pv->size(), 3U);
    EXPECT_TRUE(ValidatePvSuffix(*n, *pv, nullptr));
    EXPECT_TRUE(IsStrictPvTerminal(*n, *pv));
    EXPECT_EQ(n->GetDepth(), depth);
    return USI::move(pv->front());
  };

  EXPECT_EQ(construct("3a4a"), "3a4a");
  EXPECT_EQ(construct("3a5a"), "3a5a");
}

// 受けの後のORに証明も1手詰めも無ければ、pv_move の先の手数は組み立てない。
TEST_F(FailSafePvTest, DoesNotComposeLengthWhenAnEvasionIsUnproven) {
  ::TestNode n{kMateInNine, NodeType::kOrNode};
  ProveAndStore(n);
  const Move pv_move = DropAndProofsAfterRoot(n);
  ASSERT_NE(pv_move, MOVE_NONE);
  ASSERT_TRUE(core_.ProvenLenAfter(*n, pv_move).has_value());

  const Move dropped = DropOneGrandchildProof(n, pv_move);
  ASSERT_NE(dropped, MOVE_NONE);
  EXPECT_FALSE(core_.ProvenLenAfter(*n, pv_move).has_value());
  EXPECT_EQ(core_.UnprovenRepliesAfter(*n, pv_move), std::vector<Move>{dropped});
}

// 受けの後のORの証明が欠けていれば、fallback は欠けた孫だけを有限探索で証明して pv_move の手数を組み立てる。
// 根の局面は証明し直さない。
TEST_F(FailSafePvTest, ProvesMissingGrandchildToFollowOwnPvMove) {
  ::TestNode n{kMateInNine, NodeType::kOrNode};
  const auto len = ProveAndStore(n);
  const Move pv_move = DropAndProofsAfterRoot(n);
  ASSERT_NE(pv_move, MOVE_NONE);
  const Move dropped = DropOneGrandchildProof(n, pv_move);
  ASSERT_NE(dropped, MOVE_NONE);
  ASSERT_FALSE(core_.ProvenLenAfter(*n, pv_move).has_value());

  n->DoMove(pv_move);
  n->DoMove(dropped);
  const Key grandchild = n.Pos().key();
  n->UndoMove();
  n->UndoMove();
  const auto sfen = n.Pos().sfen();
  const auto depth = n->GetDepth();

  std::vector<Key> searched;
  const auto search = [&](Node& node, std::uint64_t node_limit, std::uint64_t* spent) {
    searched.push_back(node.Pos().key());
    return core_.SearchWithinNodes(node, node_limit, spent);
  };
  const auto pv = ConstructFailSafePv(MakeStrictExpander(core_), search, *n, len);
  ASSERT_TRUE(pv.has_value());
  EXPECT_EQ(searched, std::vector<Key>{grandchild});
  EXPECT_EQ(pv->front(), pv_move);
  EXPECT_TRUE(ValidatePvSuffix(*n, *pv, nullptr));
  EXPECT_TRUE(IsStrictPvTerminal(*n, *pv));
  EXPECT_TRUE(core_.ProvenLenAfter(*n, pv_move).has_value());
  EXPECT_EQ(n.Pos().sfen(), sfen);
  EXPECT_EQ(n->GetDepth(), depth);
}

// 有限探索の予算が無ければ、欠けた孫を補わない。
TEST_F(FailSafePvTest, DoesNotProveMissingGrandchildWithoutRepairBudget) {
  ::TestNode n{kMateInNine, NodeType::kOrNode};
  const auto len = ProveAndStore(n);
  const Move pv_move = DropAndProofsAfterRoot(n);
  ASSERT_NE(pv_move, MOVE_NONE);
  ASSERT_NE(DropOneGrandchildProof(n, pv_move), MOVE_NONE);

  std::uint32_t searches = 0;
  const auto search = [&](Node& node, std::uint64_t node_limit, std::uint64_t* spent) {
    ++searches;
    return core_.SearchWithinNodes(node, node_limit, spent);
  };
  ConstructFailSafePv(MakeStrictExpander(core_), search, *n, len, /*repair_nodes=*/0, /*audit_nodes=*/0);
  EXPECT_EQ(searches, 0U);
  EXPECT_FALSE(core_.ProvenLenAfter(*n, pv_move).has_value());
}

// TTの証明は経路によらないため、千日手でつながる偽の証明が循環して見えることがある。
// P -(2i1i)-> Y -(1a2a)-> X -(1i2i)-> Z -(2a1a)-> P の循環を証明済みとして入れ、Y から手順を作る。
// P へ戻ったら Y へ戻る手を採らず、P の本当の詰み（B*3c 1a1b 3c2b+）を有限探索で補う。
TEST_F(FailSafePvTest, AvoidsProofCycleThroughRepeatedPosition) {
  // P から始めると P が履歴に入り、展開が千日手と判定してしまう。Y から始める。
  ::TestNode n{"8k/9/9/9/9/9/9/9/8R w B 1", NodeType::kAndNode};
  n.Pos().set_nodes(&nodes_);
  const auto store = [&](std::uint32_t len) {
    tt_.Store(*n, tt::SearchResult::MakeProven(n->OrHand(), MateLen{len}, 0));
  };
  // 受けをすべて証明済みとし、`longest` だけを最長にする。
  const auto store_evasions = [&](Move longest, std::uint32_t len) {
    for (const Move move : MoveList<LEGAL_ALL>{n.Pos()}) {
      n->DoMove(move);
      store(move == longest ? len : 1);
      n->UndoMove();
    }
  };
  const auto usi_move = [&](const char* text) { return USI::to_move(n.Pos(), text); };

  store(10);  // Y
  store_evasions(usi_move("1a2a"), 9);
  n->DoMove(usi_move("1a2a"));  // X
  n->DoMove(usi_move("1i2i"));  // Z
  store(8);
  store_evasions(usi_move("2a1a"), 7);
  n->UndoMove();
  n->UndoMove();
  const auto sfen = n.Pos().sfen();

  const auto pv = ConstructFailSafePv(MakeStrictExpander(core_), MakeLocalSearcher(core_), *n, MateLen{10});
  ASSERT_TRUE(pv.has_value());
  std::string error;
  EXPECT_TRUE(ValidatePvSuffix(*n, *pv, &error)) << error;
  EXPECT_TRUE(IsStrictPvTerminal(*n, *pv));
  EXPECT_EQ(n.Pos().sfen(), sfen);
}

// 有限探索には手順の履歴を渡す。前のテストと同じ循環で、P を補う有限探索から見て、手順の開始局面 Y が
// 千日手の履歴にある。渡さないと、有限探索は Y へ戻る循環を詰みの候補として読み続ける。
TEST_F(FailSafePvTest, LocalSearchSeesPathAsRepetitionHistory) {
  ::TestNode n{"8k/9/9/9/9/9/9/9/8R w B 1", NodeType::kAndNode};
  n.Pos().set_nodes(&nodes_);
  const auto store = [&](std::uint32_t len) {
    tt_.Store(*n, tt::SearchResult::MakeProven(n->OrHand(), MateLen{len}, 0));
  };
  const auto store_evasions = [&](Move longest, std::uint32_t len) {
    for (const Move move : MoveList<LEGAL_ALL>{n.Pos()}) {
      n->DoMove(move);
      store(move == longest ? len : 1);
      n->UndoMove();
    }
  };
  const auto usi_move = [&](const char* text) { return USI::to_move(n.Pos(), text); };

  store(10);  // Y
  store_evasions(usi_move("1a2a"), 9);
  n->DoMove(usi_move("1a2a"));  // X
  n->DoMove(usi_move("1i2i"));  // Z
  store(8);
  store_evasions(usi_move("2a1a"), 7);
  n->UndoMove();
  n->UndoMove();
  const auto sfen = n.Pos().sfen();
  const auto path_key = n->GetPathKey();
  const PvValidationState y{n->BoardKey(), n->OrHand()};

  std::uint32_t searches = 0;
  bool sees_path = true;
  const auto local_search = [&](Node& node, std::uint64_t budget,
                                std::uint64_t* spent) -> std::optional<tt::SearchResult> {
    ++searches;
    sees_path =
        sees_path && node.HasOnlyDefaultHistory() && node.RepetitionStartOrInferior(y.board_key, y.or_hand).has_value();
    return core_.SearchWithinNodes(node, budget, spent);
  };
  const auto pv = ConstructFailSafePv(MakeStrictExpander(core_), local_search, *n, MateLen{10});
  ASSERT_TRUE(pv.has_value());
  std::string error;
  EXPECT_TRUE(ValidatePvSuffix(*n, *pv, &error)) << error;
  EXPECT_TRUE(IsStrictPvTerminal(*n, *pv));
  EXPECT_GT(searches, 0U);
  EXPECT_TRUE(sees_path);
  EXPECT_EQ(n.Pos().sfen(), sfen);
  EXPECT_EQ(n->GetPathKey(), path_key);
  EXPECT_FALSE(n->RepetitionStartOrInferior(y.board_key, y.or_hand).has_value());
}

// ANDの受けが手順中の局面へ戻るときは、受けを飛ばさず直前のORの手を選び直す。
// X -(1i2i)-> Z -(2a1a)-> P -(2i1i)-> Y -(1a2a)-> X の循環を証明済みとして入れ、X から手順を作る。
// Y では受け 1a2a が X（手順中の局面）へ戻るので、P の 2i1i を外し、P の本当の詰み（B*3c 1a1b 3c2b+）を探す。
TEST_F(FailSafePvTest, ReselectsOrMoveWhenAndReturnsToPath) {
  ::TestNode n{"7k1/9/9/9/9/9/9/9/8R b B 1", NodeType::kOrNode};
  n.Pos().set_nodes(&nodes_);
  const auto store = [&](std::uint32_t len) {
    tt_.Store(*n, tt::SearchResult::MakeProven(n->OrHand(), MateLen{len}, 0));
  };
  const auto store_evasions = [&](Move longest, std::uint32_t len) {
    for (const Move move : MoveList<LEGAL_ALL>{n.Pos()}) {
      n->DoMove(move);
      store(move == longest ? len : 1);
      n->UndoMove();
    }
  };
  const auto usi_move = [&](const char* text) { return USI::to_move(n.Pos(), text); };

  store(9);  // X
  const auto x_to_z = usi_move("1i2i");
  n->DoMove(x_to_z);
  store(6);  // Z
  store_evasions(usi_move("2a1a"), 5);
  n->DoMove(usi_move("2a1a"));
  store(5);  // P
  const auto p_to_y = usi_move("2i1i");
  n->DoMove(p_to_y);
  store(2);  // Y
  store_evasions(usi_move("1a2a"), 1);
  n->UndoMove();
  n->UndoMove();
  n->UndoMove();
  const auto sfen = n.Pos().sfen();

  const auto pv = ConstructFailSafePv(MakeStrictExpander(core_), MakeLocalSearcher(core_), *n, MateLen{9});
  ASSERT_TRUE(pv.has_value());
  std::string error;
  EXPECT_TRUE(ValidatePvSuffix(*n, *pv, &error)) << error;
  EXPECT_TRUE(IsStrictPvTerminal(*n, *pv));
  EXPECT_EQ(n.Pos().sfen(), sfen);
  ASSERT_GE(pv->size(), 4U);
  EXPECT_EQ((*pv)[0], x_to_z);
  EXPECT_NE((*pv)[2], p_to_y);  // Y へ進む 2i1i は外される。
}

// 直前のORで選び直せないときは、循環の中の手前のORまで戻って選び直す。
// 前のテストと同じ手で循環を入れ、有限探索は P と Y の子を証明できないものとする。P には1手詰めも無いので
// 選び直せず、戻る受けを飛ばして Y から続けても証明を補えない。X まで戻れば G*1b の1手詰めがある。
TEST_F(FailSafePvTest, ReselectsEarlierOrMoveInCycleWhenLastOrHasNoAlternative) {
  ::TestNode n{"6sk1/6p2/9/9/9/9/9/9/8R b BG 1", NodeType::kOrNode};
  n.Pos().set_nodes(&nodes_);
  const auto store = [&](std::uint32_t len) {
    tt_.Store(*n, tt::SearchResult::MakeProven(n->OrHand(), MateLen{len}, 0));
  };
  const auto store_evasions = [&](Move longest, std::uint32_t len) {
    for (const Move move : MoveList<LEGAL_ALL>{n.Pos()}) {
      n->DoMove(move);
      store(move == longest ? len : 1);
      n->UndoMove();
    }
  };
  const auto usi_move = [&](const char* text) { return USI::to_move(n.Pos(), text); };

  store(9);  // X
  const auto x_to_z = usi_move("1i2i");
  std::vector<PvValidationState> unsearchable;
  const auto add_children = [&] {
    for (const Move move : MoveList<LEGAL_ALL>{n.Pos()}) {
      unsearchable.push_back({n->BoardKeyAfter(move), n->OrHandAfter(move)});
    }
  };
  n->DoMove(x_to_z);
  store(6);  // Z
  store_evasions(usi_move("2a1a"), 5);
  n->DoMove(usi_move("2a1a"));
  store(5);  // P
  add_children();
  n->DoMove(usi_move("2i1i"));
  store(2);  // Y
  store_evasions(usi_move("1a2a"), 1);
  add_children();
  n->UndoMove();
  n->UndoMove();
  n->UndoMove();
  const auto sfen = n.Pos().sfen();

  const auto local_search = [&](Node& node, std::uint64_t budget,
                                std::uint64_t* spent) -> std::optional<tt::SearchResult> {
    const PvValidationState state{node.BoardKey(), node.OrHand()};
    if (std::find(unsearchable.begin(), unsearchable.end(), state) != unsearchable.end()) {
      *spent = 0;
      return std::nullopt;
    }
    return core_.SearchWithinNodes(node, budget, spent);
  };
  const auto pv = ConstructFailSafePv(MakeStrictExpander(core_), local_search, *n, MateLen{9});
  ASSERT_TRUE(pv.has_value());
  std::string error;
  EXPECT_TRUE(ValidatePvSuffix(*n, *pv, &error)) << error;
  EXPECT_TRUE(IsStrictPvTerminal(*n, *pv));
  EXPECT_EQ(n.Pos().sfen(), sfen);
  ASSERT_FALSE(pv->empty());
  EXPECT_NE((*pv)[0], x_to_z);  // P で選び直せないので、X の 1i2i を外す。
}

// ORの証明済みの手が手順中のAND局面へ戻る手だけで、他の手も証明できないときも、循環の中の手前のORで選び直す。
// S -(3i1i)-> A1 -(1a2a)-> O1 -(1i2i)-> A2 -(2a1a)-> O2 -(2i1i)-> A1 の循環を証明済みとして入れ、S から手順を作る。
// O2 には1手詰めが無く、他の手は有限探索で証明できないものとする。O1 まで戻れば G*1b の1手詰めがある。
TEST_F(FailSafePvTest, ReselectsEarlierOrMoveWhenOrProofReturnsToPath) {
  ::TestNode n{"6s1k/9/9/5N3/9/9/9/9/6R2 b G 1", NodeType::kOrNode};
  n.Pos().set_nodes(&nodes_);
  const auto store = [&](std::uint32_t len) {
    tt_.Store(*n, tt::SearchResult::MakeProven(n->OrHand(), MateLen{len}, 0));
  };
  const auto store_evasions = [&](Move longest, std::uint32_t len) {
    for (const Move move : MoveList<LEGAL_ALL>{n.Pos()}) {
      n->DoMove(move);
      store(move == longest ? len : 1);
      n->UndoMove();
    }
  };
  const auto usi_move = [&](const char* text) { return USI::to_move(n.Pos(), text); };

  store(9);  // S
  n->DoMove(usi_move("3i1i"));
  store(8);  // A1
  store_evasions(usi_move("1a2a"), 7);
  n->DoMove(usi_move("1a2a"));  // O1
  const auto o1_to_a2 = usi_move("1i2i");
  n->DoMove(o1_to_a2);
  store(6);  // A2
  store_evasions(usi_move("2a1a"), 5);
  n->DoMove(usi_move("2a1a"));  // O2
  ASSERT_EQ(FindMateInOne(*n), MOVE_NONE);
  const PvValidationState o2{n->BoardKey(), n->OrHand()};
  std::vector<PvValidationState> unsearchable;
  for (const Move move : MoveList<LEGAL_ALL>{n.Pos()}) {
    unsearchable.push_back({n->BoardKeyAfter(move), n->OrHandAfter(move)});
  }
  for (int i = 0; i < 4; ++i) {
    n->UndoMove();
  }
  const auto sfen = n.Pos().sfen();

  // O2 の証明は TT のとおり返す。実際の詰みは A1 へ戻る手にしかない。
  const auto local_search = [&](Node& node, std::uint64_t budget,
                                std::uint64_t* spent) -> std::optional<tt::SearchResult> {
    const PvValidationState state{node.BoardKey(), node.OrHand()};
    *spent = 0;
    if (state == o2) {
      return tt::SearchResult::MakeProven(node.OrHand(), MateLen{5}, 0);
    }
    if (std::find(unsearchable.begin(), unsearchable.end(), state) != unsearchable.end()) {
      return std::nullopt;
    }
    return core_.SearchWithinNodes(node, budget, spent);
  };
  const auto pv = ConstructFailSafePv(MakeStrictExpander(core_), local_search, *n, MateLen{9});
  ASSERT_TRUE(pv.has_value());
  std::string error;
  EXPECT_TRUE(ValidatePvSuffix(*n, *pv, &error)) << error;
  EXPECT_TRUE(IsStrictPvTerminal(*n, *pv));
  EXPECT_EQ(n.Pos().sfen(), sfen);
  ASSERT_GE(pv->size(), 3U);
  EXPECT_NE((*pv)[2], o1_to_a2);  // O2 から A1 へ戻るので、O1 の 1i2i を外す。
}

// 手順の履歴を渡した有限探索は、手順へ戻る循環を詰みと見ない。TTで証明済みの局面を証明し直せないときも、
// 循環の中の手前のORで選び直す。前のテストと同じ循環で、O2 の有限探索も証明できないものとする。
TEST_F(FailSafePvTest, ReselectsEarlierOrMoveWhenLocalSearchCannotReproveOrNode) {
  ::TestNode n{"6s1k/9/9/5N3/9/9/9/9/6R2 b G 1", NodeType::kOrNode};
  n.Pos().set_nodes(&nodes_);
  const auto store = [&](std::uint32_t len) {
    tt_.Store(*n, tt::SearchResult::MakeProven(n->OrHand(), MateLen{len}, 0));
  };
  const auto store_evasions = [&](Move longest, std::uint32_t len) {
    for (const Move move : MoveList<LEGAL_ALL>{n.Pos()}) {
      n->DoMove(move);
      store(move == longest ? len : 1);
      n->UndoMove();
    }
  };
  const auto usi_move = [&](const char* text) { return USI::to_move(n.Pos(), text); };

  store(9);  // S
  n->DoMove(usi_move("3i1i"));
  store(8);  // A1
  store_evasions(usi_move("1a2a"), 7);
  n->DoMove(usi_move("1a2a"));  // O1
  const auto o1_to_a2 = usi_move("1i2i");
  n->DoMove(o1_to_a2);
  store(6);  // A2
  store_evasions(usi_move("2a1a"), 5);
  n->DoMove(usi_move("2a1a"));  // O2
  ASSERT_EQ(FindMateInOne(*n), MOVE_NONE);
  std::vector<PvValidationState> unsearchable{{n->BoardKey(), n->OrHand()}};
  for (const Move move : MoveList<LEGAL_ALL>{n.Pos()}) {
    unsearchable.push_back({n->BoardKeyAfter(move), n->OrHandAfter(move)});
  }
  for (int i = 0; i < 4; ++i) {
    n->UndoMove();
  }
  const auto sfen = n.Pos().sfen();

  const auto local_search = [&](Node& node, std::uint64_t budget,
                                std::uint64_t* spent) -> std::optional<tt::SearchResult> {
    const PvValidationState state{node.BoardKey(), node.OrHand()};
    *spent = 0;
    if (std::find(unsearchable.begin(), unsearchable.end(), state) != unsearchable.end()) {
      return std::nullopt;
    }
    return core_.SearchWithinNodes(node, budget, spent);
  };
  const auto pv = ConstructFailSafePv(MakeStrictExpander(core_), local_search, *n, MateLen{9});
  ASSERT_TRUE(pv.has_value());
  std::string error;
  EXPECT_TRUE(ValidatePvSuffix(*n, *pv, &error)) << error;
  EXPECT_TRUE(IsStrictPvTerminal(*n, *pv));
  EXPECT_EQ(n.Pos().sfen(), sfen);
  ASSERT_GE(pv->size(), 3U);
  EXPECT_NE((*pv)[2], o1_to_a2);
}

// TTの手数は経路によらない上界なので、ORの証明済みの子の手数が残りの手数以上のことがある。
// dificulu 08 では、局面の手数が手順中の局面へ戻る子の手数で決まり、詰ませる子のほうが長かった。
// その子も未解決の手と同じく有限探索の候補にし、証明し直した手数で進む。
TEST_F(FailSafePvTest, RepairsOrChildWhoseTtLengthIsNotShorter) {
  ::TestNode n{kMateInThree, NodeType::kOrNode};
  const auto len = ProveAndStore(n);
  Move mating = MOVE_NONE;
  MakeStrictExpander(core_)(*n, [&](const auto& view) {
    for (std::uint32_t i = 0; i < view.Size() && mating == MOVE_NONE; ++i) {
      if (view.GetResult(i).Pn() == 0) {
        mating = view.GetMove(i);
      }
    }
  });
  ASSERT_NE(mating, MOVE_NONE);
  tt_.Clear();
  n->DoMove(mating);
  tt_.Store(*n, tt::SearchResult::MakeProven(n->OrHand(), len, 0));
  n->UndoMove();
  const auto sfen = n.Pos().sfen();

  // 開始局面を証明し直しても、TTと同じ手数しか返らない。
  const PvValidationState root{n->BoardKey(), n->OrHand()};
  const auto local_search = [&](Node& node, std::uint64_t budget,
                                std::uint64_t* spent) -> std::optional<tt::SearchResult> {
    if (PvValidationState{node.BoardKey(), node.OrHand()} == root) {
      *spent = 0;
      return tt::SearchResult::MakeProven(node.OrHand(), len, 0);
    }
    return core_.SearchWithinNodes(node, budget, spent);
  };
  const auto pv = ConstructFailSafePv(MakeStrictExpander(core_), local_search, *n, len);
  ASSERT_TRUE(pv.has_value());
  std::string error;
  EXPECT_TRUE(ValidatePvSuffix(*n, *pv, &error)) << error;
  EXPECT_TRUE(IsStrictPvTerminal(*n, *pv));
  EXPECT_EQ(n.Pos().sfen(), sfen);
  EXPECT_EQ((*pv)[0], mating);
}

// TTの手数は緩い上界で、TT上は長い受けでも実際は数手で詰むことがある。
// AND（4b4a 後）の受け 5b5a は、TTでは99手だが G*5b の1手詰めで終わる。5b6a は証明どおり5手かかる。
// 受けをTTの手数の順に選ぶだけでは 5b5a の2手で終わるが、差し替えれば長い 5b6a の続きを選ぶ。
class FailSafeAuditTest : public FailSafePvTest {
 protected:
  static constexpr const char* kAndSfen = "l4S+R1l/4k4/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL w 3GSP4p 94";

  // 受けのうち `loose` だけTTの手数を `loose_len` に偽り、他は実際に証明して入れる。
  void Prepare(::TestNode& n, const char* loose, std::uint32_t loose_len) {
    n.Pos().set_nodes(&nodes_);
    for (const Move move : MoveList<LEGAL_ALL>{n.Pos()}) {
      n->DoMove(move);
      if (USI::move(move) == loose) {
        tt_.Store(*n, tt::SearchResult::MakeProven(n->OrHand(), MateLen{loose_len}, 0));
      } else {
        core_.PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
        const auto proof = core_.IterativeDeepeningSearch(*n, {});
        core_.PopExpansion();
        EXPECT_EQ(proof.Pn(), 0U);
        tt_.Store(*n, proof);
      }
      n->UndoMove();
    }
  }
};

TEST_F(FailSafeAuditTest, KeepsTtLongestDefenseWithoutAudit) {
  ::TestNode n{kAndSfen, NodeType::kAndNode};
  Prepare(n, "5b5a", 99);
  const auto pv = ConstructFailSafePv(MakeStrictExpander(core_), MakeLocalSearcher(core_), *n, MateLen{100},
                                      kPvStageLimit, /*audit_nodes=*/0);
  ASSERT_TRUE(pv.has_value());
  EXPECT_EQ(pv->size(), 2U);
  EXPECT_EQ(USI::move((*pv)[0]), "5b5a");
}

TEST_F(FailSafeAuditTest, ReplacesDefenseWhoseContinuationIsShort) {
  ::TestNode n{kAndSfen, NodeType::kAndNode};
  Prepare(n, "5b5a", 99);
  const auto sfen = n.Pos().sfen();
  const auto depth = n->GetDepth();

  const auto before = nodes_.load();
  const auto pv = ConstructFailSafePv(MakeStrictExpander(core_), MakeLocalSearcher(core_), *n, MateLen{100});
  ASSERT_TRUE(pv.has_value());
  EXPECT_EQ(USI::move((*pv)[0]), "5b6a");
  EXPECT_GT(pv->size(), 2U);
  std::string error;
  EXPECT_TRUE(ValidatePvSuffix(*n, *pv, &error)) << error;
  EXPECT_TRUE(IsStrictPvTerminal(*n, *pv));
  EXPECT_EQ(n.Pos().sfen(), sfen);
  EXPECT_EQ(n->GetDepth(), depth);
  EXPECT_LT(nodes_.load() - before, kPvStageLimit);
}

TEST_F(FailSafeAuditTest, KeepsDefenseWhenTtLengthIsAccurate) {
  ::TestNode n{kAndSfen, NodeType::kAndNode};
  Prepare(n, "", 0);  // 偽りなし。TTの最長の受けがそのまま最長。
  const auto pv = ConstructFailSafePv(MakeStrictExpander(core_), MakeLocalSearcher(core_), *n, MateLen{6});
  ASSERT_TRUE(pv.has_value());
  EXPECT_EQ(USI::move((*pv)[0]), "5b6a");
  EXPECT_TRUE(ValidatePvSuffix(*n, *pv, nullptr));
}

}  // namespace
}  // namespace komori::search
