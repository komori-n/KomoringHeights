#include <algorithm>
#include <atomic>
#include <cstdint>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "komori/search/construct/interposition/interposition_stage.hpp"
#include "komori/search/construct/port/pv_construction_session.hpp"
#include "komori/search/construct/port/retsq_oracle.hpp"
#include "komori/search/pv/budget/work_budget.hpp"
#include "komori/search/pv/memo_exact_solver.hpp"
#include "komori/search/pv/resolve/resolve_mate_candidates.hpp"
#include "komori/search/pv/resolve/resolve_mate_lookup.hpp"
#include "komori/search/pv/rule/redundant_interposition.hpp"

namespace komori::search {

RedundantInterpositionRemovalResult InterpositionStage::ClassifyAndResponses(Node& n,
                                                                             std::vector<ResolveCandidate>& candidates,
                                                                             PvConstructionSession& session) {
  // 有効応手の上界を縮めたら、印と順序を1回だけ付け直す。
  for (int pass = 0; pass < 2; ++pass) {
    MarkInvalidInterpositions(n, candidates, session);
    SortResolveCandidates(candidates, PreferResolveMateAndCandidate);
    // 有効応手を縮める目標は除く打合の捕獲後の上界で決まるので、先に打合の上界を縮める。
    TightenKeptDropsByRetSq(n, candidates, session);
    if (pass == 1 || !TightenValidRepliesForRedundancy(n, candidates, session)) {
      break;
    }
  }
  const auto removal = RemoveRedundantInterpositions(candidates, &session.stats);
  PreferRetSqExactTiedReply(n, candidates, session);
  return removal;
}

void InterpositionStage::PreferRetSqExactTiedReply(Node& n,
                                                   std::vector<ResolveCandidate>& candidates,
                                                   PvConstructionSession& session) {
  if (n.GetNodeType() != NodeType::kAndNode || n.GetDepth() + 1 >= kMaxDepthFromRoot || candidates.size() < 2) {
    return;
  }
  const LookupEntry& front = candidates.front().lookup;
  if (front.pn != 0 || front.len == MateLen::Zero() || candidates[1].lookup.pn != 0 ||
      candidates[1].lookup.len != front.len) {
    return;
  }
  const MateLen len = front.len;
  // 1手詰めより短い応手は無く、先頭のままでよい。
  if (len.Len() < 3) {
    return;
  }
  // 初回の構築は小さい上限で読み、読み切れなければ順を変えない。改善段は上限まで読む。長い手順では初回のこの読みが
  // pv_nodes を削り、改善段の短縮が枠内に終わらない(microcosmos#0 の 175 手目の N*3d)。
  const std::uint64_t read_limit = session.initial_resolve ? kPvSmallProbeLimit : kPvProbeLimit;
  for (auto it = candidates.begin(); it != candidates.end() && it->lookup.pn == 0 && it->lookup.len == len; ++it) {
    if (it->lookup.repetition_start != kMaxDepthFromRoot) {
      return;
    }
    // 詰みの手数は len と偶奇が同じなので、len - 2 手以内に詰まなければ、手数どおりか TT の手数より長い。どちらも
    // 先にしてよい。上限を len にすると、読みの最も重い最後の深さまで読む。
    const auto shorter = RetSqShortest(n, {it->move}, len - 2, session, read_limit);
    if (!shorter) {
      return;
    }
    if (*shorter < 0) {
      std::rotate(candidates.begin(), it, std::next(it));
      return;
    }
  }
}

std::optional<int> InterpositionStage::RetSqShortest(Node& n,
                                                     std::initializer_list<Move> moves,
                                                     MateLen max_len,
                                                     PvConstructionSession& session,
                                                     std::uint64_t read_limit) {
  const auto read = [&](const auto& self, const Move* move) -> std::optional<int> {
    if (move != moves.end()) {
      const auto scope = n.DoMoveScoped(*move);
      return self(self, move + 1);
    }
    const int cap = static_cast<int>(max_len.Len());
    const auto key = static_cast<std::uint64_t>(n.Pos().key());
    memo_exact::ShortestMemo& memo = session.retsq_shortest[key];
    if (const auto known = memo.Answer(cap)) {
      return *known == memo_exact::ShortestMemo::kUndecided ? std::nullopt : std::optional<int>{*known};
    }
    // 読み切った手数は読みの上限によらないので memo を共有する。尽きた段は上限ごとに違うので、小さい上限では別に
    // 覚え、上限まで読む問いに残さない。
    memo_exact::ShortestMemo& undecided_memo =
        read_limit == kPvProbeLimit ? memo : session.retsq_shortest[key ^ (read_limit * 0x9e3779b97f4a7c15ULL)];
    if (const auto known = undecided_memo.Answer(cap); known == memo_exact::ShortestMemo::kUndecided) {
      return std::nullopt;
    }
    if (session.memo_exact_reads >= PvWorkBudget::Default(PvLimit::kFallbackShortenNodes)) {
      return std::nullopt;
    }
    // 時間で打ち切ると結果が実行ごとに変わるので、読み数だけで打ち切る。
    RetSqOracle oracle{core_, read_limit, {&session.memo_exact_reads, /*roll_back_nodes=*/true}};
    const auto answer = oracle.Shortest(n, cap);
    const int len = answer.len;
    if (len == -2) {
      undecided_memo.RecordUndecided(oracle.Solver().ShortestFloor());
      return std::nullopt;
    }
    // 返却局面の打切りは読んだ最後の手数までに起きたので、それ以上の上限でも読み切れない。
    if (answer.cut_off) {
      memo.RecordUndecided(len >= 0 ? len : cap);
      return std::nullopt;
    }
    if (len >= 0) {
      memo.RecordShortest(len);
    } else {
      memo.RecordNoMate(cap);
    }
    return len;
  };
  return read(read, moves.begin());
}

void InterpositionStage::TightenKeptDropsByRetSq(Node& n,
                                                 std::vector<ResolveCandidate>& candidates,
                                                 PvConstructionSession& session) {
  if (n.GetNodeType() != NodeType::kAndNode || n.GetDepth() + 2 >= kMaxDepthFromRoot) {
    return;
  }
  const auto is_capped_drop = [](const ResolveCandidate& candidate) {
    return candidate.invalid_interposition && candidate.fixed_capture && is_drop(candidate.move);
  };
  // 下の組の走査は最長の組に打合が無ければ何も縮めないので、そのときは基準の読みも省く。読みは1回で上限の
  // kPvProbeLimit まで使うことがあり、長い手順の構築で後の短縮の枠を削る(microcosmos#0 の 175 手目の N*3d)。
  std::optional<MateLen> longest_len;
  for (const ResolveCandidate& candidate : candidates) {
    if (candidate.lookup.pn == 0) {
      longest_len = std::max(longest_len.value_or(MateLen::Zero()), candidate.lookup.len);
    }
  }
  if (std::none_of(candidates.begin(), candidates.end(), [&](const ResolveCandidate& candidate) {
        return candidate.lookup.pn == 0 && candidate.lookup.len == longest_len && is_capped_drop(candidate);
      })) {
    return;
  }
  // 基準は打合でない有効応手の後の返却則の値(下界)で取る。valid_len は上界なので、返却則の読みと比べると取らせても
  // 延びる打合まで除く。TT の手数以内に詰まなければ、それより長い。有効合へ戻した打合は、返却則では升ごとに決まるので
  // 基準に入れない。
  int retsq_valid_len = 0;
  for (const ResolveCandidate& candidate : candidates) {
    if (candidate.lookup.pn != 0 || candidate.invalid_interposition || is_drop(candidate.move) ||
        candidate.lookup.repetition_start != kMaxDepthFromRoot) {
      continue;
    }
    const auto len = RetSqShortest(n, {candidate.move}, candidate.lookup.len, session);
    if (len) {
      retsq_valid_len =
          std::max(retsq_valid_len, 1 + (*len >= 0 ? *len : static_cast<int>(candidate.lookup.len.Len()) + 2));
    }
  }
  // 捕獲後がこの手数以内に詰む打合は、返却則の値でも IsRedundantInterposition の条件を満たす。
  const int capture_max_len = retsq_valid_len + kRedundantInterpositionLengthSlack - 2;
  if (retsq_valid_len == 0 || capture_max_len < 0) {
    return;
  }
  // AND の値と選ぶ応手は最長の組で決まる。組の応手がすべて縮めた打合のときだけ、次に長い組を調べる。縮められない組も
  // A だけで除かれるなら調べる。A を支える隣の無駄合を TT の手数で数えたまま終えると、値を決める空中の合を除く
  // (v6 unsound 2112 の 6e6g の後、L 8 の S*4g を 14 と数えて L 16 の 5g の合を除く)。
  std::optional<MateLen> group_len;
  bool kept = false;
  while (true) {
    std::optional<MateLen> longest;
    for (const ResolveCandidate& candidate : candidates) {
      if (candidate.lookup.pn == 0 && (!group_len || candidate.lookup.len < *group_len)) {
        longest = std::max(longest.value_or(MateLen::Zero()), candidate.lookup.len);
      }
    }
    if (!longest) {
      return;
    }
    group_len = longest;
    for (ResolveCandidate& candidate : candidates) {
      if (candidate.lookup.pn != 0 || candidate.lookup.len != *group_len) {
        continue;
      }
      if (!is_capped_drop(candidate)) {
        kept = true;
        continue;
      }
      if (!RetSqDropTightenable(n, candidate, candidates, retsq_valid_len, session)) {
        kept = true;
        continue;
      }
      const auto len = RetSqShortest(n, {candidate.move, candidate.fixed_capture->capture},
                                     MateLen{static_cast<std::uint32_t>(capture_max_len)}, session);
      if (!len || *len < 0) {
        kept = true;
        continue;
      }
      auto& upper = candidate.fixed_capture->branch_upper;
      upper = std::min(upper, MateLen{static_cast<std::uint32_t>(*len + 2)});
    }
    if (kept && !LongRepliesRemovedOnlyByAdjacentDrops(candidates, *group_len)) {
      return;
    }
  }
}

bool InterpositionStage::RetSqDropTightenable(Node& n,
                                              ResolveCandidate& drop,
                                              const std::vector<ResolveCandidate>& candidates,
                                              int valid_len,
                                              PvConstructionSession& session) {
  // 除いて AND の値が変わらないのは、L <= M か r(s) <= M の打合と、同じ升で取って駒を持ったまま M 手以内に詰む空中の
  // 合(規則4、B >= M)に限る。ほかは捕獲後が短く詰んでも返却則で残り、値を決める(v6 unsound 4235 の 4f4d の後、
  // L 10 の B*3d は r(3d) 10 > M 8)。
  const auto drop_len = RetSqShortest(n, {drop.move}, MateLen{static_cast<std::uint32_t>(valid_len - 1)}, session);
  if (drop_len && *drop_len >= 0) {
    return true;
  }
  const auto returned_beyond = RetSqReturnedMateBeyond(n, drop.move, valid_len, session);
  if (returned_beyond && !*returned_beyond) {
    return true;
  }
  const auto capture_beyond =
      !drop.air_drop ? std::optional<bool>{true} : RetSqCaptureMateBeyond(n, drop.move, valid_len, session);
  if (capture_beyond && !*capture_beyond) {
    return true;
  }
  if (!drop_len || !returned_beyond || !capture_beyond || drop.merge_interposition) {
    return false;
  }
  // 空中の合は max(M, A) で判定する(規則4)。玉の隣の升がどれも r(s) <= M なら、その打合は無駄合か M 以下なので
  // A <= M である。TT の手数で A を数えると、無駄合の隣の打合で値を決める空中の合を除く(v6 unsound 675 の 7e7g の後、
  // 3g の合で L 10 の 6g の合を除く)。
  const auto adjacent_within = [&](const ResolveCandidate& c) {
    if (!c.adjacent_drop) {
      return true;
    }
    const auto beyond = RetSqReturnedMateBeyond(n, c.move, valid_len, session);
    return beyond && !*beyond;
  };
  drop.retsq_kept_drop = !drop.air_drop || std::all_of(candidates.begin(), candidates.end(), adjacent_within);
  return false;
}

std::optional<bool> InterpositionStage::RetSqCaptureMateBeyond(Node& n,
                                                               Move drop,
                                                               int max_len,
                                                               PvConstructionSession& session) {
  std::vector<Move> captures;
  {
    const auto drop_scope = n.DoMoveScoped(drop);
    for (const auto& capture : MoveList<CHECKS_ALL>{n.Pos()}) {
      // 千日手になる捕獲は、返却則の解(CaptureMateWithin)と同じく詰みに数えない。
      if (!is_drop(capture.move) && to_sq(capture.move) == to_sq(drop) && n.Pos().legal(capture.move) &&
          !n.RepetitionStartOrInferiorAfter(capture.move)) {
        captures.push_back(capture.move);
      }
    }
  }
  bool undecided = false;
  for (const Move capture : captures) {
    const auto len = RetSqShortest(n, {drop, capture}, MateLen{static_cast<std::uint32_t>(max_len)}, session);
    if (len && *len >= 0) {
      return false;
    }
    undecided = undecided || !len;
  }
  return undecided ? std::nullopt : std::optional<bool>{true};
}

bool InterpositionStage::TightenValidRepliesForRedundancy(Node& n,
                                                          std::vector<ResolveCandidate>& candidates,
                                                          PvConstructionSession& session,
                                                          bool read_proofs) {
  if (n.GetNodeType() != NodeType::kAndNode || n.GetDepth() + 1 >= kMaxDepthFromRoot) {
    return false;
  }
  // 入れ子の短縮の中では、有限探索と短縮で読まず、返却則だけで読む。読まないと、入れ子で組み直した局面の値が
  // 外で縮めた値より長いまま TT に残る(v6 unsound 3485 の P*4e 4d4e の後)。
  const bool nested = session.interposition.capture_free_shorten_nesting > 0;
  const MateLen valid_len = RedundancyValidLen(candidates);
  MateLen kept_len = MateLen::Zero();
  for (const ResolveCandidate& candidate : candidates) {
    if (!IsRedundantInterposition(candidate, valid_len)) {
      if (candidate.lookup.pn != 0) {
        return false;
      }
      kept_len = std::max(kept_len, candidate.lookup.len);
    }
  }
  // 合流の印による除去は valid_len に依らない。除いても AND の手数が変わらない合駒は調べない。
  std::optional<MateLen> removed_upper;
  for (const ResolveCandidate& candidate : candidates) {
    if (candidate.merge_interposition || candidate.lookup.pn != 0 || !candidate.fixed_capture ||
        candidate.lookup.len <= kept_len || !IsRedundantInterposition(candidate, valid_len)) {
      continue;
    }
    removed_upper = std::max(removed_upper.value_or(MateLen::Zero()), candidate.fixed_capture->branch_upper);
  }
  // 有効応手の詰みが target 手以内なら、valid_len は branch_upper - kRedundantInterpositionLengthSlack 未満になり、
  // その合駒は除かれない。
  constexpr int kKeepMargin = kRedundantInterpositionLengthSlack + 2;
  if (!removed_upper || removed_upper->Len() <= kKeepMargin) {
    return false;
  }
  const MateLen target = *removed_upper - kKeepMargin;
  bool tightened = false;
  // 返却則で縮めた応手は、ほかの応手が縮まなければ戻す。valid_len は先頭の有効応手の値しか見ない。
  std::vector<std::pair<ResolveCandidate*, std::optional<MateLen>>> retsq_tightened;
  const auto give_up = [&] {
    for (const auto& [candidate, before] : retsq_tightened) {
      candidate->memo_valid_len = before;
    }
    return tightened;
  };
  // 有限探索と手順構築の短縮は、先の局面の無駄合を応手として数え、返却則の詰みを見つけられないことがある
  // (v6 unsound 3485 の P*4e 4d4e の後の 4h3h。6f6i の後の遠い合を数える)。そのときは返却則で読む。
  const auto tighten_by_retsq = [&](ResolveCandidate& candidate) {
    const auto len = RetSqShortest(n, {candidate.move}, target, session);
    if (!len || *len < 0) {
      return false;
    }
    retsq_tightened.emplace_back(&candidate, candidate.memo_valid_len);
    candidate.memo_valid_len = MateLen{static_cast<std::uint32_t>(*len + 1)};
    return true;
  };
  for (ResolveCandidate& candidate : candidates) {
    if (candidate.lookup.pn != 0 || candidate.invalid_interposition || ValidReplyLen(candidate) <= target + 1) {
      continue;
    }
    if (candidate.lookup.repetition_start != kMaxDepthFromRoot) {
      return give_up();
    }
    const std::uint64_t key = detail::CaptureDependenceKey(n, candidate.move, MOVE_NONE) ^
                              (static_cast<std::uint64_t>(target.Len()) * 0xff51afd7ed558ccdULL);
    if (const auto found = session.valid_reply_tightened.find(key);
        read_proofs && found != session.valid_reply_tightened.end()) {
      candidate.lookup = found->second;
      tightened = true;
      continue;
    }
    if (!read_proofs || nested || session.valid_reply_tighten_failures.count(key) != 0) {
      if (tighten_by_retsq(candidate)) {
        continue;
      }
      return give_up();
    }
    // 読みは返却則で target 手以内に詰むと確かめた応手に限る。返却則の読み数が尽きた後も読むと、返却則の無駄合まで
    // 残して部分木が膨らみ、構築が枠内に終わらない(dificulu-06 の P*2d の後)。
    if (const auto retsq_len = RetSqShortest(n, {candidate.move}, target, session); !retsq_len || *retsq_len < 0) {
      return give_up();
    }
    const auto entry = ReadValidReplyWithin(n, candidate, target, session);
    if (!entry) {
      session.valid_reply_tighten_failures.insert(key);
      if (tighten_by_retsq(candidate)) {
        continue;
      }
      return give_up();
    }
    session.valid_reply_tightened.emplace(key, *entry);
    candidate.lookup = *entry;
    tightened = true;
  }
  return tightened;
}

bool InterpositionStage::RevertMergedDropsKeptByRetSq(Node& n,
                                                      std::vector<ResolveCandidate>& candidates,
                                                      PvConstructionSession& session) {
  MateLen longest = MateLen::Zero();
  MateLen valid_len = MateLen::Zero();
  bool has_merged = false;
  for (const auto& candidate : candidates) {
    if (candidate.lookup.pn != 0) {
      continue;
    }
    longest = std::max(longest, candidate.lookup.len + 1);
    if (!candidate.invalid_interposition) {
      valid_len = std::max(valid_len, ValidReplyLen(candidate));
    }
    has_merged = has_merged || candidate.merge_interposition;
  }
  if (!has_merged) {
    return false;
  }
  const int cap = static_cast<int>(longest.Len()) + kMemoExactProbeBeyondTtPlies;
  bool reverted = false;
  for (auto& candidate : candidates) {
    if (!candidate.merge_interposition || candidate.lookup.pn != 0 || candidate.lookup.len + 1 <= valid_len) {
      continue;
    }
    const auto judgment = JudgeDropByRetSq(n, candidate.move, cap, session);
    // 値より短い打合は、除いても AND の値は変わらない。有効合へ戻して値で数えると valid_len が膨らみ、値を決める
    // 離れた合を無駄合として除く(v6 unsound 665 の 4f3e の後、L 8 の 4g の合を 10 と数えて L 10 の P*4f を除く)。
    if (judgment.verdict != RetSqDropJudgment::Verdict::kKept ||
        !RetSqDropReachesValue(n, candidate.move, judgment.len, session)) {
      continue;
    }
    candidate.memo_valid_len = MateLen{static_cast<std::uint32_t>(judgment.len)};
    candidate.merge_interposition = false;
    candidate.invalid_interposition = false;
    candidate.grouped_invalid_drop = false;
    candidate.grouped_proven_new = false;
    candidate.inferred_drop_mate = false;
    candidate.fixed_capture.reset();
    reverted = true;
  }
  return reverted;
}

bool InterpositionStage::RetSqDropReachesValue(Node& n, Move drop, int and_len, PvConstructionSession& session) {
  const std::uint64_t key =
      detail::CaptureDependenceKey(n, drop, MOVE_NONE) ^ (static_cast<std::uint64_t>(and_len) * 0xff51afd7ed558ccdULL);
  if (const auto it = memo_.retsq_drop_reaches_value_cache.find(key);
      it != memo_.retsq_drop_reaches_value_cache.end()) {
    return it->second;
  }
  if (and_len < 3) {
    return true;
  }
  if (session.memo_exact_reads >= PvWorkBudget::Default(PvLimit::kFallbackShortenNodes)) {
    return false;
  }
  RetSqOracle oracle{core_, kPvStageLimit, {&session.memo_exact_reads, /*roll_back_nodes=*/true}};
  const auto drop_scope = n.DoMoveScoped(drop);
  const bool shorter = oracle.Within(n, and_len - 3).IsMate();
  if (!oracle.AllSettled()) {
    return false;
  }
  memo_.retsq_drop_reaches_value_cache.emplace(key, !shorter);
  return !shorter;
}

namespace {
// 返却局面は打った駒の種類によらないので、升ごとに読む。
std::uint64_t RetSqVirtualBlockerKey(const Node& n, Move drop) {
  return static_cast<std::uint64_t>(n.Pos().key()) ^
         ((static_cast<std::uint64_t>(to_sq(drop)) + 1) * 0x9e3779b97f4a7c15ULL);
}
}  // namespace

std::optional<bool> InterpositionStage::RetSqReturnedMateBeyond(Node& n,
                                                                Move drop,
                                                                int max_len,
                                                                PvConstructionSession& session) {
  Move capture = MOVE_NONE;
  if (ReadReturnedMate<ReturnedMateRead::kRetSqVirtualBlockerLen>(
          *this, n, drop, MateLen{static_cast<std::uint32_t>(max_len)}, session, &capture)) {
    return false;
  }
  const auto known = memo_.retsq_virtual_blocker_cache[RetSqVirtualBlockerKey(n, drop)].first.Answer(max_len);
  if (known == -1) {
    return true;
  }
  return std::nullopt;
}

std::optional<MateLen> InterpositionStage::ReadReturnedMateAs(
    detail::ReturnedMateKind<ReturnedMateRead::kRetSqVirtualBlockerLen>,
    Node& n,
    Move drop,
    MateLen max_len,
    PvConstructionSession& session,
    Move* selected_capture) {
  *selected_capture = MOVE_NONE;
  const int cap = static_cast<int>(max_len.Len());
  if (!is_drop(drop) || cap < 0) {
    return std::nullopt;
  }
  const Square dest = to_sq(drop);
  auto& [memo, memo_capture] = memo_.retsq_virtual_blocker_cache[RetSqVirtualBlockerKey(n, drop)];
  if (const auto known = memo.Answer(cap)) {
    if (*known < 0) {
      return std::nullopt;
    }
    *selected_capture = memo_capture;
    return MateLen{static_cast<std::uint32_t>(*known)};
  }
  if (session.memo_exact_reads >= PvWorkBudget::Default(PvLimit::kFallbackShortenNodes)) {
    return std::nullopt;
  }

  const PieceType dropped_piece = move_dropped_piece(drop);
  std::vector<Move> captures;
  RetSqOracle oracle{core_, kPvProbeLimit, {&session.memo_exact_reads, /*roll_back_nodes=*/false}};
  if (returned_mate_depth_limit_) {
    oracle.Solver().LowerRetSqDepthLimit(*returned_mate_depth_limit_);
  }
  {
    const auto drop_scope = n.DoMoveScoped<kSkipRepetitionJudge>(drop);
    Bitboard capturers = n.Pos().attackers_to(n.OrColor(), dest);
    while (capturers) {
      const Square capturer_sq = capturers.pop();
      for (const bool promote : {false, true}) {
        if (!detail::IsLegalVirtualCheckerVariant(n.Pos(), capturer_sq, dest, promote)) {
          continue;
        }
        const Move capture = detail::MakeVirtualCheckerMove(n.Pos(), capturer_sq, dest, promote);
        if (n.Pos().gives_check(capture)) {
          const auto capture_scope = n.DoMoveScoped<kSkipRepetitionJudge>(capture);
          captures.push_back(capture);
          oracle.AddReturned(n, dropped_piece);
        }
      }
    }
  }

  // 捕獲ごとに上限まで深めると、詰まない捕獲の深い読みで尽き、浅く詰む捕獲に届かない。捕獲をまたいで1段ずつ
  // 深めれば、尽きても浅い段の結果が残り、上限の違う問いにも答えられる。見つけた詰みは読み切れない入れ子が
  // あっても r(s) の上界なので採る。
  for (int level = 0; level <= cap; level += 2) {
    for (std::size_t i = 0; i < captures.size(); ++i) {
      const auto answer = oracle.WithinReturned(i, level);
      const bool ok = answer.IsMate();
      if (answer.budget_out) {
        memo.RecordUndecided(level);
        return std::nullopt;
      }
      if (ok) {
        memo.RecordShortest(level);
        memo_capture = captures[i];
        *selected_capture = captures[i];
        return MateLen{static_cast<std::uint32_t>(level)};
      }
    }
    // 打切りのある段は詰まないと読み切れていない。
    if (oracle.AnyCutOff()) {
      memo.RecordUndecided(level);
      return std::nullopt;
    }
    memo.RecordNoMate(level);
  }
  return std::nullopt;
}

}  // namespace komori::search
