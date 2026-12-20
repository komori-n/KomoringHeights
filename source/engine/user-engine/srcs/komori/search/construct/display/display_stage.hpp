#ifndef KOMORI_SEARCH_CONSTRUCT_DISPLAY_DISPLAY_STAGE_HPP_
#define KOMORI_SEARCH_CONSTRUCT_DISPLAY_DISPLAY_STAGE_HPP_

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "komori/search/construct/interposition/interposition_stage.hpp"
#include "komori/search/construct/port/pv_core_port.hpp"
#include "komori/search/construct/port/retsq_oracle.hpp"
#include "komori/search/pv/memo_exact_solver.hpp"
#include "komori/search/pv/types/fwd.hpp"
#include "komori/search/pv/types/request_and_value.hpp"
#include "komori/shogi/node.hpp"

namespace komori::search {
/// 表示の仕上げの段。各段の関数は `DisplayStage::FinishDisplay` だけが呼ぶ。
enum class PvDisplayStage : std::uint8_t {
  kRestoringLoop,         ///< `FinalizeRestoringDisplay`
  kKeptForcedRoot,        ///< 反復の中で `kRetSqForcedRoot` が見つけて残した手順
  kRetSqForcedRoot,       ///< `SearchRetSqForcedRootDisplay`
  kPartialInterposition,  ///< `ComposePartialInterpositionDisplay`
  kReturnReservedCalls,   ///< 表示用に予約した calls を戻す。表示は確定しない
  kShortCandidates,       ///< `SearchDisplayOnlyShortCandidates`
  kLengthFirst,           ///< `TryLengthFirstPv`
  kLastSuccessful,        ///< 改善反復が選んだ手順
};

/// 表示を仕上げる点。点ごとに試す段の順は `display_stage.cpp` の `DisplayPlan` が持つ。
/// 後ろの2つは、段の中から別の段を1つだけ試す点である。
enum class PvDisplayPoint : std::uint8_t {
  kBeforeRefinement,
  kRefinementGoal,
  kAfterRefinement,
  kFinish,
  kRetSqForcedRoot,
  kShortCandidates,
};

/// `kShortCandidates` の段へ渡す探し方。既定は表の段としての呼び出し。
struct PvDisplayQuery {
  std::size_t max_len{std::numeric_limits<std::size_t>::max()};
  Move forced_root{MOVE_NONE};
};

/// 表示の仕上げの段(根の強制表示、メモ定義の反復の開始と復元、表示専用の候補探索)。詰み探索の本体は
/// `PvCorePort` だけを通して使う。
class DisplayStage {
 public:
  DisplayStage(PvCorePort& core, InterpositionStage& interposition) : core_{core}, interposition_{interposition} {}

  void SetLengthFirstEnabled(bool enabled) { enable_pv_length_first_ = enabled; }
  bool LengthFirstEnabled() const { return enable_pv_length_first_; }

  /// 打合をメモ定義で判定する反復を、いま始められるとき true。
  bool IsMemoConstructionRoot(const ConstructPvFrame& f);
  bool CanStartMemoExactProbe(const ConstructPvFrame& f);
  /// 構築の根でメモ定義の手数を調べられるとき true。未決の打合の有無は問わない。
  bool CanCheckMemoRoot(const ConstructPvFrame& f);
  /// 構築の根でメモ定義の手数を調べ、打合をメモ定義で判定する反復を足すべきなら true。
  bool NeedsMemoExactProbe(ConstructPvFrame& f);
  enum class RetSqRootRead { kShorter, kNoShorter, kUnknown };
  RetSqRootRead FindRetSqShorterRoot(ConstructPvFrame& f, int max_len);
  bool LineIsRetSqShortest(Node& n, const MovesFromRoot& line);
  /// `line` の玉方の局面のどれかで、返却則では残りの手数で詰まないと読み切れたら true。読み切れない局面が残れば
  /// 不明として false を返す。
  bool LineTooShort(Node& n, const MovesFromRoot& line);
  /// 通常の反復が止まったとき、打合をメモ定義で判定する反復を始める。始めたら true。
  bool StartMemoExactProbe(ConstructPvFrame& f,
                           std::optional<MemoExactProbeSnapshot>& snapshot,
                           std::uint32_t iteration,
                           std::uint32_t& end_iteration);
  MemoExactProbeSnapshot TakeSelectionSnapshot(const ConstructPvFrame& f);
  void RestoreSelectionSnapshot(ConstructPvFrame& f, MemoExactProbeSnapshot& snapshot);
  void RestoreUnshortenedMemoExactProbe(ConstructPvFrame& f, std::optional<MemoExactProbeSnapshot>& snapshot);
  /// メモ定義の手数へ縮まないとき、厳密探索の根の手に限ってその手数の表示候補を探す。見つけたら true。
  bool SearchRetSqForcedRootDisplay(ConstructPvFrame& f, std::optional<MovesFromRoot>& result);
  /// 根 OR `n` に `len` 手より 2 手以上短い返却則の詰みがないと読み切れたら true。
  /// 根の別の手の証明が選択手と並んでも、これが true なら反復しても根の手数は縮まない。
  bool RootHasNoShorterRetSqMate(Node& n, PvConstructionSession& session, int len);
  /// `point` の段を表の順に試す。表示を確定した段があれば、その表示を `result` へ書いて true を返す。
  bool FinishDisplay(ConstructPvFrame& f,
                     PvDisplayPoint point,
                     std::optional<MovesFromRoot>& result,
                     const PvDisplayQuery& query = {});
  // 表示の仕上げの段。`bool` を返す関数は、確定した表示を `result` へ書いたとき true を返す。
  bool ComposePartialInterpositionDisplay(ConstructPvFrame& f, std::optional<MovesFromRoot>& result);
  /// `max_len` を超える表示候補は探さない。
  bool SearchDisplayOnlyShortCandidates(ConstructPvFrame& f,
                                        std::optional<MovesFromRoot>& result,
                                        std::size_t max_len,
                                        Move forced_root);
  std::optional<MovesFromRoot> TryLengthFirstPv(const std::vector<Move>* root_baseline,
                                                MovesFromRoot* audited_root_pv,
                                                std::shared_ptr<const PvLengthFirstReceipt>* length_first,
                                                const PvValidator& validator,
                                                Node& n,
                                                PieceCount* selected_unused,
                                                PvConstructionSession& session,
                                                std::optional<MovesFromRoot>& last_successful_pv);
  bool FinalizeRestoringDisplay(bool final_restoring_loop_display,
                                std::shared_ptr<const PvOrdinaryRuleResult>* ordinary_result,
                                const PvValidator& validator,
                                Node& n,
                                PieceCount* selected_unused,
                                PvConstructionSession& session,
                                std::optional<MovesFromRoot>& last_successful_pv,
                                std::optional<NodeValue>& selected_root_update,
                                bool& restoring_attempted);

 private:
  PvCorePort& core_;
  InterpositionStage& interposition_;
  bool enable_pv_length_first_{true};
  /// 根の返却則の読みで短い詰みを見つけた探索器。続く根の強制表示が表を引き継ぎ、強制表示の後に捨てる。
  std::optional<RetSqOracle> retsq_root_solver_;
  /// メモ定義の打合の判定で手順を作り直している間か。保持した完成証拠は通常の打合の判定で作ったものなので使わない。
};
}  // namespace komori::search

#endif  // KOMORI_SEARCH_CONSTRUCT_DISPLAY_DISPLAY_STAGE_HPP_
