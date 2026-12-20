#include "komori/search/construct/shorten/shorten_stage.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "komori/search/construct/port/pv_construction_session.hpp"
#include "komori/search/construct/port/pv_diagnostics.hpp"
#include "komori/search/pv/budget/memory_budget.hpp"
#include "komori/search/pv/budget/work_budget.hpp"
#include "komori/search/pv/certificate/completed_owner.hpp"
#include "komori/search/pv/certificate/proof_certificate_reader.hpp"
#include "komori/search/pv/certificate/witness_traversal.hpp"
#include "komori/search/pv/resolve/resolve_mate_candidates.hpp"
#include "komori/search/pv/resolve/resolve_mate_lookup.hpp"
#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/move_picker.hpp"
#include "komori/shogi/moves.hpp"

namespace komori::search {

namespace {
/// 目標に届かなかった短縮の読み直しや読み足しを戻すときの、探索前の状態。
struct ShortenWriteUndo {
  ResolveCandidate candidate;
  MateLen child_max_len;
  bool and_attempted;
  std::optional<MateLen> best_and_len;
  std::unordered_multimap<Key, tt::SearchResult> hidden_short_proofs;
  PvCoreUndoState core_state;
};

/// scope の間だけ短縮の書込みの保護を外す。外側で外した保護は内側でも外れたままにする。
auto UnprotectShortenStore(bool& unprotected, bool unprotect) {
  return Defer(
      [&unprotected, previous = std::exchange(unprotected, unprotected || unprotect)] { unprotected = previous; });
}

/// 合駒の分類probe(仮想捕獲と捕獲後の局面の有限探索)を行うANDか。
/// PV上のANDのほか、根の手順構築ではPV上の節点から外れて間もない子孫のANDでも行う。
/// PV外の攻方の手は、その下の無駄合を除いて初めて短い詰みになることがあるからである。
bool IsInterpositionProbeNode(const Node& n,
                              const PvConstructionSession& session,
                              const PvWitnessNode* expected_witness) {
  return expected_witness != nullptr ||
         (session.root_construction && n.GetDepth() <= session.off_pv_interposition_probe_depth);
}

/// PV上の節点(parent_witness が非null)からPV外の子 child へ降りる間、分類probeを行う深さを広げる。
class OffPvInterpositionProbeWindow {
 public:
  OffPvInterpositionProbeWindow(const Node& child,
                                PvConstructionSession& session,
                                const PvWitnessNode* parent_witness,
                                const PvWitnessNode* child_witness)
      : session_{session}, previous_{session.off_pv_interposition_probe_depth} {
    if (session.root_construction && parent_witness != nullptr && child_witness == nullptr) {
      session.off_pv_interposition_probe_depth =
          std::max(previous_, child.GetDepth() + kOffPvInterpositionProbePlies - 1);
    }
  }
  OffPvInterpositionProbeWindow(const OffPvInterpositionProbeWindow&) = delete;
  OffPvInterpositionProbeWindow& operator=(const OffPvInterpositionProbeWindow&) = delete;
  OffPvInterpositionProbeWindow(OffPvInterpositionProbeWindow&&) = delete;
  OffPvInterpositionProbeWindow& operator=(OffPvInterpositionProbeWindow&&) = delete;
  ~OffPvInterpositionProbeWindow() { session_.off_pv_interposition_probe_depth = previous_; }

 private:
  PvConstructionSession& session_;
  const int previous_;
};

int EndPlyFromRoot(int and_depth, const ResolveCandidate& c) {
  return and_depth + 1 + static_cast<int>(c.lookup.len.Len());
}

bool IsFiniteProof(const ResolveCandidate& c) {
  return c.lookup.pn == 0 && c.lookup.repetition_start >= kMaxDepthFromRoot;
}

/// AND の全応手の詰みが、祖先から渡された終了手数(根からの半手数)の上限 ancestor_limit_end_ply 以下で終わるか。
bool AllRepliesEndWithinPly(int and_depth,
                            const std::vector<ResolveCandidate>& candidates,
                            int ancestor_limit_end_ply) {
  return ancestor_limit_end_ply > 0 && std::all_of(candidates.begin(), candidates.end(), [&](const auto& c) {
           return IsFiniteProof(c) && EndPlyFromRoot(and_depth, c) <= ancestor_limit_end_ply;
         });
}

/// AND の先頭の応手を縮めるときに渡す、根からの手数の上限。0 なら最短まで縮める。
/// 最短まで縮めた他の応手より短くしても、この AND の値は変わらない。先頭が既にそこまで短ければ従来どおり最短まで
/// 縮める。縮め終えていない応手の手数を使うと、後でその応手が縮んだときに先頭を縮め直す作業が増える。
int FrontAncestorLimitEndPly(int and_depth,
                             const std::vector<ResolveCandidate>& candidates,
                             int ancestor_limit_end_ply) {
  if (!std::all_of(candidates.begin(), candidates.end(), IsFiniteProof)) {
    return 0;
  }
  int others_end = ancestor_limit_end_ply;
  for (auto it = std::next(candidates.begin()); it != candidates.end(); ++it) {
    if (it->lookup.resolved) {
      others_end = std::max(others_end, EndPlyFromRoot(and_depth, *it) - 1);
    }
  }
  return EndPlyFromRoot(and_depth, candidates.front()) > others_end ? others_end : 0;
}

/// AND の値を決める最長の応手のどれかが、短縮を途中で止めた値か。
bool LongestIsStoppedByAncestorLimit(const std::vector<ResolveCandidate>& candidates) {
  const auto longest = std::max_element(candidates.begin(), candidates.end(), [](const auto& lhs, const auto& rhs) {
    return lhs.lookup.len < rhs.lookup.len;
  });
  return std::any_of(candidates.begin(), candidates.end(), [&](const auto& c) {
    return c.shorten_stopped_by_ancestor_limit && c.lookup.len >= longest->lookup.len;
  });
}

/// 最長の有効応手の手数 + 1 と、それより長く残りうる証明済みの合駒の添字を返す。
std::pair<MateLen, std::vector<std::size_t>> CollectRetainedInterpositions(
    const std::vector<ResolveCandidate>& candidates) {
  MateLen valid_len = MateLen::Zero();
  std::vector<std::size_t> retained;
  for (std::size_t i = 0; i < candidates.size(); ++i) {
    const auto& candidate = candidates[i];
    if (candidate.lookup.pn == 0 && !candidate.invalid_interposition) {
      valid_len = std::max(valid_len, ValidReplyLen(candidate));
    } else if (candidate.invalid_interposition && candidate.lookup.pn == 0 &&
               (candidate.fixed_capture || is_drop(candidate.move))) {
      retained.push_back(i);
    }
  }
  return {valid_len, std::move(retained)};
}
}  // namespace

/// 目標に届かなかった短縮の読み直しや読み足しを戻す取消しの区間。作ると探索前の状態を写してTTの書込みの記録を始める。
/// `Commit` で書込みを残し、`Rollback` でTTと候補・根の手などを探索前へ戻す。どちらも呼ばずに抜けると戻す。
class ShortenStage::ShortenWriteTrial {
 public:
  ShortenWriteTrial(PvCorePort& core, ShortenOrLoop& loop, ResolveCandidate& candidate)
      : core_{core}, loop_{loop}, candidate_{candidate}, saved_{candidate,
                                                                loop.child_max_len,
                                                                loop.and_attempted,
                                                                loop.best_and_len,
                                                                core.PvTt().ShortenStore().hidden,
                                                                core.SaveUndoState()} {
    core_.BeginTtWriteUndo();
  }
  ShortenWriteTrial(const ShortenWriteTrial&) = delete;
  ShortenWriteTrial& operator=(const ShortenWriteTrial&) = delete;
  ShortenWriteTrial(ShortenWriteTrial&&) = delete;
  ShortenWriteTrial& operator=(ShortenWriteTrial&&) = delete;
  ~ShortenWriteTrial() {
    if (open_) {
      Rollback();
    }
  }

  const ShortenWriteUndo& Saved() const { return saved_; }

  void Commit() {
    open_ = false;
    core_.CommitTtWriteUndo();
  }

  void Rollback() {
    open_ = false;
    core_.RollbackTtWriteUndo();
    candidate_ = saved_.candidate;
    loop_.child_max_len = saved_.child_max_len;
    loop_.and_attempted = saved_.and_attempted;
    loop_.best_and_len = saved_.best_and_len;
    core_.PvTt().ShortenStore().hidden = std::move(saved_.hidden_short_proofs);
    core_.RestoreUndoState(std::move(saved_.core_state));
  }

