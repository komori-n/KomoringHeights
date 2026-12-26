#ifndef KOMORI_SEARCH_CONSTRUCT_PORT_PV_CONSTRUCTION_SESSION_HPP_
#define KOMORI_SEARCH_CONSTRUCT_PORT_PV_CONSTRUCTION_SESSION_HPP_

#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "komori/search/construct/port/narrow_defense_failure_log.hpp"
#include "komori/search/construct/port/pv_core_port.hpp"
#include "komori/search/expansion/expansion_evaluator.hpp"
#include "komori/search/expansion/local_expansion.hpp"
#include "komori/search/expansion/search_thresholds.hpp"
#include "komori/search/pv/budget/stop_reason.hpp"
#include "komori/search/pv/budget/work_budget.hpp"
#include "komori/search/pv/memo_exact_shortest_memo.hpp"
#include "komori/search/pv/resolve/resolve_candidate.hpp"
#include "komori/search/pv/types/repair_state.hpp"
#include "komori/search/pv/types/witness_helpers.hpp"
#include "komori/shogi/hands.hpp"
#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/move_picker.hpp"
#include "komori/shogi/moves.hpp"
#include "komori/shogi/node.hpp"
#include "komori/shogi/splitted_hand.hpp"
#include "komori/tt/search_result.hpp"

namespace komori::search {

// 合法手配列の寿命をこの呼び出し内に閉じる。LTOでもShortenの再帰frameへ展開しない。
[[gnu::noinline]] inline bool IsMatedForPv(const Position& position) {
  return position.is_mated();
}

// 認証修復probeの有限探索に渡すbudget policy。stepが偽を返したら以後は常に停止する。
struct IsolatedProbeBudget {
  const std::function<bool()>& step;
  bool exhausted{false};
  bool Consume() {
    exhausted = exhausted || !step();
    return !exhausted;
  }
  bool ShouldStop() const { return exhausted; }
};

// 完成actual Hの論理節点下限。再利用子も論理容量へ数えるためfresh不足とは区別する。
// ORは王手とAND子で2、ANDは全合法応手kと各OR子の王手で1+2kを必ず要する。
[[gnu::noinline]] inline std::optional<std::uint64_t> MinimumActualPvProofNodes(const Node& n) {
  if (n.GetNodeType() == NodeType::kOrNode) {
    return 2;
  }
  if (!n.Pos().in_check()) {
    return std::nullopt;  // 未王手ANDは既存readerの契約検査へ委ねる。
  }
  return 1 + 2 * static_cast<std::uint64_t>(MovePicker{n}.size());
}

/// ResolveMateOr が読んだ量の無い候補(`IsUnreadValue`)を並べる前に読む pn しきい値。
inline constexpr PnDn kUnreadProbeThpn = kPnDnUnit;

inline constexpr PnDn kInfiniteThreshold = kInfinitePnDn - 1;

/// ResolveMateAnd/ResolveMateOr の probe 反復で、候補の値が変わらないまま許す連続回数。
/// TT 満杯時は TCA で1局面展開して戻る反復が続き、手順構築は go の時計を見ないため予算枯渇まで抜けなくなる。
/// 実測の最大連続数(十数回)に対して十分な余裕を取る。
inline constexpr std::uint32_t kProbeStallLimit = 256;

/// ShortenMateAnd 済み候補・根ORの別手に対する手数差の許容(2手)。
inline constexpr std::uint32_t kShortenAndLenSlack = 2;

/// ShortenMateOr で既存証明へ通常どおり再帰する上限（許容は max(本値, 目標手数 / Divisor)）。
inline constexpr std::uint32_t kShortenExistingProofLenSlack = 8;
inline constexpr std::uint32_t kShortenExistingProofLenSlackDivisor = 8;
/// 目標がそのORの現証明より1手短いだけのときに使う除数（許容は max(8, 目標手数 / 2)）。
inline constexpr std::uint32_t kShortenOwnTargetExistingProofLenSlackDivisor = 2;
/// 目標より大きく長い旧証明へ外側から再帰する、目標手数の下限。
inline constexpr std::uint32_t kShortenFarLongerProofMinTarget = 4;
/// OR で未解決の子の probe を既存証明の再帰より先に行う、現証明の手数の下限。
inline constexpr std::uint32_t kShortenUnknownFirstMinNodeMaxLen = 32;
/// ShortenMateOr で劣等持駒の証明の保護を外して縮め直す OR の深さ上限（根は 0）。
inline constexpr std::uint32_t kShortenInferiorProtectionMaxDepth = 2;

/// 遠隔王手の合駒1回で増える手数 (合駒と、それを取る手)。
inline constexpr std::uint32_t kPliesPerInterposition = 2;

/// 遠隔王手で合駒を置ける最大のマス数 (盤幅9から玉と王手駒の両端を除く)。
inline constexpr std::uint32_t kMaxInterpositionSquares = 7;

/// 無駄合の判定誤りを見込む回数。7マス遠方の詰みを、無駄合と誤って0手と見なす場合を指す。
inline constexpr std::uint32_t kInterpositionMisjudgeCount = 2;

/// 短縮の probe で目標の手数に足す幅。無駄合の判定誤りで短く見積もられた手数を取り戻せる幅。
inline constexpr std::uint32_t kShortenSearchLenMargin =
    kPliesPerInterposition * kInterpositionMisjudgeCount * kMaxInterpositionSquares;

/// 1手詰相当の遠隔王手で、無駄合を読み切るための最大探索手数。
inline constexpr std::uint32_t kOnePlyInterpositionSearchLen = 15;

/// ResolveMateOrRecompare が上限到達や失敗メモで打ち切るとき、祖先千日手の反証をそのまま親へ返してよい最大の戻り手数。
inline constexpr Depth kResolveShortRepetitionDisproofMaxSpan = 4;

/// ResolveMateOr が、TT の自局面の詰みがこの手数より長い OR で、この手数以内の詰みを探す。
inline constexpr MateLen kResolveShortProofLen = MateLen{31};
/// 上の短い詰みを探す探索1回の node 上限。
inline constexpr std::uint64_t kResolveShortProofNodeLimit = 5000;
/// ShortenTiedReply の縮まなかった確認の件数上限。
inline constexpr std::size_t kTieProbeFailureLimit = 60;

struct NoBudgetPolicy {
  constexpr bool Consume() const { return true; }
  constexpr bool ShouldStop() const { return false; }
};

inline PnDn IncrementPnDn(PnDn value) {
  if (value >= kInfinitePnDn - kPnDnStep) {
    return kInfinitePnDn;
  }
  return value + kPnDnStep;
}

/// 未解決の子の pn を1刻みだけ超えるしきい値。初期値に単位の半分があり pn は単位の倍数とは限らないので、子の pn が
/// 今の値を超えた所で止まる最小の幅として、単位でなく `kPnDnStep` を足す。`probe_thpn_max` が 0
/// なら既存の証明だけを使う。
inline PnDn CalcProbeThpn(PnDn pn, PnDn probe_thpn_max) {
  return IncrementPnDn(std::min(pn, probe_thpn_max));
}

inline MateLen CalcShortenSearchLen(MateLen max_len) {
  return std::min(MateLen::MaxLen(), max_len + kShortenSearchLenMargin);
}

inline tt::SearchResult MakeZeroLenQueryResult(const Node& n) {
  if (n.GetNodeType() == NodeType::kAndNode && n.Pos().in_check() && MoveList<LEGAL_ALL>(n.Pos()).size() == 0) {
    return tt::SearchResult::MakeProven(n.OrHand(), MateLen::Zero(), 0);
  }

  return tt::SearchResult::MakeDisproven(n.OrHand(), MateLen::Zero());
}

inline bool IsTerminalMateNode(const Node& n) {
  return n.GetNodeType() == NodeType::kAndNode && n.Pos().in_check() && MoveList<LEGAL_ALL>(n.Pos()).size() == 0;
}

/// 不詰が真の不詰(`MaxLen`)だけを根拠にしているかを返す（有限長探索の「`len` 以内で不詰」を除く）。
/// 根拠は OR 局面では全子、AND 局面では `MakeProvenResult` が選ぶ先頭の子(`view[0]`)である。
template <typename View>
inline bool IsDisprovenByTrueDisproof(const View& view, const Node& n) {
  if (n.GetNodeType() == NodeType::kAndNode) {
    return view[0].second.GetDisprovenData().len == MateLen::MaxLen();
  }
  for (const auto& [move, child_result] : view) {
    if (child_result.GetDisprovenData().len != MateLen::MaxLen()) {
      return false;
    }
  }
  return true;
}

template <typename View>
inline tt::SearchResult AccumulateWithLen(const View& view, const Node& n, MateLen len) {
  const tt::SearchResult result = Accumulate(view, n);
  if (len < MateLen::MaxLen() && result.Dn() == 0 && !IsDisprovenByTrueDisproof(view, n)) {
    const tt::DisprovenData& data = result.GetDisprovenData();
    // 千日手の不詰にも手数を残す。千日手の始点の OR は印を外すので、残さないと有限長の不詰が真の不詰に化ける。
    if (data.RepetitionStart()) {
      return tt::SearchResult::MakeRepetition(data.disproof_hand, data.repetition_start, len);
    }
    return tt::SearchResult::MakeDisproven(data.disproof_hand, len);
  }
  return result;
}

inline tt::SearchResult AccumulateWithLen(LocalExpansion& local_expansion, const Node& n, MateLen len) {
  const NodeType type = n.GetNodeType();
  if (!local_expansion.Empty() && Delta(local_expansion.GetView(), type) == 0) {
    local_expansion.RevealAll();
  }

  return AccumulateWithLen(local_expansion.GetView(), n, len);
}

inline tt::SearchResult AccumulateForSearchImpl(LocalExpansion& local_expansion,
                                                const Node& n,
                                                MateLen len,
                                                bool pv_construction_active) {
  if (pv_construction_active) {
    return AccumulateWithLen(local_expansion, n, len);
  }
  return AccumulateWithLen(local_expansion.GetView(), n, len);
}

inline bool IsSearchLimitExceeded(const tt::SearchResult& result,
                                  const SearchThresholds& thresholds,
                                  MateLen len,
                                  bool explore_to_len = false) {
  return IsThresholdsExceeded(result.Pn(), result.Dn(), thresholds) || (!explore_to_len && result.SearchedLen() >= len);
}

inline tt::SearchResult WithPvMove(const tt::SearchResult& result, Move move) {
  const auto& data = result.GetProvenData();
  return tt::SearchResult::MakeProven(data.proof_hand, data.len, data.unused, move);
}

/// 認証付き修復の probe 前に取る局面スナップショット。probe 後に同じ局面へ戻ったかを判定する。
struct PvWitnessSnapshot {
  PvWitnessContext context{};
  MovesFromRoot moves;
  std::string sfen;
  VisitHistory::Snapshot repetitions;
  std::vector<std::uint8_t> modes;

