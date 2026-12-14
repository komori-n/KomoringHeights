/**
 * @brief PV選択済み防御の再監査。完成Hと全応手比較で選択を再認証する。
 */
#ifndef KOMORI_SEARCH_PV_REPAIR_DEFENSE_AUDIT_HPP_
#define KOMORI_SEARCH_PV_REPAIR_DEFENSE_AUDIT_HPP_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string_view>
#include <vector>

#include "komori/search/pv/types/certificate.hpp"
#include "komori/search/pv/types/repair_state.hpp"
#include "komori/search/pv/types/request_and_value.hpp"

namespace komori::search {
/// lookupは既存readerで認証済みの証明だけを返す。入口metadataだけでは全AND認証にならない。
/// 旧AND応手の同履歴完成H/R短縮を再比較hintとする。採用認証は行わない。
/// completed_rule_lookupは同context/実履歴で認証済みのstrict所有Rだけを返す。
/// shortened_hintは通常TTの取得hint。再比較だけを許可し、採用証明にはしない。
bool HasShortenedPvSelectedDefense(
    Node& n,
    const MateResolution& retained,
    const std::function<std::optional<PvProofCertificate>(const Node&, MateLen)>& completed_lookup,
    const std::function<bool()>& consume,
    const std::function<bool(const Node&, MateLen)>& completed_rule_lookup = {},
    const std::function<bool(const Node&, MateLen)>& shortened_hint = {});

/// 同じ地点への別の合法応手があれば、TT値に依存せず探索上限を緩める。
bool HasOtherLegalDefenseToSquare(const Node& node, Move chosen);

/// 終端まで同じ有限witnessの選択済み防御を深い順に再読する。完成Hは再比較hintだけ。
bool CompleteSamePvSelectedDefenses(
    Node& n,
    const MateResolution& candidate,
    const MateResolution& previous,
    const std::function<std::optional<PvProofCertificate>(const Node&, MateLen)>& completed_lookup,
    const std::function<bool()>& should_stop);

/// 選択再監査だけで使う完成Hの旧防御上界。新探索のhintやTTの証明へ合成しない。
bool ApplyCompletedPvDefenseUpperBound(Node& parent,
                                       Move defense,
                                       LookupEntry& lookup,
                                       const PvProofCertificate& completed,
                                       MateLen chosen_len,
                                       const std::function<bool()>& consume);

bool AuditCertifiedPvReselection(
    Node& n,
    MateResolution& candidate,
    const MateResolution& previous,
    const std::function<std::optional<PvProofCertificate>(const Node&, MateLen)>& completed_lookup,
    const std::function<bool(Node&, Move, MateLen, Move, const PvProofCertificate&)>& confirm_selection,
    const std::function<bool()>& should_stop);

}  // namespace komori::search

#endif  // KOMORI_SEARCH_PV_REPAIR_DEFENSE_AUDIT_HPP_
