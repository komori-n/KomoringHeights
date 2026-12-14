#include "komori/search/core/search_core_diagnostics.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "komori/search/core/search_core_internal.hpp"
#include "komori/search/pv/certificate/interposition_certificate.hpp"
#include "komori/search/pv/fail_safe_pv.hpp"
#include "komori/search/pv/resolve/resolve_mate_candidates.hpp"
#include "komori/search/pv/resolve/resolve_mate_lookup.hpp"

namespace komori::search {

void TracePvRootReturn(SearchInfoReporter* reporter, const PvEnv& env, const Node& n, const char* function, int line) {
  if (!reporter || n.GetDepth() != 1 || !env.trace) {
    return;
  }
  reporter->DiagStream() << "pv return function=" << function << " line=" << line;
}

std::string FormatChangedSelectionLens(const std::vector<ResolveCandidate>& candidates, Move old_move, Move new_move) {
  const auto proven_len = [&](Move move) -> std::optional<MateLen> {
    const auto it = std::find_if(candidates.begin(), candidates.end(), [&](const ResolveCandidate& candidate) {
      return candidate.move == move && candidate.lookup.pn == 0;
    });
    if (it == candidates.end()) {
      return std::nullopt;
    }
    return it->lookup.len + 1;
  };
  const std::optional<MateLen> old_len = proven_len(old_move);
  const std::optional<MateLen> new_len = proven_len(new_move);
  std::ostringstream oss;
  oss << " old_len=";
  if (old_len) {
    oss << *old_len;
  } else {
    oss << "none";
  }
  oss << " new_len=";
  if (new_len) {
    oss << *new_len;
  } else {
    oss << "none";
  }
  const char* direction = "unknown";
  if (old_len && new_len) {
    direction = *new_len > *old_len ? "longer" : (*new_len < *old_len ? "shorter" : "equal");
  }
  oss << " direction=" << direction;
  return oss.str();
}

bool SearchCore::OutputTtDump(Node& n) {
  if (reporter_ == nullptr) {
    return false;
  }

  struct EntryDebugInfo {
    std::size_t scanned;
    tt::EntrySnapshot entry;
    tt::ProtectionGeneration protection_generation;
  };
  const auto collect_entries = [this](const Node& node) {
    std::vector<EntryDebugInfo> entries;
    tt_.ForEachEntry(node, [&](const tt::Context& context, const tt::EntrySnapshot& entry, std::size_t scanned) {
      entries.push_back(EntryDebugInfo{scanned, entry, context.protection_generation});
    });
    return entries;
  };
  const auto hand_relation_name = [](Hand current, Hand stored) {
    if (current == stored) {
      return "equal";
    }
    if (hand_is_equal_or_superior(current, stored)) {
      return "superior";
    }
    if (hand_is_equal_or_superior(stored, current)) {
      return "inferior";
    }
    return "other";
  };
  const auto entry_pv_move = [](const Node& node, const tt::EntrySnapshot& entry) -> std::optional<Move> {
    if (entry.PvMove16() == Move16{MOVE_NONE}) {
      return std::nullopt;
    }
    return node.Pos().to_move(entry.PvMove16());
  };
  const auto selected_move_from = [](const tt::SearchResult& result) -> std::optional<Move> {
    if (result.Pn() == 0 && result.GetProvenData().pv_move != MOVE_NONE) {
      return result.GetProvenData().pv_move;
    }
    return std::nullopt;
  };
  const auto output_entry = [&](const char* scope, Move move, Hand current_hand, const EntryDebugInfo& info) {
    auto stream = reporter_->RequestedStream();
    stream << "tt_dump entry scope=" << scope;
    if (move != MOVE_NONE) {
      stream << " move=" << move;
    }
    stream << " scanned=" << info.scanned << " hand=" << info.entry.GetHand()
           << " hand_relation=" << hand_relation_name(current_hand, info.entry.GetHand())
           << " protected=" << (info.entry.IsProtected(info.protection_generation) ? 1 : 0) << ' ' << info.entry;
  };

  const MovePicker move_picker{n};
  const auto parent_entries = collect_entries(n);
  const auto parent_lookup = tt_.Retrieve<LookupMode::kExactLen>(n);
  const auto strict_selected_move = selected_move_from(parent_lookup.result);

  auto session_storage = std::make_unique<PvConstructionSession>(*this);
  PvConstructionSession& session = *session_storage;
  std::vector<ResolveCandidate>& candidates = ResolveCandidates(n, session.scratch);
  LookupResolveCandidatesFromTt(n, candidates, session);

  std::optional<Move> parent_move;
  if (const auto parent_lookup = LookupBestEntry(n); parent_lookup && parent_lookup->pn == 0) {
    if (const auto parent_record = LookupExactParentRecord(n, parent_lookup->len)) {
      parent_move = parent_record->move;
    }
  }

  if (n.GetNodeType() == NodeType::kOrNode) {
    SortResolveCandidates(candidates, PreferTtPvOrCandidate);
  } else {
    SortResolveCandidates(candidates, PreferResolveMateAndCandidate);
  }

  std::optional<Move> selected_move;
  bool selected_from_parent_entry = false;
  if (parent_move) {
    const auto candidate = std::find_if(candidates.begin(), candidates.end(),
                                        [&](const ResolveCandidate& item) { return item.move == *parent_move; });
    if (candidate != candidates.end() && candidate->lookup.pn == 0) {
      selected_move = parent_move;
      selected_from_parent_entry = true;
    }
  }
  if (!selected_move) {
    const auto candidate = std::find_if(candidates.begin(), candidates.end(),
                                        [](const ResolveCandidate& item) { return item.lookup.pn == 0; });
    if (candidate != candidates.end()) {
      selected_move = candidate->move;
    }
  }

  const char* selection_source = !selected_move               ? "none"
                                 : selected_from_parent_entry ? "parent_entry"
                                                              : "candidate_order";
  reporter_->RequestedStream() << "tt_dump sfen " << n.Pos().sfen();
  {
    auto stream = reporter_->RequestedStream();
    stream << "tt_dump parent node_type=" << (n.GetNodeType() == NodeType::kOrNode ? "or" : "and")
           << " children=" << move_picker.size() << " entries=" << parent_entries.size() << " selected=";
    if (selected_move) {
      stream << *selected_move;
    } else {
      stream << "none";
    }
    stream << " selection_source=" << selection_source << " strict_selected=";
    if (strict_selected_move) {
      stream << *strict_selected_move;
    } else {
      stream << "none";
    }
    stream << " has_old_child=" << (parent_lookup.has_old_child ? 1 : 0) << " result=" << parent_lookup.result;
  }
  for (const auto& entry : parent_entries) {
    output_entry("parent", MOVE_NONE, n.OrHand(), entry);
  }

  bool selected_found = false;
  std::uint32_t index = 0;
  for (const ExtMove ext_move : move_picker) {
    const Move move = ext_move.move;
    const bool selected = selected_move == move;
    selected_found = selected_found || selected;
    std::size_t parent_entry_references = 0;
    for (const auto& entry : parent_entries) {
      if (entry_pv_move(n, entry.entry) == move) {
        ++parent_entry_references;
      }
    }

    const auto pv_candidate = std::find_if(candidates.begin(), candidates.end(),
                                           [&](const ResolveCandidate& item) { return item.move == move; });
    const auto move_scope = n.DoMoveScoped(move);
    const auto child_entries = collect_entries(n);
    const auto child_lookup = tt_.Retrieve<LookupMode::kExactLen>(n);

    {
      auto stream = reporter_->RequestedStream();
      stream << "tt_dump child index=" << index << " move=" << move << " selected=" << (selected ? 1 : 0)
             << " parent_entry_references=" << parent_entry_references << " entries=" << child_entries.size()
             << " has_old_child=" << (child_lookup.has_old_child ? 1 : 0);
      if (pv_candidate != candidates.end()) {
        const auto& lookup = pv_candidate->lookup;
        stream << " pv_rank=" << std::distance(candidates.begin(), pv_candidate) << " pv_pn=" << lookup.pn
               << " pv_dn=" << lookup.dn << " pv_len=" << lookup.len
               << " pv_num_not_used=" << static_cast<std::uint32_t>(lookup.unused)
               << " pv_effective_not_used=" << static_cast<std::uint32_t>(lookup.effective_unused)
               << " pv_resolved=" << (lookup.resolved ? 1 : 0) << " pv_in_tt=" << (lookup.in_tt ? 1 : 0);
      }
      stream << " result=" << child_lookup.result;
    }
    for (const auto& entry : child_entries) {
      output_entry("child", move, n.OrHand(), entry);
    }
    ++index;
  }
  reporter_->RequestedStream() << "tt_dump end children=" << move_picker.size()
                               << " selected_found=" << (selected_found ? 1 : 0);
  return true;
}

// p99 しきい値導入時点で超過している既存関数 (params=10)。分割は行わない。
// NOLINTNEXTLINE(readability-function-size)
void SearchCore::TracePvSelectionCandidate(Node& n,
                                           bool trace_enabled,
                                           const char* phase,
                                           std::uint64_t generation,
                                           const MateResolution& result,
                                           const MovesFromRoot& pv,
                                           bool valid,
                                           bool accepted,
                                           const std::optional<NodeValue>& previous) {
  if (!trace_enabled) {
    return;
  }
  auto stream = reporter_->DiagStream();
  stream << "pv selection phase=" << phase << " generation=" << generation
         << " node_type=" << (n.GetNodeType() == NodeType::kAndNode ? "and" : "or") << " depth=" << n.GetDepth()
         << " board_key=" << n.BoardKey() << " path_key=" << n.GetPathKey() << " current_hand=" << n.OrHand()
         << " proof_hand=" << result.update.hand << " pn=" << result.update.pn << " dn=" << result.update.dn
         << " repetition_start=" << result.update.repetition_start << " witness=" << result.has_witness
         << " update_len=" << result.update.len << " actual_len=" << pv.size()
         << " effective_not_used=" << static_cast<unsigned>(result.update.effective_unused) << " valid=" << valid
         << " accepted=" << accepted << " previous_len=" << (previous ? previous->len : MateLen::Zero())
         << " previous_effective_not_used=" << (previous ? static_cast<unsigned>(previous->effective_unused) : 0)
         << " moves=";
  for (const Move move : pv) {
    stream << move << ",";
  }
}

}  // namespace komori::search
