#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "komori/tt/entry.hpp"
#include "test_lib.hpp"

namespace komori::tt {
namespace {
constexpr Key kBoardKeyA = 0x1111111111111111ULL;
constexpr Key kBoardKeyB = 0x2222222222222222ULL;
const Hand kHandA = MakeHand<PAWN>();
const Hand kHandB = MakeHand<LANCE, LANCE>();
const Move kMoveB = make_move(SQ_53, SQ_52, B_PAWN);

void PublishA(Entry& entry) {
  entry.Init(kBoardKeyA, kHandA, 11);
  entry.UpdateUnknown(11, 101, 103, MateLen{7});
  entry.SetPossibleRepetition();
}

void PublishB(Entry& entry) {
  entry.Init(kBoardKeyB, kHandB, 22);
  entry.SetPossibleRepetition();
  entry.UpdateProven(MateLen{9}, 2, kMoveB, true, 3);
}

bool IsPublishedA(const EntrySnapshot& entry) {
  return entry.BoardKey() == kBoardKeyA && entry.GetHand() == kHandA && entry.MinDepth() == 11 &&
         entry.IsPossibleRepetition() && !entry.IsFinal() && entry.Pn() == 1 && entry.Dn() == 1 &&
         entry.SearchedLen() == MateLen::Zero();
}

bool IsPublishedB(const EntrySnapshot& entry) {
  return entry.BoardKey() == kBoardKeyB && entry.GetHand() == kHandB && entry.MinDepth() == 22 && entry.IsProven() &&
         entry.Pn() == 0 && entry.Dn() == kInfinitePnDn && entry.ProvenLen() == MateLen{9} && entry.Unused() == 2 &&
         entry.IsProtected(3) && entry.IsPossibleRepetition() && entry.PvMove16() == Move16{kMoveB};
}

void ExpectSamePayload(const EntrySnapshot& actual, const EntrySnapshot& expected) {
  EXPECT_EQ(actual.BoardKey(), expected.BoardKey());
  EXPECT_EQ(actual.GetHand(), expected.GetHand());
  EXPECT_EQ(actual.MinDepth(), expected.MinDepth());
  EXPECT_EQ(actual.SearchedLen(), expected.SearchedLen());
  EXPECT_EQ(actual.PvMove16(), expected.PvMove16());
  EXPECT_EQ(actual.Pn(), expected.Pn());
  EXPECT_EQ(actual.Dn(), expected.Dn());
  EXPECT_EQ(actual.Unused(), expected.Unused());
  EXPECT_EQ(actual.IsPossibleRepetition(), expected.IsPossibleRepetition());
  EXPECT_EQ(actual.StoredProtectionGeneration(), expected.StoredProtectionGeneration());
  EXPECT_EQ(actual.IsProven(), expected.IsProven());
  EXPECT_EQ(actual.IsDisproven(), expected.IsDisproven());
}

/// 読み取りの途中で、同じ hand・最小深さのまま別局面 B を `count` 回の排他区間で書き込む。
/// `count == 2048` では version が一周し、読み取り開始時の control word と一致する。
void InterruptWithOtherKey(Entry& entry, unsigned count) {
  for (unsigned i = 0; i < count; ++i) {
    const std::lock_guard lock{entry};
    entry.Init(kBoardKeyB, kHandA, 11);
    entry.UpdateUnknown(11, 101 + i, 103, MateLen{7});
  }
}

void InitEntryA(Entry& entry) {
  const std::lock_guard lock{entry};
  entry.Init(kBoardKeyA, kHandA, 11);
  entry.UpdateUnknown(11, 7, 9, MateLen{3});
}

}  // namespace

TEST(EntryConcurrencyTest, ReadersObserveOnlyCompletePublishedSnapshots) {
  Entry entry;
  {
    const std::lock_guard lock{entry};
    PublishA(entry);
  }

  std::atomic<bool> start{false};
  std::atomic<bool> done{false};
  std::atomic<std::size_t> ready{0};
  std::atomic<std::size_t> null_observations{0};
  std::atomic<std::size_t> invalid_snapshots{0};
  std::atomic<std::size_t> observations{0};
  std::vector<std::thread> readers;
  for (std::size_t i = 0; i < 8; ++i) {
    readers.emplace_back([&] {
      ready.fetch_add(1, std::memory_order_release);
      while (!start.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      while (!done.load(std::memory_order_acquire)) {
        const auto snapshot = entry.LoadSnapshot();
        if (snapshot.IsNull()) {
          null_observations.fetch_add(1, std::memory_order_release);
          continue;
        }
        if (!IsPublishedA(snapshot) && !IsPublishedB(snapshot)) {
          invalid_snapshots.fetch_add(1, std::memory_order_relaxed);
        }
        observations.fetch_add(1, std::memory_order_release);
      }
    });
  }

  while (ready.load(std::memory_order_acquire) != readers.size()) {
    std::this_thread::yield();
  }
  start.store(true, std::memory_order_release);

  // writer が先に終了して読取検査を省略しないよう、初回の各観測を有限時間で待つ。
  const auto wait_for_observation = [](const std::atomic<std::size_t>& count) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
    while (count.load(std::memory_order_acquire) == 0) {
      if (std::chrono::steady_clock::now() >= deadline) {
        return false;
      }
      std::this_thread::yield();
    }
    return true;
  };
  bool observation_timed_out = false;
  // 12-bit version が1回の reader attempt 中に一周しない範囲で競合させる。
  for (std::size_t i = 0; i < 2000; ++i) {
    {
      const std::lock_guard lock{entry};
      switch (i % 3) {
        case 0:
          entry.SetNull();
          break;
        case 1:
          PublishA(entry);
          break;
        case 2:
          PublishB(entry);
          break;
      }
    }
    // lock を解放してから待つ。以降の競合更新と全snapshotの内容検査は維持する。
    if ((i == 0 && !wait_for_observation(null_observations)) || (i == 1 && !wait_for_observation(observations))) {
      observation_timed_out = true;
      break;
    }
  }
  done.store(true, std::memory_order_release);
  for (auto& reader : readers) {
    reader.join();
  }

  EXPECT_FALSE(observation_timed_out) << "Initial snapshot observation timed out";
  EXPECT_GT(null_observations.load(std::memory_order_relaxed), 0);
  EXPECT_GT(observations.load(std::memory_order_relaxed), 0);
  EXPECT_EQ(invalid_snapshots.load(std::memory_order_relaxed), 0);
}

TEST(EntryConcurrencyTest, HeaderReadersObserveOnlyCompletePublishedHeaders) {
  Entry entry;
  {
    const std::lock_guard lock{entry};
    PublishA(entry);
  }

  std::atomic<bool> start{false};
  std::atomic<bool> done{false};
  std::atomic<std::size_t> ready{0};
  std::atomic<std::size_t> invalid_headers{0};
  std::atomic<std::size_t> observations{0};
  std::vector<std::thread> readers;
  for (std::size_t i = 0; i < 8; ++i) {
    readers.emplace_back([&] {
      ready.fetch_add(1, std::memory_order_release);
      while (!start.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      while (!done.load(std::memory_order_acquire)) {
        const auto header = entry.LoadHeader();
        observations.fetch_add(1, std::memory_order_release);
        if (!header.IsFor(kBoardKeyA, kHandA) && !header.IsFor(kBoardKeyB, kHandB)) {
          invalid_headers.fetch_add(1, std::memory_order_relaxed);
        }
      }
    });
  }

  while (ready.load(std::memory_order_acquire) != readers.size()) {
    std::this_thread::yield();
  }
  start.store(true, std::memory_order_release);

  // writer が reader の起動前に終わって観測0件にならないよう、reader が観測を始めてから publish する。
  const auto wait_for_observation = [&](std::size_t min_count) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
    while (observations.load(std::memory_order_acquire) < min_count) {
      if (std::chrono::steady_clock::now() >= deadline) {
        return false;
      }
      std::this_thread::yield();
    }
    return true;
  };
  bool observation_timed_out = !wait_for_observation(1);
  for (std::size_t i = 0; i < 2000 && !observation_timed_out; ++i) {
    const std::lock_guard lock{entry};
    if (i % 2 == 0) {
      PublishA(entry);
    } else {
      PublishB(entry);
    }
  }
  done.store(true, std::memory_order_release);
  for (auto& reader : readers) {
    reader.join();
  }

  EXPECT_FALSE(observation_timed_out) << "Initial header observation timed out";
  EXPECT_GT(observations.load(std::memory_order_relaxed), 0);
  EXPECT_EQ(invalid_headers.load(std::memory_order_relaxed), 0);
}

TEST(EntryConcurrencyTest, ProbeSnapshotReportsNullMismatchAndHit) {
  Entry entry;
  Entry expected_entry;
  {
    const std::lock_guard lock{expected_entry};
    PublishB(expected_entry);
  }
  const auto expected = expected_entry.LoadSnapshot();
  auto snapshot = expected;

  EXPECT_EQ(entry.ProbeSnapshot(kBoardKeyA, snapshot), Entry::ProbeResult::kNull);
  ExpectSamePayload(snapshot, expected);

  {
    const std::lock_guard lock{entry};
    PublishA(entry);
  }
  EXPECT_EQ(entry.ProbeSnapshot(kBoardKeyB, snapshot), Entry::ProbeResult::kKeyMismatch);
  ExpectSamePayload(snapshot, expected);

  EXPECT_EQ(entry.ProbeSnapshot(kBoardKeyA, snapshot), Entry::ProbeResult::kHit);
  EXPECT_TRUE(IsPublishedA(snapshot));
}

TEST(EntryConcurrencyTest, ProbeReadersObserveOnlyCompleteHitSnapshots) {
  Entry entry;
  {
    const std::lock_guard lock{entry};
    PublishA(entry);
  }

  std::atomic<bool> start{false};
  std::atomic<bool> done{false};
  std::atomic<std::size_t> ready{0};
  std::atomic<std::size_t> null_observations{0};
  std::atomic<std::size_t> mismatch_observations{0};
  std::atomic<std::size_t> hit_observations{0};
  std::atomic<std::size_t> invalid_snapshots{0};
  std::vector<std::thread> readers;
  for (std::size_t i = 0; i < 8; ++i) {
    readers.emplace_back([&] {
      ready.fetch_add(1, std::memory_order_release);
      while (!start.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      while (!done.load(std::memory_order_acquire)) {
        EntrySnapshot snapshot;
        switch (entry.ProbeSnapshot(kBoardKeyA, snapshot)) {
          case Entry::ProbeResult::kNull:
            null_observations.fetch_add(1, std::memory_order_relaxed);
            break;
          case Entry::ProbeResult::kKeyMismatch:
            mismatch_observations.fetch_add(1, std::memory_order_relaxed);
            break;
          case Entry::ProbeResult::kHit:
            hit_observations.fetch_add(1, std::memory_order_relaxed);
            if (!IsPublishedA(snapshot)) {
              invalid_snapshots.fetch_add(1, std::memory_order_relaxed);
            }
            break;
        }
      }
    });
  }

  while (ready.load(std::memory_order_acquire) != readers.size()) {
    std::this_thread::yield();
  }
  start.store(true, std::memory_order_release);
  // 12-bit version が1回の reader attempt 中に一周しない範囲で競合させる。
  for (std::size_t i = 0; i < 2000; ++i) {
    {
      const std::lock_guard lock{entry};
      switch (i % 3) {
        case 0:
          entry.SetNull();
          break;
        case 1:
          PublishA(entry);
          break;
        case 2:
          PublishB(entry);
          break;
      }
    }
    if (i == 0) {
      while (null_observations.load(std::memory_order_acquire) == 0) {
        std::this_thread::yield();
      }
    } else if (i == 1) {
      while (hit_observations.load(std::memory_order_acquire) == 0) {
        std::this_thread::yield();
      }
    } else if (i == 2) {
      while (mismatch_observations.load(std::memory_order_acquire) == 0) {
        std::this_thread::yield();
      }
    }
  }
  done.store(true, std::memory_order_release);
  for (auto& reader : readers) {
    reader.join();
  }

  EXPECT_GT(null_observations.load(std::memory_order_relaxed), 0);
  EXPECT_GT(mismatch_observations.load(std::memory_order_relaxed), 0);
  EXPECT_GT(hit_observations.load(std::memory_order_relaxed), 0);
  EXPECT_EQ(invalid_snapshots.load(std::memory_order_relaxed), 0);
}

TEST(EntryConcurrencyTest, LoadSnapshotRejectsMixAcrossVersionWrap) {
  for (const unsigned count : {2047U, 2048U, 2049U}) {
    Entry entry;
    InitEntryA(entry);
    bool interrupted = false;
    const auto snapshot = entry.LoadSnapshotWithHook([&] {
      if (!interrupted) {
        interrupted = true;
        InterruptWithOtherKey(entry, count);
      }
    });
    EXPECT_TRUE(interrupted);
    EXPECT_EQ(snapshot.BoardKey(), kBoardKeyB) << count;
    EXPECT_EQ(snapshot.Pn(), 101 + count - 1) << count;
    EXPECT_EQ(snapshot.Dn(), 103) << count;
  }
}

TEST(EntryConcurrencyTest, ProbeSnapshotRejectsFalseHitAcrossVersionWrap) {
  for (const unsigned count : {2047U, 2048U, 2049U}) {
    Entry entry;
    InitEntryA(entry);
    bool interrupted = false;
    EntrySnapshot snapshot;
    const auto result = entry.ProbeSnapshotWithHook(kBoardKeyA, snapshot, [&] {
      if (!interrupted) {
        interrupted = true;
        InterruptWithOtherKey(entry, count);
      }
    });
    EXPECT_TRUE(interrupted);
    EXPECT_EQ(result, Entry::ProbeResult::kKeyMismatch) << count;
  }
}

TEST(EntryConcurrencyTest, LoadHeaderStaysConsistentAcrossVersionWrap) {
  for (const unsigned count : {2047U, 2048U, 2049U}) {
    Entry entry;
    InitEntryA(entry);
    bool interrupted = false;
    const auto header = entry.LoadHeaderWithHook([&] {
      if (!interrupted) {
        interrupted = true;
        InterruptWithOtherKey(entry, count);
      }
    });
    EXPECT_TRUE(interrupted);
    EXPECT_EQ(header.hand, kHandA) << count;
    EXPECT_EQ(header.board_key, kBoardKeyB) << count;
  }
}

TEST(EntryConcurrencyTest, WriterContinuesAfterVersionWrap) {
  Entry entry;
  for (std::size_t i = 0; i < 3000; ++i) {
    const std::lock_guard lock{entry};
    entry.Init(kBoardKeyA + i, kHandA, static_cast<Depth>(i % (kMaxDepthFromRoot + 1)));
  }

  const auto snapshot = entry.LoadSnapshot();
  EXPECT_EQ(snapshot.BoardKey(), kBoardKeyA + 2999);
  EXPECT_EQ(snapshot.GetHand(), kHandA);
  EXPECT_EQ(snapshot.MinDepth(), 2999 % (kMaxDepthFromRoot + 1));
}

TEST(EntryConcurrencyTest, PackedPayloadRoundTripsBoundaryValues) {
  constexpr Key kBoundaryKey = std::numeric_limits<Key>::max();
  constexpr Hand kBoundaryHand = static_cast<Hand>(HAND_BIT_MASK);
  constexpr PnDn kBoundaryPnDn = std::numeric_limits<PnDn>::max();
  constexpr auto kBoundaryMove = static_cast<Move>(std::numeric_limits<std::uint16_t>::max());

  Entry depth_max_entry;
  {
    const std::lock_guard lock{depth_max_entry};
    depth_max_entry.Init(kBoundaryKey, kBoundaryHand, kMaxDepthFromRoot);
    depth_max_entry.UpdateUnknown(kMaxDepthFromRoot, kBoundaryPnDn, kBoundaryPnDn, MateLen::MaxLen());
    depth_max_entry.SetProtectionGeneration(true, kMaxProtectionGeneration);
  }

  const auto depth_max_snapshot = depth_max_entry.LoadSnapshot();
  EXPECT_EQ(depth_max_snapshot.GetHand(), kBoundaryHand);
  EXPECT_EQ(depth_max_snapshot.StoredProtectionGeneration(), kMaxProtectionGeneration);
  EXPECT_EQ(depth_max_snapshot.BoardKey(), kBoundaryKey);
  EXPECT_EQ(depth_max_snapshot.SearchedLen(), MateLen::MaxLen());
  EXPECT_EQ(depth_max_snapshot.Pn(), kBoundaryPnDn);
  EXPECT_EQ(depth_max_snapshot.Dn(), kBoundaryPnDn);
  EXPECT_EQ(depth_max_snapshot.MinDepth(), kMaxDepthFromRoot);

  Entry data_entry;
  {
    const std::lock_guard lock{data_entry};
    data_entry.Init(kBoundaryKey - 1, kBoundaryHand, kMaxDepthFromRoot);
    data_entry.SetPossibleRepetition();
    data_entry.UpdateProven(MateLen::Minus1(), PieceCount{63}, kBoundaryMove, true, kMaxProtectionGeneration);
  }

  const auto data_snapshot = data_entry.LoadSnapshot();
  EXPECT_EQ(data_snapshot.SearchedLen(), MateLen::Minus1());
  EXPECT_EQ(data_snapshot.PvMove16(), Move16{std::numeric_limits<std::uint16_t>::max()});
  EXPECT_EQ(data_snapshot.Pn(), 0);
  EXPECT_EQ(data_snapshot.Dn(), kInfinitePnDn);
  EXPECT_EQ(data_snapshot.Unused(), PieceCount{63});
  EXPECT_TRUE(data_snapshot.IsPossibleRepetition());
  EXPECT_EQ(data_snapshot.MinDepth(), kMaxDepthFromRoot);
}

TEST(EntryConcurrencyTest, StaleSnapshotDoesNotLowerReinitializedEntryMinDepth) {
  Entry entry;
  {
    const std::lock_guard lock{entry};
    entry.Init(kBoardKeyA, kHandA, 300);
    entry.UpdateUnknown(300, 2, 3);
  }

  auto stale_snapshot = entry.LoadSnapshot();
  PnDn pn = 1;
  PnDn dn = 1;
  bool has_old_child = false;
  ASSERT_TRUE(stale_snapshot.LookUp(kHandA, 100, pn, dn, has_old_child));

  {
    const std::lock_guard lock{entry};
    entry.Init(kBoardKeyB, kHandB, 250);
    entry.UpdateUnknown(250, 5, 7);
  }
  entry.TryUpdateMinDepth(stale_snapshot);

  const auto snapshot = entry.LoadSnapshot();
  EXPECT_EQ(snapshot.BoardKey(), kBoardKeyB);
  EXPECT_EQ(snapshot.MinDepth(), 250);
}

TEST(EntryConcurrencyTest, CurrentSnapshotLowersMinDepth) {
  Entry entry;
  {
    const std::lock_guard lock{entry};
    entry.Init(kBoardKeyA, kHandA, 300);
    entry.UpdateUnknown(300, 2, 3);
  }

  auto snapshot = entry.LoadSnapshot();
  PnDn pn = 1;
  PnDn dn = 1;
  bool has_old_child = false;
  ASSERT_TRUE(snapshot.LookUp(kHandA, 100, pn, dn, has_old_child));
  entry.TryUpdateMinDepth(snapshot);

  EXPECT_EQ(entry.LoadSnapshot().MinDepth(), 100);
}

TEST(EntryConcurrencyTest, CopyPreservesPublishedPayload) {
  Entry source;
  {
    const std::lock_guard lock{source};
    PublishB(source);
  }

  Entry copy_constructed{source};
  Entry copy_assigned;
  copy_assigned = source;

  const auto expected = source.LoadSnapshot();
  const auto constructed_snapshot = copy_constructed.LoadSnapshot();
  const auto assigned_snapshot = copy_assigned.LoadSnapshot();
  EXPECT_TRUE(IsPublishedB(expected));
  ExpectSamePayload(constructed_snapshot, expected);
  ExpectSamePayload(assigned_snapshot, expected);
}

TEST(EntryConcurrencyTest, CopyOperationsDoNotCopyVersion) {
  Entry source;
  {
    const std::lock_guard lock{source};
    source.Init(kBoardKeyA, kHandA, 300);
    source.UpdateUnknown(300, 2, 3);
  }

  auto source_snapshot = source.LoadSnapshot();
  Entry copy_constructed{source};
  Entry copy_assigned;
  copy_assigned = source;

  PnDn pn = 1;
  PnDn dn = 1;
  bool has_old_child = false;
  ASSERT_TRUE(source_snapshot.LookUp(kHandA, 100, pn, dn, has_old_child));

  copy_constructed.TryUpdateMinDepth(source_snapshot);
  copy_assigned.TryUpdateMinDepth(source_snapshot);
  EXPECT_EQ(copy_constructed.LoadSnapshot().MinDepth(), 300);
  EXPECT_EQ(copy_assigned.LoadSnapshot().MinDepth(), 300);

  source.TryUpdateMinDepth(source_snapshot);
  EXPECT_EQ(source.LoadSnapshot().MinDepth(), 100);
}
}  // namespace komori::tt
