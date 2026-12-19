#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string_view>
#include <tuple>
#include <vector>

#include <gtest/gtest.h>

#include "komori/search/construct/port/pv_construction_session.hpp"
#include "komori/search/core/search_core.hpp"
#include "komori/search/pv/resolve/resolve_mate_candidates.hpp"
#include "test_lib.hpp"

namespace komori::search {

namespace {
constexpr char kMateInNine[] = "7k1/9/8R/9/9/9/9/9/K8 b B 1";
constexpr char kMateInThree[] = "l5+R1l/4kS3/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL b 3GSP4p 93";
// 子の旧証明に置く、目標より大きく長い偽の手数。9手詰めの子の本来の手数(8)とは別に、どの目標からも十分に遠い。
constexpr std::uint32_t kFarLongLen = 25;

// 根の深さ0の局面。`TestNode` は深さ4から始まり、根だけを対象にする処理の確認に使えない。
class RootNode {
 public:
  RootNode(const char* sfen, NodeType root_node_type, std::uint16_t depth = 0) {
    p_.set(sfen, &si_, Threads[0]);
    n_ = std::make_unique<Node>(p_, root_node_type, 33, depth);
  }
  Node* operator->() { return n_.get(); }
  Node& operator*() { return *n_; }
  Position& Pos() { return n_->Pos(); }

 private:
  Position p_;
  StateInfo si_;
  std::unique_ptr<Node> n_;
};
}  // namespace

// ShortenMateOr まわりの、書込みの戻しと、確認を行う条件を確かめる。
class SearchCoreCoverageTest : public testing::Test {
 protected:
  SearchCoreCoverageTest()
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

  InterpositionStage& Interposition() { return core_.interposition_; }
  ShortenStage& Shorten() { return core_.shorten_; }

  /// 根を解いて詰みの初手を返し、TTは空に戻す。
  Move SolveMateMove(RootNode& n) {
    n.Pos().set_nodes(&nodes_);
    core_.PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
    const auto proof = core_.IterativeDeepeningSearch(*n, {});
    core_.PopExpansion();
    EXPECT_EQ(proof.Pn(), 0U);
    tt_.Store(*n, proof);
    const Move move = tt_.Retrieve<LookupMode::kExactLen>(*n).result.GetProvenData().pv_move;
    tt_.Clear();
    return move;
  }

  /// `move` の先の局面に、手数 `len` の保護されない証明を置く。
  void StoreChildProof(RootNode& n, Move move, std::uint32_t len) {
    const Hand hand = n->OrHandAfter(move);
    const auto scope = n->DoMoveScoped(move);
    tt_.Store(*n, tt::SearchResult::MakeProven(hand, MateLen{static_cast<std::uint16_t>(len)}, 0));
  }

  std::optional<LookupEntry> ChildEntry(RootNode& n, Move move) { return core_.PvTt().LookupBestEntryAfter(*n, move); }

  PvConstructionSession MakeSession(bool root_work_owner = true) {
    return PvConstructionSession{core_, PvWorkBudget::SessionSettings(), root_work_owner};
  }

  /// `ShortenMateOr` が最初に作る OR の候補。TTに無い手は短い probe で値を得る。
  std::vector<ResolveCandidate> OrCandidates(RootNode& n, PvConstructionSession& session) {
    std::vector<ResolveCandidate> candidates = ResolveCandidates(*n, session.scratch);
    for (auto& candidate : candidates) {
      if (const auto entry = core_.PvTt().LookupBestEntryAfter(*n, candidate.move)) {
        candidate.lookup = *entry;
      }
      if (!candidate.lookup.in_tt) {
        const auto scope = n->DoMoveScoped(candidate.move);
        candidate.lookup = core_.ProbeAnd(*n, MateLen{3}, SearchThresholds{1, kInfiniteThreshold}, session);
      }
    }
    return candidates;
  }

  /// 根の OR の読み足しを1回実行する。
  void ExtendRoot(RootNode& n,
                  std::vector<ResolveCandidate>& candidates,
                  PvConstructionSession& session,
                  std::uint32_t node_max_len,
                  std::uint32_t child_max_len) {
    ShortenStage::ShortenOrLoop loop{*n,
                                     session,
                                     candidates,
                                     nullptr,
                                     session.probe_thpn_max,
                                     MateLen{static_cast<std::uint16_t>(node_max_len)},
                                     false,
                                     MateLen{static_cast<std::uint16_t>(child_max_len)},
                                     false,
                                     std::nullopt,
                                     0};
    core_.shorten_.ExtendRootUnknownProbes(loop);
  }

  std::uint64_t NodeCount() const { return monitor_.NodeCount(); }

  void ShortenUnknownChild(RootNode& n,
                           PvConstructionSession& session,
                           std::vector<ResolveCandidate>& candidates,
                           ResolveCandidate& candidate) {
    ShortenStage::ShortenOrLoop loop{
        *n,          session, candidates,   nullptr, session.probe_thpn_max, MateLen{11}, false,
        MateLen{10}, false,   std::nullopt, 0};
    core_.shorten_.ShortenOrUnknownChild(loop, candidate);
  }

  LookupEntry ProbeAndWithLimit(RootNode& n, MateLen len, PvConstructionSession& session, std::uint64_t node_limit) {
    const SearchThresholds thresholds{kInfiniteThreshold, kInfiniteThreshold};
    return core_.ProbeAnd(*n, len, thresholds, session, nullptr, /*retry_after_tca=*/true, nullptr, node_limit);
  }

