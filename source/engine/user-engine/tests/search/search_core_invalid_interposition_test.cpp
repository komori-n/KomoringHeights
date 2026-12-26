#include <algorithm>
#include <atomic>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "komori/search/construct/port/pv_construction_session.hpp"
#include "komori/search/core/search_core.hpp"
#include "komori/search/pv/resolve/resolve_mate_candidates.hpp"
#include "test_lib.hpp"

namespace komori::search {

namespace {
// 無駄合の例B。捕獲後4、返却後6、合駒6、非合4で、G*2d は有効合。
constexpr char kExampleB[] = "7nl/9/5+P1n1/6R1k/7Pp/5RPL1/nns2L1p1/sss6/bb7 w L4g13p 1";
// 例C。捕獲後2、返却後2、合駒4、非合2で、L*2d は無効合。
constexpr char kExampleC[] = "9/7gl/7n1/6R1k/7Pp/7p1/nn1g4N/ssss5/rbbg5 w G3l15p 1";
// v6 unsound 2665 の 1i5e の後。返却則の応手の後の手数は N*4d が7、P*4d と S*4d と B*4d が5。
constexpr char kV6Unsound2665After1i5e[] = "9/9/6k2/9/4B+R1L1/6+L2/7S1/6S2/9 w rb4g2s4n2l18p 1";
// v6 unsound 2715 の 2c3d 4a3a の後。返却則では 3c の打合は L 8、r(s) 6 の無駄合、P*3b は L 10 で残る(値10)。
constexpr char kUnsound2715[] = "6+R2/5+R1p1/9/6k2/9/8P/9/9/9 w GS2b3g3s4n4l16p 1";
const std::vector<std::pair<std::string, std::uint16_t>> kUnsound2715Lens{
    {"3d2c", 3}, {"3d2d", 3}, {"3d2e", 5}, {"P*3c", 7}, {"L*3c", 7}, {"N*3c", 7}, {"S*3c", 7}, {"G*3c", 7},
    {"B*3c", 7}, {"P*3b", 9}, {"L*3b", 9}, {"N*3b", 9}, {"S*3b", 7}, {"G*3b", 7}, {"B*3b", 7}};
// zukou72 の 5g6h の後(saved suite の focus19-fixed-514c-20261017-r01-zukou72)。8f8e の後は11手、7g の合を 6g7g で
// 取った後と返却局面は12手で詰み、7g の合は返却則で無駄合である。
constexpr char kZukou72After5g6h[] = "9/9/2ls5/9/2p6/lk1+P5/3+R2+b1+r/+pp1+B1g+p+p1/9 w S3g2s4n2l12p 24";
// v6 unsound 4075 の 3f4g L*4f 5f4f の後。3g3f の後は5手、3f の合を 4f3f で取った後と返却局面は8手で詰む。
constexpr char kV6Unsound4075After5f4f[] = "9/9/9/6R2/5B3/5R1k1/5Bg2/9/5G3 w GLg4s4n3l18p 1";
const std::vector<std::pair<std::string, std::uint16_t>> kV6Unsound4075After5f4fLens{
    {"L*3f", 13}, {"N*3f", 13}, {"S*3f", 13}, {"G*3f", 13}, {"P*3f", 9}, {"3g3f", 9}, {"2f1g", 1}, {"2f1e", 1}};
// v6 unsound 2112 の 4h3g 4f3g 6e6g の後。返却則の値は P*5g などの16手で、4g の銀・金・飛は8手の無駄合である。
constexpr char kV6Unsound2112After6e6g[] = "9/9/9/9/6+N2/2+B1B4/3R2k2/9/9 w Gr3g4s3n4l18p 1";
const std::vector<std::pair<std::string, std::uint16_t>> kV6Unsound2112After6e6gLens{
    {"P*5g", 15}, {"L*5g", 15}, {"N*5g", 15}, {"S*5g", 15}, {"G*5g", 15}, {"R*5g", 9}, {"P*4g", 11}, {"L*4g", 11},
    {"N*4g", 11}, {"S*4g", 13}, {"G*4g", 13}, {"R*4g", 13}, {"3g4h", 7},  {"3g2f", 7}, {"3g4f", 3},  {"3g2h", 1}};
}  // namespace

class SearchCoreInvalidInterpositionTest : public testing::Test {
 protected:
  SearchCoreInvalidInterpositionTest()
      : monitor_{Span<std::atomic_uint64_t*>{node_counters_},
                 &stop_,
                 /*pv_interval_ms=*/1000,
                 /*time_limit_ms=*/std::numeric_limits<TimePoint>::max(),
                 std::numeric_limits<std::uint64_t>::max(),
                 /*num_threads=*/1},
        core_{monitor_, tt_, root_moves_, 0, false, 1, /*enable_pv_redundant_interposition=*/true} {
    tt_.Resize(16);
  }