  static PvWitnessSnapshot Capture(const Node& n) {
    return {WitnessContext(n), n.MovesFromStart(), n.Pos().sfen(), n.RepetitionSnapshot(),
            n.RepetitionModesFromStart()};
  }

  /// context・SFEN・手順だけを照合する。千日手履歴は見ない。
  bool MatchesPosition(const Node& n) const {
    return context == WitnessContext(n) && sfen == n.Pos().sfen() &&
           std::equal(moves.begin(), moves.end(), n.MovesFromStart().begin(), n.MovesFromStart().end());
  }

  bool Matches(const Node& n) const {
    return MatchesPosition(n) && modes == n.RepetitionModesFromStart() && n.HasRepetitionSnapshot(repetitions);
  }
};

/// ProbeCertifiedRepair / RunProbeIsolatedSearch / ComposeProbeVirtualRule が共有する文脈。
/// 呼び出し側は「入力」だけを設定し、「導出」は ProbeCertifiedRepair が埋める。
struct CertifiedRepairProbeContext {
  // 入力
  MateLen max_len{MateLen::Zero()};
  std::uint64_t hash_mb{};
  std::uint64_t node_limit{};
  std::uint64_t unseeded_node_limit{std::numeric_limits<std::uint64_t>::max()};
  std::uint64_t certificate_node_limit{std::numeric_limits<std::uint64_t>::max()};
  std::optional<MateLen> actual_cap_override;
  std::optional<MateLen> guide_actual_cap;
  std::optional<MateLen> refinement_max_len;
  tt::TranspositionTable* guide_table{nullptr};
  std::optional<Move> forced_root_move;
  bool independent_leaf{false};
  bool cold_comparison{false};
  bool comparison_child_dependency{false};
  bool native_capture_dependency{false};
  bool unbounded_search{false};
  // 任意。k回分の consume を1回で課金する。nullptr なら consume を k 回呼ぶ。課金量・停止順序は同じ。
  const std::function<bool(std::size_t)>* consume_many_input{nullptr};

