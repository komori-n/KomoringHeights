#include <algorithm>
#include <atomic>
#include <cstdint>
#include <limits>
#include <optional>
#include <vector>

#include <gtest/gtest.h>

#include "komori/search/construct/port/proof_cycle_repair.hpp"
#include "komori/search/construct/port/pv_construction_session.hpp"
#include "komori/search/core/search_core.hpp"
#include "test_lib.hpp"

namespace komori::search {

namespace {
constexpr const char* kMateInThree = "l5+R1l/4kS3/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL b 3GSP4p 93";
constexpr const char* kMateInNine = "7k1/9/8R/9/9/9/9/9/K8 b B 1";
}  // namespace

// ResolveMate が失敗した OR で証明し直す処理の、試行の条件と上限を確かめる。
class ResolveFailureReproveTest : public testing::Test {
 protected:
  ResolveFailureReproveTest()
      : monitor_{Span<std::atomic_uint64_t*>{node_counters_},
                 &stop_,
                 /*pv_interval_ms=*/1000,
                 /*time_limit_ms=*/std::numeric_limits<TimePoint>::max(),
                 std::numeric_limits<std::uint64_t>::max(),
                 /*num_threads=*/1},
        core_{monitor_, tt_, root_moves_, 0, false, 1, false} {
    tt_.Resize(16);
  }

  void ProveAndStore(::TestNode& n) {
    n.Pos().set_nodes(&nodes_);
    core_.PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
    const auto proof = core_.IterativeDeepeningSearch(*n, {});
    core_.PopExpansion();
    ASSERT_EQ(proof.Pn(), 0U);
    tt_.Store(*n, proof);
  }

  /// 根から証明の手を2手たどった経路。根より深い局面での失敗を表す。
  std::vector<Move> ProofPath(::TestNode& n) {
    const std::vector<Move> or_children = detail::CollectProofChildren(core_, *n).moves;
    EXPECT_FALSE(or_children.empty());
    n->DoMove(or_children.front());
    const std::vector<Move> and_children = detail::CollectProofChildren(core_, *n).moves;
    n->UndoMove();
    EXPECT_FALSE(and_children.empty());
    return {or_children.front(), and_children.front()};
  }

  std::optional<MateResolution> ResolveOrRecompare(::TestNode& n,
                                                   MateLen max_len,
                                                   PvConstructionSession& session,
                                                   bool require_witness) {
    return core_.resolve_.ResolveMateOrRecompare(*n, max_len, session, require_witness);
  }
  std::optional<MateResolution> ResolveOr(::TestNode& n,
                                          MateLen max_len,
                                          PvConstructionSession& session,
                                          bool require_witness) {
    return core_.resolve_.ResolveMateOr(*n, max_len, session, require_witness);
  }
  std::optional<MateLen> ProvenLen(::TestNode& n, const std::vector<Move>& moves) {
    for (const Move move : moves) {
      n->DoMove(move);
    }
    const auto entry = core_.PvTt().LookupBestEntry(*n, false);
    for (std::size_t i = 0; i < moves.size(); ++i) {
      n->UndoMove();
    }
    return entry && entry->pn == 0 ? std::optional{entry->len} : std::nullopt;
  }
  std::optional<MateResolution> Resolve(::TestNode& n, MateLen max_len, PvConstructionSession& session) {
    return core_.resolve_.ResolveMate(*n, max_len, session);
  }
  void StoreShortOwnProof(::TestNode& n, MateLen max_len, PvConstructionSession& session) {
    core_.resolve_.StoreShortOwnProof(*n, max_len, session);
  }
  void StoreShortAndChildProofs(::TestNode& n,
                                MateLen max_len,
                                std::vector<ResolveCandidate>& candidates,
                                PvConstructionSession& session) {
    core_.resolve_.StoreShortAndChildProofs(*n, max_len, candidates, session);
  }
  std::optional<LookupEntry> EntryAfter(::TestNode& n, Move move) {
    return core_.PvTt().LookupBestEntryAfter(*n, move, false);
  }
  Move OwnPvMove(::TestNode& n) { return core_.LookupOwnPvMove(*n); }
  bool WriteUndoActive() const { return core_.tt_.WriteUndoActive(); }
  bool IsProven(::TestNode& n) {
    const auto entry = core_.PvTt().LookupBestEntry(*n, false);
    return entry && entry->pn == 0;
  }

