#include <algorithm>
#include <atomic>
#include <cstddef>
#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <usi.h>

#include "komori/search/pv/certificate/witness_traversal.hpp"
#include "search/pv_completed_state_test_helper.hpp"
#include "test_lib.hpp"

namespace komori::search {
namespace {
// 王手と玉の往復を繰り返す合法な長い選択手順。詰みは要らず、走査と復元だけを検証する。
constexpr const char* kCycle[] = {"2c1c", "1a2a", "1c2c", "2a1a"};
constexpr std::size_t kLongLineSize = 1524;

class PvWitnessTraversalTest : public testing::Test {
 protected:
  void SetUp() override {
    position_.set("8k/5G3/6GR1/7N1/9/9/9/9/K8 b - 1", &state_, nullptr);
    n_ = std::make_unique<Node>(position_, NodeType::kOrNode, 334334, 0);
    n_->Pos().set_nodes(&nodes_);
    auto& n = *n_;
    const auto next_move = [&] { return USI::to_move(n.Pos(), kCycle[n.GetDepth() % 4]); };
    const auto first = next_move();
    ASSERT_NE(first, MOVE_NONE);
    n.DoMove(first);
    before_context_ = Context(n);
    before_sfen_ = n.Pos().sfen();
    const auto& history = n.MovesFromStart();
    before_history_.assign(history.begin(), history.end());
    while (line_.size() < kLongLineSize) {
      const auto move = next_move();
      ASSERT_NE(move, MOVE_NONE);
      ASSERT_TRUE(n.Pos().legal(move));
      ASSERT_TRUE(n.GetNodeType() != NodeType::kOrNode || n.Pos().gives_check(move));
      auto witness = std::make_shared<PvWitnessNode>();
      witness->SetMove(move);
      EXPECT_TRUE(TrySetPvContextForTest(*witness, Context(n)));
      if (!line_.empty()) {
        line_.back()->SetNext(witness);
      }
      line_.push_back(witness);
      n.DoMove(move);
    }
    while (n.GetDepth() > static_cast<Depth>(before_context_[4])) {
      n.UndoMove();
    }
  }

