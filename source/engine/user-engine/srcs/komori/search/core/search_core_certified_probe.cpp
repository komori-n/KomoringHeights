#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <utility>
#include <vector>

#include "komori/search/core/search_core.hpp"
#include "komori/search/core/search_core_diagnostics.hpp"
#include "komori/search/core/search_core_internal.hpp"
#include "komori/search/pv/budget/memory_budget.hpp"
#include "komori/search/pv/budget/work_budget.hpp"
#include "komori/search/pv/certificate/completed_owner.hpp"
#include "komori/search/pv/certificate/interposition_certificate.hpp"
#include "komori/search/pv/certificate/virtual_proof_ledger.hpp"
#include "komori/search/pv/repair/one_level_proof.hpp"
#include "komori/search/pv/resolve/resolve_mate_lookup.hpp"
#include "komori/search/pv/rule/validation.hpp"
#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/move_picker.hpp"
#include "komori/shogi/moves.hpp"

namespace komori::search {

// p99 しきい値導入時点で超過している既存関数 (params=10)。分割は行わない。
// NOLINTNEXTLINE(readability-function-size)
std::shared_ptr<const PvRuleProofNode> SearchCore::ReadOneLevelPvRule(
    Node& n,
    const PvNodePtr<const PvProofCertificateNode>& actual,
    const std::shared_ptr<const PvRuleProofNode>& previous,
    MateLen max_len,
    const std::function<bool()>& consume,
    std::uint64_t time_ms,
    std::uint64_t node_limit,
    std::uint64_t read_limit,
    PvOneLevelStatus& status,
    std::size_t request_limit) {
  const auto start_ms = monitor_.ElapsedMs();
  const auto start_nodes = monitor_.NodeCount();
  PvOneLevelBudget budget{
      [&] { return !monitor_.ShouldStop(thread_id_, true) && !PvMemoryBudget::LimitHit() && consume(); },
      [&] { return static_cast<std::uint64_t>(monitor_.ElapsedMs() - start_ms); },
      [&] { return monitor_.NodeCount() - start_nodes; },
      std::min<std::uint64_t>(time_ms, 250),
      std::min<std::uint64_t>(node_limit, PvWorkBudget::Get(PvLimit::kOneLevelNodes)),
      std::min<std::uint64_t>(read_limit, 16384)};
  return ReadOneLevelOwnedPvRule(
      n, actual, previous, max_len, budget, status,
      [&](Node& adjusted, const PvOneLevelRequest& request, PvOneLevelBudget& shared,
          PvOneLevelStatus& report) -> std::optional<PvVirtualCaptureEvidence> {
        if (!shared.Checkpoint() || report.solver_calls >= request_limit) {
          return std::nullopt;
        }
        RootMoves local_moves;
        auto independent = std::make_unique<SearchCore>(monitor_, tt_, local_moves, thread_id_, false, false,
                                                        pv_construction_iteration_, false);
        independent->InheritPvSettings(*this);
        ++report.solver_calls;
        const auto adjusted_h = independent->ReadFinitePvVirtualProof(
            adjusted, actual->Update().len, [&] { return shared.Checkpoint(); }, shared.AcquireMs(),
            shared.AcquireNodes(), shared.AcquireReads(), report.leaf, nullptr, nullptr, request.cap, false, true);
        if (!adjusted_h || !report.leaf.context_restored || !shared.Checkpoint()) {
          return std::nullopt;
        }
        const auto adjusted_r = report.leaf.rule_certificate;
        const auto upper = adjusted_r ? adjusted_r->rule_upper : adjusted_h->root->Update().len;
        if (upper > request.cap || (adjusted_r && adjusted_r->actual_root != adjusted_h->root)) {
          return std::nullopt;
        }
        return PvVirtualCaptureEvidence{request.capture, request.native_proof, adjusted_h->root, upper, adjusted_r};
      },
      sizeof(SearchCore), request_limit);
}

// p99 しきい値導入時点で超過している既存関数 (params=12)。分割は行わない。
// NOLINTNEXTLINE(readability-function-size)
std::optional<PvProofCertificate> SearchCore::ReadFinitePvVirtualProof(
    Node& n,
    MateLen actual_cap,
    const std::function<bool()>& consume,
    std::uint64_t /*time_ms*/,
    std::uint64_t requested_node_limit,
    std::uint64_t requested_read_limit,
    CertifiedRepairProbe& status,
    tt::TranspositionTable* guide_table,
    std::unique_ptr<tt::TranspositionTable>* private_table,
    std::optional<MateLen> rule_max_len,
    bool expanded_budget,
    bool independent_leaf) {
  // 手順構築は決定的work枠で動くので、この読みは時間枠を持たない。
  constexpr std::uint64_t time_limit = 0;
  const bool one_level_enabled = rule_max_len && *rule_max_len > MateLen::Zero() && !independent_leaf;
  const bool wide_budget = !one_level_enabled && (rule_max_len || expanded_budget);
  const auto node_limit =
      std::min<std::uint64_t>(requested_node_limit, wide_budget ? PvWorkBudget::Get(PvLimit::kVirtualNodes)
                                                                : PvWorkBudget::Get(PvLimit::kVirtualLeafNodes));
  const auto read_limit = std::min<std::uint64_t>(requested_read_limit, wide_budget ? 131072 : 16384);
  std::uint64_t combined_reads{};
  const auto started_nodes = monitor_.NodeCount();
  bool stopped = false;
  const auto spent_nodes = [&] { return monitor_.NodeCount() - started_nodes; };
  const std::function<bool()> bounded = [&] {
    stopped = stopped || spent_nodes() >= node_limit || monitor_.ShouldStop(thread_id_, true) ||
              PvMemoryBudget::LimitHit() || PvWorkBudget::ReadScope::Stopped() || !consume();
    return !stopped;
  };
  std::unique_ptr<PvWorkBudget::ReadScope> finite_reads;
  if (one_level_enabled) {
    finite_reads = std::make_unique<PvWorkBudget::ReadScope>([&] {
      if (!bounded() || combined_reads >= read_limit) {
        stopped = true;
        return false;
      }
      ++combined_reads;
      return true;
    });
  }
  const auto spent_reads = [&] { return one_level_enabled ? combined_reads : status.certificate_reads; };
  if (independent_leaf) {
    guide_table = nullptr;
  }
  const auto first_reads = guide_table ? std::min<std::uint64_t>(2048, read_limit / 4) : read_limit;
  // 残枠のsolver max_lenをC近傍へ絞り、全Hの実長上限は広く保つ。失敗は長いH/Rの反証ではない。
  const auto private_query = rule_max_len ? std::min(actual_cap, *rule_max_len + 2) : actual_cap;
  const auto initial_query = guide_table ? actual_cap : private_query;
  CertifiedRepairProbeContext request;
  request.max_len = initial_query;
  request.hash_mb = 16;
  request.node_limit = node_limit;
  request.certificate_node_limit = first_reads;
  request.actual_cap_override = actual_cap;
  request.guide_table = guide_table;
  request.guide_actual_cap = guide_table ? std::optional{actual_cap} : std::nullopt;
  request.independent_leaf = independent_leaf;
  status =
      ProbeCertifiedRepair(n, request, bounded, !guide_table && private_table ? std::move(*private_table) : nullptr);
  // guideのunknown/capは反証ではない。同じ時計/nodes/readsの残りだけで専有探索へ進む。
  if (guide_table && actual_cap > MateLen::Zero() && !status.certificate && !status.certificate_stop_hit &&
      status.context_restored && !stopped && spent_nodes() < node_limit && spent_reads() < read_limit && bounded()) {
    const auto guide_reads = spent_reads();
    const auto guide_slots = status.certificate_slots;
    const auto guide_fresh = status.certificate_fresh_nodes;
    const auto guide_validation_nodes = status.validation_nodes;
    const auto guide_validation_ms = status.validation_ms;
    status.table.reset();
    const auto remaining_nodes = node_limit - std::min(node_limit, spent_nodes());
    if (remaining_nodes && bounded()) {
      request.max_len = private_query;
      request.node_limit = remaining_nodes;
      request.certificate_node_limit = read_limit - guide_reads;
      request.guide_table = nullptr;
      request.guide_actual_cap = std::nullopt;
      request.independent_leaf = false;
      status = ProbeCertifiedRepair(n, request, bounded, private_table ? std::move(*private_table) : nullptr);
      status.certificate_reads += guide_reads;
      status.certificate_slots += guide_slots;
      status.certificate_fresh_nodes += guide_fresh;
      status.validation_nodes += guide_validation_nodes;
      status.validation_ms += guide_validation_ms;
    }
  }
  // 広いHをC以内の完成Rへ縮約できた場合だけ、同じ有限枠で全再認証して保持する。
  // V内の非終端取得を再帰させず、まず既存の完全Hからterminal-only Rを構築する。
  if (rule_max_len && status.certificate && status.certificate->root->Update().len > *rule_max_len && bounded()) {
    const auto before_rule_nodes = monitor_.NodeCount();
    const auto before_rule_ms = monitor_.ElapsedMs();
    const auto remaining_reads = [&] { return read_limit - std::min(read_limit, spent_reads()); };
    const Depth rule_depth = std::min<Depth>(kMaxDepthFromRoot - n.GetDepth(), actual_cap.Len() + 3);
    PvRuleCompositionCoverage coverage;
    PvInterpositionVerificationStatus rule_status;
    const auto rule = ReadComposedPvRuleProof(n, status.certificate->root, bounded, coverage, rule_status,
                                              remaining_reads(), {}, {}, rule_max_len, {}, rule_depth, true);
    status.certificate_reads += rule_status.reads;
    if (rule && coverage.complete && rule->rule_upper <= *rule_max_len && bounded()) {
      PvInterpositionVerificationStatus verify_status;
      detail::InterpositionProofReplay verify{n, remaining_reads(), bounded, verify_status, {}, {}, {}, rule_depth};
      const auto verified = verify.ReadRule(rule);
      status.certificate_reads += verify_status.reads;
      if (verified && *verified == rule->rule_upper && bounded()) {
        status.rule_certificate = rule;
      } else {
        status.certificate_reason = verify_status.reason;
      }
    } else {
      status.certificate_reason = rule ? "virtual_rule_above_goal" : rule_status.reason;
      // 完成した同じH/Rだけを保全し、一段4件を全準備込みの狭い外枠で試す。
      // V leaf内では再入禁止。未知/部分成功/認証失敗は元の上界を維持する。
      if (one_level_enabled && rule && coverage.complete && status.context_restored &&
          spent_nodes() < PvWorkBudget::Get(PvLimit::kOneLevelNodes) && spent_reads() < 16384 && bounded()) {
        PvOneLevelStatus one_level;
        const auto improved = ReadOneLevelPvRule(n, status.certificate->root, rule, *rule_max_len, bounded, time_limit,
                                                 node_limit - std::min(node_limit, spent_nodes()),
                                                 read_limit - std::min(read_limit, spent_reads()), one_level, 4);
        // helperの各実readはscopeの親鎖から同じcombined台帳へ既に課金済み。
        status.one_level_reason = one_level.reason;
        status.one_level_calls = one_level.solver_calls;
        status.context_restored = status.context_restored && one_level.context_restored;
        if (one_level.improved && one_level.verified && one_level.context_restored && improved &&
            improved->actual_root == status.certificate->root && improved->rule_upper <= *rule_max_len && bounded()) {
          status.rule_certificate = improved;
          status.certificate_reason = "one_level_verified_improvement";
        }
      }
    }
    status.validation_nodes += monitor_.NodeCount() - before_rule_nodes;
    status.validation_ms += monitor_.ElapsedMs() - before_rule_ms;
    status.rule_pool_remaining = remaining_reads();
    if (!status.rule_certificate) {
      status.certificate_stop_hit =
          status.certificate_stop_hit || stopped || std::string_view{status.certificate_reason} == "stop";
      if (std::string_view{status.certificate_reason} == "node_cap") {
        status.certificate_read_limit_hit = true;
        status.certificate_capacity_reason = "virtual_rule_read_limit";
      }
    }
  }
  if (one_level_enabled) {
    status.certificate_reads = combined_reads;
  }
  auto result = status.certificate;
  // 専有TTは次の有限探索のヒントだけに再利用する。証拠は各履歴で完成した所有根のみ。
  if (private_table && status.table && status.search_reason != std::string_view{"current_tt_guide_only"}) {
    *private_table = std::move(status.table);
  }
  status.table.reset();
  return result;
}

std::shared_ptr<const PvRuleProofNode> SearchCore::ReadVirtualNativeRule(
    Node& n,
    const PvNodePtr<const PvProofCertificateNode>& native,
    MateLen max_len,
    const std::function<bool()>& consume,
    PvWorkBudget::Share budget,
    std::uint64_t& spent_reads,
    const char*& reason,
    int nesting,
    std::unique_ptr<tt::TranspositionTable>* leaf_table) {
  const std::uint64_t node_limit = budget.nodes;
  const std::uint64_t read_limit = budget.proof_bytes;
  const std::uint64_t virtual_call_limit = budget.calls;
  const Depth extra_depth = leaf_table ? 5 : 3;
  spent_reads = 0;
  reason = "not_attempted";
  if (!native || native->Update().len <= max_len) {
    reason = "native_within_goal";
    return nullptr;
  }
  const auto start_nodes = monitor_.NodeCount();
  bool stopped = false;
  const std::function<bool()> bounded = [&] {
    stopped = stopped || monitor_.NodeCount() - start_nodes >= node_limit || monitor_.ShouldStop(thread_id_, true) ||
              PvMemoryBudget::LimitHit() || PvWorkBudget::ReadScope::Stopped() || !consume();
    return !stopped;
  };
  // 構成・一段取得・再認証の全readはこのscopeから同じ有限枠へ課金される。
  PvWorkBudget::ReadScope finite_reads{[&] {
    if (!bounded() || spent_reads >= read_limit) {
      stopped = true;
      return false;
    }
    ++spent_reads;
    return true;
  }};
  const auto remaining_reads = [&] { return read_limit - std::min(read_limit, spent_reads); };
  const Depth rule_depth = std::min<Depth>(kMaxDepthFromRoot - n.GetDepth(), native->Update().len.Len() + extra_depth);
  // 同じ実履歴で全再生した値だけを返す。比較元のnative Hは変えない。
  const auto verified = [&](const std::shared_ptr<const PvRuleProofNode>& rule) {
    if (!rule || rule->actual_root != native || rule->rule_upper >= native->Update().len || !bounded()) {
      return false;
    }
    PvInterpositionVerificationStatus verify_status;
    detail::InterpositionProofReplay verify{n, remaining_reads(), bounded, verify_status, {}, {}, {}, rule_depth};
    const auto upper = verify.ReadRule(rule);
    return upper && *upper == rule->rule_upper;
  };
  // 捕獲直後の合駒は実捕獲局面と補正局面を独立leafで有限に読む。leaf内で再帰取得はしない。
  std::uint64_t virtual_calls = 0;
  const auto read_leaf = [&](Node& leaf_node, MateLen cap, CertifiedRepairProbe& leaf) {
    ++virtual_calls;
    RootMoves moves;
    auto independent =
        std::make_unique<SearchCore>(monitor_, tt_, moves, thread_id_, false, false, pv_construction_iteration_, false);
    independent->InheritPvSettings(*this);
    return independent->ReadFinitePvVirtualProof(leaf_node, CalcShortenSearchLen(cap), bounded, 0,
                                                 node_limit - std::min(node_limit, monitor_.NodeCount() - start_nodes),
                                                 remaining_reads(), leaf, nullptr, leaf_table, cap, false, true);
  };
  const PvVirtualProofProvider provider = [&](Node& inner, Move drop, Move capture, const auto& completed,
                                              MateLen cap) -> std::optional<PvVirtualCaptureEvidence> {
    if (cap <= MateLen::Zero() || virtual_calls + 1 + !completed > virtual_call_limit || !bounded()) {
      return std::nullopt;
    }
    auto inner_native = completed;
    if (!inner_native) {
      CertifiedRepairProbe leaf;
      const auto proof = read_leaf(inner, cap, leaf);
      if (!proof || !leaf.context_restored || !bounded()) {
        return std::nullopt;
      }
      inner_native = proof->root;
    }
    // nesting>0では内側の必要V行のnative Rと補正Rも1段組む。readはscopeの連鎖で外側にも課金される。
    const auto nested_rule = [&](const PvNodePtr<const PvProofCertificateNode>& root, MateLen nested_max_len) {
      std::uint64_t nested_reads = 0;
      const char* nested_reason = "not_attempted";
      return nesting > 0 ? ReadVirtualNativeRule(inner, root, nested_max_len, bounded,
                                                 {node_limit - std::min(node_limit, monitor_.NodeCount() - start_nodes),
                                                  virtual_call_limit, remaining_reads()},
                                                 nested_reads, nested_reason, nesting - 1, leaf_table)
                         : nullptr;
    };
    const auto inner_rule = nested_rule(inner_native, std::min(cap, inner_native->Update().len) - 1);
    const auto piece = move_dropped_piece(drop);
    inner.Pos().steal_hand(piece);
    const auto restore = Defer([&] { inner.Pos().give_hand(piece); });
    CertifiedRepairProbe leaf;
    const auto adjusted = read_leaf(inner, cap, leaf);
    if (!adjusted || !leaf.context_restored || !bounded()) {
      return std::nullopt;
    }
    auto adjusted_rule = leaf.rule_certificate;
    if ((adjusted_rule ? adjusted_rule->rule_upper : adjusted->root->Update().len) > cap) {
      if (auto composed = nested_rule(adjusted->root, cap)) {
        adjusted_rule = std::move(composed);
      }
    }
    const auto upper = adjusted_rule ? adjusted_rule->rule_upper : adjusted->root->Update().len;
    if (upper > cap || (adjusted_rule && adjusted_rule->actual_root != adjusted->root)) {
      return std::nullopt;
    }
    PvVirtualCaptureEvidence evidence{capture, inner_native, adjusted->root, upper};
    evidence.adjusted_rule_proof = adjusted_rule;
    evidence.native_rule_proof = inner_rule;
    return evidence;
  };
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus rule_status;
  auto rule = ReadComposedPvRuleProof(n, native, bounded, coverage, rule_status, remaining_reads(), provider, {},
                                      max_len, {}, rule_depth, true);
  reason = rule_status.reason;
  if (!rule || !coverage.complete) {
    reason = rule ? "incomplete_coverage" : rule_status.reason;
    return nullptr;
  }
  if (rule->rule_upper >= native->Update().len) {
    reason = "not_shorter";
    return nullptr;
  }
  if (!verified(rule)) {
    reason = "replay_mismatch";
    return nullptr;
  }
  reason = "verified";
  return rule;
}

// p99 しきい値導入時点で超過している既存関数 (複雑度=205, lines=421, statements=314)。分割は行わない。
// NOLINTNEXTLINE(readability-function-cognitive-complexity,readability-function-size)
CertifiedRepairProbe SearchCore::ProbeCertifiedRepair(Node& n,
                                                      const CertifiedRepairProbeContext& request,
                                                      const std::function<bool()>& consume_input,
                                                      std::unique_ptr<tt::TranspositionTable> private_table) {
  CertifiedRepairProbeContext ctx = request;
  const auto max_len = ctx.max_len;
  const auto certificate_node_limit = ctx.certificate_node_limit;
  const auto& actual_cap_override = ctx.actual_cap_override;
  const auto guide_table = ctx.guide_table;
  const auto& forced_root_move = ctx.forced_root_move;
  const bool independent_leaf = ctx.independent_leaf;
  const bool comparison_child_dependency = ctx.comparison_child_dependency;
  const bool cold_comparison = ctx.cold_comparison;
  const auto node_limit = ctx.node_limit;
  // guideのslot読取で一度停止した場合も、その後の候補/終端確認で成功へ復帰しない。
  bool stopped = false;
  const std::function<bool()> consume = [&] {
    stopped = stopped || !consume_input();
    return !stopped;
  };
  const std::function<bool(std::size_t)> consume_many = [&](std::size_t count) {
    if (stopped) {
      return false;
    }
    if (ctx.consume_many_input) {
      stopped = !(*ctx.consume_many_input)(count);
      return !stopped;
    }
    for (std::size_t i = 0; i < count && !stopped; ++i) {
      stopped = !consume_input();
    }
    return !stopped;
  };
  ctx.consume = &consume;
  ctx.consume_many = &consume_many;
  ctx.normal_rule = !actual_cap_override && PvWorkBudget::NormalEnabled();
  const auto& native_history = n.MovesFromStart();
  ctx.native_capture_rule = ctx.native_capture_dependency && ctx.normal_rule && !independent_leaf &&
                            comparison_child_dependency && is_main_thread_ && thread_id_ == 0 &&
                            native_history.size() >= 2 && is_drop(native_history[native_history.size() - 2]) &&
                            to_sq(native_history.back()) == to_sq(native_history[native_history.size() - 2]);
  bool ordinary_without_h_capacity = false;

  ctx.compose_rule = ctx.normal_rule;
  ctx.actual_read_max_len = ctx.guide_actual_cap  ? ctx.guide_actual_cap
                            : actual_cap_override ? actual_cap_override
                            : ctx.normal_rule     ? std::optional{MateLen{PvWorkBudget::ActualHorizon(n.GetDepth())}}
                                                  : std::nullopt;
  const auto bounded_read_max_len = ctx.guide_actual_cap ? ctx.guide_actual_cap : actual_cap_override;
  ctx.read_depth_limit = bounded_read_max_len
                             ? std::min<Depth>(kMaxDepthFromRoot - n.GetDepth(), bounded_read_max_len->Len() + 1)
                             : kPvProofReadDepthLimit;
  const bool normal_rule = ctx.normal_rule;
  const bool compose_rule = ctx.compose_rule;
  const bool native_capture_rule = ctx.native_capture_rule;
  const auto& actual_read_max_len = ctx.actual_read_max_len;
  const Depth read_depth_limit = ctx.read_depth_limit;
  CertifiedRepairProbe probe;
  // 親の開始済み取得を完了中でも、post_adoption_extra_shorten到達後の新しい私有取得は始めない。
  if (PvWorkBudget::ExtraShorten::LimitHit(monitor_.NodeCount())) {
    probe.table = std::move(private_table);
    probe.search_reason = "post_adoption_extra_shorten";
    probe.certificate_stop_hit = true;
    probe.context_restored = true;
    return probe;
  }
  // 不足子・親H・fallback・後続R内のHを同じ残予約へ即時課金する。
  PvWorkBudget::FreshHScope fresh_reservation{certificate_node_limit, probe.certificate_fresh_nodes};
  // 有限solver max_lenと全Hの実長上限を分ける。長いproven上界を反証へ使わない。
  probe.search_len = ctx.unbounded_search  ? MateLen::MaxLen()
                     : actual_cap_override ? std::min(MateLen::MaxLen(), max_len + 1)
                                           : CalcShortenSearchLen(max_len);
  if (!consume()) {
    probe.search_reason = "stage_budget";
    probe.context_restored = true;
    return probe;
  }
  // 停止確認直後の一着手と子展開の明白終端確認を上限内に予約する。
  constexpr std::uint64_t node_reserve = kMaxMovesPerNode + 1;
  if (node_limit <= node_reserve) {
    probe.search_reason = "node_limit";
    probe.stop_reason = kNodeLimit;
    probe.context_restored = true;
    return probe;
  }
  probe.node_stop_limit = node_limit - node_reserve;
  if (normal_rule) {
    const auto minimum = MinimumActualPvProofNodes(n);
    if (!consume() || ShouldStop() || PvMemoryBudget::LimitHit()) {
      probe.search_reason = "stage_budget";
      probe.context_restored = true;
      return probe;
    }
    const auto logical_node_limit = std::min(certificate_node_limit, PvWorkBudget::ReadCapacity());
    if (minimum && logical_node_limit < *minimum) {
      // この取得枠でHを完成できない。私有TT/solverを始めずunknownのまま通常ShortenMateへ戻す。
      // 局面の反証や全体stopではなく、全ANDの論理容量だけによる不可能判定。
      probe.search_reason = "certificate_capacity";
      probe.certificate_reason = "node_cap";
      probe.certificate_capacity_reason = "logical_minimum";
      probe.certificate_logical_limit_hit = true;
      probe.certificate_failed_context = WitnessContext(n);
      probe.certificate_failed_logical_nodes = *minimum;
      probe.context_restored = true;
      if (!native_capture_rule) {
        probe.table = std::move(private_table);
        return probe;
      }
      // H容量不足は通常Rの不成立ではない。solver/通常ResolveMateの既存枠だけを使い、Hは読まない。
      ordinary_without_h_capacity = true;
    }
  }
  ctx.before = PvWitnessSnapshot::Capture(n);
  const auto& before = ctx.before.context;
  const auto init_start = std::chrono::steady_clock::now();
  const bool reused_private = !guide_table && static_cast<bool>(private_table);
  probe.table = reused_private ? std::move(private_table) : std::make_unique<tt::TranspositionTable>();
  if (!guide_table && !reused_private) {
    probe.table->Resize(ctx.hash_mb);
  }
  probe.table->NewSearch();
  probe.tt_init_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - init_start).count();
  ctx.shared_start_nodes = monitor_.NodeCount();
  ctx.shared_start_ms = monitor_.ElapsedMs();
  RootMoves local_moves;
  const bool private_gc = PvWorkBudget::Active() && !guide_table;
  auto local_core = std::make_unique<SearchCore>(monitor_, *probe.table, local_moves, 0, false, private_gc,
                                                 pv_construction_iteration_, enable_pv_redundant_interposition_);
  local_core->InheritPvSettings(*this);
  // 短い通常guideを先に探す。最後の有限枠だけ、保持根による救済へ切り替える。
  const auto unseeded_node_stop_limit = std::min(ctx.unseeded_node_limit, probe.node_stop_limit);
  ctx.unseeded_node_stop_limit = unseeded_node_stop_limit;
  local_core->pv_node_end_ = PvWorkBudget::End(ctx.shared_start_nodes, unseeded_node_stop_limit);
  if (!independent_leaf && unseeded_node_stop_limit == 0) {
    local_core->pv_node_end_ = PvWorkBudget::End(ctx.shared_start_nodes, probe.node_stop_limit);
    local_core->isolated_seeds_.source = &certified_repair_state_;
  }
  if (private_gc) {
    local_core->private_gc_next_nodes_ = monitor_.NodeCount();
    local_core->MaybeCollectGarbage(n);
  }
  if (ProbePrivatePressureStopped(n, ctx, *local_core, probe)) {
    return probe;
  }
  if (!guide_table) {
    if (RunProbeIsolatedSearch(n, ctx, probe, local_core)) {
      return probe;
    }
  } else {
    probe.search_reason = "current_tt_guide_only";
  }
  if (ordinary_without_h_capacity) {
    probe.context_restored = ctx.before.Matches(n);
    return probe;
  }
  if (guide_table || CanReadPvActualCertificate(probe.result, max_len, actual_read_max_len)) {
    // 専有TTは認証中に更新しない。physical readとcontext/max_len再読を分けて観測する。
    tt::ImmutableDebugSnapshotCache guide_cache;
    std::map<PvWitnessContext, std::pair<MateLen, Move16>> observed_guides;
    const std::function<bool()> slot_read = [&] { return consume() && PvWorkBudget::ReadScope::Consume(); };
    const auto read_selection = [&](const Node& node,
                                    bool* snapshot_complete = nullptr) -> std::optional<tt::detail::SelectedFinal> {
      tt::detail::StrictProvenFinalSelection selection;
      const auto select = [&](const tt::Context& context, const tt::EntrySnapshot& entry) {
        if (entry.IsProven()) {
          tt::detail::SelectStrictProvenFinal(context, entry, selection);
        }
        return true;
      };
      // 通常TTはslot snapshotを毎回取得する。immutable cacheや数値証明へ流用しない。
      const bool complete =
          guide_table ? guide_table->ForEachEntryBudgeted(
                            node, slot_read,
                            [&](const tt::Context& context, const tt::EntrySnapshot& entry, std::size_t) {
                              return select(context, entry);
                            },
                            [&](const tt::Entry*) { ++probe.certificate_slots; })
                      : probe.table->ForEachImmutableEntryBudgeted(
                            node, guide_cache, slot_read, select, [&](const tt::Entry*) { ++probe.certificate_slots; });
      if (snapshot_complete) {
        *snapshot_complete = complete;
      }
      return complete ? selection.selected : std::nullopt;
    };
    const auto local_guide = [&](const Node& node) -> std::optional<Move> {
      const auto selected = read_selection(node);
      if (!selected) {
        return std::nullopt;
      }
      observed_guides[WitnessContext(node)] = {selected->len, selected->pv_move};
      const auto move = selected->pv_move == Move16{MOVE_NONE} ? MOVE_NONE : node.Pos().to_move(selected->pv_move);
      return move;
    };
    PvProofCertificateReadStatus status;
    PvProofCertificateReadDiagnostics diagnostics;
    // この索引はログの計数専用。通常proofの順序/認証/予算には使わない。
    diagnostics.collect_duplicate_context_reads = pv_env_.trace;
    // ORの任意短縮には1/4枠、選択済み合駒と全AND比較依存には親予約控除後の残容量を渡す。
    // 累計proof予約・read/logical cap・live memory上限は維持し、失敗した予約も返さない。
    if (normal_rule && !independent_leaf) {
      diagnostics.fresh_node_limit =
          (comparison_child_dependency || n.GetNodeType() == NodeType::kAndNode)
              ? certificate_node_limit
              : std::max<std::uint64_t>(1, PvWorkBudget::ProofBytes() / 4 / PvWorkBudget::kBytesPerActualNode);
    }
    diagnostics.compare_reuse_after_guide = true;
    // 終端直前のguide欠損を反証にせず、3手以内だけ全合法応手で具体化する。
    // 数値上界・soft終端は採用根拠にせず、既存のconsume/全AND認証を通す。
    diagnostics.recover_missing_short_mate = normal_rule && (guide_table || private_gc);
    if (normal_rule) {
      diagnostics.reuse_max_len = [&](const Node& node) -> std::optional<MateLen> {
        const auto relative = node.GetDepth() - before[4];
        return relative >= max_len.Len() ? MateLen::Zero() : max_len - relative;
      };
    }
    // cold比較は短いHへの置換でR strategyを失わぬよう、元Hを保持したまま独立に読める。
    if (!independent_leaf && !cold_comparison) {
      const auto completed_rule = [this, before, max_len,
                                   normal_rule](const Node& node) -> std::shared_ptr<const OwnedPvRuleProof> {
        if (!normal_rule) {
          return nullptr;
        }
        const auto relative = node.GetDepth() - before[4];
        const auto node_max_len = relative >= max_len.Len() ? MateLen::Zero() : max_len - relative;
        const auto owned = certified_repair_state_.FindRule(node, node_max_len);
        return owned && owned->strict && owned->actual_unused == 0 ? owned : nullptr;
      };
      diagnostics.certified_reuse = [this, completed_rule](const Node& node, MateLen remaining) {
        // R達成済みのstrategyを実Hのまま共有する。R長をH上限へ流用しない。
        const auto owned = completed_rule(node);
        if (owned && owned->root->actual_root->Update().len <= remaining) {
          return owned->root->actual_root;
        }
        return certified_repair_state_.FindActualRoot(WitnessContext(node), remaining);
      };
      diagnostics.prefer_certified_rule = [completed_rule](const Node& node, const auto& retained) {
        const auto owned = completed_rule(node);
        return owned && owned->root->actual_root == retained;
      };
    }
    diagnostics.guided_upper = [&](const Node& node) -> std::optional<MateLen> {
      // 広いH上限でも短い攻めの候補を失わない。readerはこの値をH capには使わない。
      const auto found = observed_guides.find(WitnessContext(node));
      return found == observed_guides.end() ? std::nullopt : std::optional{found->second.first};
    };
    // 探索済み専有TTの再構成順は維持する。通常TTからのread-only guide取得だけを前置する。
    if (normal_rule && guide_table) {
      diagnostics.request_max_len = [&](const Node& node) -> std::optional<MateLen> {
        const auto relative = node.GetDepth() - before[4];
        return relative >= max_len.Len() ? MateLen::Zero() : max_len - relative;
      };
    }
    if (normal_rule && guide_table) {
      diagnostics.and_response_hint = [&](const Node& node) -> std::optional<MateLen> {
        bool snapshot_complete = false;
        const auto hint = read_selection(node, &snapshot_complete);
        diagnostics.and_response_hint_stopped = diagnostics.and_response_hint_stopped || !snapshot_complete;
        return hint && hint->len < MateLen::MaxLen() ? std::optional{hint->len} : std::nullopt;
      };
    }
    if (normal_rule && guide_table) {
      // 通常ShortenMateの防御選択を完成Hへ伝える。slot未完はstopとしてラッチし、別tieへ再開しない。
      diagnostics.and_selection_hint = [&](const Node& node) -> std::optional<Move> {
        bool snapshot_complete = false;
        const auto hint = read_selection(node, &snapshot_complete);
        diagnostics.and_response_hint_stopped = diagnostics.and_response_hint_stopped || !snapshot_complete;
        const auto move = hint && hint->pv_move != Move16{MOVE_NONE} ? std::optional{node.Pos().to_move(hint->pv_move)}
                                                                     : std::nullopt;
        return move;
      };
    }
    const auto provide_alternatives = [&](Node& node, MateLen node_max_len, bool require_short_hint) {
      const auto found = observed_guides.find(WitnessContext(node));
      const Move old_move = found == observed_guides.end() || found->second.second == Move16{MOVE_NONE}
                                ? MOVE_NONE
                                : node.Pos().to_move(found->second.second);
      return GeneratePvCertificateAlternativeGuides(node, node_max_len, old_move, require_short_hint,
                                                    static_cast<bool>(actual_cap_override), consume, read_selection,
                                                    diagnostics);
    };
    // 欠損guideのfallbackは長い上界hintでも実Hを読む。短縮優先の条件を回復へ漏らさない。
    diagnostics.alternative_guides = [&](Node& node, MateLen node_max_len) {
      return provide_alternatives(node, node_max_len, false);
    };
    if (normal_rule && guide_table) {
      diagnostics.short_alternative_guides = [&](Node& node, MateLen node_max_len) {
        return provide_alternatives(node, node_max_len, true);
      };
    }
    if (compose_rule) {
      if (!virtual_proof_ledger_) {
        virtual_proof_ledger_ = MakePvMemoryOwned<PvVirtualProofLedger>(sizeof(PvVirtualProofLedger) + 96);
      }
      if (!virtual_proof_ledger_) {
        probe.certificate_reason = "memory_cap";
        probe.certificate_capacity_reason = "memory_cap";
        probe.context_restored = true;
        return probe;
      }
      diagnostics.on_completed = [&](Node& current, const auto& completed) {
        // 目標以内の完成H枝はkActualで足りる。短縮不要なV台帳で親の依存容量を埋めない。
        const auto relative = current.GetDepth() - before[4];
        const auto node_max_len = relative >= max_len.Len() ? MateLen::Zero() : max_len - relative;
        if (normal_rule && completed->Update().len <= node_max_len) {
          return consume();
        }
        return virtual_proof_ledger_->Observe(current, completed, consume, ctx.consume_many);
      };
    }
    probe.actual_certificate_cap = actual_read_max_len.value_or(max_len);
    std::uint64_t owner_pool_reads = 0;
    if (CompareAllAndDefenses(n, ctx, local_guide, probe, owner_pool_reads)) {
      return probe;
    }
    diagnostics.fresh_node_limit = std::min(diagnostics.fresh_node_limit, PvWorkBudget::FreshHScope::Remaining());
    probe.certificate = ReadBoundedPvProofCertificate(
        n, probe.actual_certificate_cap, local_guide, consume, forced_root_move, &status, &diagnostics,
        std::min(certificate_node_limit,
                 PvWorkBudget::ReadCapacity() - std::min(owner_pool_reads, PvWorkBudget::ReadCapacity())),
        read_depth_limit);
    probe.alternative_attempts = diagnostics.alternative_attempts;
    probe.alternative_successes = diagnostics.alternative_successes;
    probe.short_alternative_attempts = diagnostics.short_alternative_attempts;
    probe.certificate_reads = status.reads;
    probe.certificate_duplicate_contexts = diagnostics.duplicate_context_reads;
    probe.certificate_duplicate_contexts_collected = diagnostics.collect_duplicate_context_reads;
    probe.certificate_reused_nodes = diagnostics.reused_logical_nodes;
    probe.certificate_reason = status.reason;
    probe.certificate_capacity_reason = status.capacity_reason;
    probe.certificate_read_limit_hit = status.read_limit_hit;
    probe.certificate_logical_limit_hit = status.logical_limit_hit;
    probe.certificate_stop_hit = status.stop_hit;
    probe.certificate_failed_context = status.context;
    probe.certificate_failed_logical_nodes = status.failed_logical_nodes;
    std::uint64_t rule_diagnostic_reads = owner_pool_reads;
    if (probe.certificate && compose_rule) {
      ComposeProbeVirtualRule(n, ctx, probe, local_core, status, rule_diagnostic_reads);
    }
  }
  probe.validation_nodes = ProbeCountedNodes(ctx) - probe.search_nodes;
  probe.validation_ms = ProbeElapsed(ctx) - probe.search_ms;
  probe.context_restored = ctx.before.MatchesPosition(n);
  if (normal_rule && compose_rule && !independent_leaf && !comparison_child_dependency && probe.context_restored &&
      probe.certificate && probe.rule_certificate && probe.certificate_reused_nodes == 0 &&
      probe.certificate_reason == std::string_view{"certified"} &&
      probe.rule_certificate->kind == PvRuleProofKind::kActual && !probe.rule_certificate->batch &&
      !probe.rule_certificate->or_child && probe.rule_certificate->and_children.empty() &&
      probe.rule_certificate->projection && !PvRuleReplayActivity::Active() && n.HasReceiptSupportedHistory() &&
      !n.RepetitionStartOrInferior() && !PvWorkBudget::ReadScope::Stopped() && consume()) {
    const auto frozen = MakePvMemoryOwned<const PvRuleProofNode>(sizeof(PvRuleProofNode) + 96, *probe.rule_certificate);
    if (frozen && ctx.before.Matches(n) &&
        HasCompletedPvProofRootContract(n, *probe.certificate, probe.actual_certificate_cap, forced_root_move,
                                        certificate_node_limit)) {
      PvCompletedOwnerReceipt value{n, certified_repair_state_.receipt_session, *probe.certificate, frozen};
      const auto bytes = value.EstimatedBytes();
      const auto owner = MakePvMemoryOwned<const PvCompletedOwnerReceipt>(bytes, std::move(value));
      if (owner && !PvWorkBudget::ReadScope::Stopped() && consume() &&
          owner->Matches(n, certified_repair_state_.receipt_session) &&
          certified_repair_state_.RetainCompletedOwner(n, owner, consume)) {
        probe.rule_certificate = owner->Rule();
        probe.completed_owner = owner;
      }
    }
  }
  probe.validation_nodes = ProbeCountedNodes(ctx) - probe.search_nodes;
  probe.validation_ms = ProbeElapsed(ctx) - probe.search_ms;
  probe.context_restored = ctx.before.Matches(n);
  return probe;
}

