#include "komori/search/construct/port/proof_cycle_repair.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <usi.h>

#include "komori/search/core/search_core.hpp"
#include "komori/search/params/engine_option.hpp"
#include "komori/search/pv/fail_safe_pv.hpp"
#include "komori/search/pv/rule/validation.hpp"
#include "test_lib.hpp"

namespace komori::search {
namespace {

constexpr const char* kMateInThree = "l5+R1l/4kS3/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL b 3GSP4p 93";
/// 最短9手詰め（`search_core_depth_limit_mark_test.cpp` と同じ局面）
constexpr const char* kMateInNine = "7k1/9/8R/9/9/9/9/9/K8 b B 1";
/// 詰まない局面。飛車の段だけが `kMateInNine` と違う
constexpr const char* kNotMate = "7k1/9/9/9/9/9/9/9/8R b B 1";
/// 詰まない局面。`kNotMate` は角を打つと5手で詰む（lazy walk は緩めた上限で証明し直して見つける）ので、
/// 持駒を除く。
constexpr const char* kNotMateNoHand = "7k1/9/9/9/9/9/9/9/8R b - 1";
/// 1eの香の王手に、玉方が1b・1c・1dへ歩か金を合駒する局面。G*1c の後だけは1手詰めでない（金が1bを守る）
constexpr const char* kHiddenInterposition = "8k/6S2/7G1/7N1/8L/9/9/9/K8 w gp 1";

class ProofRepairTest : public testing::Test {
 protected:
  ProofRepairTest()
      : monitor_{Span<std::atomic_uint64_t*>{node_counters_},
                 &stop_,
                 /*tt_capacity=*/1,
                 /*pv_interval_ms=*/1000,
                 /*time_limit_ms=*/std::numeric_limits<TimePoint>::max(),
                 std::numeric_limits<std::uint64_t>::max(),
                 /*num_threads=*/1},
        core_{monitor_, tt_, root_moves_, 0, false, false, 1, false} {
    tt_.Resize(16);
  }

  MateLen ProveAndStore(::TestNode& n) {
    n.Pos().set_nodes(&nodes_);
    core_.PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
    const auto proof = core_.IterativeDeepeningSearch(*n, {});
    core_.PopExpansion();
    EXPECT_EQ(proof.Pn(), 0U);
    tt_.Store(*n, proof);
    return proof.GetProvenData().len;
  }

  /// 現局面に、子の証明と無関係な詰みの証明を入れる。
  void StoreProven(::TestNode& n, std::uint32_t len) {
    tt_.Store(*n, tt::SearchResult::MakeProven(n->OrHand(), MateLen{len}, 0));
  }

  /// 現局面（AND）の受けをすべて詰みとして入れる。`longest` だけを最長にする。
  void StoreEvasions(::TestNode& n, Move longest, std::uint32_t len) {
    for (const Move move : MoveList<LEGAL_ALL>{n.Pos()}) {
      n->DoMove(move);
      StoreProven(n, move == longest ? len : 1);
      n->UndoMove();
    }
  }

  /**
   * @brief X -(1{r}2{r})-> Z -(2a1a)-> P -(2{r}1{r})-> Y -(1a2a)-> X の循環を、短い詰みとしてTTに入れる。
   *
   * `rank` は X の飛車の段。Z と Y の受けは、循環の手以外も偽の詰みとして入れるので、子の証明が無い局面も含む。
   */
  void StoreCycle(::TestNode& n, char rank) {
    n.Pos().set_nodes(&nodes_);
    const auto usi_move = [&](std::string text) { return USI::to_move(n.Pos(), text); };
    const std::string from{'1', rank};
    const std::string to{'2', rank};
    StoreProven(n, 9);  // X
    n->DoMove(usi_move(from + to));
    StoreProven(n, 2);  // Z
    StoreEvasions(n, usi_move("2a1a"), 1);
    n->DoMove(usi_move("2a1a"));
    StoreProven(n, 1);  // P
    n->DoMove(usi_move(to + from));
    StoreProven(n, 2);  // Y
    StoreEvasions(n, usi_move("1a2a"), 1);
    n->UndoMove();
    n->UndoMove();
    n->UndoMove();
  }