 private:
  PvCorePort& core_;
  ShortenOrLoop& loop_;
  ResolveCandidate& candidate_;
  ShortenWriteUndo saved_;
  bool open_{true};
};

std::optional<ShortenStage::ShortenResult> ShortenStage::ShortenMate(Node& n,
                                                                     MateLen max_len,
                                                                     PvConstructionSession& session,
                                                                     const PvWitnessNode* expected_witness) {
  if ((session.finalization_ready || session.witness_reconstruct_ready) && session.ShouldStop()) {
    return std::nullopt;
  }
  bool selection_changed = true;
  // 長い PV では各 OR の未解決の子の probe が pv_nodes を使い切り、既存証明をたどる再帰の結果ごと捨てられる
  // (microcosmos1525 の 1529 手)。1 段分の node を使った後の probe は省き、再帰を最後まで行う。
  // 残り枠の比率にはしない。枠の小さい短縮まで probe が減り、枠切れの短縮が TT に残す途中結果が変わる。
  const auto old_probe_end = std::exchange(session.shorten.unknown_probe_node_end,
                                           PvWorkBudget::End(core_.Monitor().NodeCount(), kPvLargeStageLimit));
  const auto restore_probe_end = Defer([&] { session.shorten.unknown_probe_node_end = old_probe_end; });
  const std::optional<MateShortening> shorten_entry =
      n.GetNodeType() == NodeType::kOrNode
          ? ShortenMateOr(n, max_len, max_len, session.probe_thpn_max, session, expected_witness, &selection_changed)
          : ShortenMateAnd(n, max_len, session.probe_thpn_max, session, expected_witness, &selection_changed);
  if (shorten_entry && !session.stops.Has(PvStopReason::kShorten)) {
    return ShortenResult{shorten_entry->entry, selection_changed, shorten_entry->kind};
  }
  if (shorten_entry && shorten_entry->entry.pn == 0 && n.GetDepth() == session.shorten_root_depth) {
    NoteStoppedRootProposal(session, shorten_entry->entry.len);
  }

  return std::nullopt;
}

bool ShortenStage::IsShortenStopped(PvConstructionSession& session) {
  return core_.ShouldStop() || session.stops.Has(PvStopReason::kShorten) || IsLocalSliceStopped(session);
}

bool ShortenStage::IsShortenStoppedOrMemoryLimitHit(PvConstructionSession& session) {
  return IsShortenStopped(session) || PvMemoryBudget::LimitHit();
}

bool ShortenStage::ProbeUnknownChild(ShortenOrLoop& loop,
                                     ResolveCandidate& candidate,
                                     PnDn probe_threshold,
                                     std::uint64_t node_limit,
                                     std::optional<MateLen> explicit_max_len) {
  Node& n = loop.n;
  PvConstructionSession& session = loop.session;
  const SearchThresholds thresholds{probe_threshold, kInfiniteThreshold};
  MateLen probe_max_len = explicit_max_len.value_or(CalcShortenSearchLen(loop.child_max_len));
  const auto move_scope = n.DoMoveScoped(candidate.move);
  if (loop.can_limit_one_ply_probe && loop.child_max_len == MateLen::Zero()) {
    Bitboard checkers = n.Pos().checkers();
    if (checkers.more_than_one()) {
      candidate.lookup.resolved = true;
      return false;
    }
    if (checkers) {
      const Square checker = checkers.pop();
      if (!between_bb(n.AndKingSquare(), checker)) {
        candidate.lookup.resolved = true;
        return false;
      }
      probe_max_len = MateLen{kOnePlyInterpositionSearchLen};
    }
  }
  // 1つの未解決候補のprobeが短縮の総枠を使い切らないよう、1回の局面数を呼び出し側の配分で制限する。
  candidate.lookup =
      core_.ProbeAnd(n, probe_max_len, thresholds, session, nullptr, /*retry_after_tca=*/true, nullptr, node_limit);
  return true;
}

void ShortenStage::ShortenNewProof(ShortenOrLoop& loop,
                                   ResolveCandidate& candidate,
                                   std::optional<std::uint64_t> slice_calls) {
  Node& n = loop.n;
  PvConstructionSession& session = loop.session;
  // 親の上界内に収まる新しい子証明は、先に再読した別候補のslackだけで除外しない。
  // 上界は探索・認証済みの現値であり、参照解や探索済み下界には使わない。
  const bool within_entry = loop.node_max_len > MateLen::Zero() && loop.node_max_len < MateLen::MaxLen() &&
                            candidate.lookup.len < loop.node_max_len;
  const bool ordinarily_promising =
      !loop.and_attempted || (loop.best_and_len && candidate.lookup.len <= *loop.best_and_len + kShortenAndLenSlack);
  // 根のprobeは CalcShortenSearchLen(child_max_len) で深さ優先に長い証明を返しやすい。根の候補だけは長さで除外せず、
  // 下の局所sliceで再帰して初手の比較手を短縮する機会を残す。
  const bool root_long_proof = n.GetDepth() == 0;
  const bool promising = within_entry || ordinarily_promising || root_long_proof;
  // slack 外の証明でも、再帰で無駄合を除くと兄弟より短くなることがある(short1000 rank 311 の B*7c)。
  // 長さ上限の probe は合駒を有効と数えるので届かない。目標は兄弟より短くし、届かなければ書込みごと戻す。
  // メモ定義の読み数も戻す。戻さないと、session の読み上限を使い切り、後の短縮が無駄合を判定できない。
  std::optional<ShortenWriteTrial> long_proof_trial;
  std::uint64_t long_proof_calls = 0;
  std::uint64_t long_proof_memo_reads = 0;
  if (!promising && !ReprobeLongNewProof(loop, candidate)) {
    if (!session.memo_exact_probe_active || !loop.best_and_len || *loop.best_and_len == MateLen::Zero() ||
        IsShortenStopped(session) || core_.ShouldStop() || !session.root_work_owner || core_.Tt().WriteUndoActive()) {
      return;
    }
    long_proof_calls = session.stats.shorten_search_calls;
    long_proof_memo_reads = session.memo_exact_reads;
    long_proof_trial.emplace(core_, loop, candidate);
    loop.child_max_len = std::min(loop.child_max_len, *loop.best_and_len - 1);
  }
  RecurseNewProof(loop, candidate, slice_calls, ordinarily_promising);
  if (!long_proof_trial) {
    return;
  }
  if (candidate.lookup.pn == 0 &&
      candidate.lookup.len < long_proof_trial->Saved().best_and_len.value_or(MateLen::Min())) {
    long_proof_trial->Commit();
    loop.child_max_len = std::min(long_proof_trial->Saved().child_max_len, candidate.lookup.len);
    return;
  }
  long_proof_trial->Rollback();
  session.stats.shorten_search_calls = long_proof_calls;
  session.memo_exact_reads = long_proof_memo_reads;
}

void ShortenStage::RecurseNewProof(ShortenOrLoop& loop,
                                   ResolveCandidate& candidate,
                                   std::optional<std::uint64_t> slice_calls,
                                   bool ordinarily_promising) {
  Node& n = loop.n;
  PvConstructionSession& session = loop.session;
  loop.child_max_len = std::min(loop.child_max_len, candidate.lookup.len);
  const auto move_scope = n.DoMoveScoped(candidate.move);
  const PvWitnessNode* expected_child =
      loop.expected_witness != nullptr && loop.expected_witness->GetMove() == candidate.move
          ? loop.expected_witness->Next().get()
          : nullptr;
  bool child_selection_changed = true;
  // entry上界だけで追加する新証明の再読に既存候補枠を付け、親sliceがあれば共有する。
  const bool local_slice = (!ordinarily_promising || slice_calls) && !session.shorten_slice;
  const PvConstructionSession::ScopedShortenSlice slice_scope{
      session,
      local_slice ? std::optional{PvWorkBudget::Share::Window(
                        core_.Monitor().NodeCount(), session.stats.shorten_search_calls,
                        PvWorkBudget::Get(PvLimit::kRetryCandidateNodes), slice_calls.value_or(kPvProbeLimit))}
                  : std::nullopt,
      local_slice};
  const OffPvInterpositionProbeWindow probe_window{n, session, loop.expected_witness, expected_child};
  session.shorten.shorten_ancestor_limit_end_ply = loop.ancestor_limit_end_ply;
  const auto entry =
      ShortenMateAnd(n, loop.child_max_len, loop.probe_thpn_max, session, expected_child, &child_selection_changed);
  const bool child_stopped_by_ancestor_limit = std::exchange(session.shorten.shorten_stopped_by_ancestor_limit, false);
  const bool budget_stopped = session.shorten_slice && session.ShouldStop();
  // 追加枠での未完結果は採らず、取得済みの完成proven上界を維持する。
  if (entry && !budget_stopped && !session.stops.Has(PvStopReason::kShortenSlice) && !core_.ShouldStop()) {
    loop.stopped_by_ancestor_limit = loop.stopped_by_ancestor_limit || child_stopped_by_ancestor_limit;
    candidate.lookup = entry->entry;
    candidate.bound_kind = entry->kind;
    candidate.shorten_selection_changed = candidate.shorten_selection_changed || child_selection_changed;
    loop.NoteAndLen(candidate.lookup.len);
  }
  loop.and_attempted = true;
}

bool ShortenStage::ReprobeLongNewProof(ShortenOrLoop& loop, ResolveCandidate& candidate) {
  PvConstructionSession& session = loop.session;
  // probe の長さ上限は目標+kShortenSearchLenMargin と緩く、真に短い手にも長い証明を返すため slack 内の限度で読み直す。
  // 上限内に届かない読み直しの書込みは後の探索を変えないよう戻し、初回手順の劣化を防ぐため根の改善だけで行う。
  if (!session.root_improvement || !loop.best_and_len || IsShortenStopped(session) || core_.ShouldStop() ||
      !session.root_work_owner || core_.Tt().WriteUndoActive()) {
    return false;
  }
  const MateLen strict_len = *loop.best_and_len + kShortenAndLenSlack;
  const auto saved_shorten_search_calls = session.stats.shorten_search_calls;
  ShortenWriteTrial trial{core_, loop, candidate};
  if (ProbeUnknownChild(loop, candidate, kInfiniteThreshold, PvWorkBudget::Get(PvLimit::kUnknownProbeNodes),
                        strict_len) &&
      candidate.lookup.pn == 0 && candidate.lookup.len <= strict_len) {
    trial.Commit();
    return true;
  }
  trial.Rollback();
  session.stats.shorten_search_calls = saved_shorten_search_calls;
  return false;
}

bool ShortenStage::ReprobeFarLongerProof(ShortenOrLoop& loop, ResolveCandidate& candidate) {
  PvConstructionSession& session = loop.session;
  const MateLen target = loop.child_max_len;
  // 初回の構築で読み直すと、後の根の改善が縮める手を変えて最終の手順が伸びることがある。ReprobeLongNewProof と
  // 同じく根の改善だけで行う。
  if (!session.root_improvement || candidate.lookup.pn != 0 || candidate.lookup.resolved ||
      target < MateLen{kShortenFarLongerProofMinTarget} || !session.root_work_owner || core_.Tt().WriteUndoActive() ||
      IsShortenStopped(session) || core_.ShouldStop()) {
    return false;
  }
  const auto key = std::make_tuple(loop.n.BoardKeyAfter(candidate.move),
                                   static_cast<std::uint32_t>(loop.n.OrHandAfter(candidate.move)),
                                   static_cast<std::uint16_t>(candidate.lookup.len.Len()));
  if (const auto failure = session.shorten.far_longer_reprobe_failures.find(key);
      failure != session.shorten.far_longer_reprobe_failures.end() && target.Len() <= failure->second) {
    return false;
  }
  const auto saved_shorten_search_calls = session.stats.shorten_search_calls;
  ShortenWriteTrial trial{core_, loop, candidate};
  bool proven = false;
  {
    const auto move_scope = loop.n.DoMoveScoped(candidate.move);
    // TT の旧証明の探索済み手数で止まらないよう `explore_to_len` で読む。
    const auto proof = core_.SearchWithinNodes(loop.n, PvWorkBudget::Get(PvLimit::kRetryCandidateNodes), nullptr,
                                               target, /*explore_to_len=*/true);
    proven = proof && proof->Pn() == 0 && proof->GetProvenData().len <= target;
    if (proven) {
      // SearchWithinNodes は探索起点の結果を TT へ書かないため、ここで書く。
      core_.Tt().Store(loop.n, *proof);
    }
  }
  if (proven) {
    if (const auto entry = core_.PvTt().LookupBestEntryAfter(loop.n, candidate.move, false)) {
      candidate.lookup = *entry;
    }
  }
  if (proven && candidate.lookup.pn == 0 && candidate.lookup.len <= target && !core_.UndoGcStopped()) {
    trial.Commit();
    return true;
  }
  trial.Rollback();
  session.stats.shorten_search_calls = saved_shorten_search_calls;
  if (!core_.UndoGcStopped()) {
    auto& failed_target = session.shorten.far_longer_reprobe_failures[key];
    failed_target = std::max(failed_target, static_cast<std::uint16_t>(target.Len()));
  }
  return false;
}

std::optional<MateLen> ShortenStage::RootShorterProbeLen(const ShortenOrLoop& loop, const ResolveCandidate& candidate) {
  if (loop.n.GetDepth() != 0 || !loop.session.root_improvement) {
    return std::nullopt;
  }
  std::optional<MateLen> shortest_other;
  for (const auto& other : loop.candidates) {
    if (&other != &candidate && other.lookup.pn == 0 && other.lookup.len > MateLen::Zero() &&
        other.lookup.len <= loop.child_max_len) {
      shortest_other = shortest_other ? std::min(*shortest_other, other.lookup.len) : other.lookup.len;
    }
  }
  if (!shortest_other) {
    return std::nullopt;
  }
  // 同じ手数の詰みでは根は縮まず、手数の偶奇から1手短い詰みもない。2手短い詰みだけを探す。
  // probe は無駄合も有効と数えるので、幅(kShortenSearchLenMargin)は残す。幅を除くと、無駄合を除いて縮む詰みを
  // 見つけられず、short1000 の 3 問(rank 222、255、408)で根の手数がメモ定義より長くなった。
  return *shortest_other - 2;
}

void ShortenStage::ShortenOrUnknownChild(ShortenOrLoop& loop, ResolveCandidate& candidate) {
  Node& n = loop.n;
  PvConstructionSession& session = loop.session;
  if (candidate.lookup.pn >= kInfiniteThreshold || candidate.lookup.resolved || loop.node_max_len <= MateLen{1}) {
    return;
  }
  if (core_.Monitor().NodeCount() >= session.shorten.unknown_probe_node_end) {
    candidate.alternatives_incomplete = true;
    session.alternatives_incomplete = true;
    return;
  }
  const auto shorter_len = RootShorterProbeLen(loop, candidate);
  // 根の1手詰めは ShortenMateOr の入口で返すので、子の 0 手詰めは探さない。
  if (shorter_len && *shorter_len < MateLen{2}) {
    return;
  }
  const auto shorter_query = shorter_len ? std::optional{CalcShortenSearchLen(*shorter_len)} : std::nullopt;

  // 長い根候補だけ probe のしきい値を増やし、共有PV予算と停止条件は維持する。
  const PnDn base_threshold = CalcProbeThpn(candidate.lookup.pn, loop.probe_thpn_max);
  const PnDn probe_threshold =
      n.GetDepth() == 0 && loop.node_max_len >= MateLen{13} && base_threshold < kInfiniteThreshold - 2 * kPnDnUnit
          ? base_threshold + 2 * kPnDnUnit
          : base_threshold;
  // 1つの未解決候補のprobeが短縮の総枠を使い切らないよう、1回の局面数を制限する。
  if (!ProbeUnknownChild(loop, candidate, probe_threshold, PvWorkBudget::Get(PvLimit::kUnknownProbeNodes),
                         shorter_query)) {
    return;
  }
  if (candidate.lookup.pn == 0) {
    ShortenNewProof(loop, candidate);
  }
  if (candidate.lookup.pn == 0) {
    candidate.lookup.resolved = true;
  } else if (!shorter_len || candidate.lookup.dn != 0) {
    // probe が決着しなかった候補は調べ残しとして記録し、`resolved` は立てない。
    // 根を縮める手数の詰みがないと読み切った手は、調べ残しではない。
    candidate.alternatives_incomplete = true;
    session.alternatives_incomplete = true;
  }
}

void ShortenStage::ExtendRootUnknownProbes(ShortenOrLoop& loop) {
  Node& n = loop.n;
  PvConstructionSession& session = loop.session;
  if (n.GetDepth() != 0 || loop.node_max_len <= MateLen{1}) {
    return;
  }
  // 全候補の probe 1回を終えた後に、残った未解決の初手だけを pn の小さい順に読み足す。
  // 1回目の probe より前に読み足すと、長い証明がTTに入り、後の候補の probe が短い詰みを見つけにくくなる。
  std::vector<ResolveCandidate*> pending;
  for (auto& candidate : loop.candidates) {
    if (candidate.lookup.pn != 0 && candidate.lookup.pn < kInfiniteThreshold && candidate.lookup.dn != 0 &&
        candidate.lookup.repetition_start >= kMaxDepthFromRoot && candidate.lookup.len <= loop.child_max_len) {
      pending.push_back(&candidate);
    }
  }
  std::stable_sort(pending.begin(), pending.end(), [](const ResolveCandidate* lhs, const ResolveCandidate* rhs) {
    return lhs->lookup.pn < rhs->lookup.pn;
  });
  for (std::size_t i = 0; i < pending.size(); ++i) {
    // 目標に届かなかった読み足しはTTごと戻すので、戻せない文脈では読み足さない。
    if (IsShortenStopped(session) || core_.ShouldStop() || !session.root_work_owner || core_.Tt().WriteUndoActive()) {
      return;
    }
    ResolveCandidate& candidate = *pending[i];
    // 証明済みの別の初手と同じ手数では根は縮まない。目標はそれより1手短くする。
    MateLen tightened_max_len = loop.child_max_len;
    for (const auto& other : loop.candidates) {
      if (&other != &candidate && other.lookup.pn == 0 && other.lookup.len > MateLen::Zero() &&
          other.lookup.len <= tightened_max_len) {
        tightened_max_len = other.lookup.len - 1;
      }
    }
    if (const auto shorter_len = RootShorterProbeLen(loop, candidate);
        candidate.lookup.len > tightened_max_len || (shorter_len && *shorter_len < MateLen{2})) {
      continue;
    }
    // 目標に届かなかった読み足しの長い証明や未解決の途中結果は、後の候補や次の短縮反復の探索を変える。
    // 目標以下の証明を得たときだけ書込みを残し、それ以外は読み足す前へ戻す。消費したnode数は戻さない。
    ShortenWriteTrial trial{core_, loop, candidate};
    ExtendRootUnknownProbe(loop, candidate, pending.size() - i, tightened_max_len);
    if (candidate.lookup.pn == 0 && candidate.lookup.len <= tightened_max_len) {
      trial.Commit();
      continue;
    }
    trial.Rollback();
  }
}

void ShortenStage::ExtendRootUnknownProbe(ShortenOrLoop& loop,
                                          ResolveCandidate& candidate,
                                          std::uint64_t pending,
                                          MateLen tightened_max_len) {
  PvConstructionSession& session = loop.session;
  // 残りのPV予算を、この手と後に残る未解決の初手、後段の短縮で等分する。
  const std::uint64_t start_nodes = core_.Monitor().NodeCount();
  const std::uint64_t start_calls = session.stats.shorten_search_calls;
  const std::uint64_t allocation =
      std::min(PvWorkBudget::Get(PvLimit::kUnknownProbeNodes), PvWorkBudget::Remaining(start_nodes) / (pending + 1));
  // 呼出回数は局面数の配分と、TTのGC発動線までの空きに収める。目標に届かない読み足しの書込みは戻すので、
  // GCを起こしてまでTTを埋めない。局面数を数えずGCも起きない文脈で、満杯のTTの走査が伸び続けるのも防ぐ。
  const auto& table = core_.Tt().GetRegularTable();
  const std::uint64_t tt_room = static_cast<std::uint64_t>(
      std::max(0.0, kExecuteGcHashRate - table.CalculateHashRate()) * static_cast<double>(table.Capacity()));
  std::uint64_t call_allocation = std::min(allocation, tt_room);
  if (session.shorten_budget_active) {
    call_allocation = std::min(
        call_allocation,
        (session.shorten_search_call_limit - std::min(session.shorten_search_call_limit, start_calls)) / (pending + 1));
  }
  PnDn threshold =
      std::max(IncrementPnDn(candidate.lookup.pn),
               std::min(CalcProbeThpn(candidate.lookup.pn, loop.probe_thpn_max), kInfiniteThreshold / 2) * 2);
  for (;;) {
    const std::uint64_t spent_nodes = core_.Monitor().NodeCount() - start_nodes;
    const std::uint64_t spent_calls = session.stats.shorten_search_calls - start_calls;
    if (spent_nodes >= allocation || spent_calls >= call_allocation) {
      return;
    }
    const PnDn before_pn = candidate.lookup.pn;
    const PnDn before_dn = candidate.lookup.dn;
    // 配分した局面数と短縮呼出回数の局所sliceで打ち切る。
    const bool probe_slice = !session.shorten_slice;
    bool probed = false;
    bool probe_slice_stopped = false;
    {
      const PvConstructionSession::ScopedShortenSlice slice_scope{
          session,
          probe_slice ? std::optional{PvWorkBudget::Share::Window(
                            core_.Monitor().NodeCount(), session.stats.shorten_search_calls, allocation - spent_nodes,
                            call_allocation - spent_calls)}
                      : std::nullopt,
          probe_slice};
      const auto shorter_len = RootShorterProbeLen(loop, candidate);
      probed = ProbeUnknownChild(loop, candidate, threshold, allocation - spent_nodes,
                                 shorter_len ? std::optional{CalcShortenSearchLen(*shorter_len)} : std::nullopt);
      probe_slice_stopped = probe_slice && session.stops.Has(PvStopReason::kShortenSlice);
    }
    if (!probed) {
      return;
    }
    if (candidate.lookup.pn == 0) {
      // 目標より大きく長い証明は再読しても目標に届きにくい。再読せずに読み足しを戻す。
      const std::uint32_t slack = std::max(kShortenExistingProofLenSlack,
                                           tightened_max_len.Len() / kShortenOwnTargetExistingProofLenSlackDivisor);
      if (candidate.lookup.len > tightened_max_len + slack) {
        return;
      }
      const MateLen bound = loop.child_max_len;
      loop.child_max_len = tightened_max_len;
      const std::uint64_t spent_calls_after_probe = session.stats.shorten_search_calls - start_calls;
      // 再読は既定の候補枠で行い、呼出回数は配分の残りまでにする。長い証明を縮めるだけで配分を使い切らない。
      ShortenNewProof(
          loop, candidate,
          std::min(call_allocation > spent_calls_after_probe ? call_allocation - spent_calls_after_probe : 0,
                   kPvProbeLimit));
      loop.child_max_len = std::min(bound, candidate.lookup.len);
      return;
    }
    // 打ち切った、反証した、詰み手数の下界が目標を超えた、または pn と dn が動かない(探索長の上限で読み進めない)。
    if (probe_slice_stopped || candidate.lookup.dn == 0 || candidate.lookup.pn >= kInfiniteThreshold ||
        candidate.lookup.repetition_start < kMaxDepthFromRoot || candidate.lookup.len > tightened_max_len ||
        IsShortenStopped(session) || core_.ShouldStop() ||
        (candidate.lookup.pn == before_pn && candidate.lookup.dn == before_dn)) {
      return;
    }
    // しきい値を倍々に伸ばし、配分した局面数の範囲で決着まで読む。
    threshold = std::max(IncrementPnDn(candidate.lookup.pn),
                         threshold >= kInfiniteThreshold / 2 ? kInfiniteThreshold - 1 : threshold * 2);
  }
}

bool ShortenStage::ShortenExistingProof(ShortenOrLoop& loop, ResolveCandidate& candidate) {
  Node& n = loop.n;
  PvConstructionSession& session = loop.session;
  bool recursive_update = false;
  const Move move = candidate.move;
  const auto move_scope = n.DoMoveScoped(move);
  const PvWitnessNode* expected_child = loop.expected_witness != nullptr && loop.expected_witness->GetMove() == move
                                            ? loop.expected_witness->Next().get()
                                            : nullptr;
  bool child_selection_changed = true;
  // 未解決の別候補が残るORでは、旧証明の再読だけで全反復枠を使い切らない。
  // 親sliceは共有し、総時計・nodes・callsと採用済みownerは維持する。
  // 駒余り削減と確定済みownerの合駒repairは通常枠を維持する。
  // 検証済み余りなし表示を保持した、owner未確定の選択比較だけを分配する。
  const bool local_slice =
      session.witness_reconstruct_ready && !session.certified_frontier.selected && !session.shorten_slice &&
      std::any_of(loop.candidates.begin(), loop.candidates.end(),
                  [](const auto& other) {
                    return other.lookup.pn != 0 && other.lookup.pn < kInfiniteThreshold && other.lookup.dn != 0 &&
                           !other.lookup.resolved && other.lookup.repetition_start >= kMaxDepthFromRoot;
                  }) &&
      (!session.shorten_budget_active || !session.ShouldStop());
  const std::uint64_t candidate_nodes = PvWorkBudget::Get(PvLimit::kRetryCandidateNodes);
  // 根の構築の根の手(指した後の n は深さ1)は、旧証明全体を読み直すので上限を広げる。
  // 中断結果は捨てるため狭い上限では長い旧証明が縮まらず、深い局面まで広げると途中の証明が変わる。
  const std::uint64_t existing_node_limit =
      session.root_construction && n.GetDepth() == 1 ? std::max(candidate_nodes, kPvStageLimit) : candidate_nodes;
  const PvConstructionSession::ScopedShortenSlice slice_scope{
      session,
      local_slice
          ? std::optional{PvWorkBudget::Share::Window(core_.Monitor().NodeCount(), session.stats.shorten_search_calls,
                                                      existing_node_limit, kPvProbeLimit)}
          : std::nullopt,
      local_slice};
  const OffPvInterpositionProbeWindow probe_window{n, session, loop.expected_witness, expected_child};
  session.shorten.shorten_ancestor_limit_end_ply = loop.ancestor_limit_end_ply;
  const auto entry =
      ShortenMateAnd(n, loop.child_max_len, loop.probe_thpn_max, session, expected_child, &child_selection_changed);
  const bool child_stopped_by_ancestor_limit = std::exchange(session.shorten.shorten_stopped_by_ancestor_limit, false);
  const bool budget_stopped = session.shorten_slice && session.ShouldStop();
  // 局所中断した再帰の結果は採らず、取得済みの旧proofを次候補のfallbackに残す。
  if (entry && !budget_stopped && !session.stops.Has(PvStopReason::kShortenSlice) && !core_.ShouldStop()) {
    recursive_update = true;
    loop.stopped_by_ancestor_limit = loop.stopped_by_ancestor_limit || child_stopped_by_ancestor_limit;
    candidate.lookup = entry->entry;
    candidate.bound_kind = entry->kind;
    candidate.shorten_selection_changed = candidate.shorten_selection_changed || child_selection_changed;
    loop.NoteAndLen(candidate.lookup.len);
  }
  loop.and_attempted = true;
  if (recursive_update) {
    // 再帰が採用した値の `resolved` をそのまま引き継ぐ。
  } else if (budget_stopped || session.stops.Has(PvStopReason::kShortenSlice) || core_.ShouldStop()) {
    // 再帰が中断・予算切れで終わった候補は調べ残しとして記録し、`resolved` は立てない。
    candidate.lookup.resolved = false;
    candidate.alternatives_incomplete = true;
    session.alternatives_incomplete = true;
  } else {
    candidate.lookup.resolved = true;
  }
  return recursive_update;
}

void ShortenStage::ShortenOrProvenChild(ShortenOrLoop& loop, ResolveCandidate& candidate) {
  Node& n = loop.n;
  PvConstructionSession& session = loop.session;
  // 劣等持駒の証明の保護は、その持駒の局面で縮めたことしか表さない。持駒が多いと短い詰みがあり得るため、
  // 根に近い OR では、目標より長く同じ持駒の保護済みの証明がなければ縮める。
  // メモ定義の反復では目標と同じ手数でも縮める。劣等持駒の保護は通常の規則で作られ、無駄合を除くと短くなりうる。
  const bool len_may_shrink = session.memo_exact_probe_active ? candidate.lookup.len >= loop.child_max_len
                                                              : candidate.lookup.len > loop.child_max_len;
  if (candidate.lookup.resolved && len_may_shrink &&
      n.GetDepth() <= static_cast<Depth>(kShortenInferiorProtectionMaxDepth) &&
      !core_.PvTt().HasExactProtectedProofAfter(n, candidate.move)) {
    candidate.lookup.resolved = false;
  }
  const auto before = candidate.lookup;
  // 旧証明が目標より大きく長くても、実際の最短は目標より短いことがあるので再帰する。
  // ただし他の持駒のORなど目標が証明長に届かない文脈で `resolved` を立てると、同一盤面への正当な再訪が
  // 「短縮済み」とみなされて飛ばされる。大きく長い旧証明の再帰では `resolved` を立てずに保存する。
  // 目標がこのORの現証明より1手短いだけなら、目標は現証明から届く範囲にあり、上の文脈には当たらないので許容を広げる。
  const bool own_shortening_target = loop.node_max_len > MateLen::Zero() && loop.node_max_len < MateLen::MaxLen() &&
                                     loop.child_max_len + 1 >= loop.node_max_len;
  const std::uint32_t existing_proof_slack_divisor =
      own_shortening_target ? kShortenOwnTargetExistingProofLenSlackDivisor : kShortenExistingProofLenSlackDivisor;
  const std::uint32_t existing_proof_slack =
      std::max(kShortenExistingProofLenSlack, loop.child_max_len.Len() / existing_proof_slack_divisor);
  const bool reprobed =
      candidate.lookup.len > loop.child_max_len + existing_proof_slack && ReprobeFarLongerProof(loop, candidate);
  const bool far_longer_than_target = candidate.lookup.len > loop.child_max_len + existing_proof_slack;
  loop.child_max_len = std::min(loop.child_max_len, candidate.lookup.len);
  const MateLen recursive_query_len = loop.child_max_len;
  bool recursive_update = false;
  // 同じ旧証明の再帰が目標に届かなかったなら、同じかより短い目標にも届かないとみなして省く。枠の打ち切りで
  // 届かなかった再帰も記録する。目標の手数上限の新しい探索はこの記録を見ずに先に行う(ReprobeFarLongerProof)。
  const auto failure_key =
      std::make_tuple(n.BoardKeyAfter(candidate.move), static_cast<std::uint32_t>(n.OrHandAfter(candidate.move)),
                      static_cast<std::uint16_t>(candidate.lookup.len.Len()));
  const auto failure = session.shorten.far_longer_proof_failures.find(failure_key);
  const bool known_failure =
      failure != session.shorten.far_longer_proof_failures.end() && loop.child_max_len.Len() <= failure->second;
  const bool outer_unprotected = core_.PvTt().ShortenStore().unprotected;
  // 大きく長い旧証明の外側の再帰は、目標に届かなければ書込みを戻す。戻せない文脈では再帰しない。
  // 内側の再帰は外側の戻しに含まれる。目標が kShortenFarLongerProofMinTarget 未満なら外側では再帰せず、
  // 内側では小さい call 上限の slice を置いて再帰する。
  const bool far_outermost = far_longer_than_target && !outer_unprotected;
  const bool far_small_target = far_longer_than_target && loop.child_max_len.Len() < kShortenFarLongerProofMinTarget;
  const bool far_allowed =
      !far_longer_than_target ||
      (!known_failure &&
       (outer_unprotected || (!far_small_target && session.root_work_owner && !core_.Tt().WriteUndoActive())));
  if (!candidate.lookup.resolved && far_allowed) {
    const auto unprotected_scope =
        UnprotectShortenStore(core_.PvTt().ShortenStore().unprotected, far_longer_than_target);
    std::optional<ShortenWriteTrial> trial;
    const std::uint64_t memo_reads_before = session.memo_exact_reads;
    if (far_outermost) {
      trial.emplace(core_, loop, candidate);
    }
    // 目標に届かない再帰は大きな木を辿ることがあるので、外側の1回ごとに局所sliceで抑える。
    // 親sliceがあれば、その残りの中に入れ子で置く。call予算は残りの半分までにして、
    // 届かない再帰で全体予算を使い切らない。中断した再帰の結果は採らない。
    const bool own_slice = far_outermost || far_small_target;
    std::optional<PvWorkBudget::Share> far_slice;
    if (own_slice) {
      const auto nodes = core_.Monitor().NodeCount();
      const auto calls = session.stats.shorten_search_calls;
      std::uint64_t node_limit = PvWorkBudget::Default(PvLimit::kNarrowDefenseNodes);
      std::uint64_t call_limit = std::numeric_limits<std::uint64_t>::max();
      if (session.shorten_slice) {
        const auto spent_nodes =
            nodes >= session.shorten_slice->start_nodes ? nodes - session.shorten_slice->start_nodes : 0;
        const auto spent_calls =
            calls >= session.shorten_slice->start_calls ? calls - session.shorten_slice->start_calls : 0;
        node_limit =
            std::min(node_limit, session.shorten_slice->nodes - std::min(session.shorten_slice->nodes, spent_nodes));
        call_limit = (session.shorten_slice->calls - std::min(session.shorten_slice->calls, spent_calls)) / 2;
      }
      if (session.shorten_budget_active && calls < session.shorten_search_call_limit) {
        call_limit = std::min<std::uint64_t>(call_limit, (session.shorten_search_call_limit - calls) / 2);
      }
      if (far_small_target) {
        call_limit = std::min<std::uint64_t>(call_limit, kPvRetryLimit);
      }
      far_slice = PvWorkBudget::Share::Window(nodes, calls, node_limit, call_limit);
    }
    {
      const PvConstructionSession::ScopedShortenSlice slice_scope{session, far_slice, own_slice};
      recursive_update = ShortenExistingProof(loop, candidate);
    }
    const bool far_failed = far_longer_than_target && candidate.lookup.len > recursive_query_len;
    // 取消しの区間がGCの延期で止まった失敗は、GCの後に届き得るので記録しない。
    if (far_failed && !core_.UndoGcStopped()) {
      auto& failed_target = session.shorten.far_longer_proof_failures[failure_key];
      failed_target = std::max(failed_target, static_cast<std::uint16_t>(recursive_query_len.Len()));
    }
    if (trial && !far_failed) {
      trial->Commit();
    } else if (trial) {
      // 届かなかった再帰は、TT・千日手table・隠れ短詰み・根の手の情報・候補を再帰前へ戻す。
      // 消費したnode数は戻さず、外側の予算へ数える。メモ定義の読み数は戻す。戻さないと session の読み上限を
      // 使い切り、後の兄弟の短縮が無駄合を判定できない(MemoDefinitionProbeRemovesFarInterpositionCoveredByReturnedMate)。
      trial->Rollback();
      session.memo_exact_reads = memo_reads_before;
      recursive_update = false;
    }
  }
  // 選ばれていない根の手の証明が縮んでも、選択が変わらなければ frontier は同じになる。
  // 後の段で選択を変えうる進展として数え、同じ frontier での打ち切りを遅らせる。
  if ((recursive_update || reprobed) && session.root_construction && n.GetDepth() == 0 && before.pn == 0 &&
      candidate.lookup.pn == 0 && candidate.lookup.len < before.len) {
    ++session.shortened_root_move_proofs;
  }
}

std::optional<MateShortening> ShortenStage::ShortenMateOr(Node& n,
                                                          MateLen max_len,
                                                          MateLen node_max_len,
                                                          PnDn probe_thpn_max,
                                                          PvConstructionSession& session,
                                                          const PvWitnessNode* expected_witness,
                                                          bool* selection_changed) {
  const int ancestor_limit_end_ply = std::exchange(session.shorten.shorten_ancestor_limit_end_ply, 0);
  bool stopped_by_ancestor_limit = false;
  const auto publish_stopped_by_ancestor_limit =
      Defer([&] { session.shorten.shorten_stopped_by_ancestor_limit = stopped_by_ancestor_limit; });
  if (n.GetDepth() >= kMaxDepthFromRoot || max_len <= MateLen::Zero() || IsShortenStopped(session) ||
      ((session.finalization_ready || session.witness_reconstruct_ready) && session.ShouldStop())) {
    return std::nullopt;
  }

  const bool can_limit_one_ply_probe = max_len == MateLen{1};
  const bool needs_terminal_mate_check = can_limit_one_ply_probe && n.Pos().in_check();
  Move mate_move = MOVE_NONE;
  if (const auto one_ply_mate = core_.PvTt().TryStoreOnePlyMate(n, max_len, &mate_move)) {
    if (selection_changed != nullptr) {
      *selection_changed = expected_witness == nullptr || expected_witness->GetMove() != mate_move ||
                           expected_witness->Next() != nullptr;
    }
    return MateShortening{*one_ply_mate};
  }

  std::vector<ResolveCandidate>& candidates = ResolveCandidates(n, session.scratch);
  if (candidates.empty()) {
    return std::nullopt;
  }
  for (auto& candidate : candidates) {
    candidate.shorten_selection_changed = expected_witness == nullptr || candidate.move != expected_witness->GetMove();
  }

  for (auto& candidate : candidates) {
    if (candidate.lookup.repetition_start < kMaxDepthFromRoot) {
      continue;
    }
    if (needs_terminal_mate_check) {
      const auto move_scope = n.DoMoveScoped<kSkipRepetitionJudge>(candidate.move);
      if (IsMatedForPv(n.Pos())) {
        candidate.lookup = MakeTerminalEntry(n, /*proof_by_invalid_drop=*/false);
        core_.PvTt().StoreNodeValue(n, MOVE_NONE, candidate.lookup, /*pv_chain_complete=*/true);
        continue;
      }
    }
    if (const auto entry = core_.PvTt().LookupBestEntryAfter(n, candidate.move)) {
      candidate.lookup = *entry;
    }
    // 完成鎖は短縮結果で置き換わらず、保護だけが付く。その手数を使うと、同じ局面へ別の手順から来たとき、
    // 既に見つけた短い証明を使わずに長い値で親を返す。隠れた短い証明の手数を短縮済みとして使い、再帰しない
    // (再帰で増える保存が後の ResolveMate を変える)。手順は根の ResolveMate が隠れた証明で組み直す。
    if (candidate.lookup.pn == 0 && candidate.lookup.resolved && !core_.PvTt().ShortenStore().hidden.empty()) {
      if (const auto hidden =
              core_.PvTt().LookupHiddenShortProof(n.BoardKeyAfter(candidate.move), n.OrHandAfter(candidate.move));
          hidden && ComparePvCandidate(PvSide::kAttacker, hidden->len, hidden->effective_unused, candidate.lookup.len,
                                       candidate.lookup.effective_unused) == PvOrder::kLhsBetter) {
        candidate.lookup = *hidden;
        candidate.lookup.resolved = true;
      }
    }
    if (!candidate.lookup.in_tt) {
      const auto move_scope = n.DoMoveScoped(candidate.move);
      const SearchThresholds thresholds{kPnDnUnit, kInfiniteThreshold};
      candidate.lookup = core_.ProbeAnd(n, MateLen{3}, thresholds, session);
    }
    DeferFarDropCheck(n, candidate);
  }
  SortResolveCandidates(candidates, PreferResolveMateOrCandidate);

  if (!candidates.empty()) {
    ResolveCandidate& candidate = candidates.front();
    if (candidate.lookup.pn == 0 && candidate.lookup.len == MateLen::Zero()) {
      if (const auto parent_entry = StoreShortenOrParent(n, candidate, node_max_len, session, expected_witness)) {
        if (selection_changed != nullptr) {
          *selection_changed = candidate.shorten_selection_changed ||
                               (expected_witness != nullptr && expected_witness->Next() != nullptr);
        }
        return parent_entry;
      }
    }
  }

  ShortenOrLoop loop{
      n,           session, candidates,   expected_witness,      probe_thpn_max, node_max_len, can_limit_one_ply_probe,
      max_len - 1, false,   std::nullopt, ancestor_limit_end_ply};
  // 確認では未解決の子のprobeを旧証明の再読より先に行い、旧証明の再読で枠を使い切る前に短い詰みを探す。
  const bool probe_first = session.shorten.narrow_defense_verify_active;
  // 長い部分木では、目標に届かない既存証明の再帰が大きな木を辿る。未解決の子の probe を先に行い、
  // 短い新証明で目標を先に縮めて、既存証明の再帰を大きく長い証明の扱い(局所枠と書込みの取消し)にする。
  const bool unknown_first = probe_first || node_max_len.Len() >= kShortenUnknownFirstMinNodeMaxLen;
  std::vector<bool> visited(candidates.size(), false);
  for (int pass = unknown_first ? 0 : 1; pass < 2 && !loop.stopped_by_ancestor_limit; ++pass) {
    for (std::size_t i = 0; i < candidates.size(); ++i) {
      auto& candidate = candidates[i];
      if (visited[i] || (pass == 0 && candidate.lookup.pn == 0)) {
        continue;
      }
      // 祖先の AND の値に足りる子の証明があれば、それより短い詰みは祖先の手数を変えないので探さない。
      if (loop.ancestor_limit_end_ply > 0 && std::any_of(candidates.begin(), candidates.end(), [&](const auto& other) {
            return other.lookup.pn == 0 && other.lookup.repetition_start >= kMaxDepthFromRoot &&
                   n.GetDepth() + 1 + static_cast<int>(other.lookup.len.Len()) <= loop.ancestor_limit_end_ply;
          })) {
        loop.stopped_by_ancestor_limit = true;
        break;
      }
      // 確認では、目標に収まる子の証明が一つあれば残りの子を読まない。
      if (probe_first && std::any_of(candidates.begin(), candidates.end(), [&](const auto& other) {
            return other.lookup.pn == 0 && other.lookup.repetition_start >= kMaxDepthFromRoot &&
                   other.lookup.len < max_len;
          })) {
        break;
      }
      visited[i] = true;
      if (IsShortenStopped(session)) {
        continue;
      }
      if (candidate.lookup.pn != 0) {
        ShortenOrUnknownChild(loop, candidate);
        continue;
      }
      // 1回目の構築が収束した根の手の子の短縮は、長い問題で2回目の時間の大半を使うが、手順を縮めた例が無い(#1444)。
      if (n.GetDepth() == 0 && candidate.move == session.settled_root_move) {
        continue;
      }
      ShortenOrProvenChild(loop, candidate);
    }
  }
  if (!probe_first) {
    ExtendRootUnknownProbes(loop);
  }
  SortResolveCandidates(candidates, PreferResolveMateOrCandidate);
  if (n.GetDepth() == 0 && !candidates.empty() && candidates.front().lookup.pn == 0) {
    const MateLen selected_len = candidates.front().lookup.len;
    session.root_tied_alternative =
        session.root_tied_alternative ||
        std::any_of(std::next(candidates.begin()), candidates.end(), [selected_len](const ResolveCandidate& other) {
          return other.lookup.pn == 0 && other.lookup.len <= selected_len + kShortenAndLenSlack;
        });
  }

  stopped_by_ancestor_limit = loop.stopped_by_ancestor_limit;
  if (!candidates.empty()) {
    // 最短まで縮めていない値は保護せず、後で同じ局面を通るときに縮め直せるようにする。
    const auto unprotected_scope =
        UnprotectShortenStore(core_.PvTt().ShortenStore().unprotected, stopped_by_ancestor_limit);
    const auto parent_entry = StoreShortenOrParent(n, candidates.front(), node_max_len, session, expected_witness);
    if (parent_entry) {
      if (selection_changed != nullptr) {
        *selection_changed = candidates.front().shorten_selection_changed;
      }
    }
    return parent_entry;
  }
  return std::nullopt;
}

// 診断出力の整形で1行増え、行数のしきい値を超えた既存関数。分割は行わない。
// NOLINTNEXTLINE(readability-function-size)
std::optional<MateShortening> ShortenStage::StoreShortenOrParent(Node& n,
                                                                 ResolveCandidate& candidate,
                                                                 MateLen node_max_len,
                                                                 PvConstructionSession& session,
                                                                 const PvWitnessNode* expected_witness) {
  if (IsLocalSliceStopped(session)) {
    return std::nullopt;
  }
  if (candidate.lookup.pn != 0) {
    return std::nullopt;
  }

  const MateLen child_len = candidate.lookup.len;
  const MateLen parent_len = child_len + 1;
  if (child_len >= node_max_len) {
    return std::nullopt;
  }

  const NodeValue parent_value = MakeProvenOrNodeValue(n, candidate.move, candidate.lookup);
  const tt::SearchResult parent_result = MakeSearchResult(parent_value, candidate.move);
  const LookupEntry parent_lookup{parent_value, candidate.lookup.resolved};
  const auto old_complete = core_.PvTt().LookupCompletePvEntry(n, MateLen::MaxLen(), false);
  // 保持した完成証明より短い親を返す経路は、同じ frontier でもTTが進んだことを収束判定へ伝える。
  const bool shortens_complete = old_complete && parent_len < old_complete->len;
  const auto note_shortened = [&] { session.shortened_complete_proofs += shortens_complete ? 1 : 0; };
  if (core_.Reporter() && old_complete && parent_len < old_complete->len) {
    core_.Reporter()->DiagStream() << "pv certified parent proposal depth=" << n.GetDepth() << " target=" << parent_len
                                   << " expected=" << static_cast<bool>(expected_witness) << " expected_context="
                                   << (expected_witness && expected_witness->Context() == WitnessContext(n))
                                   << " expected_len="
                                   << (expected_witness ? expected_witness->Update().len : MateLen::Zero())
                                   << " expected_move=" << (expected_witness ? expected_witness->GetMove() : MOVE_NONE)
                                   << " active=" << session.shorten_budget_active
                                   << " repair_ms=" << session.certified_repair_ms;
  }
  // 既存witnessと異なる短いOR提案も、実履歴の全H/R証明が完成した場合だけ採用する。
  if (!session.certified_frontier.selected && expected_witness && expected_witness->Context() == WitnessContext(n) &&
      old_complete && parent_len < old_complete->len) {
    const auto& history = n.MovesFromStart();
    session.certified_frontier.RememberOrProposal(*expected_witness, MovesFromRoot{history.begin(), history.end()},
                                                  candidate.move, parent_len);
  }
  const auto* selected_expected = session.certified_frontier.Find(WitnessContext(n));
  if (selected_expected && old_complete && parent_len < old_complete->len) {
    const auto outcome = core_.TryCertifiedAndRepair(n, parent_len, session, selected_expected, candidate.move);
    if (const auto bound = core_.CertifiedBoundForParent(n, outcome, parent_len,
                                                         session.certified_repair_certificate_limit, candidate.move)) {
      candidate.shorten_selection_changed = true;
      note_shortened();
      return bound;
    }
  }
  // 現履歴の完成子Hが今回の提案と一致する場合は、旧completeがなくてもOR親を全readerで認証する。
  // 数値だけの子候補・別履歴・未完成Hはこの入口を使わない。
  bool owned_child_proposal = false;
  if (!core_.PvTt().CertifiedRepair().proofs.empty() && IsUsablePvMove(n, candidate.move)) {
    const auto scope = n.DoMoveScoped(candidate.move);
    if (const auto child = core_.PvTt().CertifiedRepair().FindActualRoot(WitnessContext(n), candidate.lookup.len)) {
      owned_child_proposal = child->Update().len == candidate.lookup.len;
    }
  }
  const bool shorter_complete = old_complete && parent_len < old_complete->len && old_complete->hand == n.OrHand();
  if (!core_.PvTt().CertifiedRepair().proofs.empty() && (shorter_complete || owned_child_proposal)) {
    const auto started_time = core_.Monitor().ElapsedMs();
    const auto started_nodes = core_.Monitor().NodeCount();
    bool repair_nodes_stopped = false;
    const auto consume = [&] {
      if (IsLocalSliceStopped(session)) {
        return false;
      }
      if (!PvWorkBudget::HasNodeRoom(session.certified_repair_nodes, core_.Monitor().NodeCount() - started_nodes,
                                     session.certified_repair_node_limit)) {
        repair_nodes_stopped = true;
        return false;
      }
      if (session.TtWitnessReadsExhausted() || core_.ShouldStop() ||
          core_.RemainingPvWork() <= session.certified_repair_witness_reserve ||
          session.certified_repair_calls >= session.certified_repair_call_limit) {
        return false;
      }
      ++session.certified_repair_calls;
      ++session.stats.tt_witness_read_calls;
      return true;
    };
    const auto account = Defer([&] {
      session.certified_repair_ms += core_.Monitor().ElapsedMs() - started_time;
      session.certified_repair_nodes += core_.Monitor().NodeCount() - started_nodes;
    });
    PvProofCertificateReadDiagnostics diagnostics;
    diagnostics.certified_reuse = [this](const Node& node, MateLen remaining) {
      return core_.PvTt().CertifiedRepair().FindActualRoot(WitnessContext(node), remaining);
    };
    const auto unknown = [](const Node&) -> std::optional<Move> { return std::nullopt; };
    PvProofCertificateReadStatus status;
    const auto certificate_capacity =
        PvWorkBudget::NormalEnabled() ? PvWorkBudget::ProofCapacity(n.GetDepth(), session.certified_repair_proof_bytes,
                                                                    session.certified_repair_certificate_limit)
                                      : session.certified_repair_certificate_limit;
    std::uint64_t fresh_h_nodes = 0;
    PvWorkBudget::FreshHScope fresh_reservation{certificate_capacity, fresh_h_nodes};
    PvCompletedOwnerStatus owner_status;
    std::shared_ptr<const PvCompletedOwnerReceipt> owner;
    if (PvWorkBudget::NormalEnabled() &&
        std::any_of(core_.PvTt().CertifiedRepair().rule_proofs.begin(),
                    core_.PvTt().CertifiedRepair().rule_proofs.end(),
                    [](const auto& owned) { return static_cast<bool>(owned.completed_owner); })) {
      owner = ComposeCompletedOwnerOneStep(
          n, core_.PvTt().CertifiedRepair().receipt_session,
          owned_child_proposal ? parent_len : std::min(node_max_len - 1, old_complete->len - 1), unknown,
          [&](Node& child, MateLen cap) { return core_.PvTt().CertifiedRepair().FindCompletedOwner(child, cap); },
          consume, owner_status, certificate_capacity, kPvProofReadDepthLimit, candidate.move);
    }
    if (owner_status.completed_h) {
      core_.PvTt().CertifiedRepair().Retain(*owner_status.completed_h);
    }
    std::optional<PvProofCertificate> certified;
    if (owner) {
      certified = owner->Actual();
      status.reason = "certified";
      diagnostics.reused_logical_nodes = owner_status.reused_logical_nodes;
      core_.PvTt().CertifiedRepair().RetainCompletedOwner(n, owner, consume);
    } else if (!PvWorkBudget::ReadScope::Stopped() && consume()) {
      diagnostics.fresh_node_limit = PvWorkBudget::FreshHScope::Remaining();
      certified = ReadBoundedPvProofCertificate(
          n, owned_child_proposal ? parent_len : std::min(node_max_len - 1, old_complete->len - 1), unknown, consume,
          candidate.move, &status, &diagnostics, certificate_capacity);
    }
    diagnostics.fresh_certificate_nodes = fresh_h_nodes;  // composer/fallbackの失敗分も共有予約に残る。
    // このreaderはHだけを作る。所有済みの子graphは再予約せず、新規節点だけを加算する。
    // reuseの全祖先照合・consume・論理node上限はreader側でそのまま課金する。
    if (PvWorkBudget::NormalEnabled()) {
      session.certified_repair_proof_bytes += diagnostics.fresh_certificate_nodes * PvWorkBudget::kBytesPerActualNode;
    }
    // 子の所有graphを再利用した親readerが完了した場合だけ、同じ完成statusで引き継ぐ。
    // reader途中のstopを回避しない。後続consumeで完成済み親Hを失わない。
    const bool parent_h_retained = certified && diagnostics.reused_logical_nodes &&
                                   HasCompletedPvProofRootContract(n, *certified, parent_len, candidate.move,
                                                                   session.certified_repair_certificate_limit) &&
                                   core_.PvTt().CertifiedRepair().CommitCompletedH(
                                       n, certified, status, parent_len, session.certified_repair_certificate_limit);
    if (core_.Reporter()) {
      // core_.ShouldStop() は呼出し回数でPV停止判定の間引き位相を進めるため、削除した診断出力の呼出しを残す。
      static_cast<void>(core_.ShouldStop());
    }
    if (parent_h_retained && !core_.ShouldStop()) {
      LookupEntry actual;
      static_cast<NodeValue&>(actual) = certified->resolution.update;
      actual.resolved = true;
      candidate.shorten_selection_changed = true;
      note_shortened();
      return MateShortening{actual, MateShorteningKind::kActualProgress};
    }
  }
  if (IsLocalSliceStopped(session)) {
    if (n.GetDepth() == session.shorten_root_depth) {
      NoteStoppedRootProposal(session, parent_len);
    }
    return std::nullopt;
  }
  {
    // 調べ残した親の保存で、外した保護をTTへ戻さない。
    const auto unprotected_scope =
        UnprotectShortenStore(core_.PvTt().ShortenStore().unprotected, candidate.alternatives_incomplete);
    core_.PvTt().StoreResolveMateEntry(n, parent_len, candidate.move, parent_result, parent_lookup);
  }
  note_shortened();
  // 子Rの承認を親Rへ昇格しない。H進捗だけは再比較の契機として伝える。
  return MateShortening{parent_lookup, candidate.bound_kind == MateShorteningKind::kActualProgress
                                           ? MateShorteningKind::kActualProgress
                                           : MateShorteningKind::kOrdinaryBound};
}

std::optional<MateShortening> ShortenStage::StoreShortenAndTerminal(Node& n,
                                                                    bool proof_by_invalid_drop,
                                                                    const PvWitnessNode* expected_witness,
                                                                    bool* selection_changed) {
  const LookupEntry entry = MakeTerminalEntry(n, proof_by_invalid_drop);
  core_.PvTt().StoreNodeValue(n, MOVE_NONE, entry, /*pv_chain_complete=*/true);
  if (selection_changed != nullptr) {
    *selection_changed = expected_witness != nullptr;
  }
  return MateShortening{entry};
}

bool ShortenStage::SearchInferredDrops(Node& n,
                                       std::vector<ResolveCandidate>& candidates,
                                       PvConstructionSession& session) {
  std::uint32_t stall_count = 0;
  while (!IsShortenStoppedOrMemoryLimitHit(session)) {
    if (candidates.empty()) {
      break;
    }
    const auto skips = interposition_.FindInferredDropSkips(n, candidates, session);
    if (IsShortenStopped(session)) {
      return false;
    }
    const auto selected = std::find_if(candidates.begin(), candidates.end(), [&](const auto& item) {
      return std::find(skips.begin(), skips.end(), item.move) == skips.end();
    });
    if (selected == candidates.end()) {
      break;
    }
    ResolveCandidate& candidate = *selected;

    if (candidate.lookup.pn == 0 || candidate.lookup.dn == 0) {
      break;
    }
    const Move move = candidate.move;
    const auto before = candidate.lookup;
    const SearchThresholds thresholds{kInfiniteThreshold, kInfiniteThreshold};
    {
      const auto move_scope = n.DoMoveScoped(move);
      candidate.lookup = core_.ProbeOr(n, MateLen::MaxLen(), thresholds, session, /*resolved_from_protection=*/false);
    }
    const bool unchanged =
        candidate.lookup.pn == before.pn && candidate.lookup.dn == before.dn && candidate.lookup.len == before.len;
    stall_count = unchanged ? stall_count + 1 : 0;

    SortResolveCandidates(candidates, PreferResolveMateAndCandidate);
    if (stall_count >= kProbeStallLimit) {
      // TT 満杯で結果を保存できず進まない。短縮をあきらめ、停止時と同じく呼び出し元へ失敗を返す。
      return false;
    }
  }
  return true;
}

bool ShortenStage::ShortenCandidate(Node& n,
                                    PvConstructionSession& session,
                                    ResolveCandidate& candidate,
                                    MateLen& child_max_len,
                                    PnDn probe_thpn_max,
                                    const PvWitnessNode* expected_witness,
                                    bool selected_defense_shortened,
                                    int ancestor_limit_end_ply) {
  const auto before = candidate.lookup;
  bool child_stopped_by_ancestor_limit = false;
  bool recursive_update = false;
  const MateLen candidate_len = candidate.lookup.len;
  child_max_len = std::min(child_max_len, candidate_len);
  const Move move = candidate.move;
  {
    const auto move_scope = n.DoMoveScoped(move);
    const PvWitnessNode* expected_child =
        expected_witness != nullptr && expected_witness->GetMove() == move ? expected_witness->Next().get() : nullptr;
    bool child_selection_changed = true;
    const bool local_slice = session.shorten_budget_active && candidate.shorten_restored && !session.shorten_slice;
    const bool pending_slice = session.shorten_budget_active && PvWorkBudget::Active() && !session.shorten_slice &&
                               !session.shorten_pending_slice && !candidate.shorten_restored && expected_witness &&
                               candidate.move != expected_witness->GetMove() && selected_defense_shortened &&
                               candidate.invalid_interposition && candidate.lookup.pn == 0 &&
                               candidate.lookup.len > child_max_len;
    const std::uint64_t candidate_nodes = PvWorkBudget::Get(PvLimit::kRetryCandidateNodes);
    // 根の構築の前の構築だけ上限を広げる。中断した結果は捨てるため、狭い上限では深い AND 局面の
    // 短い詰みが読み切れず長い PV が残る。
    const std::uint64_t and_node_limit =
        session.root_construction ? candidate_nodes : std::max(candidate_nodes, kPvStageLimit);
    const PvConstructionSession::ScopedShortenSlice slice_scope{
        session,
        local_slice
            ? std::optional{PvWorkBudget::Share::Window(core_.Monitor().NodeCount(), session.stats.shorten_search_calls,
                                                        and_node_limit, kPvProbeLimit)}
            : std::nullopt,
        local_slice || pending_slice,
        pending_slice
            ? std::optional{PvWorkBudget::Share::Window(core_.Monitor().NodeCount(), session.stats.shorten_search_calls,
                                                        candidate_nodes, kPvProbeLimit)}
            : std::nullopt};
    const OffPvInterpositionProbeWindow probe_window{n, session, expected_witness, expected_child};
    session.shorten.shorten_ancestor_limit_end_ply = ancestor_limit_end_ply;
    const auto entry = ShortenMateOr(n, child_max_len, candidate_len, probe_thpn_max, session, expected_child,
                                     &child_selection_changed);
    child_stopped_by_ancestor_limit = std::exchange(session.shorten.shorten_stopped_by_ancestor_limit, false);
    // TTだけで完了した再帰も、返却直前の局所期限を検査する。
    if (local_slice || pending_slice) {
      session.ShouldStop();
    }
    // 部分結果から復帰防御を消さない。旧完成上界を残してこの枝だけ `resolved` にする。
    if (entry && !session.stops.Has(PvStopReason::kShortenSlice)) {
      recursive_update = true;
      candidate.lookup = entry->entry;
      candidate.bound_kind = entry->kind;
      candidate.shorten_selection_changed = candidate.shorten_selection_changed || child_selection_changed;
    }
  }
  if (recursive_update) {
    candidate.lookup.resolved = !child_stopped_by_ancestor_limit;
    candidate.shorten_stopped_by_ancestor_limit = child_stopped_by_ancestor_limit;
  } else {
    // 再帰が中断・予算切れで終わった候補は調べ残しとして記録し、`resolved` は立てない。
    candidate.alternatives_incomplete = true;
    session.alternatives_incomplete = true;
  }
  return recursive_update && candidate.lookup.len < before.len;
}

std::optional<MateShortening> ShortenStage::StoreShortenAndParent(Node& n,
                                                                  std::vector<ResolveCandidate>& candidates,
                                                                  bool proof_by_invalid_drop,
                                                                  bool* selection_changed) {
  SortResolveCandidates(candidates, PreferResolveMateAndCandidate);
  if (candidates.front().lookup.pn != 0) {
    return std::nullopt;
  }
  const ResolveCandidate* const selected_candidate = &candidates.front();

  const MateLen selected_len = selected_candidate->lookup.len + 1;
  const auto proof_hand = MakeAndProofHand(n, candidates, proof_by_invalid_drop);
  if (!proof_hand) {
    return std::nullopt;
  }
  const NodeValue parent_value =
      MakeAndNodeValue(n, selected_candidate->lookup, *proof_hand, selected_len, proof_by_invalid_drop);
  const tt::SearchResult parent_result = MakeSearchResult(parent_value, selected_candidate->move);
  const LookupEntry parent_lookup{parent_value, selected_candidate->lookup.resolved};
  {
    const bool incomplete = std::any_of(candidates.begin(), candidates.end(),
                                        [](const auto& child) { return child.alternatives_incomplete; });
    const auto unprotected_scope = UnprotectShortenStore(core_.PvTt().ShortenStore().unprotected, incomplete);
    core_.PvTt().StoreResolveMateEntry(n, selected_len, selected_candidate->move, parent_result, parent_lookup);
  }
  if (selection_changed != nullptr) {
    *selection_changed = selected_candidate->shorten_selection_changed;
  }
  const bool actual_progress = std::any_of(candidates.begin(), candidates.end(), [](const auto& child) {
    return child.bound_kind == MateShorteningKind::kActualProgress;
  });
  return MateShortening{parent_lookup,
                        actual_progress ? MateShorteningKind::kActualProgress : MateShorteningKind::kOrdinaryBound};
}

// 通常の短縮へ渡す先頭の応手が選択上の最長で、次点と同長か僅差のとき、次点より短く詰むかを専用の枠で確かめる。
// 目標は次点の手数-kNarrowDefenseGoalMarginとし、次点より明確に短い詰みだけを残す。
// 確認は通常の短縮と同じ無駄合の扱いで子を読み直す。専用sliceの消費は外側のsliceと全体call上限へ数えない。
// 目標に届いた確認だけを残し、届かなかった確認は書込みと消費を戻して通常の短縮へ影響させない。
// 届かなかった確認は、上限で打ち切った確認も含めて、同じ局面・目標・上限以下では繰り返さない。
// 確認した応手は呼出し元がそのまま通常の短縮へ渡すので、通常の短縮の作業順は変わらない。
bool ShortenStage::VerifyNarrowLongestDefense(Node& n,
                                              std::vector<ResolveCandidate>& candidates,
                                              PnDn probe_thpn_max,
                                              PvConstructionSession& session) {
  // 書込みの戻しは入れ子にできないので、大きく長い旧証明の再帰の中では確かめない。
  if (!session.root_work_owner || session.shorten.narrow_defense_verify_active || core_.Tt().WriteUndoActive() ||
      candidates.size() < 2) {
    return false;
  }
  const std::uint64_t session_node_limit = PvWorkBudget::Get(PvLimit::kNarrowDefenseSessionNodes);
  if (session.shorten.spent_narrow_defense_nodes >= session_node_limit) {
    return false;
  }
  ResolveCandidate& longest = candidates.front();
  // 呼出し元の作業順を変えないよう、並べ替えずに先頭以外から選択順の次点を探す。
  std::size_t next = 1;
  for (std::size_t i = 2; i < candidates.size(); ++i) {
    if (PreferResolveMateAndCandidate(candidates[i], candidates[next])) {
      next = i;
    }
  }
  const ResolveCandidate& second = candidates[next];
  if (PreferResolveMateAndCandidate(second, longest) || longest.lookup.pn != 0 || second.lookup.pn != 0 ||
      longest.lookup.repetition_start < kMaxDepthFromRoot) {
    return false;
  }
  const int longest_len = longest.lookup.len.Len();
  const int second_len = second.lookup.len.Len();
  // 玉方の最長は確定した手数で選ぶ。上界どうしの比較で最長に見えた応手が、実際は次点より短く詰むことがあるので、
  // 駒余りに関わらず確かめる。
  if (longest_len - second_len > kNarrowDefenseLengthGap || second_len < kNarrowDefenseMinLen) {
    return false;
  }
  const MateLen max_len{static_cast<std::uint16_t>(second_len - kNarrowDefenseGoalMargin)};
  const Move move = longest.move;
  std::optional<MateShortening> entry;
  std::uint64_t spent_nodes = 0;
  bool narrow_stopped = false;
  bool found = false;
  const Key board_key = n.BoardKeyAfter(move);
  const Key path_key = n.PathKeyAfter(move);
  const int narrow_max_len = second_len - kNarrowDefenseGoalMargin;
  const std::uint64_t node_limit = std::min(PvWorkBudget::Get(PvLimit::kNarrowDefenseNodes),
                                            session_node_limit - session.shorten.spent_narrow_defense_nodes);
  // 同じ局面・目標で、同じ上限以下の確認がすでに届かなかったなら、打ち切りまでの範囲を読み直すだけなので省く。
  if (session.shorten.narrow_defense_failures.Covers(board_key, path_key, narrow_max_len, node_limit)) {
    return false;
  }
  {
    // 確認は専用sessionで読み、外側sessionのcache・統計・枠を変えない。
    // 失敗時はTT・千日手table・隠れ短詰み・停止判定の計数・根の手の情報・node数を確認前へ戻す。
    // 子へ進める1手もnode数へ数えるので、その前から数える。
    const auto started_nodes = core_.Monitor().NodeCount();
    const auto move_scope = n.DoMoveScoped(move);
    const auto previous_hidden_short_proofs = core_.PvTt().ShortenStore().hidden;
    // 確認中の探索は根の手のdepth・PVも更新するので、失敗時に戻す。
    const auto previous_core_state = core_.SaveUndoState();
    auto verify_session = std::make_unique<PvConstructionSession>(core_);
    verify_session->limit_fixed_capture_reads = session.limit_fixed_capture_reads;
    verify_session->shorten.narrow_defense_verify_active = true;
    verify_session->probe_thpn_max = probe_thpn_max;
    verify_session->shorten_slice =
        PvWorkBudget::Share::Window(started_nodes, 0, node_limit, PvWorkBudget::Get(PvLimit::kNarrowDefenseCalls));
    core_.BeginTtWriteUndo();
    bool child_selection_changed = true;
    {
      const auto unprotected_scope = UnprotectShortenStore(core_.PvTt().ShortenStore().unprotected, true);
      entry = ShortenMateOr(n, max_len, longest.lookup.len, probe_thpn_max, *verify_session, nullptr,
                            &child_selection_changed);
    }
    narrow_stopped = verify_session->stops.Has(PvStopReason::kShortenSlice);
    verify_session.reset();
    bool stopped = core_.ShouldStop();
    found = entry && !narrow_stopped && !stopped && entry->entry.pn == 0 &&
            entry->entry.repetition_start >= kMaxDepthFromRoot && entry->entry.len <= max_len;
    // 短縮は既存の証明を辿るので、上界が水増しされた子の短い詰みを見つけられないことがある。
    // 尽くしても届かなかったときは、残りの枠で手数上限付きの詰み探索で読み直し、子の手数を確定させる。
    spent_nodes = core_.Monitor().NodeCount() - started_nodes;
    if (!found && !narrow_stopped && !stopped && spent_nodes < node_limit) {
      const auto fresh = core_.SearchWithinNodes(n, node_limit - spent_nodes, nullptr, max_len);
      stopped = core_.ShouldStop();
      if (!stopped && fresh && fresh->Pn() == 0) {
        const auto proven = core_.PvTt().LookupBestEntry(n, /*resolved_from_protection=*/false);
        found = proven && proven->pn == 0 && proven->repetition_start >= kMaxDepthFromRoot && proven->len <= max_len;
        if (found) {
          entry = MateShortening{*proven, MateShorteningKind::kOrdinaryBound};
        }
      }
      // 探索が上限で止まったなら、その上限を記録する。不詰の確定や停止でなければ尽くしていない。
      narrow_stopped = !found && !stopped && (!fresh || fresh->Dn() != 0);
    }
    spent_nodes = core_.Monitor().NodeCount() - started_nodes;
    session.shorten.spent_narrow_defense_nodes += spent_nodes;
    if (found) {
      core_.Tt().CommitWriteUndo();
      // 確認の消費を外側の枠から除く。node数は外側sliceの起点をずらす。
      if (session.shorten_slice) {
        session.shorten_slice->start_nodes += spent_nodes;
      }
      if (session.shorten_pending_slice) {
        session.shorten_pending_slice->start_nodes += spent_nodes;
      }
    } else {
      core_.Tt().RollbackWriteUndo();
      core_.PvTt().ShortenStore().hidden = previous_hidden_short_proofs;
      core_.RestoreUndoState(PvCoreUndoState{previous_core_state});
      // node数による予算・上限を確認前と同じに保つため、確認で数えたnodeを戻す。報告するnode数もその分減る。
      core_.Monitor().ThreadCounter(core_.ThreadId())->fetch_sub(spent_nodes, std::memory_order_relaxed);
      core_.Monitor().AddRolledBack(spent_nodes);
      // GC の確認の時期も戻す。戻さないと次の確認が戻した node 数だけ遅れ、その間は GC されずに表が埋まり、
      // 空きのない表の線形探索で1 node あたりの費用が表の容量に比例する。
      core_.Monitor().RewindNextHashfullCheck(spent_nodes);
      // 外部の停止は条件でないので記録しない。確認自身の上限で打ち切った確認は、そのときの上限を記録する。
      if (!stopped) {
        session.shorten.narrow_defense_failures.Record(
            board_key, path_key, narrow_max_len, narrow_stopped ? node_limit : NarrowDefenseFailureLog::kExhaustive);
      }
    }
  }
  if (!found) {
    return false;
  }
  // 確認は目標で止まるので、保護せずに通常の短縮へ残りの短縮を任せる。
  longest.lookup = entry->entry;
  longest.lookup.resolved = false;
  longest.bound_kind = entry->kind;
  return true;
}

// 仮想捕獲で無効合を決める打合のうち、同じ升の打合を除いた最長の有効応手以上の長さで残ったものについて、
// 王手駒で取り駒を返した局面を升ごとに一度だけ有限探索する。取り駒を返した局面は打った駒の種類に依らない。
// 同じ長さの打合も調べ、守られた同長の打合が後続候補の短縮を止めないようにする。
// on_pv が false か中断済みなら何もしない。詰みが一つでも見つかれば true。中断したら false
// を返し、呼出側が中断を確かめる。
bool ShortenStage::ProbeVirtualCaptureDrops(Node& n,
                                            const std::vector<ResolveCandidate>& candidates,
                                            bool on_pv,
                                            PvConstructionSession& session) {
  if (!on_pv || IsShortenStoppedOrMemoryLimitHit(session)) {
    return false;
  }
  std::array<bool, SQ_NB> virtual_probed{};
  bool found_any = false;
  for (const auto& candidate : candidates) {
    const Move move = candidate.move;
    if (candidate.lookup.pn != 0 || candidate.invalid_interposition || !is_drop(move) || virtual_probed[to_sq(move)] ||
        detail::ClassifyDropInvalidity(n, move) != detail::DropInvalidity::kVirtualCapture) {
      continue;
    }
    // 無効合になった打合は除去の比較から外れる。同じ升の打合を除いた有効応手の最長で目標を決める。
    // 調べる打合自身を含めると、除去できない長さの詰みでも無効合になり、短縮だけが打合を飛ばす。
    const Square dest = to_sq(move);
    MateLen valid_len = MateLen::Zero();
    MateLen dest_len = MateLen::Zero();
    for (const auto& other : candidates) {
      if (other.lookup.pn != 0 || other.invalid_interposition) {
        continue;
      }
      if (is_drop(other.move) && to_sq(other.move) == dest) {
        dest_len = std::max(dest_len, other.lookup.len + 1);
      } else {
        valid_len = std::max(valid_len, other.lookup.len + 1);
      }
    }
    virtual_probed[dest] = true;
    if (dest_len < valid_len) {
      continue;
    }
    // 除去は IsRedundantInterposition の上界 valid_len + slack で決まる。仮想捕獲の詰みはその2手前までに要る。
    const MateLen capture_free_max_len = valid_len + kRedundantInterpositionLengthSlack - 2;
    const std::uint64_t probe_key = static_cast<std::uint64_t>(n.Pos().key()) ^
                                    (static_cast<std::uint64_t>(to_sq(move)) * 0x9e3779b97f4a7c15ULL) ^
                                    (static_cast<std::uint64_t>(capture_free_max_len.Len()) * 0xc2b2ae3d27d4eb4fULL);
    if (!session.shorten.virtual_capture_probes.insert(probe_key).second) {
      continue;
    }
    const bool found =
        ReadReturnedMate<ReturnedMateRead::kVirtualCaptureFree>(interposition_, n, move, capture_free_max_len, session);
    if (IsShortenStoppedOrMemoryLimitHit(session)) {
      return false;
    }
    found_any = found_any || found;
  }
  return found_any;
}

// 最長の応手が次点より kWideDefenseMinGap 手以上長いとき、ANDを次点の手数+1以内で有限探索する。
// 既存の長い証明を辿る短縮では、別の短い詰みを持つ合駒などを縮められないことがある。
// ここでは既存の証明に頼らず、手数の上限を付けた通常の探索で読み直す。
// 根の手順構築だけで行う。詰めば all_candidates の全応手をTTから引き直す。
// 届かなかった確認は同じ局面・目標・上限以下で繰り返さない。
bool ShortenStage::ProbeWideLongestDefense(Node& n,
                                           const std::vector<ResolveCandidate>& candidates,
                                           std::vector<ResolveCandidate>& all_candidates,
                                           PvConstructionSession& session) {
  if (!session.root_construction || !session.root_work_owner || session.shorten.narrow_defense_verify_active ||
      candidates.size() < 2) {
    return false;
  }
  const std::uint64_t session_node_limit = PvWorkBudget::Get(PvLimit::kWideDefenseSessionNodes);
  if (session.shorten.spent_wide_defense_nodes >= session_node_limit) {
    return false;
  }
  // 呼出し元の作業順を変えないよう、並べ替えずに選択順の最長と次点を探す。
  std::size_t longest = 0;
  for (std::size_t i = 1; i < candidates.size(); ++i) {
    if (PreferResolveMateAndCandidate(candidates[i], candidates[longest])) {
      longest = i;
    }
  }
  std::size_t second = longest == 0 ? 1 : 0;
  for (std::size_t i = 0; i < candidates.size(); ++i) {
    if (i != longest && PreferResolveMateAndCandidate(candidates[i], candidates[second])) {
      second = i;
    }
  }
  const LookupEntry& longest_lookup = candidates[longest].lookup;
  const LookupEntry& second_lookup = candidates[second].lookup;
  if (longest_lookup.pn != 0 || second_lookup.pn != 0 || longest_lookup.repetition_start < kMaxDepthFromRoot ||
      second_lookup.repetition_start < kMaxDepthFromRoot ||
      longest_lookup.len.Len() < second_lookup.len.Len() + kWideDefenseMinGap) {
    return false;
  }
  const MateLen max_len = second_lookup.len + 1;
  const Key board_key = n.BoardKey();
  const Key path_key = n.GetPathKey();
  const std::uint64_t node_limit = std::min(PvWorkBudget::Get(PvLimit::kWideDefenseNodes),
                                            session_node_limit - session.shorten.spent_wide_defense_nodes);
  if (session.shorten.wide_defense_failures.Covers(board_key, path_key, max_len.Len(), node_limit)) {
    return false;
  }
  const auto started_nodes = core_.Monitor().NodeCount();
  const auto result = core_.SearchWithinNodes(n, node_limit, nullptr, max_len);
  const std::uint64_t spent_nodes = core_.Monitor().NodeCount() - started_nodes;
  session.shorten.spent_wide_defense_nodes += spent_nodes;
  // 確認の消費は外側の短縮sliceへ数えない。手順構築全体の作業枠には数える。
  if (session.shorten_slice) {
    session.shorten_slice->start_nodes += spent_nodes;
  }
  if (session.shorten_pending_slice) {
    session.shorten_pending_slice->start_nodes += spent_nodes;
  }
  const bool stopped = core_.ShouldStop();
  const bool found = result && !stopped && result->Pn() == 0 && result->GetProvenData().len <= max_len;
  if (!found && !stopped) {
    session.shorten.wide_defense_failures.Record(board_key, path_key, max_len.Len(), node_limit);
  }
  if (found) {
    for (auto& candidate : all_candidates) {
      if (const auto entry = core_.PvTt().LookupBestEntryAfter(n, candidate.move, /*resolved_from_protection=*/false)) {
        candidate.lookup = *entry;
      }
    }
  }
  return found;
}

bool ShortenStage::PreferShortenAndWork(const ResolveCandidate& lhs,
                                        const ResolveCandidate& rhs,
                                        const PvConstructionSession& session,
                                        const PvWitnessNode* expected_witness) const {
  if (core_.Monitor().ThreadCount() > 1 && session.post_adoption_extra_shorten.Armed() && expected_witness &&
      lhs.lookup.pn == 0 && rhs.lookup.pn == 0 && lhs.lookup.dn == rhs.lookup.dn &&
      CalcShortenWorkPriority(lhs) == CalcShortenWorkPriority(rhs) &&
      lhs.lookup.effective_unused == rhs.lookup.effective_unused && lhs.lookup.resolved == rhs.lookup.resolved) {
    const bool lhs_expected = lhs.move == expected_witness->GetMove();
    const bool rhs_expected = rhs.move == expected_witness->GetMove();
    if (lhs_expected != rhs_expected) {
      return lhs_expected;
    }
  }
  return PreferShortenAndWorkCandidate(lhs, rhs);
}

// 保護済みか未解決の先頭が PV の応手なら、修復で得た上界を親へ返す。返せたら selection_changed を立てる。
std::optional<MateShortening> ShortenStage::RepairExpectedAndFront(Node& n,
                                                                   const ResolveCandidate& candidate,
                                                                   MateLen max_len,
                                                                   PvConstructionSession& session,
                                                                   const PvWitnessNode* expected_witness,
                                                                   bool* selection_changed) {
  if (!expected_witness || candidate.move != expected_witness->GetMove()) {
    return std::nullopt;
  }
  // 完成Rも最短証明ではない。通常比較で得た短い子上界を補助取得で隠さない。
  MateLen repair_max_len = std::min(max_len, expected_witness->Update().len - 1);
  if (expected_witness->Update().effective_unused == 0 && candidate.lookup.pn == 0 &&
      candidate.lookup.repetition_start == kMaxDepthFromRoot) {
    repair_max_len = std::min(repair_max_len, candidate.lookup.len);  // 子上界+1より厳しい現ANDの取得目標。
  }
  const auto outcome = core_.TryCertifiedAndRepair(n, repair_max_len, session, expected_witness);
  auto repaired = core_.CertifiedBoundForParent(n, outcome, repair_max_len, session.certified_repair_certificate_limit);
  if (repaired && selection_changed) {
    *selection_changed = true;
  }
  return repaired;
}

// NOLINTNEXTLINE(readability-function-size)
std::optional<MateShortening> ShortenStage::ShortenMateAnd(Node& n,
                                                           MateLen max_len,
                                                           PnDn probe_thpn_max,
                                                           PvConstructionSession& session,
                                                           const PvWitnessNode* expected_witness,
                                                           bool* selection_changed) {
  const int ancestor_limit_end_ply = std::exchange(session.shorten.shorten_ancestor_limit_end_ply, 0);
  bool stopped_by_ancestor_limit = false;
  const auto publish_stopped_by_ancestor_limit =
      Defer([&] { session.shorten.shorten_stopped_by_ancestor_limit = stopped_by_ancestor_limit; });
  if (n.GetDepth() >= kMaxDepthFromRoot || max_len < MateLen::Zero() || IsShortenStopped(session) ||
      ((session.finalization_ready || session.witness_reconstruct_ready) && session.ShouldStop())) {
    return std::nullopt;
  }

  std::vector<ResolveCandidate>& candidates = ResolveCandidates(n, session.scratch);
  if (candidates.empty()) {
    return StoreShortenAndTerminal(n, /*proof_by_invalid_drop=*/false, expected_witness, selection_changed);
  }
  if (max_len <= MateLen::Zero()) {
    return std::nullopt;
  }
  for (auto& candidate : candidates) {
    candidate.shorten_selection_changed = expected_witness == nullptr || candidate.move != expected_witness->GetMove();
  }

  for (auto& candidate : candidates) {
    if (candidate.lookup.repetition_start < kMaxDepthFromRoot) {
      continue;
    }
    if (const auto entry = core_.PvTt().LookupBestEntryAfter(n, candidate.move, /*resolved_from_protection=*/false)) {
      candidate.lookup = *entry;
    }
  }
  SortResolveCandidates(candidates, PreferResolveMateAndCandidate);

  if (!SearchInferredDrops(n, candidates, session)) {
    return std::nullopt;
  }

  if (IsShortenStoppedOrMemoryLimitHit(session)) {
    return std::nullopt;
  }
  // 基準枝の短縮後も、一度除外した合駒を再分類できるように全応手を保持する。
  const auto retained = MakePvMemoryOwned<std::vector<ResolveCandidate>>(
      sizeof(std::vector<ResolveCandidate>) + 2 * candidates.size() * sizeof(ResolveCandidate) + 128, candidates);
  if (!retained) {
    return std::nullopt;
  }
  auto& all_candidates = *retained;
  // post_adoption_extra_shortenの同順位では完成手順に沿う枝を先に調べる。最終選択は実上界で再判定する。
  const auto prefer_work = [&](const ResolveCandidate& lhs, const ResolveCandidate& rhs) {
    return PreferShortenAndWork(lhs, rhs, session, expected_witness);
  };
  const auto restore_and_classify = [&] {
    RestoreRetainedResolveCandidates(candidates, all_candidates);
    const auto removal = interposition_.ClassifyAndResponses(n, candidates, session);
    SortResolveCandidates(candidates, prefer_work);
    return removal;
  };
  RedundantInterpositionRemovalResult redundant_interposition = restore_and_classify();
  // 仮想捕獲で判定する打合(玉の隣など)は、取って駒を返した局面の詰みがTTに無いと無効合にならない。
  // PV上のANDと、根の手順構築でPV上の節点から外れて間もないANDに限り、その局面を有限探索し、
  // 見つかれば応手を分類し直す。判定規則は変えない。
  // 取った駒で詰みが短くなる打合も有効合へ戻す。最長の有効応手が延びて、除けずに残った無効合を除ける。
  const bool probe_interpositions = IsInterpositionProbeNode(n, session, expected_witness);
  if (interposition_.ProbeInterpositionDrops(n, candidates, all_candidates, probe_interpositions, session)) {
    redundant_interposition = restore_and_classify();
  }
  if (IsShortenStoppedOrMemoryLimitHit(session)) {
    return std::nullopt;
  }
  bool proof_by_invalid_drop = redundant_interposition.invalid_drop_removed;
  if (candidates.empty()) {
    return StoreShortenAndTerminal(n, proof_by_invalid_drop, expected_witness, selection_changed);
  }

  // 選択済み合駒の比較依存を子孫の任意短縮より先に再検証する。同じattemptは台帳で一度だけ。
  if (const auto repaired = core_.RepairSelectedAndComparison(n, candidates.front(), max_len, session, expected_witness,
                                                              selection_changed)) {
    return repaired;
  }

  // 根の手順構築では、最長応手が次点より大きく長ければ手数上限付きの探索で読み直し、見つけた詰みで全応手を引き直す。
  if (ProbeWideLongestDefense(n, candidates, all_candidates, session)) {
    redundant_interposition = restore_and_classify();
    proof_by_invalid_drop = redundant_interposition.invalid_drop_removed;
    if (IsShortenStoppedOrMemoryLimitHit(session)) {
      return std::nullopt;
    }
    if (candidates.empty()) {
      return StoreShortenAndTerminal(n, proof_by_invalid_drop, expected_witness, selection_changed);
    }
  }

  MateLen child_max_len = max_len - 1;
  bool selected_defense_shortened = false;
  std::vector<Move> penalized_tried;
  Move rotated_interposition = MOVE_NONE;
  while (!IsShortenStoppedOrMemoryLimitHit(session)) {
    if (candidates.empty()) {
      break;
    }
    ResolveCandidate& candidate = candidates.front();

    if (AllRepliesEndWithinPly(n.GetDepth(), candidates, ancestor_limit_end_ply)) {
      stopped_by_ancestor_limit = true;
      break;
    }
    const int child_ancestor_limit_end_ply = FrontAncestorLimitEndPly(n.GetDepth(), candidates, ancestor_limit_end_ply);

    // 僅差の最長応手の確認では、全応手が目標に収まれば足りる。これより短くする作業はしない。
    if (session.shorten.narrow_defense_verify_active && candidate.lookup.pn == 0 && candidate.lookup.len < max_len) {
      break;
    }
    // 基準の短縮後、推論で先に省いた応手が比較上残る場合は改めて調べる。
    if (candidate.shorten_restored && !candidate.lookup.resolved && candidate.lookup.pn != 0 &&
        candidate.lookup.dn != 0) {
      const auto before = candidate.lookup;
      {
        const auto move_scope = n.DoMoveScoped(candidate.move);
        const SearchThresholds thresholds{kInfiniteThreshold, kInfiniteThreshold};
        candidate.lookup = core_.ProbeOr(n, MateLen::MaxLen(), thresholds, session, /*resolved_from_protection=*/false);
      }
      if (IsShortenStoppedOrMemoryLimitHit(session)) {
        return std::nullopt;
      }
      if (candidate.lookup.pn == before.pn && candidate.lookup.dn == before.dn && candidate.lookup.len == before.len) {
        return std::nullopt;
      }
      redundant_interposition = restore_and_classify();
      proof_by_invalid_drop = redundant_interposition.invalid_drop_removed;
      continue;
    }
    if (candidate.lookup.resolved || candidate.alternatives_incomplete || candidate.lookup.pn != 0) {
      if (auto repaired = RepairExpectedAndFront(n, candidate, max_len, session, expected_witness, selection_changed)) {
        return repaired;
      }
      // 作業順の減点で後ろに回った無効合が、保護済みの先頭より長いまま残ることがある。
      // 除去されずに残った合駒は AND の手数を決めるので、先頭が縮まらないならその合駒を縮める。
      // 仮想捕獲を調べる PV 上の AND だけで行い、PV 外の短縮の予算を使わない。ただしメモ定義の反復では、合駒の
      // 分類 probe の範囲にある PV 外の AND でも行う。PV 上の枝が縮むと、同じ形の兄弟の枝が最長の応手になり、
      // その枝でも同じ合駒が手数を決める(short1000 rank 267)。
      const bool longer_interposition_work =
          expected_witness != nullptr ||
          (session.memo_exact_probe_active && IsInterpositionProbeNode(n, session, expected_witness));
      if (longer_interposition_work && candidate.lookup.resolved && candidate.lookup.pn == 0) {
        const auto longer = std::find_if(candidates.begin() + 1, candidates.end(), [&](const auto& other) {
          return other.invalid_interposition && other.lookup.pn == 0 && !other.lookup.resolved &&
                 other.lookup.repetition_start == kMaxDepthFromRoot && candidate.lookup.len < other.lookup.len &&
                 std::find(penalized_tried.begin(), penalized_tried.end(), other.move) == penalized_tried.end();
        });
        if (longer != candidates.end()) {
          penalized_tried.push_back(longer->move);
          rotated_interposition = longer->move;
          std::rotate(candidates.begin(), longer, longer + 1);
          continue;
        }
      }
      break;
    }

    // 僅差の最長応手は、通常の短縮の前に次点より短く詰むかを確かめ、確かめた応手をそのまま通常の短縮へ渡す。
    const bool verified = VerifyNarrowLongestDefense(n, candidates, probe_thpn_max, session);
    if (verified && IsShortenStoppedOrMemoryLimitHit(session)) {
      return std::nullopt;
    }
    const Move move = candidate.move;
    // 後ろから回した合駒を、先頭の手数まで狭めた目標で縮めると、OR の子の目標が大きく長い旧証明の再帰の下限
    // (kShortenFarLongerProofMinTarget) を下回り、短い詰みに届かないまま `resolved` になることがある。
    // この合駒は自身の手数までを目標にし、残りの応手の目標は狭めない。
    MateLen rotated_interposition_max_len = max_len - 1;
    MateLen& candidate_max_len =
        move == std::exchange(rotated_interposition, MOVE_NONE) ? rotated_interposition_max_len : child_max_len;
    const bool shortened = ShortenCandidate(n, session, candidate, candidate_max_len, probe_thpn_max, expected_witness,
                                            selected_defense_shortened, child_ancestor_limit_end_ply);
    ReinsertFrontResolveCandidate(candidates, prefer_work);
    // 手数が縮まらなければ除外基準は厳しくならない。不要な全候補再検索で通常枠を使い切らない。
    if (verified || shortened) {
      selected_defense_shortened =
          selected_defense_shortened || (expected_witness && move == expected_witness->GetMove());
      redundant_interposition = restore_and_classify();
      proof_by_invalid_drop = redundant_interposition.invalid_drop_removed;
      if (IsShortenStoppedOrMemoryLimitHit(session)) {
        return std::nullopt;
      }
    }
  }

  if (IsShortenStoppedOrMemoryLimitHit(session)) {
    return std::nullopt;
  }
  // 共通分類の根拠が前回省略されていても、全応手を戻して最終判定を更新する。
  redundant_interposition = restore_and_classify();
  proof_by_invalid_drop = redundant_interposition.invalid_drop_removed;
  if (IsShortenStoppedOrMemoryLimitHit(session)) {
    return std::nullopt;
  }
  // 無駄合判定の捕獲後上界は、合駒の詰み手順が別の手で取ると更新されない。
  // 根の手順構築で分類probeを行うANDに限り、最長の有効応手より長く残った合駒を長い順に、除外に要る長さで
  // 捕獲後の局面を有限探索する。捕獲後の上界が無い打合は、王手で取る手を全て調べる。
  // 長い合駒を除けなければANDの手数は変わらないので、そこで止める。判定規則は変えない。
  if (session.root_construction && probe_interpositions) {
    auto [valid_len, retained] = CollectRetainedInterpositions(candidates);
    std::stable_sort(retained.begin(), retained.end(), [&](std::size_t lhs, std::size_t rhs) {
      return candidates[rhs].lookup.len < candidates[lhs].lookup.len;
    });
    const MateLen capture_free_max_len = valid_len + kRedundantInterpositionLengthSlack - 2;
    bool tightened = false;
    for (const std::size_t i : retained) {
      const auto& candidate = candidates[i];
      if (candidate.lookup.len + 1 <= valid_len) {
        break;
      }
      if (IsRedundantInterposition(candidate, valid_len)) {
        continue;
      }
      const bool found =
          is_drop(candidate.move)
              ? ReadReturnedMate<ReturnedMateRead::kAnyCaptureFree>(
                    interposition_, n, candidate.move,
                    candidate.fixed_capture ? std::optional{candidate.fixed_capture->capture} : std::nullopt,
                    capture_free_max_len, session)
              : ReadReturnedMate<ReturnedMateRead::kCaptureFree>(
                    interposition_, n, candidate.move, candidate.fixed_capture->capture, capture_free_max_len, session);
      if (IsShortenStoppedOrMemoryLimitHit(session)) {
        tightened = false;
        break;
      }
      if (!found) {
        break;
      }
      tightened = true;
    }
    if (tightened) {
      redundant_interposition = restore_and_classify();
      proof_by_invalid_drop = redundant_interposition.invalid_drop_removed;
    }
  }
  if (IsShortenStoppedOrMemoryLimitHit(session)) {
    return std::nullopt;
  }
  if (candidates.empty()) {
    return StoreShortenAndTerminal(n, proof_by_invalid_drop, expected_witness, selection_changed);
  }
  stopped_by_ancestor_limit = stopped_by_ancestor_limit || LongestIsStoppedByAncestorLimit(candidates);
  // 最短まで縮めていない値は保護せず、後で同じ局面を通るときに縮め直せるようにする。
  const auto unprotected_scope =
      UnprotectShortenStore(core_.PvTt().ShortenStore().unprotected, stopped_by_ancestor_limit);
  return StoreShortenAndParent(n, candidates, proof_by_invalid_drop, selection_changed);
}

}  // namespace komori::search
