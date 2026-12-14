#include "komori/tt/entry.hpp"

#include <algorithm>
#include <cstddef>
#include <numeric>
#include <vector>

#include <gtest/gtest.h>

#include "komori/shogi/typedefs.hpp"
#include "test_lib.hpp"

namespace komori::tt {
TEST(EntryTest, DefaultConstructedInstanceIsNull) {
  Entry entry;
  EXPECT_TRUE(entry.IsNull());
}

TEST(EntryTest, InitializedInstanceIsNotPossibleRepetition) {
  Entry entry;
  entry.Init(0x334334, HAND_ZERO, kMaxDepthFromRoot);

  EXPECT_FALSE(entry.IsPossibleRepetition());
}

TEST(EntryTest, SetPossibleRepetition_PossibleRepetition) {
  Entry entry;
  entry.Init(0x334334, HAND_ZERO, kMaxDepthFromRoot);
  entry.SetPossibleRepetition();

  EXPECT_TRUE(entry.IsPossibleRepetition());
}

TEST(EntryTest, IsFor) {
  Entry entry;
  const Key key{0x334334};
  const Hand hand{MakeHand<PAWN, LANCE>()};
  entry.Init(key, hand, kMaxDepthFromRoot);

  EXPECT_TRUE(entry.IsFor(key));
  EXPECT_FALSE(entry.IsFor(0x264264));
  EXPECT_TRUE(entry.IsFor(key, hand));
  EXPECT_FALSE(entry.IsFor(0x264264, hand));
  EXPECT_FALSE(entry.IsFor(key, MakeHand<PAWN, LANCE, LANCE>()));
}

TEST(EntryTest, GetHand) {
  Entry entry;
  const Key key{0x334334};
  const Hand hand{MakeHand<PAWN, LANCE>()};
  entry.Init(key, hand, kMaxDepthFromRoot);
  EXPECT_EQ(entry.GetHand(), hand);
}

TEST(EntryTest, IsFinal) {
  Entry entry;
  entry.Init(0x334, HAND_ZERO, kMaxDepthFromRoot);
  EXPECT_FALSE(entry.IsFinal());
  EXPECT_FALSE(entry.IsProven());
  EXPECT_FALSE(entry.IsDisproven());

  entry.UpdateProven(MateLen{334}, 1);
  EXPECT_TRUE(entry.IsFinal());
  EXPECT_TRUE(entry.IsProven());
  EXPECT_FALSE(entry.IsDisproven());

  entry.Init(0x334, HAND_ZERO, kMaxDepthFromRoot);
  entry.UpdateDisproven();
  EXPECT_TRUE(entry.IsFinal());
  EXPECT_FALSE(entry.IsProven());
  EXPECT_TRUE(entry.IsDisproven());
}

TEST(EntryTest, ProtectFlagIsMonotonic) {
  Entry entry;
  entry.Init(0x334, HAND_ZERO, kMaxDepthFromRoot);
  EXPECT_FALSE(entry.IsProtected(kInitialProtectionGeneration));

  entry.UpdateProven(MateLen{9}, 0, MOVE_NONE, true);
  EXPECT_TRUE(entry.IsProtected(kInitialProtectionGeneration));

  entry.UpdateProven(MateLen{9}, 0);
  EXPECT_TRUE(entry.IsProtected(kInitialProtectionGeneration));

  entry.ResetProtectionGeneration();
  EXPECT_FALSE(entry.IsProtected(kInitialProtectionGeneration));
  EXPECT_EQ(entry.StoredProtectionGeneration(), 0);
}

TEST(EntryTest, ProtectionGeneration) {
  Entry entry;
  entry.Init(0x334, HAND_ZERO, kMaxDepthFromRoot);

  constexpr ProtectionGeneration kGeneration = 42;
  entry.UpdateProven(MateLen{9}, 0, MOVE_NONE, true, kGeneration);

  EXPECT_TRUE(entry.IsProtected(kGeneration));
  EXPECT_FALSE(entry.IsProtected(static_cast<ProtectionGeneration>(kGeneration + 1)));
  EXPECT_EQ(entry.StoredProtectionGeneration(), kGeneration);
}

TEST(EntryTest, PvChainCompleteSurvivesProtectionGenerationUntilTupleChanges) {
  Entry entry;
  entry.Init(0x334, HAND_ZERO, kMaxDepthFromRoot);

  constexpr ProtectionGeneration kGeneration = 42;
  constexpr ProtectionGeneration kNextGeneration = kGeneration + 1;
  const Move first_move = make_move(SQ_53, SQ_52, B_PAWN);
  const Move second_move = make_move(SQ_53, SQ_54, B_PAWN);

  entry.UpdateProtectedProven(MateLen{9}, 0, first_move, true, true, kGeneration,
                              /*pv_chain_complete=*/true);
  EXPECT_TRUE(entry.IsPvChainComplete());

  // 同じ tuple の値だけ再保存しても、完成済みの鎖は維持する。
  entry.UpdateProtectedProven(MateLen{9}, 0, MOVE_NONE, true, true, kGeneration);
  EXPECT_TRUE(entry.IsPvChainComplete());

  // PV保護世代は構築済み tuple の内容を変えないため、完成済みの鎖を維持する。
  entry.UpdateProtectedProven(MateLen{9}, 0, MOVE_NONE, true, true, kNextGeneration);
  EXPECT_TRUE(entry.IsPvChainComplete());
  entry.ResetProtectionGeneration();
  EXPECT_TRUE(entry.IsPvChainComplete());

  // 未完成のproofでは完成済みtupleを変更しない。
  entry.UpdateProtectedProven(MateLen{9}, 0, second_move, true, true, kNextGeneration);
  EXPECT_TRUE(entry.IsPvChainComplete());
  EXPECT_EQ(entry.PvMove16(), Move16{first_move});

  // 完成済みの新しいtupleなら採用手を変更できる。
  entry.UpdateProtectedProven(MateLen{9}, 0, second_move, true, true, kNextGeneration,
                              /*pv_chain_complete=*/true);
  EXPECT_TRUE(entry.IsPvChainComplete());
  EXPECT_EQ(entry.PvMove16(), Move16{second_move});
}

TEST(EntryTest, PvChainCompleteOverridesIncompleteProofAndRejectsLaterIncompleteUpdates) {
  Entry entry;
  entry.Init(0x335, HAND_ZERO, kMaxDepthFromRoot);
  constexpr ProtectionGeneration kGeneration = 1;
  const Move first_move = make_move(SQ_52, SQ_51, B_PAWN);
  const Move second_move = make_move(SQ_42, SQ_41, B_PAWN);

  entry.UpdateProtectedProven(MateLen{5}, 0, first_move, true, true, kGeneration);
  ASSERT_FALSE(entry.IsPvChainComplete());

  // 完成済みPVは、同じ持駒のprotected未完成proofより長くても置換する。
  entry.UpdateProtectedProven(MateLen{9}, 1, second_move, true, true, kGeneration,
                              /*pv_chain_complete=*/true);
  EXPECT_TRUE(entry.IsPvChainComplete());
  EXPECT_EQ(entry.ProvenLen(), MateLen{9});
  EXPECT_EQ(entry.Unused(), 1);
  EXPECT_EQ(entry.PvMove16(), Move16{second_move});

  // 未完成の短いproofや詰み探索結果では完成済みtupleを崩さない。
  entry.UpdateProtectedProven(MateLen{3}, 0, first_move, true, true, kGeneration);
  entry.UpdateProven(MateLen{1}, 0, first_move);
  EXPECT_TRUE(entry.IsPvChainComplete());
  EXPECT_EQ(entry.ProvenLen(), MateLen{9});
  EXPECT_EQ(entry.Unused(), 1);
  EXPECT_EQ(entry.PvMove16(), Move16{second_move});

  // 完成済み同士では従来どおり短いproofを優先する。
  entry.UpdateProtectedProven(MateLen{7}, 0, first_move, true, true, kGeneration,
                              /*pv_chain_complete=*/true);
  EXPECT_TRUE(entry.IsPvChainComplete());
  EXPECT_EQ(entry.ProvenLen(), MateLen{7});
  EXPECT_EQ(entry.Unused(), 0);
  EXPECT_EQ(entry.PvMove16(), Move16{first_move});

  // 選択監査後の再構築では、古い完成済みtupleを明示的に置換する。
  entry.UpdateProtectedProven(MateLen{11}, 2, second_move, true, true, kGeneration,
                              /*pv_chain_complete=*/true, /*replace_complete=*/true);
  EXPECT_TRUE(entry.IsPvChainComplete());
  EXPECT_EQ(entry.ProvenLen(), MateLen{11});
  EXPECT_EQ(entry.Unused(), 2);
  EXPECT_EQ(entry.PvMove16(), Move16{second_move});
}

TEST(EntryTest, ClearPvChainCompleteClearsOnlyCompleteFlagAndAllowsReplacement) {
  Entry entry;
  entry.Init(0x336, HAND_ZERO, kMaxDepthFromRoot);
  constexpr ProtectionGeneration kGeneration = 3;
  const Move first_move = make_move(SQ_52, SQ_51, B_PAWN);
  const Move second_move = make_move(SQ_42, SQ_41, B_PAWN);

  entry.UpdateProtectedProven(MateLen{5}, 0, first_move, true, true, kGeneration,
                              /*pv_chain_complete=*/true);
  ASSERT_TRUE(entry.IsPvChainComplete());

  entry.ClearPvChainComplete();
  EXPECT_FALSE(entry.IsPvChainComplete());
  EXPECT_TRUE(entry.IsProven());
  EXPECT_EQ(entry.ProvenLen(), MateLen{5});
  EXPECT_EQ(entry.Unused(), 0);
  EXPECT_EQ(entry.PvMove16(), Move16{first_move});
  EXPECT_TRUE(entry.IsProtected(kGeneration));

  // 完成印が落ちた後は、より長い新しい完成鎖でも promote_to_complete で置換できる。
  entry.UpdateProtectedProven(MateLen{9}, 1, second_move, true, true, kGeneration,
                              /*pv_chain_complete=*/true);
  EXPECT_TRUE(entry.IsPvChainComplete());
  EXPECT_EQ(entry.ProvenLen(), MateLen{9});
  EXPECT_EQ(entry.Unused(), 1);
  EXPECT_EQ(entry.PvMove16(), Move16{second_move});
}

TEST(EntryTest, UpdateUnknown_MinDepth) {
  Entry entry;
  // depth1 と depth2 を両方せっとしたら小さい方が MinDepth() になる
  const Depth depth1{334};
  const Depth depth2{264};

  entry.Init(0x264, HAND_ZERO, kMaxDepthFromRoot);
  entry.UpdateUnknown(depth1, 1, 1);
  entry.UpdateUnknown(depth2, 1, 1);
  EXPECT_EQ(entry.MinDepth(), depth2);

  entry.Init(0x264, HAND_ZERO, kMaxDepthFromRoot);
  entry.UpdateUnknown(depth2, 1, 1);
  entry.UpdateUnknown(depth1, 1, 1);
  EXPECT_EQ(entry.MinDepth(), depth2);
}

TEST(EntryTest, UpdateUnknown_PreservesSiblingFieldsAtBoundaries) {
  constexpr Key kKey = std::numeric_limits<Key>::max();
  constexpr Hand kHand = static_cast<Hand>(HAND_BIT_MASK);
  constexpr PnDn kBoundaryPnDn = std::numeric_limits<PnDn>::max();

  Entry entry;
  entry.Init(kKey, kHand, kMaxDepthFromRoot);
  entry.SetPossibleRepetition();
  entry.SetProtectionGeneration(true, kMaxProtectionGeneration);
  entry.UpdateUnknown(kMaxDepthFromRoot, kBoundaryPnDn, kBoundaryPnDn, MateLen::MaxLen());
  entry.UpdateUnknown(0, 2, 3);
  entry.UpdateUnknown(kMaxDepthFromRoot, 5, 7);

  EXPECT_EQ(entry.BoardKey(), kKey);
  EXPECT_EQ(entry.GetHand(), kHand);
  EXPECT_EQ(entry.Pn(), 5);
  EXPECT_EQ(entry.Dn(), 7);
  EXPECT_EQ(entry.SearchedLen(), MateLen::MaxLen());
  EXPECT_EQ(entry.MinDepth(), 0);
  EXPECT_TRUE(entry.IsPossibleRepetition());
  EXPECT_EQ(entry.StoredProtectionGeneration(), kMaxProtectionGeneration);
}

TEST(EntryTest, UpdateUnknown_SearchedLen) {
  Entry entry;

  entry.Init(0x264, HAND_ZERO, kMaxDepthFromRoot);
  EXPECT_EQ(entry.SearchedLen(), MateLen::Zero());

  entry.UpdateUnknown(334, 33, 4, MateLen{23});
  EXPECT_EQ(entry.SearchedLen(), MateLen{23});

  entry.SetPossibleRepetition();
  EXPECT_EQ(entry.SearchedLen(), MateLen::Zero());
}

TEST(EntryTest, LookUp_MinDepth) {
  Entry entry;
  const Hand hand{MakeHand<PAWN, LANCE, LANCE>()};
  const Depth depth1{334};
  const Depth depth2{264};
  const Depth depth3{2640};
  PnDn pn{1}, dn{1};
  bool has_old_child{false};

  entry.Init(0x264, hand, kMaxDepthFromRoot);
  entry.UpdateUnknown(depth1, 1, 1);
  entry.LookUp(MakeHand<PAWN, LANCE>(), depth2, pn, dn, has_old_child);
  EXPECT_EQ(entry.MinDepth(), depth1);  // 劣等局面では depth を更新しない

  entry.LookUp(hand, depth3, pn, dn, has_old_child);
  EXPECT_EQ(entry.MinDepth(), depth1);  // depth は最小値

  entry.LookUp(hand, depth2, pn, dn, has_old_child);
  EXPECT_EQ(entry.MinDepth(), depth2);  // depth は最小値
}

TEST(EntryTest, LookUp_PnDn_Exact) {
  Entry entry;
  const Hand hand{MakeHand<PAWN, LANCE, LANCE>()};
  const Depth depth1{334};
  const Depth depth2{2604};
  PnDn pn{1}, dn{1};
  bool has_old_child{false};

  entry.Init(0x264, hand, kMaxDepthFromRoot);
  entry.UpdateUnknown(depth1, 33, 4);
  const auto ret1 = entry.LookUp(hand, depth1, pn, dn, has_old_child);
  EXPECT_TRUE(ret1);
  EXPECT_EQ(pn, 33);
  EXPECT_EQ(dn, 4);

  pn = dn = 1;
  const auto ret2 = entry.LookUp(hand, depth2, pn, dn, has_old_child);
  EXPECT_TRUE(ret2);
  EXPECT_EQ(pn, 33);
  EXPECT_EQ(dn, 4);

  pn = dn = 100;
  const auto ret3 = entry.LookUp(hand, depth2, pn, dn, has_old_child);
  EXPECT_TRUE(ret3);
  EXPECT_EQ(pn, 100);
  EXPECT_EQ(dn, 100);
}

TEST(EntryTest, LookUp_PnDn_Superior) {
  Entry entry;
  const Hand hand1{MakeHand<PAWN, LANCE, LANCE>()};
  const Hand hand2{MakeHand<PAWN, LANCE, LANCE, LANCE, GOLD>()};
  const Depth depth1{334};
  const Depth depth2{3304};
  const Depth depth3{264};
  PnDn pn{1}, dn{1};
  bool has_old_child{false};

  entry.Init(0x264, hand1, kMaxDepthFromRoot);
  entry.UpdateUnknown(depth1, 33, 4);
  const auto ret1 = entry.LookUp(hand2, depth2, pn, dn, has_old_child);
  EXPECT_TRUE(ret1);
  EXPECT_EQ(pn, 1);
  EXPECT_EQ(dn, 4);

  pn = dn = 100;
  const auto ret2 = entry.LookUp(hand2, depth2, pn, dn, has_old_child);
  EXPECT_FALSE(ret2);
  EXPECT_EQ(pn, 100);
  EXPECT_EQ(dn, 100);

  pn = dn = 1;
  const auto ret3 = entry.LookUp(hand2, depth3, pn, dn, has_old_child);
  EXPECT_FALSE(ret3);
  EXPECT_EQ(pn, 1);
  EXPECT_EQ(dn, 1);
}

TEST(EntryTest, LookUp_PnDn_Inferior) {
  Entry entry;
  const Hand hand1{MakeHand<PAWN, LANCE, LANCE>()};
  const Hand hand2{MakeHand<PAWN>()};
  const Depth depth1{334};
  const Depth depth2{3304};
  const Depth depth3{264};
  PnDn pn{1}, dn{1};
  bool has_old_child{false};

  entry.Init(0x264, hand1, kMaxDepthFromRoot);
  entry.UpdateUnknown(depth1, 33, 4);
  const auto ret1 = entry.LookUp(hand2, depth2, pn, dn, has_old_child);
  EXPECT_TRUE(ret1);
  EXPECT_EQ(pn, 33);
  EXPECT_EQ(dn, 1);

  pn = dn = 100;
  const auto ret2 = entry.LookUp(hand2, depth2, pn, dn, has_old_child);
  EXPECT_FALSE(ret2);
  EXPECT_EQ(pn, 100);
  EXPECT_EQ(dn, 100);

  pn = dn = 1;
  const auto ret3 = entry.LookUp(hand2, depth3, pn, dn, has_old_child);
  EXPECT_FALSE(ret3);
  EXPECT_EQ(pn, 1);
  EXPECT_EQ(dn, 1);
}

TEST(EntryTest, LookUp_PnDn_Proven) {
  Entry entry;
  const Hand hand1{MakeHand<PAWN, LANCE, LANCE>()};
  const Hand hand2{MakeHand<PAWN, LANCE, LANCE, LANCE, GOLD>()};
  const MateLen len{334};
  const Depth depth{334};
  PnDn pn{1}, dn{1};
  bool has_old_child{false};

  entry.Init(0x264, hand1, kMaxDepthFromRoot);
  entry.UpdateProven(len, 1);
  // 現局面と一致
  const auto ret = entry.LookUp(hand1, depth, pn, dn, has_old_child);
  EXPECT_TRUE(ret);
  EXPECT_EQ(pn, 0);
  EXPECT_EQ(dn, komori::kInfinitePnDn);

  // 優等局面（内部的には上の処理と別関数なのでテストが2つほしい）
  pn = dn = 1;
  const auto ret2 = entry.LookUp(hand2, depth, pn, dn, has_old_child);
  EXPECT_TRUE(ret2);
  EXPECT_EQ(pn, 0);
  EXPECT_EQ(dn, komori::kInfinitePnDn);
}

TEST(EntryTest, LookUpWithLen_DoesNotMixTooLongProvenIntoUnknown) {
  Entry entry;
  const Hand entry_hand{MakeHand<PAWN, LANCE>()};
  const Hand superior_hand{MakeHand<PAWN, LANCE, GOLD>()};
  const Depth depth{334};
  const MateLen proven_len{9};
  const MateLen probe_max_len{7};
  PnDn pn{2}, dn{3};
  bool has_old_child{false};

  entry.Init(0x264, entry_hand, depth);
  entry.UpdateProven(proven_len, 1);

  EXPECT_TRUE(entry.LookUpWithLen(entry_hand, depth, probe_max_len, pn, dn, has_old_child));
  EXPECT_EQ(pn, 2);
  EXPECT_EQ(dn, 3);
  EXPECT_FALSE(has_old_child);

  EXPECT_FALSE(entry.LookUpWithLen(superior_hand, depth, probe_max_len, pn, dn, has_old_child));
  EXPECT_EQ(pn, 2);
  EXPECT_EQ(dn, 3);
  EXPECT_FALSE(has_old_child);
}

TEST(EntryTest, LookUp_PnDn_Disproven) {
  Entry entry;
  const Hand hand1{MakeHand<PAWN, LANCE, LANCE>()};
  const Hand hand2{MakeHand<LANCE>()};
  const Depth depth{334};
  PnDn pn{1}, dn{1};
  bool has_old_child{false};

  entry.Init(0x264, hand1, kMaxDepthFromRoot);
  entry.UpdateDisproven();
  const auto ret = entry.LookUp(hand1, depth, pn, dn, has_old_child);
  EXPECT_TRUE(ret);
  EXPECT_EQ(pn, komori::kInfinitePnDn);
  EXPECT_EQ(dn, 0);

  pn = dn = 1;
  const auto ret2 = entry.LookUp(hand2, depth, pn, dn, has_old_child);
  EXPECT_TRUE(ret2);
  EXPECT_EQ(pn, komori::kInfinitePnDn);
  EXPECT_EQ(dn, 0);
}

TEST(EntryTest, LookUpWithLen_DoesNotMixOutOfRangeDisprovenIntoUnknown) {
  Entry entry;
  const Hand entry_hand{MakeHand<PAWN, LANCE>()};
  const Hand inferior_hand{MakeHand<PAWN>()};
  const Depth depth{334};
  const MateLen probe_max_len = MateLen::Infinite();
  PnDn pn{2}, dn{3};
  bool has_old_child{false};

  entry.Init(0x264, entry_hand, depth);
  entry.UpdateDisproven();

  EXPECT_TRUE(entry.LookUpWithLen(entry_hand, depth, probe_max_len, pn, dn, has_old_child));
  EXPECT_EQ(pn, 2);
  EXPECT_EQ(dn, 3);
  EXPECT_FALSE(has_old_child);

  EXPECT_FALSE(entry.LookUpWithLen(inferior_hand, depth, probe_max_len, pn, dn, has_old_child));
  EXPECT_EQ(pn, 2);
  EXPECT_EQ(dn, 3);
  EXPECT_FALSE(has_old_child);
}

TEST(EntryTest, SetPossibleRepetition_PnDn) {
  Entry entry;
  entry.Init(0x264, HAND_ZERO, kMaxDepthFromRoot);
  entry.UpdateUnknown(334, 33, 4);
  entry.SetPossibleRepetition();
  EXPECT_EQ(entry.Pn(), 1);
  EXPECT_EQ(entry.Dn(), 1);
}

TEST(EntryTest, Init_ProvenLen) {
  Entry entry;
  entry.Init(0x264, HAND_ZERO, kMaxDepthFromRoot);
  EXPECT_EQ(entry.ProvenLen(), MateLen::Infinite());
}

TEST(EntryTest, UpdateProven_ProvenLen) {
  Entry entry;
  const MateLen len1{334};
  const MateLen len2{3340};
  const MateLen len3{264};
  entry.Init(0x264, HAND_ZERO, kMaxDepthFromRoot);
  entry.UpdateProven(len1, 1);
  EXPECT_EQ(entry.ProvenLen(), len1);

  entry.UpdateProven(len2, 1);
  EXPECT_EQ(entry.ProvenLen(), len1);

  entry.UpdateProven(len3, 1);
  EXPECT_EQ(entry.ProvenLen(), len3);
}

TEST(EntryTest, UpdateProven_SearchedLenFollowsLen) {
  Entry entry;
  const MateLen len{11};
  const Move pv_move1 = make_move(SQ_53, SQ_52, B_PAWN);
  const Move pv_move2 = make_move(SQ_54, SQ_53, B_PAWN);

  entry.Init(0x264, HAND_ZERO, kMaxDepthFromRoot);
  entry.UpdateProven(len, 1, pv_move1);
  EXPECT_EQ(entry.SearchedLen(), len);

  entry.UpdateProven(len, 1);
  EXPECT_EQ(entry.SearchedLen(), len);

  entry.UpdateProven(len, 1, pv_move2);
  EXPECT_EQ(entry.SearchedLen(), len);

  entry.UpdateProven(MateLen{9}, 1);
  EXPECT_EQ(entry.SearchedLen(), MateLen{9});
}

TEST(EntryTest, UpdateProven_FillsPvMoveForSameLen) {
  Entry entry;
  const MateLen len{7};
  const Move pv_move = make_move(SQ_53, SQ_52, B_PAWN);
  entry.Init(0x264, HAND_ZERO, kMaxDepthFromRoot);

  entry.UpdateProven(len, 3);
  EXPECT_EQ(entry.PvMove16(), Move16{MOVE_NONE});

  entry.UpdateProven(len, 2, pv_move);
  EXPECT_EQ(entry.ProvenLen(), len);
  EXPECT_EQ(entry.PvMove16(), Move16{pv_move});
  EXPECT_EQ(entry.Unused(), 2);

  entry.UpdateProven(len, 3);
  EXPECT_EQ(entry.PvMove16(), Move16{pv_move});
  EXPECT_EQ(entry.Unused(), 2);
}

namespace {
struct ProofCandidate {
  MateLen len;
  PieceCount unused;
  Move pv_move;
};

// 同一proof handの候補は len と unused が小さい方へ収束する。pv_move は同じ len なら後から来た設定済みの手が勝つ
// （後勝ち）ため、保存順に依存する。
void ExpectProofTuple(const Entry& entry, const ProofCandidate& expected) {
  EXPECT_EQ(entry.ProvenLen(), expected.len);
  EXPECT_EQ(entry.Unused(), expected.unused);
  EXPECT_EQ(entry.PvMove16(), Move16{expected.pv_move});
}

void ExpectLenAndNotUsed(const Entry& entry, const ProofCandidate& expected) {
  EXPECT_EQ(entry.ProvenLen(), expected.len);
  EXPECT_EQ(entry.Unused(), expected.unused);
}

void StoreByUpdateProven(Entry& entry, const ProofCandidate& c) {
  entry.UpdateProven(c.len, c.unused, c.pv_move);
}

void StoreByUpdateProtectedProven(Entry& entry, const ProofCandidate& c) {
  entry.UpdateProtectedProven(c.len, c.unused, c.pv_move, true, false, kInitialProtectionGeneration);
}

// 全ての保存順で len と unused が expected に収束することを確認する。pv_move は検査しない。
template <typename Store>
void ExpectAllOrdersConvergeLenAndNotUsed(const std::vector<ProofCandidate>& candidates,
                                          const ProofCandidate& expected,
                                          Store store) {
  std::vector<std::size_t> order(candidates.size());
  std::iota(order.begin(), order.end(), 0);
  do {
    Entry entry;
    entry.Init(0x264, HAND_ZERO, kMaxDepthFromRoot);
    for (const std::size_t i : order) {
      store(entry, candidates[i]);
    }
    ExpectLenAndNotUsed(entry, expected);
  } while (std::next_permutation(order.begin(), order.end()));
}
}  // namespace

TEST(EntryTest, ProofCandidate_TwoCandidatesConvergeLenAndNotUsedInBothOrders) {
  const Move move_a = make_move(SQ_53, SQ_52, B_PAWN);
  const Move move_b = make_move(SQ_54, SQ_53, B_PAWN);
  const ProofCandidate a{MateLen{7}, 0, move_a};
  const ProofCandidate b{MateLen{7}, 1, move_b};

  ExpectAllOrdersConvergeLenAndNotUsed({a, b}, a, StoreByUpdateProven);
  ExpectAllOrdersConvergeLenAndNotUsed({a, b}, a, StoreByUpdateProtectedProven);
}

TEST(EntryTest, ProofCandidate_SameLenLaterPvMoveWinsEvenWithWorseUnused) {
  const Move move_a = make_move(SQ_53, SQ_52, B_PAWN);
  const Move move_b = make_move(SQ_54, SQ_53, B_PAWN);
  const ProofCandidate a{MateLen{7}, 0, move_a};
  const ProofCandidate b{MateLen{7}, 1, move_b};

  for (const auto store : {StoreByUpdateProven, StoreByUpdateProtectedProven}) {
    // unused は良い方を保ったまま、pv_move は後から来た候補の手に更新される。
    Entry a_then_b;
    a_then_b.Init(0x264, HAND_ZERO, kMaxDepthFromRoot);
    store(a_then_b, a);
    store(a_then_b, b);
    ExpectProofTuple(a_then_b, {MateLen{7}, 0, move_b});

    // unused が良い候補が後から来たときは、その候補一式を採用する。
    Entry b_then_a;
    b_then_a.Init(0x264, HAND_ZERO, kMaxDepthFromRoot);
    store(b_then_a, b);
    store(b_then_a, a);
    ExpectProofTuple(b_then_a, {MateLen{7}, 0, move_a});
  }
}

TEST(EntryTest, ProofCandidate_FullOrderIsLenThenNotUsed) {
  const Move small_move = make_move(SQ_53, SQ_52, B_PAWN);
  const Move large_move = make_move(SQ_54, SQ_53, B_PAWN);

  const ProofCandidate best{MateLen{5}, 2, large_move};
  const std::vector<ProofCandidate> candidates{
      best,
      {MateLen{7}, 0, small_move},  // lenが長い
      {MateLen{5}, 3, small_move},  // unusedが多い
      {MateLen{9}, 0, MOVE_NONE},
  };
  ExpectAllOrdersConvergeLenAndNotUsed(candidates, best, StoreByUpdateProven);
  ExpectAllOrdersConvergeLenAndNotUsed(candidates, best, StoreByUpdateProtectedProven);

  // 長い len の候補は、後から来ても短い len の proof の手を上書きしない。
  Entry entry;
  entry.Init(0x264, HAND_ZERO, kMaxDepthFromRoot);
  entry.UpdateProven(best.len, best.unused, best.pv_move);
  entry.UpdateProven(MateLen{7}, 0, small_move);
  ExpectProofTuple(entry, best);
}

TEST(EntryTest, ProofCandidate_UnsetPvMoveNeverOverridesSetPvMoveOfSameLen) {
  const Move move = make_move(SQ_53, SQ_52, B_PAWN);

  for (const auto store : {StoreByUpdateProven, StoreByUpdateProtectedProven}) {
    // 同じ len で unused が悪い手なし候補は、設定済みの手を消さない。
    Entry entry;
    entry.Init(0x264, HAND_ZERO, kMaxDepthFromRoot);
    store(entry, {MateLen{7}, 1, move});
    store(entry, {MateLen{7}, 2, MOVE_NONE});
    ExpectProofTuple(entry, {MateLen{7}, 1, move});
  }
}

TEST(EntryTest, ProofCandidate_TiedUnusedKeepsLastSetPvMove) {
  const Move small_move = make_move(SQ_53, SQ_52, B_PAWN);
  const Move large_move = make_move(SQ_54, SQ_53, B_PAWN);
  ASSERT_LT(Move16{small_move}.to_u16(), Move16{large_move}.to_u16());

  const ProofCandidate none{MateLen{7}, 1, MOVE_NONE};
  const ProofCandidate small{MateLen{7}, 1, small_move};
  const ProofCandidate large{MateLen{7}, 1, large_move};

  for (const auto store : {StoreByUpdateProven, StoreByUpdateProtectedProven}) {
    Entry small_then_large;
    small_then_large.Init(0x264, HAND_ZERO, kMaxDepthFromRoot);
    store(small_then_large, small);
    store(small_then_large, large);
    ExpectProofTuple(small_then_large, large);

    Entry large_then_small;
    large_then_small.Init(0x264, HAND_ZERO, kMaxDepthFromRoot);
    store(large_then_small, large);
    store(large_then_small, small);
    ExpectProofTuple(large_then_small, small);

    // 手なしの候補は、設定済みの手を消さず、先に来ていても後から設定済みの手で埋まる。
    Entry set_then_none;
    set_then_none.Init(0x264, HAND_ZERO, kMaxDepthFromRoot);
    store(set_then_none, large);
    store(set_then_none, none);
    ExpectProofTuple(set_then_none, large);

    Entry none_then_set;
    none_then_set.Init(0x264, HAND_ZERO, kMaxDepthFromRoot);
    store(none_then_set, none);
    store(none_then_set, large);
    ExpectProofTuple(none_then_set, large);
  }
}

TEST(EntryTest, ProofCandidate_RegularAndProtectedStoresAgree) {
  const Move small_move = make_move(SQ_53, SQ_52, B_PAWN);
  const Move large_move = make_move(SQ_54, SQ_53, B_PAWN);
  const std::vector<ProofCandidate> candidates{
      {MateLen{7}, 1, large_move}, {MateLen{7}, 1, small_move}, {MateLen{7}, 2, MOVE_NONE},
      {MateLen{9}, 0, small_move}, {MateLen{7}, 1, MOVE_NONE},
  };
  const ProofCandidate& best = candidates[1];

  std::vector<std::size_t> order(candidates.size());
  std::iota(order.begin(), order.end(), 0);
  do {
    Entry regular;
    Entry protected_entry;
    regular.Init(0x264, HAND_ZERO, kMaxDepthFromRoot);
    protected_entry.Init(0x264, HAND_ZERO, kMaxDepthFromRoot);
    for (const std::size_t i : order) {
      StoreByUpdateProven(regular, candidates[i]);
      StoreByUpdateProtectedProven(protected_entry, candidates[i]);
      EXPECT_EQ(regular.ProvenLen(), protected_entry.ProvenLen());
      EXPECT_EQ(regular.Unused(), protected_entry.Unused());
      EXPECT_EQ(regular.PvMove16(), protected_entry.PvMove16());
    }
    ExpectLenAndNotUsed(regular, best);
    ExpectLenAndNotUsed(protected_entry, best);
  } while (std::next_permutation(order.begin(), order.end()));
}

TEST(EntryTest, ProofCandidate_ProtectStateIsMonotonicRegardlessOfOrder) {
  const Move move_a = make_move(SQ_53, SQ_52, B_PAWN);
  const Move move_b = make_move(SQ_54, SQ_53, B_PAWN);
  const ProofCandidate a{MateLen{7}, 0, move_a};
  const ProofCandidate b{MateLen{7}, 1, move_b};

  for (const bool is_protected_best : {true, false}) {
    for (const bool best_first : {true, false}) {
      Entry entry;
      entry.Init(0x264, HAND_ZERO, kMaxDepthFromRoot);
      const auto store = [&](const ProofCandidate& c, bool is_protected) {
        entry.UpdateProven(c.len, c.unused, c.pv_move, is_protected, kInitialProtectionGeneration);
      };
      if (best_first) {
        store(a, is_protected_best);
        store(b, !is_protected_best);
      } else {
        store(b, !is_protected_best);
        store(a, is_protected_best);
      }
      // どちらの保存順でも、片方が保護付きなら保護は外れない。len と unused は保護有無に依存しない。
      EXPECT_TRUE(entry.IsProtected(kInitialProtectionGeneration));
      ExpectLenAndNotUsed(entry, a);
    }
  }
}

TEST(EntryTest, ProofCandidate_PromotionToProtectedReplacesLongerUnprotectedProofExplicitly) {
  const Move move_a = make_move(SQ_53, SQ_52, B_PAWN);
  const Move move_b = make_move(SQ_54, SQ_53, B_PAWN);

  // 例外: 未保護の短いproofを、replace_unprotected 指定の保護proofが長くても置換する。
  Entry entry;
  entry.Init(0x264, HAND_ZERO, kMaxDepthFromRoot);
  entry.UpdateProven(MateLen{7}, 0, move_a);
  ASSERT_FALSE(entry.IsProtected(kInitialProtectionGeneration));
  entry.UpdateProtectedProven(MateLen{9}, 2, move_b, true, true, kInitialProtectionGeneration);
  EXPECT_TRUE(entry.IsProtected(kInitialProtectionGeneration));
  ExpectProofTuple(entry, {MateLen{9}, 2, move_b});

  // 保護済みになった後は通常の候補順位に戻り、短い候補が一式で置換する。
  entry.UpdateProtectedProven(MateLen{7}, 1, move_a, true, true, kInitialProtectionGeneration);
  ExpectProofTuple(entry, {MateLen{7}, 1, move_a});

  // 例外指定がなければ、未保護の短いproofは長い保護proofで置換されない。
  Entry no_replace;
  no_replace.Init(0x264, HAND_ZERO, kMaxDepthFromRoot);
  no_replace.UpdateProven(MateLen{7}, 0, move_a);
  no_replace.UpdateProtectedProven(MateLen{9}, 2, move_b, true, false, kInitialProtectionGeneration);
  EXPECT_TRUE(no_replace.IsProtected(kInitialProtectionGeneration));
  ExpectProofTuple(no_replace, {MateLen{7}, 0, move_a});
}

TEST(EntryTest, ProofCandidate_CompletePvPromotionOverridesCandidateOrder) {
  const Move better_move = make_move(SQ_53, SQ_52, B_PAWN);
  const Move complete_move = make_move(SQ_54, SQ_53, B_PAWN);

  // 例外: 完成済みPVは、同じlenでunusedが悪くても未完成の良い候補を置換する。
  Entry entry;
  entry.Init(0x264, HAND_ZERO, kMaxDepthFromRoot);
  entry.UpdateProtectedProven(MateLen{7}, 0, better_move, true, true, kInitialProtectionGeneration);
  entry.UpdateProtectedProven(MateLen{7}, 2, complete_move, true, true, kInitialProtectionGeneration,
                              /*pv_chain_complete=*/true);
  EXPECT_TRUE(entry.IsPvChainComplete());
  ExpectProofTuple(entry, {MateLen{7}, 2, complete_move});

  // 完成済み同士で len と unused が同じなら、新しい完成鎖の採用手へ差し替える（候補順位の例外）。
  entry.UpdateProtectedProven(MateLen{7}, 2, better_move, true, true, kInitialProtectionGeneration,
                              /*pv_chain_complete=*/true);
  EXPECT_TRUE(entry.IsPvChainComplete());
  ExpectProofTuple(entry, {MateLen{7}, 2, better_move});
  entry.UpdateProtectedProven(MateLen{7}, 2, complete_move, true, true, kInitialProtectionGeneration,
                              /*pv_chain_complete=*/true);
  ExpectProofTuple(entry, {MateLen{7}, 2, complete_move});

  // 完成済みのtupleは、未完成候補が良くても通常保存・保護保存のどちらでも崩さない。
  entry.UpdateProven(MateLen{7}, 0, better_move);
  entry.UpdateProtectedProven(MateLen{7}, 0, better_move, true, true, kInitialProtectionGeneration);
  EXPECT_TRUE(entry.IsPvChainComplete());
  ExpectProofTuple(entry, {MateLen{7}, 2, complete_move});

  // 例外: 同じ len で unused が悪い完成済み候補でも、設定済みの手は後勝ちで差し替わり、完成フラグは落ちる。
  entry.UpdateProtectedProven(MateLen{7}, 3, better_move, true, true, kInitialProtectionGeneration,
                              /*pv_chain_complete=*/true);
  EXPECT_FALSE(entry.IsPvChainComplete());
  ExpectProofTuple(entry, {MateLen{7}, 2, better_move});
}

TEST(EntryTest, Init_DisprovenLen) {
  Entry entry;
  entry.Init(0x264, HAND_ZERO, kMaxDepthFromRoot);
  EXPECT_EQ(entry.DisprovenLen(), MateLen::Minus1());
}

TEST(EntryTest, UpdateDisproven_DisprovenLen) {
  Entry entry;
  entry.Init(0x264, HAND_ZERO, kMaxDepthFromRoot);
  entry.UpdateDisproven();
  EXPECT_EQ(entry.DisprovenLen(), MateLen::MaxLen());
}

TEST(EntryTest, UpdateDisproven_PreservesSiblingFieldsAndFinalUpdateOrder) {
  constexpr Key kKey = std::numeric_limits<Key>::max();
  constexpr Hand kHand = static_cast<Hand>(HAND_BIT_MASK);

  Entry entry;
  entry.Init(kKey, kHand, kMaxDepthFromRoot);
  entry.SetPossibleRepetition();
  entry.SetProtectionGeneration(true, kMaxProtectionGeneration);
  entry.UpdateUnknown(264, 5, 7, MateLen{23});
  entry.UpdateDisproven();
  entry.UpdateUnknown(0, 11, 13, MateLen{7});
  entry.UpdateDisproven();

  EXPECT_EQ(entry.BoardKey(), kKey);
  EXPECT_EQ(entry.GetHand(), kHand);
  EXPECT_EQ(entry.Pn(), kInfinitePnDn);
  EXPECT_EQ(entry.Dn(), 0);
  EXPECT_EQ(entry.SearchedLen(), MateLen::MaxLen());
  EXPECT_EQ(entry.MinDepth(), 264);
  EXPECT_TRUE(entry.IsPossibleRepetition());
  EXPECT_EQ(entry.StoredProtectionGeneration(), kMaxProtectionGeneration);
}

TEST(EntryTest, LookUp_UseOldChild_Superior) {
  Entry entry;
  const Hand hand1{MakeHand<PAWN, LANCE, LANCE>()};
  const Hand hand2{MakeHand<PAWN, LANCE, LANCE, LANCE, GOLD>()};
  const Depth depth1{334};
  const Depth depth2{2604};
  const Depth depth3{264};
  PnDn pn{1}, dn{1};
  bool has_old_child{false};

  entry.Init(0x264, hand1, kMaxDepthFromRoot);
  entry.UpdateUnknown(depth1, 33, 4);
  entry.LookUp(hand2, depth2, pn, dn, has_old_child);
  EXPECT_TRUE(has_old_child);

  has_old_child = false;
  entry.LookUp(hand2, depth3, pn, dn, has_old_child);
  EXPECT_FALSE(has_old_child);
}

TEST(EntryTest, LookUp_UseOldChild_Inferior) {
  Entry entry;
  const Hand hand1{MakeHand<PAWN, LANCE, LANCE>()};
  const Hand hand2{MakeHand<PAWN>()};
  const Depth depth1{334};
  const Depth depth2{2604};
  const Depth depth3{264};
  PnDn pn{1}, dn{1};
  bool has_old_child{false};

  entry.Init(0x264, hand1, kMaxDepthFromRoot);
  entry.UpdateUnknown(depth1, 33, 4);
  entry.LookUp(hand2, depth2, pn, dn, has_old_child);
  EXPECT_TRUE(has_old_child);

  has_old_child = false;
  entry.LookUp(hand2, depth3, pn, dn, has_old_child);
  EXPECT_FALSE(has_old_child);
}
}  // namespace komori::tt