  std::atomic_uint64_t& nodes_{ResetSearchNodes()};
  NodeCounters node_counters_{&nodes_};
  std::atomic_bool stop_{false};
  tt::TranspositionTable tt_{};
  RootMoves root_moves_{};
  SearchMonitor monitor_;
  SearchCore core_;
};

// 直前 kResolveShortRepetitionDisproofMaxSpan 手以内の祖先千日手を持つ OR が失敗メモに当たったときは、
// nullopt ではなく千日手反証を返す。戻り幅が上限より深いときは nullopt のままにし、
// 既に pn==0 の候補があるときは失敗メモで棄却しない。
TEST_F(ResolveFailureReproveTest, ShortRepetitionDisproofPropagationAndProvenCandidateBypass) {
  auto play_and_check = [&](const std::vector<const char*>& moves, bool store_proven_mate, bool expect_disproof,
                            bool expect_proven) {
    tt_.Clear();
    ::TestNode n{"8k/9/9/9/9/9/9/9/8R w B 1", NodeType::kAndNode};
    n.Pos().set_nodes(&nodes_);
    for (const char* usi : moves) {
      const Move move = USI::to_move(n.Pos(), usi);
      ASSERT_TRUE(n.Pos().pseudo_legal(move) && n.Pos().legal(move)) << usi;
      n->DoMove(move);
    }
    if (store_proven_mate) {
      const Move mate_move = USI::to_move(n.Pos(), "B*3c");
      ASSERT_TRUE(n.Pos().pseudo_legal(mate_move) && n.Pos().legal(mate_move));
      n->DoMove(mate_move);
      ProveAndStore(n);
      n->UndoMove();
    }
    PvConstructionSession session{core_};
    const std::pair<Key, std::uint64_t> key{n->BoardKey(), static_cast<std::uint64_t>(n->OrHand())};
    session.resolve.repetition_or_failures.insert(key);
    const auto result = ResolveOrRecompare(n, MateLen{10}, session, /*require_witness=*/true);
    if (expect_disproof) {
      ASSERT_TRUE(result.has_value());
      EXPECT_EQ(result->update.dn, 0U);
      EXPECT_FALSE(result->has_witness);
    } else if (expect_proven) {
      ASSERT_TRUE(result.has_value());
      EXPECT_EQ(result->update.pn, 0U);
      EXPECT_TRUE(result->has_witness);
    } else {
      EXPECT_FALSE(result.has_value());
    }
    for (std::size_t i = 0; i < moves.size(); ++i) {
      n->UndoMove();
    }
  };

  // depth=3 で 2i1i が depth=0 の祖先へ戻る (戻り幅 3 <= 4): 反証を返す。
  play_and_check({"1a2a", "1i2i", "2a1a"}, /*store_proven_mate=*/false, /*expect_disproof=*/true,
                 /*expect_proven=*/false);
  // 同じ局面でも pn==0 候補があれば失敗メモで打ち切らず詰みを返す。
  play_and_check({"1a2a", "1i2i", "2a1a"}, /*store_proven_mate=*/true, /*expect_disproof=*/false,
                 /*expect_proven=*/true);
  // depth=7 で 2i1i が depth=0 の祖先へ戻る (戻り幅 7 > 4): nullopt のまま。
  play_and_check({"1a2a", "1i2i", "2a3a", "2i3i", "3a2a", "3i2i", "2a1a"}, /*store_proven_mate=*/false,
                 /*expect_disproof=*/false, /*expect_proven=*/false);
}

// 段上限に達した後の失敗も失敗メモに記録し、同じ経路で再び呼ばれたら再計算しない。
// 段上限は ResolveMate の終わりまで戻らないので、再計算しても同じ失敗になる。
TEST_F(ResolveFailureReproveTest, MemoizesFailureAfterRepetitionOrStageBudgetHit) {
  ::TestNode n{"8k/9/9/9/9/9/9/9/8R w B 1", NodeType::kAndNode};
  n.Pos().set_nodes(&nodes_);
  const std::vector<const char*> moves{"1a2a", "1i2i", "2a3a", "2i3i", "3a2a", "3i2i", "2a1a"};
  for (const char* usi : moves) {
    const Move move = USI::to_move(n.Pos(), usi);
    ASSERT_TRUE(n.Pos().pseudo_legal(move) && n.Pos().legal(move)) << usi;
    n->DoMove(move);
  }
  PvConstructionSession session{core_};
  session.resolve.repetition_or_stage_nodes = kPvLargeStageLimit;
  session.stops.Set(PvStopReason::kRepetitionOrStage);

  EXPECT_FALSE(ResolveOr(n, MateLen{10}, session, /*require_witness=*/true).has_value());
  EXPECT_EQ(session.stats.or_calls, 1U);
  EXPECT_EQ(session.stats.or_failure_memo_hits, 0U);

  EXPECT_FALSE(ResolveOr(n, MateLen{10}, session, /*require_witness=*/true).has_value());
  EXPECT_EQ(session.stats.or_calls, 1U);
  EXPECT_EQ(session.stats.or_failure_memo_hits, 1U);
  for (std::size_t i = 0; i < moves.size(); ++i) {
    n->UndoMove();
  }
}

// 上限まで探して詰まなかった千日手候補つき OR は、同じ構築の次の ResolveMate では上限まで探し直さない。
// 探し直すと、縮めた証明を手順に組む最後の ResolveMate が、変わらない局面の失敗だけで PV 全体枠を使い切る。
TEST_F(ResolveFailureReproveTest, DoesNotRespendStageLimitOnRepetitionOrAcrossCalls) {
  ::TestNode n{"3pl3p/1+Pn3+Rr1/8k/3+p5/1K2+p1+B1P/4p1l2/5S1+ll/p+B2PN3/3S1+sSPN w 4P4gn4p 198", NodeType::kAndNode};
  n.Pos().set_nodes(&nodes_);
  // この後の 3d3e は根へ戻る千日手で、ほかの王手の詰みは node 上限までに見つからない。
  const std::vector<const char*> moves{"1c1b", "3e3d", "1b1c"};
  for (const char* usi : moves) {
    const Move move = USI::to_move(n.Pos(), usi);
    ASSERT_TRUE(n.Pos().pseudo_legal(move) && n.Pos().legal(move)) << usi;
    n->DoMove(move);
  }

  PvConstructionSession session{core_};
  const auto spent_nodes = [&] {
    const std::uint64_t start = nodes_.load();
    const auto result = Resolve(n, MateLen{151}, session);
    EXPECT_TRUE(!result.has_value() || !result->has_witness);
    return nodes_.load() - start;
  };
  EXPECT_GE(spent_nodes(), kPvStageLimit);
  EXPECT_LT(spent_nodes(), kPvStageLimit / 2);

  for (std::size_t i = 0; i < moves.size(); ++i) {
    n->UndoMove();
  }
}

// 証明済みの先頭候補の witness が手順中の局面へ戻るときは、その候補を外して他の証明済み候補で手順を返す。
// 外した候補は不詰と確かめていないので、OR の反証にはしない。
TEST_F(ResolveFailureReproveTest, DropsFrontCandidateWhoseWitnessReturnsToPath) {
  ::TestNode n{"8k/9/9/9/9/9/9/9/4R4 w B 1", NodeType::kAndNode};
  n.Pos().set_nodes(&nodes_);
  const auto play = [&](const char* usi) {
    const Move move = USI::to_move(n.Pos(), usi);
    ASSERT_TRUE(n.Pos().pseudo_legal(move) && n.Pos().legal(move)) << usi;
    n->DoMove(move);
  };
  const std::vector<const char*> moves{"1a2a", "5i2i", "2a1a"};
  for (const char* usi : moves) {
    play(usi);
  }

  // 後続の候補 B*3c。先は実際に詰む。
  const Move mate_move = USI::to_move(n.Pos(), "B*3c");
  n->DoMove(mate_move);
  ProveAndStore(n);
  const auto mate_len = ProvenLen(n, {});
  ASSERT_TRUE(mate_len.has_value());
  tt_.StoreProtected(*n, tt::SearchResult::MakeProven(n->OrHand(), *mate_len, 0));
  n->UndoMove();

  // 先頭の候補 2i1i。受けの 1a2a の後は 1i2i で 2 手前の局面(経路上の AND)へ戻るので、witness にできない。
  const MateLen front_len{1};
  ASSERT_LT(front_len, *mate_len);
  play("2i1i");
  tt_.StoreProtected(*n, tt::SearchResult::MakeProven(n->OrHand(), front_len, 0));
  play("1a2a");
  tt_.StoreProtected(*n, tt::SearchResult::MakeProven(n->OrHand(), MateLen{0}, 0, USI::to_move(n.Pos(), "1i2i")));
  n->UndoMove();
  n->UndoMove();

  PvConstructionSession session{core_};
  const auto result = ResolveOr(n, MateLen{10}, session, /*require_witness=*/true);
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->update.pn, 0U);
  EXPECT_NE(result->update.dn, 0U);
  ASSERT_TRUE(result->has_witness);
  EXPECT_EQ(result->witness->GetMove(), mate_move);