  /// 初回訪問の展開を1つ作り、しきい値 `th` で1回だけ探索する。
  void SearchOnce(RootNode& n, PnDn th) {
    n.Pos().set_nodes(&nodes_);
    core_.PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
    core_.SearchImpl(*n, SearchThresholds{th, th}, MateLen::MaxLen());
    core_.PopExpansion();
  }

  struct BusyResult {
    bool first_searched;
    bool second_searched;
  };

  /// OR 局面を、最善手が `busy_first` のように他スレッド探索中という前提で1回探索し、先頭2手が展開されたかを返す。
  BusyResult SearchWithBusyMoves(std::uint16_t depth,
                                 int num_threads,
                                 bool busy_first,
                                 bool busy_second,
                                 bool with_session = false) {
    BusyTable table;
    table.Reset(num_threads);
    core_.SetBusyTable(&table);
    RootNode n{kMateInThree, NodeType::kOrNode, depth};
    tt_.Clear();
    n.Pos().set_nodes(&nodes_);
    core_.PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
    const auto view = core_.GetTopExpansion().GetView();
    const Move first = view.GetMove(0);
    const Move second = view.GetMove(1);
    std::vector<std::unique_ptr<BusyTable::Guard>> guards;
    if (busy_first) {
      guards.push_back(std::make_unique<BusyTable::Guard>(&table, n->BoardKeyAfter(first)));
    }
    if (busy_second) {
      guards.push_back(std::make_unique<BusyTable::Guard>(&table, n->BoardKeyAfter(second)));
    }
    // 先頭2手の Phi は同値で、しきい値の手前に収まる。dn は子の合計なので大きく取る。
    if (with_session) {
      // 探索ループを1周で止める。根と子の入口でだけ予算を消費させ、子の中へは潜らない。
      int calls = 0;
      const std::function<bool()> step = [&calls] { return ++calls <= 1; };
      IsolatedProbeBudget budget{step};
      auto session = MakeSession();
      core_.SearchImplCore(*n, SearchThresholds{2 * kPnDnUnit, 1000}, MateLen::MaxLen(), budget, nullptr, std::nullopt,
                           SearchCore::PvUpdateMode::kIncremental, &session);
    } else {
      core_.SearchImpl(*n, SearchThresholds{2 * kPnDnUnit, 1000}, MateLen::MaxLen());
    }
    core_.PopExpansion();
    const auto first_entry = ChildEntry(n, first);
    const auto second_entry = ChildEntry(n, second);
    core_.SetBusyTable(nullptr);
    return {first_entry.has_value(), second_entry.has_value()};
  }

  /// 候補の値と、その先のTTの値。戻しの前後で比べる。
  struct Snapshot {
    std::vector<std::tuple<PnDn, PnDn, MateLen, Hand>> candidates;
    std::vector<std::optional<std::tuple<PnDn, PnDn, MateLen, Hand>>> tt;
    bool operator==(const Snapshot& other) const { return candidates == other.candidates && tt == other.tt; }
  };
  Snapshot TakeSnapshot(RootNode& n, const std::vector<ResolveCandidate>& candidates) {
    Snapshot snapshot;
    for (const auto& candidate : candidates) {
      const auto& v = candidate.lookup;
      snapshot.candidates.emplace_back(v.pn, v.dn, v.len, v.hand);
      const auto entry = core_.PvTt().LookupBestEntryAfter(*n, candidate.move);
      snapshot.tt.push_back(entry ? std::optional{std::make_tuple(entry->pn, entry->dn, entry->len, entry->hand)}
                                  : std::nullopt);
    }
    return snapshot;
  }

  std::optional<MateShortening> ShortenOr(RootNode& n, std::uint32_t previous_len, PvConstructionSession& session) {
    return core_.shorten_.ShortenMateOr(*n, MateLen{static_cast<std::uint16_t>(previous_len)},
                                        MateLen{static_cast<std::uint16_t>(previous_len)}, session.probe_thpn_max,
                                        session);
  }
  bool WriteUndoActive() const { return core_.tt_.WriteUndoActive(); }