  // 導出
  bool normal_rule{false};
  bool native_capture_rule{false};
  bool compose_rule{false};
  std::optional<MateLen> actual_read_max_len;
  Depth read_depth_limit{0};
  PvWitnessSnapshot before;
  std::uint64_t shared_start_nodes{};
  TimePoint shared_start_ms{};
  std::uint64_t unseeded_node_stop_limit{};
  const std::function<bool()>* consume{nullptr};                  // 一度停止したら復帰しない予算確認。
  const std::function<bool(std::size_t)>* consume_many{nullptr};  // consume のk回一括版。同じ停止意味論。
};

// 返却則の打合の判定で、玉方の局面の値を TT の応手の手数の上界を超えて読む手数。
constexpr int kMemoExactProbeBeyondTtPlies = 4;
// 根の手をメモ定義の厳密探索の手に固定した表示候補の探索で調べる、最長の手数と手順の数の上限。
constexpr std::size_t kMaxMemoForcedDisplayLen = 11;
// メモ定義の反復で手順が縮んだ間と、根がメモ定義の手数に届かない間に足す反復の上限。
constexpr std::uint32_t kMemoExactProbeExtraIterations = 2;
// 手順構築の前の短い証明の探索で根の証明が縮んだときの上限。
constexpr std::uint32_t kMemoExactProbeExtraIterationsAfterPrePvProof = 6;
// 根の手ごとの構築で反復を足す、手順と返却則の手数の差の上限。
constexpr int kMemoExactProbeMaxRootMoveGap = 4;
// 有限探索が長い証明を返したときに、捕獲後局面を短縮する1回の ShortenMate 呼出数上限。
constexpr std::uint64_t kCaptureFreeShortenCallLimit = 1024;

// 根の手順構築で、PV上の節点からPV外の子へ降りたときや捕獲後局面を短縮するときに、合駒の分類probeを行う手数(起点を含む)。
constexpr int kOffPvInterpositionProbePlies = 4;

// 最外手順構築で最長応手の子を確認する条件。次点との差がこの手数以下のときだけ確認する。
// 子の詰み手数は同じ偶奇なので、2は「同長か最小の差」を表す。
constexpr int kNarrowDefenseLengthGap = 2;
// 確認する次点の子の詰み手数の下限。これより短い子は通常の短縮で読み切れる。
// 短すぎる位置で確認すると手順知識が兄弟の短縮順を変えて逆に延びることがあるため 31 手からとする。
constexpr int kNarrowDefenseMinLen = 31;
// 確認目標を次点から何手短くするか。-2 では途中の上界が残り同長応手の短縮を取りこぼすため -4 とする。
constexpr int kNarrowDefenseGoalMargin = 4;

// PV上のANDで最長の応手を次点の手数+1以内で読み直す条件。次点よりこの手数以上長い最長応手だけを確かめる。
constexpr int kWideDefenseMinGap = 64;

// 手順構築の前に迂回を解き直す専有TTの大きさ（MB）。dificulu 05 の P*7b の後は空のTTから 1,224 万局面で解けた。
constexpr std::uint64_t kDetourResolveHashMb = 256;
// 迂回の解き直しで専有TTの証明を通常TTへ写すときの、局面集合(`exported_`、`failed_`)の領域の上限。
// 専有TTと同時に存在するので、PV 主要型の枠と専有TT 256 MiB に足して 10^9 byte を超えない値にする。
// 超えると写しを打ち切り、写した分は通常TTに残る。
constexpr std::uint64_t kDetourExportSetMaxBytes = 24ULL << 20;

// 解き直す合駒の最長の詰み手数は、次点の何倍までか。次点がこれより短いANDでは合駒が問題の本筋で、
// 空のTTからの解き直しは問題のほとんどを解き直すことになり、上限内で詰まない（dificulu-10 の 617 手対 13 手）。
constexpr int kDetourMaxLongestToSecondRatio = 2;

// 迂回を探して通常TTの証明を辿るとき、取られる合駒の代わりに次点の応手から辿り直す回数の上限。
constexpr std::size_t kDetourMaxBranches = 8;

/// AND `n` の応手 `move` が合駒で、通常TTの証明の次の攻方の手 `next` がその合駒を取るなら true。
inline bool IsCapturedInterposition(const Node& n, Move move, Move next) {
  return IsInterposition(n, move) && next != MOVE_NONE && to_sq(next) == to_sq(move);
}

/// AND `n` の最長の応手 `longest` が次点より kWideDefenseMinGap 手以上長く、次点の
/// kDetourMaxLongestToSecondRatio 倍以下の合駒で、通常TTの証明の次の攻方の手 `next` がその合駒を取るなら true。
inline bool IsInterpositionDetour(const Node& n, Move longest, MateLen longest_len, MateLen second_len, Move next) {
  return longest_len.Len() >= second_len.Len() + kWideDefenseMinGap &&
         longest_len.Len() <= second_len.Len() * kDetourMaxLongestToSecondRatio &&
         IsCapturedInterposition(n, longest, next);
}

struct TtWitnessReadKey {
  Key board_key;
  Key path_key;
  Hand or_hand;
  Depth depth;
  MateLen len;

  bool operator==(const TtWitnessReadKey& rhs) const {
    return board_key == rhs.board_key && path_key == rhs.path_key && or_hand == rhs.or_hand && depth == rhs.depth &&
           len == rhs.len;
  }
};

struct TtWitnessReadKeyHash {
  std::size_t operator()(const TtWitnessReadKey& key) const {
    std::size_t hash = std::hash<Key>{}(key.board_key);
    hash ^= std::hash<Key>{}(key.path_key) + 0x9e3779b9U + (hash << 6) + (hash >> 2);
    hash ^= static_cast<std::size_t>(key.or_hand) + 0x9e3779b9U + (hash << 6) + (hash >> 2);
    hash ^= static_cast<std::size_t>(key.depth) + 0x9e3779b9U + (hash << 6) + (hash >> 2);
    hash ^= static_cast<std::size_t>(key.len.Len()) + 0x9e3779b9U + (hash << 6) + (hash >> 2);
    return hash;
  }
};

struct TtWitnessNodeKey {
  Key board_key;
  Key path_key;
  Hand or_hand;
  Depth depth;

  bool operator==(const TtWitnessNodeKey& rhs) const {
    return board_key == rhs.board_key && path_key == rhs.path_key && or_hand == rhs.or_hand && depth == rhs.depth;
  }
};

struct TtWitnessNodeKeyHash {
  std::size_t operator()(const TtWitnessNodeKey& key) const {
    std::size_t hash = std::hash<Key>{}(key.board_key);
    hash ^= std::hash<Key>{}(key.path_key) + 0x9e3779b9U + (hash << 6) + (hash >> 2);
    hash ^= static_cast<std::size_t>(key.or_hand) + 0x9e3779b9U + (hash << 6) + (hash >> 2);
    hash ^= static_cast<std::size_t>(key.depth) + 0x9e3779b9U + (hash << 6) + (hash >> 2);
    return hash;
  }
};

struct CompleteChainReadKey {
  Key board_key;
  Hand current_hand;
  Hand proof_hand;
  MateLen len;
  PieceCount unused;

