#ifndef KOMORI_SEARCH_ENGINE_KOMORING_HEIGHTS_ROOT_RETSQ_HPP_
#define KOMORI_SEARCH_ENGINE_KOMORING_HEIGHTS_ROOT_RETSQ_HPP_

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>

#include "komori/search/core/search_core.hpp"
#include "komori/search/engine/final_pv_validation.hpp"
#include "komori/search/monitor/search_monitor.hpp"
#include "komori/search/pv/budget/proof_limits.hpp"
#include "komori/search/pv/retsq_dfpn.hpp"
#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/moves.hpp"
#include "komori/shogi/node.hpp"

namespace komori::search::detail {
inline constexpr const char* kRootRetSqLineExit = "root_retsq_line";
// 構築の前の短い証明の探索の予算。最初の証明が安くても短い証明は高いことがあるので、最初の証明の node 数によらない。
inline constexpr std::uint64_t kPrePvProofNodes = 24'000'000;
// 構築を始めた後に短い証明を探す予算を、最初の証明の node 数の何倍にするか。
inline constexpr std::uint32_t kShorterProofNodeFactor = 4;
// 読みを切ったとき、根の PV の改善の前に短い証明を探す予算の上限。探索は総枠を使うので、見つからないと
// 改善が総枠で止まる。
inline constexpr std::uint64_t kReadOffImprovementProofMaxNodes = 1'000'000;

/// `SearchMonitor::Now()` の時計での期限。
using ReadDeadline = std::chrono::steady_clock::time_point;

/// 構築の前の処理の期限。`go mate` の手順構築の期限までの残りの半分を構築に残す。期限の無い探索では max。
ReadDeadline HalfwayToPvDeadline(const SearchMonitor& monitor);

/// 根を返却則で読んだ結果。
struct RootRetSqRead {
  /// 読みが尽きたとき、最短手数の下界。
  std::optional<int> exhausted_floor;
  /// `kPvStageLimit` 以上読んで尽きたか。期限や表の予約で早く切れた読みは、決まりにくさを表さない。
  bool undecided{false};
  /// 検査を通った手順。読み切れないか検査に落ちたら空。
  std::optional<MovesFromRoot> line;
  std::string diag;
};

/// 最短手数が決まらなかった根の、証明より短く詰むと示した手順。検査に通らなければ `line` は空。
struct RootBoundLine {
  std::optional<MovesFromRoot> line;
  std::string diag;
};

/// 玉方の根が決まった手数以内に詰むかを読んだ結果。
struct RootFloorRead {
  std::optional<int> floor;  ///< 最短手数の下界。その手数以内に詰むなら 0、読みが尽きたら空
  Move reply{MOVE_NONE};     ///< 下界を示した応手。分からなければ MOVE_NONE
  std::string diag;
};

/// 根を返却則で読む df-pn。最初の証明の直後と、短い証明の探索の後の 2 回に分けて、同じ表で読む。
class RootDfpnRead {
 public:
  RootDfpnRead(SearchCore& core, const RootDfpnReads& limits);

  /// `proof_len` 手の証明がある根 `n` を `deadline` まで読む。
  RootRetSqRead Read(Node& n, int proof_len, ReadDeadline deadline);
  /// `Read` が尽きる前に、最後の証明より短い手数で詰むと示した根 `n` から、その手数の手順を取り出す。取り出すものが
  /// 無ければ、記録も空にする。
  RootBoundLine ExtractBoundLine(Node& n, ReadDeadline deadline);
  /// 玉方の根 `n` が `len` 手以内に詰むかを `deadline` まで読む。`Read` とは別の読みで、上限には 1 回目のものを使う。
  RootFloorRead ReadFloor(Node& n, int len, ReadDeadline deadline);

 private:
  SearchCore& core_;
  const RootDfpnReads limits_;
  memo_exact::RetSqDfpn solver_;
  memo_exact::RetSqDfpn::LengthRange range_;
  int proof_len_{0};  ///< 最後の `Read` の証明の手数
};

/// 根 `n` の `len` 手以内の詰みを `node_limit` まで探し、見つけたら true。使った node 数を `spent` へ入れる。
/// 見つからなければ、この間の書込みを TT から戻す。一定の node 数ごとに `give_up` を確かめ、真なら見つからなかった
/// ものとする。TT の取消しの区間の中で呼ぶ。
bool SearchMateOrRollback(SearchCore& core,
                          Node& n,
                          MateLen len,
                          std::uint64_t node_limit,
                          const std::function<bool()>& give_up,
                          std::uint64_t* spent);

// 実履歴を保持した独立局面で検証し、探索 node 数を変更しない。
diagnostic::FinalPvTerminal VerifyUsiMatePv(Node& root,
                                            const MovesFromRoot& pv,
                                            const std::function<bool()>& consume,
                                            std::optional<std::uint32_t>* unused = nullptr);
}  // namespace komori::search::detail

#endif  // KOMORI_SEARCH_ENGINE_KOMORING_HEIGHTS_ROOT_RETSQ_HPP_
