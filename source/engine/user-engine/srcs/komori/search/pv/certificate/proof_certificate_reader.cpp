#include "komori/search/pv/certificate/proof_certificate_reader.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "komori/search/pv/budget/work_budget.hpp"
#include "komori/search/pv/certificate/proof_certificate_factory.hpp"
#include "komori/search/pv/certificate/virtual_proof_ledger.hpp"
#include "komori/search/pv/resolve/resolve_mate_candidates.hpp"
#include "komori/search/pv/resolve/resolve_mate_lookup.hpp"
#include "komori/search/pv/rule/validation.hpp"
#include "komori/search/pv/types/witness_helpers.hpp"

namespace komori::search {
namespace {
using PositionKeys = std::pair<Key, Key>;

/// reader の根までの棋譜で3回現れた局面。Node の千日手履歴は探索の根より前を持たないため別に集める。
/// reader の手順内での再登場は Node の履歴が落とすので、次に現れれば4回目の千日手になる。
std::vector<PositionKeys> ThreefoldBeforeRead(const Position& pos) {
  std::map<PositionKeys, int> counts;
  for (const auto* state = pos.state(); state; state = state->previous) {
    ++counts[{state->board_key(), state->hand_key()}];
  }
  std::vector<PositionKeys> keys;
  for (const auto& [key, count] : counts) {
    if (count >= 3) {
      keys.push_back(key);
    }
  }
  return keys;
}

bool ReachesFourfold(Position& pos, Move move, const std::vector<PositionKeys>& threefold) {
  if (threefold.empty()) {
    return false;
  }
  StateInfo state;
  pos.do_move(move, state);
  const PositionKeys after{pos.state()->board_key(), pos.state()->hand_key()};
  pos.undo_move(move);
  return std::find(threefold.begin(), threefold.end(), after) != threefold.end();
}
}  // namespace

bool HasCompletedPvProofRootContract(const Node& n,
                                     const PvProofCertificate& proof,
                                     MateLen max_len,
                                     std::optional<Move> forced,
                                     std::uint64_t logical_node_limit) {
  if (!proof.root || !proof.root->PvMemoryReady() || !proof.resolution.has_witness || proof.root->NodeCount() == 0 ||
      proof.root->NodeCount() > logical_node_limit || proof.root->Context() != WitnessContext(n)) {
    return false;
  }
  const auto& root = *proof.root;
  const auto same_metadata = [](const NodeValue& a, const NodeValue& b) {
    return a.hand == b.hand && a.len == b.len && a.unused == b.unused && a.effective_unused == b.effective_unused &&
           a.pn == b.pn && a.dn == b.dn && a.repetition_start == b.repetition_start;
  };
  if (!same_metadata(root.Update(), proof.resolution.update) || root.Update().pn != 0 ||
      root.Update().dn != kInfinitePnDn || root.Update().repetition_start != kMaxDepthFromRoot ||
      root.Update().len < MateLen::Zero() || root.Update().len >= MateLen::MaxLen() || root.Update().len > max_len ||
      !hand_is_equal_or_superior(n.OrHand(), root.Update().hand) || (forced && root.Selected() != *forced) ||
      root.Witness() != proof.resolution.witness) {
    return false;
  }
  // 駒余りのある証明も完成証明として受け付ける。
  if (root.Update().len == MateLen::Zero()) {
    return root.NodeCount() == 1 && !root.Witness() && root.Selected() == MOVE_NONE && root.Children().empty() &&
           n.GetNodeType() == NodeType::kAndNode && n.Pos().in_check();
  }
  return root.Witness() && root.Witness()->Context() == root.Context() &&
         root.Witness()->GetMove() == root.Selected() && root.Selected() != MOVE_NONE &&
         same_metadata(root.Witness()->Update(), root.Update());
}

bool CanRetryShortenedDefense(const PvProofCertificateReadStatus& status,
                              const PvProofCertificateReadDiagnostics& diagnostics) {
  if (status.stop_hit || status.stops.Has(PvStopReason::kCertificateReads) ||
      status.stops.Has(PvStopReason::kCertificateLogical) || diagnostics.nonrecoverable_rejection ||
      std::string_view{status.capacity_reason} != "none") {
    return false;
  }
  const std::string_view reason{status.reason};
  return reason == "unknown_guide" || reason == "upper_cap";
}

namespace {
using CertificateRoot = PvNodePtr<const PvProofCertificateNode>;
using ReadResult = std::optional<PvProofCertificate>;

bool Contains(const std::vector<Move>& moves, Move move) {
  return std::find(moves.begin(), moves.end(), move) != moves.end();
}

/// ReadBoundedPvProofCertificate の1回の読取り。再帰の全節点が同じ Node を動かし、読取り数・停止・容量を共有する。
/// OR は guide と代替の攻めから最短の完成証明を選び、AND は全応手の完成証明を合成する。
struct BoundedProofReader {
  Node& n;
  const std::function<std::optional<Move>(const Node&)>& guide;
  const std::function<bool()>& consume_input;
  PvProofCertificateReadStatus& status;
  PvProofCertificateReadDiagnostics* diagnostics;
  const std::uint64_t node_limit;
  const Depth depth_limit;
  const Depth root_depth;
  MateLen diagnostic_remaining;
  const std::vector<PositionKeys> threefold;
  std::uint64_t reads{};
  std::map<PvWitnessContext, std::uint64_t> context_visits{};
  std::vector<PvProofCertificateGuideStep> active_guides{};
  bool rejection_observed{false};
  std::unordered_set<PvValidationState, PvValidationStateHash> active{};

  ReadResult Run(MateLen upper_bound, std::optional<Move> forced_root_move) {
    auto resolution = Read(upper_bound, forced_root_move);
    if (PvMemoryBudget::LimitHit()) {
      return Reject("memory_cap");
    }
    if (!resolution) {
      return std::nullopt;
    }
    if (!Consume()) {
      return Reject("stop");
    }
    if (PvMemoryBudget::LimitHit()) {
      return Reject("memory_cap");
    }
    if (resolution->resolution.update.len > upper_bound) {
      return Reject("upper_cap");
    }
    status.reason = "certified";
    status.capacity_reason = "none";
    status.failed_logical_nodes = 0;
    status.context = {};
    resolution->reads = reads;
    if (!HasCompletedPvProofRootContract(n, *resolution, upper_bound, forced_root_move, node_limit)) {
      status.reason = "root_contract";
      return std::nullopt;
    }
    return resolution;
  }

