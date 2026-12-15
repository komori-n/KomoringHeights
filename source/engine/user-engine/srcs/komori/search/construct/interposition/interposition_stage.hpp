#ifndef KOMORI_SEARCH_CONSTRUCT_INTERPOSITION_INTERPOSITION_STAGE_HPP_
#define KOMORI_SEARCH_CONSTRUCT_INTERPOSITION_INTERPOSITION_STAGE_HPP_

#include <cstdint>
#include <optional>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "komori/search/construct/port/pv_core_port.hpp"
#include "komori/search/pv/budget/work_budget.hpp"
#include "komori/search/pv/resolve/resolve_candidate.hpp"
#include "komori/search/pv/rule/returned_mate.hpp"
#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/node.hpp"

namespace komori::search {
/// `InterpositionStage::ResolveInterpositionDetours` の結果。診断行と test で使う。
struct DetourResolveStats {
  std::uint32_t walked{0};    ///< 通常TTの証明を辿った手数
  std::uint32_t branches{0};  ///< 取られる合駒の代わりに次点の応手から辿り直した回数
  std::uint32_t targets{0};   ///< 解き直した合駒の後の局面の数
  std::uint32_t proven{0};    ///< 専有TTで通常TTより短い詰みが出た数
  std::uint32_t exported{0};  ///< 証明木を写し終えた数
  std::uint64_t stored{0};    ///< 通常TTへ書いた局面の数
  std::uint64_t nodes{0};
  std::uint64_t peak_set_bytes{0};       ///< 写しの局面集合の領域の概算の最大
  std::uint32_t set_byte_limit_hits{0};  ///< 局面集合の領域の上限で写しを打ち切った数
};

/// 合駒の分類の段(無駄合・無効合の印付けと、返却局面の詰みの読み)。詰み探索の本体は `PvCorePort` だけを通して使う。
class InterpositionStage {
 public:
  explicit InterpositionStage(PvCorePort& core) : core_{core} {}

  /// 合駒の分類の段が、手順構築の回やsessionをまたいで持つ読みの結果。
  struct InterpositionMemo {
    /// 取った駒で詰みが短くなると確かめた (ANDの局面key, 打合,
    /// 捕獲)。局面だけで決まるので、根の絞り込みなど別のsessionとも共有する。
    std::unordered_set<std::uint64_t> capture_dependent_drops;
    /// メモ定義の厳密探索の (捕獲後の手数, 取り駒を返した局面の手数)。手順構築の回をまたいで同じ打合を解き直さない。
    std::unordered_map<std::uint64_t, std::pair<int, int>> memo_exact_probe_cache;
    std::unordered_map<std::uint64_t, bool> memo_refutes_captured_mate_cache;
    std::unordered_map<std::uint64_t, bool> captured_piece_shortens_mate_cache;
    std::uint64_t captured_piece_shortens_mate_reads{0};
    std::uint64_t memo_refutes_captured_mate_reads{0};
    std::unordered_map<std::uint64_t, bool> memo_confirms_returned_proof_cache;
    std::uint64_t memo_confirms_returned_proof_reads{0};
  };
  InterpositionMemo& Memo() { return memo_; }

