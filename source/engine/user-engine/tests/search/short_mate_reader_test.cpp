#include "komori/search/construct/port/short_mate_reader.hpp"

#include <atomic>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>

#include <gtest/gtest.h>
#include <usi.h>

#include "komori/search/core/search_core.hpp"
#include "komori/search/pv/rule/validation.hpp"
#include "test_lib.hpp"

namespace komori::search {
namespace {

/// 最短9手詰め。`1c2c+` の後、`2a3a` は7手、`2a1a` は1手で詰む
constexpr const char* kMateInNine = "7k1/9/8R/9/9/9/9/9/K8 b B 1";

class ShortMateReaderTest : public testing::Test {
 protected:
  ShortMateReaderTest()
      : monitor_{Span<std::atomic_uint64_t*>{node_counters_},
                 &stop_,
                 /*pv_interval_ms=*/1000,
                 /*time_limit_ms=*/std::numeric_limits<TimePoint>::max(),
                 std::numeric_limits<std::uint64_t>::max(),
                 /*num_threads=*/1},
        core_{monitor_, tt_, root_moves_, 0, false, 1, false} {
    tt_.Resize(1);
    n_.Pos().set_nodes(&nodes_);
    Play("1c2c+");
  }

  void Play(const std::string& move) { n_->DoMove(USI::to_move(n_.Pos(), move)); }

  std::optional<std::uint32_t> Known(const detail::ShortMateReader& reader) {
    return reader.Known({n_->BoardKey(), n_->OrHand()});
  }

  std::atomic_uint64_t& nodes_{ResetSearchNodes()};
  NodeCounters node_counters_{&nodes_};
  std::atomic_bool stop_{false};
  tt::TranspositionTable tt_{};
  RootMoves root_moves_{};
  SearchMonitor monitor_;
  SearchCore core_;
  ::TestNode n_{kMateInNine, NodeType::kOrNode};
};

constexpr detail::ShortMateReader::Limits kLimits{/*quick_reads=*/1, /*reads=*/100000, /*total_reads=*/1000000};

// 最短の手数を覚え、同じ局面は読み直さない。
TEST_F(ShortMateReaderTest, FindsShortestLengthOnce) {
  detail::ShortMateReader reader{core_, kLimits};
  Play("2a3a");
  const auto sfen = n_.Pos().sfen();
  EXPECT_EQ(Known(reader), std::nullopt);
  EXPECT_TRUE(reader.Discover(*n_, 15, /*quick=*/false));
  EXPECT_EQ(Known(reader), 7U);
  EXPECT_EQ(reader.Found(), 1U);
  EXPECT_EQ(n_.Pos().sfen(), sfen);

  const std::uint64_t reads = reader.TotalReads();
  EXPECT_GT(reads, 0U);
  EXPECT_FALSE(reader.Discover(*n_, 15, /*quick=*/false));
  EXPECT_EQ(reader.TotalReads(), reads);
}

// 粗い読みで読み切れなかった局面だけを、十分な読みで読み直す。
TEST_F(ShortMateReaderTest, RereadsPositionCutByQuickLimit) {
  detail::ShortMateReader reader{core_, kLimits};
  Play("2a3a");
  EXPECT_FALSE(reader.Discover(*n_, 15, /*quick=*/true));
  const std::uint64_t quick_reads = reader.TotalReads();
  EXPECT_GT(quick_reads, 0U);
  EXPECT_FALSE(reader.Discover(*n_, 15, /*quick=*/true));
  EXPECT_EQ(reader.TotalReads(), quick_reads);
  EXPECT_TRUE(reader.Discover(*n_, 15, /*quick=*/false));
  EXPECT_EQ(Known(reader), 7U);

  auto limits = kLimits;
  limits.quick_reads = limits.reads;
  detail::ShortMateReader settled_reader{core_, limits};
  EXPECT_FALSE(settled_reader.Discover(*n_, 5, /*quick=*/true));
  const std::uint64_t settled_reads = settled_reader.TotalReads();
  EXPECT_FALSE(settled_reader.Discover(*n_, 5, /*quick=*/false));
  EXPECT_EQ(settled_reader.TotalReads(), settled_reads);
}

// 手数の上限以内に詰まない局面と、読み切れない局面は、見つからなかったとする。
TEST_F(ShortMateReaderTest, ReportsNothingBeyondLimits) {
  Play("2a3a");
  detail::ShortMateReader short_reader{core_, kLimits};
  EXPECT_FALSE(short_reader.Discover(*n_, 5, /*quick=*/false));
  EXPECT_EQ(Known(short_reader), std::nullopt);
  EXPECT_EQ(short_reader.Found(), 0U);

  auto limits = kLimits;
  limits.reads = 1;
  detail::ShortMateReader cut_reader{core_, limits};
  EXPECT_FALSE(cut_reader.Discover(*n_, 15, /*quick=*/false));
  EXPECT_EQ(Known(cut_reader), std::nullopt);

  limits = kLimits;
  limits.total_reads = 0;
  detail::ShortMateReader empty_reader{core_, limits};
  EXPECT_FALSE(empty_reader.Discover(*n_, 15, /*quick=*/false));
  EXPECT_EQ(empty_reader.TotalReads(), 0U);
}

// 玉方の局面から、最長の受けを選んで最短で詰ます手順を作る。
TEST_F(ShortMateReaderTest, BuildsShortestLineFromAndNode) {
  detail::ShortMateReader reader{core_, kLimits};
  const auto line = reader.ShortestLine(*n_, 14);
  ASSERT_TRUE(line.has_value());
  EXPECT_EQ(line->size(), 8U);
  std::string error;
  EXPECT_TRUE(ValidatePvSuffix(*n_, *line, &error)) << error;
  EXPECT_TRUE(IsStrictPvTerminal(*n_, *line));
}

}  // namespace
}  // namespace komori::search
