/**
 * @brief PV証明書・witness・修復frontierの型。
 */
#ifndef KOMORI_SEARCH_PV_TYPES_CERTIFICATE_HPP_
#define KOMORI_SEARCH_PV_TYPES_CERTIFICATE_HPP_

#include <array>
#include <atomic>
#include <bitset>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string_view>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "komori/common/inline_stack.hpp"
#include "komori/common/span.hpp"
#include "komori/search/pv/budget/memory_budget.hpp"
#include "komori/search/pv/types/fwd.hpp"
#include "komori/search/pv/types/request_and_value.hpp"
#include "komori/search/pv/types/witness_context.hpp"
#include "komori/tt/transposition_table.hpp"

namespace komori::search {

// 通常producerはnext/repairを完成させてからconst側へ公開し、mutable所有者を外へ残さない。
// 線形witnessの不変生成順は、全AND証明の完成や任意入力graphの非循環を保証するものではない。
struct PvCanonicalHOwner;
struct PvCanonicalWOwner;
struct PvCanonicalAccess;

// 完成poolと汎用mutable入力を同じ公開viewで読む。stateは独立した40Bを保持する。
struct PvWitnessNode {
  PvCompletedState state;
  PvWitnessNode() = default;
  PvWitnessNode(PvCompletedState value,
                PvNodePtr<const PvWitnessNode> next,
                std::shared_ptr<const PvSelectionRepair> repair);
  PvWitnessNode(const PvWitnessNode& value);
  PvWitnessNode& operator=(const PvWitnessNode& value);
  ~PvWitnessNode();
  const PvWitnessContext Context() const { return state.Context(); }
  const PvCompletedUpdate Update() const { return state.Update(); }
  Move GetMove() const { return state.GetMove(); }
  void SetMove(Move value) {
    assert(!IsPooled());
    state.SetMove(value);
  }
  PvNodeBorrow<const PvWitnessNode> Next() const;
  const std::shared_ptr<const PvSelectionRepair>& Repair() const;
  bool SetNext(PvNodePtr<const PvWitnessNode> value);
  bool SetRepair(std::shared_ptr<const PvSelectionRepair> value);
  bool IsPooled() const { return links_ && !(links_ & 1U); }
  bool PvMemoryReady() const;

 private:
  friend struct PvCanonicalAccess;
  friend struct PvCanonicalWOwner;
  struct RawLinks;
  std::uintptr_t links_{};
  std::uint32_t next_id_{UINT32_MAX}, repair_id_{UINT32_MAX};
};

class PvProofCertificateNode {
 public:
  using Edge = std::pair<Move, PvNodePtr<const PvProofCertificateNode>>;
  using BorrowEdge = std::pair<Move, PvNodeBorrow<const PvProofCertificateNode>>;
  class ChildView {
    friend class PvProofCertificateNode;
    const void* data_{};
    PvNodeOwner* owner_{};
    std::size_t size_{};
    ChildView(const void* data, PvNodeOwner* owner, std::size_t size) : data_{data}, owner_{owner}, size_{size} {}

   public:
    class Iterator {
      const void* data_{};
      PvNodeOwner* owner_{};
      std::size_t index_{}, size_{};
      mutable BorrowEdge cached_{};
      mutable bool ready_{};