 private:
  /// snapshot中断はreader全体でラッチする。既所有Hの遅延再利用にも同じ停止を適用する。
  bool Consume() const { return !(diagnostics && diagnostics->and_response_hint_stopped) && consume_input(); }

  /// 最初に観測した容量の理由だけを残す。設定したら true。
  bool NoteCapacityReason(const char* reason) {
    if (status.capacity_reason != std::string_view{"none"}) {
      return false;
    }
    status.capacity_reason = reason;
    return true;
  }

  ReadResult Reject(const char* reason) {
    if (PvMemoryBudget::LimitHit()) {
      reason = "memory_cap";
      status.capacity_reason = "memory_cap";
    }
    if (diagnostics && std::string_view{reason} != "unknown_guide" && std::string_view{reason} != "upper_cap") {
      diagnostics->nonrecoverable_rejection = true;
    }
    if (!rejection_observed && diagnostics && diagnostics->on_first_reject) {
      rejection_observed = true;
      diagnostics->on_first_reject(n, diagnostic_remaining, reason, active_guides);
    }
    if (reason == std::string_view{"stop"}) {
      status.stop_hit = true;
    }
    if (status.reason == std::string_view{"unknown"}) {
      status.reason = reason;
      status.context = WitnessContext(n);
    }
    return std::nullopt;
  }

  ReadResult Finish(MateResolution resolution, PvProofCertificateFactory::Children children) {
    if (PvMemoryBudget::LimitHit()) {
      status.capacity_reason = "memory_cap";
    }
    if (!resolution.has_witness || (resolution.update.len != MateLen::Zero() && !resolution.witness)) {
      return Reject(PvMemoryBudget::LimitHit() ? "memory_cap" : "missing_witness");
    }
    std::uint64_t node_count = 1;
    for (const auto& child : children.View()) {
      node_count += child.second->NodeCount();
    }
    if (node_count > node_limit) {
      status.stops.Set(PvStopReason::kCertificateLogical);
      if (NoteCapacityReason("logical_nodes")) {
        status.failed_logical_nodes = node_count;
      }
      return Reject("node_cap");  // 再利用した木も含めた論理全AND証明の総容量を維持する。
    }
    if (diagnostics && diagnostics->fresh_certificate_nodes >= diagnostics->fresh_node_limit) {
      NoteCapacityReason("fresh_nodes");
      return Reject("node_cap");
    }
    if (!PvWorkBudget::FreshHScope::ReserveOne()) {
      NoteCapacityReason("fresh_nodes");
      return Reject("node_cap");
    }
    if (diagnostics) {
      ++diagnostics->fresh_certificate_nodes;
    }
    const auto packed = PvCompletedState::TryPack(WitnessContext(n), resolution.update,
                                                  resolution.witness ? resolution.witness->GetMove() : MOVE_NONE);
    if (!packed) {
      return Reject("nonfinal_update");
    }
    auto retained = PvProofCertificateFactory::Build(*packed, std::move(children), resolution.witness, node_count);
    if (!retained) {
      status.capacity_reason = "memory_cap";
      return Reject("memory_cap");
    }
    if (diagnostics && diagnostics->on_completed && !diagnostics->on_completed(n, retained)) {
      return Reject("stop");
    }
    return PvProofCertificate{std::move(resolution), 0, std::move(retained)};
  }

  ReadResult Read(MateLen remaining, std::optional<Move> forced) {
    if (PvMemoryBudget::LimitHit()) {
      return Reject("memory_cap");
    }
    const auto previous_remaining = diagnostic_remaining;
    diagnostic_remaining = remaining;
    const auto restore_remaining = Defer([&] { diagnostic_remaining = previous_remaining; });
    if (reads >= node_limit) {
      status.stops.Set(PvStopReason::kCertificateReads);
      NoteCapacityReason("read_limit");
      return Reject("node_cap");
    }
    if (n.GetDepth() - root_depth >= depth_limit || n.GetDepth() >= kMaxDepthFromRoot) {
      return Reject("depth_cap");
    }
    if (!Consume()) {
      return Reject("stop");
    }
    if (!PvWorkBudget::ReadScope::Consume()) {
      return Reject("shared_read_cap");
    }
    ++reads;
    if (diagnostics && diagnostics->collect_duplicate_context_reads && context_visits[WitnessContext(n)]++ > 0) {
      ++diagnostics->duplicate_context_reads;
    }
    const PvValidationState context{n.BoardKey(), n.OrHand()};
    if (!active.insert(context).second) {
      return Reject("cycle");
    }
    const auto forget = Defer([&] { active.erase(context); });
    const bool compare_reuse = diagnostics && diagnostics->compare_reuse_after_guide;
    if (auto reused = compare_reuse ? ReuseBeforeGuide(remaining, forced) : TryReuse(remaining, forced)) {
      return reused;
    }
    auto original = Reconstruct(remaining, forced);
    if (PvMemoryBudget::LimitHit()) {
      return Reject("memory_cap");
    }
    if (compare_reuse) {
      if (auto reused = ReuseAfterGuide(remaining, forced, original)) {
        return reused;
      }
    }
    return original;
  }

  ReadResult TryReuse(MateLen remaining, std::optional<Move> forced) {
    if (PvMemoryBudget::LimitHit()) {
      return Reject("memory_cap");
    }
    // 保持証明の節点は局面を持たず、root 以前との千日手を照合できない。
    if (!diagnostics || !diagnostics->certified_reuse || !threefold.empty()) {
      return std::nullopt;
    }
    const auto proof = diagnostics->certified_reuse(n, remaining);
    if (!proof) {
      return std::nullopt;
    }
    PvProofCertificate retained{MateResolution{proof->Update(), proof->Witness(), true, nullptr}, 0, proof};
    const bool compatible = HasCompletedPvProofRootContract(n, retained, remaining, forced, node_limit);
    if (compatible && ScanReused(proof.get(), *proof) && Consume() && !PvMemoryBudget::LimitHit()) {
      diagnostics->reused_logical_nodes += proof->NodeCount();
      return retained;
    }
    if (PvMemoryBudget::LimitHit()) {
      return Reject("memory_cap");
    }
    if (!Consume()) {
      return Reject("stop");
    }
    return std::nullopt;
  }

