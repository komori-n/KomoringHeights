#ifndef KOMORI_SEARCH_EXPANSION_EXPANSION_RECORD_HPP_
#define KOMORI_SEARCH_EXPANSION_EXPANSION_RECORD_HPP_

#include "komori/search/expansion/local_expansion.hpp"
#include "komori/shogi/move_picker.hpp"

namespace komori::search {

/// MovePicker と LocalExpansion を組で保持し、スタックを圧迫せずに 1 局面分の展開を確保する補助クラス。
class ExpansionRecord {
 public:
  template <LookupMode S = LookupMode::kRelaxed>
  ExpansionRecord(tt::TranspositionTable& tt,
                  const Node& n,
                  VisitState visit_state,
                  MateLen len,
                  LookupModeTag<S> strategy = {},
                  const void* result_overlay_context = nullptr,
                  LocalExpansion::ResultOverlay result_overlay = nullptr,
                  bool overlay_proven_only = false)
      : mp_{n}, expansion_{strategy,       ToSpan(mp_),        tt, n, visit_state, len, result_overlay_context,
                           result_overlay, overlay_proven_only} {}

  ExpansionRecord(const ExpansionRecord&) = delete;
  ExpansionRecord& operator=(const ExpansionRecord&) = delete;
  ExpansionRecord(ExpansionRecord&&) = delete;
  ExpansionRecord& operator=(ExpansionRecord&&) = delete;
  ~ExpansionRecord() = default;

  LocalExpansion& GetExpansion() { return expansion_; }

 private:
  MovePicker mp_;
  LocalExpansion expansion_;
};

}  // namespace komori::search

#endif  // KOMORI_SEARCH_EXPANSION_EXPANSION_RECORD_HPP_
