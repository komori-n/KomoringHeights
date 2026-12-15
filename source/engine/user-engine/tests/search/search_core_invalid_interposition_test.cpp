#include <algorithm>
#include <atomic>
#include <cstdint>
#include <limits>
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
}  // namespace

class SearchCoreInvalidInterpositionTest : public testing::Test {
 protected:
  SearchCoreInvalidInterpositionTest()
      : monitor_{Span<std::atomic_uint64_t*>{node_counters_},
                 &stop_,
                 /*tt_capacity=*/1,
                 /*pv_interval_ms=*/1000,
                 /*time_limit_ms=*/std::numeric_limits<TimePoint>::max(),
                 std::numeric_limits<std::uint64_t>::max(),
                 /*num_threads=*/1},
        core_{monitor_, tt_, root_moves_, 0, false, false, 1, /*enable_pv_redundant_interposition=*/true} {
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

  static const ResolveCandidate& Find(const std::vector<ResolveCandidate>& candidates, const std::string& move) {
    const auto it = std::find_if(candidates.begin(), candidates.end(),
                                 [&](const ResolveCandidate& candidate) { return USI::move(candidate.move) == move; });
    EXPECT_NE(it, candidates.end()) << move;
    return *it;
  }

  void Mark(TestNode& n, std::vector<ResolveCandidate>& candidates, PvConstructionSession& session) {
    core_.interposition_.MarkInvalidInterpositions(*n, candidates, session);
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
  EXPECT_FALSE(drop.invalid_drop);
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
  EXPECT_FALSE(drop.invalid_drop);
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
  EXPECT_TRUE(drop.invalid_drop);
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
  EXPECT_TRUE(drop.invalid_drop);
}

}  // namespace komori::search
