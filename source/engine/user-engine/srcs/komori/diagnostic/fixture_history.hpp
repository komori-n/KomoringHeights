// Copyright 2026 komori-n
#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <string>
#include <vector>

#include <position.h>

#include "komori/common/defer.hpp"
#include "komori/shogi/node.hpp"

namespace komori::diagnostic {

/// 実棋譜の四回反復を探索内の二回一致と区別する。
inline const char* FourfoldReason(const Position& pos) {
  const auto* current = pos.state();
  int matches = 0;
  int distance = 0;
  for (auto* past = current; past; past = past->previous, ++distance) {
    if (past->board_key() != current->board_key() || past->hand_key() != current->hand_key() || ++matches < 4) {
      continue;
    }
    if (distance <= current->continuousCheck[pos.side_to_move()]) {
      return "fourfold perpetual check by side to move";
    }
    if (distance <= current->continuousCheck[~pos.side_to_move()]) {
      return "fourfold perpetual check by other side";
    }
    return "fourfold repetition";
  }
  return nullptr;
}

/// 合法性を検証済みのPVに対し、root以前を含む四回反復を検査する。
inline bool HistorySafePv(Node& node, const MovesFromRoot& moves) {
  std::size_t applied = 0;
  const auto rollback = Defer{[&] {
    while (applied) {
      node.UndoMove<kSkipRepetitionJudge>();
      --applied;
    }
  }};
  if (FourfoldReason(node.Pos())) {
    return false;
  }
  for (const auto move : moves) {
    node.DoMove<kSkipRepetitionJudge>(move);
    ++applied;
    if (FourfoldReason(node.Pos())) {
      return false;
    }
  }
  return true;
}

/// StateInfo の参照先を探索と検証の終了まで保持する。入力 SFEN は呼出し元で検証する。
class FixtureHistory {
 public:
  static constexpr std::size_t kMaxMoves = 4096;

  bool Reconstruct(const std::string& initial_sfen, const std::vector<Move>& moves) {
    if (moves.size() > kMaxMoves) {
      return false;
    }
    states_.clear();
    states_.resize(moves.size() + 1);
    nodes_.store(0);
    position_.set(initial_sfen, &states_.front(), nullptr);
    position_.set_nodes(&nodes_);
    for (std::size_t i = 0; i < moves.size(); ++i) {
      const auto move = moves[i];
      if (move == MOVE_NONE || move == MOVE_NULL) {
        return false;
      }
      const MoveList<LEGAL_ALL> legal{position_};
      if (std::none_of(legal.begin(), legal.end(), [move](const ExtMove& item) { return item.move == move; })) {
        return false;
      }
      position_.do_move(move, states_[i + 1]);
      if (FourfoldReason(position_)) {
        return false;
      }
    }
    return true;
  }

  /// 局面だけでなく、反復と連続王手に使う各 StateInfo を照合する。
  bool Matches(const Position& actual) const {
    if (position_.sfen(position_.game_ply()) != actual.sfen(actual.game_ply())) {
      return false;
    }
    auto* left = position_.state();
    auto* right = actual.state();
    while (left && right) {
      if (left->board_key() != right->board_key() || left->hand_key() != right->hand_key() ||
          left->pliesFromNull != right->pliesFromNull ||
          left->continuousCheck[BLACK] != right->continuousCheck[BLACK] ||
          left->continuousCheck[WHITE] != right->continuousCheck[WHITE] ||
          left->capturedPiece != right->capturedPiece) {
        return false;
      }
      left = left->previous;
      right = right->previous;
    }
    return !left && !right;
  }

  Position& PositionRef() { return position_; }

 private:
  Position position_{};
  std::vector<StateInfo> states_{};
  std::atomic_uint64_t nodes_{0};
};

}  // namespace komori::diagnostic
