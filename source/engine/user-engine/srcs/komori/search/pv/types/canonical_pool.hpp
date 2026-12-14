#ifndef KOMORI_SEARCH_PV_TYPES_CANONICAL_POOL_HPP_
#define KOMORI_SEARCH_PV_TYPES_CANONICAL_POOL_HPP_

#include <cstdint>
#include <memory>
#include <string>

#include "komori/search/pv/budget/node_handle.hpp"

namespace komori::search {
// 非所有getterはcounterを変更しない。lookup/retain/releaseのlock回数は別々に読む。
struct PvCanonicalPoolMetrics {
  std::uint64_t lookup_locks{}, retain_locks{}, release_locks{}, allocation_locks{}, recycle_locks{};
  std::uint64_t live_nodes{}, retiring_nodes{}, chunks{}, reserved_bytes{}, external_handles{}, returned_chunks{};
};

// ConstructPvのmemory scope内だけ有効。入れ子は同じbudget/ownerを使う。
class PvCanonicalPoolScope {
 public:
  PvCanonicalPoolScope();
  ~PvCanonicalPoolScope();
  bool Ready() const { return ready_; }
  PvCanonicalPoolScope(const PvCanonicalPoolScope&) = delete;
  PvCanonicalPoolScope& operator=(const PvCanonicalPoolScope&) = delete;

 private:
  std::shared_ptr<PvNodeOwner> previous_, current_;
  bool ready_{true};
};
class PvCompletedState;
struct PvSelectionRepair;
// 完成W値を凍結する。H認証は行わず、scope外/異ownerのnextはRaw所有で保持する。
PvNodePtr<const PvWitnessNode> MakePvCanonicalWitness(PvCompletedState state,
                                                      const PvNodePtr<const PvWitnessNode>& next,
                                                      std::shared_ptr<const PvSelectionRepair> repair = {});
PvCanonicalPoolMetrics PvCurrentCanonicalPoolMetrics();
std::string PvCanonicalPoolSummary();
}  // namespace komori::search
#endif  // KOMORI_SEARCH_PV_TYPES_CANONICAL_POOL_HPP_
