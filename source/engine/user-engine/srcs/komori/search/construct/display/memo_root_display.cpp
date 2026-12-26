#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <utility>

#include "komori/search/construct/display/display_stage.hpp"
#include "komori/search/construct/port/pv_construction_session.hpp"
#include "komori/search/construct/port/retsq_oracle.hpp"
#include "komori/search/pv/budget/memory_budget.hpp"
#include "komori/search/pv/budget/proof_limits.hpp"
#include "komori/search/pv/budget/work_budget.hpp"
#include "komori/shogi/node.hpp"
#include "komori/shogi/typedefs.hpp"

namespace komori::search {
namespace {
// 根の返却則の読みの表の上限。表は読み数にほぼ比例して育ち、強制表示が引き継いで読み足すので、読み数の上限と
// 同じ倍率で広げる。表を広げないと、読みが読み数より先に表の上限で尽きる。
constexpr std::uint64_t kRetSqRootTableBytes = 2 * PvMemoryBudget::kNestedAuxiliary;
}  // namespace

bool DisplayStage::RootHasNoShorterRetSqMate(Node& n, PvConstructionSession& session, int len) {
  if (session.memo_root.tied_root_checked_len == len) {
    return session.memo_root.tied_root_no_shorter;
  }
  if (n.GetDepth() > 0 || n.GetNodeType() != NodeType::kOrNode || len < 3 || core_.ShouldStop()) {
    return false;
  }
  RetSqOracle oracle{core_, kPvProbeLimit};
  const bool no_shorter = oracle.Within(n, len - 2).IsNoMate();
  session.memo_root.tied_root_checked_len = len;
  session.memo_root.tied_root_no_shorter = no_shorter;
  return no_shorter;
}

// 反復の前と、反復でも返却則の手数へ縮まなかった後に、返却則の根の手に限ってその手数の候補を全防御で調べる。
// TT に長い証明だけが残った子は、短縮でも certified repair でも縮まないことがある(short1000 rank 303)。
// 手数で打ち切らず、読みは候補の探索の step_limit で抑える(v6 unsound rank 1116 は 13 手)。
bool DisplayStage::SearchRetSqForcedRootDisplay(ConstructPvFrame& f, std::optional<MovesFromRoot>& result) {
  const auto& session = f.session;
  if (!f.last_successful_pv) {
    return false;
  }
  const auto retsq_len = static_cast<std::size_t>(session.memo_root.retsq_len);
  if (!IsMemoConstructionRoot(f) || f.n.GetNodeType() != NodeType::kOrNode || !session.quality_config.requested ||
      session.memo_root.retsq_root_moves.empty() || retsq_len >= f.last_successful_pv->size() || core_.ShouldStop()) {
    return false;
  }
  // 手数だけ合い、最長でない応手の後を最短でなく詰ます手順がありうるので、各局面で返却則の最短のときだけ表示する
  // (short1000 rank 455 の S*1g の後)。
  for (const Move m : session.memo_root.retsq_root_moves) {
    if (core_.ShouldStop()) {
      return false;
    }
    if (FinishDisplay(f, PvDisplayPoint::kShortCandidates, result, {retsq_len, m}) &&
        LineIsRetSqShortest(f.n, *result)) {
      return true;
    }
    result.reset();
  }
  return false;
}

bool DisplayStage::IsMemoConstructionRoot(const ConstructPvFrame& f) {
  return f.n.GetDepth() == 0 || (f.n.GetDepth() == 1 && f.session.root_work_owner);
}

bool DisplayStage::CanStartMemoExactProbe(const ConstructPvFrame& f) {
  return CanCheckMemoRoot(f) && f.session.memo_exact_probe_undecided_drop;
}

// 長い手順では根の読みがほぼ尽きるだけなので、終盤の無駄合は構築の後の読み戻し(`LineReadback`)に任せる。打合を判定し
// 直す反復が TT に残す証明は、読み戻しで使えない。
bool DisplayStage::CanCheckMemoRoot(const ConstructPvFrame& f) {
  return IsMemoConstructionRoot(f) && !f.session.memo_exact_probe_active && f.last_successful_pv &&
         f.last_successful_pv->size() < kLongProofMinPlies && !core_.ShouldStop();
}

// 根の手順より短い詰みを返却則で読む。見つけた手数と根の手は強制表示だけに渡す。
DisplayStage::RetSqRootRead DisplayStage::FindRetSqShorterRoot(ConstructPvFrame& f, int max_len) {
  retsq_root_solver_.reset();
  RetSqOracle oracle{core_, RootRereadLimit(false)};
  oracle.Solver().SetTableByteLimit(kRetSqRootTableBytes);
  // 上限は下げずに途中で打ち切るので、下げた上限までに決まれば、後の処理は通常の上限の残りを引き継ぐ。
  const auto shortest = oracle.ShortestUnless(f.n, max_len, [this](std::uint64_t reads) {
    return reads >= RootRereadLimit(true) && core_.FirstRootReadUndecided();
  });
  const int len = shortest.len;
  if (core_.Reporter()) {
    core_.Reporter()->DiagStream() << "pv memo root retsq: max_len=" << max_len << " len=" << len
                                   << " cutoffs=" << oracle.CutoffCount() << " reads=" << oracle.TotalReads();
  }
  if (len == -2 || shortest.cut_off) {
    return RetSqRootRead::kUnknown;
  }
  if (len < 0) {
    return RetSqRootRead::kNoShorter;
  }
  auto& memo_root = f.session.memo_root;
  // 玉方の根は手を強制表示へ渡さないので、手数だけを残す。
  if (f.n.GetNodeType() != NodeType::kOrNode) {
    memo_root.retsq_len = len;
    return RetSqRootRead::kShorter;
  }
  const Move best = oracle.Within(f.n, len).best;
  if (best == MOVE_NONE) {
    return RetSqRootRead::kUnknown;
  }
  memo_root.retsq_len = len;
  memo_root.retsq_root_moves.push_back(best);
  // 根の手の選択に依り、選んだ手では強制表示が作れないことがある。強制表示が失敗したときのために、ほかの手も集める。
  for (const Move m : oracle.Solver().MovesWithin(f.n, len)) {
    if (m != best) {
      memo_root.retsq_root_moves.push_back(m);
    }
  }
  retsq_root_solver_.emplace(std::move(oracle));
  return RetSqRootRead::kShorter;
}

// `line` の各局面で、残りの手数が返却則の最短手数と一致するか。
bool DisplayStage::LineIsRetSqShortest(Node& n, const MovesFromRoot& line) {
  std::optional<RetSqOracle> own;
  RetSqOracle* oracle_ptr = nullptr;
  if (retsq_root_solver_) {
    oracle_ptr = &*retsq_root_solver_;
    oracle_ptr->ResetBudget(kPvStageLimit);
  } else {
    oracle_ptr = &own.emplace(core_, kPvStageLimit);
  }
  auto& oracle = *oracle_ptr;
  oracle.Rebase();
  const auto along = [&](const auto& self, std::uint32_t i) -> bool {
    if (i == line.size()) {
      return true;
    }
    const auto scope = n.DoMoveScoped(line[i]);
    const int rest = static_cast<int>(line.size() - i - 1);
    // 深い局面から読むと、浅い局面の読みが表を使える。
    if (!self(self, i + 1)) {
      return false;
    }
    const auto shortest = oracle.Shortest(n, rest);
    return shortest.len == rest && !shortest.cut_off;
  };
  return along(along, 0);
}

// 返却則は捕獲の詰みの地平を持たないので、読み切れた結論をそのまま使う。読み切れない局面が残れば不明とし、
// 手順を捨てない。
bool DisplayStage::LineTooShort(Node& n, const MovesFromRoot& line) {
  RetSqOracle oracle{core_, kPvStageLimit};
  bool unknown = false;
  const auto along = [&](const auto& self, std::uint32_t i) -> bool {
    if (i < line.size()) {
      const auto scope = n.DoMoveScoped(line[i]);
      if (self(self, i + 1)) {
        return true;
      }
    }
    if (unknown || n.GetNodeType() != NodeType::kAndNode) {
      return false;
    }
    const auto answer = oracle.Within(n, static_cast<int>(line.size() - i));
    unknown = !answer.Settled();
    return !answer.IsMate() && !unknown;
  };
  return along(along, 0);
}

// 構築の根では、手数の判定と同じ返却則で、手順より短い詰みを読む。読み切れたら、その結論だけを使う。短い詰みは
// 強制表示が返却則で作り、作れなければ打合を判定し直す反復に任せる。根で読み切れなければ、短い詰みがありうる
// ので反復を足す(足さないと v6 unsound rank 195 が21手から25手に延びる)。
// 同じ手数では結果が変わらないので、手数ごとに1回だけ調べる。
bool DisplayStage::NeedsMemoExactProbe(ConstructPvFrame& f) {
  auto& session = f.session;
  const auto len = static_cast<int>(f.last_successful_pv->size());
  if (session.memo_root.checked_len == len) {
    return session.memo_root.probe_needed;
  }
  // 局面数は反復の予算から戻す。戻さないと、続く反復の打切りが変わる。
  std::optional<NodeRollback> rollback_nodes{std::in_place, core_};
  session.memo_root.retsq_len = 0;
  session.memo_root.retsq_root_moves.clear();
  bool shorter = false;
  bool unknown = false;
  if (len >= 3) {
    const auto read = FindRetSqShorterRoot(f, len - 2);
    unknown = read == RetSqRootRead::kUnknown;
    if (!unknown) {
      shorter = read == RetSqRootRead::kShorter;
      session.memo_root.root_len = shorter ? session.memo_root.retsq_len : len;
    }
  }
  rollback_nodes.reset();
  session.memo_root.checked_len = len;
  // 根の手ごとの構築では、手数の差が小さいときだけ反復を足す。読み切れないまま縮めると、根の構築が別の根の手で
  // 縮める道筋を塞ぐことがある(short1000 rank 729)。
  const bool root = f.n.GetDepth() == 0;
  const bool reachable = root || len - session.memo_root.retsq_len <= kMemoExactProbeMaxRootMoveGap;
  session.memo_root.probe_needed = (shorter && reachable) || (unknown && root);
  return session.memo_root.probe_needed;
}

// 根の構築と根の手ごとの構築で、通常の反復が終わった検証済み手順に、打合をメモ定義で判定し直す反復を足す。
// 始めから判定すると、TTの選択が変わって短縮の道筋が変わり、短い手順へ届かないまま止まる問題がある
// (short1000 rank 449, 716)。
bool DisplayStage::StartMemoExactProbe(ConstructPvFrame& f,
                                       std::optional<MemoExactProbeSnapshot>& snapshot,
                                       std::uint32_t iteration,
                                       std::uint32_t& end_iteration) {
  auto& session = f.session;
  const auto reason = f.exit_reason;
  const bool resumable =
      reason == PvExitReason::kIterationLimit || reason == PvExitReason::kAlternativesIncomplete ||
      reason == PvExitReason::kUnchangedSelection || reason == PvExitReason::kShortenFailedWithFallback ||
      reason == PvExitReason::kResolveMateFailedOrBudgetWithFallback || reason == PvExitReason::kRepeatedFrontier;
  // 最終化で終えた構築は作業枠が予約分しか残らないので、反復は足さず、強制表示だけを試す。試さないと、短縮が届かずに
  // 最終化した長い手順を返す(v6 unsound rank 273 は根の手 5e4c+ の 15 手を読まず、19 手を返した)。
  const bool finalized =
      reason == PvExitReason::kFinalizedBeforeDeadline || reason == PvExitReason::kFinalizationKeptValidatedFallback;
  // 未決の打合が無くても、根では根の手を替える短い詰みを強制表示で探す(v6 unsound rank 1116 は手順の打合が
  // すべて決まり、根の手 6g5f の 13 手詰を読まない)。打合を判定し直す反復は手順を変えないので足さず、
  // 根の判定が書いた状態も戻す。戻さないと、続く通常の反復の打合の判定が変わる。
  const bool root_only = !session.memo_exact_probe_undecided_drop;
  const int len = f.last_successful_pv ? static_cast<int>(f.last_successful_pv->size()) : 0;
  if (!(resumable || finalized) ||
      !(root_only ? CanCheckMemoRoot(f) && f.n.GetDepth() == 0 && session.memo_root.root_only_checked_len != len
                  : CanStartMemoExactProbe(f))) {
    return false;
  }
  std::optional<MemoExactRootState> before_root_only;
  if (root_only || finalized) {
    before_root_only.emplace(session.memo_root);
  }
  const auto restore_root_only = [&] {
    if (before_root_only) {
      session.memo_root = std::move(*before_root_only);
      session.memo_root.root_only_checked_len = len;
    }
    return false;
  };
  // 最終化で終えた根の手の子の構築は、根の読みを強制表示にしか使わない。後に続く根の PV の改善が、この子を含む根を
  // 同じ手数で読み、強制表示も試す。ここで100万読みを使うと、改善の総枠が足りなくなる(hard500 rank 195)。
  if (finalized && f.n.GetDepth() > 0 && session.root_improvement_follows) {
    return restore_root_only();
  }
  // メモ定義の反復は、縮まなければ反復前の手順へ戻す。
  const bool needs_probe = NeedsMemoExactProbe(f);
  if (!needs_probe && session.memo_root.retsq_len == 0) {
    return restore_root_only();
  }
  // 根の手を変える短い候補は、規則の証明があると反復で棄却され続ける。強制表示が見つければ反復を省く。
  std::optional<MovesFromRoot> forced;
  const bool forced_found = FinishDisplay(f, PvDisplayPoint::kRetSqForcedRoot, forced);
  retsq_root_solver_.reset();
  session.memo_root.retsq_len = 0;
  if (!forced_found && (!needs_probe || root_only || finalized)) {
    return restore_root_only();
  }
  if (forced_found) {
    session.memo_root.forced_display = std::move(forced);
    if (f.outputs.selected_unused) {
      session.memo_root.forced_display_unused = *f.outputs.selected_unused;
    }
    f.exit_reason = PvExitReason::kRefinementGoal;
    end_iteration = iteration + 1;  // 呼出し側の continue で反復を抜ける。
    return true;
  }
  snapshot.emplace(TakeSelectionSnapshot(f));
  session.memo_exact_probe_active = true;
  core_.PvTt().MemoExactProbeRunning() = true;
  core_.Tt().MarkMemoDefinitionProofs();
  session.capture_dependence_probes.clear();
  f.exit_reason = PvExitReason::kIterationLimit;
  if (iteration + 1 >= end_iteration) {
    end_iteration = iteration + 2;
    f.iteration_limit = end_iteration;
  }
  return true;
}

MemoExactProbeSnapshot DisplayStage::TakeSelectionSnapshot(const ConstructPvFrame& f) {
  return MemoExactProbeSnapshot{f.root_result,
                                f.root_update,
                                f.last_successful_pv,
                                f.selected_root_update,
                                f.selected_root_result,
                                f.iteration_witness,
                                f.selected_line_validated,
                                f.selected_strict,
                                f.selected_capture_terminal,
                                f.restored_display,
                                interposition_.Memo().capture_dependent_drops,
                                f.session.capture_dependence_probes};
}

void DisplayStage::RestoreSelectionSnapshot(ConstructPvFrame& f, MemoExactProbeSnapshot& snapshot) {
  auto& session = f.session;
  f.root_result = std::move(snapshot.root_result);
  f.root_update = snapshot.root_update;
  f.last_successful_pv = std::move(snapshot.last_successful_pv);
  f.selected_root_update = snapshot.selected_root_update;
  f.selected_root_result = std::move(snapshot.selected_root_result);
  f.iteration_witness = std::move(snapshot.iteration_witness);
  f.selected_line_validated = snapshot.selected_line_validated;
  f.selected_strict = snapshot.selected_strict;
  f.selected_capture_terminal = snapshot.selected_capture_terminal;
  f.restored_display = snapshot.restored_display;
  // 以降の証明書の測定と seed も、メモ定義の打合の判定を使わない通常の規則で行う。
  session.memo_exact_probe_active = false;
  session.memo_root.probe_restored = true;
  core_.PvTt().MemoExactProbeRunning() = false;
  session.retsq_futile_drops.clear();
  session.retsq_kept_drop_len.clear();
  interposition_.Memo().capture_dependent_drops = std::move(snapshot.capture_dependent_drops);
  session.capture_dependence_probes = std::move(snapshot.capture_dependence_probes);
}

// メモ定義の反復は短い手順を探すためだけに使う。縮まなければ、同手数でも通常の規則で選んだ反復前の手順へ戻す。
void DisplayStage::RestoreUnshortenedMemoExactProbe(ConstructPvFrame& f,
                                                    std::optional<MemoExactProbeSnapshot>& snapshot) {
  const auto& last_successful_pv = f.last_successful_pv;
  if (!snapshot) {
    return;
  }
  // 縮めた手順は、返却則では無駄合でない合を除いて短すぎることがある(v6 default rank 4061)。
  // 返却則で詰まないと読み切れた局面があれば戻す(LineTooShort)。
  if (last_successful_pv &&
      (!snapshot->last_successful_pv || last_successful_pv->size() < snapshot->last_successful_pv->size())) {
    if (!snapshot->last_successful_pv || !LineTooShort(f.n, *last_successful_pv)) {
      return;
    }
  }
  RestoreSelectionSnapshot(f, *snapshot);
}

}  // namespace komori::search