  bool operator==(const CompleteChainReadKey& rhs) const {
    return board_key == rhs.board_key && current_hand == rhs.current_hand && proof_hand == rhs.proof_hand &&
           len == rhs.len && unused == rhs.unused;
  }
};

struct CompleteChainReadKeyHash {
  std::size_t operator()(const CompleteChainReadKey& key) const {
    std::size_t hash = std::hash<Key>{}(key.board_key);
    hash ^= static_cast<std::size_t>(key.current_hand) + 0x9e3779b9U + (hash << 6) + (hash >> 2);
    hash ^= static_cast<std::size_t>(key.proof_hand) + 0x9e3779b9U + (hash << 6) + (hash >> 2);
    hash ^= static_cast<std::size_t>(key.len.Len()) + 0x9e3779b9U + (hash << 6) + (hash >> 2);
    hash ^= static_cast<std::size_t>(key.unused) + 0x9e3779b9U + (hash << 6) + (hash >> 2);
    return hash;
  }
};

struct TtWitnessReselectionRecord {
  std::uint64_t count{};
  std::string sfen;
  Move previous_move{MOVE_NONE};
  Move next_move{MOVE_NONE};
};

/// T1/T2の判定結果。同じ局面で、provenな候補数が変わらない間は再計算しない。
struct MergeInterpositionCacheEntry {
  std::uint64_t proven_lens_key{0};
  std::bitset<SQ_NB> merged_squares;
};

/// ShortenMate の段だけが使う状態。
struct ShortenStageState {
  // 僅差の最長応手の短詰み確認。確認中か、使ったnode数、届かなかった確認(上限で打ち切った確認を含む)の記録。
  bool narrow_defense_verify_active{false};
  std::uint64_t spent_narrow_defense_nodes{0};
  NarrowDefenseFailureLog narrow_defense_failures;
  std::uint64_t spent_wide_defense_nodes{0};
  NarrowDefenseFailureLog wide_defense_failures;
  // 祖先の AND の値を変えない短縮を省くための受け渡し。次に入る ShortenMateOr/And が、詰み終端の根からの半手数の
  // 上限として受け取って 0 に戻す。その局面の手順がこの半手数以下で終わるなら、それ以上縮めても祖先の AND の値は
  // 変わらない。0 は上限なし(最短まで縮める)。
  int shorten_ancestor_limit_end_ply{0};
  // 直前に返った ShortenMateOr/And
  // が祖先の上限(shorten_ancestor_limit_end_ply)で止めて、最短まで縮めていない値を返したか。
  bool shorten_stopped_by_ancestor_limit{false};
  // 目標より大きく長い旧証明を再帰して目標に届かなかった子局面(盤面・OR側持駒・旧証明長)と、届かなかった最長の目標。
  // 保護印を付けずに保存するので、同じ再帰の繰り返しをこの記録で省く。
  std::map<std::tuple<Key, std::uint32_t, std::uint16_t>, std::uint16_t> far_longer_proof_failures;
  // 大きく長い旧証明を持つ子を目標の手数上限で読み直して届かなかった記録。鍵と値は far_longer_proof_failures と同じ。
  std::map<std::tuple<Key, std::uint32_t, std::uint16_t>, std::uint16_t> far_longer_reprobe_failures;
  /// 仮想捕獲の有限探索を試した (ANDの局面key, 打つ升, 目標手数)。同じ試行は一度だけ行う。
  std::unordered_set<std::uint64_t> virtual_capture_probes;
  /// 未解決の子の probe を始めてよい node 数の上限。超えた後の probe は省き、調べ残しとして次の段へ回す。
  std::uint64_t unknown_probe_node_end{std::numeric_limits<std::uint64_t>::max()};
};

/// ResolveMate の段だけが使う状態。
struct ResolveMateStageState {
  // 同長の受けを2手短く証明し直す確認(TryResolveMateAndWitness)で、縮まなかった確認の記録。
  NarrowDefenseFailureLog tie_probe_failures;
  // 千日手候補つき OR の主ループが node 上限で失敗した局面(盤面と OR 側持駒)。経路には依存させない。
  std::set<std::pair<Key, std::uint64_t>> repetition_or_failures;
  // 千日手候補つき OR の主ループで候補を kPvProbeLimit 以上読んでも詰まなかった局面。構築の間は消さない。
  std::set<std::pair<Key, std::uint64_t>> exhausted_repetition_ors;
  // ResolveMateOr の葉評価 probe が node 上限で打ち切られた手(OR の盤面、OR 側持駒、手)と、そのときの値。
  // 構築の間は消さず、同じ手は1回だけ probe する。経路には依存させない。
  std::map<std::tuple<Key, std::uint64_t, Move>, LookupEntry> leaf_probe_cutoffs;
  // ResolveMateOr が未探索の候補手を順位付けする葉評価 probe 1 回の node 上限。
  // 手数上限なしの probe は、TCA が既存TTの局面を巡り続けると PV 全体枠を使い切るまで返らないため打ち切る。
  std::uint64_t leaf_probe_node_limit{kPvProbeLimit};
  // ResolveMate 1 回の中で失敗した OR/AND(盤面、OR 側持駒、max_len、witness 要求、OR 局面か)。経路には依存させない。
  // 失敗した局面を同じ ResolveMate の中で何度も呼び直すと、呼出し数が深さに対して指数的に増えるため記録する。
  // 同じ失敗局面へは別の経路から来ることが多い。key に経路を加えると memo がほとんど効かず、PV 枠を使い切る。
  // 呼出し局面より浅い祖先との千日手で失敗した局面は、その祖先の組と一緒に記録し、祖先がすべて経路にあるときだけ使う。
  // 祖先が経路に無ければ詰むことがある。千日手は詰み側に不利にしか働かないので、祖先がそろえば同じ失敗になる。
  std::map<std::tuple<Key, std::uint64_t, MateLen, bool, bool>, std::vector<std::vector<RepetitionAncestor>>>
      resolve_failures;
  // 枠切れした組み直しをやり直す間だけ true。常に立てると、ほかの局面と共有する証明が縮まず、長手数の手順が伸びる。
  bool budget_retry{false};
  // ResolveMate 1 回の中で千日手候補つき OR が使った node 数。上限は kPvLargeStageLimit。
  std::uint64_t repetition_or_stage_nodes{0};
  // 短い詰みを探した OR(盤面と OR 側持駒)。同じ局面では手順構築の間に1回だけ探す。
  std::set<std::pair<Key, std::uint64_t>> short_proof_tried;
  struct ShortProofStats {
    std::uint32_t attempts{0};
    std::uint32_t proven{0};
    std::uint64_t nodes{0};
  } short_proof_stats;
  // StoreShortAndChildProofs 用。StoreShortOwnProof と別枠にし、OR 側が枠を使い切っても AND の子を探せるようにする。
  std::set<std::pair<Key, std::uint64_t>> short_and_child_proof_tried;
  ShortProofStats short_and_child_proof_stats;
  // StoreShorterOrCandidateProofs 用。StoreShortOwnProof が長い証明の OR で枠を使い切っても、詰みの近くの OR を
  // 探せるよう別枠にする。
  std::set<std::pair<Key, std::uint64_t>> shorter_or_candidate_tried;
  ShortProofStats shorter_or_candidate_stats;
};

/// TT の witness 読みの段だけが使う状態。
struct WitnessStageState {
  // 修復中の同contextへの再入だけ監査を抑止する。証明の再利用キーにはしない。
  std::vector<PvWitnessContext> active_complete_chain_selection_repairs;
  std::vector<TtWitnessReadKey> active_tt_witness_reads;
  // TT の witness 読みが失敗したキーと、そのときの epoch。キーの path_key は 0 に揃える。
  std::unordered_map<TtWitnessReadKey, std::uint64_t, TtWitnessReadKeyHash> tt_witness_failures;
};

/// 認証付き修復の段だけが使う状態。
struct CertifiedRepairStageState {
  std::vector<std::pair<PvWitnessContext, Move>> equal_defense_attempts;
  std::uint64_t spent_equal_defense_nodes{};
  std::uint64_t finalization_audit_alternative_attempts{};
  // 延期OR提案はnodes/callsの小さい単位で配分する。総枠・reader・時計にも同時に課金する。
  std::optional<PvWorkBudget::Share> certified_proposal_work;
  // 深いOR節点の修復段。strict・実余0の選択後も、この段の枠内でだけ専有H取得を許す。
  bool certified_deep_or_stage{false};
  // 採用した短縮を親ANDへ伝える途中で取り直す、選択witness外の受けの子。
  const PvWitnessNode* certified_propagation_child{nullptr};
  PvNodePtr<const PvWitnessNode> guided_or_scanned;  // 同じ完成frontierを繰り返し取得しない。
  // 1session内の専有探索ヒントだけを保持する。完成証明として再利用しない。
  std::unique_ptr<tt::TranspositionTable> certified_repair_private_table;
  MateLen certified_repair_private_search_len{MateLen::Zero()};
  MovesFromRoot certified_repair_private_history;
  std::uint64_t certified_repair_hash_mb{16};
  // 認証容量が不足した経路では従来探索を維持し、追加のseed切替を控える。
  bool certified_search_seed_capacity_blocked{false};
};

/// 合駒の分類の段だけが使う状態。
struct InterpositionStageState {
  // 捕獲後局面の短縮(`ReturnedMateRead::kCaptureFree`)の入れ子の深さ。分類probeの範囲を広げるのは最外だけにする。
  int capture_free_shorten_nesting{0};
  /// T1/T2(`MarkMergeInterpositions`)の結果。局面のkeyごとに持つ。
  std::unordered_map<Key, MergeInterpositionCacheEntry> merge_cache;
  /// 仮想捕獲で取り駒を返した局面を全応手で読んだ結果 (捕獲後の局面key, 打った駒, 上限)。
  std::unordered_map<std::uint64_t, std::optional<MateLen>> virtual_capture_returned_mates;
};

/// 診断専用。探索判断や予算には使わない。
struct PvTraceState {
  const char* stage{"initial_resolve_mate"};
  std::uint64_t generation{};
  std::uint64_t repeat{};
};

/// 根の手順をメモ定義の手数へ合わせる反復だけが使う状態。
struct MemoExactRootState {
  /// メモ定義の反復で手順が縮まず、反復前の手順へ戻したか。
  bool probe_restored{false};
  /// メモ定義の反復を足すかを根で調べた手順の手数。0は未確認。
  int checked_len{0};
  /// `checked_len` 手の手順にメモ定義の反復を足すか。
  bool probe_needed{false};
  /// 根の返却則の最短手数。読み切れれば最短の手数、手順より短い詰みがないと確かめれば手順の手数。0は未確認。
  int root_len{0};
  /// 返却則で根の手順より短く詰むと読めた手数と、その手数以内の根の手(厳密探索の選んだ手が先頭)。0 は無し。
  /// 強制表示が先頭から順に試す。
  int retsq_len{0};
  std::vector<Move> retsq_root_moves;
  /// メモ定義の反復を始める前に、根の手の強制表示が見つけた `root_len` 手の手順と駒余り。
  std::optional<MovesFromRoot> forced_display;
  PieceCount forced_display_unused{0};
  /// 根の別の手が並ぶ収束判定で、返却則のより短い詰みの有無を調べた手順の手数。0は未確認。
  int tied_root_checked_len{0};
  /// `tied_root_checked_len` 手より短い詰みがないと読み切れたか。
  bool tied_root_no_shorter{false};
  /// 未決の打合が無い根で、根の手の強制表示を試して見つからなかった手順の手数。0は未確認。
  int root_only_checked_len{0};
};

/// PV の改善反復(`RefinePvConstruction`)と、その段を止める `ShouldStop` だけが使う状態。
struct RefinementLoopState {
  bool strict_zero_shortened{false};  // 初期候補から検証済みのstrict・余り0短縮を採用済み。
  bool deferred_frontier_yield_ready{false};
  bool deferred_frontier_yielded{false};
  std::optional<std::uint64_t> shorten_reconstruct_node_end;
  bool certified_frontier_reconstruct_due{false};
  /// 改善反復を1段以上行い、最後の段で選んだ手順の手数も駒余りも変わらなかったか。
  bool last_iteration_settled{false};
};

struct PvConstructionSession {
  /// 現在の段で、probe の未決着や再帰の中断で代替手を調べ残したとき true。段の始めに戻し、PV
  /// 反復を次の段へ進める判定に使う。
  bool alternatives_incomplete{false};
  void BeginRefinementIteration() { alternatives_incomplete = false; }