// 親が保持する完成ownerと子の完成Hから、全AND応手を比較して親の完成ownerを合成する。
// probeをそのまま返すべきときtrueを返す。
bool SearchCore::CompareAllAndDefenses(Node& n,
                                       const CertifiedRepairProbeContext& ctx,
                                       const std::function<std::optional<Move>(const Node&)>& local_guide,
                                       CertifiedRepairProbe& probe,
                                       std::uint64_t& owner_pool_reads) {
  const auto& consume = *ctx.consume;
  const auto& before = ctx.before.context;
  const auto max_len = ctx.max_len;
  const auto certificate_node_limit = ctx.certificate_node_limit;
  const auto read_depth_limit = ctx.read_depth_limit;
  const auto& forced_root_move = ctx.forced_root_move;
  if (ctx.normal_rule && ctx.compose_rule && ctx.guide_table && !ctx.independent_leaf &&
      !ctx.comparison_child_dependency && !PvRuleReplayActivity::Active() && n.HasReceiptSupportedHistory() &&
      std::any_of(certified_repair_state_.rule_proofs.begin(), certified_repair_state_.rule_proofs.end(),
                  [](const auto& owned) { return static_cast<bool>(owned.completed_owner); })) {
    const auto owner_pool_limit = PvWorkBudget::ReadCapacity();
    PvWorkBudget::ReadScope owner_pool{[&] {
      if (owner_pool_reads >= owner_pool_limit) {
        return false;
      }
      ++owner_pool_reads;
      return true;
    }};
    bool exact_child = false;
    const auto check_child = [&](Move move) {
      if (!consume() || !IsUsablePvMove(n, move) || n.RepetitionStartOrInferiorAfter(move)) {
        return;
      }
      const auto scope = n.DoMoveScoped(move);
      exact_child = exact_child ||
                    static_cast<bool>(certified_repair_state_.FindCompletedOwner(n, probe.actual_certificate_cap - 1));
    };
    if (n.GetNodeType() == NodeType::kOrNode) {
      const auto selected = forced_root_move ? forced_root_move : local_guide(n);
      if (selected) {
        check_child(*selected);
      }
    } else {
      for (const auto move : MoveList<LEGAL_ALL>{n.Pos()}) {
        check_child(move);
        if (exact_child) {
          break;
        }
      }
    }
    if (exact_child) {
      PvCompletedOwnerStatus owner_status;
      std::uint64_t acquired_reads = 0, missing = 0;
      const auto provider = [&](Node& child, MateLen cap) {
        auto owned = certified_repair_state_.FindCompletedOwner(child, cap);
        if (owned) {
          return owned;
        }
        ++missing;
        PvCompletedOwnerStatus acquisition;
        const auto fresh = ReadCompletedOwnerProof(child, certified_repair_state_.receipt_session, cap, local_guide,
                                                   consume, acquisition, certificate_node_limit, read_depth_limit - 1);
        acquired_reads += acquisition.fresh_child_reads;
        probe.certificate_owner_fresh_nodes += acquisition.fresh_h_nodes;
        if (!fresh && acquisition.completed_h) {
          certified_repair_state_.Retain(*acquisition.completed_h);
        }
        if (fresh) {
          certified_repair_state_.RetainCompletedOwner(child, fresh, consume);
        }
        return fresh;
      };
      const auto owner = ComposeCompletedOwnerOneStep(
          n, certified_repair_state_.receipt_session, probe.actual_certificate_cap, local_guide, provider, consume,
          owner_status, certificate_node_limit, read_depth_limit, forced_root_move);
      probe.certificate_owner_fresh_nodes += owner_status.fresh_h_nodes;
      if (owner_status.completed_h) {
        certified_repair_state_.Retain(*owner_status.completed_h);
      }
      if (owner && owner->Rule()->rule_upper <= max_len && consume() && !PvWorkBudget::ReadScope::Stopped() &&
          ctx.before.Matches(n) && certified_repair_state_.RetainCompletedOwner(n, owner, consume)) {
        probe.certificate = owner->Actual();
        probe.rule_certificate = owner->Rule();
        probe.completed_owner = owner;
        probe.certificate_reads = owner_status.new_parent_reads + acquired_reads;
        // owner取得/親Hの割当は各成功/失敗直後に一度だけ計上済み。
        probe.certificate_reused_nodes = owner_status.reused_logical_nodes;
        probe.certificate_reason = "certified";
        probe.certificate_capacity_reason = "none";
        probe.context_restored = owner->Matches(n, certified_repair_state_.receipt_session);
        probe.validation_nodes = ProbeCountedNodes(ctx) - probe.search_nodes;
        probe.validation_ms = ProbeElapsed(ctx) - probe.search_ms;
        probe.rule_pool_remaining = owner_pool_limit - std::min(owner_pool_limit, owner_pool_reads);
        return true;
      }
    }
    if (PvWorkBudget::ReadScope::Stopped()) {
      probe.certificate_reason = "shared_read_cap";
      probe.certificate_capacity_reason = "read_limit";
      probe.certificate_stop_hit = true;
      probe.certificate_read_limit_hit = true;
      probe.context_restored = before == WitnessContext(n) && ctx.before.sfen == n.Pos().sfen();
      return true;
    }
  }
  return false;
}

