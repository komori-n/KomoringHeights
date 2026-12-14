#include <array>
#include <limits>

#include <gtest/gtest.h>

#include "komori/search/core/search_core.hpp"

namespace komori::search {
namespace {
void ExpectExactUpdate(const NodeValue& a, const NodeValue& b) {
  EXPECT_EQ(a.hand, b.hand);
  EXPECT_EQ(a.len, b.len);
  EXPECT_EQ(a.unused, b.unused);
  EXPECT_EQ(a.effective_unused, b.effective_unused);
  EXPECT_EQ(a.pn, b.pn);
  EXPECT_EQ(a.dn, b.dn);
  EXPECT_EQ(a.repetition_start, b.repetition_start);
}
}  // namespace

TEST(PvCompletedUpdateTest, PreservesAllSevenFieldsWithoutDerivingSpareCounts) {
  for (const auto len : {0U, 1U, 3999U}) {
    for (const auto hand : std::array<Hand, 2>{HAND_ZERO, static_cast<Hand>(0xffffffffU)}) {
      NodeValue source{hand, MateLen{len}, 7, 8};
      const auto packed = PvCompletedUpdate::TryPack(source);
      ASSERT_TRUE(packed);
      ExpectExactUpdate(static_cast<NodeValue>(*packed), source);
    }
  }
  EXPECT_EQ(sizeof(PvCompletedUpdate), 12U);
  EXPECT_EQ(sizeof(NodeValue), 24U);
  EXPECT_EQ(sizeof(PvProofCertificateNode), sizeof(std::uintptr_t));
  EXPECT_EQ(sizeof(PvWitnessNode), alignof(std::uint64_t) == 8 ? 56U : 52U);
}

TEST(PvCompletedUpdateTest, RejectsNonfinalMetadataBeforeItCanBecomeFixed) {
  const NodeValue source{};
  for (const auto pn : std::array<PnDn, 2>{1, kInfinitePnDn}) {
    auto bad = source;
    bad.pn = pn;
    EXPECT_FALSE(PvCompletedUpdate::TryPack(bad));
    EXPECT_EQ(bad.pn, pn);
  }
  for (const auto dn : std::array<PnDn, 2>{0, kInfinitePnDn - 1}) {
    auto bad = source;
    bad.dn = dn;
    EXPECT_FALSE(PvCompletedUpdate::TryPack(bad));
    EXPECT_EQ(bad.dn, dn);
  }
  for (const Depth repetition : {0, 3999, 4001}) {
    auto bad = source;
    bad.repetition_start = repetition;
    EXPECT_FALSE(PvCompletedUpdate::TryPack(bad));
    EXPECT_EQ(bad.repetition_start, repetition);
  }
}

TEST(PvCompletedUpdateTest, RejectsMateLenSpecialValuesBeforeCallingSaturatingLen) {
  EXPECT_EQ(MateLen::Min().Len(), 0U);
  EXPECT_EQ(MateLen::Minus1().Len(), 0U);
  for (const auto len : {MateLen::Min(), MateLen::Minus1(), MateLen::MaxLen(), MateLen::Infinite()}) {
    NodeValue bad{};
    bad.len = len;
    EXPECT_FALSE(PvCompletedUpdate::TryPack(bad));
    EXPECT_EQ(bad.len, len);
  }
  EXPECT_TRUE(PvCompletedUpdate::TryPack(NodeValue{}));
}
}  // namespace komori::search