  explicit PvConstructionSession(PvCorePort& core,
                                 PvWorkBudget::Settings quality_config = PvWorkBudget::SessionSettings(),
                                 bool root_work_owner = false)
      : core{core}, env{core.Env()}, quality_config{quality_config}, root_work_owner{root_work_owner} {}

  PvCorePort& core;
  const PvEnv& env;
  const PvWorkBudget::Settings quality_config;
  // 最外ConstructPvだけが最終監査readerを別工程へ課金する。private refinementへ枠を複製しない。
  const bool root_work_owner;
  // 完成済みroot表示との再比較では通常TTを投機担当から更新しない。
  bool limit_fixed_capture_reads{false};
  // 根(depth 0)の手順構築か。子の手順構築で軌道を変えないための限定に使う。
  bool root_construction{false};
  // 初回PVを基準にした根の改善(ImproveRootPv)の構築か。
  bool root_improvement{false};
  // 根の改善で、子の証明を短縮し直さない根の手(`PvConstructionRequest::settled_root_move`)。
  Move settled_root_move{MOVE_NONE};
  // 根の手の子の構築で、根の PV の改善が後に続くか(`PvConstructionRequest::root_improvement_follows`)。
  bool root_improvement_follows{false};
  // 根の手順構築で、PV上の節点からPV外へ降りたときに合駒の分類probeを行う最深の深さ。-1 なら行わない。
  int off_pv_interposition_probe_depth{-1};
  PvSelectedRepairFrontier certified_frontier;
  std::uint64_t shorten_search_call_limit{PvWorkBudget::Get(PvLimit::kShortenCalls)};
  ResolveMateScratch scratch;
  // ResolveMate 1 回の中で、TT 読み直しと witness 要求の ResolveMate がどちらも失敗した子(盤面、OR 側持駒、読む長さ、
  // witness 要求、OR 局面か)。TT 読み直しの失敗記録は経路と epoch に依存して再利用されないので、経路に依らず記録する。
  // 合流の多い木で同じ子への失敗する読み直しを経路ごとに繰り返すと、読み直しの数が経路の数だけ増えるため。
  std::set<std::tuple<Key, std::uint64_t, MateLen, bool, bool>> tt_witness_through_failures;
  /// 上限に達した理由。`kCertifiedRepairCalls` は改善反復中に calls 上限へ達した事実で、表示用予約の差し戻しで
  /// 上限が増えても保持する。
  PvStopReasons stops;
  std::optional<PvWorkBudget::Share> shorten_slice;
  // 通常経路を変えずに候補のnode/callだけを監視する。未完成結果は中断扱いにする。
  std::optional<PvWorkBudget::Share> shorten_pending_slice;
  // root短縮後だけ。finalization_nodesと同値から派生するが、監査枠と共有するledgerではない。
  // post_adoption_extra_shorten+監査は別々にglobal pv_nodesを消費し、既存shorten_calls上限も維持する。
  PvWorkBudget::ExtraShorten post_adoption_extra_shorten;
  bool construction_active{true};
  bool native_capture_repair{false};       // 通常改善が停滞した駒余りPV、または明示されたprivate R取得だけ。
  bool native_capture_tt_fallback{false};  // 今回の実捕獲依存から作ったTT候補を比較する。
  bool strict_zero_selected{false};        // 通常採用したrootでstrict・駒余り0を実再生済み。
  PnDn probe_thpn_max{0};
  ResolveStats stats;
  /// 保持した完成証明より短い証明を TT へ書いた累計。`stats` は工程ごとに初期化されるため別に持つ。
  std::uint64_t shortened_complete_proofs{0};
  /// 根の構築の根で、旧証明の再帰が根の手の証明を縮めた累計。選択が変わらない段の進展を収束判定へ伝える。
  std::uint64_t shortened_root_move_proofs{0};
  std::uint64_t resolve_mate_call_limit{std::numeric_limits<std::uint64_t>::max()};
  std::uint64_t tt_witness_read_limit{std::numeric_limits<std::uint64_t>::max()};
  bool Consume();
  bool ShouldStop();
  bool TtWitnessReadsExhausted() const { return stats.tt_witness_read_calls >= tt_witness_read_limit; }
  bool ResolveMateCallsExhausted() const { return stats.or_calls + stats.and_calls >= resolve_mate_call_limit; }
  bool ResolveLimitHit() const { return stops.HasAny(PvStopReason::kResolveMateCalls, PvStopReason::kTtWitnessReads); }

