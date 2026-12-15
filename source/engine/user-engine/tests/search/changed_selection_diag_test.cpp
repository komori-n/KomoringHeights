#include <cstdint>
#include <vector>

#include <gtest/gtest.h>

#include "komori/search/construct/port/pv_diagnostics.hpp"

namespace komori::search {
namespace {

// TT や局面を使わず、診断文字列だけを固定する。candidate.move は識別用の番号である。
ResolveCandidate MakeCandidate(int id, PnDn pn, int child_len) {
  ResolveCandidate candidate{};
  candidate.move = static_cast<Move>(id);
  candidate.lookup.pn = pn;
  candidate.lookup.len = MateLen{static_cast<std::uint32_t>(child_len)};
  return candidate;
}

Move Id(int id) {
  return static_cast<Move>(id);
}

}  // namespace

TEST(ChangedSelectionDiagTest, ReportsLongerWhenNewMoveIsLonger) {
  const std::vector<ResolveCandidate> candidates{MakeCandidate(1, 0, 4), MakeCandidate(2, 0, 6)};
  EXPECT_EQ(FormatChangedSelectionLens(candidates, Id(1), Id(2)), " old_len=5 new_len=7 direction=longer");
}

TEST(ChangedSelectionDiagTest, ReportsShorterAndEqual) {
  const std::vector<ResolveCandidate> candidates{MakeCandidate(1, 0, 6), MakeCandidate(2, 0, 4),
                                                 MakeCandidate(3, 0, 6)};
  EXPECT_EQ(FormatChangedSelectionLens(candidates, Id(1), Id(2)), " old_len=7 new_len=5 direction=shorter");
  EXPECT_EQ(FormatChangedSelectionLens(candidates, Id(1), Id(3)), " old_len=7 new_len=7 direction=equal");
}

TEST(ChangedSelectionDiagTest, ReportsUnknownWhenEitherSideIsNotProven) {
  const std::vector<ResolveCandidate> candidates{MakeCandidate(1, 3, 4), MakeCandidate(2, 0, 6)};
  EXPECT_EQ(FormatChangedSelectionLens(candidates, Id(1), Id(2)), " old_len=none new_len=7 direction=unknown");
  EXPECT_EQ(FormatChangedSelectionLens(candidates, Id(2), Id(1)), " old_len=7 new_len=none direction=unknown");
  // 旧の手が候補に無い、または新の手が選ばれていない(no_proven_selection)場合。
  EXPECT_EQ(FormatChangedSelectionLens(candidates, Id(9), MOVE_NONE), " old_len=none new_len=none direction=unknown");
}

}  // namespace komori::search