  /// 玉方手番の局面 `n` の応手を、手ごとの詰み手数(応手の後の局面から数える)で並べる。
  std::vector<ResolveCandidate> Candidates(TestNode& n,
                                           PvConstructionSession& session,
                                           const std::vector<std::pair<std::string, std::uint16_t>>& lens) {
    std::vector<ResolveCandidate> candidates = ResolveCandidates(*n, session.scratch);
    EXPECT_EQ(candidates.size(), lens.size());
    for (auto& candidate : candidates) {
      const auto it = std::find_if(lens.begin(), lens.end(),
                                   [&](const auto& item) { return item.first == USI::move(candidate.move); });
      EXPECT_NE(it, lens.end()) << USI::move(candidate.move);
      if (it != lens.end()) {
        candidate.lookup.pn = 0;
        candidate.lookup.dn = kInfinitePnDn;
        candidate.lookup.len = MateLen{it->second};
      }
    }
    return candidates;
  }

  /// `drop` を王手駒で取り、取り駒を返した局面に手数 `len` の証明を置く。
  void StoreReturnedProof(TestNode& n, const std::string& drop, const std::string& capture, std::uint16_t len) {
    n.Pos().set_nodes(&nodes_);
    const Move drop_move = USI::to_move(n.Pos(), drop);
    const auto drop_scope = n->DoMoveScoped(drop_move);
    const Move capture_move = USI::to_move(n.Pos(), capture);
    const auto capture_scope = n->DoMoveScoped(capture_move);
    const PieceType captured = move_dropped_piece(drop_move);
    n.Pos().steal_hand(captured);
    tt_.Store(*n, tt::SearchResult::MakeProven(n->OrHand(), MateLen{len}, 0));
    n.Pos().give_hand(captured);
  }

  /// `drop` を王手駒 `capture` で取った局面(取り駒は攻方の持駒)に手数 `len` の証明を置く。
  void StoreCapturedProof(TestNode& n, const std::string& drop, const std::string& capture, std::uint16_t len) {
    n.Pos().set_nodes(&nodes_);
    const auto drop_scope = n->DoMoveScoped(USI::to_move(n.Pos(), drop));
    const auto capture_scope = n->DoMoveScoped(USI::to_move(n.Pos(), capture));
    tt_.Store(*n, tt::SearchResult::MakeProven(n->OrHand(), MateLen{len}, 0));
  }

  static const ResolveCandidate& Find(const std::vector<ResolveCandidate>& candidates, const std::string& move) {
    const auto it = std::find_if(candidates.begin(), candidates.end(),
                                 [&](const ResolveCandidate& candidate) { return USI::move(candidate.move) == move; });
    EXPECT_NE(it, candidates.end()) << move;
    return *it;
  }

  void Mark(TestNode& n, std::vector<ResolveCandidate>& candidates, PvConstructionSession& session) {
    core_.interposition_.MarkInvalidInterpositions(*n, candidates, session);
  }

  void PreferRetSqExact(TestNode& n, std::vector<ResolveCandidate>& candidates, PvConstructionSession& session) {
    core_.interposition_.PreferRetSqExactTiedReply(*n, candidates, session);
  }

  void Classify(TestNode& n, std::vector<ResolveCandidate>& candidates, PvConstructionSession& session) {
    n.Pos().set_nodes(&nodes_);
    core_.interposition_.ClassifyAndResponses(*n, candidates, session);
  }

  bool Tighten(TestNode& n, std::vector<ResolveCandidate>& candidates, PvConstructionSession& session) {
    n.Pos().set_nodes(&nodes_);
    return core_.interposition_.TightenValidRepliesForRedundancy(*n, candidates, session);
  }

  bool RevertMerged(TestNode& n, std::vector<ResolveCandidate>& candidates, PvConstructionSession& session) {
    return core_.interposition_.RevertMergedDropsKeptByRetSq(*n, candidates, session);
  }