bool SearchCore::ProbePrivatePressureStopped(Node& n,
                                             const CertifiedRepairProbeContext& ctx,
                                             const SearchCore& local_core,
                                             CertifiedRepairProbe& probe) {
  if (!local_core.private_gc_pressure_stop_) {
    return false;
  }
  probe.result = tt::SearchResult::MakeFirstVisit(1, 1);
  probe.search_reason = "private_tt_pressure";
  probe.certificate_reason = "private_tt_pressure";
  probe.certificate_stop_hit = true;
  probe.search_nodes = ProbeCountedNodes(ctx);
  probe.search_ms = ProbeElapsed(ctx);
  probe.context_restored = ctx.before.Matches(n);
  return true;
}

std::uint64_t SearchCore::ProbeCountedNodes(const CertifiedRepairProbeContext& ctx) const {
  return monitor_.NodeCount() - ctx.shared_start_nodes;
}

TimePoint SearchCore::ProbeElapsed(const CertifiedRepairProbeContext& ctx) const {
  return monitor_.ElapsedMs() - ctx.shared_start_ms;
}

// ProbeCertifiedRepair の専有TTでの探索。probeをそのまま返すべきときtrueを返す。
// p99 しきい値導入時点で超過している既存関数 (複雑度=156, lines=228, statements=190, nest=6)。分割は行わない。
// NOLINTNEXTLINE(readability-function-cognitive-complexity,readability-function-size)
bool SearchCore::RunProbeIsolatedSearch(Node& n,
                                        const CertifiedRepairProbeContext& ctx,
                                        CertifiedRepairProbe& probe,
                                        std::unique_ptr<SearchCore>& local_core) {
  const auto max_len = ctx.max_len;
  const auto& consume = *ctx.consume;
  const auto& actual_cap_override = ctx.actual_cap_override;
  const auto& forced_root_move = ctx.forced_root_move;
  const bool independent_leaf = ctx.independent_leaf;
  const auto& refinement_max_len = ctx.refinement_max_len;
  const bool normal_rule = ctx.normal_rule;
  const bool native_capture_rule = ctx.native_capture_rule;
  const auto& before = ctx.before;
  IsolatedProbeBudget budget{*ctx.consume};
  if (forced_root_move && (n.GetNodeType() != NodeType::kOrNode || !IsUsablePvMove(n, *forced_root_move))) {
    probe.search_reason = "invalid_forced_or_move";
    probe.context_restored = true;
    return true;
  }
  local_core->PushExpansion(n, VisitState::kFirstVisit, probe.search_len, ExactLenTag{});
  if (forced_root_move) {
    // ORの取得候補をreaderと一致させる。遅延候補を開いてからOR根だけを限定する。
    // 子の全合法AND応手は除外しない。
    local_core->GetTopExpansion().RevealAll();
    for (const auto& child : MovePicker{n}) {
      if (child.move != *forced_root_move) {
        local_core->GetTopExpansion().Exclude(child.move);
      }
    }
  }
  probe.result = local_core->SearchImplCore(n, {kInfinitePnDn, kInfinitePnDn}, probe.search_len, budget, nullptr,
                                            std::nullopt, PvUpdateMode::kIncremental);
  if (!independent_leaf && ctx.unseeded_node_stop_limit > 0 && ctx.unseeded_node_stop_limit < probe.node_stop_limit &&
      ProbeCountedNodes(ctx) >= ctx.unseeded_node_stop_limit && !budget.ShouldStop() && consume()) {
    // counter/TT/残時間を保持し、元の3M上限までだけ再開する。全体stopは解除しない。
    local_core->pv_node_end_ = PvWorkBudget::End(ctx.shared_start_nodes, probe.node_stop_limit);
    if (!local_core->ShouldStop()) {
      local_core->isolated_seeds_.source = &certified_repair_state_;
      probe.result = local_core->SearchImplCore(n, {kInfinitePnDn, kInfinitePnDn}, probe.search_len, budget, nullptr,
                                                std::nullopt, PvUpdateMode::kIncremental);
    }
  }
  local_core->PopExpansion();
  if (ProbePrivatePressureStopped(n, ctx, *local_core, probe)) {
    return true;
  }
  // refinement後の規則値を混ぜず、最初の通常Strict探索の完了値を明示的に保存する。
  const auto& history = n.MovesFromStart();
  const auto upper = probe.result.SearchedLen();
  if (native_capture_rule && probe.result.Pn() == 0 && upper < MateLen::MaxLen() && !budget.ShouldStop() &&
      !local_core->ShouldStop() && !local_core->private_gc_pressure_stop_ && !ShouldStop() && before.Matches(n)) {
    const auto depth = n.GetDepth();
    std::size_t pushed = 0, published = 0;
    const auto restore = Defer([&] {
      while (pushed) {
        n.UndoMove();
        --pushed;
      }
    });
    auto result = probe.result;
    const auto cap = std::min<std::size_t>(kMaxDepthFromRoot - depth, upper.Len() + 1);
    for (std::size_t i = 0; i < cap && result.Pn() == 0 && result.SearchedLen() < MateLen::MaxLen(); ++i) {
      const auto& data = result.GetProvenData();
      const MateLen remaining{upper.Len() - static_cast<std::uint32_t>(i)};
      if (result.SearchedLen() > remaining || !hand_is_equal_or_superior(n.OrHand(), data.proof_hand) ||
          (data.pv_move != MOVE_NONE &&
           (!IsUsablePvMove(n, data.pv_move) || n.RepetitionStartOrInferiorAfter(data.pv_move))) ||
          !consume() || ShouldStop() || local_core->ShouldStop()) {
        break;
      }
      // 詰み探索の選択鎖だけを各現在contextへ戻す。完成H/Rや完成鎖を作らない。
      tt_.Store(n, result);
      ++published;
      if (result.SearchedLen() == MateLen::Zero() || data.pv_move == MOVE_NONE || !IsUsablePvMove(n, data.pv_move) ||
          n.RepetitionStartOrInferiorAfter(data.pv_move)) {
        break;
      }
      n.DoMove(data.pv_move);
      ++pushed;
      result = probe.table->Retrieve<LookupMode::kExactLen>(n, MateLen::MaxLen()).result;
    }
    probe.native_capture_tt_store_attempted = published > 0;
  }
  if (!before.Matches(n)) {
    probe.context_restored = false;
    probe.certificate_reason = "ordinary_chain_context";
    return true;
  }
  const bool ordinary_capture = native_capture_rule;
  if (!independent_leaf && probe.result.Pn() == 0 && (probe.result.SearchedLen() > max_len || ordinary_capture) &&
      (!actual_cap_override || max_len >= *actual_cap_override) && consume()) {
    // 長い上界を最短値と扱わず、既存ResolveMate/ShortenMateで同じ専有TTと残deadlineだけを使う。
    probe.table->Store(n, probe.result);
    PieceCount unused{};
    // より厳しい有限max_lenへのrefinementで、親の改善目標を満たした合法手順まで使い切らない。
    // 線形手順で探索だけを止め、採用は同じ残予算の全AND証明とR検証に委ねる。
    if (normal_rule && refinement_max_len) {
      local_core->optional_pv_refinement_max_len_ = forced_root_move ? *refinement_max_len - 1 : *refinement_max_len;
    }
    std::optional<MovesFromRoot> refined;
    if (forced_root_move) {
      // refinementも同じOR辺の子だけで行い、別の攻めの短縮値を根へ混ぜない。
      std::optional<tt::SearchResult> child_result;
      {
        const auto scope = n.DoMoveScoped(*forced_root_move);
        const auto child_pv = local_core->ConstructPv(
            n,
            {probe.result.SearchedLen() - 1,
             [&](const MovesFromRoot& pv) { return ValidatePvSuffix(n, pv, nullptr) && IsStrictPvTerminal(n, pv); }},
            {&unused});
        if (child_pv && !local_core->private_gc_pressure_stop_) {
          refined = MovesFromRoot{};
          refined->Push(*forced_root_move);
          for (const Move move : *child_pv) {
            refined->Push(move);
          }
          if (child_pv->size() < static_cast<std::size_t>(max_len.Len()) && ValidatePvSuffix(n, *child_pv, nullptr) &&
              IsStrictPvTerminal(n, *child_pv)) {
            const auto value = probe.table->Retrieve<LookupMode::kExactLen>(n, max_len - 1).result;
            if (value.Pn() == 0 && value.SearchedLen() < max_len) {
              child_result = value;
            }
          }
        }
      }
      if (child_result) {
        probe.result = MakeSearchResult(
            MakeProvenOrNodeValue(n, *forced_root_move, LookupFromSearchResult(n.OrHand(), *child_result)),
            *forced_root_move);
      }
    } else {
      std::shared_ptr<const PvOrdinaryRuleResult> ordinary;
      refined = local_core->ConstructPv(
          n,
          {probe.result.SearchedLen(),
           [&](const MovesFromRoot& pv) { return ValidatePvSuffix(n, pv, nullptr) && IsStrictPvTerminal(n, pv); }},
          {&unused, ordinary_capture ? &ordinary : nullptr});
      if (ordinary && before.Matches(n) && ordinary->context_ == WitnessContext(n) &&
          ordinary->owner_ == n.ReceiptOwnerIdentity() && ordinary->sfen_.View() == n.Pos().sfen() &&
          std::equal(ordinary->history_.begin(), ordinary->history_.end(), history.begin(), history.end()) &&
          std::equal(ordinary->modes_.begin(), ordinary->modes_.end(), n.RepetitionModesFromStart().begin(),
                     n.RepetitionModesFromStart().end()) &&
          ordinary->update_.len <= refinement_max_len.value_or(max_len) && !budget.ShouldStop() &&
          !local_core->ShouldStop() && !ShouldStop()) {
        std::size_t pushed = 0, stores = 0;
        bool complete = true;
        {
          const auto restore = Defer([&] {
            while (pushed) {
              n.UndoMove();
              --pushed;
            }
          });
          auto item = ordinary->witness_;
          while (item) {
            if (!consume() || ShouldStop() || local_core->ShouldStop() || item->Repair() || item->Update().pn != 0 ||
                item->Update().dn != kInfinitePnDn || item->Update().len <= MateLen::Zero() ||
                item->Update().len >= MateLen::MaxLen() || item->Update().repetition_start != kMaxDepthFromRoot ||
                pushed > ordinary->update_.len.Len() ||
                item->Update().len.Len() != ordinary->update_.len.Len() - pushed ||
                item->Context() != WitnessContext(n) || !hand_is_equal_or_superior(n.OrHand(), item->Update().hand)) {
              complete = false;
              break;
            }
            const auto move = item->GetMove();
            if (move != MOVE_NONE && (!IsUsablePvMove(n, move) || n.RepetitionStartOrInferiorAfter(move))) {
              complete = false;
              break;
            }
            LookupEntry entry;
            static_cast<NodeValue&>(entry) = item->Update();
            // 通常の entry としてだけ保存する。通常Storeは既存protected/complete tupleを変更しない。
            tt_.Store(n, MakeSearchResult(entry, move));
            ++stores;
            if (move == MOVE_NONE) {
              complete = false;
              break;
            }
            if (pushed >= ordinary->update_.len.Len()) {
              complete = false;
              break;
            }
            n.DoMove(move);
            ++pushed;
            item = item->Next();
            if (!item) {
              complete = pushed == ordinary->update_.len.Len() && n.GetNodeType() == NodeType::kAndNode &&
                         n.Pos().in_check() && n.Pos().is_mated() &&
                         Count(n.OrHand()) == ordinary->update_.effective_unused;
            }
          }
        }
        const bool restored = before.Matches(n);
        probe.native_capture_tt_store_attempted = probe.native_capture_tt_store_attempted || stores > 0;
        if (reporter_) {
          DiagStream() << "pv ordinary rule transfer R=" << ordinary->update_.len << " store_calls=" << stores
                       << " complete=" << complete << " restored=" << restored;
        }
        if (complete && restored && !budget.ShouldStop() && !local_core->ShouldStop() &&
            !local_core->private_gc_pressure_stop_ && !ShouldStop()) {
          probe.search_nodes = ProbeCountedNodes(ctx);
          probe.search_ms = ProbeElapsed(ctx);
          probe.context_restored = true;
          probe.certificate_reason = "ordinary_rule_hint";
          return true;  // Hは未知のまま。主側の通常ShortenMate/ResolveMateへ候補を戻す。
        }
      }
      if (!local_core->private_gc_pressure_stop_ && refined &&
          refined->size() <= static_cast<std::size_t>(max_len.Len()) && ValidatePvSuffix(n, *refined, nullptr) &&
          IsStrictPvTerminal(n, *refined)) {
        const auto value = probe.table->Retrieve<LookupMode::kExactLen>(n, max_len).result;
        if (value.Pn() == 0 && value.SearchedLen() <= max_len) {
          probe.result = value;
        }
      }
    }
  }
  if (ProbePrivatePressureStopped(n, ctx, *local_core, probe)) {
    return true;
  }
  probe.local_node_limit_hit = local_core->pv_node_end_ && monitor_.NodeCount() >= *local_core->pv_node_end_;
  probe.search_nodes = ProbeCountedNodes(ctx);
  probe.search_seed_hits = local_core->isolated_seeds_.hits;
  probe.search_ms = ProbeElapsed(ctx);
  probe.stop_reason = monitor_.StopReason();
  if (ProbeCountedNodes(ctx) >= probe.node_stop_limit) {
    probe.stop_reason |= kNodeLimit;
  }
  if (!probe.result.IsFinal()) {
    probe.search_reason = budget.exhausted                                 ? "stage_budget"
                          : (probe.stop_reason & kNodeLimit)               ? "node_limit"
                          : probe.result.SearchedLen() >= probe.search_len ? "search_length_boundary"
                                                                           : "finite_call_unknown";
  }
  probe.table->Store(n, probe.result);
  if (!actual_cap_override && probe.result.Pn() == 0 && probe.result.SearchedLen() > max_len) {
    probe.certificate_reason = "proven_above_target";
  }
  return false;
}

