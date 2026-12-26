#include "komori/search/pv/certificate/interposition_certificate.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "komori/search/pv/memo_exact_solver.hpp"
#include "komori/search/pv/resolve/resolve_mate_candidates.hpp"
#include "komori/search/pv/resolve/resolve_mate_lookup.hpp"
#include "komori/search/pv/types/witness_helpers.hpp"

namespace komori::search {
namespace {
/// 1回の確認の読みの上限。確かめるRの大半は4手と6手で、数百読みで決まる。
constexpr std::uint64_t kReturnRuleConfirmReadLimit = 4096;
}  // namespace

bool detail::ConfirmsReturnRuleUpper(Node& n, MateLen cap) {
  memo_exact::ExactSolver solver{kReturnRuleConfirmReadLimit, memo_exact::ExactSolver::Clock::time_point::max()};
  const bool within = solver.Within(n, static_cast<int>(cap.Len())).ok;
  // 入れ子を打ち切った読みは、詰みでも返却局面の値が決まっていないことがある。
  return within && !solver.Exhausted() && solver.Cutoffs() == 0;
}

std::optional<MateResolution> ComposePvRuleProjection(
    const Node& n,
    MateLen rule_upper,
    const std::vector<std::pair<Move, MateResolution>>& retained_children,
    bool invalid_drop_removed,
    std::optional<Move> completed_selection) {
  if (rule_upper < MateLen::Zero() || rule_upper >= MateLen::MaxLen()) {
    return std::nullopt;
  }
  if (retained_children.empty()) {
    if (n.GetNodeType() != NodeType::kAndNode || !n.Pos().in_check() || rule_upper != MateLen::Zero()) {
      return std::nullopt;
    }
    // 全除外のR0と実終端H0を区別する。softの表示採用は別のstrict検査で拒否する。
    const bool soft = MoveList<LEGAL_ALL>{n.Pos()}.size() != 0;
    return MakeTerminalResolution(MakeTerminalEntry(n, soft || invalid_drop_removed));
  }
  const auto usable_child = [&](const auto& child) {
    return child.second.has_witness && child.second.update.pn == 0 && child.second.update.dn == kInfinitePnDn &&
           child.second.update.repetition_start == kMaxDepthFromRoot && IsUsablePvMove(n, child.first);
  };
  if (n.GetNodeType() == NodeType::kOrNode) {
    if (retained_children.size() != 1) {
      return std::nullopt;
    }
    const auto& child = retained_children.front();
    if (!usable_child(child) || std::max(MateLen::Zero(), child.second.update.len + 1) != rule_upper) {
      return std::nullopt;
    }
    // ORは一つの完成子だけを合成する。並べ替え用candidate配列とorder keyは不要。
    LookupEntry lookup{};
    static_cast<NodeValue&>(lookup) = child.second.update;
    const auto update = MakeProvenOrNodeValue(n, child.first, lookup);
    if (!hand_is_equal_or_superior(n.OrHand(), update.hand)) {
      return std::nullopt;
    }
    const auto result = PrependPvWitness(n, update, child.first, child.second.witness);
    return result.has_witness ? std::optional{result} : std::nullopt;
  }
  std::vector<ResolveCandidate> candidates;
  candidates.reserve(retained_children.size());
  MateLen max_rule{MateLen::Zero()};
  for (const auto& child : retained_children) {
    if (!usable_child(child)) {
      return std::nullopt;
    }
    ResolveCandidate candidate{};
    candidate.move = child.first;
    candidate.move_order_key = ResolveMateMoveOrderKeyFor(n, child.first);
    static_cast<NodeValue&>(candidate.lookup) = child.second.update;
    candidate.witness = child.second.witness;
    candidate.has_witness = true;
    candidates.push_back(std::move(candidate));
    max_rule = std::max(max_rule, child.second.update.len + 1);
  }
  if (max_rule != rule_upper) {
    return std::nullopt;
  }
  SortResolveCandidates(candidates, PreferResolveMateAndCandidate);
  const auto preferred = std::find_if(candidates.begin(), candidates.end(), [&](const auto& child) {
    return completed_selection && child.move == *completed_selection &&
           child.lookup.len == candidates.front().lookup.len &&
           child.lookup.effective_unused == candidates.front().lookup.effective_unused;
  });
  // 完成Hの選択を等品質のRへ伝える。規則短縮/除外で非最大になった辺は従来選択へ戻す。
  if (preferred != candidates.end()) {
    std::iter_swap(candidates.begin(), preferred);
  }
  const auto hand = MakeAndProofHand(n, candidates, invalid_drop_removed);
  if (!hand || !hand_is_equal_or_superior(n.OrHand(), *hand)) {
    return std::nullopt;
  }
  const auto& child = candidates.front();
  const auto update = MakeAndNodeValue(n, child.lookup, *hand, rule_upper, invalid_drop_removed);
  const auto result = PrependPvWitness(n, update, child.move, child.witness);
  return result.has_witness ? std::optional{result} : std::nullopt;
}

// p99 しきい値導入時点で超過している既存関数 (statements=175)。分割は行わない。
// NOLINTNEXTLINE(readability-function-size)
std::optional<MateResolution> ReplayPvHandAdjustedActualProof(
    Node& n,
    const PvNodePtr<const PvProofCertificateNode>& source,
    PieceType correction,
    const std::function<bool()>& consume,
    PvActualHandAdjustedStatus& status,
    std::uint64_t read_limit,
    Depth depth_limit,
    const std::vector<std::pair<Key, Hand>>& ancestors,
    const std::vector<const PvProofCertificateNode*>& source_ancestors) {
  status = {};
  const Depth root_depth = n.GetDepth();
  auto active = ancestors;
  auto owners = source_ancestors;
  std::uint64_t workspace = 0;
  bool stopped = false;
  const auto fail = [&](const char* reason, Move move = MOVE_NONE) -> std::optional<MateResolution> {
    if (std::string_view{status.reason} == "unknown") {
      status.reason = PvMemoryBudget::LimitHit() ? "memory_cap" : reason;
      status.failed_context = WitnessContext(n);
      status.failed_move = move;
    }
    return std::nullopt;
  };
  const auto step = [&] {
    stopped = stopped || !consume || !consume();
    return !stopped && !PvMemoryBudget::LimitHit();
  };
  if (correction < PIECE_HAND_ZERO || correction >= PIECE_HAND_NB) {
    return fail("hand_adjusted_piece");
  }
  // graphの複製は作らず、全ANDのlookupと各階層の選択witnessだけを保持する。
  std::function<std::optional<MateResolution>(const PvNodePtr<const PvProofCertificateNode>&)> read;
  read = [&](const auto& proof) -> std::optional<MateResolution> {
    if (!step()) {
      return fail("stop");
    }
    if (status.reads >= read_limit) {
      return fail("node_cap");
    }
    ++status.reads;
    if (n.GetDepth() - root_depth >= depth_limit || n.GetDepth() >= kMaxDepthFromRoot) {
      return fail("depth_cap");
    }
    if (!proof) {
      return fail("hand_adjusted_source");
    }
    if (std::find(owners.begin(), owners.end(), proof.get()) != owners.end()) {
      return fail("proof_cycle");
    }
    auto expected = WitnessContext(n);
    Hand original_or = n.OrHand(), original_and = n.AndHand();
    if (!hand_exists(original_and, correction)) {
      return fail("hand_adjusted_hand");
    }
    add_hand(original_or, correction);
    if (original_or & HAND_BORROW_MASK) {
      return fail("hand_adjusted_hand");
    }
    sub_hand(original_and, correction);
    expected.or_hand = original_or;
    expected.and_hand = original_and;
    if (proof->Context() != expected) {
      return fail("hand_adjusted_context");
    }
    const auto state = std::make_pair(n.BoardKey(), n.OrHand());
    if (n.RepetitionStartOrInferior() || std::find(active.begin(), active.end(), state) != active.end()) {
      return fail("history");
    }
    const auto& update = proof->Update();
    if (update.pn != 0 || update.dn != kInfinitePnDn || update.repetition_start != kMaxDepthFromRoot ||
        !hand_is_equal_or_superior(original_or, update.hand)) {
      return fail("proof_metadata");
    }
    const auto legal = std::make_unique<const MoveList<LEGAL_ALL>>(n.Pos());
    const bool is_and = n.GetNodeType() == NodeType::kAndNode;
    if (is_and && !n.Pos().in_check()) {
      return fail("unchecked_and");
    }
    const std::uint64_t frame = sizeof(*legal) + 512 +
                                proof->Children().size() * (sizeof(ResolveCandidate) + sizeof(Move)) +
                                (static_cast<std::uint64_t>(depth_limit) + 1) * (sizeof(PvWitnessNode) + 32);
    constexpr std::uint64_t kWorkspaceLimit = 8ULL * 1024 * 1024;
    if (frame > kWorkspaceLimit - workspace) {
      return fail("hand_adjusted_workspace_cap");
    }
    workspace += frame;
    status.peak_workspace_bytes = std::max(status.peak_workspace_bytes, workspace);
    const auto release = Defer([&] { workspace -= frame; });
    if (is_and && legal->size() == 0) {
      if (!proof->Children().empty() || proof->Selected() != MOVE_NONE || update.len != MateLen::Zero() ||
          proof->NodeCount() != 1) {
        return fail("terminal");
      }
      return MakeTerminalResolution(MakeTerminalEntry(n, false));
    }
    if (is_and) {
      for (const Move move : *legal) {
        if (!step()) {
          return fail("stop");
        }
        if (std::none_of(proof->Children().begin(), proof->Children().end(),
                         [&](const auto& edge) { return edge.first == move; })) {
          status.source_responses = proof->Children().size();
          status.target_responses = legal->size();
          return fail("hand_adjusted_extra_response", move);
        }
      }
    }
    if ((is_and && proof->Children().size() != legal->size()) || (!is_and && proof->Children().size() != 1)) {
      return fail("coverage");
    }
    active.push_back(state);
    owners.push_back(proof.get());
    const auto forget = Defer([&] {
      active.pop_back();
      owners.pop_back();
    });
    std::vector<ResolveCandidate> candidates;
    candidates.reserve(proof->Children().size());
    std::vector<Move> seen;
    seen.reserve(proof->Children().size());
    std::optional<ResolveCandidate> best;
    MateLen height{MateLen::Zero()};
    std::optional<MateLen> source_selected_height;
    std::uint64_t count = 1;
    for (const auto& edge : proof->Children()) {
      if (!step()) {
        return fail("stop");
      }
      const Move move = edge.first;
      if (std::find(seen.begin(), seen.end(), move) != seen.end() || !legal->contains(move) ||
          (!is_and && (move != proof->Selected() || !n.Pos().gives_check(move))) ||
          n.RepetitionStartOrInferiorAfter(move)) {
        return fail("legal_or_history", move);
      }
      seen.push_back(move);
      std::optional<MateResolution> child;
      {
        const auto scope = n.DoMoveScoped(move);
        child = read(edge.second);
      }
      if (!child) {
        return std::nullopt;
      }
      if (edge.second->NodeCount() > read_limit - std::min(read_limit, count)) {
        return fail("node_cap");
      }
      count += edge.second->NodeCount();
      height = std::max(height, child->update.len + 1);
      if (move == proof->Selected()) {
        source_selected_height = child->update.len + 1;
      }
      ResolveCandidate candidate{};
      candidate.move = move;
      candidate.move_order_key = ResolveMateMoveOrderKeyFor(n, move);
      static_cast<NodeValue&>(candidate.lookup) = child->update;
      candidate.has_witness = true;
      if (!best || PreferResolveMateAndCandidate(candidate, *best)) {
        candidate.witness = child->witness;
        best = candidate;
        candidate.witness.reset();
      }
      candidates.push_back(candidate);
    }
    if (!best || count != proof->NodeCount() || height != update.len || !source_selected_height ||
        *source_selected_height != height) {
      return fail("height");
    }
    if (!step()) {
      return fail("stop");
    }
    if (!is_and) {
      const auto composed = MakeProvenOrNodeValue(n, best->move, best->lookup);
      if (!hand_is_equal_or_superior(n.OrHand(), composed.hand)) {
        return fail("hand_adjusted_hand");
      }
      return PrependPvWitness(n, composed, best->move, best->witness);
    }
    const auto hand = MakeAndProofHand(n, candidates, false);
    if (!hand || !hand_is_equal_or_superior(n.OrHand(), *hand)) {
      return fail("hand_adjusted_hand");
    }
    const auto composed = MakeAndNodeValue(n, best->lookup, *hand, height, false);
    return PrependPvWitness(n, composed, best->move, best->witness);
  };
  auto result = read(source);
  if (result && step()) {
    status.reason = "certified";
  } else {
    if (result) {
      fail("stop");
    }
    result.reset();
  }
  return result;
}

std::shared_ptr<const PvHandAdjustedActualProof> RecordPvHandAdjustedActualProof(
    Node& native,
    const PvNodePtr<const PvProofCertificateNode>& source,
    PieceType correction,
    MateLen cap,
    const std::function<bool()>& consume,
    PvActualHandAdjustedStatus& status,
    std::uint64_t read_limit,
    Depth depth_limit) {
  status = {};
  if (!source || native.GetNodeType() != NodeType::kAndNode || source->Context() != WitnessContext(native) ||
      correction < PIECE_HAND_ZERO || correction >= PIECE_HAND_NB || !hand_exists(native.OrHand(), correction)) {
    status.reason = "hand_adjusted_reference";
    return nullptr;
  }
  if (source->Update().len > cap) {
    status.reason = "hand_adjusted_above_comparison";
    return nullptr;
  }
  auto adjusted_and = native.AndHand();
  add_hand(adjusted_and, correction);
  if (adjusted_and & HAND_BORROW_MASK) {
    status.reason = "hand_adjusted_hand";
    return nullptr;
  }
  const auto restore = StealHandScoped(native, correction);
  const auto projected =
      ReplayPvHandAdjustedActualProof(native, source, correction, consume, status, read_limit, depth_limit);
  if (!projected || projected->update.len > cap) {
    return nullptr;
  }
  auto result = MakePvMemoryOwned<PvHandAdjustedActualProof>(sizeof(PvHandAdjustedActualProof) + 96 + 512 +
                                                             2 * native.MovesFromStart().size() * sizeof(Move));
  if (!result) {
    status.reason = "memory_cap";
    return nullptr;
  }
  result->source = source;
  result->target = WitnessContext(native);
  result->sfen = native.Pos().sfen();
  result->history.assign(native.MovesFromStart().begin(), native.MovesFromStart().end());
  result->correction = correction;
  result->projection = *projected;
  return result;
}

bool SamePvRuleProjection(const MateResolution& proposed,
                          const MateResolution& composed,
                          const std::function<bool()>& consume_chain) {
  const auto same = [](const auto& a, const auto& b) {
    return a.hand == b.hand && a.len == b.len && a.unused == b.unused && a.effective_unused == b.effective_unused &&
           a.pn == b.pn && a.dn == b.dn && a.repetition_start == b.repetition_start;
  };
  if (!proposed.has_witness || !composed.has_witness || !same(proposed.update, composed.update) ||
      static_cast<bool>(proposed.witness) != static_cast<bool>(composed.witness)) {
    return false;
  }
  if (!proposed.witness) {
    return true;
  }
  if (!consume_chain) {
    return !proposed.witness->Repair() && same(proposed.witness->Update(), composed.witness->Update()) &&
           proposed.witness->Context() == composed.witness->Context() &&
           proposed.witness->GetMove() == composed.witness->GetMove() &&
           proposed.witness->Next() == composed.witness->Next();
  }
  // 全Hから新規に再合成したkActualだけ。各着手の全context/metadataを有界・停止付きで比較する。
  auto a = proposed.witness;
  auto b = composed.witness;
  std::size_t count = 0;
  for (; a && b; a = a->Next(), b = b->Next()) {
    if (count++ >= static_cast<std::size_t>(kMaxDepthFromRoot) || !consume_chain() || a->Repair() ||
        !same(a->Update(), b->Update()) || a->Context() != b->Context() || a->GetMove() != b->GetMove()) {
      return false;
    }
  }
  return !a && !b;
}

}  // namespace komori::search
