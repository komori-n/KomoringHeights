#include "komori/diagnostic/fixture_io.hpp"

#include <cstdint>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace komori::diagnostic {
namespace {
constexpr std::uint64_t kFnvOffset = 14695981039346656037ULL;
constexpr std::uint64_t kFnvPrime = 1099511628211ULL;

struct [[gnu::packed]] Record {
  std::uint32_t word;
  std::uint64_t key;
  std::uint8_t flags;
};

void ProcessFields(FixtureIo& io, std::vector<Record>& records) {
  for (auto& record : records) {
    record.word = static_cast<std::uint32_t>(io.Integer(record.word, 4));
    record.key = io.Integer(record.key);
    record.flags = static_cast<std::uint8_t>(io.Integer(record.flags, 1));
  }
}
}  // namespace

TEST(FixtureIoTest, IntegerWritesLittleEndian) {
  std::ostringstream os;
  FixtureIo io{&os};
  io.Integer(0x0102030405060708ULL, 8);
  io.Integer(0xAABBCCDDULL, 2);  // 上位bitは切り詰める
  ASSERT_TRUE(io.Good());
  EXPECT_EQ(os.str(), std::string("\x08\x07\x06\x05\x04\x03\x02\x01\xDD\xCC", 10));
  EXPECT_EQ(io.Size(), 10U);
}

TEST(FixtureIoTest, HashIsFnv1a) {
  FixtureIo io{nullptr};
  io.Integer(0x61, 1);
  EXPECT_EQ(io.Hash(), (kFnvOffset ^ 0x61) * kFnvPrime);
  EXPECT_EQ(io.Size(), 1U);
}

TEST(FixtureIoTest, RoundTripAndHashMatchAcrossModes) {
  std::ostringstream os;
  FixtureIo writer{&os};
  writer.Integer(0xDEADBEEFULL, 4);
  writer.Boolean(true);
  writer.String("hello");
  ASSERT_TRUE(writer.Good());

  std::istringstream is{os.str()};
  FixtureIo reader{nullptr, &is};
  EXPECT_TRUE(reader.Reading());
  EXPECT_EQ(reader.Integer(0, 4), 0xDEADBEEFULL);
  EXPECT_TRUE(reader.Boolean(false));
  EXPECT_EQ(reader.String(""), "hello");
  EXPECT_TRUE(reader.Good());
  EXPECT_EQ(reader.Hash(), writer.Hash());
  EXPECT_EQ(reader.Size(), writer.Size());

  FixtureIo hasher{nullptr};
  hasher.Integer(0xDEADBEEFULL, 4);
  hasher.Boolean(true);
  hasher.String("hello");
  EXPECT_EQ(hasher.Hash(), writer.Hash());
}

TEST(FixtureIoTest, CanonicalHashDropsMaskedBitsOnly) {
  constexpr std::uint64_t kMask = 0xFE00'0000ULL;
  constexpr std::uint64_t kLegacy = 0x0A00'0155ULL | 0xFE00'0000ULL;  // 無視欄（下位25bit）が非0の旧形式
  constexpr std::uint64_t kCanonical = 0xFE00'0000ULL;

  std::ostringstream os;
  FixtureIo legacy_writer{&os};
  legacy_writer.Integer(kLegacy, 4);

  std::istringstream is{os.str()};
  FixtureIo reader{nullptr, &is};
  EXPECT_EQ(reader.Integer(0, 4, kMask), kLegacy);
  EXPECT_EQ(reader.Hash(), legacy_writer.Hash());

  FixtureIo canonical_hasher{nullptr};
  canonical_hasher.Integer(kCanonical, 4, kMask);
  EXPECT_EQ(reader.CanonicalHash(), canonical_hasher.Hash());
  EXPECT_NE(reader.CanonicalHash(), reader.Hash());
  // 書込み・hash計算モードでは無視欄が0なので両者は一致する。
  EXPECT_EQ(canonical_hasher.CanonicalHash(), canonical_hasher.Hash());
}

TEST(FixtureIoTest, DefaultMaskKeepsCanonicalHashEqualToHash) {
  FixtureIo io{nullptr};
  io.Integer(0x1234, 2);
  io.Integer(0xDEADBEEFULL, 4);
  EXPECT_EQ(io.CanonicalHash(), io.Hash());
}

