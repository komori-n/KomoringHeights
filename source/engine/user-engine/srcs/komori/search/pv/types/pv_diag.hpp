/**
 * @brief 手順構築の診断出力の受け口。出力先 (SearchInfoReporter) には依存しない。
 */
#ifndef KOMORI_SEARCH_PV_TYPES_PV_DIAG_HPP_
#define KOMORI_SEARCH_PV_TYPES_PV_DIAG_HPP_

#include <functional>
#include <sstream>
#include <string>

namespace komori::search {
/// 診断メッセージの出力先。空なら出力しない。
using PvDiagSink = std::function<void(const std::string&)>;

/// デストラクタで1メッセージを `PvDiagSink` へ送る一時ストリーム。コピー・ムーブさせない。
class PvDiagMessage : public std::ostringstream {
 public:
  explicit PvDiagMessage(const PvDiagSink& sink) : sink_{sink} {}
  PvDiagMessage(const PvDiagMessage&) = delete;
  PvDiagMessage& operator=(const PvDiagMessage&) = delete;
  PvDiagMessage(PvDiagMessage&&) = delete;
  PvDiagMessage& operator=(PvDiagMessage&&) = delete;
  ~PvDiagMessage() override {
    if (sink_) {
      sink_(str());
    }
  }

 private:
  const PvDiagSink& sink_;
};

}  // namespace komori::search

#endif  // KOMORI_SEARCH_PV_TYPES_PV_DIAG_HPP_