  std::atomic_uint64_t& nodes_{ResetSearchNodes()};
  NodeCounters node_counters_{&nodes_};
  std::atomic_bool stop_{false};
  tt::TranspositionTable tt_{};
  RootMoves root_moves_{};
  SearchMonitor monitor_;
  SearchCore core_;
};

// 目標(6)に届く詰みが無い局面で、大きく長い旧証明(25)の再帰は届かず、TTの旧証明を戻して失敗を記録する。
TEST_F(SearchCoreCoverageTest, FarLongerProofRecursionRollsBackTtWhenTargetIsNotReached) {
  RootNode n{kMateInNine, NodeType::kOrNode};
  const Move mate_move = SolveMateMove(n);
  StoreChildProof(n, mate_move, kFarLongLen);
  const auto before = ChildEntry(n, mate_move);
  ASSERT_TRUE(before.has_value());
  ASSERT_EQ(before->pn, 0U);
  ASSERT_EQ(before->len, MateLen{kFarLongLen});

  auto session = MakeSession();
  const auto result = ShortenOr(n, 7, session);

  EXPECT_FALSE(result.has_value());
  EXPECT_FALSE(WriteUndoActive());
  const auto after = ChildEntry(n, mate_move);
  ASSERT_TRUE(after.has_value());
  EXPECT_EQ(after->pn, 0U);
  EXPECT_EQ(after->len, MateLen{kFarLongLen});
  EXPECT_EQ(after->hand, before->hand);
  EXPECT_FALSE(after->resolved);
  ASSERT_EQ(session.shorten.far_longer_proof_failures.size(), 1U);
  EXPECT_EQ(session.shorten.far_longer_proof_failures.begin()->first,
            std::make_tuple(n->BoardKeyAfter(mate_move), static_cast<std::uint32_t>(n->OrHandAfter(mate_move)),
                            static_cast<std::uint16_t>(kFarLongLen)));
  EXPECT_EQ(session.shorten.far_longer_proof_failures.begin()->second, 6U);
}

// 目標(8)に届く詰みがある局面では、大きく長い旧証明の再帰が成功し、短い証明がTTに残る。失敗は記録しない。
TEST_F(SearchCoreCoverageTest, FarLongerProofRecursionKeepsTtWhenTargetIsReached) {
  RootNode n{kMateInNine, NodeType::kOrNode};
  const Move mate_move = SolveMateMove(n);
  StoreChildProof(n, mate_move, kFarLongLen);

  auto session = MakeSession();
  const auto result = ShortenOr(n, 9, session);

  ASSERT_TRUE(result.has_value());
  EXPECT_FALSE(WriteUndoActive());
  EXPECT_TRUE(session.shorten.far_longer_proof_failures.empty());
  const auto after = ChildEntry(n, mate_move);
  ASSERT_TRUE(after.has_value());
  EXPECT_EQ(after->pn, 0U);
  EXPECT_LE(after->len, MateLen{8});
}

// 読み足しの条件(根のOR、2手以上の木、根の作業の持ち主、TT書込みの取消し区間の外)を1つずつ外すと、何も読まない。
TEST_F(SearchCoreCoverageTest, ExtendRootUnknownProbesRunsOnlyUnderAllConditions) {
  RootNode n{kMateInNine, NodeType::kOrNode};
  n.Pos().set_nodes(&nodes_);
  auto session = MakeSession();
  const auto candidates = OrCandidates(n, session);
  ASSERT_GE(candidates.size(), 2U);

  // 対照: 条件を満たすと probe する。
  {
    auto control = candidates;
    const std::uint64_t before = NodeCount();
    ExtendRoot(n, control, session, 9, 6);
    EXPECT_GT(NodeCount(), before);
  }

  const auto expect_idle = [&](std::vector<ResolveCandidate> cs, PvConstructionSession& s, std::uint32_t node_max_len) {
    const auto snapshot = TakeSnapshot(n, cs);
    const std::uint64_t before = NodeCount();
    ExtendRoot(n, cs, s, node_max_len, 6);
    EXPECT_EQ(NodeCount(), before);
    EXPECT_EQ(TakeSnapshot(n, cs), snapshot);
  };

  expect_idle(candidates, session, /*node_max_len=*/1);

  auto not_owner = MakeSession(/*root_work_owner=*/false);
  expect_idle(candidates, not_owner, 9);

  core_.BeginTtWriteUndo();
  expect_idle(candidates, session, 9);
  core_.RollbackTtWriteUndo();

  // 根より深い局面は対象外。
  const Move first = candidates.front().move;
  const auto scope = n->DoMoveScoped(first);
  ASSERT_EQ(n->GetDepth(), 1);
  const auto deeper = OrCandidates(n, session);
  ASSERT_FALSE(deeper.empty());
  expect_idle(deeper, session, 9);
}

// 目標に届かなかった読み足しは、候補の値とTTを読み足す前へ戻す。node数は戻さない。
TEST_F(SearchCoreCoverageTest, ExtendRootUnknownProbesRollsBackWhenTargetIsNotReached) {
  RootNode n{kMateInNine, NodeType::kOrNode};
  n.Pos().set_nodes(&nodes_);
  auto session = MakeSession();
  auto candidates = OrCandidates(n, session);
  const auto snapshot = TakeSnapshot(n, candidates);
  const std::uint64_t before = NodeCount();

  ExtendRoot(n, candidates, session, 9, 6);

  EXPECT_GT(NodeCount(), before);
  EXPECT_FALSE(WriteUndoActive());
  EXPECT_EQ(TakeSnapshot(n, candidates), snapshot);
}

// 目標以下の証明を得た読み足しは、候補とTTへ書込みを残す。
TEST_F(SearchCoreCoverageTest, ExtendRootUnknownProbesKeepsProofWhenTargetIsReached) {
  RootNode n{kMateInNine, NodeType::kOrNode};
  const Move mate_move = SolveMateMove(n);
  n.Pos().set_nodes(&nodes_);
  auto session = MakeSession();
  auto candidates = OrCandidates(n, session);
  const auto mate = std::find_if(candidates.begin(), candidates.end(),
                                 [&](const ResolveCandidate& c) { return c.move == mate_move; });
  ASSERT_NE(mate, candidates.end());
  ASSERT_NE(mate->lookup.pn, 0U);

  ExtendRoot(n, candidates, session, 9, 8);

  EXPECT_FALSE(WriteUndoActive());
  EXPECT_EQ(mate->lookup.pn, 0U);
  EXPECT_LE(mate->lookup.len, MateLen{8});
  const auto entry = ChildEntry(n, mate_move);
  ASSERT_TRUE(entry.has_value());
  EXPECT_EQ(entry->pn, 0U);
  EXPECT_LE(entry->len, MateLen{8});
}

// 詰みの初手を指した後の AND 局面と、その応手の候補。値は証明済みで、手数だけ `lens` の順に偽って置く。
// 残りの応手は手数1にして、`lens` が先頭と次点になるようにする。
class SearchCoreAndDefenseTest : public SearchCoreCoverageTest {
 protected:
  SearchCoreAndDefenseTest() : n_{kMateInThree, NodeType::kOrNode} {
    n_.Pos().set_nodes(&nodes_);
    n_->DoMove(SolveMateMove(n_));
  }

