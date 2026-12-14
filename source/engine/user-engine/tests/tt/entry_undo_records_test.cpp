#include <algorithm>
#include <cstdint>
#include <vector>

#include <gtest/gtest.h>

#include "komori/tt/entry.hpp"

namespace komori::tt {
namespace {

/// `i % 3` が 0 なら 4 word とも、1 なら word1 と word3 だけが未使用の slot と違い、2 なら未使用の slot と同じ。
EntryUndoRecord MakeRecord(std::uint32_t i) {
  EntryUndoRecord record = EntryUndoRecords::BlankRecord(i, i + 1);
  if (i % 3 == 0) {
    record.word0 = std::uint64_t{i} * 3;
    record.word2 = std::uint64_t{i} * 7 + 1;
  }
  if (i % 3 != 2) {
    record.word1 = std::uint64_t{i} * 5 + 1;
    record.word3 = std::uint64_t{i} * 11 + 1;
  }
  return record;
}

/// `MakeRecord(i)` の語数。
std::size_t WordsOf(std::uint32_t i) {
  return i % 3 == 0 ? 5 : (i % 3 == 1 ? 3 : 1);
}

void Push(EntryUndoRecords& records, std::uint32_t i) {
  records.Push(MakeRecord(i));
}

bool SameRecord(const EntryUndoRecord& lhs, const EntryUndoRecord& rhs) {
  return lhs.index == rhs.index && lhs.prev_stamp == rhs.prev_stamp && lhs.word0 == rhs.word0 &&
         lhs.word1 == rhs.word1 && lhs.word2 == rhs.word2 && lhs.word3 == rhs.word3;
}

// 持つ word の数が違う記録が混ざり塊の境目をまたいでも、積んだ内容を新しい順に返す。
TEST(EntryUndoRecordsTest, PopsMixedRecordsNewestFirstAcrossChunks) {
  EntryUndoRecords records;
  constexpr std::uint32_t kCount = 200000;
  for (std::uint32_t i = 0; i < kCount; ++i) {
    Push(records, i);
  }
  ASSERT_EQ(records.size(), kCount);
  const std::size_t mid = records.End();
  for (std::uint32_t i = kCount; i < kCount + 1000; ++i) {
    Push(records, i);
  }

  std::uint32_t next = kCount + 1000;
  std::uint64_t mismatches = 0;
  records.PopUntil(mid, [&](const EntryUndoRecord& record) { mismatches += !SameRecord(record, MakeRecord(--next)); });
  EXPECT_EQ(next, kCount);
  EXPECT_EQ(records.size(), kCount);
  EXPECT_EQ(records.End(), mid);
  records.PopUntil(0, [&](const EntryUndoRecord& record) { mismatches += !SameRecord(record, MakeRecord(--next)); });
  EXPECT_EQ(next, 0U);
  EXPECT_EQ(mismatches, 0U);
  EXPECT_TRUE(records.empty());
  EXPECT_EQ(records.End(), 0U);
}

// 除いた記録を詰めても、残した記録は積んだ順のまま辿れ、続きから積める。
TEST(EntryUndoRecordsTest, FilterKeepsOrderOfRemainingRecords) {
  EntryUndoRecords records;
  for (std::uint32_t i = 0; i < 10; ++i) {
    Push(records, i);
  }
  const std::size_t first = records.End();
  for (std::uint32_t i = 10; i < 50000; ++i) {
    Push(records, i);
  }
  std::uint32_t seen = 50000;
  records.Filter(first, [&](const EntryUndoRecord& record) {
    EXPECT_EQ(record.index, --seen);
    return record.index % 4 == 0;
  });
  EXPECT_EQ(seen, 10U);
  EXPECT_EQ(records.size(), 10U + (49996 - 12) / 4 + 1);
  Push(records, 60000);

  std::vector<std::uint32_t> popped;
  records.PopUntil(0, [&](const EntryUndoRecord& record) {
    EXPECT_TRUE(SameRecord(record, MakeRecord(record.index)));
    popped.push_back(record.index);
  });
  std::vector<std::uint32_t> expected;
  for (std::uint32_t i = 0; i < 50000; ++i) {
    if (i < 10 || i % 4 == 0) {
      expected.push_back(i);
    }
  }
  expected.push_back(60000);
  std::reverse(expected.begin(), expected.end());
  EXPECT_EQ(popped, expected);
}

// 先読みした最大は実際に確保した領域を下回らず、余分は最後の塊 1 つ（32,768 語）以下にとどまる。記録の語数は
// 未使用の slot と違う word の数で決まる。
TEST(EntryUndoRecordsTest, BytesStayWithinPredictedPeakAndNearSize) {
  EntryUndoRecords records;
  std::uint32_t next = 0;
  std::uint64_t expected_words = 0;
  for (const std::uint64_t more : {1U, 300U, 40U, 3000U, 70000U, 1000000U}) {
    const std::uint64_t peak = records.PeakBytesAfter(more);
    for (std::uint64_t i = 0; i < more; ++i) {
      expected_words += WordsOf(next);
      Push(records, next++);
    }
    const std::uint64_t bytes = records.PeakBytesAfter(0);
    const std::uint64_t words = records.End();
    EXPECT_LE(bytes, peak);
    EXPECT_GE(bytes, words * 8);
    EXPECT_LE(bytes, (words * 2 + 256) * 8 + 1024);
    EXPECT_LE(bytes, (words + 32768) * 8 + 1024);
  }
  EXPECT_EQ(records.End(), expected_words);

  records.Release();
  EXPECT_TRUE(records.empty());
  EXPECT_EQ(records.PeakBytesAfter(0), 0U);
}

}  // namespace
}  // namespace komori::tt