// 完成Hと独立Bから輸送したnative Hを集め、完成R（規則証明）をprobeへ載せる。
// p99 しきい値導入時点で超過している既存関数 (複雑度=320, lines=589, statements=447, nest=6)。分割は行わない。
// NOLINTNEXTLINE(readability-function-cognitive-complexity,readability-function-size)
void SearchCore::ComposeProbeVirtualRule(Node& n,
                                         const CertifiedRepairProbeContext& ctx,
                                         CertifiedRepairProbe& probe,
                                         std::unique_ptr<SearchCore>& local_core,
                                         PvProofCertificateReadStatus& status,
                                         std::uint64_t& rule_diagnostic_reads) {
  const auto& consume = *ctx.consume;
  const auto max_len = ctx.max_len;
  const auto guide_table = ctx.guide_table;
  const auto guide_actual_cap = ctx.guide_actual_cap;
  const bool normal_rule = ctx.normal_rule;
  const Depth read_depth_limit = ctx.read_depth_limit;
  const auto& before = ctx.before.context;
  const auto pool_limit = PvWorkBudget::ReadCapacity();
  auto& ledger = *virtual_proof_ledger_;
  const auto virtual_reads_before = ledger.physical_reads;
  const auto outer_root_depth = n.GetDepth();
  PvInterpositionVerificationStatus rule_status;
  PvRuleCompositionCoverage coverage;
  const auto available_reads = [&] {
    const auto used =
        status.reads + rule_diagnostic_reads + rule_status.reads + ledger.physical_reads - virtual_reads_before;
    return used >= pool_limit ? std::uint64_t{0} : pool_limit - used;
  };
  bool selection_stopped = false;
  const auto shared_consume = [&] {
    selection_stopped = selection_stopped || !consume() || available_reads() == 0;
    return !selection_stopped;
  };
  // 完成時観測の完全contextを出力する。初期SFENはwrapperのfixture metadataと結ぶ。
  if (!normal_rule) {
    for (auto& item : ledger.requests) {
      if (!shared_consume()) {
        break;
      }
      auto& request = item.second;
      if (request.printed) {
        continue;
      }
      request.printed = true;
      auto stream = DiagStream();
      stream << "pv virtual context parent=";
      for (const auto value : request.parent.ToArray()) {
        stream << value << ",";
      }
      stream << " native=";
      for (const auto value : request.native.ToArray()) {
        stream << value << ",";
      }
      stream << " adjusted=";
      for (const auto value : request.adjusted.ToArray()) {
        stream << value << ",";
      }
      stream << " drop=" << request.drop << " capture=" << request.capture << " C_H=" << request.observed_cap
             << " native_completed=" << static_cast<bool>(request.native_proof)
             << " native_H=" << (request.native_proof ? request.native_proof->Update().len : MateLen::MaxLen())
             << " parent_sfen=" << request.parent_sfen << " native_sfen=" << request.native_sfen
             << " adjusted_sfen=" << request.adjusted_sfen << " history=";
      for (const auto move : request.history) {
        stream << move << ",";
      }
    }
  }
  std::unique_ptr<tt::TranspositionTable> virtual_search_table;
  std::optional<MateLen> virtual_private_query;
  const auto acquire = [&](PvVirtualProofLedger::Request& request, bool adjusted, MateLen cap) {
    if (std::string_view{ledger.reason} != "ready") {
      request.reason = ledger.reason;
      return;
    }
    if (ledger.calls >= PvVirtualProofLedger::kCalls || ledger.NodesExhausted()) {
      request.reason = "cumulative_budget";
      return;
    }
    const auto read_limit = ledger.AvailableReads(available_reads());
    if (!read_limit) {
      request.reason = ledger.bytes >= PvVirtualProofLedger::kByteLimit ? "memory_cap" : "read_reserve";
      return;
    }
    const auto start_nodes = monitor_.NodeCount();
    const auto started = std::chrono::steady_clock::now();
    const auto node_limit = ledger.NextNodeLimit();
    bool stopped = false;
    const auto bounded = [&] {
      stopped = stopped || !shared_consume() || monitor_.NodeCount() - start_nodes >= node_limit;
      return !stopped;
    };
    ++ledger.calls;
    CertifiedRepairProbe virtual_status;
    const auto actual_cap = CalcShortenSearchLen(cap);  // native HにはC以下を要求しない。adjusted Rの目標Cとは別。
    const auto private_query = adjusted ? std::min(actual_cap, cap + 2) : actual_cap;
    const bool private_hint_reset =
        virtual_search_table && virtual_private_query && private_query < *virtual_private_query;
    // 長い要求のunknown hintを、短い要求の境界判断へ持ち込まない。履歴別の全証明取得は維持する。
    if (private_hint_reset) {
      virtual_search_table.reset();
    }
    virtual_private_query = private_query;
    const auto proof = local_core->ReadFinitePvVirtualProof(n, actual_cap, bounded, 0, node_limit, read_limit,
                                                            virtual_status, guide_table, &virtual_search_table,
                                                            adjusted ? std::optional{cap} : std::nullopt, true);
    ledger.nodes += monitor_.NodeCount() - start_nodes;
    ledger.ms +=
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    ledger.physical_reads += virtual_status.certificate_reads;
    request.reason = proof ? "completed_actual" : virtual_status.certificate_reason;
    if (proof) {
      const auto cost = proof->root->NodeCount() * (virtual_status.rule_certificate ? 1024 : 512);
      // H/R/node/witness/辺/allocatorの概算を有限ledgerへ予約。
      if (ledger.Charge(cost)) {
        if (adjusted) {
          request.hand_adjusted_proof.reset();
          request.adjusted_proof = proof->root;
          request.adjusted_rule_proof = virtual_status.rule_certificate;
          request.reason = request.AdjustedUpper() <= cap ? "completed_comparison" : virtual_status.certificate_reason;
        } else {
          request.native_proof = proof->root;
        }
        request.proof_bytes += cost;
      } else {
        request.reason = "memory_cap";
      }
    }
  };
  // 捕獲直後の完成native Hから同根のRを有限枠で組み、台帳へ課金する。台帳が使えなければnullptrを返す。
  const auto read_native_rule =
      [&](Node& native, PvVirtualProofLedger::Request& request, MateLen rule_max_len, std::uint64_t virtual_calls,
          int nesting, std::unique_ptr<tt::TranspositionTable>* leaf_table, std::uint64_t& reads) -> const char* {
    if (std::string_view{ledger.reason} != "ready" || ledger.NodesExhausted() || !shared_consume()) {
      return nullptr;
    }
    const auto started = std::chrono::steady_clock::now();
    const auto start_nodes = monitor_.NodeCount();
    const auto node_limit = ledger.NextNodeLimit();
    const auto read_limit = ledger.AvailableReads(available_reads());
    const char* reason = "not_attempted";
    const auto rule = read_limit ? local_core->ReadVirtualNativeRule(
                                       native, request.native_proof, rule_max_len, shared_consume,
                                       {node_limit, virtual_calls, read_limit}, reads, reason, nesting, leaf_table)
                                 : nullptr;
    ledger.nodes += monitor_.NodeCount() - start_nodes;
    ledger.physical_reads += reads;
    ledger.ms +=
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    if (rule && ledger.Charge(request.native_proof->NodeCount() * 512)) {
      request.native_rule_proof = rule;
      request.proof_bytes += request.native_proof->NodeCount() * 512;
    }
    return reason;
  };
  PvWitnessContext selected_parent{}, hand_adjusted_parent{}, batch_parent{};
  std::set<Move> selected_drops, hand_adjusted_drops;
  std::map<Move, PvVirtualProofLedger::Request*> batch_requests;
  std::uint64_t support_logs = 0, support_frames = 0;
  const PvVirtualProofProvider virtual_provider = [&](Node& native, Move drop, Move capture,
                                                      const auto& completed_native,
                                                      MateLen cap) -> std::optional<PvVirtualCaptureEvidence> {
    const auto native_context = WitnessContext(native);
    const PieceType piece = move_dropped_piece(drop);
    PvWitnessContext adjusted_context;
    {
      native.Pos().steal_hand(piece);
      const auto restore = Defer([&] { native.Pos().give_hand(piece); });
      adjusted_context = WitnessContext(native);
    }
    const auto found = ledger.requests.find(adjusted_context);
    if (found == ledger.requests.end()) {
      return std::nullopt;
    }
    auto& request = found->second;
    if (request.native != native_context || request.drop != drop || request.capture != capture ||
        request.history.size() != native.MovesFromStart().size() ||
        !std::equal(request.history.begin(), request.history.end(), native.MovesFromStart().begin()) ||
        request.native_sfen != native.Pos().sfen()) {
      return std::nullopt;
    }
    if (completed_native && !request.hand_adjusted_proof) {
      request.native_proof = completed_native;  // 完成輸送が持つsource ownerは変更しない。
    }
    if (!request.native_proof) {
      const auto source = ledger.sources.find(request.native);
      if (source != ledger.sources.end()) {
        request.native_proof = source->second;
      }
    }
    if (batch_parent != request.parent) {
      batch_parent = request.parent;
      batch_requests.clear();
    }
    batch_requests[drop] = &request;
    ++request.required_uses;
    request.actual_cap_min = std::min(request.actual_cap_min, cap);
    request.actual_cap_max = std::max(request.actual_cap_max, cap);
    // 初回は索引と既完成Vだけを返す。全子Cと独立Bを確認した再試行で同じnative Hを輸送する。
    if (hand_adjusted_parent == request.parent && hand_adjusted_drops.erase(drop) && request.native_proof &&
        request.native_proof->Update().len <= cap && !request.hand_adjusted_tried && request.NeedsAdjustedProof(cap)) {
      request.hand_adjusted_tried = true;
      PvActualHandAdjustedStatus hand_adjusted_status;
      if (std::string_view{ledger.reason} == "ready" && !ledger.NodesExhausted()) {
        const auto started = std::chrono::steady_clock::now();
        const auto read_limit = std::min({std::uint64_t{131072}, available_reads(), ledger.RemainingTotalNodes()});
        bool stopped = false;
        const std::function<bool()> bounded = [&] {
          stopped = stopped || !shared_consume();
          return !stopped;
        };
        std::shared_ptr<const PvHandAdjustedActualProof> hand_adjusted;
        PvProofCertificateReadStatus returned_status;
        std::optional<PvProofCertificate> returned;
        // 小さい完成Hは512読取内で新規全AND認証する。輸送の同応手集合制約へ持駒を混ぜない。
        // 読取・時間・保持量は元の総枠へ課金し、探索/輸送の呼出し上限を増やさない。
        if (request.native_proof->Update().len <= MateLen{6} && request.native_proof->NodeCount() <= 128 && bounded()) {
          returned = ReadReturnedPiecePvProof(native, request.native_proof, piece, cap, bounded, returned_status,
                                              std::min<std::uint64_t>(512, read_limit));
          ledger.physical_reads += returned_status.reads;
          ledger.nodes += returned_status.reads;
          if (returned && ledger.Charge(returned->root->NodeCount() * 512)) {
            request.hand_adjusted_proof.reset();
            request.adjusted_rule_proof.reset();
            request.adjusted_proof = returned->root;
            request.proof_bytes += returned->root->NodeCount() * 512;
            hand_adjusted_status.reason = "fresh_returned_actual";
          }
        }
        const auto remaining_reads = read_limit > returned_status.reads ? read_limit - returned_status.reads : 0;
        if (!returned && remaining_reads && ledger.hand_adjusted_calls < PvVirtualProofLedger::kHandAdjustedCalls &&
            bounded()) {
          ++ledger.hand_adjusted_calls;
          hand_adjusted = RecordPvHandAdjustedActualProof(
              native, request.native_proof, piece, cap, bounded, hand_adjusted_status, remaining_reads,
              std::min<Depth>(kMaxDepthFromRoot - native.GetDepth(), request.native_proof->Update().len.Len() + 1));
          ledger.physical_reads += hand_adjusted_status.reads;
          ledger.nodes += hand_adjusted_status.reads;
        }
        ledger.ms +=
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
        if (hand_adjusted) {
          // source所有参照は既存H。新規保持量は線形witnessとroot/contextだけ。
          const auto cost = sizeof(PvHandAdjustedActualProof) + 64 + hand_adjusted->sfen.capacity() + 1 +
                            hand_adjusted->history.capacity() * sizeof(Move) +
                            (hand_adjusted->projection.update.len.Len() + 1) * (sizeof(PvWitnessNode) + 32);
          if (ledger.Charge(cost)) {
            request.hand_adjusted_proof = hand_adjusted;
            request.adjusted_proof.reset();
            request.adjusted_rule_proof.reset();
            request.proof_bytes += cost;
          } else {
            hand_adjusted_status.reason = "memory_cap";
          }
        }
      } else {
        hand_adjusted_status.reason = "cumulative_budget";
      }
      request.reason = hand_adjusted_status.reason;
    }
    if (request.CanAcquireAdjustedProof(cap) && selected_parent == request.parent && selected_drops.erase(drop)) {
      request.tried = true;
      request.attempted_adjusted_cap = cap;  // 同じ/広いunknownを反復せず、累積予算を維持する。
      if (!request.native_proof) {
        acquire(request, false, request.observed_cap);
      }
      if (request.native_proof && shared_consume()) {
        native.Pos().steal_hand(piece);
        const auto restore = Defer([&] { native.Pos().give_hand(piece); });
        if (WitnessContext(native) != request.adjusted || native.Pos().sfen() != request.adjusted_sfen) {
          request.reason = "adjusted_context_mismatch";
          return std::nullopt;
        }
        const auto source = ledger.sources.find(request.adjusted);
        if (source != ledger.sources.end() && source->second->Update().len <= cap) {
          request.hand_adjusted_proof.reset();
          request.adjusted_proof = source->second;
          request.adjusted_rule_proof.reset();
          request.reason = "exact_source_candidate";
        } else {
          acquire(request, true, cap);
        }
      }
    }
    if (!request.native_proof || request.NeedsAdjustedProof(cap)) {
      return std::nullopt;  // 大きい完成Vは比較証拠の不足であり、除外根拠へ読み替えない。
    }
    // 不成立Vの除外判定は捕獲枝のnative長を使う。探索側と同じく、無駄合を除いたRを一度だけ求める。
    // 除外が親Rを縮めるのは B < C の場合だけなので、目標は C-1 以下に置く。
    if (request.native_rule_proof && request.native_rule_proof->actual_root != request.native_proof) {
      request.native_rule_proof.reset();
      request.native_rule_tried = false;
    }
    const auto native_max_len = std::min(cap, request.native_proof->Update().len) - 1;
    std::uint64_t native_reads = 0;
    const char* native_reason = nullptr;
    if (!request.native_rule_tried && request.native_proof->Update().len > MateLen{1}) {
      native_reason = read_native_rule(native, request, native_max_len, 16, 0, nullptr, native_reads);
    }
    if (native_reason != nullptr) {
      request.native_rule_tried = true;
    }
    PvVirtualCaptureEvidence evidence{capture, request.native_proof, request.adjusted_proof, request.AdjustedUpper()};
    evidence.adjusted_rule_proof = request.adjusted_rule_proof;
    evidence.hand_adjusted_proof = request.hand_adjusted_proof;
    evidence.native_rule_proof = request.native_rule_proof;
    return evidence;
  };
  const PvRuleSupportSelector selector = [&](Node& current, const auto& batch, const auto& plan) {
    selected_drops.clear();
    hand_adjusted_drops.clear();
    ++support_frames;
    const auto context = WitnessContext(current);
    hand_adjusted_parent = context;
    for (const auto index : detail::PlanPvNativeHandAdjustedRows(batch, plan.max_len)) {
      if (!shared_consume()) {
        return false;
      }
      const auto& row = batch.candidates[index];
      const auto found = batch_requests.find(row.move);
      if (batch_parent != context || found == batch_requests.end() || found->second->parent != context) {
        continue;
      }
      const auto& request = *found->second;
      const auto cap = row.child_rule_upper + 1;
      if (request.native_proof && request.native_proof->Update().len <= cap && !request.hand_adjusted_tried &&
          request.NeedsAdjustedProof(cap)) {
        hand_adjusted_drops.insert(row.move);
      }
    }
    // 欠落Vがなければ取得候補は空。非空の候補は固定Bの個別比較だけになる。
    // 完成契約のversionは取得後にreaderが決める。
    const auto acquisition_rows =
        plan.missing.empty() ? plan.missing : detail::PlanPvFixedBaselineAcquisitionRows(batch, plan.max_len);
    bool selected = !acquisition_rows.empty();
    for (const auto index : acquisition_rows) {
      if (!shared_consume()) {
        return false;
      }
      const Move drop = batch.candidates[index].move;
      const auto found = batch_requests.find(drop);
      if (batch_parent != context || found == batch_requests.end() || found->second->parent != context) {
        selected = false;
        break;
      }
      const auto& request = *found->second;
      const MateLen cap = batch.candidates[index].child_rule_upper + 1;
      if (request.NeedsAdjustedProof(cap) && !request.CanAcquireAdjustedProof(cap)) {
        continue;  // 同じ履歴の有限unknownは再実行せず、他の独立比較まで止めない。
      }
    }
    std::uint64_t planned_calls = 0;
    if (selected && ledger.nodes >= PvWorkBudget::Get(PvLimit::kVirtualTotalNodes)) {
      selected = false;
    }
    if (selected) {
      selected_parent = context;
      // 独立Bは完成応手で固定済み。未取得Vと有限unknownの応手は保持して全AND再検証へ渡す。
      for (std::uint64_t count = 0; count < PvVirtualProofLedger::kCalls; ++count) {
        std::optional<std::size_t> best;
        std::uint64_t best_cost = 0;
        for (const auto index : acquisition_rows) {
          if (!shared_consume()) {
            return false;
          }
          const auto& row = batch.candidates[index];
          const auto& request = *batch_requests.at(row.move);
          const auto cap = row.child_rule_upper + 1;
          if (request.NeedsAdjustedProof(cap) && !request.CanAcquireAdjustedProof(cap)) {
            continue;
          }
          const std::uint64_t cost = !request.native_proof + request.NeedsAdjustedProof(row.child_rule_upper + 1);
          if (selected_drops.count(row.move) || cost > PvVirtualProofLedger::kCalls - ledger.calls - planned_calls) {
            continue;
          }
          const bool high = row.child_rule_upper + 1 > plan.max_len;
          if (!best || high > (batch.candidates[*best].child_rule_upper + 1 > plan.max_len) ||
              (high == (batch.candidates[*best].child_rule_upper + 1 > plan.max_len) &&
               (cost < best_cost ||
                (cost == best_cost && row.child_rule_upper > batch.candidates[*best].child_rule_upper)))) {
            best = index;
            best_cost = cost;
          }
        }
        if (!best) {
          break;
        }
        selected_drops.insert(batch.candidates[*best].move);
        planned_calls += best_cost;
      }
      selected = !selected_drops.empty();
    }
    if (selected || (plan.missing.size() && support_logs < 16) || current.GetDepth() == outer_root_depth) {
      if (!shared_consume()) {
        return false;
      }
      ++support_logs;
      for (std::size_t i = 0; i < batch.candidates.size(); ++i) {
        if (!shared_consume()) {
          return false;
        }
      }
    }
    return selected || !hand_adjusted_drops.empty();
  };
  // 形だけの無効合の捕獲直後局面ごとに、完成native Hと同根Rを一度だけ取得し、仮想比較と同じ台帳の総枠へ課金する。
  // Rは1段の除外で届くH<=max_len+1だけ組み、内側の必要V行まで1段入れ子にする。回数をkFarRulesで抑え、
  // 経路非依存のleaf探索TTと失敗記録だけを台帳で共有する。H/R/batchは共有せず、readerが同じ実履歴で再認証する。
  const PvFarCaptureProvider far_capture_provider =
      [&](Node& native, Move drop, Move capture, MateLen far_max_len) -> std::optional<PvVirtualCaptureEvidence> {
    const auto context = WitnessContext(native);
    bool inserted = false;
    auto* const found = ledger.FarCapture(context, drop, capture, far_max_len, inserted);
    if (!found) {
      return std::nullopt;
    }
    auto& request = *found;
    if (inserted) {
      const auto source = ledger.sources.find(context);
      if (source != ledger.sources.end()) {
        request.native_proof = source->second;
        request.reason = "exact_source_candidate";
      } else if (shared_consume()) {
        acquire(request, false, far_max_len);
      }
      std::uint64_t native_reads = 0;
      const auto h = request.native_proof ? request.native_proof->Update().len : MateLen::MaxLen();
      if (h > far_max_len && h <= far_max_len + 1) {
        request.reason = ledger.BuildFarRule(PvVirtualProofLedger::FarRuleKey(context, far_max_len), request, [&] {
          return read_native_rule(native, request, far_max_len, 24, 1, &ledger.far_leaf_table, native_reads);
        });
      }
    }
    if (!request.native_proof || request.drop != drop || request.capture != capture) {
      return std::nullopt;
    }
    PvVirtualCaptureEvidence evidence{capture, request.native_proof, nullptr, MateLen::Zero()};
    evidence.native_rule_proof = request.native_rule_proof;
    return evidence;
  };
  const auto used = status.reads + rule_diagnostic_reads + ledger.physical_reads - virtual_reads_before;
  const auto remaining = used >= pool_limit ? std::uint64_t{0} : pool_limit - used;
  auto rule = ReadComposedPvRuleProof(
      n, probe.certificate->root, shared_consume, coverage, rule_status, remaining, virtual_provider, selector, max_len,
      normal_rule ? PvCaptureMovesProvider{[&](Node& child, Move drop, const auto& step) {
        return ledger.CaptureMoves(child, drop, step);
      }}
                  : PvCaptureMovesProvider{},
      guide_actual_cap ? std::min<Depth>(kMaxDepthFromRoot - n.GetDepth(), read_depth_limit + 2) : read_depth_limit,
      normal_rule, false, far_capture_provider);
  if (normal_rule && guide_table && rule && coverage.complete && rule->projection &&
      rule->projection->update.effective_unused == 0 && rule->rule_upper <= max_len && rule->rule_upper > MateLen{2} &&
      PvWorkBudget::Remaining(monitor_.NodeCount()) > PvWorkBudget::End(PvWorkBudget::Get(PvLimit::kFinalizationNodes),
                                                                        PvWorkBudget::Get(PvLimit::kOneLevelNodes))) {
    // 完成Rを保全したまま、その実上界から次のmax_lenを一度だけ試す。新たな詰み探索は行わない。
    const auto finer_read_limit = std::min<std::uint64_t>(50000, available_reads());
    // 同じprobeの完成Hと完成Rからだけadmissionする。既完成Rは保全し、unknownを否定へ変えない。
    if (!detail::HasCompletedPvRuleReadCapacity(*probe.certificate, finer_read_limit)) {
    } else {
      const auto finer_max_len = rule->rule_upper - 2;
      const auto first_status = rule_status;
      const auto first_reads = rule_status.reads;
      std::uint64_t finer_index_reads = 0;
      bool finer_stopped = false;
      const std::function<bool()> finer_consume = [&] {
        finer_stopped = finer_stopped || finer_index_reads >= 50000;
        return !finer_stopped && shared_consume();
      };
      const auto index_needed = [&](const auto& self, Node& current, const auto& actual) -> bool {
        if (!finer_consume() || !actual || actual->Context() != WitnessContext(current)) {
          return false;
        }
        ++rule_diagnostic_reads;
        ++finer_index_reads;
        const auto relative = current.GetDepth() - before[4];
        const auto node_max_len = relative >= finer_max_len.Len() ? MateLen::Zero() : finer_max_len - relative;
        if (actual->Update().len <= node_max_len) {
          return true;  // 全Hがmax_len内なら全子もmax_len内。新しいV依存は必要ない。
        }
        for (const auto& edge : actual->Children()) {
          const auto scope = current.DoMoveScoped(edge.first);
          if (!self(self, current, edge.second)) {
            return false;
          }
        }
        return ledger.Observe(current, actual, finer_consume);  // 元履歴と元の完成全AND ownerだけを再利用。
      };
      const bool indexed = index_needed(index_needed, n, probe.certificate->root);
      bool improved = false;
      MateLen finer_upper{MateLen::MaxLen()};
      if (indexed && finer_consume() && available_reads() > 0) {
        // 先行Rの読取量を共通poolへ残し、次のreader statusでも残量が逐次減るようにする。
        rule_diagnostic_reads += first_reads;
        rule_status = {};
        const std::function<bool()> refinement_consume = [&] {
          finer_stopped = finer_stopped || finer_index_reads + rule_status.reads >= 50000;
          return !finer_stopped && shared_consume();
        };
        PvRuleCompositionCoverage finer_coverage;
        const auto finer = ReadComposedPvRuleProof(
            n, probe.certificate->root, refinement_consume, finer_coverage, rule_status,
            std::min<std::uint64_t>(50000 - finer_index_reads, available_reads()), virtual_provider, selector,
            finer_max_len, PvCaptureMovesProvider{[&](Node& child, Move drop, const auto& step) {
              return ledger.CaptureMoves(child, drop, step);
            }},
            guide_actual_cap ? std::min<Depth>(kMaxDepthFromRoot - n.GetDepth(), read_depth_limit + 2)
                             : read_depth_limit,
            normal_rule);
        finer_upper = finer ? finer->rule_upper : MateLen::MaxLen();
        improved = finer && finer_coverage.complete && finer->projection &&
                   finer->projection->update.effective_unused == 0 && finer->rule_upper < rule->rule_upper &&
                   HasStrictPvRuleDisplay(n, *finer->projection, refinement_consume);
        if (improved) {
          rule = finer;
          coverage = std::move(finer_coverage);
        } else {
          const auto finer_status = rule_status;
          rule_status = first_status;  // unknown/局所停止で既完成Rを失わない。実読取は共通poolに残す。
          rule_status.reads = finer_status.reads;
        }
      }
    }
  }
  if (rule && coverage.complete && shared_consume()) {
    probe.rule_certificate = rule;  // 元H/全比較/全子参照をこのprobeとcallerで所有する。
    probe.rule_pool_remaining = available_reads();
  }
  if (DiagnosticOutputEnabled()) {
    // 診断出力時は削除した集計が台帳1件ごとに読取り枠を消費していた。出力の有無で探索を変えないため、消費だけを残す。
    for (std::size_t pass = 0; pass < 2; ++pass) {
      for (std::size_t i = 0; i < ledger.requests.size(); ++i) {
        if (!shared_consume()) {
          break;
        }
      }
    }
  }
}

}  // namespace komori::search