TEST(FixtureIoTest, RecordsMatchIntegerPerField) {
  std::vector<Record> records{{0x0A00'0155U, 0x0102'0304'0506'0708ULL, 0x80}, {0xFE00'0000U, 0, 0x3F}, {1, 2, 3}};
  const auto count = records.size();

  std::ostringstream fields_output;
  FixtureIo fields_writer{&fields_output};
  ProcessFields(fields_writer, records);
  std::ostringstream output;
  FixtureIo writer{&output};
  writer.Records(records.data(), count);
  ASSERT_TRUE(writer.Good());
  EXPECT_EQ(output.str(), fields_output.str());
  EXPECT_EQ(writer.Hash(), fields_writer.Hash());
  EXPECT_EQ(writer.Size(), fields_writer.Size());

  FixtureIo hasher{nullptr};
  hasher.Records(records.data(), count);
  EXPECT_EQ(hasher.Hash(), writer.Hash());

  std::istringstream input{output.str()};
  FixtureIo reader{nullptr, &input};
  std::vector<Record> restored(count);
  reader.Records(restored.data(), count);
  ASSERT_TRUE(reader.Good());
  EXPECT_EQ(std::memcmp(restored.data(), records.data(), count * sizeof(Record)), 0);
  EXPECT_EQ(reader.Hash(), writer.Hash());
  EXPECT_EQ(reader.CanonicalHash(), kFnvOffset);
  EXPECT_EQ(reader.Size(), writer.Size());
}

TEST(FixtureIoTest, FailedRecordsKeepPosition) {
  std::vector<Record> records(2);
  std::istringstream truncated_input{std::string(2 * sizeof(Record) - 1, '\0')};
  FixtureIo truncated{nullptr, &truncated_input};
  truncated.Records(records.data(), records.size());
  EXPECT_EQ(truncated.Failure(), "unexpected end of input at byte 0");
  EXPECT_EQ(truncated.Size(), 0U);

  FixtureIo limited{nullptr, nullptr, 2 * sizeof(Record) - 1};
  limited.Records(records.data(), records.size());
  EXPECT_EQ(limited.Failure(), "payload limit (width=26 limit=25) at byte 0");
}

TEST(FixtureIoTest, BeginSectionResetsHashesButKeepsSize) {
  FixtureIo io{nullptr};
  io.Integer(0x61, 1);
  io.BeginSection();
  EXPECT_EQ(io.Size(), 1U);
  io.Integer(0x61, 1);
  EXPECT_EQ(io.Hash(), (kFnvOffset ^ 0x61) * kFnvPrime);
  EXPECT_EQ(io.CanonicalHash(), io.Hash());
  EXPECT_TRUE(io.Good());
}

TEST(FixtureIoTest, InvalidWidthFails) {
  FixtureIo zero{nullptr};
  zero.Integer(1, 0);
  EXPECT_FALSE(zero.Good());
  FixtureIo nine{nullptr};
  nine.Integer(1, 9);
  EXPECT_FALSE(nine.Good());
}

TEST(FixtureIoTest, LimitIsEnforced) {
  FixtureIo io{nullptr, nullptr, 4};
  io.Integer(1, 4);
  EXPECT_TRUE(io.Good());  // 上限ちょうど
  io.Integer(1, 1);
  EXPECT_FALSE(io.Good());
  EXPECT_EQ(io.Size(), 4U);
}

TEST(FixtureIoTest, TruncatedInputFails) {
  std::istringstream is{std::string("\x01\x02", 2)};
  FixtureIo io{nullptr, &is};
  io.Integer(0, 4);
  EXPECT_FALSE(io.Good());
  EXPECT_EQ(io.Size(), 0U);  // 途中byteは加算しない
}

TEST(FixtureIoTest, FailureIsSticky) {
  FixtureIo io{nullptr};
  io.Require(false);
  io.Require(true);
  EXPECT_FALSE(io.Good());
}

TEST(FixtureIoTest, BooleanRejectsNonBinaryByte) {
  std::istringstream is{std::string("\x02", 1)};
  FixtureIo io{nullptr, &is};
  io.Boolean(false);
  EXPECT_FALSE(io.Good());
}

TEST(FixtureIoTest, StringLengthAndNulChecks) {
  FixtureIo too_long{nullptr};
  too_long.String("abcd", 3);
  EXPECT_FALSE(too_long.Good());

  FixtureIo exact{nullptr};
  EXPECT_EQ(exact.String("abc", 3), "abc");
  EXPECT_TRUE(exact.Good());

  const std::string with_nul("a\0b", 3);
  FixtureIo text{nullptr};
  text.String(with_nul);
  EXPECT_FALSE(text.Good());
  FixtureIo binary{nullptr};
  EXPECT_EQ(binary.String(with_nul, 4096, false), with_nul);
  EXPECT_TRUE(binary.Good());
}

TEST(FixtureIoTest, ReadStringRejectsOversizedLength) {
  std::ostringstream os;
  FixtureIo writer{&os};
  writer.String("abcdef");
  std::istringstream is{os.str()};
  FixtureIo reader{nullptr, &is};
  EXPECT_EQ(reader.String("", 3), "");
  EXPECT_FALSE(reader.Good());
}

TEST(FixtureIoTest, OutputFailureIsDetected) {
  std::ostringstream os;
  os.setstate(std::ios::badbit);
  FixtureIo io{&os};
  io.Integer(1, 1);
  EXPECT_FALSE(io.Good());
}
}  // namespace komori::diagnostic
