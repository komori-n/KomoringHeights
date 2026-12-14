#ifndef KOMORI_SHOGI_GUESS_NODE_TYPE_HPP_
#define KOMORI_SHOGI_GUESS_NODE_TYPE_HPP_

#include "komori/shogi/typedefs.hpp"

namespace komori {

inline NodeType GuessNodeType(const Position& root_pos, bool root_is_and_node_if_checked) {
  const Color us = root_pos.side_to_move();
  const Color them = ~us;

  if (root_pos.king_square(us) == SQ_NB) {
    return NodeType::kOrNode;
  }
  if (root_pos.king_square(them) == SQ_NB) {
    return NodeType::kAndNode;
  }

  if (root_pos.in_check() && root_is_and_node_if_checked) {
    return NodeType::kAndNode;
  }
  return NodeType::kOrNode;
}

}  // namespace komori

#endif  // KOMORI_SHOGI_GUESS_NODE_TYPE_HPP_
