#include "komori/ui/usi/usi_format.hpp"

#include <sstream>
#include <string>

#include <gtest/gtest.h>

namespace komori::ui::usi {
namespace {
std::string Json(const std::string& value) {
  std::ostringstream os;
  WriteJsonString(os, value);
  return os.str();
}
}  // namespace

TEST(WriteJsonStringTest, PlainAndEmpty) {
  EXPECT_EQ(Json(""), "\"\"");
  EXPECT_EQ(Json("7g7f"), "\"7g7f\"");
}

TEST(WriteJsonStringTest, EscapesSpecials) {
  EXPECT_EQ(Json("a\"b\\c"), "\"a\\\"b\\\\c\"");
  EXPECT_EQ(Json("\b\f\n\r\t"), "\"\\b\\f\\n\\r\\t\"");
}

TEST(WriteJsonStringTest, EscapesOtherControlCharsAsUnicode) {
  EXPECT_EQ(Json(std::string("\x01\x1f", 2)), "\"\\u0001\\u001f\"");
  EXPECT_EQ(Json(std::string(1, '\0')), "\"\\u0000\"");
}

TEST(WriteJsonStringTest, PassesThroughBoundaryAndNonAscii) {
  EXPECT_EQ(Json(" "), "\" \"");  // 0x20 はエスケープしない
  EXPECT_EQ(Json("\x7f"), "\"\x7f\"");
  EXPECT_EQ(Json("玉"), "\"玉\"");  // UTF-8 バイトはそのまま
}

TEST(NodeTypeNameTest, Names) {
  EXPECT_STREQ(NodeTypeName(NodeType::kOrNode), "or");
  EXPECT_STREQ(NodeTypeName(NodeType::kAndNode), "and");
}

TEST(FormatCrashLogOptionTest, FormatsFields) {
  search::EngineOption option;
  option.threads = 4;
  option.multi_pv = 2;
  option.hash_mb = 256;
  option.enable_final_pv_construction = true;
  option.enable_pv_redundant_interposition = false;
  option.enable_pv_length_first = true;
  option.enable_pv_certified_repair = true;
  option.pv_construction_iteration = 5;
  EXPECT_EQ(FormatCrashLogOption(option, NodeType::kAndNode),
            "threads=4 multipv=2 hash_mb=256 root=and final_pv_construction=1 redundant_interposition=0 "
            "length_first=1 certified_repair=1 pv_iteration=5");

  option.enable_pv_certified_repair = false;
  EXPECT_NE(FormatCrashLogOption(option, NodeType::kOrNode).find("root=or"), std::string::npos);
  EXPECT_NE(FormatCrashLogOption(option, NodeType::kOrNode).find("certified_repair=0 "), std::string::npos);
}
}  // namespace komori::ui::usi
