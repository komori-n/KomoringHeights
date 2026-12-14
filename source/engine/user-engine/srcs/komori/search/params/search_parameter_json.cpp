#include "komori/search/params/search_parameter_json.hpp"

#include <cctype>
#include <string>
#include <string_view>
#include <vector>

namespace komori::search::detail {
namespace {

std::string UnescapeJsonString(std::string_view raw) {
  std::string out;
  out.reserve(raw.size());
  for (std::size_t i = 0; i < raw.size(); ++i) {
    if (raw[i] == '\\' && i + 1 < raw.size() && (raw[i + 1] == '\\' || raw[i + 1] == '"' || raw[i + 1] == '/')) {
      ++i;
    }
    out.push_back(raw[i]);
  }
  return out;
}

JsonKind ClassifyValue(char head) {
  switch (head) {
    case '[':
      return JsonKind::kArray;
    case '{':
      return JsonKind::kObject;
    case '"':
      return JsonKind::kString;
    case 't':
    case 'f':
      return JsonKind::kBool;
    default:
      return (head == '-' || (head >= '0' && head <= '9')) ? JsonKind::kNumber : JsonKind::kOther;
  }
}

/// 閉じ引用符の位置を返す。閉じていなければ `text.size()`。
std::size_t FindStringEnd(std::string_view text, std::size_t open) {
  for (std::size_t i = open + 1; i < text.size(); ++i) {
    if (text[i] == '\\') {
      ++i;
    } else if (text[i] == '"') {
      return i;
    }
  }
  return text.size();
}

std::size_t SkipSpaces(std::string_view text, std::size_t pos) {
  while (pos < text.size() && std::isspace(static_cast<unsigned char>(text[pos])) != 0) {
    ++pos;
  }
  return pos;
}

/// `head` から始まる値のうち、文字列・bool・数値の内容を返す。それ以外は空文字列。
std::string ScalarText(std::string_view text, std::size_t head, JsonKind kind) {
  if (head >= text.size()) {
    return {};
  }
  if (kind == JsonKind::kString) {
    const auto end = FindStringEnd(text, head);
    return UnescapeJsonString(text.substr(head + 1, end - head - 1));
  }
  if (kind == JsonKind::kBool || kind == JsonKind::kNumber) {
    auto end = head;
    while (end < text.size() && text[end] != ',' && text[end] != '}' && text[end] != ']' &&
           std::isspace(static_cast<unsigned char>(text[end])) == 0) {
      ++end;
    }
    return std::string{text.substr(head, end - head)};
  }
  return {};
}

}  // namespace

std::vector<TopLevelKey> ScanTopLevelKeys(std::string_view text) {
  std::vector<TopLevelKey> keys;
  int depth = 0;
  bool expect_key = false;
  for (std::size_t i = 0; i < text.size(); ++i) {
    const char c = text[i];
    if (c == '"') {
      const auto end = FindStringEnd(text, i);
      if (depth == 1 && expect_key) {
        const auto colon = SkipSpaces(text, end + 1);
        if (colon >= text.size() || text[colon] != ':') {
          return keys;
        }
        const auto head = SkipSpaces(text, colon + 1);
        const auto kind = head < text.size() ? ClassifyValue(text[head]) : JsonKind::kOther;
        keys.push_back({std::string{text.substr(i + 1, end - i - 1)}, kind, ScalarText(text, head, kind)});
        expect_key = false;
        i = colon;
      } else {
        i = end;
      }
    } else if (c == '{' || c == '[') {
      ++depth;
      expect_key = depth == 1 && c == '{';
    } else if (c == '}' || c == ']') {
      --depth;
    } else if (c == ',' && depth == 1) {
      expect_key = true;
    }
  }
  return keys;
}

}  // namespace komori::search::detail
