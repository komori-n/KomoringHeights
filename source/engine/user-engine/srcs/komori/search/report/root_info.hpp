#ifndef KOMORI_SEARCH_REPORT_ROOT_INFO_HPP_
#define KOMORI_SEARCH_REPORT_ROOT_INFO_HPP_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "komori/common/inline_stack.hpp"
#include "komori/common/span.hpp"
#include "komori/tt/search_result.hpp"

namespace komori::search {
using RootMoveIndex = std::uint32_t;

/// 合法性・停止・receiptを検査済みの根候補に、同手数監査の条件を適用する。
inline bool RootPvAuditAllows(const MovesFromRoot& candidate,
                              std::size_t old_size,
                              bool strict_candidate,
                              bool valid_receipt,
                              const MovesFromRoot& audited) {
  if (candidate.empty() || candidate.size() > old_size) {
    return false;
  }
  if (candidate.size() < old_size || valid_receipt) {
    return true;
  }
  return strict_candidate && audited.size() == candidate.size() &&
         std::equal(candidate.begin(), candidate.end(), audited.begin());
}

/// 根の候補手 1 つ分の PV・探索深さ・探索結果を保持する。
/// `Freeze()` 呼び出し後は、保持する PV と探索結果を更新しない。
class RootMoveInfo {
 public:
  /// 探索が止まった境界での保存と復元に使うスナップショット。
  struct Snapshot {
    bool frozen{};
    Depth depth{};
    Depth sel_depth{};
    std::vector<Move> pv{MOVE_NONE};
    std::optional<tt::SearchResult> result;
  };

  explicit RootMoveInfo(Move move) { Reset(move); }

  /// 新しい探索向けに状態を初期化する。PV の確保済み容量は維持する。
  void Reset(Move move) {
    frozen_ = false;
    depth_ = 0;
    sel_depth_ = 0;
    result_.reset();

    EnsureCapacity(pv_, 1);
    pv_.clear();
    pv_.push_back(move);
  }

  std::optional<tt::SearchResult> GetResult() const { return result_; }

  Snapshot ToSnapshot() const { return {frozen_, depth_, sel_depth_, pv_, result_}; }

  /// `ToSnapshot()` の状態へ戻す。値の範囲は呼び出し側が検査する。
  void Restore(const Snapshot& snapshot) {
    frozen_ = snapshot.frozen;
    depth_ = snapshot.depth;
    sel_depth_ = snapshot.sel_depth;
    pv_ = snapshot.pv;
    result_ = snapshot.result;
  }

  bool IsFrozen() const { return frozen_; }
  Depth GetDepth() const { return depth_; }
  Depth GetSeldepth() const { return sel_depth_; }
  Move FirstMove() const { return pv_.front(); }
  const std::vector<Move>& GetPV() const { return pv_; }

  void Visit(Depth depth) {
    depth_ = depth;
    sel_depth_ = std::max(depth_, sel_depth_);
  }

  /// 根の指し手を `depth=1` として現在深さの PV を更新する。frozen 時と `depth <= 0` は何もしない。
  FORCE_INLINE void UpdatePv(Move move, Depth depth) {
    if (frozen_ || depth <= 0) {
      return;
    }

    const auto new_pv_len = static_cast<std::size_t>(depth);
    EnsureCapacity(pv_, new_pv_len);
    pv_.resize(new_pv_len);
    pv_.back() = move;
  }

  /// 非連続な探索入口から現在のPV全体を同期する。
  void SyncPv(MovesFromRootView pv) {
    if (frozen_) {
      return;
    }

    EnsureCapacity(pv_, pv.size());
    pv_.resize(pv.size());
    for (std::uint32_t i = 0; i < pv.size(); ++i) {
      pv_[i] = pv[i];
    }
  }

  void Freeze(MovesFromRootView pv, const tt::SearchResult& result) {
    frozen_ = true;
    EnsureCapacity(pv_, pv.size());
    pv_.resize(pv.size());
    for (std::uint32_t i = 0; i < pv.size(); ++i) {
      pv_[i] = pv[i];
    }
    result_ = result;
  }