  /// root 以外の全保持 node を現在 active ancestors に照合し、同じ累積予算へ課金する。
  bool ScanReused(const PvProofCertificateNode* root, const PvProofCertificateNode& item) {
    if (PvMemoryBudget::LimitHit() || !Consume() || PvMemoryBudget::LimitHit()) {
      return false;
    }
    ++diagnostics->reuse_scan_nodes;
    if (item.Context()[4] < static_cast<std::uint64_t>(n.GetDepth()) ||
        item.Context()[4] - root_depth >= static_cast<std::uint64_t>(depth_limit) ||
        item.Context()[4] >= kMaxDepthFromRoot) {
      return false;
    }
    const PvValidationState cycle{item.Context()[0], static_cast<Hand>(item.Context()[2])};
    if (&item != root && active.find(cycle) != active.end()) {
      return false;
    }
    for (const auto& child : item.Children()) {
      if (!ScanReused(root, *child.second)) {
        return false;
      }
    }
    return true;
  }

  bool PrefersCertifiedRule(const CertificateRoot& retained) const {
    return retained && diagnostics->prefer_certified_rule && diagnostics->prefer_certified_rule(n, retained);
  }

  /// 目標達成済み・駒余り0のHは、新たに同長graphを作る前に共有する。
  /// TryReuseの元context/全祖先/全節点stop・容量検査は全て維持する。
  ReadResult ReuseBeforeGuide(MateLen remaining, std::optional<Move> forced) {
    if (!diagnostics->reuse_max_len || !diagnostics->certified_reuse) {
      return std::nullopt;
    }
    const auto max_len = diagnostics->reuse_max_len(n);
    const auto retained = max_len ? diagnostics->certified_reuse(n, remaining) : nullptr;
    const bool rule_preferred = PrefersCertifiedRule(retained);
    if (max_len && retained && retained->Update().len <= remaining &&
        ((retained->Update().len <= *max_len && retained->Update().effective_unused == 0) || rule_preferred)) {
      return TryReuse(remaining, forced);
    }
    return std::nullopt;
  }

  ReadResult ReuseAfterGuide(MateLen remaining, std::optional<Move> forced, const ReadResult& original) {
    if (!diagnostics->certified_reuse) {
      return std::nullopt;
    }
    const auto retained = diagnostics->certified_reuse(n, remaining);
    const bool rule_preferred = PrefersCertifiedRule(retained);
    if (rule_preferred ||
        PreferRetainedPvProofByActualLength(retained.get(), original ? original->root.get() : nullptr)) {
      return TryReuse(remaining, forced);
    }
    return std::nullopt;
  }

  ReadResult Reconstruct(MateLen remaining, std::optional<Move> forced) {
    if (n.GetNodeType() == NodeType::kAndNode && !n.Pos().in_check()) {
      return Reject("unchecked_and");
    }
    const MovePicker picker{n};
    if (n.GetNodeType() == NodeType::kAndNode && picker.size() == 0 && n.Pos().in_check()) {
      return Finish(MakeTerminalResolution(MakeTerminalEntry(n, false)),
                    PvProofCertificateFactory::Children{NodeType::kAndNode});
    }
    if (remaining <= MateLen::Zero()) {
      return Reject("upper_cap");
    }
    if (n.GetNodeType() == NodeType::kOrNode) {
      return ReadOr(picker, remaining, forced);
    }
    return ReadAnd(picker, remaining);
  }

  ReadResult Descend(Move move, MateLen cap) {
    if (!ContainsLegalPvMove(n.Pos(), move) || n.RepetitionStartOrInferiorAfter(move) ||
        (n.GetNodeType() == NodeType::kOrNode && !n.Pos().gives_check(move)) ||
        ReachesFourfold(n.Pos(), move, threefold)) {
      return Reject("illegal_or_history");
    }
    const bool root_response = diagnostics && n.GetDepth() == root_depth && n.GetNodeType() == NodeType::kAndNode;
    const auto scope = n.DoMoveScoped(move);
    const auto before = reads;
    const auto reused_before = diagnostics ? diagnostics->reused_logical_nodes : 0;
    const auto scans_before = diagnostics ? diagnostics->reuse_scan_nodes : 0;
    auto child = Read(cap - 1, std::nullopt);
    if (root_response) {
      for (auto& row : diagnostics->children) {
        if (row.move != move) {
          continue;
        }
        row.reads = reads - before;
        row.reused_logical_nodes = diagnostics->reused_logical_nodes - reused_before;
        row.reuse_scan_nodes = diagnostics->reuse_scan_nodes - scans_before;
        row.certified_upper = child ? std::optional<MateLen>{child->resolution.update.len} : std::nullopt;
        row.reason = child ? "certified" : status.reason;
        break;
      }
    }
    return child;
  }

  /// 代替の試行で変わった status を試行前へ戻す。容量と停止の観測は残す。
  void RestoreStatusAfterTrial(const PvProofCertificateReadStatus& previous) {
    const auto observed = status;
    status = previous;
    status.stops.SetIf(PvStopReason::kCertificateReads, observed.stops.Has(PvStopReason::kCertificateReads));
    status.stops.SetIf(PvStopReason::kCertificateLogical, observed.stops.Has(PvStopReason::kCertificateLogical));
    status.stop_hit = status.stop_hit || observed.stop_hit;
    if (status.capacity_reason == std::string_view{"none"}) {
      status.capacity_reason = observed.capacity_reason;
      status.failed_logical_nodes = observed.failed_logical_nodes;
    }
  }

  std::optional<MateLen> GuidedUpper() const {
    return diagnostics && diagnostics->guided_upper ? diagnostics->guided_upper(n) : std::nullopt;
  }

  ReadResult ComposeOr(MateLen remaining, Move chosen, PvProofCertificate&& suffix) {
    LookupEntry lookup;
    static_cast<NodeValue&>(lookup) = suffix.resolution.update;
    const auto update = MakeProvenOrNodeValue(n, chosen, lookup);
    if (!hand_is_equal_or_superior(n.OrHand(), update.hand) || update.len > remaining) {
      return std::nullopt;
    }
    return Finish(PrependPvWitness(n, update, chosen, suffix.resolution.witness),
                  PvProofCertificateFactory::Children::Or({chosen, std::move(suffix.root)}));
  }

