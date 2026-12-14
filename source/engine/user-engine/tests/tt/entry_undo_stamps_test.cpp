#include <algorithm>
#include <cstdint>
#include <random>
#include <unordered_map>
#include <vector>

#include <gtest/gtest.h>

#include "komori/tt/entry.hpp"

namespace komori::tt {
namespace {

// 印の出し入れが、伸ばす・取り除くの後も slot 番号ごとの印と一致する。
TEST(EntryUndoStampsTest, MatchesModelUnderExchangeAndRestore) {
  std::mt19937_64 rng{833};
  EntryUndoStamps stamps;
  std::unordered_map<std::uint32_t, std::uint32_t> model;
  std::uint64_t mismatches = 0;
  for (int step = 0; step < 300000; ++step) {
    // TT の slot は近い番号がまとまって書かれる。
    const std::uint32_t index =
        static_cast<std::uint32_t>(rng() % 64) * 1000003U + static_cast<std::uint32_t>(rng() % 96);
    const std::uint32_t scope = 1 + static_cast<std::uint32_t>(rng() % 5);
    const auto it = model.find(index);
    if (rng() % 3 != 0) {
      const std::uint32_t expected = it == model.end() ? 0 : it->second;
      mismatches += stamps.Exchange(index, scope) != expected;
      model[index] = scope;
    } else if (it != model.end()) {
      const std::uint32_t stamp = rng() % 2 == 0 ? 0 : scope;
      stamps.Restore(index, stamp);
      if (stamp == 0) {
        model.erase(it);
      } else {
        it->second = stamp;
      }
    }
    mismatches += stamps.Size() != model.size();
  }
  EXPECT_EQ(mismatches, 0U);
  for (const auto& [index, stamp] : model) {
    EXPECT_EQ(stamps.Exchange(index, stamp), stamp);
  }
}

// 領域は印の件数に比例し、先読みした最大（伸ばす間の新旧の領域を含む）を超えない。
TEST(EntryUndoStampsTest, BytesStayWithinPredictedPeak) {
  EntryUndoStamps stamps;
  EXPECT_EQ(stamps.Bytes(), 0U);
  EXPECT_EQ(stamps.PeakBytesAfter(0), 0U);
  std::uint32_t next_index = 0;
  for (const std::uint64_t more : {1U, 700U, 100U, 5000U, 60000U}) {
    const std::uint64_t peak = stamps.PeakBytesAfter(more);
    std::uint64_t max_bytes = 0;
    for (std::uint64_t i = 0; i < more; ++i) {
      EXPECT_EQ(stamps.Exchange(next_index++, 1), 0U);
      max_bytes = std::max(max_bytes, stamps.Bytes());
    }
    EXPECT_LE(max_bytes, peak);
    EXPECT_LE(stamps.Bytes(), std::max<std::uint64_t>(8192, stamps.Size() * 8 * 8 / 3));
    EXPECT_EQ(stamps.PeakBytesAfter(0), stamps.Bytes());
  }

  stamps.Release();
  EXPECT_EQ(stamps.Size(), 0U);
  EXPECT_EQ(stamps.Bytes(), 0U);
}

}  // namespace
}  // namespace komori::tt
