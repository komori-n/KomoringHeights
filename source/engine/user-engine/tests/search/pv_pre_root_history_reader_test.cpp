#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "komori/search/pv/certificate/proof_certificate_reader.hpp"
#include "komori/search/pv/types/witness_helpers.hpp"
#include "komori/shogi/node.hpp"
#include "test_lib.hpp"
#include "usi.h"

namespace komori::search {
namespace {
// usi_final_pv_test の CAPTURE_TREE_HISTORY に玉方の歩 3h を足した局面。棋譜の初期局面が3回現れており、
// 根で 5e4d と指すと玉方の G*3e が4回目の千日手になる。棋譜を除けば5手以内の詰みは 5e4d からの5手詰だけになる。
constexpr const char* kStartSfen = "9/1s7/9/5B3/5Bg2/5+R3/8k/6p2/6S2 b r3g2s4n4l17p 7";
const std::vector<std::string> kHistory{"4d5e", "3e2e", "5e4d", "2e3e", "4d5e", "3e2e", "5e4d", "2e3e",
                                        "4f3e", "8b9a", "G*1f", "1g1f", "4d5e", "1f1g", "3e4f", "9a8b"};
constexpr const char* kRootSfen = "9/1s7/9/9/4BB3/5+R3/8k/6p2/6S2 b r4g2s4n4l17p 23";

bool MatedWithin(Position& pos, int depth);

std::optional<Move> MateMoveWithin(Position& pos, int depth, Move preferred) {
  if (depth <= 0) {
    return std::nullopt;
  }
  std::vector<Move> checks;
  for (const Move move : MoveList<LEGAL_ALL>{pos}) {
    if (pos.gives_check(move)) {
      checks.insert(move == preferred ? checks.begin() : checks.end(), move);
    }
  }
  for (const Move move : checks) {
    StateInfo state;
    pos.do_move(move, state);
    const bool mated = MatedWithin(pos, depth - 1);
    pos.undo_move(move);
    if (mated) {
      return move;
    }
  }
  return std::nullopt;
}

bool MatedWithin(Position& pos, int depth) {
  const MoveList<LEGAL_ALL> moves{pos};
  if (moves.size() == 0) {
    return true;
  }
  for (const Move move : moves) {
    StateInfo state;
    pos.do_move(move, state);
    const bool mated = MateMoveWithin(pos, depth - 1, MOVE_NONE).has_value();
    pos.undo_move(move);
    if (!mated) {
      return false;
    }
  }
  return true;
}

class PvPreRootHistoryReaderTest : public ::testing::Test {
 protected:
  void SetUp() override {
    plain_pos_.set(kRootSfen, &plain_state_, Threads[0]);
    plain_ = std::make_unique<Node>(plain_pos_, NodeType::kOrNode);
    history_pos_.set(kStartSfen, &history_state_, Threads[0]);
    for (const auto& usi : kHistory) {
      const Move move = USI::to_move(history_pos_, usi);
      ASSERT_NE(move, MOVE_NONE) << usi;
      history_pos_.do_move(move, states_.emplace_back());
    }
    ASSERT_EQ(history_pos_.sfen(), kRootSfen);
    history_ = std::make_unique<Node>(history_pos_, NodeType::kOrNode);

    // 棋譜の無い根で、5e4d を根の手に持つ5手の全応手証明を作る。G*3e の応手もこの証明に入る。
    const auto root_depth = plain_->GetDepth();
    const auto root_move = USI::to_move(plain_pos_, "5e4d");
    const auto guide = [&](const Node& node) -> std::optional<Move> {
      const auto remaining = 5 - (node.GetDepth() - root_depth);
      return MateMoveWithin(plain_pos_, remaining, node.GetDepth() == root_depth ? root_move : MOVE_NONE);
    };
    PvProofCertificateReadStatus status;
    original_ = ReadBoundedPvProofCertificate(*plain_, MateLen{5}, guide, kAlwaysTrue, std::nullopt, &status);
    ASSERT_TRUE(original_) << status.reason;
    ASSERT_EQ(original_->root->Selected(), root_move);
    Move defense = MOVE_NONE;
    {
      const auto scope = plain_->DoMoveScoped(root_move);
      defense = USI::to_move(plain_pos_, "G*3e");
    }
    ASSERT_NE(defense, MOVE_NONE);
    const auto after_root = original_->root->Children().front().second;
    ASSERT_TRUE(std::any_of(after_root->Children().begin(), after_root->Children().end(),
                            [&](const auto& edge) { return edge.first == defense; }));
  }

  Position plain_pos_;
  StateInfo plain_state_;
  std::unique_ptr<Node> plain_;
  Position history_pos_;
  StateInfo history_state_;
  std::deque<StateInfo> states_;
  std::unique_ptr<Node> history_;
  std::optional<PvProofCertificate> original_;
};

TEST_F(PvPreRootHistoryReaderTest, StrictDisplayRepairRejectsFourfoldAgainstPreRootHistory) {
  auto along_original = MovesFromWitness(original_->resolution);
  MovesFromRoot other_root_move;
  other_root_move.Push(USI::to_move(plain_pos_, "3i2h"));
  for (const auto* selected : {&along_original, &other_root_move}) {
    PvProofCertificateReadStatus status;
    // 棋譜が無ければ 5e4d の5手詰を認証できる。読みの経路が働いていることをここで確かめる。
    const auto plain =
        ReadStrictPvDisplayRepair(*plain_, original_->root, *selected, MateLen{5}, kAlwaysTrue, status, 1000000);
    ASSERT_TRUE(plain) << status.reason;
    EXPECT_EQ(plain->root->Selected(), original_->root->Selected());

    const auto sfen = history_pos_.sfen();
    EXPECT_FALSE(
        ReadStrictPvDisplayRepair(*history_, original_->root, *selected, MateLen{5}, kAlwaysTrue, status, 1000000));
    EXPECT_FALSE(status.stop_hit);
    EXPECT_EQ(history_pos_.sfen(), sfen);
  }
}
}  // namespace
}  // namespace komori::search