     public:
      using iterator_category = std::random_access_iterator_tag;
      using value_type = BorrowEdge;
      using difference_type = std::ptrdiff_t;
      using reference = const BorrowEdge&;
      using pointer = const BorrowEdge*;
      Iterator() = default;
      Iterator(const ChildView* view, std::size_t index)
          : data_{view->data_}, owner_{view->owner_}, index_{index}, size_{view->size_} {}
      reference operator*() const {
        if (!ready_) {
          cached_ = ChildView{data_, owner_, size_}[index_];
          ready_ = true;
        }
        return cached_;
      }
      pointer operator->() const { return &**this; }
      Iterator& operator++() {
        ++index_;
        ready_ = false;
        return *this;
      }
      Iterator operator++(int) {
        auto old = *this;
        ++*this;
        return old;
      }
      Iterator& operator--() {
        --index_;
        ready_ = false;
        return *this;
      }
      Iterator operator--(int) {
        auto old = *this;
        --*this;
        return old;
      }
      Iterator& operator+=(difference_type n) {
        index_ += n;
        ready_ = false;
        return *this;
      }
      Iterator& operator-=(difference_type n) { return *this += -n; }
      Iterator operator+(difference_type n) const {
        auto copy = *this;
        return copy += n;
      }
      Iterator operator-(difference_type n) const {
        auto copy = *this;
        return copy -= n;
      }
      difference_type operator-(const Iterator& other) const {
        assert(data_ == other.data_ && owner_ == other.owner_);
        return static_cast<difference_type>(index_) - static_cast<difference_type>(other.index_);
      }
      value_type operator[](difference_type n) const { return *(*this + n); }
      bool operator==(const Iterator& other) const {
        return data_ == other.data_ && owner_ == other.owner_ && index_ == other.index_;
      }
      bool operator!=(const Iterator& other) const { return !(*this == other); }
      bool operator<(const Iterator& other) const { return (*this - other) < 0; }
      bool operator>(const Iterator& other) const { return other < *this; }
      bool operator<=(const Iterator& other) const { return !(*this > other); }
      bool operator>=(const Iterator& other) const { return !(*this < other); }
    };
    ChildView() = default;
    ChildView(const Edge* data, std::size_t size) : data_{data}, size_{size} {}
    Iterator begin() const { return {this, 0}; }
    Iterator end() const { return {this, size_}; }
    const void* data() const { return data_; }
    std::size_t size() const { return size_; }
    bool empty() const { return size_ == 0; }
    BorrowEdge operator[](std::size_t index) const;
    BorrowEdge front() const { return (*this)[0]; }
    BorrowEdge back() const { return (*this)[size_ - 1]; }
  };
  PvProofCertificateNode() = default;
  PvProofCertificateNode(PvCompletedState state,
                         std::vector<Edge> children,
                         PvNodePtr<const PvWitnessNode> witness,
                         std::uint64_t count);
  PvProofCertificateNode(const PvProofCertificateNode& value);
  PvProofCertificateNode(PvProofCertificateNode&& value) noexcept;
  PvProofCertificateNode& operator=(PvProofCertificateNode value);
  ~PvProofCertificateNode();
  const PvWitnessContext Context() const;
  const PvCompletedUpdate Update() const;
  Move Selected() const;
  PvNodeBorrow<const PvWitnessNode> Witness() const;
  ChildView Children() const;
  std::uint64_t NodeCount() const;
  std::uint64_t ChildCapacityBytes() const;
  std::uint64_t RetainedBytes() const;
  bool IsPooled() const { return payload_ && !(payload_ & 1U); }
  bool PvMemoryReady() const;

 private:
  friend struct PvCanonicalAccess;
  friend struct PvCanonicalHOwner;
  struct RawSnapshot;
  std::uintptr_t payload_{};
  const PvCompletedState* State() const;
  std::vector<Edge> CopyChildren() const;
};

/// 通常比較後に採用したwitness上だけで追加repairを許可する。証明認証器ではない。
struct PvSelectedRepairFrontier {
  PvNodePtr<const PvWitnessNode> selected;
  bool deferred{false};
  // 同じ採用ownerの有限反復だけで、unknown子の祖先を専有探索し直す配分を控える。
  // 反証・下界ではない。通常比較と別履歴・子孫は引き続き処理する。
  PvNodePtr<const PvWitnessNode> unresolved_owner;
  MovesFromRoot unresolved_private_history;

  // 数値提案は証拠やownerに昇格せず、通常比較後の同実履歴への探索ヒントとしてだけ保持する。
  struct OrProposal {
    PvWitnessContext context;
    MovesFromRoot history;
    Move move;
    MateLen max_len;
  };
  std::vector<OrProposal> or_proposals;

  // Findの索引。selectedの(pointer, ticket)が変わったときだけ作り直す。
  mutable std::map<PvWitnessContext, const PvWitnessNode*> find_index_;
  mutable const PvWitnessNode* find_root_{nullptr};
  mutable std::uint64_t find_ticket_{0};

  void RememberOrProposal(const PvWitnessNode& expected, const MovesFromRoot& history, Move move, MateLen max_len) {
    if (max_len <= MateLen::Zero() || max_len >= expected.Update().len || max_len >= MateLen::MaxLen()) {
      return;
    }
    for (auto& proposal : or_proposals) {
      if (proposal.context == expected.Context() &&
          std::equal(proposal.history.begin(), proposal.history.end(), history.begin(), history.end()) &&
          proposal.move == move) {
        proposal.max_len = std::min(proposal.max_len, max_len);
        if (!selected) {
          deferred = true;
        }
        return;
      }
    }
    if (or_proposals.size() >= kMaxDepthFromRoot) {
      return;
    }
    or_proposals.push_back({expected.Context(), history, move, max_len});
    if (!selected) {
      deferred = true;
    }
  }
  bool MatchesOrProposal(const OrProposal& proposal,
                         const PvWitnessNode* expected,
                         const MovesFromRoot& history) const {
    return expected && Find(proposal.context) == expected &&
           std::equal(proposal.history.begin(), proposal.history.end(), history.begin(), history.end()) &&
           proposal.max_len < expected->Update().len;
  }

  // 固定長の所有履歴を複製せず、実長snapshotの読み取り専用viewでも同じ契約を検査する。
  bool MatchesOrProposal(const OrProposal& proposal, const PvWitnessNode* expected, Span<const Move> history) const {
    return expected && Find(proposal.context) == expected &&
           std::equal(proposal.history.begin(), proposal.history.end(), history.begin(), history.end()) &&
           proposal.max_len < expected->Update().len;
  }

