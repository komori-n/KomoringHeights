#include "komori/search/engine/pv_fixture.hpp"

#include <atomic>
#include <cstdio>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>

#include <gtest/gtest.h>
#include <usi.h>

#include "komori/diagnostic/fixture_history.hpp"
#include "komori/search/params/evaluation_parameters.hpp"
#include "komori/tt/accessor.hpp"

namespace komori::diagnostic {
TEST(FixtureHistoryTest, ReconstructsAndChecksActualHistory) {
  const std::string sfen = "k8/9/3+R5/9/9/9/8+B/9/9 b Rb4g4s4n4l18p 1";
  Position actual;
  StateInfo states[3];
  std::atomic_uint64_t nodes{0};
  actual.set(sfen, &states[0], nullptr);
  actual.set_nodes(&nodes);
  std::vector<Move> moves;
  for (const auto& text : {"6c9c", "9a8a"}) {
    const auto move = USI::to_move(actual, text);
    ASSERT_NE(move, MOVE_NONE);
    moves.push_back(move);
    actual.do_move(move, states[moves.size()]);
  }
  FixtureHistory history;
  ASSERT_TRUE(history.Reconstruct(sfen, moves));
  EXPECT_TRUE(history.Matches(actual));
  ++states[1].continuousCheck[BLACK];
  EXPECT_FALSE(history.Matches(actual));
  --states[1].continuousCheck[BLACK];
  EXPECT_TRUE(history.Matches(actual));
  Position same_root_without_history;
  StateInfo root_state;
  same_root_without_history.set(actual.sfen(actual.game_ply()), &root_state, nullptr);
  EXPECT_FALSE(history.Matches(same_root_without_history));
}
TEST(FixtureHistoryTest, RejectsPvCrossingRootIntoFourfoldAndRestoresNode) {
  const std::string sfen = "4k4/9/9/9/9/9/9/9/4K4 b - 1";
  const std::vector<std::string> text = {"5i6i", "5a6a", "6i5i", "6a5a", "5i6i", "5a6a",
                                         "6i5i", "6a5a", "5i6i", "5a6a", "6i5i"};
  Position actual;
  StateInfo states[12];
  std::atomic_uint64_t nodes{0};
  actual.set(sfen, &states[0], nullptr);
  actual.set_nodes(&nodes);
  std::vector<Move> moves;
  for (const auto& item : text) {
    const auto move = USI::to_move(actual, item);
    ASSERT_NE(move, MOVE_NONE);
    moves.push_back(move);
    actual.do_move(move, states[moves.size()]);
  }
  FixtureHistory history;
  ASSERT_TRUE(history.Reconstruct(sfen, moves));
  auto node = std::make_unique<Node>(history.PositionRef(), NodeType::kOrNode);
  const auto old_sfen = node->Pos().sfen(node->Pos().game_ply());
  const auto* old_state = node->Pos().state();
  MovesFromRoot suffix;
  EXPECT_TRUE(HistorySafePv(*node, suffix));
  const auto last = USI::to_move(history.PositionRef(), "6a5a");
  ASSERT_NE(last, MOVE_NONE);
  suffix.Push(last);
  EXPECT_FALSE(HistorySafePv(*node, suffix));
  EXPECT_EQ(node->Pos().state(), old_state);
  EXPECT_EQ(node->Pos().sfen(node->Pos().game_ply()), old_sfen);
  moves.push_back(last);
  EXPECT_FALSE(history.Reconstruct(sfen, moves));
}

TEST(FixtureHistoryTest, RejectsInvalidAndOverlongHistory) {
  const std::string sfen = "k8/9/3+R5/9/9/9/8+B/9/9 b Rb4g4s4n4l18p 1";
  FixtureHistory history;
  EXPECT_FALSE(history.Reconstruct(sfen, {MOVE_NONE}));
  EXPECT_FALSE(history.Reconstruct(sfen, {MOVE_NULL}));
  EXPECT_FALSE(history.Reconstruct(sfen, std::vector<Move>(FixtureHistory::kMaxMoves + 1, MOVE_NONE)));
}
TEST(PvFixtureIoTest, PreservesStateWhenWriterFails) {
  std::ostringstream output;
  FixtureIo io{&output, nullptr, 0};
  unsigned value = 123;
  PvFixture::Field(io, value, 4);
  EXPECT_FALSE(io.Good());
  EXPECT_EQ(value, 123U);
}
TEST(PvFixtureIoTest, RejectsTruncatedIntegersAndOversizedStrings) {
  std::istringstream input{std::string(1, '\0')};
  FixtureIo io{nullptr, &input};
  io.Integer(0, 4);
  EXPECT_FALSE(io.Good());
  std::istringstream huge{std::string(4, '\xff')};
  FixtureIo strings{nullptr, &huge};
  EXPECT_TRUE(strings.String({}).empty());
  EXPECT_FALSE(strings.Good());
}
TEST(PvFixtureIoTest, DistinguishesTextAndBinaryPayload) {
  std::ostringstream output;
  FixtureIo writer{&output};
  writer.String(std::string{"a\0b", 3}, 4, false);
  ASSERT_TRUE(writer.Good());
  std::istringstream input{output.str()};
  FixtureIo reader{nullptr, &input};
  EXPECT_EQ(reader.String({}, 4, false), (std::string{"a\0b", 3}));
  EXPECT_EQ(reader.Hash(), writer.Hash());
  EXPECT_TRUE(reader.Good());
  std::istringstream text_input{output.str()};
  FixtureIo text{nullptr, &text_input};
  text.String({}, 4);
  EXPECT_FALSE(text.Good());
}
TEST(PvFixtureIoTest, RejectsInvalidBoolean) {
  std::istringstream input{std::string(1, '\2')};
  FixtureIo io{nullptr, &input};
  io.Boolean(false);
  EXPECT_FALSE(io.Good());
}
namespace {
/// 長時間探索で現れた証明済みentryに相当する状態を置く。手数は子の手数+1で伸び、MateLen::Infinite()を超える。
constexpr Key kLongProvenKey = 0x4e11e53800017b36ULL;
tt::Context LongProvenContext(tt::TranspositionTable& table) {
  return tt::Context{kLongProvenKey,
                     0x334334,
                     HAND_ZERO,
                     1492,
                     nullptr,
                     tt::kInitialProtectionGeneration,
                     table.GetRegularTable().Candidates()};
}
void StoreLongProven(tt::TranspositionTable& table, MateLen len) {
  tt::AccessStrategy::Store(LongProvenContext(table), tt::SearchResult::MakeProven(HAND_ZERO, len, 0),
                            [](Key, Depth) {});
}
}  // namespace
TEST(PvFixtureIoTest, TableRoundTripsProvenLengthBeyondMateLenMax) {
  const MateLen len{kMaxDepthFromRoot + 28};
  ASSERT_GT(len, MateLen::Infinite());
  tt::TranspositionTable table;
  table.Resize(1);
  StoreLongProven(table, len);
  std::ostringstream output;
  FixtureIo writer{&output, nullptr, PvFixture::kExtendedMaxBytes};
  PvFixture::Table(writer, table);
  ASSERT_TRUE(writer.Good()) << writer.Failure();

  tt::TranspositionTable restored;
  restored.Resize(1);
  std::istringstream input{output.str()};
  FixtureIo reader{nullptr, &input, PvFixture::kExtendedMaxBytes};
  PvFixture::Table(reader, restored);
  ASSERT_TRUE(reader.Good()) << reader.Failure();
  EXPECT_EQ(reader.Size(), output.str().size());
  const auto digest = PvFixture::TableDigest(table, PvFixture::kExtendedMaxBytes);
  ASSERT_NE(digest, 0U);
  EXPECT_EQ(PvFixture::TableDigest(restored, PvFixture::kExtendedMaxBytes), digest);

  // 復元したTTから同じ手数の証明として読めること。
  const auto context = LongProvenContext(restored);
  const auto retrieved = tt::AccessStrategy::Retrieve<LookupMode::kRelaxed>(
      context, [](Key) { return std::optional<Depth>{}; }, [] { return std::pair<PnDn, PnDn>{1, 1}; });
  ASSERT_EQ(retrieved.result.Pn(), 0U);
  EXPECT_EQ(retrieved.result.GetProvenData().len, len);
}
TEST(PvFixtureIoTest, TableRoundTripsRepetitionEntryAtDepthLimit) {
  constexpr Key kPathKey = 0x2f3a5c7e91b4d608ULL;
  tt::TranspositionTable table;
  table.Resize(1);
  table.GetRepetitionTable().Insert(kPathKey, kRepetitionStartDepthLimit);
  ASSERT_EQ(table.GetRepetitionTable().Contains(kPathKey), std::optional<Depth>{kRepetitionStartDepthLimit});
  std::ostringstream output;
  FixtureIo writer{&output, nullptr, PvFixture::kExtendedMaxBytes};
  PvFixture::Table(writer, table);
  ASSERT_TRUE(writer.Good()) << writer.Failure();

  tt::TranspositionTable restored;
  restored.Resize(1);
  std::istringstream input{output.str()};
  FixtureIo reader{nullptr, &input, PvFixture::kExtendedMaxBytes};
  PvFixture::Table(reader, restored);
  ASSERT_TRUE(reader.Good()) << reader.Failure();
  EXPECT_EQ(restored.GetRepetitionTable().Contains(kPathKey), std::optional<Depth>{kRepetitionStartDepthLimit});
  EXPECT_EQ(PvFixture::TableDigest(restored, PvFixture::kExtendedMaxBytes),
            PvFixture::TableDigest(table, PvFixture::kExtendedMaxBytes));
}
namespace {
/// 通常TT と千日手表を 75%/25% に分けていた版の、USI_Hash 1 での件数。
constexpr std::size_t kOldRegularCapacity = 24576;
constexpr std::size_t kOldRepetitionCapacity = 16384;
constexpr std::size_t kOldPathKeys = 2500;
Key OldPathKey(std::size_t i) {
  return static_cast<Key>((i + 1) * 0x9e37'79b9'7f4a'7c15ULL);
}
/// 旧版の配分と置き場所の規則で埋めた表にする。
void FillTableOfOldSplit(tt::TranspositionTable& table) {
  table.Resize(1);
  EXPECT_TRUE(table.ResizeToRestore(kOldRegularCapacity, kOldRepetitionCapacity));
  StoreLongProven(table, MateLen{9});
  std::vector<tt::RepetitionTable::TableEntry> entries(kOldRepetitionCapacity);
  constexpr std::size_t kPerGeneration = kOldRepetitionCapacity / 20;
  for (std::size_t i = 0; i < kOldPathKeys; ++i) {
    std::size_t slot = ((OldPathKey(i) & 0xffff'ffffULL) * kOldRepetitionCapacity) >> 32;
    while (entries[slot].key != Key{0}) {
      slot = (slot + 1) % kOldRepetitionCapacity;
    }
    entries[slot] = {OldPathKey(i), static_cast<Depth>(i % 1000),
                     static_cast<tt::RepetitionTable::Generation>(i / kPerGeneration), 1};
  }
  auto& repetition = table.GetRepetitionTable();
  repetition.WriteEntries(0, entries.data(), entries.size());
  repetition.Restore({1, kOldPathKeys / kPerGeneration, kOldPathKeys,
                      (kOldPathKeys / kPerGeneration + 1) * kPerGeneration, kPerGeneration});
}
std::string SaveTableOfOldSplit() {
  tt::TranspositionTable table;
  FillTableOfOldSplit(table);
  std::ostringstream output;
  FixtureIo writer{&output, nullptr, PvFixture::kExtendedMaxBytes};
  PvFixture::Table(writer, table);
  EXPECT_TRUE(writer.Good()) << writer.Failure();
  return output.str();
}
void WriteTerminalFile(const std::string& path, const std::string& payload) {
  std::ostringstream discarded;
  FixtureIo checksum{&discarded};
  for (const char ch : payload) {
    checksum.Integer(static_cast<unsigned char>(ch), 1);
  }
  std::ofstream output{path, std::ios::binary};
  FixtureIo header{&output};
  header.Integer(0x3156525053484bULL);
  header.Integer(PvFixture::kTerminalVersion, 4);
  header.Integer(payload.size());
  header.Integer(checksum.Hash());
  output << payload;
  ASSERT_TRUE(output.good());
}
}  // namespace
// 保存時の配分のまま読んで照合し、その後で今の配分へ入れ直す。
TEST(PvFixtureIoTest, TableOfOldSplitIsVerifiedAndMovedToNewSplit) {
  auto payload = SaveTableOfOldSplit();
  // 廃止した GC の時期の欄（epoch と世代の 4 byte、挿入数と更新時期の 16 byte の後）には、旧版の値が入っている。
  constexpr std::size_t kNextGcOffset = 17 + 31 * kOldRegularCapacity + 4 + 16;
  ASSERT_GT(payload.size(), kNextGcOffset + 2);
  payload[kNextGcOffset] = 6;
  // 廃止した探索量の欄（各 entry の 4 byte 目から）も同じ。
  for (std::size_t i = 0; i < kOldRegularCapacity; ++i) {
    payload[17 + 31 * i + 4] = 5;
  }

  tt::TranspositionTable restored;
  restored.Resize(1);
  const auto regular_capacity = restored.GetRegularTable().Capacity();
  const auto repetition_capacity = restored.GetRepetitionTable().Capacity();
  ASSERT_NE(regular_capacity, kOldRegularCapacity);
  std::istringstream input{payload};
  FixtureIo reader{nullptr, &input, PvFixture::kExtendedMaxBytes};
  PvFixture::Table(reader, restored);
  ASSERT_TRUE(reader.Good()) << reader.Failure();
  EXPECT_EQ(reader.Size(), payload.size());
  tt::TranspositionTable saved;
  FillTableOfOldSplit(saved);
  EXPECT_EQ(PvFixture::TableDigest(restored, PvFixture::kExtendedMaxBytes),
            PvFixture::TableDigest(saved, PvFixture::kExtendedMaxBytes));

  restored.AdoptRestoredEntries();
  EXPECT_EQ(restored.GetRegularTable().Capacity(), regular_capacity);
  EXPECT_EQ(restored.GetRepetitionTable().Capacity(), repetition_capacity);
  for (std::size_t i = 0; i < kOldPathKeys; ++i) {
    ASSERT_EQ(restored.GetRepetitionTable().Contains(OldPathKey(i)), static_cast<Depth>(i % 1000)) << i;
  }
  const auto retrieved = tt::AccessStrategy::Retrieve<LookupMode::kRelaxed>(
      LongProvenContext(restored), [](Key) { return std::optional<Depth>{}; },
      [] { return std::pair<PnDn, PnDn>{1, 1}; });
  EXPECT_EQ(retrieved.result.Pn(), 0U);
}
// 読み終えたときも途中で失敗したときも、表は今の配分の大きさへ戻る。
TEST(PvFixtureIoTest, LoadTerminalOfOldSplitLeavesTableInNewSplit) {
  std::string payload;
  {
    tt::TranspositionTable table;
    FillTableOfOldSplit(table);
    PvFixture::TerminalInfo info;
    info.ending = "timeout";
    info.hash_mb = 1;
    std::ostringstream output;
    FixtureIo writer{&output, nullptr, PvFixture::kExtendedMaxBytes};
    PvFixture::Terminal(writer, info, table, std::string(64, 'a'));
    ASSERT_TRUE(writer.Good()) << writer.Failure();
    payload = output.str();
  }
  tt::TranspositionTable product;
  product.Resize(1);
  const std::string path = testing::TempDir() + "kh_pv_fixture_old_split";
  for (const bool valid : {true, false}) {
    WriteTerminalFile(path, valid ? payload : payload + '\0');
    tt::TranspositionTable restored;
    restored.Resize(1);
    PvFixture::TerminalInfo info;
    std::string error;
    EXPECT_EQ(PvFixture::LoadTerminal(path, restored, &info, &error), valid) << error;
    EXPECT_EQ(error.find("trailing bytes after payload") != std::string::npos, !valid) << error;
    EXPECT_EQ(restored.GetRegularTable().Capacity(), product.GetRegularTable().Capacity());
    EXPECT_EQ(restored.GetRepetitionTable().Capacity(), product.GetRepetitionTable().Capacity());
    EXPECT_EQ(restored.GetRepetitionTable().Contains(OldPathKey(0)), valid ? std::optional<Depth>{0} : std::nullopt);
  }
  std::remove(path.c_str());
}
// あふれフラグのファイルは、バケットの数と長さが合うものだけを受け付ける。
TEST(PvFixtureIoTest, SpillFlagsFileMustMatchTableSize) {
  tt::TranspositionTable table;
  table.Resize(1);
  auto& regular = table.GetRegularTable();
  const std::size_t bytes = 4 + regular.Capacity() / tt::kBucketWays * 2;
  const std::string path = testing::TempDir() + "kh_pv_fixture_spill_flags";
  for (const std::size_t size : {bytes - 1, bytes, bytes + 1}) {
    std::ofstream{path, std::ios::binary} << std::string(size, '\1');
    std::string error;
    EXPECT_EQ(PvFixture::RestoreSpillState(path, regular, &error), size == bytes) << size;
    EXPECT_EQ(error.empty(), size == bytes) << error;
  }
  std::remove(path.c_str());
  std::string error;
  EXPECT_FALSE(PvFixture::RestoreSpillState(path, regular, &error));
}
TEST(PvFixtureIoTest, TableRejectsOtherHashSizeWithoutResizing) {
  const auto payload = SaveTableOfOldSplit();
  tt::TranspositionTable restored;
  restored.Resize(2);
  const auto regular_capacity = restored.GetRegularTable().Capacity();
  std::istringstream input{payload};
  FixtureIo reader{nullptr, &input, PvFixture::kExtendedMaxBytes};
  PvFixture::Table(reader, restored);
  EXPECT_FALSE(reader.Good());
  EXPECT_NE(reader.Failure().find("table size must match USI_Hash"), std::string::npos) << reader.Failure();
  EXPECT_EQ(restored.GetRegularTable().Capacity(), regular_capacity);

  // 壊れた件数は、掛け算があふれる値でも拒否する。
  for (const std::uint64_t entries : {std::uint64_t{1} << 59, std::uint64_t{1} << 60, ~std::uint64_t{0}}) {
    EXPECT_FALSE(restored.ResizeToRestore(entries, kOldRepetitionCapacity));
    EXPECT_FALSE(restored.ResizeToRestore(kOldRegularCapacity, entries));
  }
  EXPECT_EQ(restored.GetRegularTable().Capacity(), regular_capacity);
}
TEST(PvFixtureIoTest, TableRejectionNamesEntryIndexAndFields) {
  tt::TranspositionTable table;
  table.Resize(1);
  std::ostringstream output;
  FixtureIo writer{&output, nullptr, PvFixture::kExtendedMaxBytes};
  PvFixture::Table(writer, table);
  ASSERT_TRUE(writer.Good()) << writer.Failure();
  // header(8+8+1byte)の後、31byteのentryが並ぶ。entry 3のmin_depth(entry内28byte目)を範囲外にする。
  constexpr std::size_t kIndex = 3;
  constexpr std::size_t kMinDepthOffset = 17 + 31 * kIndex + 28;
  auto payload = output.str();
  ASSERT_GT(payload.size(), kMinDepthOffset + 1);
  const std::uint16_t bad_depth = kMaxDepthFromRoot + 1;
  payload[kMinDepthOffset] = static_cast<char>(bad_depth & 0xff);
  payload[kMinDepthOffset + 1] = static_cast<char>(bad_depth >> 8);

  tt::TranspositionTable restored;
  restored.Resize(1);
  std::istringstream input{payload};
  FixtureIo reader{nullptr, &input, PvFixture::kExtendedMaxBytes};
  PvFixture::Table(reader, restored);
  ASSERT_FALSE(reader.Good());
  const auto& failure = reader.Failure();
  EXPECT_NE(failure.find("regular entry"), std::string::npos) << failure;
  EXPECT_NE(failure.find("index=3 "), std::string::npos) << failure;
  EXPECT_NE(failure.find("min_depth=" + std::to_string(bad_depth)), std::string::npos) << failure;
  EXPECT_NE(failure.find("at byte " + std::to_string(17 + 31 * (kIndex + 1))), std::string::npos) << failure;
}
TEST(PvFixtureIoTest, LowLevelFailuresDescribeCause) {
  std::istringstream input{std::string(1, '\0')};
  FixtureIo truncated{nullptr, &input};
  truncated.Integer(0, 4);
  EXPECT_NE(truncated.Failure().find("unexpected end of input at byte 0"), std::string::npos) << truncated.Failure();
  std::ostringstream output;
  FixtureIo limited{&output, nullptr, 2};
  limited.Integer(0, 4);
  EXPECT_NE(limited.Failure().find("payload limit (width=4 limit=2) at byte 0"), std::string::npos)
      << limited.Failure();
  FixtureIo labeled{&output};
  labeled.Require(true, "unused");
  labeled.Require(false, "first");
  labeled.Require(false, "second");
  EXPECT_EQ(labeled.Failure(), "first at byte 0");
}
TEST(PvFixtureIoTest, PreservesMateLengthSentinels) {
  for (const auto length :
       {MateLen::Min(), MateLen::Minus1(), MateLen::Zero(), MateLen::MaxLen(), MateLen::Infinite()}) {
    auto result = tt::SearchResult::MakeUnknown(1, 2, length);
    std::ostringstream output;
    FixtureIo writer{&output};
    PvFixture::Result(writer, result);
    ASSERT_TRUE(writer.Good());
    EXPECT_EQ(result.SearchedLen(), length);
    auto restored = tt::SearchResult::MakeFirstVisit(1, 1);
    std::istringstream input{output.str()};
    FixtureIo reader{nullptr, &input};
    PvFixture::Result(reader, restored);
    ASSERT_TRUE(reader.Good());
    EXPECT_EQ(restored.SearchedLen(), length);
  }
}
// 探索量欄を持つ旧形式のResultを読み、探索量を無視して復元できることを確認する。
TEST(PvFixtureIoTest, ReadsLegacyResultWithAmountAndIgnoresIt) {
  const MateLen searched_len{7};
  auto source = tt::SearchResult::MakeUnknown(33, 4, searched_len);
  std::ostringstream current;
  FixtureIo current_writer{&current};
  PvFixture::Result(current_writer, source);
  ASSERT_TRUE(current_writer.Good());

  // 現行形式はpn(4)・dn(4)・探索量(8)の順。探索量欄に旧形式の値を入れて旧fixtureを模す。
  std::string legacy = current.str();
  constexpr std::size_t kAmountOffset = 8;
  ASSERT_GE(legacy.size(), kAmountOffset + 8);
  for (std::size_t i = 0; i < 8; ++i) {
    legacy[kAmountOffset + i] = static_cast<char>(0x40 + i);
  }

  auto restored = tt::SearchResult::MakeFirstVisit(1, 1);
  std::istringstream input{legacy};
  FixtureIo reader{nullptr, &input};
  PvFixture::Result(reader, restored);
  ASSERT_TRUE(reader.Good());
  EXPECT_EQ(restored.Pn(), 33U);
  EXPECT_EQ(restored.Dn(), 4U);
  EXPECT_EQ(restored.SearchedLen(), searched_len);
  EXPECT_EQ(restored.GetUnknownData().visit_state, VisitState::kRevisited);
  EXPECT_NE(reader.Hash(), current_writer.Hash());

  // 旧探索量欄を除いたhashは現行形式の書出しと一致し、再書込みすると探索量欄は0になる。
  EXPECT_EQ(reader.CanonicalHash(), current_writer.Hash());
  FixtureIo rewriter{nullptr};
  PvFixture::Result(rewriter, restored);
  EXPECT_EQ(rewriter.Hash(), reader.CanonicalHash());
  EXPECT_EQ(rewriter.Size(), reader.Size());
}

TEST(PvFixtureIoTest, PreservesAbstractDisproofHand) {
  const auto hand = static_cast<Hand>(HAND_BIT_MASK);
  auto result = tt::SearchResult::MakeDisproven(hand);
  std::ostringstream output;
  FixtureIo writer{&output};
  PvFixture::Result(writer, result);
  ASSERT_TRUE(writer.Good());
  auto restored = tt::SearchResult::MakeFirstVisit(1, 1);
  std::istringstream input{output.str()};
  FixtureIo reader{nullptr, &input};
  PvFixture::Result(reader, restored);
  ASSERT_TRUE(reader.Good());
  EXPECT_EQ(restored.GetDisprovenData().disproof_hand, hand);
}

TEST(PvFixtureIoTest, VersionLimitsAndLayoutsAreDistinct) {
  EXPECT_EQ(PvFixture::MaxBytes(1), 256ULL * 1024 * 1024);
  EXPECT_EQ(PvFixture::MaxBytes(2), 2ULL * 1024 * 1024 * 1024);
  EXPECT_EQ(PvFixture::MaxBytes(0), 0U);
  EXPECT_EQ(PvFixture::MaxBytes(3), 2ULL * 1024 * 1024 * 1024);
  EXPECT_EQ(PvFixture::MaxBytes(4), 2ULL * 1024 * 1024 * 1024);
  EXPECT_EQ(PvFixture::MaxBytes(5), 2ULL * 1024 * 1024 * 1024);
  EXPECT_EQ(PvFixture::MaxBytes(6), 2ULL * 1024 * 1024 * 1024);
  EXPECT_EQ(PvFixture::MaxBytes(7), 0U);
  EXPECT_STRNE(PvFixture::Layout(5), PvFixture::Layout(6));
  EXPECT_STRNE(PvFixture::Layout(4), PvFixture::Layout(5));
  EXPECT_STRNE(PvFixture::Layout(3), PvFixture::Layout(4));
  EXPECT_STRNE(PvFixture::Layout(1), PvFixture::Layout(2));
}

TEST(PvFixtureIoTest, Hash2000ProgressOptionsRequireVersionTwo) {
  search::EngineOption option{};
  search::InitEvaluationParameters(0);
  option.hash_mb = 2000;
  option.multi_pv = 1;
  option.node_limit = UINT64_MAX;
  option.threads = 16;
  option.pv_interval_ms = 1000;
  std::ostringstream old_output, output;
  FixtureIo old_writer{&old_output}, writer{&output};
  PvFixture::Options(old_writer, option);
  EXPECT_FALSE(old_writer.Good());
  PvFixture::Options(writer, option, 2);
  ASSERT_TRUE(writer.Good());
  search::EngineOption restored{};
  std::istringstream input{output.str()};
  FixtureIo reader{nullptr, &input};
  PvFixture::Options(reader, restored, 2);
  ASSERT_TRUE(reader.Good());
  EXPECT_EQ(restored.hash_mb, 2000U);
  EXPECT_EQ(restored.threads, 16U);
  EXPECT_EQ(restored.pv_interval_ms, 1000U);
  for (const auto hash : {2001U, 4096U}) {
    option.hash_mb = hash;
    std::ostringstream rejected;
    FixtureIo io{&rejected};
    PvFixture::Options(io, option, 2);
    EXPECT_FALSE(io.Good());
  }
}

TEST(PvFixtureIoTest, LegacyRetryBoolFieldsAreReadAndWrittenAsFalseWithoutChangingFormat) {
  search::EngineOption option{};
  search::InitEvaluationParameters(0);
  option.hash_mb = 128;
  option.threads = 4;
  option.multi_pv = 1;
  option.node_limit = UINT64_MAX;
  option.pv_interval_ms = 0;
  std::ostringstream output;
  FixtureIo writer{&output};
  PvFixture::Options(writer, option, 1);
  ASSERT_TRUE(writer.Good());
  auto bytes = output.str();
  // 8+4+4+8+8+1+1+4 = 38 バイト目が旧 PvProbeRetry、39 バイト目が旧 PvProtectedRevisit。
  constexpr std::size_t kLegacyRetryOffset = 38;
  ASSERT_GT(bytes.size(), kLegacyRetryOffset + 1);
  EXPECT_EQ(bytes[kLegacyRetryOffset], 0);
  EXPECT_EQ(bytes[kLegacyRetryOffset + 1], 0);
  bytes[kLegacyRetryOffset] = 1;
  bytes[kLegacyRetryOffset + 1] = 1;
  search::EngineOption restored{};
  std::istringstream input{bytes};
  FixtureIo reader{nullptr, &input};
  PvFixture::Options(reader, restored, 1);
  EXPECT_TRUE(reader.Good());
  EXPECT_EQ(restored.hash_mb, 128U);
  EXPECT_EQ(restored.threads, 4U);
}

// 全表 GC の確認時期の欄は、値によらず読み捨てる。書き出すときは 0 にする。
TEST(PvFixtureIoTest, MonitorIgnoresSavedGcSchedule) {
  std::atomic_uint64_t count{0};
  search::NodeCounters nodes{&count};
  std::atomic_bool stop{false};
  const auto now = [] { return std::uint64_t{1000}; };
  // elapsed/stop elapsed/reason/move limit/countと１threadのalarmの後に、8+4+4+8 byte で並ぶ。
  constexpr std::size_t kOffset = 32 + 28;
  constexpr std::size_t kSize = 24;
  for (const auto version : {1U, 3U, 4U}) {
    SCOPED_TRACE(version);
    SearchMonitor original{Span<std::atomic_uint64_t*>{nodes}, &stop, 0, 100000, 0, 1, now};
    std::ostringstream output;
    FixtureIo writer{&output};
    PvFixture::Monitor(writer, original, version);
    ASSERT_TRUE(writer.Good());
    EXPECT_EQ(output.str().substr(kOffset, kSize), std::string(kSize, '\0'));

    auto bytes = output.str();
    bytes.replace(kOffset, kSize, kSize, '\x5a');
    SearchMonitor restored{Span<std::atomic_uint64_t*>{nodes}, &stop, 0, 100000, 0, 1, now};
    std::istringstream input{bytes};
    FixtureIo reader{nullptr, &input};
    PvFixture::Monitor(reader, restored, version);
    EXPECT_TRUE(reader.Good()) << reader.Failure();
    std::ostringstream saved;
    FixtureIo saved_writer{&saved};
    PvFixture::Monitor(saved_writer, restored, version);
    // 手前の alarm の残り時間は実時計で進むので比べない。
    EXPECT_EQ(saved.str().substr(kOffset), output.str().substr(kOffset));
  }
}

TEST(PvFixtureIoTest, ProgressMonitorPreservesWrappedNpsAndPrinterState) {
  std::atomic_uint64_t count{0};
  std::atomic_bool stop{false};
  search::NodeCounters nodes{&count};
  std::uint64_t now = 1000;
  SearchMonitor monitor{Span<std::atomic_uint64_t*>{nodes}, &stop, 1000, 100000, 0, 1, [&] { return now; }};
  // 16枠をwrapさせ、累積平均と直近窓NPSが異なる履歴を作る。
  for (std::uint64_t i = 1; i <= 20; ++i) {
    now += 1000;
    count.store(i * i * 100);
    bool printed = false;
    for (unsigned tick = 0; tick < 2048; ++tick) {
      printed = monitor.ShouldPrint() || printed;
    }
    ASSERT_TRUE(printed);
  }
  const auto original_nps = monitor.Nps();
  std::ostringstream output, old_output;
  FixtureIo writer{&output}, old_writer{&old_output};
  PvFixture::Monitor(old_writer, monitor);
  EXPECT_FALSE(old_writer.Good());
  PvFixture::Monitor(writer, monitor, 3);
  ASSERT_TRUE(writer.Good());
  SearchMonitor restored{Span<std::atomic_uint64_t*>{nodes}, &stop, 1000, 100000, 0, 1};
  std::istringstream input{output.str()};
  FixtureIo reader{nullptr, &input};
  PvFixture::Monitor(reader, restored, 3);
  ASSERT_TRUE(reader.Good());
  EXPECT_EQ(reader.Size(), output.str().size());
  EXPECT_GE(restored.Nps(), original_nps - 1);
  EXPECT_LE(restored.Nps(), original_nps + 1);
  EXPECT_GE(restored.ElapsedMs(), 20000);
  EXPECT_LE(restored.ElapsedMs(), 20010);
  for (unsigned tick = 0; tick < 2048; ++tick) {
    EXPECT_FALSE(restored.ShouldPrint());
  }
  SearchMonitor disabled{Span<std::atomic_uint64_t*>{nodes}, &stop, 0, 100000, 0, 1};
  std::istringstream mismatched{output.str()};
  FixtureIo mismatch{nullptr, &mismatched};
  PvFixture::Monitor(mismatch, disabled, 3);
  EXPECT_FALSE(mismatch.Good());
}

// 返却則の読みの途中で表示しても、読みの node 数を戻した後の状態を保存できる。今の node 数より大きい履歴を持つ
// 壊れたデータは、読み込みで拒否する。
TEST(PvFixtureIoTest, MonitorKeepsHistoryWithinNodesAfterRollback) {
  std::atomic_uint64_t count{0};
  std::atomic_bool stop{false};
  search::NodeCounters nodes{&count};
  std::uint64_t now = 1000;
  SearchMonitor monitor{Span<std::atomic_uint64_t*>{nodes}, &stop, 1000, 100000, 0, 1, [&] { return now; }};
  const auto print_at = [&](std::uint64_t node_count) {
    now += 1000;
    count.store(node_count);
    bool printed = false;
    for (unsigned tick = 0; tick < 2048; ++tick) {
      printed = monitor.ShouldPrint() || printed;
    }
    return printed;
  };
  ASSERT_TRUE(print_at(700));
  ASSERT_TRUE(print_at(5000));
  count.fetch_sub(4000);
  monitor.AddRolledBack(4000);
  ASSERT_EQ(monitor.NodeCount(), 1000U);

  for (const auto version : {2U, 3U, 4U, 5U}) {
    SCOPED_TRACE(version);
    std::ostringstream output;
    FixtureIo writer{&output};
    PvFixture::Monitor(writer, monitor, version);
    ASSERT_TRUE(writer.Good()) << writer.Failure();
    const auto read = [&](std::uint64_t node_count) {
      count.store(node_count);
      SearchMonitor restored{Span<std::atomic_uint64_t*>{nodes}, &stop, 1000, 100000, 0, 1};
      std::istringstream input{output.str()};
      FixtureIo reader{nullptr, &input};
      PvFixture::Monitor(reader, restored, version);
      return std::pair{restored.ToSnapshot().counter, reader.Failure()};
    };
    const auto [corrupt, failure] = read(999);
    EXPECT_NE(failure.find("count_value <= current_count"), std::string::npos) << failure;
    EXPECT_EQ(corrupt.hist_idx, 0U);
    const auto [restored, no_failure] = read(1000);
    EXPECT_EQ(no_failure, "");
    EXPECT_EQ(restored.hist_idx, 2U);
    EXPECT_EQ(restored.hist_count[0], 700U);
    EXPECT_EQ(restored.hist_count[1], 1000U);
  }
}

TEST(PvFixtureIoTest, VersionTwoSupportsEmptyHistoryAndDisabledPrinter) {
  std::atomic_uint64_t count{0};
  std::atomic_bool stop{false};
  search::NodeCounters nodes{&count};
  // 初期化されていない共通Timeに依存せず、空履歴の保存契約だけを検証する。
  const auto now = [] { return std::uint64_t{1000}; };
  SearchMonitor monitor{Span<std::atomic_uint64_t*>{nodes}, &stop, 0, 100000, 0, 1, now};
  std::ostringstream output;
  FixtureIo writer{&output};
  PvFixture::Monitor(writer, monitor, 2);
  ASSERT_TRUE(writer.Good());
  SearchMonitor restored{Span<std::atomic_uint64_t*>{nodes}, &stop, 0, 100000, 0, 1, now};
  std::istringstream input{output.str()};
  FixtureIo reader{nullptr, &input};
  PvFixture::Monitor(reader, restored, 2);
  ASSERT_TRUE(reader.Good());
  EXPECT_EQ(reader.Size(), writer.Size());
  EXPECT_FALSE(restored.ShouldPrint());
  std::string truncated = output.str().substr(0, output.str().size() - 1);
  std::istringstream damaged{truncated};
  FixtureIo bad{nullptr, &damaged};
  PvFixture::Monitor(bad, restored, 2);
  EXPECT_FALSE(bad.Good());
}

class FixtureBoundarySink : public search::EngineOutputInterface {
 public:
  void operator()(const search::SearchState&, const search::MultiPVInfo&) override {}
  void operator()(const search::SearchState&, std::string_view) override {}
  void OutputResult(const search::SearchState&, MovesFromRootView) override {}
  void SetMateSearch(bool) override {}
};

TEST(PvFixtureIoTest, WidePreBoundaryRejectsHistoryStopCapacityAndActiveProgressV1) {
  search::EngineOption option{};
  option.hash_mb = 1;
  option.threads = 1;
  option.multi_pv = 1;
  option.node_limit = UINT64_MAX;
  option.pv_interval_ms = 1000;
  search::KomoringHeights engine;
  engine.Init(option);
  FixtureBoundarySink sink;
  std::atomic_uint64_t count{0};
  std::atomic_bool stop{false};
  search::NodeCounters nodes{&count};
  Position position;
  StateInfo state;
  position.set("3pkp3/3l1l3/4G4/9/9/9/9/9/4K4 b R 1", &state, nullptr);
  position.set_nodes(&count);
  engine.NewSearch(position, sink, nodes, stop);
  Node node{position, NodeType::kOrNode};
  const MovePicker picker{node};
  ASSERT_FALSE(picker.empty());
  node.DoMove<kSkipRepetitionJudge>(picker.begin()->move);
  EXPECT_TRUE(PvFixture::Supported(engine, node, 3));
  EXPECT_FALSE(PvFixture::Supported(engine, node, 1));
  stop.store(true);
  EXPECT_FALSE(PvFixture::Supported(engine, node, 3));
  stop.store(false);
  engine.NewSearch(position, sink, nodes, stop);
  EXPECT_FALSE(PvFixture::Supported(engine, node, 3));
  std::string message;
  EXPECT_FALSE(engine.CapturePostPvFixture("/unused", &message));
  engine.Clear();
  EXPECT_FALSE(engine.CapturePostPvFixture("/unused", &message));
  engine.Init(option);
  EXPECT_FALSE(engine.CapturePostPvFixture("/unused", &message));
}
}  // namespace komori::diagnostic
