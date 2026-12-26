#include <algorithm>
#include <array>
#include <cstdlib>
#include <type_traits>
#include <utility>

#include "komori/common/pv_candidate_order.hpp"
#include "komori/search/construct/certified/certified_stage.hpp"
#include "komori/search/construct/display/display_stage.hpp"
#include "komori/search/construct/port/pv_construction_session.hpp"
#include "komori/search/expansion/expansion_evaluator.hpp"
#include "komori/search/expansion/search_thresholds.hpp"
#include "komori/search/pv/budget/memory_budget.hpp"
#include "komori/search/pv/budget/work_budget.hpp"
#include "komori/search/pv/certificate/interposition_certificate.hpp"
#include "komori/search/pv/certificate/selection_compare.hpp"
#include "komori/search/pv/resolve/resolve_mate_candidates.hpp"
#include "komori/search/pv/resolve/resolve_mate_lookup.hpp"
#include "komori/search/pv/rule/validation.hpp"
#include "komori/shogi/hands.hpp"
#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/moves.hpp"
#include "komori/shogi/node.hpp"
#include "komori/shogi/typedefs.hpp"

namespace komori::search {
namespace {
/// OR局面 `n` のメモ定義の最短手数(`max_len` 以下)とその初手。詰まないか読み切れなければ値を持たない。
std::optional<std::pair<int, Move>> ShortestMemoWithin(RetSqOracle& oracle, Node& n, int max_len) {
  for (int len = 1; len <= max_len; len += 2) {
    const auto within = oracle.Within(n, len);
    if (within.budget_out) {
      return std::nullopt;
    }
    if (within.IsMate()) {
      return std::pair{len, within.best};
    }
  }
  return std::nullopt;
}
}  // namespace

// p99 しきい値導入時点で超過している既存関数 (nest=6)。分割は行わない。
// NOLINTNEXTLINE(readability-function-size)
bool DisplayStage::ComposePartialInterpositionDisplay(ConstructPvFrame& f, std::optional<MovesFromRoot>& result) {
  auto& n = f.n;
  auto& selected_unused = f.outputs.selected_unused;
  auto& validator = f.request.validator;
  auto& trace_enabled = f.trace_enabled;
  auto& session = f.session;
  auto& last_successful_pv = f.last_successful_pv;
  auto& selected_root_update = f.selected_root_update;
  auto& selected_root_result = f.selected_root_result;
  auto& selected_line_validated = f.selected_line_validated;
  if (last_successful_pv && selected_root_result && selected_root_update && selected_line_validated && validator &&
      core_.RedundantInterpositionEnabled() && session.root_work_owner && PvWorkBudget::Active() &&
      !core_.ShouldStop() && !PvMemoryBudget::LimitHit() &&
      core_.RemainingPvWork() > session.certified_repair_witness_reserve) {
    if (trace_enabled && core_.Reporter()) {
      core_.Reporter()->DiagStream() << "pv partial rule producer begin";
    }
    const detail::ScopedPvDisplayCaptureRule display_rule_scope;
    CertifiedRepairState display_state;
    const auto actual = core_.PvTt().CertifiedRepair().FindActualRoot(WitnessContext(n), MateLen::MaxLen());
    const auto existing = core_.PvTt().CertifiedRepair().FindRule(n, selected_root_update->len);
    bool retained = false;
    std::uint64_t virtual_calls = 0;
    PvRuleCompositionCoverage coverage;
    PvInterpositionVerificationStatus status;
    const auto start_nodes = core_.Monitor().NodeCount();
    const auto initial_repair_nodes = session.certified_repair_nodes;
    const auto virtual_limit = PvWorkBudget::Get(PvLimit::kVirtualTotalNodes);
    // 各仮想読みは16MBの専有TTを確保・初期化する(約1ms)。探索nodeが少ない読みでも、
    // 初期化の時間をnode換算で枠へ課金し、仮想読みの回数を総枠の内に収める。
    constexpr std::uint64_t kVirtualTableNodeCharge = 1000;
    const auto virtual_used = [&] {
      return core_.Monitor().NodeCount() - start_nodes + virtual_calls * kVirtualTableNodeCharge;
    };
    const auto consume = [&] {
      if (core_.ShouldStop() || PvMemoryBudget::LimitHit() ||
          core_.RemainingPvWork() <= session.certified_repair_witness_reserve || virtual_used() >= virtual_limit ||
          !PvWorkBudget::HasNodeRoom(initial_repair_nodes, core_.Monitor().NodeCount() - start_nodes,
                                     session.certified_repair_node_limit) ||
          session.TtWitnessReadsExhausted() || session.certified_repair_calls >= session.certified_repair_call_limit) {
        return false;
      }
      ++session.stats.tt_witness_read_calls;
      ++session.certified_repair_calls;
      return true;
    };
    if (actual && consume()) {
      const PvVirtualProofProvider provider = [&](Node& native, Move drop, Move capture, const auto& completed,
                                                  MateLen cap) -> std::optional<PvVirtualCaptureEvidence> {
        if (!completed || !consume() || cap <= MateLen::Zero()) {
          return std::nullopt;
        }
        const auto piece = move_dropped_piece(drop);
        const auto before_path = native.GetPathKey();
        const auto before_history = native.MovesFromStart();
        const auto restore = StealHandScoped(native, piece);
        CertifiedRepairProbe status;
        ++virtual_calls;
        const auto used = virtual_used();
        const auto nodes = virtual_limit - std::min(virtual_limit, used);
        const auto reads = session.tt_witness_read_limit -
                           std::min(session.tt_witness_read_limit, session.stats.tt_witness_read_calls);
        const auto adjusted = core_.Certified().ReadWithIndependentCore([&](CertifiedStage& independent) {
          return independent.ReadFinitePvVirtualProof(
              native, CalcShortenSearchLen(cap), consume, 0,
              std::min<std::uint64_t>(nodes, PvWorkBudget::Get(PvLimit::kVirtualNodes)),
              std::min<std::uint64_t>(reads, 100000), status, nullptr, nullptr, cap, true, false);
        });
        if (!adjusted || !status.context_restored || !consume()) {
          return std::nullopt;
        }
        const auto upper = status.rule_certificate ? status.rule_certificate->rule_upper : adjusted->root->Update().len;
        if (upper > cap) {
          return std::nullopt;
        }
        PvVirtualCaptureEvidence evidence{capture, completed, adjusted->root, upper};
        evidence.adjusted_rule_proof = status.rule_certificate;
        // nativeの手駒はscope終了後に復元される。pathと実指手列は調整中も変わらない。
        if (before_path != native.GetPathKey() || before_history.size() != native.MovesFromStart().size() ||
            !std::equal(before_history.begin(), before_history.end(), native.MovesFromStart().begin())) {
          return std::nullopt;
        }
        return evidence;
      };
      const auto rule = ReadComposedPvRuleProof(n, actual, consume, coverage, status,
                                                session.certified_repair_certificate_limit, provider);
      if (rule && coverage.complete && coverage.removed > 0 && consume()) {
        PvInterpositionVerificationStatus checked;
        detail::InterpositionProofReplay replay{n, session.certified_repair_certificate_limit, consume, checked};
        const auto verified = replay.ReadRule(rule);
        if (verified && *verified == rule->rule_upper && consume()) {
          retained = display_state.RetainRule(n, rule, consume);
        }
      }
    }
    session.certified_repair_nodes = PvWorkBudget::End(initial_repair_nodes, core_.Monitor().NodeCount() - start_nodes);
    if (trace_enabled && core_.Reporter()) {
      core_.Reporter()->DiagStream() << "pv partial rule producer actual=" << static_cast<bool>(actual)
                                     << " existing=" << static_cast<bool>(existing) << " retained=" << retained
                                     << " removed=" << coverage.removed << " missing=" << coverage.missing_virtual
                                     << " virtual_calls=" << virtual_calls << " reason=" << status.reason;
    }
    if (retained && !core_.ShouldStop() && !PvMemoryBudget::LimitHit()) {
      const auto owned = display_state.FindRule(n, selected_root_update->len);
      if (owned) {
        const auto display = SelectPvCaptureRuleDisplay(n, *owned, *selected_root_result, consume);
        if (display) {
          const auto line = MovesFromWitness(*display);
          if (validator(line) && !core_.ShouldStop() && consume()) {
            if (selected_unused) {
              *selected_unused = display->update.effective_unused;
            }
            result = line;
            return true;
          }
        }
      }
    }
  }
  return false;
}

// 表示専用の短い候補を全防御で検査し、通常TTへ保存しない。
// p99 しきい値導入時点で超過している既存関数 (複雑度=302, lines=263, statements=296, nest=6)。分割は行わない。
// NOLINTNEXTLINE(readability-function-cognitive-complexity,readability-function-size)
bool DisplayStage::SearchDisplayOnlyShortCandidates(ConstructPvFrame& f,
                                                    std::optional<MovesFromRoot>& result,
                                                    std::size_t max_len,
                                                    Move forced_root) {
  auto& n = f.n;
  auto& selected_unused = f.outputs.selected_unused;
  auto& validator = f.request.validator;
  auto& trace_enabled = f.trace_enabled;
  auto& session = f.session;
  auto& last_successful_pv = f.last_successful_pv;
  auto& selected_root_update = f.selected_root_update;
  auto& selected_line_validated = f.selected_line_validated;
  // 強制表示は無駄合を除いた手順を作るので、無駄合を残す設定の短い手順は置き換えない。
  const bool replaces_short_line = forced_root != MOVE_NONE && core_.RedundantInterpositionEnabled();
  if (last_successful_pv && selected_root_update && selected_line_validated && validator &&
      n.GetNodeType() == NodeType::kOrNode &&
      (n.GetDepth() == 0 || (forced_root != MOVE_NONE && IsMemoConstructionRoot(f))) &&
      (replaces_short_line || last_successful_pv->size() >= 7) && n.HasReceiptSupportedHistory() &&
      !n.RepetitionStartOrInferior() && !core_.ShouldStop() && !PvMemoryBudget::LimitHit() &&
      core_.RemainingPvWork() > 0) {
    const bool display_trace = trace_enabled;
    const PvDisplayProofContext display_context{n};
    std::uint64_t steps = 0;
    const std::uint64_t step_limit = forced_root != MOVE_NONE ? kPvStageLimit : 100000;
    bool stopped = false;
    // メモ定義の手数が確定した根の手は、反復で共有の呼出し枠を使い切った後にも調べる(short1000 rank 551)。
    // 読みは自前の step_limit と厳密探索の読取上限で抑える。
    const auto consume = [&] {
      const bool calls_exhausted = session.certified_repair_calls >= session.certified_repair_call_limit;
      stopped = stopped || core_.ShouldStop() || PvMemoryBudget::LimitHit() || core_.RemainingPvWork() == 0 ||
                (calls_exhausted && forced_root == MOVE_NONE) || steps >= step_limit;
      if (stopped) {
        return false;
      }
      if (!calls_exhausted) {
        ++session.certified_repair_calls;
      }
      ++steps;
      if (steps == 10 && display_trace && core_.Reporter()) {
        core_.Reporter()->DiagStream() << "pv display proof active";
      }
      return true;
    };
    std::array<Move, kMaxMemoForcedDisplayLen> ordering_hint{};
    ordering_hint.fill(MOVE_NONE);
    bool unknown_root_candidate = false;
    std::optional<RetSqOracle> own_memo_solver;
    RetSqOracle* memo_solver = nullptr;
    bool shallow_retried = false;
    if (forced_root != MOVE_NONE) {
      // 根の返却則の読みが証明した詰みの表を引き継ぐ。作り直すと、表示の最初の玉方の局面の読みだけで予算の半分を
      // 使い、表示が作れないことがある(v6 unsound rank 2201)。読みの上限は作り直すときと同じである。
      if (retsq_root_solver_) {
        memo_solver = &*retsq_root_solver_;
        memo_solver->ResetBudget(kPvStageLimit);
      } else {
        memo_solver = &own_memo_solver.emplace(core_, kPvStageLimit);
      }
    }
    const auto keep_worst_defense = [](std::optional<DisplayLine>& worst, Move move, const DisplayLine& child) {
      MovesFromRoot line;
      line.Push(move);
      for (const Move m : child.moves) {
        line.Push(m);
      }
      if (!worst || ComparePvCandidate(PvSide::kDefender, line.size(), child.unused, worst->moves.size(),
                                       worst->unused) == PvOrder::kLhsBetter) {
        worst = DisplayLine{line, child.unused};
      }
    };
    const auto visit_memo_and = [&](auto&& visit, int left, const auto& responses) -> std::optional<DisplayLine> {
      // メモ定義で left 手以内に詰むなら、left 手で詰まない合駒は無効合なので防御から除く。
      // TT の手数で無効合を決めると、TT に長い詰みが残った合駒を有効合と誤る。
      const auto first_read = memo_solver->Within(n, left);
      bool mated = first_read.IsMate();
      bool budget_out = first_read.budget_out;
      // 上限の手数を直接読むと予算を使い切り、浅い上限から順に読めば足りる局面がある(v6 unsound rank 4420 の
      // 1手目の後は、airsqv で直接読むと 100 万読みで尽き、浅い上限からは 51 万読み)。尽きたら1回だけ読み直す。
      if (budget_out && !shallow_retried) {
        shallow_retried = true;
        memo_solver->ResetBudget(kPvStageLimit);
        const auto shortest = memo_solver->Shortest(n, left);
        mated = shortest.len > 0;
        budget_out = shortest.budget_out;
      }
      if (!mated || budget_out) {
        return std::nullopt;
      }
      std::optional<DisplayLine> worst;
      // 升の打合は、1 つが無駄合と分かればすべて無駄合である(L(d) > r(s) の打合が 1 つあれば升ごと無効合になる)。
      std::array<bool, SQ_NB> futile_sq{};
      for (const auto& response : responses) {
        const bool drop_block = is_drop(response.move) && IsInterposition(n, response.move);
        if (drop_block && futile_sq[to_sq(response.move)]) {
          continue;
        }
        if (drop_block && memo_solver->FutileDrop(n, response.move, left).IsMate()) {
          futile_sq[to_sq(response.move)] = true;
          continue;
        }
        if (memo_solver->BudgetOut()) {
          return std::nullopt;
        }
        std::optional<DisplayLine> child;
        {
          const auto scope = n.DoMoveScoped(response.move);
          // 無効合を全攻方手で読み切ってから捨てると、読みが step_limit を超える。
          if (drop_block) {
            const auto child_read = memo_solver->Within(n, left - 1);
            const bool mated = child_read.IsMate();
            if (child_read.budget_out) {
              return std::nullopt;
            }
            if (!mated) {
              continue;
            }
          }
          child = visit(visit, left - 1);
        }
        if (stopped) {
          return std::nullopt;
        }
        if (!child) {
          if (drop_block) {
            continue;
          }
          return std::nullopt;
        }
        keep_worst_defense(worst, response.move, *child);
      }
      return worst;
    };
    // 攻方の候補を順に left 手で読む。
    const auto attack_line = [&](auto&& visit, const auto& candidates, int left) -> std::optional<DisplayLine> {
      for (const auto& c : candidates) {
        if (!consume()) {
          return std::nullopt;
        }
        if (c.lookup.repetition_start < kMaxDepthFromRoot || n.RepetitionStartOrInferiorAfter(c.move)) {
          continue;
        }
        const auto scope = n.DoMoveScoped(c.move);
        auto child = visit(visit, left - 1);
        if (!child || stopped) {
          continue;
        }
        if (static_cast<std::size_t>(left) < ordering_hint.size()) {
          ordering_hint[left] = c.move;
        }
        MovesFromRoot line;
        line.Push(c.move);
        for (const Move m : child->moves) {
          line.Push(m);
        }
        return DisplayLine{line, child->unused};
      }
      return std::nullopt;
    };
    const auto visit_impl = [&](auto&& self, int left) -> std::optional<DisplayLine> {
      if (!consume()) {
        return std::nullopt;
      }
      if (detail::HasKnownPvDisplayDisproof(n, core_.Tt())) {
        return std::nullopt;
      }
      if (n.GetNodeType() == NodeType::kAndNode) {
        const MoveList<LEGAL_ALL> legal{n.Pos()};
        if (legal.size() == 0 && n.Pos().in_check()) {
          return DisplayLine{{}, Count(n.OrHand())};
        }
        // 認証済み終端を先に検出し、祖先の防御を短縮後の長さで再比較する。
        if (HasCertifiedCaptureMateTerminal(n, {}, consume, nullptr, core_.RedundantInterpositionEnabled())) {
          return DisplayLine{{}, Count(n.OrHand())};
        }
        if (left == 0 || stopped) {
          return std::nullopt;
        }
        std::optional<DisplayLine> worst;
        auto responses = ResolveCandidates(n, session.scratch);
        bool all_legal = responses.size() == legal.size();
        for (const auto& response : responses) {
          if (!consume() || !legal.contains(response.move) || n.RepetitionStartOrInferiorAfter(response.move)) {
            return std::nullopt;
          }
          const auto child_scope = n.DoMoveScoped(response.move);
          if (detail::HasKnownPvDisplayDisproof(n, core_.Tt())) {
            return std::nullopt;
          }
        }
        if (!all_legal) {
          return std::nullopt;
        }
        if (memo_solver) {
          return visit_memo_and(self, left, responses);
        }
        core_.PvTt().LookupResolveCandidatesFromTt(n, responses, session);
        interposition_.MarkInvalidInterpositions(n, responses, session);
        if (!consume() || session.stops.Has(PvStopReason::kTtWitnessReads) || core_.ShouldStop()) {
          return std::nullopt;
        }
        SortResolveCandidates(responses, PreferResolveMateAndCandidate);
        MateLen valid_len = MateLen::MaxLen();
        for (const auto& response : responses) {
          if (response.lookup.pn == 0 && !response.invalid_interposition) {
            valid_len = response.lookup.len + 1;
            break;
          }
        }
        const bool use_rule = valid_len <= MateLen{static_cast<std::uint32_t>(left)};
        if (use_rule) {
          RemoveRedundantInterpositions(responses);
        }
        for (const auto& response : responses) {
          const Move move = response.move;
          if (!consume() || n.RepetitionStartOrInferiorAfter(move)) {
            return std::nullopt;
          }
          const auto scope = n.DoMoveScoped(move);
          auto child = self(self, left - 1);
          if (!child || stopped) {
            return std::nullopt;
          }
          keep_worst_defense(worst, move, *child);
        }
        if (use_rule && (!worst || worst->moves.size() < valid_len.Len())) {
          return std::nullopt;
        }
        return worst;
      }
      if (left == 0) {
        return std::nullopt;
      }
      auto candidates = ResolveCandidates(n, session.scratch);
      if (unknown_root_candidate) {
        for (const auto& candidate : candidates) {
          if (!consume()) {
            return std::nullopt;
          }
          if (candidate.lookup.repetition_start < kMaxDepthFromRoot ||
              n.RepetitionStartOrInferiorAfter(candidate.move)) {
            continue;
          }
          const auto scope = n.DoMoveScoped(candidate.move);
          if (!detail::HasKnownPvDisplayDisproof(n, core_.Tt()) && IsMatedForPv(n.Pos())) {
            MovesFromRoot line;
            line.Push(candidate.move);
            return DisplayLine{line, Count(n.OrHand())};
          }
        }
      }
      for (auto& c : candidates) {
        if (const auto e = core_.PvTt().LookupBestEntryAfter(n, c.move, false)) {
          c.lookup = *e;
        }
      }
      SortResolveCandidates(candidates, PreferResolveMateOrCandidate);
      Move hint = static_cast<std::size_t>(left) < ordering_hint.size() ? ordering_hint[left] : MOVE_NONE;
      if (memo_solver) {
        // 攻方は最短の手数で読む。left 手まで読むと、最短でない攻めで手数を埋めた手順を返す。
        const auto memo_len = ShortestMemoWithin(*memo_solver, n, left);
        if (!memo_len) {
          return std::nullopt;
        }
        left = memo_len->first;
        hint = memo_len->second;
      }
      if (hint != MOVE_NONE) {
        const auto found =
            std::find_if(candidates.begin(), candidates.end(), [hint](const auto& c) { return c.move == hint; });
        if (found != candidates.end()) {
          std::rotate(candidates.begin(), found, found + 1);
        }
      }
      return attack_line(self, candidates, left);
    };
    auto roots = ResolveCandidates(n, session.scratch);
    for (auto& c : roots) {
      if (const auto e = core_.PvTt().LookupBestEntryAfter(n, c.move, false)) {
        c.lookup = *e;
      }
    }
    SortResolveCandidates(roots, PreferResolveMateOrCandidate);
    if (forced_root != MOVE_NONE) {
      // 根の手を1つに絞り、max_len 手の候補だけを調べる。
      roots.erase(
          std::remove_if(roots.begin(), roots.end(), [forced_root](const auto& c) { return c.move != forced_root; }),
          roots.end());
    }
    // 5手候補をすべて調べた後、共有上限の残りで7手候補を調べる。
    const std::size_t root_passes = forced_root != MOVE_NONE ? 1 : 2;
    for (std::size_t i = 0; i < root_passes * roots.size(); ++i) {
      const auto& c = roots[i % roots.size()];
      const int display_depth = forced_root != MOVE_NONE ? static_cast<int>(max_len) - 1 : i < roots.size() ? 4 : 6;
      if (static_cast<std::size_t>(display_depth + 1) >= last_successful_pv->size() ||
          static_cast<std::size_t>(display_depth + 1) > max_len) {
        break;
      }
      if (!consume()) {
        break;
      }
      if (c.lookup.dn == 0 || c.lookup.pn >= kInfiniteThreshold || c.lookup.repetition_start < kMaxDepthFromRoot ||
          n.RepetitionStartOrInferiorAfter(c.move)) {
        continue;
      }
      std::optional<DisplayLine> child;
      unknown_root_candidate = c.lookup.pn != 0;
      {
        const auto scope = n.DoMoveScoped(c.move);
        child = visit_impl(visit_impl, display_depth);
      }
      if (!child || stopped) {
        continue;
      }
      MovesFromRoot line;
      line.Push(c.move);
      for (const Move m : child->moves) {
        line.Push(m);
      }
      const bool display_valid = validator(line);
      const bool display_same_context = display_context.Matches(n);
      if (display_trace && core_.Reporter()) {
        auto log = core_.Reporter()->DiagStream();
        log << "display candidate length=" << line.size() << " unused=" << static_cast<unsigned>(child->unused)
            << " old_unused=" << static_cast<unsigned>(selected_root_update->effective_unused)
            << " valid=" << display_valid << " context=" << display_same_context << " moves=";
        for (const auto move : line) {
          log << move << ",";
        }
      }
      if (line.size() < last_successful_pv->size() && display_valid && display_same_context && !core_.ShouldStop() &&
          consume()) {
        if (unknown_root_candidate) {
          // core_.RootMoveList() は深さ0の手なので、深さ1の構築では証明済みの手だけを返す。
          if (n.GetDepth() != 0) {
            continue;
          }
          const auto root_index = core_.RootMoveList().GetIndex(c.move);
          if (!root_index) {
            continue;
          }
          const auto prior = core_.RootMoveList()[*root_index].GetResult();
          if (prior && prior->Dn() == 0) {
            continue;
          }
          if (core_.ExpansionDepth() == 0) {
            continue;
          }
          bool disproven = false;
          const auto root_view = core_.GetTopExpansion().GetView();
          for (std::uint32_t i = 0; i < root_view.Size(); ++i) {
            if (root_view.GetMove(i) == c.move && root_view.GetResult(i).Dn() == 0) {
              disproven = true;
            }
          }
          if (disproven) {
            continue;
          }
          // 厳密探索で読んだ候補は、TT に手数の上限まで読んだ未決の値が残った子があると、ProbeAnd がすぐ止まる
          // (v6 unsound rank 3444 の根の手 S*3f の後の 2e1e)。TT の探索済み手数で止まらないよう `explore_to_len`
          // で証明する。
          if (memo_solver != nullptr) {
            const auto move_scope = n.DoMoveScoped(c.move);
            const MateLen probe_max_len{static_cast<std::uint32_t>(line.size() + 1)};
            const auto proof = core_.SearchWithinNodes(n, PvWorkBudget::Get(PvLimit::kRetryCandidateNodes), nullptr,
                                                       CalcShortenSearchLen(probe_max_len), /*explore_to_len=*/true);
            if (proof && proof->Pn() == 0) {
              core_.StoreTt(n, *proof);
            }
            if (core_.ShouldStop() || core_.Tt().Retrieve<LookupMode::kExactLen>(n).result.Pn() != 0) {
              continue;
            }
          } else {
            const PvConstructionSession::ScopedShortenSlice slice_scope{
                session, PvWorkBudget::Share::Window(core_.Monitor().NodeCount(), session.stats.shorten_search_calls,
                                                     PvWorkBudget::Get(PvLimit::kRetryCandidateNodes), kPvProbeLimit)};
            const auto move_scope = n.DoMoveScoped(c.move);
            const PnDn thpn = std::min<PnDn>(
                256 * kPnDnStep, std::max<PnDn>(2 * kPnDnStep, std::min<PnDn>(32 * kPnDnStep, c.lookup.pn)) * 8);
            const MateLen probe_max_len{static_cast<std::uint32_t>(line.size() + 1)};
            const auto proof = core_.ProbeAnd(n, CalcShortenSearchLen(probe_max_len),
                                              SearchThresholds{thpn, kInfiniteThreshold}, session, nullptr, true);
            if (proof.pn != 0 || session.stops.Has(PvStopReason::kShortenSlice) || core_.ShouldStop() ||
                core_.Tt().Retrieve<LookupMode::kExactLen>(n).result.Pn() != 0) {
              continue;
            }
          }
        }
        if (selected_unused) {
          *selected_unused = child->unused;
        }
        result = line;
        return true;
      }
    }
  }
  return false;
}

}  // namespace komori::search
