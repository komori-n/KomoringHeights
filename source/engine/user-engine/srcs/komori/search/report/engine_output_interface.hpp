#ifndef KOMORI_SEARCH_REPORT_ENGINE_OUTPUT_INTERFACE_HPP_
#define KOMORI_SEARCH_REPORT_ENGINE_OUTPUT_INTERFACE_HPP_

#include <sstream>

#include "komori/search/report/search_state.hpp"

namespace komori::search {
class EngineOutputInterface {
 public:
  EngineOutputInterface() = default;
  EngineOutputInterface(const EngineOutputInterface&) = delete;
  EngineOutputInterface& operator=(const EngineOutputInterface&) = delete;
  EngineOutputInterface(EngineOutputInterface&&) = delete;
  EngineOutputInterface& operator=(EngineOutputInterface&&) = delete;
  virtual ~EngineOutputInterface() = default;

  virtual void operator()(const SearchState& state, const MultiPVInfo& multi_pv) = 0;

  virtual void operator()(const SearchState& state, std::string_view message) = 0;

  virtual void OutputResult(const SearchState& state, MovesFromRootView pv) = 0;

  virtual void SetMateSearch(bool is_mate_search) = 0;
};

/// デストラクト時に溜めた文字列を `output` へ送る `std::ostringstream` 派生ストリーム。
// デストラクタ送信を行う一時ストリームであり、コピー・ムーブさせない。
class MessageStream : public std::ostringstream {  // NOLINT(cppcoreguidelines-special-member-functions)
 public:
  MessageStream(EngineOutputInterface* output, const SearchState& state) : output_{output}, state_{state} {}
  ~MessageStream() override {
    if (output_) {
      output_->operator()(state_, str());
    }
  }

 private:
  EngineOutputInterface* output_;
  SearchState state_;
};

/// 内部診断用のストリーム。`output` が null のとき rdbuf を持たず badbit のままになり、整形も蓄積も行わない。
class DiagMessageStream : public std::ostream {
 public:
  DiagMessageStream(const DiagMessageStream&) = delete;
  DiagMessageStream& operator=(const DiagMessageStream&) = delete;
  DiagMessageStream(DiagMessageStream&&) = delete;
  DiagMessageStream& operator=(DiagMessageStream&&) = delete;

  DiagMessageStream(EngineOutputInterface* output, const SearchState& state)
      : std::ostream{nullptr}, output_{output}, state_{state} {
    if (output_) {
      rdbuf(&buffer_);
    }
  }
  ~DiagMessageStream() override {
    if (output_) {
      output_->operator()(state_, buffer_.str());
    }
  }

 private:
  EngineOutputInterface* output_;
  SearchState state_;
  std::stringbuf buffer_;
};
}  // namespace komori::search

#endif  // KOMORI_SEARCH_REPORT_ENGINE_OUTPUT_INTERFACE_HPP_
