// usi_engine.cpp から切り出した純粋な整形関数。gtest から直接検査するためヘッダに置く。
#ifndef KOMORI_UI_USI_USI_FORMAT_HPP_
#define KOMORI_UI_USI_USI_FORMAT_HPP_

#include <ostream>
#include <sstream>
#include <string>

#include "komori/search/engine/komoring_heights.hpp"
#include "komori/shogi/typedefs.hpp"

namespace komori::ui::usi {

// 16 進エスケープの下位 4 bit を直接取り出す。
// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers)
inline void WriteJsonString(std::ostream& os, const std::string& value) {
  os << '"';
  for (const unsigned char ch : value) {
    switch (ch) {
      case '"':
        os << "\\\"";
        break;
      case '\\':
        os << "\\\\";
        break;
      case '\b':
        os << "\\b";
        break;
      case '\f':
        os << "\\f";
        break;
      case '\n':
        os << "\\n";
        break;
      case '\r':
        os << "\\r";
        break;
      case '\t':
        os << "\\t";
        break;
      default:
        if (ch < 0x20) {
          // ch は 0x00..0x1f に限定されるため、16進表の直接参照を維持する。
          // NOLINTBEGIN(cppcoreguidelines-avoid-c-arrays,cppcoreguidelines-pro-bounds-constant-array-index)
          constexpr char kHex[] = "0123456789abcdef";
          os << "\\u00" << kHex[ch >> 4] << kHex[ch & 0x0f];
          // NOLINTEND(cppcoreguidelines-avoid-c-arrays,cppcoreguidelines-pro-bounds-constant-array-index)
        } else {
          os << static_cast<char>(ch);
        }
        break;
    }
  }
  os << '"';
}
// NOLINTEND(cppcoreguidelines-avoid-magic-numbers)

inline const char* NodeTypeName(komori::NodeType type) {
  return type == komori::NodeType::kOrNode ? "or" : "and";
}

inline std::string FormatCrashLogOption(const komori::search::EngineOption& option, komori::NodeType root_node_type) {
  std::ostringstream os;
  os << "threads=" << option.threads << " multipv=" << option.multi_pv << " hash_mb=" << option.hash_mb
     << " root=" << NodeTypeName(root_node_type)
     << " final_pv_construction=" << (option.enable_final_pv_construction ? 1 : 0)
     << " redundant_interposition=" << (option.enable_pv_redundant_interposition ? 1 : 0)
     << " length_first=" << (option.enable_pv_length_first ? 1 : 0)
     << " certified_repair=" << (option.enable_pv_certified_repair ? 1 : 0)
     << " pv_iteration=" << option.pv_construction_iteration;
  return os.str();
}

}  // namespace komori::ui::usi

#endif  // KOMORI_UI_USI_USI_FORMAT_HPP_