  for (std::size_t i = 0; i < moves.size(); ++i) {
    n->UndoMove();
  }
}

// 先頭候補の ResolveMateAnd が失敗しても、次点が証明済みなら次点へ進む。先頭の失敗は失敗メモで再現する。
TEST_F(ResolveFailureReproveTest, FallsThroughToNextProvenCandidateWhenFrontFails) {
  ::TestNode n{kMateInThree, NodeType::kOrNode};
  ProveAndStore(n);
  const std::vector<Move> proof_moves = detail::CollectProofChildren(core_, *n).moves;
  ASSERT_FALSE(proof_moves.empty());
  int faked = 0;
  for (const auto& ext : MovePicker(*n)) {
    const Move move = ext.move;
    if (move == proof_moves.front()) {
      continue;
    }
    n->DoMove(move);
    tt_.StoreProtected(*n, tt::SearchResult::MakeProven(n->OrHand(), MateLen{9}, 0));
    n->UndoMove();
    ++faked;
  }
  ASSERT_GT(faked, 0);
  PvConstructionSession session{core_};
  const auto front_len = ProvenLen(n, {proof_moves.front()});
  ASSERT_TRUE(front_len.has_value());
  n->DoMove(proof_moves.front());
  session.resolve
      .resolve_failures[{n->BoardKey(), static_cast<std::uint64_t>(n->OrHand()), *front_len, true,
                         n->GetNodeType() == NodeType::kOrNode}]
      .emplace_back();
  n->UndoMove();
  const auto result = ResolveOrRecompare(n, MateLen{10}, session, /*require_witness=*/true);
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->update.pn, 0U);
  EXPECT_EQ(session.stats.or_front_and_failures, 1U);
  EXPECT_EQ(session.stats.or_next_candidate_attempts, 1U);
}