  ReadResult ReadOr(const MovePicker& picker, MateLen remaining, std::optional<Move> forced) {
    const auto selected = forced ? forced : guide(n);
    Move move = selected.value_or(MOVE_NONE);
    const bool observe = diagnostics && diagnostics->on_first_reject;
    if (observe) {
      active_guides.push_back({WitnessContext(n), remaining, GuidedUpper(), move});
    }
    const auto pop_guide = Defer([&] {
      if (observe) {
        active_guides.pop_back();
      }
    });
    std::vector<Move> tried;
    const auto hinted_upper = GuidedUpper();
    const auto request_max_len =
        diagnostics && diagnostics->request_max_len ? diagnostics->request_max_len(n) : std::optional<MateLen>{};
    const bool within_query_hint = hinted_upper && request_max_len && *hinted_upper <= *request_max_len;
    bool stopped = false;
    if (!forced && hinted_upper && request_max_len && *hinted_upper > MateLen{2} &&
        (within_query_hint ? move != MOVE_NONE && static_cast<bool>(diagnostics->short_alternative_guides)
                           : static_cast<bool>(diagnostics->alternative_guides)) &&
        diagnostics->alternative_attempts < diagnostics->alternative_limit) {
      auto found = TryHintedAlternatives(remaining, std::min(remaining, *hinted_upper - 2), move, within_query_hint,
                                         tried, stopped);
      if (found || stopped) {
        return found;
      }
    }
    auto child = ReadGuidedChild(picker, selected, move, remaining, stopped);
    if (stopped) {
      return child;
    }
    auto best = child ? ComposeOr(remaining, move, std::move(*child)) : std::nullopt;
    const auto guided_upper = GuidedUpper();
    bool alternative_stopped = false;
    // 完成枝が現在max_len内なら候補枠を後続へ残す。欠損取得とmax_len無しの従来動作は維持する。
    if (!forced && diagnostics && diagnostics->alternative_guides &&
        diagnostics->alternative_attempts < diagnostics->alternative_limit &&
        (!best || (guided_upper && best->resolution.update.len > *guided_upper &&
                   (!request_max_len || best->resolution.update.len > *request_max_len)))) {
      alternative_stopped = TryShorterAlternatives(remaining, move, tried, best);
    }
    if (!best && alternative_stopped) {
      return Reject("stop");
    }
    if (!best && !selected) {
      return Reject("unknown_guide");
    }
    return best;
  }

  /// 深い旧guideに枠を使い切る前に、短い数値hintの候補を同じ8回枠で全認証する。
  /// 全Hの合法辺・履歴・終端は通常readerで認証する。R採用はcallerの全検証。
  ReadResult TryHintedAlternatives(MateLen remaining,
                                   MateLen max_len,
                                   Move guided,
                                   bool within_query_hint,
                                   std::vector<Move>& tried,
                                   bool& stopped) {
    const auto& provider = within_query_hint ? diagnostics->short_alternative_guides : diagnostics->alternative_guides;
    for (const auto alternative : provider(n, max_len)) {
      if (reads >= node_limit || diagnostics->alternative_attempts >= diagnostics->alternative_limit) {
        break;
      }
      if (alternative == guided || Contains(tried, alternative)) {
        continue;
      }
      if (!Consume()) {
        stopped = true;
        return Reject("stop");
      }
      tried.push_back(alternative);
      ++diagnostics->alternative_attempts;
      diagnostics->short_alternative_attempts += within_query_hint;
      const auto previous_status = status;
      auto suffix = Descend(alternative, max_len);
      auto candidate = suffix ? ComposeOr(remaining, alternative, std::move(*suffix)) : std::nullopt;
      if (status.stop_hit) {
        stopped = true;
        return Reject("stop");  // 一度の停止をunknownへ復元し、別候補や旧guideへ再開しない。
      }
      if (candidate && candidate->resolution.update.len <= max_len) {
        ++diagnostics->alternative_successes;
        return candidate;
      }
      RestoreStatusAfterTrial(previous_status);
    }
    return std::nullopt;
  }

  /// guide 欠損の回復で手を選んだときは move を書き換える。
  ReadResult ReadGuidedChild(const MovePicker& picker,
                             std::optional<Move> selected,
                             Move& move,
                             MateLen remaining,
                             bool& stopped) {
    if (selected && move != MOVE_NONE) {
      return Descend(move, remaining);
    }
    if (selected) {
      // pv_move無しの既知proofは、実際の1手詰だけを終端として具体化する。
      for (const ExtMove item : picker) {
        if (n.RepetitionStartOrInferiorAfter(item.move) || ReachesFourfold(n.Pos(), item.move, threefold)) {
          continue;
        }
        const auto scope = n.DoMoveScoped(item.move);
        if (!HasLegalPvMove(n.Pos())) {
          auto child = Read(remaining - 1, std::nullopt);
          move = item.move;
          return child;
        }
      }
      return std::nullopt;
    }
    if (diagnostics && diagnostics->recover_missing_short_mate) {
      return RecoverMissingShortMate(picker, move, remaining, stopped);
    }
    return std::nullopt;
  }

  /// 外側の上限が長くても、guide欠損の回復は同じ履歴・全ANDで3手以内だけ具体化する。
  /// 一般の探索や長いunknownへ広げず、数値hintやsoft終端を証明へ変換しない。
  ReadResult RecoverMissingShortMate(const MovePicker& picker, Move& move, MateLen remaining, bool& stopped) {
    for (const ExtMove item : picker) {
      if (reads >= node_limit || PvMemoryBudget::LimitHit()) {
        break;
      }
      if (!Consume()) {
        stopped = true;
        return Reject("stop");
      }
      if (!IsUsablePvMove(n, item.move) || n.RepetitionStartOrInferiorAfter(item.move)) {
        continue;
      }
      const auto previous_status = status;
      auto recovered = Descend(item.move, std::min(remaining, MateLen{3}));
      if (status.stop_hit) {
        stopped = true;
        return Reject("stop");
      }
      if (recovered) {
        move = item.move;
        return recovered;
      }
      RestoreStatusAfterTrial(previous_status);
      if (status.stops.Has(PvStopReason::kCertificateReads) || status.stops.Has(PvStopReason::kCertificateLogical)) {
        break;
      }
    }
    return std::nullopt;
  }