  static void MarkMerged(std::vector<ResolveCandidate>& candidates, const std::string& move) {
    const auto it = std::find_if(candidates.begin(), candidates.end(),
                                 [&](const ResolveCandidate& candidate) { return USI::move(candidate.move) == move; });
    ASSERT_NE(it, candidates.end()) << move;
    auto& candidate = *it;
    candidate.merge_interposition = true;
    candidate.invalid_interposition = true;
  }

  static InterpositionStage::RetSqDropJudgment JudgeDropByRetSq(SearchCore& core,
                                                                TestNode& n,
                                                                Move drop,
                                                                int cap,
                                                                PvConstructionSession& session) {
    return core.interposition_.JudgeDropByRetSq(*n, drop, cap, session);
  }

  void LowerReturnedMateDepthLimit(int limit) { core_.interposition_.LowerReturnedMateDepthLimit(limit); }

  std::optional<bool> ReturnedMateBeyond(TestNode& n, Move drop, int max_len, PvConstructionSession& session) {
    return core_.interposition_.RetSqReturnedMateBeyond(*n, drop, max_len, session);
  }

  static std::uint64_t RetSqSolverReads(SearchCore& core) { return core.interposition_.RetSqJudgments().solver_reads; }

  static std::unique_ptr<PvCorePort> MakeProbeCore(SearchCore& core, tt::TranspositionTable& tt, RootMoves& moves) {
    return core.MakeProbeCore(tt, moves, 0, true);
  }

  PvConstructionSession MakeSession() { return PvConstructionSession{core_, PvWorkBudget::SessionSettings(), true}; }

