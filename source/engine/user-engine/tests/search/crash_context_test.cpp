#include "komori/search/engine/crash_context.hpp"

#include <cstdint>
#include <limits>
#include <string>

#include <gtest/gtest.h>
#include <unistd.h>

namespace komori::search::detail {
namespace {
// pipe に書かせた内容を読み戻す。テストの書込みは pipe 容量(64KiB)未満に収める。
class PipeCapture {
 public:
  PipeCapture() { EXPECT_EQ(pipe(fds_), 0); }
  ~PipeCapture() {
    close(fds_[0]);
    if (fds_[1] >= 0) {
      close(fds_[1]);
    }
  }
  int WriteFd() const { return fds_[1]; }
  std::string Read() {
    close(fds_[1]);
    fds_[1] = -1;
    std::string result;
    char buf[256];
    ssize_t n = 0;
    while ((n = read(fds_[0], buf, sizeof(buf))) > 0) {
      result.append(buf, static_cast<std::size_t>(n));
    }
    return result;
  }

 private:
  int fds_[2]{-1, -1};
};

std::string Unsigned(unsigned value) {
  PipeCapture pipe_capture;
  WriteUnsigned(pipe_capture.WriteFd(), value);
  return pipe_capture.Read();
}

template <std::size_t N>
std::string Field(const CrashField<N>& field) {
  PipeCapture pipe_capture;
  WriteField(pipe_capture.WriteFd(), field);
  return pipe_capture.Read();
}
}  // namespace

TEST(CrashContextTest, WriteUnsignedDigits) {
  EXPECT_EQ(Unsigned(0), "0");
  EXPECT_EQ(Unsigned(9), "9");
  EXPECT_EQ(Unsigned(10), "10");
  EXPECT_EQ(Unsigned(99999), "99999");
  EXPECT_EQ(Unsigned(std::numeric_limits<unsigned>::max()), std::to_string(std::numeric_limits<unsigned>::max()));
}

TEST(CrashContextTest, SetCrashFieldEmpty) {
  CrashField<8> field;
  SetCrashField(field, "abc");
  SetCrashField(field, "");
  EXPECT_EQ(field.size.load(), 0U);
  EXPECT_EQ(Field(field), "");
}

TEST(CrashContextTest, SetCrashFieldTruncatesAtCapacityMinusOne) {
  CrashField<8> field;
  SetCrashField(field, "1234567");  // N-1 ちょうど
  EXPECT_EQ(field.size.load(), 7U);
  EXPECT_EQ(Field(field), "1234567");

  SetCrashField(field, "12345678");  // N-1 + 1
  EXPECT_EQ(field.size.load(), 7U);
  EXPECT_EQ(Field(field), "1234567");

  SetCrashField(field, "abcdefghijklmnop");
  EXPECT_EQ(Field(field), "abcdefg");
  EXPECT_EQ(field.text[7].load(), '\0');
}

TEST(CrashContextTest, SetCrashFieldShorterValueOverwritesLongerOne) {
  CrashField<8> field;
  SetCrashField(field, "1234567");
  SetCrashField(field, "xy");
  EXPECT_EQ(Field(field), "xy");
  EXPECT_EQ(field.text[2].load(), '\0');
}

TEST(CrashContextTest, WriteCrashReportFormat) {
  SetCrashLogPhase("p");
  SetCrashLogRoot("r");
  SetCrashLogOption("o");
  SetCrashLogPv("v");
  PipeCapture pipe_capture;
  WriteCrashReport(pipe_capture.WriteFd(), 11);
  EXPECT_EQ(pipe_capture.Read(), "\ninfo string kh crash signal=11 phase=p root=r option=o pv=v\n");
  SetCrashLogPhase("");
  SetCrashLogRoot("");
  SetCrashLogOption("");
  SetCrashLogPv("");
}

TEST(CrashContextTest, GlobalFieldsTruncateToTheirCapacity) {
  SetCrashLogPhase(std::string(200, 'a'));
  EXPECT_EQ(g_crash_phase.size.load(), 63U);
  SetCrashLogPv(std::string(200, 'b'));
  EXPECT_EQ(g_crash_pv.size.load(), 159U);
  SetCrashLogPhase("");
  SetCrashLogPv("");
}
}  // namespace komori::search::detail