  std::vector<ResolveCandidate> FakeAndCandidates(PvConstructionSession& session,
                                                  std::uint32_t longest_len,
                                                  std::uint32_t second_len) {
    std::vector<ResolveCandidate> candidates = ResolveCandidates(*n_, session.scratch);
    EXPECT_GE(candidates.size(), 2U);
    for (std::size_t i = 0; i < candidates.size(); ++i) {
      const std::uint32_t len = i == 0 ? longest_len : i == 1 ? second_len : 1;
      candidates[i].lookup = LookupEntry{};
      candidates[i].lookup.len = MateLen{static_cast<std::uint16_t>(len)};
    }
    SortResolveCandidates(candidates, PreferResolveMateAndCandidate);
    return candidates;
  }

  RootNode n_;
};

// 最長の応手が次点に僅差のとき、次点より短い詰みを探す確認を行う。確認で見つかれば候補の値を置き換えて書込みを残す。
TEST_F(SearchCoreAndDefenseTest, VerifyNarrowLongestDefenseReplacesLongestWhenShorterMateFound) {
  auto session = MakeSession();
  auto candidates = FakeAndCandidates(session, 33, 31);
  const std::uint64_t before = NodeCount();

  EXPECT_TRUE(Shorten().VerifyNarrowLongestDefense(*n_, candidates, session.probe_thpn_max, session));

  EXPECT_GT(NodeCount(), before);
  EXPECT_FALSE(WriteUndoActive());
  EXPECT_GT(session.shorten.spent_narrow_defense_nodes, 0U);
  EXPECT_EQ(session.shorten.narrow_defense_failures.Size(), 0U);
  EXPECT_EQ(candidates.front().lookup.pn, 0U);
  EXPECT_LE(candidates.front().lookup.len, MateLen{27});
  EXPECT_FALSE(candidates.front().lookup.resolved);
}

// 確認が上限に届かず見つけられなかったとき、書込みとnode数を確認前へ戻し、届かなかった確認を記録する。
// 同じ局面・目標では記録により、2度目は何も読まない。
TEST_F(SearchCoreAndDefenseTest, VerifyNarrowLongestDefenseRollsBackAndRecordsFailure) {
  PvWorkBudget::Scope work{0, "narrow_defense_nodes=1"};
  auto session = MakeSession();
  auto candidates = FakeAndCandidates(session, 33, 31);
  const auto snapshot = TakeSnapshot(n_, candidates);
  const Key board_key = n_->BoardKeyAfter(candidates.front().move);
  const Key path_key = n_->PathKeyAfter(candidates.front().move);

  EXPECT_FALSE(Shorten().VerifyNarrowLongestDefense(*n_, candidates, session.probe_thpn_max, session));

  EXPECT_FALSE(WriteUndoActive());
  EXPECT_EQ(TakeSnapshot(n_, candidates), snapshot);
  EXPECT_EQ(session.shorten.narrow_defense_failures.Size(), 1U);
  EXPECT_TRUE(session.shorten.narrow_defense_failures.Covers(board_key, path_key, 27, 1));
  EXPECT_FALSE(session.shorten.narrow_defense_failures.Covers(board_key, path_key, 27, 2));

  const std::uint64_t spent = session.shorten.spent_narrow_defense_nodes;
  EXPECT_FALSE(Shorten().VerifyNarrowLongestDefense(*n_, candidates, session.probe_thpn_max, session));
  EXPECT_EQ(session.shorten.spent_narrow_defense_nodes, spent);
}

// 確認の各条件を1つずつ外すと、何も読まずに false を返す。
TEST_F(SearchCoreAndDefenseTest, VerifyNarrowLongestDefenseSkipsWhenAnyConditionFails) {
  struct Case {
    const char* name;
    std::uint32_t longest, second;
    std::function<void(PvConstructionSession&, std::vector<ResolveCandidate>&)> spoil;
  };
  const std::vector<Case> cases = {
      {"gap too wide", 34, 31, nullptr},
      {"second too short", 30, 28, nullptr},
      {"nodes exhausted", 33, 31,
       [](auto& session, auto&) {
         session.shorten.spent_narrow_defense_nodes = PvWorkBudget::Default(PvLimit::kNarrowDefenseSessionNodes);
       }},
      {"verify active", 33, 31, [](auto& session, auto&) { session.shorten.narrow_defense_verify_active = true; }},
      {"single candidate", 33, 31, [](auto&, auto& candidates) { candidates.resize(1); }},
      {"longest unproven", 33, 31, [](auto&, auto& candidates) { candidates.front().lookup.pn = 1; }},
      {"second unproven", 33, 31, [](auto&, auto& candidates) { candidates[1].lookup.pn = 1; }},
      {"longest repetition", 33, 31, [](auto&, auto& candidates) { candidates.front().lookup.repetition_start = 3; }},
      {"second preferred", 31, 33, [](auto&, auto&) {}},
  };
  for (const auto& test_case : cases) {
    SCOPED_TRACE(test_case.name);
    auto session = MakeSession();
    auto candidates = FakeAndCandidates(session, test_case.longest, test_case.second);
    if (test_case.spoil) {
      test_case.spoil(session, candidates);
    }
    if (std::string_view{test_case.name} == "second preferred") {
      std::swap(candidates[0], candidates[1]);
      std::swap(candidates[0].lookup.len, candidates[1].lookup.len);
      candidates[0].lookup.len = MateLen{31};
      candidates[1].lookup.len = MateLen{33};
    }
    const std::uint64_t before = NodeCount();
    const std::uint64_t spent = session.shorten.spent_narrow_defense_nodes;
    EXPECT_FALSE(Shorten().VerifyNarrowLongestDefense(*n_, candidates, session.probe_thpn_max, session));
    EXPECT_EQ(NodeCount(), before);
    EXPECT_EQ(session.shorten.spent_narrow_defense_nodes, spent);
    EXPECT_EQ(session.shorten.narrow_defense_failures.Size(), 0U);
  }

  {
    SCOPED_TRACE("root_work_owner is false");
    auto session = MakeSession(/*root_work_owner=*/false);
    auto candidates = FakeAndCandidates(session, 33, 31);
    const std::uint64_t before = NodeCount();
    EXPECT_FALSE(Shorten().VerifyNarrowLongestDefense(*n_, candidates, session.probe_thpn_max, session));
    EXPECT_EQ(NodeCount(), before);
  }
  {
    SCOPED_TRACE("write undo active");
    auto session = MakeSession();
    auto candidates = FakeAndCandidates(session, 33, 31);
    core_.BeginTtWriteUndo();
    const std::uint64_t before = NodeCount();
    EXPECT_FALSE(Shorten().VerifyNarrowLongestDefense(*n_, candidates, session.probe_thpn_max, session));
    EXPECT_EQ(NodeCount(), before);
    core_.RollbackTtWriteUndo();
  }
  {
    SCOPED_TRACE("failure already recorded");
    auto session = MakeSession();
    auto candidates = FakeAndCandidates(session, 33, 31);
    session.shorten.narrow_defense_failures.Record(n_->BoardKeyAfter(candidates.front().move),
                                                   n_->PathKeyAfter(candidates.front().move), 27,
                                                   NarrowDefenseFailureLog::kExhaustive);
    const std::uint64_t before = NodeCount();
    EXPECT_FALSE(Shorten().VerifyNarrowLongestDefense(*n_, candidates, session.probe_thpn_max, session));
    EXPECT_EQ(NodeCount(), before);
  }
}

// 最長の応手が次点より64手以上長いとき、次点の手数+1以内の有限探索で読み直す。見つかれば全応手をTTから引き直す。
TEST_F(SearchCoreAndDefenseTest, ProbeWideLongestDefenseRefreshesAllCandidatesWhenMateFound) {
  auto session = MakeSession();
  session.root_construction = true;
  // 本来の手数は2手。次点を3手と偽ると目標は4手で、必ず見つかる。
  auto candidates = FakeAndCandidates(session, 67, 3);
  auto all_candidates = candidates;
  const std::uint64_t before = NodeCount();

  EXPECT_TRUE(Shorten().ProbeWideLongestDefense(*n_, candidates, all_candidates, session));

  EXPECT_GT(NodeCount(), before);
  EXPECT_GT(session.shorten.spent_wide_defense_nodes, 0U);
  EXPECT_EQ(session.shorten.wide_defense_failures.Size(), 0U);
  // 引き直した値は、偽の手数ではなくTTの証明の手数になる。
  for (const auto& candidate : all_candidates) {
    EXPECT_LE(candidate.lookup.len, MateLen{4});
  }
}

// 目標内に詰みが無いと、見つけられず、全応手は引き直さない。届かなかった確認は記録して繰り返さない。
TEST_F(SearchCoreAndDefenseTest, ProbeWideLongestDefenseRecordsFailureWhenMateIsNotFound) {
  auto session = MakeSession();
  session.root_construction = true;
  // 次点を0手と偽ると目標は1手で、2手の詰みは届かない。
  auto candidates = FakeAndCandidates(session, 64, 0);
  auto all_candidates = candidates;
  const auto snapshot = TakeSnapshot(n_, all_candidates);
  const Key board_key = n_->BoardKey();
  const Key path_key = n_->GetPathKey();

  EXPECT_FALSE(Shorten().ProbeWideLongestDefense(*n_, candidates, all_candidates, session));

  EXPECT_GT(session.shorten.spent_wide_defense_nodes, 0U);
  EXPECT_EQ(session.shorten.wide_defense_failures.Size(), 1U);
  EXPECT_TRUE(session.shorten.wide_defense_failures.Covers(board_key, path_key, 1,
                                                           PvWorkBudget::Default(PvLimit::kWideDefenseNodes)));
  for (std::size_t i = 0; i < all_candidates.size(); ++i) {
    EXPECT_EQ(all_candidates[i].lookup.len, candidates[i].lookup.len);
  }
  EXPECT_EQ(TakeSnapshot(n_, all_candidates).candidates, snapshot.candidates);

  const std::uint64_t spent = session.shorten.spent_wide_defense_nodes;
  EXPECT_FALSE(Shorten().ProbeWideLongestDefense(*n_, candidates, all_candidates, session));
  EXPECT_EQ(session.shorten.spent_wide_defense_nodes, spent);
}

// 読み直しの条件を1つずつ外すと、何も読まずに false を返す。
TEST_F(SearchCoreAndDefenseTest, ProbeWideLongestDefenseSkipsWhenAnyConditionFails) {
  struct Case {
    const char* name;
    std::uint32_t longest, second;
    std::function<void(PvConstructionSession&, std::vector<ResolveCandidate>&)> spoil;
  };
  const std::vector<Case> cases = {
      {"gap too narrow", 66, 3, nullptr},
      {"not root construction", 67, 3, [](auto& session, auto&) { session.root_construction = false; }},
      {"not work owner", 67, 3, nullptr},
      {"verify active", 67, 3, [](auto& session, auto&) { session.shorten.narrow_defense_verify_active = true; }},
      {"nodes exhausted", 67, 3,
       [](auto& session, auto&) {
         session.shorten.spent_wide_defense_nodes = PvWorkBudget::Default(PvLimit::kWideDefenseSessionNodes);
       }},
      {"single candidate", 67, 3, [](auto&, auto& candidates) { candidates.resize(1); }},
      {"longest unproven", 67, 3, [](auto&, auto& candidates) { candidates.front().lookup.pn = 1; }},
      {"second unproven", 67, 3, [](auto&, auto& candidates) { candidates[1].lookup.pn = 1; }},
      {"longest repetition", 67, 3, [](auto&, auto& candidates) { candidates.front().lookup.repetition_start = 3; }},
      {"second repetition", 67, 3, [](auto&, auto& candidates) { candidates[1].lookup.repetition_start = 3; }},
  };
  for (const auto& test_case : cases) {
    SCOPED_TRACE(test_case.name);
    auto session = MakeSession(/*root_work_owner=*/std::string_view{test_case.name} != "not work owner");
    session.root_construction = true;
    auto candidates = FakeAndCandidates(session, test_case.longest, test_case.second);
    if (test_case.spoil) {
      test_case.spoil(session, candidates);
    }
    auto all_candidates = candidates;
    const std::uint64_t before = NodeCount();
    const std::uint64_t spent = session.shorten.spent_wide_defense_nodes;
    EXPECT_FALSE(Shorten().ProbeWideLongestDefense(*n_, candidates, all_candidates, session));
    EXPECT_EQ(NodeCount(), before);
    EXPECT_EQ(session.shorten.spent_wide_defense_nodes, spent);
    EXPECT_EQ(session.shorten.wide_defense_failures.Size(), 0U);
  }

  SCOPED_TRACE("failure already recorded");
  auto session = MakeSession();
  session.root_construction = true;
  auto candidates = FakeAndCandidates(session, 67, 3);
  auto all_candidates = candidates;
  session.shorten.wide_defense_failures.Record(n_->BoardKey(), n_->GetPathKey(), 4,
                                               NarrowDefenseFailureLog::kExhaustive);
  const std::uint64_t before = NodeCount();
  EXPECT_FALSE(Shorten().ProbeWideLongestDefense(*n_, candidates, all_candidates, session));
  EXPECT_EQ(NodeCount(), before);
}

// 未解決の初手を probe して証明できたら調べ残しは立てず `resolved` にする。
// 証明できない手は調べ残しとして記録し、`resolved` にしない。
TEST_F(SearchCoreCoverageTest, UnknownChildProbeMarksAlternativesIncompleteOnlyWhenUnsettled) {
  RootNode n{kMateInThree, NodeType::kOrNode};
  const Move mate_move = SolveMateMove(n);
  n.Pos().set_nodes(&nodes_);
  auto session = MakeSession();
  auto candidates = OrCandidates(n, session);
  const auto find = [&](bool mate) {
    return std::find_if(candidates.begin(), candidates.end(),
                        [&](const ResolveCandidate& c) { return (c.move == mate_move) == mate; });
  };
  auto* unsettled = &*find(false);
  ASSERT_NE(unsettled->lookup.pn, 0U);
  ShortenUnknownChild(n, session, candidates, *unsettled);
  EXPECT_TRUE(unsettled->alternatives_incomplete);
  EXPECT_TRUE(session.alternatives_incomplete);
  EXPECT_FALSE(unsettled->lookup.resolved);

  // probe のしきい値は pn の少し先までなので、証明できるまで同じ候補を読み足す。
  auto* settled = &*find(true);
  ASSERT_NE(settled->lookup.pn, 0U);
  for (int i = 0; i < 64 && settled->lookup.pn != 0; ++i) {
    session.alternatives_incomplete = false;
    settled->alternatives_incomplete = false;
    ShortenUnknownChild(n, session, candidates, *settled);
  }
  EXPECT_EQ(settled->lookup.pn, 0U);
  // session 側の調べ残しは、証明した先の再帰が立てることもあるので、候補自身の値だけを見る。
  EXPECT_FALSE(settled->alternatives_incomplete);
  EXPECT_TRUE(settled->lookup.resolved);
}

// 調べ残しの印は段の始めに戻り、次の段では、その段で探し残した代替手だけで立つ。
TEST_F(SearchCoreCoverageTest, AlternativesIncompleteIsClearedAtEachRefinementIteration) {
  RootNode n{kMateInThree, NodeType::kOrNode};
  const Move mate_move = SolveMateMove(n);
  n.Pos().set_nodes(&nodes_);
  auto session = MakeSession();
  EXPECT_FALSE(session.alternatives_incomplete);

  auto candidates = OrCandidates(n, session);
  auto unsettled = std::find_if(candidates.begin(), candidates.end(),
                                [&](const ResolveCandidate& c) { return c.move != mate_move && c.lookup.pn != 0; });
  ASSERT_NE(unsettled, candidates.end());
  ShortenUnknownChild(n, session, candidates, *unsettled);
  EXPECT_TRUE(session.alternatives_incomplete);

  session.BeginRefinementIteration();
  EXPECT_FALSE(session.alternatives_incomplete);

  // 代替手を探し残さない段では立たない。証明済みの候補だけを読む。
  auto proven = std::find_if(candidates.begin(), candidates.end(),
                             [&](const ResolveCandidate& c) { return c.move == mate_move; });
  ASSERT_NE(proven, candidates.end());
  for (int i = 0; i < 64 && proven->lookup.pn != 0; ++i) {
    ShortenUnknownChild(n, session, candidates, *proven);
  }
  ASSERT_EQ(proven->lookup.pn, 0U);
  session.BeginRefinementIteration();
  ShortenUnknownChild(n, session, candidates, *proven);
  EXPECT_FALSE(session.alternatives_incomplete);
}

// probe の node 上限は、その1回の probe だけを打ち切る。上限が無ければ証明まで読む。
TEST_F(SearchCoreCoverageTest, ProbeAndNodeLimitStopsOnlyThatProbe) {
  RootNode n{kMateInNine, NodeType::kOrNode};
  const Move mate_move = SolveMateMove(n);
  n.Pos().set_nodes(&nodes_);
  auto session = MakeSession();

  const auto probe = [&](std::uint64_t node_limit, std::uint64_t* spent) {
    tt_.Clear();
    const auto scope = n->DoMoveScoped(mate_move);
    const std::uint64_t before = NodeCount();
    const auto entry = ProbeAndWithLimit(n, MateLen{9}, session, node_limit);
    *spent = NodeCount() - before;
    return entry;
  };

  std::uint64_t unlimited_spent = 0;
  const auto unlimited = probe(0, &unlimited_spent);
  ASSERT_EQ(unlimited.pn, 0U);
  ASSERT_GT(unlimited_spent, 10U);

  std::uint64_t limited_spent = 0;
  const auto limited = probe(5, &limited_spent);
  EXPECT_NE(limited.pn, 0U);
  EXPECT_LT(limited_spent, unlimited_spent);
  // 上限に達した後は、再帰の途中の局面を返すだけの数手で止まる。
  EXPECT_LE(limited_spent, 5U + 16U);

  // 上限は次の probe へ持ち越さない。
  std::uint64_t again_spent = 0;
  const auto again = probe(0, &again_spent);
  EXPECT_EQ(again.pn, 0U);
}

// 他スレッドが探索中の最善手と同程度に有望な次善手があれば、次善手を先に展開する。
TEST_F(SearchCoreCoverageTest, BusySwitchExpandsSecondMoveWhileBestMoveIsBusy) {
  const auto baseline = SearchWithBusyMoves(4, 2, false, false);
  ASSERT_TRUE(baseline.first_searched);

  const auto switched = SearchWithBusyMoves(4, 2, true, false);
  EXPECT_FALSE(switched.first_searched);
  EXPECT_TRUE(switched.second_searched);
}

// 手順構築中(session あり)は、他スレッドが探索中でも最善手を切り替えない。
TEST_F(SearchCoreCoverageTest, BusySwitchIsSkippedWhileConstructingPv) {
  const auto without_session = SearchWithBusyMoves(4, 2, true, false, false);
  ASSERT_FALSE(without_session.first_searched);
  ASSERT_TRUE(without_session.second_searched);

  const auto with_session = SearchWithBusyMoves(4, 2, true, false, true);
  EXPECT_TRUE(with_session.first_searched);
}

// 切替の条件が1つでも欠けたら、最善手をそのまま展開する。
TEST_F(SearchCoreCoverageTest, BusySwitchKeepsBestMoveWhenAnyConditionFails) {
  SCOPED_TRACE("single thread: BusyTable is disabled");
  EXPECT_TRUE(SearchWithBusyMoves(4, 1, true, false).first_searched);

  SCOPED_TRACE("second move is busy too");
  EXPECT_TRUE(SearchWithBusyMoves(4, 2, true, true).first_searched);

  SCOPED_TRACE("root node never switches");
  EXPECT_TRUE(SearchWithBusyMoves(0, 2, true, false).first_searched);
}

// 合駒の迂回の判定。最長が次点より64手以上長く次点の2倍以下の合駒で、次の攻方の手がその合駒を取るときだけ true。
TEST(InterpositionDetourTest, RequiresGapInterpositionAndCapture) {
  TestNode n{"+R7k/6bp1/9/9/9/9/9/9/9 w rb4g4s4n4l17p 1", NodeType::kAndNode};
  const Move drop = make_move_drop(LANCE, SQ_21, WHITE);
  const Move capture = make_move(SQ_91, SQ_21, B_DRAGON);
  const MateLen second{100};

  EXPECT_TRUE(IsInterpositionDetour(*n, drop, MateLen{164}, second, capture));
  EXPECT_FALSE(IsInterpositionDetour(*n, drop, MateLen{163}, second, capture));
  EXPECT_FALSE(IsInterpositionDetour(*n, drop, MateLen{164}, second, make_move(SQ_91, SQ_81, B_DRAGON)));
  EXPECT_FALSE(IsInterpositionDetour(*n, drop, MateLen{164}, second, MOVE_NONE));
  EXPECT_FALSE(IsInterpositionDetour(*n, make_move(SQ_11, SQ_12, W_KING), MateLen{164}, second,
                                     make_move(SQ_91, SQ_12, B_DRAGON)));
}

// 次点の2倍より長い合駒は問題の本筋として外す。dificulu-10 は 617 手対 13 手、dificulu-05 は 797 手対 643 手。
TEST(InterpositionDetourTest, SkipsInterpositionMuchLongerThanSecond) {
  TestNode n{"+R7k/6bp1/9/9/9/9/9/9/9 w rb4g4s4n4l17p 1", NodeType::kAndNode};
  const Move drop = make_move_drop(LANCE, SQ_21, WHITE);
  const Move capture = make_move(SQ_91, SQ_21, B_DRAGON);

  EXPECT_TRUE(IsInterpositionDetour(*n, drop, MateLen{200}, MateLen{100}, capture));
  EXPECT_FALSE(IsInterpositionDetour(*n, drop, MateLen{202}, MateLen{100}, capture));
  EXPECT_TRUE(IsInterpositionDetour(*n, drop, MateLen{797}, MateLen{643}, capture));
  EXPECT_FALSE(IsInterpositionDetour(*n, drop, MateLen{617}, MateLen{13}, capture));
  EXPECT_FALSE(IsInterpositionDetour(*n, drop, MateLen{595}, MateLen{5}, capture));
}

// 迂回の道筋で次点の応手からも辿る条件。手数の差によらず、次の攻方の手が合駒を取るときだけ true。
TEST(InterpositionDetourTest, CapturedInterpositionIgnoresLengthGap) {
  TestNode n{"+R7k/6bp1/9/9/9/9/9/9/9 w rb4g4s4n4l17p 1", NodeType::kAndNode};
  const Move drop = make_move_drop(LANCE, SQ_21, WHITE);

  EXPECT_TRUE(IsCapturedInterposition(*n, drop, make_move(SQ_91, SQ_21, B_DRAGON)));
  EXPECT_FALSE(IsCapturedInterposition(*n, drop, make_move(SQ_91, SQ_81, B_DRAGON)));
  EXPECT_FALSE(IsCapturedInterposition(*n, drop, MOVE_NONE));
  EXPECT_FALSE(IsCapturedInterposition(*n, make_move(SQ_11, SQ_12, W_KING), make_move(SQ_91, SQ_12, B_DRAGON)));
}

// 1回の上限は per_run、合計は session で打ち切る。
TEST(InterpositionDetourTest, BudgetCutsOffAtPerRunAndSessionLimits) {
  auto budget = PvWorkBudget::Share::PerRun(100, 150);
  EXPECT_EQ(budget.NextNodeLimit(), 100U);
  budget.start_nodes = 100;
  EXPECT_EQ(budget.NextNodeLimit(), 50U);
  budget.start_nodes = 150;
  EXPECT_EQ(budget.NextNodeLimit(), 0U);
  budget.start_nodes = 200;
  EXPECT_EQ(budget.NextNodeLimit(), 0U);
}

// 上限内で解けなければ通常TTへ写さず、解ければ短い証明を写す。使った node 数は予算へ数える。
TEST_F(SearchCoreCoverageTest, DetourResolveExportsOnlyWhenSolvedWithinLimit) {
  RootNode n{kMateInNine, NodeType::kOrNode};
  n.Pos().set_nodes(&nodes_);

  auto tight = PvWorkBudget::Share::PerRun(1, 1);
  DetourResolveStats tight_stats;
  Interposition().ResolveDetourAfterInterposition(*n, tight, tight_stats);
  EXPECT_EQ(tight_stats.targets, 1U);
  EXPECT_EQ(tight_stats.proven, 0U);
  EXPECT_EQ(tight_stats.exported, 0U);
  EXPECT_EQ(tight.start_nodes, tight_stats.nodes);
  EXPECT_EQ(tight.NextNodeLimit(), 0U);
  EXPECT_NE(tt_.Retrieve<LookupMode::kExactLen>(*n).result.Pn(), 0U);

  auto wide = PvWorkBudget::Share::PerRun(1000000, 1000000);
  DetourResolveStats wide_stats;
  Interposition().ResolveDetourAfterInterposition(*n, wide, wide_stats);
  EXPECT_EQ(wide_stats.proven, 1U);
  EXPECT_EQ(wide_stats.exported, 1U);
  EXPECT_GT(wide_stats.stored, 0U);
  EXPECT_EQ(tt_.Retrieve<LookupMode::kExactLen>(*n).result.Pn(), 0U);
}

}  // namespace komori::search