  std::atomic_uint64_t& nodes_{ResetSearchNodes()};
  NodeCounters node_counters_{&nodes_};
  std::atomic_bool stop_{false};
  tt::TranspositionTable tt_{};
  RootMoves root_moves_{};
  SearchMonitor monitor_;
  SearchCore core_;
};

// 取って駒を返した局面の詰み(6)が合駒の手数(6)と同じでも、取った駒で詰みが2手縮むので有効合である。
TEST_F(SearchCoreInvalidInterpositionTest, ExampleBReturnedMateAsLongAsDropIsValid) {
  TestNode n{kExampleB, NodeType::kAndNode};
  StoreReturnedProof(n, "G*2d", "3d2d", 6);
  auto session = MakeSession();
  auto candidates = Candidates(n, session, {{"G*2d", 5}, {"1d1c", 3}});

  Mark(n, candidates, session);

  const auto& drop = Find(candidates, "G*2d");
  EXPECT_FALSE(drop.invalid_interposition);
}

// TT の合駒の証明が最短より長くても(8)、取った駒で詰みが縮むことを読み切れれば有効合である。
TEST_F(SearchCoreInvalidInterpositionTest, ExampleBWithLongDropProofIsValid) {
  TestNode n{kExampleB, NodeType::kAndNode};
  StoreReturnedProof(n, "G*2d", "3d2d", 6);
  auto session = MakeSession();
  auto candidates = Candidates(n, session, {{"G*2d", 7}, {"1d1c", 3}});

  Mark(n, candidates, session);

  const auto& drop = Find(candidates, "G*2d");
  EXPECT_FALSE(drop.invalid_interposition);
}

// 取り駒を返しても詰みが縮まない打合は、引き続き無効合とする。
TEST_F(SearchCoreInvalidInterpositionTest, ExampleCDropStaysInvalid) {
  TestNode n{kExampleC, NodeType::kAndNode};
  StoreReturnedProof(n, "L*2d", "3d2d", 2);
  auto session = MakeSession();
  auto candidates = Candidates(n, session, {{"L*2d", 3}, {"1d1c", 1}});

  Mark(n, candidates, session);

  const auto& drop = Find(candidates, "L*2d");
  EXPECT_TRUE(drop.invalid_interposition);
}

// 返却局面の TT に合駒の手数より長い証明(8)しか無くても、仮想捕獲は全応手で2手詰みを読んで無効合とする。
TEST_F(SearchCoreInvalidInterpositionTest, ExampleCVirtualCaptureReadsPastLongReturnedProof) {
  TestNode n{kExampleC, NodeType::kAndNode};
  StoreReturnedProof(n, "L*2d", "3d2d", 8);
  StoreReturnedProof(n, "L*2d", "2e2d", 8);
  auto session = MakeSession();
  auto candidates = Candidates(n, session, {{"L*2d", 3}, {"1d1c", 1}});

  Mark(n, candidates, session);

  const auto& drop = Find(candidates, "L*2d");
  EXPECT_FALSE(drop.virtual_capture_valid);
  EXPECT_TRUE(drop.invalid_interposition);
}

// TT に P*4d の古い上界(7)が残って N*4d(7)と並んでも、返却則で手数どおりの N*4d を先にする。P*4d は返却則で
// 最長の応手でない。
TEST_F(SearchCoreInvalidInterpositionTest, V6Unsound2665PrefersRetSqExactTiedReplyOverStaleUpperBound) {
  TestNode n{kV6Unsound2665After1i5e, NodeType::kAndNode};
  auto session = MakeSession();
  auto candidates = Candidates(
      n, session,
      {{"3c3b", 1}, {"R*4d", 3}, {"B*4d", 5}, {"G*4d", 3}, {"S*4d", 5}, {"L*4d", 3}, {"P*4d", 7}, {"N*4d", 7}});
  SortResolveCandidates(candidates, PreferResolveMateAndCandidate);
  ASSERT_EQ(USI::move(candidates[0].move), "P*4d");
  ASSERT_EQ(USI::move(candidates[1].move), "N*4d");

  PreferRetSqExact(n, candidates, session);

  EXPECT_EQ(USI::move(candidates.front().move), "N*4d");
  EXPECT_EQ(USI::move(candidates[1].move), "P*4d");
}

// 返却局面の TT と全応手の読みは返却局面の無駄合も数える(10)。玉の隣の 3c の打合は、返却則の r(s) 6 で無効合とする。
TEST_F(SearchCoreInvalidInterpositionTest, AdjacentDropInvalidByRetSqPastLongReturnedProof) {
  TestNode n{kUnsound2715, NodeType::kAndNode};
  StoreReturnedProof(n, "P*3c", "3a3c", 10);
  auto session = MakeSession();
  auto candidates = Candidates(n, session, kUnsound2715Lens);

  Mark(n, candidates, session);

  for (const char* move : {"P*3c", "L*3c", "N*3c", "S*3c", "G*3c", "B*3c"}) {
    const auto& drop = Find(candidates, move);
    EXPECT_FALSE(drop.virtual_capture_valid) << move;
    EXPECT_TRUE(drop.invalid_interposition) << move;
  }
}

// 合流の印で除くと AND の手数が縮む打合のうち、返却則で残る P*3b(L 10、値10)は有効合へ戻し、手数を値で数える。
TEST_F(SearchCoreInvalidInterpositionTest, MergedDropKeptByRetSqIsReverted) {
  TestNode n{kUnsound2715, NodeType::kAndNode};
  auto session = MakeSession();
  auto lens = kUnsound2715Lens;
  for (auto& [move, len] : lens) {
    if (move == "P*3b") {
      len = 13;
    }
  }
  auto candidates = Candidates(n, session, lens);
  MarkMerged(candidates, "P*3b");

  EXPECT_TRUE(RevertMerged(n, candidates, session));

  const auto& drop = Find(candidates, "P*3b");
  EXPECT_FALSE(drop.merge_interposition);
  EXPECT_FALSE(drop.invalid_interposition);
  ASSERT_TRUE(drop.memo_valid_len.has_value());
  EXPECT_EQ(drop.memo_valid_len->Len(), 10U);
}

// 返却則で無駄合の打合(例C の L*2d)は、合流の印のまま残す。
TEST_F(SearchCoreInvalidInterpositionTest, MergedFutileDropStaysMerged) {
  TestNode n{kExampleC, NodeType::kAndNode};
  auto session = MakeSession();
  auto candidates = Candidates(n, session, {{"L*2d", 3}, {"1d1c", 1}});
  MarkMerged(candidates, "L*2d");

  EXPECT_FALSE(RevertMerged(n, candidates, session));

  const auto& drop = Find(candidates, "L*2d");
  EXPECT_TRUE(drop.merge_interposition);
  EXPECT_TRUE(drop.invalid_interposition);
}

// TT の 8f8e の上界(15)を縮めて 7g の合の捕獲後の上界(TT の16)を縮めないと、N*7g が有効合として残り、取った桂が
// 余る37手を返す(#1501 から #1510 まで)。捕獲後の上界も返却則の手数で縮め、7g の合を除く。
TEST_F(SearchCoreInvalidInterpositionTest, Zukou72RemovesFutileDropDespiteInflatedCaptureBound) {
  TestNode n{kZukou72After5g6h, NodeType::kAndNode};
  for (const char* drop : {"N*7g", "S*7g", "G*7g"}) {
    StoreCapturedProof(n, drop, "6g7g", 16);
  }
  StoreCapturedProof(n, "L*7g", "6g7g", 4);
  StoreReturnedProof(n, "N*7g", "6g7g", 16);
  auto session = MakeSession();
  auto candidates = Candidates(n, session, {{"N*7g", 17}, {"S*7g", 17}, {"G*7g", 17}, {"L*7g", 5}, {"8f8e", 15}});

  Classify(n, candidates, session);

  for (const auto& candidate : candidates) {
    EXPECT_FALSE(is_drop(candidate.move) && to_sq(candidate.move) == SQ_77) << USI::move(candidate.move);
  }
  EXPECT_EQ(USI::move(candidates.front().move), "8f8e");
}

// TT の 3g3f の上界(9)では 3f の合(捕獲後の上界10)を除くが、3g3f の後は返却則で5手なので、読んで上界を縮める(#1501)。
TEST_F(SearchCoreInvalidInterpositionTest, V6Unsound4075ReadsValidReplyConfirmedByRetSq) {
  TestNode n{kV6Unsound4075After5f4f, NodeType::kAndNode};
  for (const char* drop : {"L*3f", "N*3f", "S*3f", "G*3f", "P*3f"}) {
    StoreCapturedProof(n, drop, "4f3f", 8);
    StoreReturnedProof(n, drop, "4f3f", 8);
  }
  auto session = MakeSession();
  auto candidates = Candidates(n, session, kV6Unsound4075After5f4fLens);
  Mark(n, candidates, session);
  SortResolveCandidates(candidates, PreferResolveMateAndCandidate);

  EXPECT_TRUE(Tighten(n, candidates, session));
  EXPECT_EQ(Find(candidates, "3g3f").lookup.len, MateLen{5});
}

// 4g の銀・金の TT の手数(14)と捕獲後の上界(14)は長すぎる。そのまま空中の合の基準 A に数えると、値を決める 5g の合
// (捕獲後の上界16)を除き、AND の値が12手に縮む。
TEST_F(SearchCoreInvalidInterpositionTest, V6Unsound2112KeepsAirDropDespiteLongFutileDrop) {
  TestNode n{kV6Unsound2112After6e6g, NodeType::kAndNode};
  for (const char* drop : {"P*5g", "L*5g", "N*5g", "S*5g"}) {
    StoreCapturedProof(n, drop, "6g5g", 14);
  }
  StoreCapturedProof(n, "G*5g", "6g5g", 6);
  StoreCapturedProof(n, "R*5g", "6g5g", 8);
  for (const char* drop : {"P*4g", "L*4g", "N*4g"}) {
    StoreCapturedProof(n, drop, "6g4g", 10);
  }
  for (const char* drop : {"S*4g", "G*4g"}) {
    StoreCapturedProof(n, drop, "6g4g", 12);
  }
  StoreCapturedProof(n, "R*4g", "6g4g", 6);
  StoreReturnedProof(n, "P*4g", "6g4g", 10);
  auto session = MakeSession();
  auto candidates = Candidates(n, session, kV6Unsound2112After6e6gLens);

  Classify(n, candidates, session);

  EXPECT_EQ(to_sq(candidates.front().move), SQ_57) << USI::move(candidates.front().move);
  EXPECT_EQ(candidates.front().lookup.len, MateLen{15});
  for (const auto& candidate : candidates) {
    EXPECT_NE(USI::move(candidate.move), "S*4g");
    EXPECT_NE(USI::move(candidate.move), "G*4g");
  }
}

// 返却則の読み数が尽きて 3g3f の後を返却則で確かめられないときは、有限探索で読まない。読むと、返却則の無駄合まで
// 残して部分木が膨らみ、構築が枠内に終わらない(dificulu-06 の P*2d の後)。
TEST_F(SearchCoreInvalidInterpositionTest, V6Unsound4075SkipsValidReplyReadWithoutRetSq) {
  TestNode n{kV6Unsound4075After5f4f, NodeType::kAndNode};
  for (const char* drop : {"L*3f", "N*3f", "S*3f", "G*3f", "P*3f"}) {
    StoreCapturedProof(n, drop, "4f3f", 8);
    StoreReturnedProof(n, drop, "4f3f", 8);
  }
  auto session = MakeSession();
  auto candidates = Candidates(n, session, kV6Unsound4075After5f4fLens);
  Mark(n, candidates, session);
  SortResolveCandidates(candidates, PreferResolveMateAndCandidate);
  session.memo_exact_reads = PvWorkBudget::Default(PvLimit::kFallbackShortenNodes);

  EXPECT_FALSE(Tighten(n, candidates, session));
  EXPECT_EQ(Find(candidates, "3g3f").lookup.len, MateLen{9});
}

// 返却局面の入れ子を打ち切った段は詰まないと読み切れていない。不詰と記録せず、覚えた後の問いにも不明を返す。
TEST_F(SearchCoreInvalidInterpositionTest, ReturnedMateBeyondIsUnknownAfterCutOff) {
  TestNode n{kExampleB, NodeType::kAndNode};
  n.Pos().set_nodes(&nodes_);
  const Move drop = USI::to_move(n.Pos(), "G*2d");
  auto session = MakeSession();
  // 上限0では返却局面(入れ子1段)の読みがすべて打ち切られる。
  LowerReturnedMateDepthLimit(0);

  EXPECT_EQ(ReturnedMateBeyond(n, drop, 4, session), std::nullopt);
  EXPECT_EQ(ReturnedMateBeyond(n, drop, 4, session), std::nullopt);
}

// 認証修復の probe の別 core は、親 core が読んだ返却則の打合の判定を読み直さず、読み数と node 数は読んだときと
// 同じに数える(#1625)。
TEST_F(SearchCoreInvalidInterpositionTest, ProbeCoreReusesParentRetSqDropJudgment) {
  using Verdict = InterpositionStage::RetSqDropJudgment::Verdict;
  TestNode n{kUnsound2715, NodeType::kAndNode};
  n.Pos().set_nodes(&nodes_);
  const Move drop = USI::to_move(n.Pos(), "P*3b");
  const Move other_drop = USI::to_move(n.Pos(), "L*3c");
  constexpr int kCap = 13;
  auto session = MakeSession();
  const std::uint64_t start_nodes = core_.TotalPvNodes();
  const auto parent = JudgeDropByRetSq(core_, n, drop, kCap, session);
  ASSERT_EQ(parent.verdict, Verdict::kKept);
  EXPECT_EQ(parent.len, 10);
  const std::uint64_t parent_reads = session.memo_exact_reads;
  EXPECT_GT(parent_reads, 0U);
  const auto parent_other = JudgeDropByRetSq(core_, n, other_drop, kCap, session);
  const std::uint64_t parent_other_reads = session.memo_exact_reads - parent_reads;
  const std::uint64_t solver_reads = RetSqSolverReads(core_);
  EXPECT_EQ(solver_reads, session.memo_exact_reads);
  const std::uint64_t parent_nodes = core_.TotalPvNodes() - start_nodes;
  EXPECT_GT(parent_nodes, 0U);

  RootMoves probe_moves;
  tt::TranspositionTable probe_tt;
  probe_tt.Resize(1);
  auto probe = MakeProbeCore(core_, probe_tt, probe_moves);
  auto& probe_core = dynamic_cast<SearchCore&>(*probe);
  auto nested = MakeProbeCore(probe_core, probe_tt, probe_moves);
  auto& nested_core = dynamic_cast<SearchCore&>(*nested);
  for (SearchCore* core : {&probe_core, &nested_core}) {
    PvConstructionSession probe_session{*core, PvWorkBudget::SessionSettings(), true};
    const std::uint64_t probe_start_nodes = core->TotalPvNodes();
    const auto judgment = JudgeDropByRetSq(*core, n, drop, kCap, probe_session);
    EXPECT_EQ(judgment.verdict, parent.verdict);
    EXPECT_EQ(judgment.len, parent.len);
    EXPECT_EQ(probe_session.memo_exact_reads, parent_reads);
    const auto other = JudgeDropByRetSq(*core, n, other_drop, kCap, probe_session);
    EXPECT_EQ(other.verdict, parent_other.verdict);
    EXPECT_EQ(probe_session.memo_exact_reads, parent_reads + parent_other_reads);
    EXPECT_EQ(core->TotalPvNodes() - probe_start_nodes, parent_nodes);
  }
  EXPECT_EQ(RetSqSolverReads(core_), solver_reads);
}

}  // namespace komori::search