// 失敗した先頭候補を外した後に次点が不詰になっても、千日手の候補で OR
// の反証を返さない。外した候補は不詰と確かめていない。
TEST_F(ResolveFailureReproveTest, DoesNotDisproveOrAfterDroppingFailedFrontCandidate) {
  ::TestNode n{"8k/9/9/9/9/9/9/9/8R w B 1", NodeType::kAndNode};
  n.Pos().set_nodes(&nodes_);
  const auto play = [&](const char* usi) {
    const Move move = USI::to_move(n.Pos(), usi);
    ASSERT_TRUE(n.Pos().pseudo_legal(move) && n.Pos().legal(move)) << usi;
    n->DoMove(move);
  };
  // 2i1i は根へ戻る千日手になる。
  const std::vector<const char*> moves{"1a2a", "1i2i", "2a1a"};
  for (const char* usi : moves) {
    play(usi);
  }

  // 斜めの角打ちはどれも実際に詰むが、ResolveMateAnd は失敗メモで失敗させる。
  PvConstructionSession session{core_};
  MateLen drop_len = MateLen::Zero();
  for (const char* usi : {"B*3c", "B*4d", "B*5e", "B*6f", "B*7g", "B*8h", "B*9i"}) {
    play(usi);
    ProveAndStore(n);
    const auto len = ProvenLen(n, {});
    ASSERT_TRUE(len.has_value());
    drop_len = std::max(drop_len, *len);
    session.resolve
        .resolve_failures[{n->BoardKey(), static_cast<std::uint64_t>(n->OrHand()), *len, false,
                           n->GetNodeType() == NodeType::kOrNode}]
        .emplace_back();
    n->UndoMove();
  }

  // 最後に残る証明済みの候補 2i2a。偽の証明を置く。1a2a で飛車を取られて詰まない。
  play("2i2a");
  tt_.Store(*n, tt::SearchResult::MakeProven(n->OrHand(), drop_len + 2, 0));
  n->UndoMove();

  const auto result = ResolveOr(n, MateLen{33}, session, /*require_witness=*/false);
  EXPECT_EQ(session.stats.or_next_candidate_attempts, 7U);
  EXPECT_TRUE(!result.has_value() || result->update.dn != 0);

  for (std::size_t i = 0; i < moves.size(); ++i) {
    n->UndoMove();
  }
}