  void UpdateResult(const tt::SearchResult& result) {
    if (!frozen_) {
      result_ = result;
    }
  }

 private:
  /// PV の伸長時に allocation が連続しないよう、確保容量を幾何級数的に増やす。
  static void EnsureCapacity(std::vector<Move>& moves, std::size_t required_size) {
    if (required_size <= moves.capacity()) {
      return;
    }

    constexpr std::size_t kInitialCapacity = 8;
    const std::size_t next_capacity = std::max(
        required_size, std::min<std::size_t>(kMaxDepthFromRoot, std::max(kInitialCapacity, moves.capacity() * 2)));
    moves.reserve(next_capacity);
  }

  bool frozen_{};
  Depth depth_{};
  Depth sel_depth_{};
  std::vector<Move> pv_;
  std::optional<tt::SearchResult> result_;
};

/// 根の各候補手の `RootMoveInfo` を管理するコンテナ。スレッドセーフではない。
class RootMoves {
 public:
  /// 先頭から `Size()` 個の有効な候補手だけを写す。
  struct Snapshot {
    std::vector<RootMoveInfo::Snapshot> moves;
  };

  Snapshot ToSnapshot() const {
    Snapshot snapshot;
    snapshot.moves.reserve(active_size_);
    for (std::uint32_t i = 0; i < active_size_; ++i) {
      snapshot.moves.push_back(root_moves_[i].ToSnapshot());
    }
    return snapshot;
  }

  /// `ToSnapshot()` の状態へ戻す。候補手の数と値の範囲は呼び出し側が検査する。
  void Restore(const Snapshot& snapshot) {
    root_moves_.clear();
    for (const auto& move : snapshot.moves) {
      root_moves_.emplace_back(MOVE_NONE).Restore(move);
    }
    active_size_ = static_cast<std::uint32_t>(snapshot.moves.size());
  }

  void NewSearch(Span<const ExtMove> moves) {
    root_moves_.reserve(std::max(root_moves_.capacity(), moves.size()));
    for (std::size_t i = 0; i < moves.size(); ++i) {
      if (i < root_moves_.size()) {
        root_moves_[i].Reset(moves[i].move);
      } else {
        root_moves_.emplace_back(moves[i].move);
      }
    }
    active_size_ = static_cast<std::uint32_t>(moves.size());
  }

  RootMoveInfo& operator[](RootMoveIndex index) { return root_moves_[index]; }
  const RootMoveInfo& operator[](RootMoveIndex index) const { return root_moves_[index]; }

  [[nodiscard]] std::optional<RootMoveIndex> GetIndex(Move move) const {
    for (RootMoveIndex i = 0; i < active_size_; ++i) {
      if (root_moves_[i].FirstMove() == move) {
        return i;
      }
    }
    return std::nullopt;
  }

  std::uint32_t Size() const { return active_size_; }

  void RemoveMoves(Span<const Move> moves) {
    RootMoveIndex output = 0;
    for (RootMoveIndex i = 0; i < active_size_; ++i) {
      if (std::find(moves.begin(), moves.end(), root_moves_[i].FirstMove()) != moves.end()) {
        continue;
      }
      if (output != i) {
        std::swap(root_moves_[output], root_moves_[i]);
      }
      ++output;
    }
    active_size_ = output;
  }

  auto begin() { return root_moves_.begin(); }
  auto begin() const { return root_moves_.begin(); }
  auto end() { return root_moves_.begin() + active_size_; }
  auto end() const { return root_moves_.begin() + active_size_; }

 private:
  std::vector<RootMoveInfo> root_moves_;
  std::uint32_t active_size_{};
};

static_assert(sizeof(RootMoves) <= 64, "RootMoves は PV 領域をインライン保持しないこと");
}  // namespace komori::search

#endif  // KOMORI_SEARCH_REPORT_ROOT_INFO_HPP_