  /// 証明済みの根から PV の深さ2のOR局面の子の証明を全て取り除き、その局面自身には偽の短い詰みを置く。
  /// 置いた局面への2手を返す。
  std::pair<Move, Move> MakeHoleAtDepthTwo(::TestNode& n) {
    const auto pv = ConstructFailSafePv(MakeStrictExpander(core_), MakeLocalSearcher(core_), *n,
                                        MateLen{kMaxDepthFromRoot - 1}, /*repair_nodes=*/0);
    EXPECT_TRUE(pv.has_value() && pv->size() >= 4U);
    const Move m0 = (*pv)[0];
    const Move m1 = (*pv)[1];
    n->DoMove(m0);
    n->DoMove(m1);
    for (const Move check : MoveList<CHECKS_ALL>{n.Pos()}) {
      n->DoMove(check);
      core_.InvalidateTtProven(*n);
      n->UndoMove();
    }
    core_.InvalidateTtProven(*n);
    StoreProven(n, 3);
    n->UndoMove();
    n->UndoMove();
    return {m0, m1};
  }

  /// 空きslotを埋め、通常TTの使用率をGCが要る量にする。既存のentryは残す。
  void FillRegularTableForGc() {
    auto& regular = tt_.GetRegularTable();
    auto p = regular.PointerOf(0);
    const std::size_t fill_end = regular.Capacity() / 5 * 4;
    for (std::size_t i = 0; i < fill_end; ++i, ++p) {
      if (p->IsNull()) {
        p->Init(static_cast<Key>(i + 1) * 0x9e37'79b9'7f4a'7c15ULL, HAND_ZERO, 0);
      }
    }
    ASSERT_GE(regular.CalculateHashRate(), kExecuteGcHashRate);
    core_.EnableSingleThreadReplayGc();
    // 使用率の確認は間引かれるので、最初のGC判定で確認させる。
    monitor_.RewindNextHashfullCheck(std::numeric_limits<std::uint64_t>::max());
    auto snapshot = monitor_.ToSnapshot();
    snapshot.hashfull.skip = 1;
    monitor_.Restore(snapshot);
  }

  std::atomic_uint64_t& nodes_{ResetSearchNodes()};
  NodeCounters node_counters_{&nodes_};
  std::atomic_bool stop_{false};
  tt::TranspositionTable tt_{};
  RootMoves root_moves_{};
  SearchMonitor monitor_;
  SearchCore core_;
};

// 健全な証明は、探索も証明の削除もせずにたどる。
TEST_F(ProofRepairTest, SoundProofIsLeftUntouched) {
  ::TestNode n{kMateInThree, NodeType::kOrNode};
  const auto len = ProveAndStore(n);
  const auto sfen = n.Pos().sfen();
  const auto depth = n->GetDepth();

  std::optional<MovesFromRoot> pv;
  const auto stats = RepairUnsoundProofs(core_, *n, len, {}, &pv);
  ASSERT_TRUE(pv.has_value()) << stats.walk_stop;
  EXPECT_EQ(pv->size(), len.Len());
  EXPECT_EQ(stats.reproved, 0U);
  EXPECT_EQ(stats.invalidated, 0U);
  EXPECT_EQ(stats.search_nodes, 0U);
  EXPECT_FALSE(stats.truncated);
  EXPECT_GT(stats.states_visited, 1U);
  EXPECT_EQ(n.Pos().sfen(), sfen);
  EXPECT_EQ(n->GetDepth(), depth);
}

// 自局面の pv_move の先がたどれなければ、ORは残りの子から詰む別の王手を選ぶ。
TEST_F(ProofRepairTest, FallsBackToRemainingChildrenWhenPvMoveIsUnsound) {
  ::TestNode n{kMateInThree, NodeType::kOrNode};
  const auto len = ProveAndStore(n);
  const Move pv_move = core_.LookupOwnPvMove(*n);
  ASSERT_NE(pv_move, MOVE_NONE);
  Move bad = MOVE_NONE;
  for (const Move check : MoveList<CHECKS_ALL>{n.Pos()}) {
    if (check == pv_move) {
      continue;
    }
    n->DoMove(check);
    bool all_mate = true;
    for (const Move evasion : MoveList<LEGAL_ALL>{n.Pos()}) {
      n->DoMove(evasion);
      all_mate = all_mate && FindMateInOneNearFirst(*n) != MOVE_NONE;
      n->UndoMove();
    }
    n->UndoMove();
    if (!all_mate) {
      bad = check;
      break;
    }
  }
  ASSERT_NE(bad, MOVE_NONE);
  n.Pos().set_nodes(&nodes_);
  n->DoMove(bad);
  StoreProven(n, 2);
  StoreEvasions(n, MOVE_NONE, 1);
  n->UndoMove();
  tt_.Store(*n, tt::SearchResult::MakeProven(n->OrHand(), len, 0, bad));
  ASSERT_EQ(core_.LookupOwnPvMove(*n), bad);

  std::optional<MovesFromRoot> pv;
  const auto stats = RepairUnsoundProofs(core_, *n, len, {}, &pv);
  ASSERT_TRUE(pv.has_value()) << stats.walk_stop;
  EXPECT_NE((*pv)[0], bad);
  EXPECT_TRUE(IsStrictPvTerminal(*n, *pv));
}

// GCで玉方局面の証明が消えても、ORの自局面の証明の pv_move を、受けの後のORの証明から組み立てた証明済みの子として
// 先頭に集める。
TEST_F(ProofRepairTest, CollectsOwnPvMoveWhenAndProofIsMissing) {
  ::TestNode n{kMateInNine, NodeType::kOrNode};
  ProveAndStore(n);
  const Move pv_move = core_.LookupOwnPvMove(*n);
  ASSERT_NE(pv_move, MOVE_NONE);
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
  const auto sfen = n.Pos().sfen();

  const auto children = detail::CollectProofChildren(core_, *n, *core_.LookupOwnProvenLen(*n));
  EXPECT_FALSE(children.broken);
  ASSERT_FALSE(children.moves.empty());
  EXPECT_EQ(children.moves.front(), pv_move);
  EXPECT_EQ(n.Pos().sfen(), sfen);
}

// ANDの子のORに上限より長い証明しか無くても、1手詰めなら健全な子とみなす。
TEST_F(ProofRepairTest, AndChildWithLongTtProofButMateInOneIsSound) {
  ::TestNode n{kMateInThree, NodeType::kOrNode};
  const Move mate_move = USI::to_move(n.Pos(), "3a4a");
  ASSERT_NE(mate_move, MOVE_NONE);
  n->DoMove(mate_move);
  for (const Move evasion : MoveList<LEGAL_ALL>{n.Pos()}) {
    n->DoMove(evasion);
    StoreProven(n, 9);
    n->UndoMove();
  }
  const auto sfen = n.Pos().sfen();

  const auto children = detail::CollectProofChildren(core_, *n, MateLen{2});
  EXPECT_FALSE(children.broken);
  EXPECT_EQ(children.proven, MoveList<LEGAL_ALL>{n.Pos()}.size());
  EXPECT_EQ(n.Pos().sfen(), sfen);
  n->UndoMove();
}

// 上限1手のORは、証明の無い王手を子に集めず、1手詰めの手だけを証明済みの子にする。
TEST_F(ProofRepairTest, OrWithBoundOneCollectsOnlyMateInOne) {
  ::TestNode n{kMateInThree, NodeType::kOrNode};
  n->DoMove(USI::to_move(n.Pos(), "3a4a"));
  n->DoMove(*MoveList<LEGAL_ALL>{n.Pos()}.begin());
  ASSERT_GT(MoveList<CHECKS_ALL>{n.Pos()}.size(), 1U);
  const Move mate_in_one = FindMateInOneNearFirst(*n);
  ASSERT_NE(mate_in_one, MOVE_NONE);

  const auto children = detail::CollectProofChildren(core_, *n, MateLen{1});
  EXPECT_FALSE(children.broken);
  EXPECT_EQ(children.proven, 1U);
  EXPECT_EQ(children.moves, std::vector<Move>{mate_in_one});
  n->UndoMove();
  n->UndoMove();
}

// ANDは、遅延展開が一覧に出していない合駒も調べる。1c・1dの合駒は1つの遅延展開の列で、先頭の P*1c は
// TTに無くても1手詰め（2c1b）なので健全とみなす。後の G*1c は1手詰めでなく証明も無いので、ANDは健全でない。
TEST_F(ProofRepairTest, AndChecksInterpositionHiddenByLazyExpansion) {
  ::TestNode n{kHiddenInterposition, NodeType::kAndNode};
  const Move hidden = USI::to_move(n.Pos(), "G*1c");
  ASSERT_NE(hidden, MOVE_NONE);
  n->DoMove(hidden);
  ASSERT_EQ(FindMateInOneNearFirst(*n), MOVE_NONE);
  n->UndoMove();

  const auto children = detail::CollectProofChildren(core_, *n, MateLen{2});
  EXPECT_TRUE(children.broken);
}

// 一覧に出ていない合駒も、証明か1手詰めがあれば健全な子として集める。
TEST_F(ProofRepairTest, AndCollectsAllInterpositions) {
  ::TestNode n{kHiddenInterposition, NodeType::kAndNode};
  n->DoMove(USI::to_move(n.Pos(), "G*1c"));
  StoreProven(n, 1);
  n->UndoMove();

  const auto children = detail::CollectProofChildren(core_, *n, MateLen{2});
  EXPECT_FALSE(children.broken);
  EXPECT_EQ(children.moves.size(), MoveList<LEGAL_ALL>{n.Pos()}.size());
}

// 上限1のORは、TTに1手の証明があっても1手詰めでなければ壊れている。
TEST_F(ProofRepairTest, OrWithBoundOneIsBrokenWithoutMateInOne) {
  ::TestNode n{kHiddenInterposition, NodeType::kAndNode};
  n->DoMove(USI::to_move(n.Pos(), "G*1c"));
  StoreProven(n, 1);
  EXPECT_TRUE(detail::CollectProofChildren(core_, *n, MateLen{1}).broken);
  n->UndoMove();
}

// ORは自局面の手数より1手以上短い証明の子だけを使う。偽の循環 X→Z→P→Y→X の P（1手詰め）は、2手詰めの Y を
// 子に使わないので、経路の X へ戻る手を集めない。
TEST_F(ProofRepairTest, LengthRuleSkipsChildReturningToPath) {
  ::TestNode n{kMateInNine, NodeType::kOrNode};
  ProveAndStore(n);
  StoreCycle(n, 'c');
  n->DoMove(USI::to_move(n.Pos(), "1c2c"));
  n->DoMove(USI::to_move(n.Pos(), "2a1a"));
  const Move to_y = USI::to_move(n.Pos(), "2c1c");
  const auto contains = [&](const detail::ProofChildren& children) {
    return std::find(children.moves.begin(), children.moves.end(), to_y) != children.moves.end();
  };
  EXPECT_TRUE(contains(detail::CollectProofChildren(core_, *n, MateLen{3})));
  EXPECT_FALSE(contains(detail::CollectProofChildren(core_, *n, *core_.LookupOwnProvenLen(*n))));
  n->UndoMove();
  n->UndoMove();
}

// 偽の循環の証明があっても、それを通らない最短の手順を作る。ORは手数の最も短い子、ANDは手数の最も長い子を選ぶので、
// 各ORの局面からの残りの手数はその局面の証明の手数を超えない。
TEST_F(ProofRepairTest, WalksSoundProofAfterRepair) {
  ::TestNode n{kMateInNine, NodeType::kOrNode};
  ProveAndStore(n);
  StoreCycle(n, 'c');
  const auto sfen = n.Pos().sfen();

  std::optional<MovesFromRoot> pv;
  const auto stats = RepairUnsoundProofs(core_, *n, MateLen{kMaxDepthFromRoot - 1}, {}, &pv);
  ASSERT_TRUE(stats.root_sound);
  ASSERT_TRUE(pv.has_value());
  EXPECT_EQ(stats.walk_len, pv->size());
  EXPECT_TRUE(stats.walk_stop.empty());
  EXPECT_EQ(n.Pos().sfen(), sfen);
  std::string error;
  EXPECT_TRUE(ValidatePvSuffix(*n, *pv, &error)) << error;  // 同じ局面を2度通る手順は "loop" で落ちる
  EXPECT_TRUE(IsStrictPvTerminal(*n, *pv));
  EXPECT_EQ(pv->size(), 9U);

  for (std::size_t ply = 0; ply < pv->size(); ++ply) {
    const std::size_t remaining = pv->size() - ply;
    if (n->GetNodeType() == NodeType::kOrNode) {
      // 緩めて証明し直した根の証明は最短より長いことがあり、その先のORを短縮すると手順のほうが短くなる。
      const auto own = core_.LookupOwnProvenLen(*n);
      ASSERT_TRUE(own.has_value()) << "ply=" << ply;
      EXPECT_LE(remaining, own->Len()) << "ply=" << ply;
    } else {
      // ANDは、受けの後の証明の手数が最も長い子を選ぶ。
      std::uint32_t longest = 0;
      for (const Move evasion : MoveList<LEGAL_ALL>{n.Pos()}) {
        n->DoMove(evasion);
        longest = std::max(longest, core_.LookupOwnProvenLen(*n).value_or(MateLen::Zero()).Len());
        n->UndoMove();
      }
      EXPECT_EQ(longest + 1, remaining) << "ply=" << ply;
    }
    n->DoMove((*pv)[ply]);
  }
  for (std::size_t ply = 0; ply < pv->size(); ++ply) {
    n->UndoMove();
  }
}

// ANDは、TTの上限が長いだけで実際には短く詰む受け（取られるだけの合駒の形）を選ばず、たどった手数の長い受けを選ぶ。
TEST_F(ProofRepairTest, WalkAvoidsReplyWithInflatedBound) {
  ::TestNode n{kMateInNine, NodeType::kOrNode};
  ProveAndStore(n);
  std::optional<MovesFromRoot> exact_pv;
  ASSERT_TRUE(RepairUnsoundProofs(core_, *n, MateLen{kMaxDepthFromRoot - 1}, {}, &exact_pv).root_sound);
  ASSERT_TRUE(exact_pv.has_value() && exact_pv->size() >= 3U);

  // 1手目の後のANDで、証明の最も短い受けの後に、どの受けの証明より長い上限を置く。根の上限はそれより長くする。
  n->DoMove((*exact_pv)[0]);
  Move trap = MOVE_NONE;
  std::uint32_t trap_len = 0;
  for (const Move evasion : MoveList<LEGAL_ALL>{n.Pos()}) {
    n->DoMove(evasion);
    const auto len = core_.LookupOwnProvenLen(*n);
    n->UndoMove();
    ASSERT_TRUE(len.has_value());
    if (trap == MOVE_NONE || len->Len() < trap_len) {
      trap = evasion;
      trap_len = len->Len();
    }
  }
  ASSERT_NE(trap, (*exact_pv)[1]);
  n->DoMove(trap);
  core_.InvalidateTtProven(*n);
  StoreProven(n, 19);
  n->UndoMove();
  n->UndoMove();
  core_.InvalidateTtProven(*n);
  StoreProven(n, 21);

  std::optional<MovesFromRoot> pv;
  const auto stats = RepairUnsoundProofs(core_, *n, MateLen{kMaxDepthFromRoot - 1}, {}, &pv);
  ASSERT_TRUE(stats.root_sound);
  ASSERT_TRUE(pv.has_value());
  ASSERT_GE(pv->size(), 2U);
  EXPECT_EQ((*pv)[0], (*exact_pv)[0]);
  EXPECT_NE((*pv)[1], trap);
  EXPECT_EQ(pv->size(), exact_pv->size());
  EXPECT_GT(stats.walk_lookahead_states, 0U);
}

// 根の証明が最短より長くても、手順は最短の詰みになる。
TEST_F(ProofRepairTest, LazyWalkShortensLongProofOnPv) {
  ::TestNode n{kMateInThree, NodeType::kOrNode};
  const auto len = ProveAndStore(n);
  // 主探索は最短の3手詰めでなく、より長い詰みを証明する。
  ASSERT_GT(len, MateLen{3});
  ASSERT_LE(len, ProofRepairLimits{}.shorten_len);
  ASSERT_LT(len, ProofRepairLimits{}.shorten_min_root_len);
  const auto sfen = n.Pos().sfen();

  ProofRepairLimits limits;
  limits.shorten_min_root_len = MateLen::Zero();
  std::optional<MovesFromRoot> pv;
  const auto stats = RepairUnsoundProofs(core_, *n, len, limits, &pv);
  ASSERT_TRUE(pv.has_value()) << stats.walk_stop;
  EXPECT_EQ(pv->size(), 3U);
  EXPECT_GT(stats.shortened, 0U);
  EXPECT_GT(stats.shorten_nodes, 0U);
  EXPECT_EQ(core_.LookupOwnProvenLen(*n), MateLen{3});
  EXPECT_EQ(n.Pos().sfen(), sfen);
  std::string error;
  EXPECT_TRUE(ValidatePvSuffix(*n, *pv, &error)) << error;
  EXPECT_TRUE(IsStrictPvTerminal(*n, *pv));
}

// 主探索の証明が無駄合を手数に数えて長くても、手順の末尾はメモ定義の短い詰みになる。
// short1000 #307。メモ定義では7手で詰むが、無駄合も数える手数では9手の証明になる。
TEST_F(ProofRepairTest, LazyWalkShortensTailByMemoDefinition) {
  ::TestNode n{"4+R4/9/9/9/5+B3/9/5G3/9/6Sk1 b rb3g3s4n4l18p 1", NodeType::kOrNode};
  const auto len = ProveAndStore(n);
  ASSERT_GE(len, MateLen{9});

  ProofRepairLimits limits;
  limits.shorten_min_root_len = MateLen::Zero();
  std::optional<MovesFromRoot> pv;
  const auto stats = RepairUnsoundProofs(core_, *n, len, limits, &pv);
  ASSERT_TRUE(pv.has_value()) << stats.walk_stop;
  EXPECT_EQ(pv->size(), 7U);
  EXPECT_EQ(stats.memo_tail_shortened, 2U);
  std::string error;
  EXPECT_TRUE(ValidatePvSuffix(*n, *pv, &error)) << error;
  EXPECT_TRUE(IsStrictPvTerminal(*n, *pv));
}

// 証明できない探索がnodeの大半を使ったら、以後は証明し直さない。手順が作れなければ書込みを全て取り消す。
TEST_F(ProofRepairTest, GivesUpWhenFailedSearchesDominate) {
  ::TestNode n{kNotMateNoHand, NodeType::kOrNode};
  StoreCycle(n, 'i');
  const auto sfen = n.Pos().sfen();
  ProofRepairLimits limits;
  limits.give_up_min_nodes = 1;

  std::optional<MovesFromRoot> pv;
  const auto stats = RepairUnsoundProofs(core_, *n, MateLen{kMaxDepthFromRoot - 1}, limits, &pv);
  EXPECT_FALSE(pv.has_value());
  EXPECT_TRUE(stats.gave_up);
  EXPECT_TRUE(stats.truncated);
  EXPECT_TRUE(stats.rolled_back);
  EXPECT_EQ(stats.reprove_failed, 1U);
  EXPECT_GT(stats.failed_nodes, 0U);
  EXPECT_GE(stats.failed_nodes * 100, stats.search_nodes * limits.give_up_failed_percent);
  EXPECT_FALSE(core_.TtWriteUndoActive());
  EXPECT_EQ(n.Pos().sfen(), sfen);
  // 根の証明は元へ戻っている。
  EXPECT_GT(core_.InvalidateTtProven(*n), 0U);
}

// 探索は、取消しの区間の領域が渡した上限を超える前に止まる。止まるのは、次の検査までに積む記録を見込んだ領域が
// 上限を超えたときなので、上限を見込みの段ごとに上げると、探索はそのたびに先へ進んでから止まる。
TEST_F(ProofRepairTest, SearchStopsBeforeUndoBytesExceedEnd) {
  constexpr std::uint64_t kNodeLimit = 120000;
  ::TestNode n{"4k4/9/9/9/9/9/9/9/9 b R2S 1", NodeType::kOrNode};
  n.Pos().set_nodes(&nodes_);

  core_.BeginTtWriteUndo();
  std::uint64_t undo_byte_end = core_.TtWriteUndoPeakBytes();
  core_.RollbackTtWriteUndo();

  std::uint64_t stops = 0;
  std::uint64_t prev_records = 0;
  for (;;) {
    core_.BeginTtWriteUndo();
    std::uint64_t spent = 0;
    core_.SearchWithinNodes(*n, kNodeLimit, &spent, MateLen::MaxLen(), /*explore_to_len=*/false, undo_byte_end);
    const std::uint64_t records = core_.TtWriteUndoRecords();
    const std::uint64_t peak_bytes = core_.TtWriteUndoPeakBytes();
    EXPECT_LE(core_.TtWriteUndoBytes(), undo_byte_end);
    core_.RollbackTtWriteUndo();
    if (peak_bytes <= undo_byte_end) {
      EXPECT_GE(spent, kNodeLimit);
      break;
    }
    EXPECT_LT(spent, kNodeLimit);
    EXPECT_GT(records, prev_records);
    prev_records = records;
    undo_byte_end = peak_bytes;
    ++stops;
    ASSERT_LT(stops, 64U);
  }
  EXPECT_GE(stops, 3U);
  EXPECT_GT(prev_records, SearchCore::kTtWriteUndoStepRecords);
}

// 区間内の書込みでGC停止に入ったら、以後は証明し直さず、打ち切りとして全て取り消す。
TEST_F(ProofRepairTest, TruncatesWhenWritesStopForGc) {
  ::TestNode n{kNotMateNoHand, NodeType::kOrNode};
  StoreCycle(n, 'i');
  FillRegularTableForGc();
  const auto sfen = n.Pos().sfen();

  std::optional<MovesFromRoot> pv;
  const auto stats = RepairUnsoundProofs(core_, *n, MateLen{kMaxDepthFromRoot - 1}, {}, &pv);
  EXPECT_FALSE(pv.has_value());
  EXPECT_TRUE(stats.truncated);
  EXPECT_TRUE(stats.rolled_back);
  EXPECT_FALSE(core_.TtWriteUndoActive());
  EXPECT_EQ(n.Pos().sfen(), sfen);
}

// 根の証明し直し中にGC停止に入ったら、手順を作れないだけでなく打ち切りとして報告する。
TEST_F(ProofRepairTest, TruncatesWhenRootReproveStopsForGc) {
  ::TestNode n{kNotMateNoHand, NodeType::kOrNode};
  FillRegularTableForGc();

  std::optional<MovesFromRoot> pv;
  const auto stats = RepairUnsoundProofs(core_, *n, MateLen{kMaxDepthFromRoot - 1}, {}, &pv);
  EXPECT_FALSE(pv.has_value());
  EXPECT_TRUE(stats.truncated);
  EXPECT_TRUE(stats.rolled_back);
}

// InvalidateProven は、その局面で使える詰みの証明だけを取り除き、書込み取消しで戻せる。
TEST_F(ProofRepairTest, InvalidateProvenAndRollback) {
  ::TestNode n{kMateInThree, NodeType::kOrNode};
  ProveAndStore(n);
  core_.BeginTtWriteUndo();
  ASSERT_GT(core_.InvalidateTtProven(*n), 0U);
  EXPECT_EQ(core_.InvalidateTtProven(*n), 0U);
  core_.RollbackTtWriteUndo();
  EXPECT_GT(core_.InvalidateTtProven(*n), 0U);  // 元に戻っていたので、また取り除ける。
}

/// `pv` を根から指し、通る局面（盤面と攻方の持駒）が全て異なるか。`n` は呼出し前後で同状態。
bool VisitsEachStateOnce(Node& n, const MovesFromRoot& pv) {
  std::unordered_set<PvValidationState, PvValidationStateHash> seen{PvValidationState{n.BoardKey(), n.OrHand()}};
  bool once = true;
  for (const Move move : pv) {
    n.DoMove(move);
    once = seen.insert(PvValidationState{n.BoardKey(), n.OrHand()}).second && once;
  }
  for (std::size_t i = 0; i < pv.size(); ++i) {
    n.UndoMove();
  }
  return once;
}

// lazy walk は、根へ戻る偽の循環の証明があっても、同じ局面を2度通らない手順を返す。
TEST_F(ProofRepairTest, LazyWalkDoesNotRevisitPositions) {
  ::TestNode n{kMateInNine, NodeType::kOrNode};
  ProveAndStore(n);
  StoreCycle(n, 'c');
  const auto sfen = n.Pos().sfen();

  std::optional<MovesFromRoot> pv;
  const auto stats = RepairUnsoundProofs(core_, *n, MateLen{kMaxDepthFromRoot - 1}, {}, &pv);
  ASSERT_TRUE(pv.has_value()) << stats.walk_stop;
  EXPECT_FALSE(stats.rolled_back);
  EXPECT_EQ(n.Pos().sfen(), sfen);
  EXPECT_TRUE(VisitsEachStateOnce(*n, *pv));
  std::string error;
  EXPECT_TRUE(ValidatePvSuffix(*n, *pv, &error)) << error;
  EXPECT_TRUE(IsStrictPvTerminal(*n, *pv));
  EXPECT_GE(pv->size(), 9U);
}

// lazy walk は、たどる途中で証明の欠けたORを証明し直して先へ進む。
TEST_F(ProofRepairTest, LazyWalkReprovesHoleOnTheWay) {
  ::TestNode n{kMateInNine, NodeType::kOrNode};
  ProveAndStore(n);
  MakeHoleAtDepthTwo(n);

  std::optional<MovesFromRoot> pv;
  const auto stats = RepairUnsoundProofs(core_, *n, MateLen{kMaxDepthFromRoot - 1}, {}, &pv);
  ASSERT_TRUE(pv.has_value()) << stats.walk_stop;
  EXPECT_GT(stats.reproved, 0U);
  EXPECT_FALSE(stats.rolled_back);
  EXPECT_FALSE(core_.TtWriteUndoActive());
  EXPECT_TRUE(VisitsEachStateOnce(*n, *pv));
  EXPECT_TRUE(IsStrictPvTerminal(*n, *pv));
}

// 詰まない局面の偽の証明は、たどれず証明し直せもしない。手順を返さず、書込みを全て取り消す。
TEST_F(ProofRepairTest, LazyWalkRollsBackWhenRootCannotBeWalked) {
  ::TestNode n{kNotMateNoHand, NodeType::kOrNode};
  StoreCycle(n, 'i');
  const auto sfen = n.Pos().sfen();

  std::optional<MovesFromRoot> pv{MovesFromRoot{}};
  const auto stats = RepairUnsoundProofs(core_, *n, MateLen{kMaxDepthFromRoot - 1}, {}, &pv);
  EXPECT_FALSE(pv.has_value());
  EXPECT_FALSE(stats.root_sound);
  EXPECT_TRUE(stats.rolled_back);
  EXPECT_GT(stats.unwalkable_or, 0U);
  EXPECT_FALSE(stats.walk_stop.empty());
  EXPECT_FALSE(core_.TtWriteUndoActive());
  EXPECT_EQ(n.Pos().sfen(), sfen);
  // 根と、根以外の偽の証明（Z）は元へ戻っている。
  EXPECT_GT(core_.InvalidateTtProven(*n), 0U);
  n->DoMove(USI::to_move(n.Pos(), "1i2i"));
  EXPECT_GT(core_.InvalidateTtProven(*n), 0U);
  n->UndoMove();
}

// 先読みのメモが上限に達したら、以後はメモに書かずにたどり、正しい手順を返す。
TEST_F(ProofRepairTest, LazyWalkKeepsWalkingAtMemoLimit) {
  ::TestNode n{kMateInNine, NodeType::kOrNode};
  ProveAndStore(n);

  ProofRepairLimits limits;
  limits.max_memo_states = 1;
  std::optional<MovesFromRoot> pv;
  const auto stats = RepairUnsoundProofs(core_, *n, MateLen{kMaxDepthFromRoot - 1}, limits, &pv);
  ASSERT_TRUE(pv.has_value()) << stats.walk_stop;
  EXPECT_TRUE(stats.stops.Has(PvStopReason::kRepairMemo));
  EXPECT_LE(stats.memo_states, 1U);
  EXPECT_TRUE(IsStrictPvTerminal(*n, *pv));
  EXPECT_TRUE(VisitsEachStateOnce(*n, *pv));
}

// メモリの上限に達したら、以後は証明し直さない。書込みを残すのは手順を返したときだけ。
TEST_F(ProofRepairTest, LazyWalkStopsReprovingAtMemoryLimit) {
  EXPECT_LE(ProofRepairLimits{}.max_bytes, 1'000'000'000U);

  ::TestNode n{kMateInNine, NodeType::kOrNode};
  ProveAndStore(n);
  MakeHoleAtDepthTwo(n);
  const auto sfen = n.Pos().sfen();

  ProofRepairLimits limits;
  limits.max_bytes = 1;
  std::optional<MovesFromRoot> pv;
  const auto stats = RepairUnsoundProofs(core_, *n, MateLen{kMaxDepthFromRoot - 1}, limits, &pv);
  EXPECT_TRUE(stats.stops.Has(PvStopReason::kRepairMemory));
  EXPECT_TRUE(stats.stops.Has(PvStopReason::kRepairMemo));
  EXPECT_TRUE(stats.truncated);
  EXPECT_EQ(stats.search_nodes, 0U);
  EXPECT_EQ(stats.rolled_back, !pv.has_value());
  EXPECT_FALSE(core_.TtWriteUndoActive());
  EXPECT_EQ(n.Pos().sfen(), sfen);
  if (pv) {
    std::string error;
    EXPECT_TRUE(ValidatePvSuffix(*n, *pv, &error)) << error;
  }
}

// 停止要求があれば、手順を返さず、TTと局面を壊さずに打ち切る。
TEST_F(ProofRepairTest, LazyWalkStopsOnExternalStop) {
  ::TestNode n{kNotMate, NodeType::kOrNode};
  StoreCycle(n, 'i');
  const auto sfen = n.Pos().sfen();
  stop_.store(true);

  std::optional<MovesFromRoot> pv;
  const auto stats = RepairUnsoundProofs(core_, *n, MateLen{kMaxDepthFromRoot - 1}, {}, &pv);
  EXPECT_FALSE(pv.has_value());
  EXPECT_TRUE(stats.truncated);
  EXPECT_TRUE(stats.rolled_back);
  EXPECT_EQ(stats.reproved, 0U);
  EXPECT_FALSE(core_.TtWriteUndoActive());
  EXPECT_EQ(n.Pos().sfen(), sfen);
}

// 手順構築全体の node 上限に達したら、以後は証明し直さない。
TEST_F(ProofRepairTest, LazyWalkStopsReprovingAtTotalPvNodeLimit) {
  ::TestNode n{kMateInNine, NodeType::kOrNode};
  ProveAndStore(n);
  MakeHoleAtDepthTwo(n);

  DiagnosticSettings diag{};
  diag.pv_work_limits = "pv_total_nodes=1";
  core_.SetPvDiagnostics(diag);
  const std::uint64_t before = core_.TotalPvNodes();
  std::optional<MovesFromRoot> pv;
  const auto stats = RepairUnsoundProofs(core_, *n, MateLen{kMaxDepthFromRoot - 1}, {}, &pv);
  EXPECT_TRUE(stats.truncated);
  EXPECT_EQ(stats.rolled_back, !pv.has_value());
  EXPECT_FALSE(core_.TtWriteUndoActive());
  EXPECT_LT(core_.TotalPvNodes() - before, 10000U);
}

TEST(ProofRepairOptionTest, DisabledByFlagOrCapture) {
  EngineOption option{};
  EXPECT_TRUE(IsPvProofCycleRepairEnabled(option));
  option.diag.pv_disable_proof_cycle_repair = true;
  EXPECT_FALSE(IsPvProofCycleRepairEnabled(option));
  option.diag.pv_disable_proof_cycle_repair = false;
  option.diag.pv_capture = "/tmp/x.bin";
  EXPECT_FALSE(IsPvProofCycleRepairEnabled(option));
}

}  // namespace
}  // namespace komori::search