  static PvWitnessContext Context(const Node& n) {
    return {n.BoardKey(), n.GetPathKey(), n.OrHand(), n.AndHand(), n.GetDepth(), n.GetNodeType()};
  }
  void CheckRestored() {
    const auto& n = *n_;
    EXPECT_EQ(Context(n), before_context_);
    EXPECT_EQ(n.Pos().sfen(), before_sfen_);
    EXPECT_TRUE(std::equal(before_history_.begin(), before_history_.end(), n.MovesFromStart().begin(),
                           n.MovesFromStart().end()));
    EXPECT_FALSE(n.RepetitionStart());
  }
  Position position_;
  StateInfo state_;
  std::unique_ptr<Node> n_;
  std::vector<PvNodePtr<PvWitnessNode>> line_;
  PvWitnessContext before_context_{};
  std::string before_sfen_;
  std::vector<Move> before_history_;
  std::atomic_uint64_t nodes_{0};
};

TEST_F(PvWitnessTraversalTest, LongSelectedLineVisitsEveryChildBeforeItsParentAndRestoresHistory) {
  auto& n = *n_;
  auto remaining = line_.size();
  const auto visitor = [&](const PvWitnessNode* witness) {
    EXPECT_EQ(witness, line_[--remaining].get());
    EXPECT_EQ(witness->Context(), Context(n));
    EXPECT_EQ(n.MovesFromStart().size(), remaining + before_history_.size());
    return false;
  };
  EXPECT_FALSE(VisitSelectedPvWitnessChildFirst(n, line_.front().get(), kAlwaysFalse, visitor));
  EXPECT_EQ(remaining, 0U);
  CheckRestored();
}

TEST_F(PvWitnessTraversalTest, SuccessfulDeepChildRestoresAllMovesAndSkipsAncestors) {
  auto& n = *n_;
  unsigned visits = 0;
  EXPECT_TRUE(VisitSelectedPvWitnessChildFirst(n, line_.front().get(), kAlwaysFalse, [&](const PvWitnessNode* witness) {
    ++visits;
    EXPECT_EQ(witness, line_.back().get());
    EXPECT_EQ(witness->Context(), Context(n));
    return true;
  }));
  EXPECT_EQ(visits, 1U);
  CheckRestored();
}

TEST_F(PvWitnessTraversalTest, StoppedOrStaleChildContinuesAtVisitedParentAndRestoresHistory) {
  for (const bool stale : {false, true}) {
    auto& n = *n_;
    const auto original = line_[300]->Context();
    if (stale) {
      MutatePvCompletedContextForTest(*line_[300], [&](auto& value) { ++value.path_key; });
    }
    std::size_t remaining = 300;
    EXPECT_FALSE(VisitSelectedPvWitnessChildFirst(
        n, line_.front().get(), [&] { return !stale && n.GetDepth() == 301; },
        [&](const PvWitnessNode* witness) {
          EXPECT_EQ(witness, line_[--remaining].get());
          EXPECT_EQ(witness->Context(), Context(n));
          return false;
        }));
    EXPECT_EQ(remaining, 0U);
    EXPECT_TRUE(TrySetPvContextForTest(*line_[300], original));
    CheckRestored();
  }
}

TEST_F(PvWitnessTraversalTest, IllegalSelectedEdgeDoesNotEnterChild) {
  auto& n = *n_;
  line_[300]->SetMove(MOVE_NONE);
  std::size_t remaining = 301;
  EXPECT_FALSE(
      VisitSelectedPvWitnessChildFirst(n, line_.front().get(), kAlwaysFalse, [&](const PvWitnessNode* witness) {
        EXPECT_EQ(witness, line_[--remaining].get());
        EXPECT_EQ(witness->Context(), Context(n));
        return false;
      }));
  EXPECT_EQ(remaining, 0U);
  CheckRestored();
}
// 既存depth-limit unitと同じ合法周期をprefixだけ千日手判定なしで再生する。
// 境界の最後の4手は通常DoMove/UndoMoveで処理し、4000要素を越えずに全履歴へ戻る。
TEST(PvWitnessTraversalBoundaryTest, ActualLengthHistorySnapshotAndWalkRestoreAt4000Capacity) {
  Position position;
  StateInfo state;
  std::atomic_uint64_t nodes{0};
  position.set("8k/5G3/6GR1/7N1/9/9/9/9/K8 b - 1", &state, nullptr);
  position.set_nodes(&nodes);
  auto node = std::make_unique<Node>(position, NodeType::kOrNode);
  const auto context = [](const Node& n) {
    return PvWitnessContext{n.BoardKey(), n.GetPathKey(), n.OrHand(), n.AndHand(), n.GetDepth(), n.GetNodeType()};
  };
  const char* cycle[] = {"2c1c", "1a2a", "1c2c", "2a1a"};
  const auto next_move = [&] { return USI::to_move(node->Pos(), cycle[node->GetDepth() % 4]); };
  while (node->GetDepth() < kMaxDepthFromRoot - 4) {
    const auto move = next_move();
    ASSERT_NE(move, MOVE_NONE);
    ASSERT_TRUE(node->Pos().legal(move));
    node->DoMove<kSkipRepetitionJudge>(move);
  }
  const auto before = context(*node);
  const auto sfen = node->Pos().sfen();
  const auto& moves = node->MovesFromStart();
  const std::vector<Move> original{moves.begin(), moves.end()};
  PvSelectedRepairFrontier frontier;
  std::vector<PvNodePtr<PvWitnessNode>> witness;
  for (unsigned i = 0; i <= 4; ++i) {
    auto item = std::make_shared<PvWitnessNode>();
    EXPECT_TRUE(TrySetPvContextForTest(*item, context(*node)));
    MutatePvCompletedUpdateForTest(*item, [&](auto& value) { value.len = MateLen{5}; });
    item->SetMove(i == 4 ? MOVE_NONE : next_move());
    if (!witness.empty()) {
      witness.back()->SetNext(item);
    }
    witness.push_back(item);
    if (i == 2) {
      frontier.or_proposals.emplace_back();
      auto& proposal = frontier.or_proposals.back();
      proposal.context = item->Context();
      proposal.move = item->GetMove();
      proposal.max_len = MateLen{1};
      for (const auto move : node->MovesFromStart()) {
        proposal.history.Push(move);
      }
    }
    if (i != 4) {
      ASSERT_TRUE(node->Pos().legal(item->GetMove()));
      ASSERT_TRUE(node->GetNodeType() != NodeType::kOrNode || node->Pos().gives_check(item->GetMove()));
      node->DoMove(item->GetMove());
    }
  }
  ASSERT_EQ(node->GetDepth(), kMaxDepthFromRoot);
  ASSERT_EQ(node->MovesFromStart().size(), static_cast<unsigned>(kMaxDepthFromRoot));
  for (unsigned i = 0; i < 4; ++i) {
    node->UndoMove();
  }
  frontier.selected = witness.front();
  std::vector<Move> snapshot;
  unsigned remaining = 5;
  const auto visitor = [&](const PvWitnessNode* expected) {
    EXPECT_EQ(expected, witness[--remaining].get());
    EXPECT_EQ(expected->Context(), context(*node));
    if (node->GetNodeType() == NodeType::kOrNode) {
      const auto& current = node->MovesFromStart();
      snapshot.assign(current.begin(), current.end());
      const Span<const Move> view{snapshot};
      EXPECT_EQ(frontier.MatchesOrProposal(frontier.or_proposals.front(), expected, view), remaining == 2);
      // probeの着手中にもsnapshotは変わらず、参照/iteratorをNode履歴の変化へ依存させない。
      if (remaining == 2) {
        const auto board_before = node->Pos().sfen();
        const auto path_before = node->GetPathKey();
        const auto stable_data = snapshot.data();
        {
          const auto move_scope = node->DoMoveScoped(next_move());
          EXPECT_EQ(snapshot.data(), stable_data);
          EXPECT_EQ(view.size(), static_cast<unsigned>(kMaxDepthFromRoot - 2));
          EXPECT_TRUE(frontier.MatchesOrProposal(frontier.or_proposals.front(), expected, view));
        }
        EXPECT_EQ(node->Pos().sfen(), board_before);
        EXPECT_EQ(node->GetPathKey(), path_before);
        EXPECT_TRUE(frontier.MatchesOrProposal(frontier.or_proposals.front(), expected, view));
        const Span<const Move> shorter{snapshot.data(), snapshot.size() - 1};
        EXPECT_FALSE(frontier.MatchesOrProposal(frontier.or_proposals.front(), expected, shorter));
        snapshot.back() = MOVE_NONE;
        EXPECT_FALSE(frontier.MatchesOrProposal(frontier.or_proposals.front(), expected, view));
      }
    }
    return false;
  };
  EXPECT_FALSE(VisitSelectedPvWitnessChildFirst(*node, witness.front().get(), kAlwaysFalse, visitor));
  EXPECT_EQ(remaining, 0U);
  EXPECT_EQ(context(*node), before);
  EXPECT_EQ(node->Pos().sfen(), sfen);
  EXPECT_TRUE(
      std::equal(original.begin(), original.end(), node->MovesFromStart().begin(), node->MovesFromStart().end()));
  EXPECT_FALSE(node->RepetitionStart());
}
// Findは鎖の先頭側で最初に一致したnodeを返し、selectedの付け替えに索引が追従する。
TEST(PvSelectedRepairFrontierFindTest, ReturnsFirstMatchAndFollowsSelectedReassignment) {
  const auto make_context = [](Key board_key) {
    PvWitnessContext context;
    context.board_key = board_key;
    return context;
  };
  std::vector<std::shared_ptr<PvWitnessNode>> chain;
  const Key keys[] = {1, 2, 3, 2};  // 4番目は2番目と同じcontext。
  for (const Key key : keys) {
    auto item = std::make_shared<PvWitnessNode>();
    ASSERT_TRUE(TrySetPvContextForTest(*item, make_context(key)));
    if (!chain.empty()) {
      chain.back()->SetNext(item);
    }
    chain.push_back(item);
  }

  PvSelectedRepairFrontier frontier;
  EXPECT_EQ(frontier.Find(make_context(1)), nullptr);  // 未選択。
  frontier.selected = chain[0];
  EXPECT_EQ(frontier.Find(make_context(1)), chain[0].get());
  EXPECT_EQ(frontier.Find(make_context(2)), chain[1].get());  // 重複は先頭側。
  EXPECT_EQ(frontier.Find(make_context(3)), chain[2].get());
  EXPECT_EQ(frontier.Find(make_context(9)), nullptr);

  frontier.selected = chain[2];  // 途中から選び直すと、それ以前のnodeは見つからない。
  EXPECT_EQ(frontier.Find(make_context(1)), nullptr);
  EXPECT_EQ(frontier.Find(make_context(2)), chain[3].get());
  EXPECT_EQ(frontier.Find(make_context(3)), chain[2].get());

  frontier.Begin(chain[1]);
  EXPECT_EQ(frontier.Find(make_context(2)), chain[1].get());
  EXPECT_EQ(frontier.Find(make_context(3)), chain[2].get());
  frontier.Begin(nullptr);
  EXPECT_EQ(frontier.Find(make_context(2)), nullptr);
}
}  // namespace
}  // namespace komori::search
