#include <cstdint>
#include <limits>
#include <string_view>

#include "search/search_core_pv_finalization_fixture.hpp"

namespace komori::search {
namespace {

// 9e の龍が 9e5e -> 5b4c -> 5e5b と 9e9b -> 5b4c -> 9b5b の 2 経路で同じ子局面(4c 玉、5b 龍)へ合流する。
constexpr const char* kTranspositionRootSfen = "9/4k4/9/9/+R8/9/9/9/K8 b - 1";

ResolveCandidate MakeProvenCandidate(const Node& n, std::string_view usi_move, MateLen len) {
  ResolveCandidate candidate{};
  candidate.move = USI::to_move(n.Pos(), std::string{usi_move});
  candidate.lookup.pn = 0;
  candidate.lookup.dn = kInfinitePnDn;
  candidate.lookup.len = len;
  return candidate;
}

}  // namespace

// 子の TT 読み直しと fallback の ResolveMate がどちらも失敗した子は、別経路から再び読み直さない。
TEST_F(SearchCorePvFinalizationTest, TtWitnessThroughFailuresSkipsFailedChildFromAnotherPath) {
  TestNode path1{kTranspositionRootSfen, NodeType::kOrNode};
  path1->DoMove(USI::to_move(path1->Pos(), "9e5e"));
  path1->DoMove(USI::to_move(path1->Pos(), "5b4c"));
  ResolveCandidate cand1 = MakeProvenCandidate(*path1, "5e5b", MateLen{4});

  TestNode path2{kTranspositionRootSfen, NodeType::kOrNode};
  path2->DoMove(USI::to_move(path2->Pos(), "9e9b"));
  path2->DoMove(USI::to_move(path2->Pos(), "5b4c"));
  ResolveCandidate cand2 = MakeProvenCandidate(*path2, "9b5b", MateLen{4});

  ASSERT_NE(path1->GetPathKey(), path2->GetPathKey());
  ASSERT_EQ(path1->BoardKeyAfter(cand1.move), path2->BoardKeyAfter(cand2.move));
  ASSERT_EQ(path1->OrHandAfter(cand1.move), path2->OrHandAfter(cand2.move));

  PvConstructionSession session{*core_};

  EXPECT_FALSE(ReadPvWitnessThroughCandidate(*path1, cand1, session));
  EXPECT_TRUE(cand1.witness_missing);
  EXPECT_FALSE(cand1.has_witness);
  EXPECT_EQ(session.stats.tt_witness_through_failure_hits, 0U);
  EXPECT_EQ(session.stats.tt_witness_materializations, 1U);
  EXPECT_GT(session.stats.tt_witness_read_calls, 0U);
  EXPECT_GT(session.stats.and_calls, 0U);
  EXPECT_EQ(session.tt_witness_through_failures.size(), 1U);

  const std::uint64_t reads_after_first = session.stats.tt_witness_read_calls;
  const std::uint64_t and_calls_after_first = session.stats.and_calls;

  EXPECT_FALSE(ReadPvWitnessThroughCandidate(*path2, cand2, session));
  EXPECT_TRUE(cand2.witness_missing);
  EXPECT_FALSE(cand2.has_witness);
  EXPECT_EQ(session.stats.tt_witness_through_failure_hits, 1U);
  EXPECT_EQ(session.stats.tt_witness_materializations, 1U);
  EXPECT_EQ(session.stats.tt_witness_read_calls, reads_after_first);
  EXPECT_EQ(session.stats.and_calls, and_calls_after_first);
  EXPECT_EQ(session.tt_witness_through_failures.size(), 1U);
}

// 停止要求で失敗した子は tt_witness_through_failures に記録しない。
TEST_F(SearchCorePvFinalizationTest, TtWitnessThroughFailuresSkipsRecordingOnStop) {
  // 1. 局所停止(PvWorkBudget)では記録せず、停止解除後に別経路から読み直せる。
  {
    TestNode path1{kTranspositionRootSfen, NodeType::kOrNode};
    path1->DoMove(USI::to_move(path1->Pos(), "9e5e"));
    path1->DoMove(USI::to_move(path1->Pos(), "5b4c"));
    ResolveCandidate cand1 = MakeProvenCandidate(*path1, "5e5b", MateLen{4});

    TestNode path2{kTranspositionRootSfen, NodeType::kOrNode};
    path2->DoMove(USI::to_move(path2->Pos(), "9e9b"));
    path2->DoMove(USI::to_move(path2->Pos(), "5b4c"));
    ResolveCandidate cand2 = MakeProvenCandidate(*path2, "9b5b", MateLen{4});

    PvConstructionSession session{*core_};
    {
      PvWorkBudget::Scope work{monitor_.NodeCount()};
      work.Settings().Default(PvLimit::kPvNodes, 0);
      ASSERT_TRUE(core_->ShouldStop());

      EXPECT_FALSE(ReadPvWitnessThroughCandidate(*path1, cand1, session));
      EXPECT_TRUE(cand1.witness_missing);
      EXPECT_FALSE(cand1.has_witness);
      EXPECT_TRUE(session.tt_witness_through_failures.empty());
      EXPECT_EQ(session.stats.tt_witness_through_failure_hits, 0U);
    }

    ASSERT_FALSE(core_->ShouldStop());
    EXPECT_FALSE(ReadPvWitnessThroughCandidate(*path2, cand2, session));
    EXPECT_TRUE(cand2.witness_missing);
    EXPECT_EQ(session.stats.tt_witness_through_failure_hits, 0U);
    EXPECT_EQ(session.stats.tt_witness_materializations, 2U);
    EXPECT_GT(session.stats.and_calls, 0U);
    EXPECT_EQ(session.tt_witness_through_failures.size(), 1U);
  }

  // 2. 共有の外部停止(Threads.stop)でも記録しない。
  {
    TestNode path1{kTranspositionRootSfen, NodeType::kOrNode};
    path1->DoMove(USI::to_move(path1->Pos(), "9e5e"));
    path1->DoMove(USI::to_move(path1->Pos(), "5b4c"));
    ResolveCandidate cand1 = MakeProvenCandidate(*path1, "5e5b", MateLen{4});

    PvConstructionSession session{*core_};
    stop_.store(true);
    ASSERT_TRUE(monitor_.ShouldStop(0, true));
    ASSERT_TRUE(core_->ShouldStop());

    EXPECT_FALSE(ReadPvWitnessThroughCandidate(*path1, cand1, session));
    EXPECT_TRUE(cand1.witness_missing);
    EXPECT_FALSE(cand1.has_witness);
    EXPECT_TRUE(session.tt_witness_through_failures.empty());
    EXPECT_EQ(session.stats.tt_witness_through_failure_hits, 0U);
  }
}

// TT 読み直し予算や ResolveMate 呼出し予算の枯渇で失敗した子は記録せず、予算回復後に別経路から読み直せる。
TEST_F(SearchCorePvFinalizationTest, TtWitnessThroughFailuresSkipsRecordingOnBudgetExhaustion) {
  // 1. TT 読み直し予算切れ (tt_witness_read_limit)
  {
    TestNode path1{kTranspositionRootSfen, NodeType::kOrNode};
    path1->DoMove(USI::to_move(path1->Pos(), "9e5e"));
    path1->DoMove(USI::to_move(path1->Pos(), "5b4c"));
    ResolveCandidate cand1 = MakeProvenCandidate(*path1, "5e5b", MateLen{4});

    TestNode path2{kTranspositionRootSfen, NodeType::kOrNode};
    path2->DoMove(USI::to_move(path2->Pos(), "9e9b"));
    path2->DoMove(USI::to_move(path2->Pos(), "5b4c"));
    ResolveCandidate cand2 = MakeProvenCandidate(*path2, "9b5b", MateLen{4});

    PvConstructionSession session{*core_};
    session.tt_witness_read_limit = 0;

    EXPECT_FALSE(ReadPvWitnessThroughCandidate(*path1, cand1, session));
    EXPECT_TRUE(cand1.witness_missing);
    EXPECT_TRUE(session.stops.Has(PvStopReason::kTtWitnessReads));
    EXPECT_TRUE(session.tt_witness_through_failures.empty());

    session.tt_witness_read_limit = std::numeric_limits<std::uint64_t>::max();
    session.stops.Set(PvStopReason::kTtWitnessReads, false);

    EXPECT_FALSE(ReadPvWitnessThroughCandidate(*path2, cand2, session));
    EXPECT_TRUE(cand2.witness_missing);
    EXPECT_EQ(session.stats.tt_witness_through_failure_hits, 0U);
    EXPECT_EQ(session.stats.tt_witness_materializations, 2U);
    EXPECT_GT(session.stats.tt_witness_read_calls, 0U);
    EXPECT_GT(session.stats.and_calls, 0U);
    EXPECT_EQ(session.tt_witness_through_failures.size(), 1U);
  }

  // 2. fallback の ResolveMate 呼出し予算切れ (resolve_mate_call_limit)
  {
    TestNode path1{kTranspositionRootSfen, NodeType::kOrNode};
    path1->DoMove(USI::to_move(path1->Pos(), "9e5e"));
    path1->DoMove(USI::to_move(path1->Pos(), "5b4c"));
    ResolveCandidate cand1 = MakeProvenCandidate(*path1, "5e5b", MateLen{4});

    TestNode path2{kTranspositionRootSfen, NodeType::kOrNode};
    path2->DoMove(USI::to_move(path2->Pos(), "9e9b"));
    path2->DoMove(USI::to_move(path2->Pos(), "5b4c"));
    ResolveCandidate cand2 = MakeProvenCandidate(*path2, "9b5b", MateLen{4});

    PvConstructionSession session{*core_};
    session.resolve_mate_call_limit = 0;

    EXPECT_FALSE(ReadPvWitnessThroughCandidate(*path1, cand1, session));
    EXPECT_TRUE(cand1.witness_missing);
    EXPECT_GT(session.stats.tt_witness_read_calls, 0U);
    EXPECT_TRUE(session.stops.Has(PvStopReason::kResolveMateCalls));
    EXPECT_TRUE(session.tt_witness_through_failures.empty());

    session.resolve_mate_call_limit = std::numeric_limits<std::uint64_t>::max();
    session.stops.Set(PvStopReason::kResolveMateCalls, false);
    const std::uint64_t reads_after_first = session.stats.tt_witness_read_calls;

    EXPECT_FALSE(ReadPvWitnessThroughCandidate(*path2, cand2, session));
    EXPECT_TRUE(cand2.witness_missing);
    EXPECT_EQ(session.stats.tt_witness_through_failure_hits, 0U);
    EXPECT_EQ(session.stats.tt_witness_materializations, 2U);
    EXPECT_GT(session.stats.tt_witness_read_calls, reads_after_first);
    EXPECT_GT(session.stats.and_calls, 0U);
    EXPECT_EQ(session.tt_witness_through_failures.size(), 1U);
  }
}

}  // namespace komori::search
