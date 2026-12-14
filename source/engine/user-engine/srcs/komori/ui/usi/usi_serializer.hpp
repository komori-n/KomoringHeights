#ifndef KOMORI_UI_USI_USI_SERIALIZER_HPP_
#define KOMORI_UI_USI_USI_SERIALIZER_HPP_

#include <functional>
#include <ostream>
#include <string>
#include <string_view>

#include "komori/search/report/engine_output_interface.hpp"
#include "komori/search/report/search_state.hpp"

namespace komori::ui::usi {

std::string ToUsiString(search::Score score);

/// ShogiDroidは最後のMultiPV行のdepthを全体表示へ流用するため、Androidだけ最善PVの値に揃える。
enum class MultiPvDepthMode { kPerPv, kBestPv };
#ifdef __ANDROID__
inline constexpr MultiPvDepthMode kPlatformMultiPvDepthMode = MultiPvDepthMode::kBestPv;
#else
inline constexpr MultiPvDepthMode kPlatformMultiPvDepthMode = MultiPvDepthMode::kPerPv;
#endif

class UsiSerializer : public search::EngineOutputInterface {
 public:
  explicit UsiSerializer(std::function<void(const std::string&)> fn,
                         MultiPvDepthMode depth_mode = kPlatformMultiPvDepthMode);

  void operator()(const search::SearchState& state, const search::MultiPVInfo& multi_pv) override;
  void operator()(const search::SearchState& state, std::string_view message) override;
  void OutputResult(const search::SearchState& state, MovesFromRootView pv) override;
  void SetMateSearch(bool is_mate_search) override;
  void OnSearchEnd();

 private:
  void Output(std::ostream& os, const search::SearchState& state);

  std::function<void(const std::string&)> fn_;
  std::string best_move_;
  bool is_mate_search_{false};
  MultiPvDepthMode depth_mode_;
};

}  // namespace komori::ui::usi

#endif  // KOMORI_UI_USI_USI_SERIALIZER_HPP_