  /// best より2手以上短い代替の攻めを認証する。停止したら true。
  /// 規則上界は代替攻めを試す契機だけにする。Hの上限は完成実長から決める。
  bool TryShorterAlternatives(MateLen remaining, Move guided, std::vector<Move>& tried, ReadResult& best) {
    MateLen max_len = best ? std::min(remaining, best->resolution.update.len - 2) : remaining;
    if (max_len <= MateLen::Zero()) {
      return false;
    }
    if (!Consume()) {
      return true;
    }
    bool stopped = false;
    for (const auto alternative : diagnostics->alternative_guides(n, max_len)) {
      if (reads >= node_limit) {
        status.stops.Set(PvStopReason::kCertificateReads);
        NoteCapacityReason("read_limit");
        break;
      }
      if (diagnostics->alternative_attempts >= diagnostics->alternative_limit || alternative == guided ||
          Contains(tried, alternative)) {
        continue;
      }
      if (max_len <= MateLen::Zero()) {
        break;
      }
      if (!Consume()) {
        return true;
      }
      tried.push_back(alternative);
      ++diagnostics->alternative_attempts;
      const auto previous_status = status;
      auto suffix = Descend(alternative, max_len);
      stopped = stopped || status.reason == std::string_view{"stop"};
      auto candidate = suffix ? ComposeOr(remaining, alternative, std::move(*suffix)) : std::nullopt;
      if (candidate && candidate->resolution.update.len <= max_len &&
          (!best || candidate->resolution.update.len < best->resolution.update.len)) {
        best = std::move(candidate);
        ++diagnostics->alternative_successes;
        max_len = std::min(max_len, best->resolution.update.len - 2);
      }
      RestoreStatusAfterTrial(previous_status);  // 最初のguide拒否と容量/stop観測は分離する。
    }
    return stopped;
  }

  ReadResult ReadAnd(const MovePicker& picker, MateLen remaining) {
    const auto responses = OrderAndResponses(picker);
    if (!responses) {
      return Reject("stop");  // 途中stopの部分順序から認証を再開しない。
    }
    std::vector<std::pair<Move, CertificateRoot>> retained_children;
    std::vector<ResolveCandidate> children;
    children.reserve(picker.size());
    for (const auto& response : *responses) {
      const auto move = response.first;
      auto child = Descend(move, remaining);
      if (!child) {
        return std::nullopt;
      }
      ResolveCandidate candidate{};
      candidate.move = move;
      candidate.move_order_key = ResolveMateMoveOrderKeyFor(n, move);
      static_cast<NodeValue&>(candidate.lookup) = child->resolution.update;
      candidate.witness = std::move(child->resolution.witness);
      candidate.has_witness = true;
      children.push_back(std::move(candidate));
      retained_children.emplace_back(move, std::move(child->root));
    }
    SortResolveCandidates(children, PreferResolveMateAndCandidate);
    if (diagnostics && diagnostics->and_selection_hint && !ApplyAndSelectionHint(children)) {
      return Reject("stop");
    }
    const auto proof_hand = MakeAndProofHand(n, children, false);
    if (!proof_hand || !hand_is_equal_or_superior(n.OrHand(), *proof_hand)) {
      return Reject("and_proof_hand");
    }
    const auto& selected = children.front();
    const auto update = MakeAndNodeValue(n, selected.lookup, *proof_hand, selected.lookup.len + 1, false);
    return Finish(PrependPvWitness(n, update, selected.move, selected.witness),
                  PvProofCertificateFactory::Children::And(std::move(retained_children)));
  }

  /// AND の応手を認証する順に並べる。停止したら nullopt。
  std::optional<std::vector<std::pair<Move, std::optional<MateLen>>>> OrderAndResponses(const MovePicker& picker) {
    std::vector<std::pair<Move, std::optional<MateLen>>> responses;
    responses.reserve(picker.size());
    const bool order_by_hint = diagnostics && diagnostics->and_response_hint &&
                               diagnostics->alternative_attempts < diagnostics->alternative_limit &&
                               picker.size() > 1 && n.GetDepth() < kMaxDepthFromRoot - 1;
    for (const ExtMove item : picker) {
      std::optional<MateLen> hint;
      if (order_by_hint) {
        if (!Consume()) {
          return std::nullopt;
        }
        {
          const auto scope = n.DoMoveScoped(item.move);
          hint = diagnostics->and_response_hint(n);
        }
        if (diagnostics->and_response_hint_stopped || !Consume()) {
          return std::nullopt;
        }
        if (hint && *hint >= MateLen::MaxLen()) {
          hint.reset();
        }
      }
      responses.emplace_back(item.move, hint);
    }
    if (order_by_hint) {
      // 数値上界は読み取り順のhintだけ。全応手を残し、最後の最大長/手駒/tie選択は従来どおり。
      // 未知の依存を既知枝の追加短縮より先に取得する。全応手を認証し、全て未知なら元順を維持する。
      std::stable_sort(responses.begin(), responses.end(), [](const auto& lhs, const auto& rhs) {
        if (lhs.second && rhs.second) {
          return *lhs.second > *rhs.second;
        }
        return !lhs.second.has_value() && rhs.second.has_value();
      });
    }
    return responses;
  }