  /// resolve_mate_call_limit と tt_witness_read_limit を局所的に差し替え、破棄時に戻す RAII scope。
  class ScopedResolveLimits {
   public:
    enum class HitPolicy : std::uint8_t { kKeep, kClear, kRestoreOuter };
    ScopedResolveLimits(PvConstructionSession& session,
                        std::uint64_t call_limit,
                        std::uint64_t read_limit,
                        HitPolicy hit_policy = HitPolicy::kKeep);
    ~ScopedResolveLimits();
    ScopedResolveLimits(const ScopedResolveLimits&) = delete;
    ScopedResolveLimits& operator=(const ScopedResolveLimits&) = delete;

   private:
    PvConstructionSession& session_;
    std::uint64_t previous_call_limit_, previous_read_limit_;
    PvStopReasons previous_stops_;
    HitPolicy hit_policy_;
  };

  /// shorten_slice / shorten_pending_slice / `kShortenSlice` を局所的に差し替え、破棄時に戻す RAII scope。
  class ScopedShortenSlice {
   public:
    ScopedShortenSlice(PvConstructionSession& session,
                       std::optional<PvWorkBudget::Share> slice,
                       bool active = true,
                       std::optional<PvWorkBudget::Share> pending = std::nullopt);
    ~ScopedShortenSlice();
    ScopedShortenSlice(const ScopedShortenSlice&) = delete;
    ScopedShortenSlice& operator=(const ScopedShortenSlice&) = delete;