// pv_move の先が TT に無く葉評価で証明できなくても、短い偽の証明を持つ他の手より先に pv_move を証明して解決する。
TEST_F(ResolveFailureReproveTest, ResolvesOwnPvMoveWithoutChildEntriesFirst) {
  ::TestNode n{kMateInNine, NodeType::kOrNode};
  ProveAndStore(n);
  const auto root_len = ProvenLen(n, {});
  ASSERT_TRUE(root_len.has_value());
  const MateLen len = *root_len;
  const Move pv_move = OwnPvMove(n);
  ASSERT_NE(pv_move, MOVE_NONE);

  tt_.Clear();
  tt_.Store(*n, tt::SearchResult::MakeProven(n->OrHand(), len, 0, pv_move));
  int fakes = 0;
  for (const Move check : MoveList<CHECKS_ALL>{n.Pos()}) {
    if (check == pv_move) {
      continue;
    }
    n->DoMove(check);
    if (const MoveList<LEGAL_ALL> evasions{n.Pos()}; evasions.size() > 0) {
      tt_.Store(*n, tt::SearchResult::MakeProven(n->OrHand(), MateLen{1}, 0, *evasions.begin()));
      ++fakes;
    }
    n->UndoMove();
  }
  ASSERT_GT(fakes, 0);
  ASSERT_FALSE(ProvenLen(n, {pv_move}).has_value());

  PvConstructionSession session{core_};
  const auto result = ResolveOrRecompare(n, len, session, /*require_witness=*/true);
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->update.pn, 0U);
  EXPECT_EQ(session.stats.or_front_and_failures, 0U);
  EXPECT_TRUE(ProvenLen(n, {pv_move}).has_value());
}

// 葉評価 probe が node 上限で打ち切られた手は、同じ OR へ戻っても probe し直さず、打ち切った値を使い回す。
TEST_F(ResolveFailureReproveTest, ReusesLeafProbeCutoffOnRevisit) {
  ::TestNode n{kMateInNine, NodeType::kOrNode};
  n.Pos().set_nodes(&nodes_);
  PvConstructionSession session{core_};
  session.resolve.leaf_probe_node_limit = 1;

  const auto first = ResolveOrRecompare(n, MateLen{9}, session, /*require_witness=*/true);
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(first->update.pn, 0U);
  const std::uint64_t first_cutoffs = session.stats.leaf_probe_cutoffs;
  ASSERT_GT(first_cutoffs, 0U);
  ASSERT_EQ(session.stats.leaf_probe_cutoff_reuses, 0U);

  // 1 回目の主ループが TT で決めた子は probe し直すので、TT を消して全候補を未決着に戻す。
  tt_.Clear();
  const auto second = ResolveOrRecompare(n, MateLen{9}, session, /*require_witness=*/true);
  ASSERT_TRUE(second.has_value());
  EXPECT_EQ(second->update.pn, 0U);
  EXPECT_EQ(second->update.len, first->update.len);
  EXPECT_EQ(session.stats.leaf_probe_cutoffs, first_cutoffs);
  EXPECT_GT(session.stats.leaf_probe_cutoff_reuses, 0U);
}