  /// 全応手Hを完成した後の等品質tieだけ。短い防御や未認証のhintを選択根拠にしない。停止したら false。
  bool ApplyAndSelectionHint(std::vector<ResolveCandidate>& children) {
    const auto hint = diagnostics->and_selection_hint(n);
    if (!Consume()) {
      return false;
    }
    const auto preferred = std::find_if(children.begin(), children.end(), [&](const auto& child) {
      return hint && child.move == *hint && child.lookup.len == children.front().lookup.len &&
             child.lookup.effective_unused == children.front().lookup.effective_unused;
    });
    if (preferred != children.end()) {
      std::iter_swap(children.begin(), preferred);
    }
    return true;
  }
};

}  // namespace

std::optional<PvProofCertificate> ReadBoundedPvProofCertificate(
    Node& n,
    MateLen upper_bound,
    const std::function<std::optional<Move>(const Node&)>& guide,
    const std::function<bool()>& consume_input,
    std::optional<Move> forced_root_move,
    PvProofCertificateReadStatus* status,
    PvProofCertificateReadDiagnostics* diagnostics,
    std::uint64_t node_limit,
    Depth depth_limit) {
  // status省略時も子readerの停止を検知し、前置代替から旧guideへ再開しない。
  PvProofCertificateReadStatus internal_status;
  if (!status) {
    status = &internal_status;
  }
  *status = PvProofCertificateReadStatus{};
  BoundedProofReader reader{n,
                            guide,
                            consume_input,
                            *status,
                            diagnostics,
                            std::min(node_limit, PvWorkBudget::ReadCapacity()),
                            depth_limit,
                            n.GetDepth(),
                            upper_bound,
                            ThreefoldBeforeRead(n.Pos())};
  const auto record_reads = Defer([&] { status->reads = reader.reads; });
  return reader.Run(upper_bound, forced_root_move);
}

std::optional<PvProofCertificate> ReadReturnedPiecePvProof(Node& native,
                                                           const PvNodePtr<const PvProofCertificateNode>& source,
                                                           PieceType piece,
                                                           MateLen cap,
                                                           const std::function<bool()>& consume,
                                                           PvProofCertificateReadStatus& status,
                                                           std::uint64_t read_limit) {
  status = {};
  if (!source || source->Context() != WitnessContext(native) || cap <= MateLen::Zero() || source->Update().len > cap ||
      hand_count(native.OrHand(), piece) == 0 || !consume) {
    status.reason = "returned_root";
    return std::nullopt;
  }
  bool stopped = false;
  std::uint64_t work = 0;
  const std::function<bool()> bounded = [&] {
    stopped = stopped || work >= read_limit || !consume();
    if (!stopped) {
      ++work;
    }
    return !stopped;
  };
  using GuideKey = std::pair<Key, NodeType>;
  std::map<GuideKey, PvNodePtr<const PvProofCertificateNode>> hints;
  std::set<const PvProofCertificateNode*> visited;
  const auto index = [&](auto&& self, const auto& item) -> bool {
    if (!item || !bounded()) {
      return false;
    }
    if (!visited.insert(item.get()).second) {
      return true;
    }
    if (item->Context().type == NodeType::kOrNode) {
      const GuideKey key{item->Context()[0], NodeType::kOrNode};
      const auto old = hints.find(key);
      if (old == hints.end() || IsBetterProofUpdate(item->Update(), old->second->Update())) {
        hints[key] = item;
      }
    }
    for (const auto& edge : item->Children()) {
      if (!self(self, edge.second)) {
        return false;
      }
    }
    return true;
  };
  if (!index(index, source)) {
    status.reason = "returned_index_stop";
    status.stop_hit = stopped;
    status.reads = work;
    return std::nullopt;
  }
  const auto restore_hand = StealHandScoped(native, piece);
  const auto guide = [&](const Node& current) -> std::optional<Move> {
    if (!bounded()) {
      return std::nullopt;
    }
    const auto found = hints.find({current.BoardKey(), current.GetNodeType()});
    return found == hints.end() ? std::nullopt : std::optional{found->second->Selected()};
  };
  PvProofCertificateReadDiagnostics diagnostics;
  diagnostics.recover_missing_short_mate = true;
  auto completed =
      ReadBoundedPvProofCertificate(native, cap, guide, bounded, std::nullopt, &status, &diagnostics, read_limit);
  status.reads = work;  // 元Hの索引と追加応手の全読取を同じ枠へ課金する。
  return completed;
}

// snapshotが途中で止まった場合はunknownへ戻さず、同じ累積予算の停止として固定する。
std::optional<PvProofCertificate> ReadCurrentTtPvProofCertificate(Node& n,
                                                                  tt::TranspositionTable& table,
                                                                  MateLen upper_bound,
                                                                  const std::function<bool()>& consume,
                                                                  PvProofCertificateReadStatus& status,
                                                                  PvProofCertificateReadDiagnostics& diagnostics,
                                                                  std::uint64_t capacity) {
  bool stopped = false;
  const std::function<bool()> bounded = [&] {
    stopped = stopped || PvWorkBudget::ReadScope::Stopped() || !consume();
    return !stopped;
  };
  const std::function<bool()> slot_read = [&] {
    if (!bounded() || !PvWorkBudget::ReadScope::Consume()) {
      stopped = true;
      return false;
    }
    ++diagnostics.tt_slot_reads;
    return true;
  };
  std::map<PvWitnessContext, std::pair<MateLen, Move16>> observed_guides;
  const auto read_selection = [&](const Node& node) -> std::optional<tt::detail::SelectedFinal> {
    tt::detail::StrictProvenFinalSelection selection;
    const bool complete = table.ForEachEntryBudgeted(
        node, slot_read, [&](const tt::Context& context, const tt::EntrySnapshot& entry, std::size_t) {
          if (entry.IsProven()) {
            tt::detail::SelectStrictProvenFinal(context, entry, selection);
          }
          return true;
        });
    stopped = stopped || !complete;
    return complete ? selection.selected : std::nullopt;
  };
  const auto guide = [&](const Node& node) -> std::optional<Move> {
    const auto selected = read_selection(node);
    if (!selected) {
      return std::nullopt;
    }
    observed_guides[WitnessContext(node)] = {selected->len, selected->pv_move};
    return selected->pv_move == Move16{MOVE_NONE} ? MOVE_NONE : node.Pos().to_move(selected->pv_move);
  };
  auto old_upper = std::move(diagnostics.guided_upper);
  auto old_max_len = std::move(diagnostics.request_max_len);
  auto old_alternatives = std::move(diagnostics.alternative_guides);
  auto old_short_alternatives = std::move(diagnostics.short_alternative_guides);
  const auto restore = Defer([&] {
    diagnostics.guided_upper = std::move(old_upper);
    diagnostics.request_max_len = std::move(old_max_len);
    diagnostics.alternative_guides = std::move(old_alternatives);
    diagnostics.short_alternative_guides = std::move(old_short_alternatives);
  });
  diagnostics.guided_upper = [&](const Node& node) -> std::optional<MateLen> {
    const auto found = observed_guides.find(WitnessContext(node));
    return found == observed_guides.end() ? std::nullopt : std::optional{found->second.first};
  };
  const auto root_depth = n.GetDepth();
  diagnostics.request_max_len = [root_depth, upper_bound](const Node& node) -> std::optional<MateLen> {
    const auto relative = node.GetDepth() - root_depth;
    return relative >= static_cast<Depth>(upper_bound.Len()) ? MateLen::Zero() : upper_bound - relative;
  };
  const auto alternatives = [&](Node& node, MateLen max_len, bool require_short_hint) {
    const auto found = observed_guides.find(WitnessContext(node));
    const auto old_move = found == observed_guides.end() || found->second.second == Move16{MOVE_NONE}
                              ? MOVE_NONE
                              : node.Pos().to_move(found->second.second);
    return GeneratePvCertificateAlternativeGuides(node, max_len, old_move, require_short_hint, false, bounded,
                                                  read_selection, diagnostics);
  };
  // 希少な共通8試行は、現在の短縮目標内のhintを持つ候補へ先に向ける。
  // hint自体はHへ採用せず、失敗時は既存の完成PVを維持する。
  diagnostics.alternative_guides = [&](Node& node, MateLen max_len) { return alternatives(node, max_len, true); };
  diagnostics.short_alternative_guides = [&](Node& node, MateLen max_len) { return alternatives(node, max_len, true); };
  auto proof =
      ReadBoundedPvProofCertificate(n, upper_bound, guide, bounded, std::nullopt, &status, &diagnostics, capacity);
  if (stopped) {
    status.stop_hit = true;
    status.reason = "stop";
    proof.reset();
  }
  return proof;
}

// 高さごとに完成Hを残す有限取得。局所の短い余0だけで親ANDの表示候補を捨てない。
// p99 しきい値導入時点で超過している既存関数 (複雑度=256, lines=225, statements=241, nest=6)。分割は行わない。
// NOLINTNEXTLINE(readability-function-cognitive-complexity,readability-function-size)
std::optional<PvProofCertificate> ReadStrictPvDisplayRepair(Node& n,
                                                            const PvNodePtr<const PvProofCertificateNode>& original,
                                                            const MovesFromRoot& selected,
                                                            MateLen upper,
                                                            const std::function<bool()>& consume,
                                                            PvProofCertificateReadStatus& status,
                                                            std::uint64_t node_limit) {
  status = {};
  if (!original || original->Context() != WitnessContext(n) || upper >= MateLen::MaxLen() ||
      original->Update().len > upper || selected.empty()) {
    return std::nullopt;
  }
  const auto root_depth = n.GetDepth();
  const auto threefold = ThreefoldBeforeRead(n.Pos());
  bool stopped = false;
  const auto step = [&] {
    stopped = stopped || status.reads >= node_limit || PvMemoryBudget::LimitHit() || !consume();
    if (stopped) {
      status.stop_hit = true;
      status.reason = PvMemoryBudget::LimitHit() ? "memory_cap" : "stop";
      return false;
    }
    ++status.reads;
    return true;
  };
  using Proof = PvProofCertificate;
  using Portfolio = PvOwnedCapacity<Proof>;
  using Edge = PvProofCertificateNode::Edge;
  const auto finish = [&](MateResolution resolution,
                          PvProofCertificateFactory::Children children) -> std::optional<Proof> {
    // reader入口/辺/組合せで課金済み。既存H factoryと同様に完成時の二重readは数えない。
    if (stopped || PvMemoryBudget::LimitHit() || !resolution.has_witness) {
      return std::nullopt;
    }
    std::uint64_t count = 1;
    for (const auto& edge : children.View()) {
      if (!edge.second || edge.second->NodeCount() > node_limit - std::min(node_limit, count)) {
        return std::nullopt;
      }
      count += edge.second->NodeCount();
    }
    if (!PvWorkBudget::FreshHScope::ReserveOne()) {
      stopped = true;
      status.reason = "fresh_nodes";
      return std::nullopt;
    }
    const auto packed = PvCompletedState::TryPack(WitnessContext(n), resolution.update,
                                                  resolution.witness ? resolution.witness->GetMove() : MOVE_NONE);
    if (!packed) {
      return std::nullopt;
    }
    auto proof = PvProofCertificateFactory::Build(*packed, std::move(children), resolution.witness, count);
    return proof ? std::optional{Proof{std::move(resolution), status.reads, std::move(proof)}} : std::nullopt;
  };
  const auto add = [&](Portfolio& values, Proof proof) {
    for (auto& held : values) {
      if (held.resolution.update.len == proof.resolution.update.len) {
        if (proof.resolution.update.effective_unused < held.resolution.update.effective_unused) {
          held = std::move(proof);
        }
        return true;
      }
    }
    return values.push_back(std::move(proof));
  };
  struct Choice {
    MateLen height{MateLen::Zero()};
    PieceCount unused{};
    PvOwnedCapacity<Edge> edges;
  };
  // p99 しきい値導入時点で超過している既存lambda (複雑度=130)。分割は行わない。
  // NOLINTNEXTLINE(readability-function-cognitive-complexity)
  const auto read = [&](auto&& self, MateLen cap) -> Portfolio {
    Portfolio result;
    if (!step() || n.RepetitionStart() || n.GetDepth() - root_depth >= kPvProofReadDepthLimit ||
        n.GetDepth() >= kMaxDepthFromRoot) {
      return result;
    }
    const bool attack = n.GetNodeType() == NodeType::kOrNode;
    const MovePicker moves{n};
    if (moves.empty()) {
      if (!attack && n.Pos().in_check()) {
        const auto terminal = finish(MakeTerminalResolution(MakeTerminalEntry(n, false)),
                                     PvProofCertificateFactory::Children{NodeType::kAndNode});
        if (terminal && !add(result, *terminal)) {
          stopped = true;
        }
      }
      return result;
    }
    if (cap <= MateLen::Zero() || (!attack && !n.Pos().in_check())) {
      return result;
    }
    PvOwnedCapacity<Choice> choices;
    bool first = true;
    for (const auto item : moves) {
      if (!step()) {
        return {};
      }
      if (n.RepetitionStartOrInferiorAfter(item.move) || ReachesFourfold(n.Pos(), item.move, threefold)) {
        if (!attack) {
          return {};
        }
        continue;
      }
      if (attack && !n.Pos().gives_check(item.move)) {
        continue;
      }
      Portfolio child;
      {
        const auto scope = n.DoMoveScoped(item.move);
        child = self(self, cap - 1);
      }
      if (stopped || PvMemoryBudget::LimitHit()) {
        return {};
      }
      if (attack) {
        for (const auto& row : child) {
          const auto resolution =
              ComposePvRuleProjection(n, row.resolution.update.len + 1, {{item.move, row.resolution}}, false);
          if (!resolution) {
            continue;
          }
          const auto held = std::find_if(result.begin(), result.end(), [&](const auto& value) {
            return value.resolution.update.len == resolution->update.len &&
                   value.resolution.update.effective_unused <= resolution->update.effective_unused;
          });
          if (held != result.end()) {
            continue;
          }
          const auto proof = finish(*resolution, PvProofCertificateFactory::Children::Or({item.move, row.root}));
          if (proof && !add(result, *proof)) {
            stopped = true;
          }
        }
      } else {
        if (child.empty()) {
          return {};
        }
        PvOwnedCapacity<Choice> merged;
        const auto append = [&](const Choice* previous, const Proof& row) {
          if (!step()) {
            return false;
          }
          const auto height =
              previous ? std::max(previous->height, row.resolution.update.len + 1) : row.resolution.update.len + 1;
          // 製品のAND比較は同長なら余駒の少ない子を選ぶ。
          const auto unused = !previous || previous->height < row.resolution.update.len + 1
                                  ? row.resolution.update.effective_unused
                              : previous->height > row.resolution.update.len + 1
                                  ? previous->unused
                                  : std::min(previous->unused, row.resolution.update.effective_unused);
          auto held =
              std::find_if(merged.begin(), merged.end(), [&](const auto& value) { return value.height == height; });
          if (held != merged.end() && held->unused <= unused) {
            return true;
          }
          Choice next;
          next.height = height;
          next.unused = unused;
          if (previous && !next.edges.assign(previous->edges.begin(), previous->edges.end())) {
            return false;
          }
          if (!next.edges.push_back({item.move, row.root})) {
            return false;
          }
          if (held == merged.end()) {
            return merged.push_back(std::move(next));
          }
          *held = std::move(next);
          return true;
        };
        if (first) {
          for (const auto& row : child) {
            if (!append(nullptr, row)) {
              stopped = true;
            }
          }
        } else {
          for (const auto& old : choices) {
            for (const auto& row : child) {
              if (!append(&old, row)) {
                stopped = true;
              }
            }
          }
        }
        if (stopped) {
          return {};
        }
        choices = std::move(merged);
        first = false;
      }
    }
    if (!attack) {
      for (const auto& choice : choices) {
        std::vector<Edge> edges(choice.edges.begin(), choice.edges.end());
        std::vector<std::pair<Move, MateResolution>> displays;
        displays.reserve(edges.size());
        for (const auto& edge : edges) {
          displays.emplace_back(edge.first,
                                MateResolution{edge.second->Update(), edge.second->Witness(), true, nullptr});
        }
        const auto resolution = ComposePvRuleProjection(n, choice.height, displays, false);
        const auto proof =
            resolution ? finish(*resolution, PvProofCertificateFactory::Children::And(std::move(edges))) : std::nullopt;
        if (proof && !add(result, *proof)) {
          stopped = true;
        }
      }
    }
    return result;
  };
  const auto repair = [&](auto&& self, const auto& base, std::size_t offset) -> std::optional<Proof> {
    if (!step() || !base || base->Context() != WitnessContext(n)) {
      return std::nullopt;
    }
    // 元Hの辺は引き継ぐので、元Hを作った経路が root 以前との千日手を見たとは仮定しない。
    const bool fourfold_edge = std::any_of(base->Children().begin(), base->Children().end(), [&](const auto& edge) {
      return ReachesFourfold(n.Pos(), edge.first, threefold);
    });
    if (offset < selected.size() && !fourfold_edge) {
      const auto move = selected[offset];
      const auto edge = std::find_if(base->Children().begin(), base->Children().end(),
                                     [&](const auto& value) { return value.first == move; });
      if (edge != base->Children().end()) {
        std::optional<Proof> child;
        {
          const auto scope = n.DoMoveScoped(move);
          child = self(self, edge->second, offset + 1);
        }
        if (child && !stopped) {
          std::vector<Edge> edges(base->Children().begin(), base->Children().end());
          std::vector<std::pair<Move, MateResolution>> displays;
          MateLen height{MateLen::Zero()};
          for (auto& value : edges) {
            if (value.first == move) {
              value.second = child->root;
            }
            height = std::max(height, value.second->Update().len + 1);
            displays.emplace_back(value.first,
                                  MateResolution{value.second->Update(), value.second->Witness(), true, nullptr});
          }
          const auto resolution = ComposePvRuleProjection(n, height, displays, false);
          if (!resolution) {
            return std::nullopt;
          }
          return finish(*resolution, n.GetNodeType() == NodeType::kOrNode
                                         ? PvProofCertificateFactory::Children::Or(edges.front())
                                         : PvProofCertificateFactory::Children::And(std::move(edges)));
        }
      }
    }
    if (stopped || n.GetNodeType() != NodeType::kOrNode || offset > static_cast<std::size_t>(upper.Len())) {
      return std::nullopt;
    }
    const auto remaining = upper - static_cast<std::uint32_t>(offset);
    const auto max_len = original->Update().len > MateLen{static_cast<std::uint32_t>(offset)}
                             ? original->Update().len - static_cast<std::uint32_t>(offset)
                             : MateLen{1};
    for (auto cap = max_len; cap <= remaining && !stopped; cap = cap + 2) {
      auto portfolio = read(read, cap);
      if (stopped) {
        return std::nullopt;
      }
      for (const auto& proof : portfolio) {
        if (proof.resolution.update.len >= max_len && proof.resolution.update.effective_unused == 0) {
          return proof;
        }
      }
    }
    return std::nullopt;
  };
  auto result = repair(repair, original, 0);
  if (stopped || !result || result->resolution.update.len > upper || result->resolution.update.effective_unused != 0 ||
      !HasStrictPvRuleDisplay(n, result->resolution, step) || stopped) {
    return std::nullopt;
  }
  status.reason = "certified";
  return result;
}

std::optional<PvProofCertificate> ReadShortenedPvDefenseProof(
    Node& n,
    MateLen previous_len,
    const std::optional<LookupEntry>& hint,
    const std::function<std::optional<Move>(const Node&)>& guide,
    const std::function<bool()>& consume,
    PvProofCertificateReadStatus* status,
    PvProofCertificateReadDiagnostics* diagnostics,
    std::uint64_t capacity) {
  // 数値hintは取得の契機だけ。旧実長未満を全合法AND readerで証明し、hintの長さは信用しない。
  if (previous_len <= MateLen::Zero() || previous_len >= MateLen::MaxLen() || !hint || hint->pn != 0 ||
      hint->repetition_start != kMaxDepthFromRoot || hint->len >= previous_len) {
    return std::nullopt;
  }
  return ReadBoundedPvProofCertificate(n, previous_len - 1, guide, consume, std::nullopt, status, diagnostics,
                                       capacity);
}

}  // namespace komori::search