   private:
    PvConstructionSession* session_;
    std::optional<PvWorkBudget::Share> previous_slice_, previous_pending_;
    bool previous_slice_stopped_;
  };
  std::uint64_t tt_witness_epoch{};
  std::shared_ptr<const PvRepairScope> repair_scope;
  const PvValidator* tie_validator{nullptr};
  bool complete_chain_selection_audit_suspended{false};
  bool complete_chain_rejected{false};
  bool complete_chain_invalidated{false};
  // 完成witnessを維持したまま行う汎用の修復の探索。root構築の1session全体へ課金する。
  std::uint64_t certified_repair_ms{};
  std::uint64_t certified_repair_nodes{};
  // 同履歴の旧応手を完成Hとして読む最終root監査だけ。失敗・中断も精算し、返金しない。
  std::uint64_t finalization_audit_read_nodes{};
  std::uint64_t finalization_audit_read_calls{};
  std::uint64_t certified_repair_calls{};
  std::uint64_t certified_repair_call_limit{PvWorkBudget::NormalEnabled() ? PvWorkBudget::Get(PvLimit::kRepairCalls)
                                                                          : 1000000};
  std::uint64_t certified_repair_node_limit{PvWorkBudget::NormalEnabled() ? PvWorkBudget::Get(PvLimit::kRepairNodes)
                                                                          : 3000000};
  // 予約が pv_nodes 以上だと短縮が一度も走らず、終端の合駒を認証できない手順から進めない(short1000 #482)。
  std::uint64_t certified_repair_witness_reserve{
      std::min(PvWorkBudget::Get(PvLimit::kFinalizationNodes), PvWorkBudget::Get(PvLimit::kPvNodes) / 2)};
  std::uint64_t certified_repair_certificate_limit{PvWorkBudget::ReadCapacity()};
  std::uint64_t certified_repair_proof_bytes{};
  // 完成Rを得た後は探索継続と表示の最終化を分ける。共有stopは変更しない。
  bool finalization_ready{false};
  bool finalization_due{false};
  // 完成規則Rとは別。検証済みの通常witnessを保持する改善にも再構築時間を残す。
  bool witness_reconstruct_ready{false};
  bool witness_reconstruct_due{false};
  bool shorten_budget_active{false};
  // 段の ShortenMate を始めた節点の深さ。段の外では -1。
  int shorten_root_depth{-1};
  // 予約で止まった ShortenMate が根で出した短い提案の手数。shorten の結果には残らないので、
  // 予約時の再構築はこれを上界に先に試す(short1000 rank 572)。
  std::optional<MateLen> stopped_root_proposal;
  // 根ORのShortenMateで、選択手と同じか kRootAlternativeLenSlack 手以内だけ長い証明を持つ別の手が残った。
  // そうした別手は短縮が途中のことがあるので、選択不変でも収束とせず次の段で再短縮する。
  bool root_tied_alternative{false};
  bool certified_frontier_stage_completed{false};
  std::unordered_map<TtWitnessReadKey, TtWitnessReselectionRecord, TtWitnessReadKeyHash> tt_witness_reselection_records;
  std::unordered_map<TtWitnessNodeKey, LookupEntry, TtWitnessNodeKeyHash> tt_witness_materialized_lookups;
  std::unordered_set<CompleteChainReadKey, CompleteChainReadKeyHash> complete_chain_failures;
  /// 上の確認を試した (ANDの局面key, 打合, 捕獲, 目標手数)。同じ試行は一度だけ行う。
  std::unordered_set<std::uint64_t> capture_dependence_probes;
  /// 返却則で無駄合と読んだ (ANDの局面key, 打合) の捕獲と、玉方の局面の返却則の値。
  std::unordered_map<std::uint64_t, std::pair<Move, std::uint32_t>> retsq_futile_drops;
  /// 返却則で残しても手数を延ばさないと読んだ (ANDの局面key, 打合) の、玉方の局面の返却則の値。
  std::unordered_map<std::uint64_t, std::uint32_t> retsq_kept_drop_len;
  /// 無駄合の基準の有効応手を縮めた (ANDの局面key, 応手, 目標手数) と、その証明。保護された上界を読む経路にも使う。
  std::unordered_map<std::uint64_t, LookupEntry> valid_reply_tightened;
  /// 上の読みで縮まなかった (ANDの局面key, 応手, 目標手数)。同じ読みは一度だけ行う。
  std::unordered_set<std::uint64_t> valid_reply_tighten_failures;
  /// 局面keyごとの返却則の最短手数の読み。無駄合の基準と捕獲後の上界の締め直しで使う。読みの上限が
  /// kPvProbeLimit でない読みの尽きた段は、局面keyに上限を混ぜた key に置く。
  std::unordered_map<std::uint64_t, memo_exact::ShortestMemo> retsq_shortest;
  /// 仮想捕獲で有効合とした打合も返却則で判定するか。根の冗長な合の除去で使う。
  bool retsq_judge_virtual_valid_drops{false};
  std::uint64_t memo_exact_reads{0};
  /// 初回の ResolveMate の間だけ true。
  bool initial_resolve{false};
  /// 上の厳密探索を使うか。通常の反復が終わった後の反復だけで使う(RefinePvConstruction)。
  bool memo_exact_probe_active{false};
  /// 上の厳密探索で判定し得る打合を見つけたか。なければメモ定義の反復を省く。
  bool memo_exact_probe_undecided_drop{false};
  ShortenStageState shorten;
  ResolveMateStageState resolve;
  WitnessStageState witness;
  CertifiedRepairStageState repair;
  InterpositionStageState interposition;
  PvTraceState trace;
  MemoExactRootState memo_root;
  RefinementLoopState refinement;
};

// 完全履歴が同じか。盤面が同じでも手順や千日手判定の種類が違えば別履歴として扱う。
inline bool PvSameHistory(const Node& node, const MovesFromRoot& moves, const std::vector<std::uint8_t>& modes) {
  const auto& actual = node.MovesFromStart();
  return std::equal(actual.begin(), actual.end(), moves.begin(), moves.end()) &&
         node.RepetitionModesFromStart() == modes;
}

// 局面と完全履歴の控え。後から同じ履歴かを照合する。
struct PvHistoryQuery {
  MovesFromRoot moves;
  std::vector<std::uint8_t> modes;
  VisitHistory::Snapshot repetitions;
  PvWitnessContext context;
  std::string sfen;
  explicit PvHistoryQuery(const Node& n)
      : moves{n.MovesFromStart()},
        modes{n.RepetitionModesFromStart()},
        repetitions{n.RepetitionSnapshot()},
        context{WitnessContext(n)},
        sfen{n.Pos().sfen()} {}
  bool Matches(const Node& n) const {
    return PvSameHistory(n, moves, modes) && WitnessContext(n) == context && n.Pos().sfen() == sfen &&
           n.HasRepetitionSnapshot(repetitions);
  }
};

// 実履歴付きの独立局面。探索側の履歴破損が元のPV歩行へ波及しない。
class PvPrivateHistory {
 public:
  template <typename StepFn>
  bool Initialize(const Node& source, std::atomic_uint64_t* counter, const StepFn& can_step) {
    const PvHistoryQuery query{source};
    Position scratch;
    StateInfo state;
    scratch.set(source.Pos().sfen(), &state, nullptr);
    state = *source.Pos().state();
    const auto& moves = source.MovesFromStart();
    for (std::size_t i = moves.size(); i > 0; --i) {
      if (!can_step()) {
        return false;
      }
      scratch.undo_move(moves[i - 1]);
    }
    const auto base_sfen = scratch.sfen();
    for (auto* current = scratch.state(); current; current = current->previous) {
      if (!can_step()) {
        return false;
      }
      states_.push_back(*current);
      if (states_.size() > static_cast<std::size_t>(kMaxDepthFromRoot)) {
        return false;
      }
    }
    if (states_.empty()) {
      return false;
    }
    const auto first = states_.front();
    position_.set(base_sfen, &states_.front(), nullptr);
    states_.front() = first;
    for (std::size_t i = 0; i < states_.size(); ++i) {
      states_[i].previous = i + 1 < states_.size() ? &states_[i + 1] : nullptr;
    }
    position_.set_nodes(counter);
    const auto type = moves.size() % 2 == 0 ? source.GetNodeType() : ~source.GetNodeType();
    node_ = std::make_unique<Node>(position_, type, source.ReplayBasePath(),
                                   source.GetDepth() - static_cast<Depth>(moves.size()));
    const auto& modes = source.RepetitionModesFromStart();
    for (std::size_t i = 0; i < moves.size(); ++i) {
      if (!can_step()) {
        return false;
      }
      if (modes[i] == 0) {
        node_->DoMove(moves[i]);
      } else {
        node_->DoMove<kSkipRepetitionJudge>(moves[i]);
      }
    }
    return query.Matches(*node_);
  }
  Node& Get() { return *node_; }

