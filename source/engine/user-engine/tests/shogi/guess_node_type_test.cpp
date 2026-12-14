#include "komori/shogi/guess_node_type.hpp"

#include <gtest/gtest.h>

#include "test_lib.hpp"

namespace komori {

TEST(GuessNodeTypeTest, OurKingMissingOrNode) {
  ::TestNode node{"4k4/9/4P4/9/9/9/9/9/9 b G2r2b3g4s4n4l17p 1", NodeType::kOrNode};
  EXPECT_EQ(komori::GuessNodeType(node.Pos(), true), NodeType::kOrNode);
}

TEST(GuessNodeTypeTest, OpponentKingMissingAndNode) {
  ::TestNode node{"4k4/4G4/4P4/9/9/9/9/9/9 w 2r2b3g4s4n4l17p 1", NodeType::kOrNode};
  EXPECT_EQ(komori::GuessNodeType(node.Pos(), false), NodeType::kAndNode);
}

TEST(GuessNodeTypeTest, InCheck) {
  ::TestNode node1{"4k4/4g4/3GK4/9/9/9/9/9/9 b 2r2b2g4s4n4l18p 1", NodeType::kOrNode};
  EXPECT_EQ(komori::GuessNodeType(node1.Pos(), true), NodeType::kAndNode);

  ::TestNode node2{"4k4/4g4/3GK4/9/9/9/9/9/9 b 2r2b2g4s4n4l18p 1", NodeType::kOrNode};
  EXPECT_EQ(komori::GuessNodeType(node2.Pos(), false), NodeType::kOrNode);
}

TEST(GuessNodeTypeTest, NotInCheck) {
  ::TestNode node1{"4k4/9/3GK4/9/9/9/9/9/9 b 2r2b3g4s4n4l18p 1", NodeType::kOrNode};
  EXPECT_EQ(komori::GuessNodeType(node1.Pos(), true), NodeType::kOrNode);
}

}  // namespace komori