// TT の自局面の詰みが kResolveShortProofLen より長い OR では、その手数以内の詰みを探して TT に書く。
// 同じ局面では1回だけ探し、自局面の詰みが上限以内なら探さない。
TEST_F(ResolveFailureReproveTest, StoresShortOwnProofOverLongTtProof) {
  ::TestNode n{kMateInNine, NodeType::kOrNode};
  n.Pos().set_nodes(&nodes_);
  const MateLen long_len{99};
  ASSERT_LT(kResolveShortProofLen, long_len);
  tt_.Store(*n, tt::SearchResult::MakeProven(n->OrHand(), long_len, 0));
  ASSERT_EQ(ProvenLen(n, {}), std::optional{long_len});

  PvConstructionSession session{core_};
  StoreShortOwnProof(n, MateLen::MaxLen(), session);
  EXPECT_EQ(session.resolve.short_proof_stats.attempts, 1U);
  EXPECT_EQ(session.resolve.short_proof_stats.proven, 1U);
  const auto len = ProvenLen(n, {});
  ASSERT_TRUE(len.has_value());
  EXPECT_LE(*len, kResolveShortProofLen);

  StoreShortOwnProof(n, MateLen::MaxLen(), session);
  EXPECT_EQ(session.resolve.short_proof_stats.attempts, 1U);

  PvConstructionSession next_session{core_};
  StoreShortOwnProof(n, MateLen::MaxLen(), next_session);
  EXPECT_EQ(next_session.resolve.short_proof_stats.attempts, 0U);
}

// AND の受けの TT の詰みが AND の手数上限より長いときは、上限以内の詰みを探して TT と候補を更新する。
// 同じ受けの局面では1回だけ探し、上限以内の受けは探さない。
TEST_F(ResolveFailureReproveTest, StoresShortAndChildProofOverAndBound) {
  ::TestNode n{kMateInNine, NodeType::kOrNode};
  n.Pos().set_nodes(&nodes_);
  ProveAndStore(n);
  const std::vector<Move> path = ProofPath(n);
  n->DoMove(path[0]);
  const Move reply = path[1];
  const auto short_entry = EntryAfter(n, reply);
  ASSERT_TRUE(short_entry.has_value());
  ASSERT_EQ(short_entry->pn, 0U);
  const MateLen and_len = short_entry->len + 1;

  // 短い証明を消し、受けの後の OR に長い証明だけを残す。
  tt_.Clear();
  const MateLen long_len{99};
  n->DoMove(reply);
  tt_.Store(*n, tt::SearchResult::MakeProven(n->OrHand(), long_len, 0));
  n->UndoMove();
  ResolveCandidate candidate{};
  candidate.move = reply;
  candidate.lookup = *EntryAfter(n, reply);
  ASSERT_EQ(candidate.lookup.len, long_len);
  std::vector<ResolveCandidate> candidates{candidate};

  PvConstructionSession session{core_};
  StoreShortAndChildProofs(n, and_len, candidates, session);
  EXPECT_EQ(session.resolve.short_and_child_proof_stats.attempts, 1U);
  EXPECT_EQ(session.resolve.short_and_child_proof_stats.proven, 1U);
  EXPECT_LT(candidates.front().lookup.len, and_len);
  const auto stored = EntryAfter(n, reply);
  ASSERT_TRUE(stored.has_value());
  EXPECT_LT(stored->len, and_len);

  candidates.front().lookup.len = long_len;
  StoreShortAndChildProofs(n, and_len, candidates, session);
  EXPECT_EQ(session.resolve.short_and_child_proof_stats.attempts, 1U);

  PvConstructionSession next_session{core_};
  candidates.front().lookup = *stored;
  StoreShortAndChildProofs(n, and_len, candidates, next_session);
  EXPECT_EQ(next_session.resolve.short_and_child_proof_stats.attempts, 0U);
}

}  // namespace komori::search