  /// `defense` を `capture` で取り、取った駒を攻方持駒から除いた局面を `max_len` 手以内で有限探索する。
  /// 詰みがあれば TT へ残し true（既存の長い証明や打切り時は短縮で探索）。
  /// `proven_len` には、上限を超えた証明も含めて、返した局面で得た証明の最短の手数を入れる。
  bool ReadReturnedMateAs(detail::ReturnedMateKind<ReturnedMateRead::kCaptureFree>,
                          Node& n,
                          Move defense,
                          Move capture,
                          MateLen max_len,
                          PvConstructionSession& session,
                          std::optional<MateLen>* proven_len = nullptr);
  /// `drop` を `capture` で取った局面が、取り駒を返した局面のメモ定義の手数(`max_len` 以下)で詰まず、
  /// 打合以外の応手がどれもその手数より短く詰むと読み切れれば true。
  bool ReadReturnedMateAs(detail::ReturnedMateKind<ReturnedMateRead::kMemoRefutesCaptured>,
                          Node& n,
                          Move drop,
                          Move capture,
                          MateLen max_len);
  /// 打合 `drop` を最短に詰む捕獲(`max_len` 手以内)のどれでも、取り駒を返すと同じ手数で詰まないと読み切れれば true。
  /// メモ定義では T(P) < T(P返却) なので有効合である。
  bool CapturedPieceShortensMate(Node& n, Move drop, MateLen max_len);
  /// `drop` を `capture` で取った局面が、メモ定義で `len` 手以内に詰むと読めれば true。
  bool ReadReturnedMateAs(detail::ReturnedMateKind<ReturnedMateRead::kMemoConfirmsProof>,
                          Node& n,
                          Move drop,
                          Move capture,
                          MateLen len);
  /// `drop` を `capture` で取り、取った駒を返した局面で使える詰みの TT entry を消す。
  void InvalidateReturnedProof(Node& n, Move drop, Move capture);
  /// 打合 `drop` を王手で取る手それぞれについて `ReturnedMateRead::kCaptureFree` で読む。`first_capture`
  /// があれば先に調べる。 どれかで詰みが見つかれば true。捕獲後の上界がTTに無い打合や、上界が除外に足りない打合に使う。
  bool ReadReturnedMateAs(detail::ReturnedMateKind<ReturnedMateRead::kAnyCaptureFree>,
                          Node& n,
                          Move drop,
                          std::optional<Move> first_capture,
                          MateLen max_len,
                          PvConstructionSession& session);
  /// 王手駒の仮想捕獲で無効合を決める打合 `drop` について、王手駒で取り駒を返した局面を `max_len`
  /// 手以内で有限探索する。 詰みが見つかれば true。見つけた詰みはTTに残り、MarkInvalidInterpositions
  /// の仮想捕獲の判定に使われる。
  bool ReadReturnedMateAs(detail::ReturnedMateKind<ReturnedMateRead::kVirtualCaptureFree>,
                          Node& n,
                          Move drop,
                          MateLen max_len,
                          PvConstructionSession& session);

  /// 分類probeを行うAND(`on_pv`)で、無効合の印が付いた打合のうち、取った駒が詰みを短くするものを探す。
  /// 捕獲後の局面を全応手で詰ませる手数以内に、取り駒を返した局面が合駒を省いても、またはメモ定義でも
  /// 詰まない打合を記録し、記録があれば true。`include_merged` なら合流の印の付いた打合も調べる。
  bool ProbeCaptureDependentDrops(Node& n,
                                  const std::vector<ResolveCandidate>& all_candidates,
                                  bool on_pv,
                                  PvConstructionSession& session,
                                  bool include_merged = false);
  struct MemoDropJudgment {
    bool valid{false};
    bool invalid_len_shortened{false};
  };
  /// 打合の後の局面 `n` で、`to` の駒を取る手をメモ定義の厳密探索で `upper` 手以内に解いて打合を判定する。
  /// 判定した手数は session に記録する。読みの上限で決まらなければ両方 false を返す。
  MemoDropJudgment JudgeDropByMemoDefinition(Node& n,
                                             std::uint64_t key,
                                             Square to,
                                             PieceType captured,
                                             int upper,
                                             PvConstructionSession& session);
  /// 仮想捕獲で有効合とした打合 `drop` を、捕獲後の詰みを根からの地平まで探すメモ定義の厳密探索で判定し直す。
  /// 無効合なら捕獲と捕獲後の手数を session に記録して true を返す。
  bool JudgeVirtualValidDropByMemoDefinition(Node& n, Move drop, PvConstructionSession& session);
  /// 打合以外の応手のうち TT で詰む手について、メモ定義の詰み手数の最大+1。厳密探索で求めた手がなければ nullopt。
  std::optional<int> MemoNonDropReplyLen(Node& n,
                                         const std::vector<ResolveCandidate>& candidates,
                                         PvConstructionSession& session);
  /// 打合の後の局面 `n` で `capture` を指し、取り駒を返した局面がメモ定義で `cap` 手以内に詰めばその手数を返す。
  std::optional<int> ReadReturnedMateAs(detail::ReturnedMateKind<ReturnedMateRead::kMemoLen>,
                                        Node& n,
                                        Move capture,
                                        PieceType captured,
                                        int cap,
                                        PvConstructionSession& session);
  /// 打合の後の局面 `n` で `capture` を指し、取り駒を返した局面がメモ定義で `len` 手以内に詰まないと
  /// 読み切れれば true。
  bool ReadReturnedMateAs(detail::ReturnedMateKind<ReturnedMateRead::kMemoExceeds>,
                          Node& n,
                          Move capture,
                          PieceType captured,
                          int len,
                          PvConstructionSession& session);
  /// ProbeVirtualCaptureDrops と ProbeCaptureDependentDrops を両方行い、どちらかが true なら true。
  bool ProbeInterpositionDrops(Node& n,
                               const std::vector<ResolveCandidate>& candidates,
                               const std::vector<ResolveCandidate>& all_candidates,
                               bool on_pv,
                               PvConstructionSession& session);

