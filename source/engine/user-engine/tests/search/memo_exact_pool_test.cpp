#include "komori/search/pv/memo_exact_pool.hpp"

#include <cstdint>
#include <unordered_map>

#include <gtest/gtest.h>

namespace komori::search {
namespace {

TEST(MemoExactPoolTest, ReusesErasedNode) {
  memo_exact::NodePool pool;
  using Map = std::unordered_map<int, std::uint64_t, std::hash<int>, std::equal_to<int>,
                                 memo_exact::PoolAllocator<std::pair<const int, std::uint64_t>>>;
  Map map{Map::allocator_type{&pool}};
  map.emplace(1, 10);
  const auto* first = &*map.find(1);
  map.erase(1);
  map.emplace(2, 20);
  EXPECT_EQ(&*map.find(2), first);
}

TEST(MemoExactPoolTest, ReportsProgressPerChunkOnRelease) {
  memo_exact::NodePool pool;
  for (int i = 0; i < 100000; ++i) {
    pool.AllocateNode(48, 8);
  }
  std::uint64_t calls = 0;
  pool.Release([&calls] { ++calls; });
  EXPECT_GT(calls, 0U);
  EXPECT_LT(calls, 100U);

  calls = 0;
  pool.Release([&calls] { ++calls; });
  EXPECT_EQ(calls, 0U);
}

}  // namespace
}  // namespace komori::search