 private:
  Position position_;
  std::vector<StateInfo> states_;
  std::unique_ptr<Node> node_;
};

// 表示専用の短縮候補探索（SearchDisplayOnlyShortCandidates）が返す手順と駒余り。
struct DisplayLine {
  MovesFromRoot moves;
  PieceCount unused;
};

// PrepareRefinementEntry が読み書きする、ConstructPv の選択状態への参照。
struct RefinementEntryState {
  std::optional<MovesFromRoot>& last_successful_pv;
  std::optional<NodeValue>& selected_root_update;
  std::optional<MateResolution>& selected_root_result;
  bool& selected_line_validated;
  bool& selected_strict;
  std::optional<std::size_t>& initial_validated_len;
  bool& continuation_active;
};

/// 手順構築の終了の理由。`kh_pv_quality` の `exit` へは `PvExitReasonName` の名前で出す。
enum class PvExitReason : std::uint8_t {
  kNoRefinement,
  kIterationLimit,
  kRefinementGoal,
  kFinalizedBeforeDeadline,
  kFinalizationKeptValidatedFallback,
  kShortenFailedWithFallback,
  kResolveMateFailedOrBudgetWithFallback,
  kAlternativesIncomplete,
  kUnchangedSelection,
  kRepeatedFrontier,
  kPvMemoryCap,
  kYield,
  kStopWithValidated,
  kStop,
};

constexpr const char* PvExitReasonName(PvExitReason reason) {
  switch (reason) {
    case PvExitReason::kNoRefinement:
      return "no_refinement";
    case PvExitReason::kIterationLimit:
      return "iteration_limit";
    case PvExitReason::kRefinementGoal:
      return "refinement_goal";
    case PvExitReason::kFinalizedBeforeDeadline:
      return "finalized_before_deadline";
    case PvExitReason::kFinalizationKeptValidatedFallback:
      return "finalization_kept_validated_fallback";
    case PvExitReason::kShortenFailedWithFallback:
      return "shorten_failed_with_fallback";
    case PvExitReason::kResolveMateFailedOrBudgetWithFallback:
      return "resolve_mate_failed_or_budget_with_fallback";
    case PvExitReason::kAlternativesIncomplete:
      return "alternatives_incomplete";
    case PvExitReason::kUnchangedSelection:
      return "unchanged_selection";
    case PvExitReason::kRepeatedFrontier:
      return "repeated_frontier";
    case PvExitReason::kPvMemoryCap:
      return "pv_memory_cap";
    case PvExitReason::kYield:
      return "yield";
    case PvExitReason::kStopWithValidated:
      return "stop_with_validated";
    case PvExitReason::kStop:
      return "stop";
  }
  return "unknown";
}

// ConstructPv の後半（refine と最終化）が使う局所変数への参照。変数の宣言と寿命は呼び出し元に残す。
struct ConstructPvFrame {
  Node& n;
  const PvConstructionRequest& request;
  const PvConstructionOutputs& outputs;
  PvWorkBudget::Scope& work_scope;
  const bool& trace_enabled;
  PvExitReason& exit_reason;
  PvConstructionSession& session;
  std::uint64_t& display_reserved_calls;
  TimePoint& stage_start_time;
  std::uint64_t& stage_start_nodes;
  std::optional<MateResolution>& root_result;
  std::uint64_t& borrowed_reads;
  std::optional<NodeValue>& root_update;
  std::optional<MovesFromRoot>& last_successful_pv;
  std::optional<NodeValue>& selected_root_update;
  std::optional<MateResolution>& selected_root_result;
  PvNodePtr<const PvWitnessNode>& iteration_witness;
  bool& restoring_attempted;
  bool& selected_line_validated;
  bool& selected_strict;
  bool& selected_capture_terminal;
  const std::optional<std::size_t>& initial_validated_len;
  bool& strict_display_reconstruct_attempted;
  bool& continuation_active;
  std::vector<PvConstructionIterationState>& iteration_states;
  std::uint64_t& next_root_generation;
  bool& actual_progress_pending;
  bool& previous_root_unimproved;
  std::uint32_t& refinement_iterations;
  // 最終段判定に使う反復上限。既定は pv_construction_iteration_ で、根の通常工程の反復延長が増やす。
  std::uint32_t& iteration_limit;
  bool& restored_display;
};

// メモ定義の反復を始める前の選択の状態。反復で手順が縮まなければ戻す。
struct MemoExactProbeSnapshot {
  std::optional<MateResolution> root_result;
  std::optional<NodeValue> root_update;
  std::optional<MovesFromRoot> last_successful_pv;
  std::optional<NodeValue> selected_root_update;
  std::optional<MateResolution> selected_root_result;
  PvNodePtr<const PvWitnessNode> iteration_witness;
  bool selected_line_validated;
  bool selected_strict;
  bool selected_capture_terminal;
  bool restored_display;
  std::unordered_set<std::uint64_t> capture_dependent_drops;
  std::unordered_set<std::uint64_t> capture_dependence_probes;
};

enum class RefinementFlow {
  kProceed,        ///< 次の工程へ進む。
  kNextIteration,  ///< 残りの工程を省いて次の反復へ進む。
  kExit,           ///< 反復を抜ける。
};

struct RefinementIteration {
  RefinementIteration(std::uint32_t iteration_in, std::uint32_t end_iteration_in, PvConstructionIterationState state_in)
      : iteration{iteration_in},
        end_iteration{end_iteration_in},
        input_len{state_in.input_len},
        attempt_max_len{state_in.input_len},
        state{std::move(state_in)} {}

  std::uint32_t iteration;
  std::uint32_t end_iteration;
  MateLen input_len;
  MateLen attempt_max_len;
  // attempt_max_len を止まった shorten の根の提案から取ったか。
  bool stopped_root_proposal_query{false};
  PvConstructionIterationState state;
  bool candidate_witness_constructed{false};
  bool candidate_valid{false};
  bool finalizing{false};
  std::optional<MateResolution> next_root_result;
};

// 再構築した候補の評価結果。採否の反映は AdoptRefinementCandidate が行う。
struct RefinementCandidateVerdict {
  MovesFromRoot next_pv;
  bool accepted;
  bool final_stopped;
  bool line_valid;
  bool validator_checked;
  bool candidate_strict;
  bool candidate_capture_terminal;
};

inline void NoteStoppedRootProposal(PvConstructionSession& session, MateLen len) {
  if (!session.stopped_root_proposal || len < *session.stopped_root_proposal) {
    session.stopped_root_proposal = len;
  }
}

inline bool IsLocalSliceStopped(PvConstructionSession& session) {
  return (session.shorten_slice || session.shorten_pending_slice || session.stops.Has(PvStopReason::kShortenSlice) ||
          PvWorkBudget::ExtraShorten::Active()) &&
         session.ShouldStop();
}

/// TT witness 読み取りの失敗キャッシュ世代を進める。定義は search_core_pv_witness.cpp。
void AdvanceTtWitnessEpoch(PvConstructionSession& session);

/// `move` 後の局面を指す TT witness のノードキーを返す。定義は search_core_pv_witness.cpp。
TtWitnessNodeKey TtWitnessChildKey(const Node& n, Move move);

}  // namespace komori::search
#endif  // KOMORI_SEARCH_CONSTRUCT_PORT_PV_CONSTRUCTION_SESSION_HPP_