  /// `n` から通常TTの証明を辿り、合駒を取って戻る長い迂回（`IsInterpositionDetour`）の合駒の後を専有の空TTで解き、
  /// 通常TTより短い詰みなら証明木を通常TTへ写す。局面数は `detour_nodes` と `detour_session_nodes` までで、
  /// `pv_nodes` には数えない。手順構築が手順の entry を保護する前に呼ぶ。
  DetourResolveStats ResolveInterpositionDetours(Node& n);
  /// `n`（合駒の後のOR）を専有の空TTで `budget` の枠内で解き、通常TTより短ければ証明木を通常TTへ写す。
  void ResolveDetourAfterInterposition(Node& n, PvWorkBudget::Share& budget, DetourResolveStats& stats);

  /// 合駒を取り返した仮想局面の証明手数を返す。
  std::optional<MateLen> ReadReturnedMateAs(detail::ReturnedMateKind<ReturnedMateRead::kVirtualBlockerLen>,
                                            Node& n,
                                            Move drop,
                                            MateLen max_len,
                                            PvConstructionSession& session,
                                            Move* selected_capture = nullptr);

  std::optional<MateLen> ReadReturnedMateAs(detail::ReturnedMateKind<ReturnedMateRead::kVirtualBlockerVariantLen>,
                                            Node& n,
                                            Square capturer_sq,
                                            Square dest,
                                            bool promote,
                                            PieceType dropped_piece,
                                            MateLen max_len,
                                            PvConstructionSession& session);
  /// 捕獲後の局面で打った駒を返した局面が max_len 手以内に詰むかを、TTを使わず全応手で調べる。
  std::optional<MateLen> ReturnedMateWithinByFullWidth(Node& n,
                                                       PieceType dropped_piece,
                                                       MateLen max_len,
                                                       PvConstructionSession& session);

  void MarkInvalidInterpositions(Node& n, std::vector<ResolveCandidate>& candidates, PvConstructionSession& session);

  /// 飛び駒の王手に対する打合のうち、取られた後の局面が元の応手手順へ合流するものを印付ける(T1)。
  void MarkMergeInterpositions(Node& n,
                               std::vector<ResolveCandidate>& candidates,
                               const std::vector<std::tuple<std::size_t, Square, int>>& drop_blocks,
                               PvConstructionSession& session);
  std::vector<Move> FindInferredDropSkips(Node& n,
                                          const std::vector<ResolveCandidate>& candidates,
                                          PvConstructionSession& session);

  bool UpdateVirtualBlockerCaptureMateLen(Node& n,
                                          Square capturer_sq,
                                          Square dest,
                                          PieceType dropped_piece,
                                          MateLen max_len,
                                          PvConstructionSession& session,
                                          std::optional<MateLen>& shortest_len,
                                          Move* selected_capture);

 private:
  PvCorePort& core_;
  InterpositionMemo memo_;
};
}  // namespace komori::search

#endif  // KOMORI_SEARCH_CONSTRUCT_INTERPOSITION_INTERPOSITION_STAGE_HPP_