  void Begin(PvNodePtr<const PvWitnessNode> frontier) {
    selected = std::move(frontier);
    find_root_ = nullptr;  // 同じnodeを選び直したときもFindの索引を作り直す。
    deferred = false;
    unresolved_owner.reset();
    unresolved_private_history = MovesFromRoot{};
  }
  void RecordUnknownPrivate(const PvWitnessNode* expected, const MovesFromRoot& history) {
    if (selected && Allows(expected)) {
      unresolved_owner = selected;
      unresolved_private_history = history;
    }
  }
  bool DeferPrivateAncestor(const MovesFromRoot& history) const {
    return selected && unresolved_owner == selected && history.size() < unresolved_private_history.size() &&
           std::equal(history.begin(), history.end(), unresolved_private_history.begin());
  }
  bool DeferForcedAncestor(const MovesFromRoot& history, Move forced) const {
    return DeferPrivateAncestor(history) && forced == unresolved_private_history[history.size()];
  }
  const PvWitnessNode* Expected(const PvNodePtr<const PvWitnessNode>& ordinary_frontier) const {
    return selected ? selected.get() : ordinary_frontier.get();
  }
  /// selectedの鎖で最初にcontextが一致するnodeを返す。鎖は不変なので、selectedごとに一度だけ索引を作る。
  /// 毎回の鎖走査はnodeごとにLookupと所有権の取得/解放(mutex)を行うため、長い鎖で支配的になる。
  const PvWitnessNode* Find(const PvWitnessContext& context) const {
    if (!selected) {
      return nullptr;
    }
    if (find_root_ != selected.get() || find_ticket_ != selected.Ticket()) {
      find_index_.clear();
      for (const PvWitnessNode* item = selected.get(); item; item = item->Next().get()) {
        find_index_.emplace(item->Context(), item);  // 既存キーは上書きしない(鎖の先頭側を優先)。
      }
      find_root_ = selected.get();
      find_ticket_ = selected.Ticket();
    }
    const auto found = find_index_.find(context);
    return found == find_index_.end() ? nullptr : found->second;
  }
  bool Allows(const PvWitnessNode* expected) {
    if (!expected) {
      return false;
    }
    if (!selected) {
      deferred = true;
      return false;
    }
    for (auto item = selected; item; item = item->Next()) {
      if (item.get() == expected) {
        return true;
      }
    }
    return false;
  }
};

/// ResolveMate が確定した局面情報と、その選択を具体化した PV。
struct MateResolution {
  NodeValue update;
  PvNodePtr<const PvWitnessNode> witness;
  bool has_witness{false};
  std::shared_ptr<const PvRepairScope> repair_scope{};
  /// 祖先の AND の値に足りる手数で止めた値。最短とは限らず、witness も無い。
  bool stopped_by_ancestor_limit{false};
};

/// 通常ResolveMateの正確な選択R。H/receipt/完成鎖とは別型で、線形PVやTT数値から生成しない。
class PvOrdinaryRuleResult {
 public:
  PvOrdinaryRuleResult() = default;

 private:
  friend class CertifiedStage;
  friend class RefineStage;
  PvWitnessContext context_;
  NodeValue update_;
  PvNodePtr<const PvWitnessNode> witness_;
  std::shared_ptr<const std::uint8_t> owner_;
  PvOwnedSfen sfen_;
  PvOwnedCapacity<Move> history_;
  PvOwnedCapacity<std::uint8_t> modes_;
};

/// 線形chainとは別の、現在historyで全合法AND応手を読んだ一時certificate。
struct PvProofCertificate {
  MateResolution resolution;
  std::uint64_t reads{};
  PvNodePtr<const PvProofCertificateNode> root;
};

/// R根と元H・固定比較を所有する。SFENと全実履歴も保存し、表示品質は長さ証明と分ける。
// 完成Hの親伝播と、品質適格Rの表示候補を別の結果として返す。
enum class MateShorteningKind { kOrdinaryBound, kActualProgress, kAdmittedRule };

struct CertifiedRepairOutcome {
  std::optional<PvProofCertificate> completed_actual;
  std::optional<LookupEntry> admitted_rule;
  std::shared_ptr<const PvRuleProofNode> retained_rule;
};

struct MateShortening {
  LookupEntry entry;
  MateShorteningKind kind{MateShorteningKind::kOrdinaryBound};
};

struct OwnedPvRuleProof {
  std::shared_ptr<const PvRuleProofNode> root;
  std::string sfen;
  std::vector<Move> history;
  std::shared_ptr<const PvRestoringLoopHistory> exact_history;
  bool line_verified{}, strict{}, capture_terminal{}, quality_admitted{};
  PieceCount actual_unused{};
  std::size_t display_len{};
  std::shared_ptr<const PvCompletedOwnerReceipt> completed_owner;
};

}  // namespace komori::search

#endif  // KOMORI_SEARCH_PV_TYPES_CERTIFICATE_HPP_
