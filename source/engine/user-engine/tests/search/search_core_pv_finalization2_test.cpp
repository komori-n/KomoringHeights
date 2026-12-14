#include "search/search_core_pv_finalization_fixture.hpp"

namespace komori::search {
TEST_F(SearchCorePvFinalizationTest, GuidedOrPeekFindsKnownSuffixPastASingleReplyWithoutCertifyingIt) {
  TestNode n{"3pkp3/3p1p3/5G3/9/4r3R/9/9/9/K8 b G 1", NodeType::kOrNode};
  const auto before = n->Pos().sfen();
  const auto depth = n->GetDepth();
  const auto attack = USI::to_move(n->Pos(), "G*5b");
  const auto hint = PeekPvOrGuide(
      *n, attack,
      [&](const Node& child) -> std::optional<MateLen> {
        return child.GetDepth() == depth + 3 ? std::optional{MateLen{2}} : std::nullopt;
      },
      kAlwaysTrue);
  ASSERT_TRUE(hint);
  EXPECT_EQ(*hint, MateLen{5});
  EXPECT_EQ(n->Pos().sfen(), before);
  ExpectNoCertifiedOwners();
}

TEST_F(SearchCorePvFinalizationTest, GuidedOrPeekStopRestoresEvenTheSingleReplyPrefix) {
  TestNode n{"3pkp3/3p1p3/5G3/9/4r3R/9/9/9/K8 b G 1", NodeType::kOrNode};
  const auto before = n->Pos().sfen();
  const auto modes = n->RepetitionModesFromStart();
  const auto attack = USI::to_move(n->Pos(), "G*5b");
  unsigned calls = 0;
  EXPECT_FALSE(PeekPvOrGuide(
      *n, attack, [](const Node&) -> std::optional<MateLen> { return std::nullopt; }, [&] { return ++calls <= 2; }));
  EXPECT_EQ(n->Pos().sfen(), before);
  EXPECT_EQ(n->RepetitionModesFromStart(), modes);
}

TEST_F(SearchCorePvFinalizationTest, GuidedOrLongUpperRemainsEligibleWithoutAPromisedImprovement) {
  TestNode n{"3pkp3/3p1p3/5G3/9/4r3R/9/9/9/K8 b G 1", NodeType::kOrNode};
  const auto before = n->Pos().sfen();
  PvOrGuideStatus status;
  const auto hint = PeekPvOrGuide(
      *n, USI::to_move(n->Pos(), "G*5b"), [](const Node&) -> std::optional<MateLen> { return MateLen{100}; },
      kAlwaysTrue, &status);
  ASSERT_TRUE(hint);
  EXPECT_EQ(*hint, MateLen{101});
  EXPECT_GT(*hint, MateLen{3});
  EXPECT_TRUE(CanAcquirePvOrGuide(status));
  EXPECT_EQ(n->Pos().sfen(), before);
  ExpectNoCertifiedOwners();
}

TEST_F(SearchCorePvFinalizationTest, GuidedOrWeakDirectDoesNotHideAShorterBridge) {
  TestNode n{"3pkp3/3p1p3/5G3/9/4r3R/9/9/9/K8 b G 1", NodeType::kOrNode};
  const auto depth = n->GetDepth();
  const auto before = n->Pos().sfen();
  PvOrGuideStatus status;
  const auto hint = PeekPvOrGuide(
      *n, USI::to_move(n->Pos(), "G*5b"),
      [&](const Node& child) -> std::optional<MateLen> {
        if (child.GetDepth() == depth + 1) {
          return MateLen{100};
        }
        return child.GetDepth() == depth + 3 ? std::optional{MateLen{2}} : std::nullopt;
      },
      kAlwaysTrue, &status);
  ASSERT_TRUE(hint);
  ASSERT_TRUE(status.direct);
  EXPECT_EQ(*status.direct, MateLen{100});
  EXPECT_EQ(*hint, MateLen{5});
  EXPECT_TRUE(CanAcquirePvOrGuide(status));
  EXPECT_EQ(n->Pos().sfen(), before);
  ExpectNoCertifiedOwners();
}

TEST_F(SearchCorePvFinalizationTest, GuidedOrBridgeCanReachAKnownOrSuffixAfterTwoForcedReplies) {
  TestNode n{"3pkp3/3p1p3/5G3/9/4r3R/9/9/9/K8 b G 1", NodeType::kOrNode};
  const auto depth = n->GetDepth();
  const auto before = n->Pos().sfen();
  PvOrGuideStatus status;
  const auto hint = PeekPvOrGuide(
      *n, USI::to_move(n->Pos(), "G*5b"),
      [&](const Node& child) -> std::optional<MateLen> {
        return child.GetDepth() == depth + 4 ? std::optional{MateLen{2}} : std::nullopt;
      },
      kAlwaysTrue, &status);
  ASSERT_TRUE(hint);
  EXPECT_EQ(*hint, MateLen{6});
  EXPECT_TRUE(CanAcquirePvOrGuide(status));
  EXPECT_EQ(n->Pos().sfen(), before);
  ExpectNoCertifiedOwners();
}

TEST_F(SearchCorePvFinalizationTest, GuidedOrUnknownForcingSuffixStillGetsABoundedAcquisitionEntry) {
  TestNode n{"3pkp3/3p1p3/5G3/9/4r3R/9/9/9/K8 b G 1", NodeType::kOrNode};
  PvOrGuideStatus status;
  const auto hint = PeekPvOrGuide(
      *n, USI::to_move(n->Pos(), "G*5b"), [](const Node&) -> std::optional<MateLen> { return std::nullopt; },
      kAlwaysTrue, &status);
  EXPECT_FALSE(hint);
  EXPECT_EQ(status.replies, 1U);
  EXPECT_GT(status.checking_continuations, 0U);
  EXPECT_TRUE(CanAcquirePvOrGuide(status));
  ExpectNoCertifiedOwners();
}

TEST_F(SearchCorePvFinalizationTest, GuidedOrMissingCheapHintStillGetsAnEntryButCannotCertify) {
  TestNode n{"4k4/9/9/9/8R/9/9/9/K8 b - 1", NodeType::kOrNode};
  const auto before = n->Pos().sfen();
  const auto modes = n->RepetitionModesFromStart();
  PvOrGuideStatus status;
  const auto hint = PeekPvOrGuide(
      *n, USI::to_move(n->Pos(), "1e5e"), [](const Node&) -> std::optional<MateLen> { return std::nullopt; },
      kAlwaysTrue, &status);
  EXPECT_FALSE(hint);
  EXPECT_GT(status.replies, 1U);
  EXPECT_STREQ(status.reason, "unknown_suffix");
  EXPECT_TRUE(CanAcquirePvOrGuide(status));
  CertifiedRepairState state;
  PvCompletedOwnerStatus completed;
  const auto attack = USI::to_move(n->Pos(), "1e5e");
  const auto entry_depth = n->GetDepth();
  const auto receipt = ReadCompletedOwnerProof(
      *n, state.receipt_session, MateLen{3},
      [&](const Node& node) -> std::optional<Move> {
        return node.GetDepth() == entry_depth ? std::optional{attack} : std::nullopt;
      },
      kAlwaysTrue, completed, 32);
  EXPECT_FALSE(receipt);
  EXPECT_FALSE(completed.completed_h);
  EXPECT_FALSE(state.FindCompletedOwner(*n, MateLen{3}));
  EXPECT_EQ(n->Pos().sfen(), before);
  EXPECT_EQ(n->RepetitionModesFromStart(), modes);
  ExpectNoCertifiedOwners();
}

TEST_F(SearchCorePvFinalizationTest, GuidedOrMultipleRepliesUseTheMaximumAndRequireEveryReply) {
  TestNode n{"4k4/9/9/9/8R/9/9/9/K8 b - 1", NodeType::kOrNode};
  const auto before = n->Pos().sfen();
  const auto depth = n->GetDepth();
  const auto attack = USI::to_move(n->Pos(), "1e5e");
  Key first;
  {
    const auto attack_scope = n->DoMoveScoped(attack);
    const MoveList<LEGAL_ALL> replies{n->Pos()};
    ASSERT_GT(replies.size(), 1U);
    const auto reply_scope = n->DoMoveScoped(*replies.begin());
    first = n->BoardKey();
  }
  PvOrGuideStatus status;
  const auto hint = PeekPvOrGuide(
      *n, attack,
      [&](const Node& child) -> std::optional<MateLen> {
        if (child.GetDepth() != depth + 2) {
          return std::nullopt;
        }
        return MateLen{child.BoardKey() == first ? 20U : 2U};
      },
      kAlwaysTrue, &status);
  ASSERT_TRUE(hint);
  EXPECT_EQ(*hint, MateLen{22});
  const auto partial = [&](const Node& child) -> std::optional<MateLen> {
    return child.GetDepth() == depth + 2 && child.BoardKey() != first ? std::optional{MateLen{2}} : std::nullopt;
  };
  EXPECT_FALSE(PeekPvOrGuide(*n, attack, partial, kAlwaysTrue, &status));
  const auto fallback = PeekPvOrGuide(
      *n, attack,
      [&](const Node& child) -> std::optional<MateLen> {
        return child.GetDepth() == depth + 1 ? std::optional{MateLen{30}} : partial(child);
      },
      kAlwaysTrue, &status);
  ASSERT_TRUE(fallback);
  EXPECT_EQ(*fallback, MateLen{31});
  EXPECT_EQ(n->Pos().sfen(), before);
  ExpectNoCertifiedOwners();
}

TEST_F(SearchCorePvFinalizationTest, GuidedOrUniqueMissingBridgeSurvivesANonDominantReplyAndDirectUpper) {
  TestNode n{"4k4/9/9/9/8R/9/9/9/K8 b - 1", NodeType::kOrNode};
  const auto before = n->Pos().sfen();
  const auto depth = n->GetDepth();
  const auto attack = USI::to_move(n->Pos(), "1e5e");
  Key first, suffix;
  Move bridge_move;
  {
    const auto attack_scope = n->DoMoveScoped(attack);
    const MoveList<LEGAL_ALL> replies{n->Pos()};
    ASSERT_GT(replies.size(), 1U);
    const auto reply_scope = n->DoMoveScoped(*replies.begin());
    first = n->BoardKey();
    const MovePicker checks{*n};
    ASSERT_GT(checks.size(), 0U);
    bridge_move = checks.begin()->move;
    const auto next_scope = n->DoMoveScoped(bridge_move);
    suffix = n->BoardKey();
  }
  PvOrGuideStatus status;
  const auto hint = PeekPvOrGuide(
      *n, attack,
      [&](const Node& child) -> std::optional<MateLen> {
        if (child.GetDepth() == depth + 1) {
          return MateLen{3};
        }
        if (child.GetDepth() == depth + 2 && child.BoardKey() != first) {
          return MateLen{9};
        }
        if (child.GetDepth() == depth + 3 && child.BoardKey() == suffix) {
          return MateLen{2};
        }
        return std::nullopt;
      },
      kAlwaysTrue, &status);
  ASSERT_TRUE(hint);
  EXPECT_EQ(*hint, MateLen{4});
  ASSERT_TRUE(status.bridge);
  EXPECT_EQ(status.bridge->second, bridge_move);
  {
    const auto attack_scope = n->DoMoveScoped(attack);
    const MoveList<LEGAL_ALL> replies{n->Pos()};
    const auto reply_scope = n->DoMoveScoped(*replies.begin());
    EXPECT_EQ(LookupPvOrBridgeGuide(*n, status.bridge), bridge_move);
  }
  EXPECT_EQ(n->Pos().sfen(), before);
  ExpectNoCertifiedOwners();
}

TEST_F(SearchCorePvFinalizationTest, GuidedOrNonImprovingMultipleReplyGuideKeepsTheDirectFallback) {
  TestNode n{"4k4/9/9/9/8R/9/9/9/K8 b - 1", NodeType::kOrNode};
  const auto before = n->Pos().sfen();
  const auto depth = n->GetDepth();
  const auto attack = USI::to_move(n->Pos(), "1e5e");
  const auto suffix = [&](const Node& child) -> std::optional<MateLen> {
    return child.GetDepth() == depth + 3 ? std::optional{MateLen{4}} : std::nullopt;
  };
  PvOrGuideStatus status;
  EXPECT_FALSE(PeekPvOrGuide(*n, attack, suffix, kAlwaysTrue, &status, MateLen{7}));
  EXPECT_FALSE(status.bridge);
  const auto direct = [&](const Node& child) -> std::optional<MateLen> {
    return child.GetDepth() == depth + 1 ? std::optional{MateLen{10}} : suffix(child);
  };
  EXPECT_EQ(PeekPvOrGuide(*n, attack, direct, kAlwaysTrue, &status, MateLen{7}), MateLen{11});
  EXPECT_FALSE(status.bridge);
  EXPECT_EQ(PeekPvOrGuide(*n, attack, direct, kAlwaysTrue, &status, MateLen{8}), MateLen{7});
  EXPECT_TRUE(status.bridge);
  EXPECT_EQ(n->Pos().sfen(), before);
  ExpectNoCertifiedOwners();
}

TEST_F(SearchCorePvFinalizationTest, GuidedOrStopBetweenRepliesDoesNotPublishAPartialHintOrBridge) {
  TestNode n{"4k4/9/9/9/8R/9/9/9/K8 b - 1", NodeType::kOrNode};
  const auto before = n->Pos().sfen();
  const auto modes = n->RepetitionModesFromStart();
  const auto depth = n->GetDepth();
  unsigned replies = 0;
  PvOrGuideStatus status;
  const auto hint = PeekPvOrGuide(
      *n, USI::to_move(n->Pos(), "1e5e"), [](const Node&) -> std::optional<MateLen> { return MateLen{4}; },
      [&] { return n->GetDepth() != depth + 1 || ++replies < 2; }, &status);
  EXPECT_FALSE(hint);
  EXPECT_STREQ(status.reason, "stop");
  EXPECT_FALSE(status.bridge);
  EXPECT_FALSE(CanAcquirePvOrGuide(status));
  EXPECT_EQ(n->Pos().sfen(), before);
  EXPECT_EQ(n->RepetitionModesFromStart(), modes);
  ExpectNoCertifiedOwners();
}

TEST_F(SearchCorePvFinalizationTest, GuidedOrAcquisitionKeepsKnownMoveNoneSeparateFromAnUnknownGuide) {
  TestNode n{"3pkp3/3p1p3/5G3/9/9/9/9/9/K8 b G 1", NodeType::kOrNode};
  unsigned calls = 0;
  const auto unknown = [&](const Node&) -> std::optional<MateLen> {
    ++calls;
    return std::nullopt;
  };
  const auto none = LookupPvOrAcquisitionGuide(*n, MOVE_NONE, unknown, [&] {
    ++calls;
    return false;
  });
  ASSERT_TRUE(none);
  EXPECT_EQ(*none, MOVE_NONE);
  EXPECT_EQ(calls, 0U);
  const auto recovered = LookupPvOrAcquisitionGuide(*n, std::nullopt, unknown, kAlwaysTrue);
  ASSERT_TRUE(recovered);
  EXPECT_NE(*recovered, MOVE_NONE);
  const auto scope = n->DoMoveScoped(*recovered);
  EXPECT_TRUE(n->Pos().in_check());
  EXPECT_EQ(MoveList<LEGAL_ALL>{n->Pos()}.size(), 0U);
  ExpectNoCertifiedOwners();
}

TEST_F(SearchCorePvFinalizationTest, GuidedOrMissingGuideRecoveryStillReadsEveryDefenseAndRestoresHistory) {
  TestNode n{"3pkp3/3p1p3/5G3/9/4r3R/9/9/9/4K4 b g 1", NodeType::kOrNode};
  const auto before = n->Pos().sfen();
  const auto modes = n->RepetitionModesFromStart();
  const auto depth = n->GetDepth();
  const auto attack = USI::to_move(n->Pos(), "1e5e");
  const auto unknown = [](const Node&) -> std::optional<MateLen> { return std::nullopt; };
  CertifiedRepairState state;
  PvCompletedOwnerStatus status;
  unsigned recovered = 0;
  const auto receipt = ReadCompletedOwnerProof(
      *n, state.receipt_session, MateLen{3},
      [&](const Node& node) -> std::optional<Move> {
        if (node.GetDepth() == depth) {
          return attack;
        }
        EXPECT_EQ(&node, &*n);
        ++recovered;
        return LookupPvOrAcquisitionGuide(*n, std::nullopt, unknown, kAlwaysTrue);
      },
      kAlwaysTrue, status, 256, 8);
  ASSERT_TRUE(receipt) << status.reason;
  EXPECT_GT(recovered, 1U);
  EXPECT_EQ(receipt->Actual().resolution.update.len, MateLen{3});
  EXPECT_EQ(n->Pos().sfen(), before);
  EXPECT_EQ(n->RepetitionModesFromStart(), modes);
  unsigned calls = 0;
  EXPECT_FALSE(LookupPvOrAcquisitionGuide(*n, std::nullopt, unknown, [&] { return ++calls < 4; }));
  EXPECT_EQ(n->Pos().sfen(), before);
  EXPECT_EQ(n->RepetitionModesFromStart(), modes);
  ExpectNoCertifiedOwners();
}

TEST_F(SearchCorePvFinalizationTest, GuidedOrPositionHintIsOnlyAGuideAndGetsAFreshReceiptForTheCurrentHistory) {
  TestNode n{"3pkp3/3p1p3/5G3/9/9/9/9/9/K8 b G 1", NodeType::kOrNode};
  const auto before = n->Pos().sfen();
  const auto modes = n->RepetitionModesFromStart();
  const auto old = USI::to_move(n->Pos(), "4c4b");
  const auto attack = USI::to_move(n->Pos(), "G*5b");
  PvWitnessContext context{n->BoardKey(), n->GetPathKey() ^ 1, n->OrHand(),
                           n->AndHand(),  n->GetDepth() + 2,   n->GetNodeType()};
  std::vector<PvGuidedOrCandidate> hints{{nullptr, 0, MOVE_NONE, MateLen{1}, true, PvOrGuideBridge{context, attack}}};
  const auto unknown = [](const Node&) -> std::optional<MateLen> { return std::nullopt; };
  EXPECT_EQ(LookupPvOrAcquisitionGuide(*n, old, unknown, kAlwaysTrue, &hints), attack);
  CertifiedRepairState state;
  PvCompletedOwnerStatus status;
  const auto receipt = ReadCompletedOwnerProof(
      *n, state.receipt_session, MateLen{1},
      [&](const Node& node) -> std::optional<Move> {
        EXPECT_EQ(&node, &*n);
        return LookupPvOrAcquisitionGuide(*n, old, unknown, kAlwaysTrue, &hints);
      },
      kAlwaysTrue, status, 32, 4);
  ASSERT_TRUE(receipt) << status.reason;
  EXPECT_TRUE(receipt->Matches(*n, state.receipt_session));
  EXPECT_EQ(receipt->Actual().resolution.update.len, MateLen{1});
  EXPECT_EQ(n->Pos().sfen(), before);
  EXPECT_EQ(n->RepetitionModesFromStart(), modes);
  for (const auto index : {0, 2, 3, 5}) {
    auto wrong = hints;
    auto& context = wrong[0].bridge->first;
    if (index == 0) {
      context.board_key ^= 1;
    } else if (index == 2) {
      context.or_hand = Hand{static_cast<std::uint32_t>(context.or_hand) ^ 1};
    } else if (index == 3) {
      context.and_hand = Hand{static_cast<std::uint32_t>(context.and_hand) ^ 1};
    } else {
      context.type = NodeType::kAndNode;
    }
    EXPECT_EQ(LookupPvOrAcquisitionGuide(*n, old, unknown, kAlwaysTrue, &wrong), old);
  }
  hints[0].bridge->second = MOVE_NONE;
  EXPECT_EQ(LookupPvOrAcquisitionGuide(*n, old, unknown, kAlwaysTrue, &hints), old);
  hints[0].bridge->second = attack;
  unsigned calls = 0;
  EXPECT_FALSE(LookupPvOrAcquisitionGuide(*n, old, unknown, [&] { return ++calls < 2; }, &hints));
  EXPECT_EQ(n->Pos().sfen(), before);
  EXPECT_EQ(n->RepetitionModesFromStart(), modes);
  calls = 0;
  const auto none = LookupPvOrAcquisitionGuide(
      *n, MOVE_NONE, unknown,
      [&] {
        ++calls;
        return false;
      },
      &hints);
  ASSERT_TRUE(none);
  EXPECT_EQ(*none, MOVE_NONE);
  EXPECT_EQ(calls, 0U);
  ExpectNoCertifiedOwners();
}

TEST(PvGuidedOrScheduleTest, CoarseCandidatesKeepCheapHintOrderAfterTheShortPrefix) {
  std::vector<PvGuidedOrCandidate> candidates{{nullptr, 0, MOVE_NONE, MateLen{91}, false, std::nullopt},
                                              {nullptr, 1, MOVE_NONE, MateLen{3}, false, std::nullopt},
                                              {nullptr, 2, MOVE_NONE, MateLen{17}, false, std::nullopt},
                                              {nullptr, 3, MOVE_NONE, MateLen{3}, false, std::nullopt},
                                              {nullptr, 4, MOVE_NONE, MateLen{21}, true, std::nullopt}};
  std::vector<std::size_t> visited;
  EXPECT_FALSE(RunPvGuidedOrCandidates(candidates, kAlwaysFalse, [&](const auto& item, auto) {
    visited.push_back(item.offset);
    return false;
  }));
  EXPECT_EQ(visited, (std::vector<std::size_t>{4, 1, 3, 2, 0}));
}

}  // namespace komori::search
