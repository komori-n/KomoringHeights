#ifndef KOMORI_UI_USI_USER_COMMAND_OPTIONS_HPP_
#define KOMORI_UI_USI_USER_COMMAND_OPTIONS_HPP_

#include <cstdint>
#include <limits>
#include <sstream>
#include <string>

// 10 は USI 文字列との 10 進変換の基数として用いる。
// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers)
namespace komori::ui::usi {

struct Mate1ScanOption {
  std::uint32_t show = 20;
  bool dump_legal = false;
};

inline bool ParseUnsignedDecimal(const std::string& text, std::uint64_t max_value, std::uint64_t* out) {
  if (text.empty()) {
    return false;
  }

  std::uint64_t value = 0;
  for (const char ch : text) {
    if (ch < '0' || ch > '9') {
      return false;
    }
    const auto digit = static_cast<std::uint64_t>(ch - '0');
    if (value > (max_value - digit) / 10) {
      return false;
    }
    value = value * 10 + digit;
  }

  *out = value;
  return true;
}

inline bool ParseU32(const std::string& text, std::uint32_t* out) {
  std::uint64_t value = 0;
  if (!ParseUnsignedDecimal(text, std::numeric_limits<std::uint32_t>::max(), &value)) {
    return false;
  }
  *out = static_cast<std::uint32_t>(value);
  return true;
}

inline bool ParseBool(const std::string& text, bool* out) {
  if (text == "0" || text == "false") {
    *out = false;
    return true;
  }
  if (text == "1" || text == "true") {
    *out = true;
    return true;
  }
  return false;
}

struct PvReplayOption {
  std::string path;
  bool diagnostics{false};
  bool final_continuation{false};
};

inline bool ParsePvReplayOption(std::istringstream& is, PvReplayOption& option, std::string& error) {
  if (!(is >> option.path)) {
    error = "missing fixture path";
    return false;
  }
  std::string mode;
  if (!(is >> mode)) {
    return true;
  }
  if (mode == "final") {
    if (is >> mode) {
      error = "unexpected trailing argument";
      return false;
    }
    option.final_continuation = true;
    return true;
  }
  if (mode != "diagnostics") {
    error = "expected diagnostics or final";
    return false;
  }
  option.diagnostics = true;
  std::string override;
  if (!(is >> override)) {
    return true;
  }
  // `diagnostics final` は go mate で保存した pre-PV fixture の根の短縮（2回目の ConstructPv）まで再生する。
  if (override != "final") {
    error = "expected final";
    return false;
  }
  option.final_continuation = true;
  if (is >> mode) {
    error = "unexpected trailing argument";
    return false;
  }
  return true;
}

inline bool ParseMate1ScanOption(std::istringstream& is, Mate1ScanOption& option, std::string& error) {
  std::string key;
  while (is >> key) {
    std::string value;
    if (!(is >> value)) {
      error = "missing value for " + key;
      return false;
    }

    if (key == "show") {
      if (!ParseU32(value, &option.show)) {
        error = "invalid show";
        return false;
      }
    } else if (key == "dump_legal") {
      if (!ParseBool(value, &option.dump_legal)) {
        error = "invalid dump_legal";
        return false;
      }
    } else {
      error = "unknown option " + key;
      return false;
    }
  }
  return true;
}

}  // namespace komori::ui::usi
// NOLINTEND(cppcoreguidelines-avoid-magic-numbers)

#endif  // KOMORI_UI_USI_USER_COMMAND_OPTIONS_HPP_
