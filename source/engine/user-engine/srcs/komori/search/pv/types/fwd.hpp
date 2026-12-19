/**
 * @brief PV型の前方宣言。
 */
#ifndef KOMORI_SEARCH_PV_TYPES_FWD_HPP_
#define KOMORI_SEARCH_PV_TYPES_FWD_HPP_

#include <cstdint>
#include <memory>

namespace komori::search {
class SearchCore;
class CertifiedStage;
class RefineStage;
struct ResolveCandidate;
struct PvConstructionSession;
struct ConstructPvFrame;
struct RefinementEntryState;
struct MemoExactProbeSnapshot;
struct PvConstructionScopes;
struct RefinementIteration;
struct RefinementCandidateVerdict;
enum class RefinementFlow;
class PvVirtualProofLedger;
struct PvRuleProofNode;
struct PvRestoringLoopHistory;
class PvCompletedOwnerReceipt;
class PvLengthFirstReceipt;
class PvOrdinaryRuleResult;
using PvCompletedOwnerSession = std::shared_ptr<const std::uint8_t>;
struct PvOneLevelStatus;

}  // namespace komori::search

#endif  // KOMORI_SEARCH_PV_TYPES_FWD_HPP_
