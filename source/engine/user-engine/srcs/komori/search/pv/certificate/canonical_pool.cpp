/// 公開 handle/getter の inline 部分へ allocator を持ち込まない。
#include "komori/search/pv/types/canonical_pool.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>

#include "komori/search/pv/budget/memory_budget.hpp"
#include "komori/search/pv/certificate/proof_certificate_factory.hpp"
#include "komori/search/pv/types/certificate.hpp"
#include "komori/search/pv/types/repair_state.hpp"
#include "komori/search/pv/types/request_and_value.hpp"

namespace komori::search {
namespace {
constexpr std::uint32_t kPvNoId = UINT32_MAX;
constexpr std::uint32_t kPvLocalMask = (1U << 30) - 1;
constexpr std::uint32_t kPvRcLive = 0x80000000U;
constexpr std::uint32_t kPvFreeEnd = 0x7fffffffU;
constexpr std::uint64_t kPvAllocationEnvelope = 96;
[[noreturn]] void PvPoolInvariant() {
  std::abort();
}
void PvPoolRequire(bool condition) {
  if (!condition) {
    PvPoolInvariant();
  }
}

struct PvCompactEdge {
  Move move;
  std::uint32_t child;
};
struct PvEdgeBlock {
  std::uint32_t size, capacity;
  PvCompactEdge* Data() { return reinterpret_cast<PvCompactEdge*>(this + 1); }
  const PvCompactEdge* Data() const { return reinterpret_cast<const PvCompactEdge*>(this + 1); }
  std::uint64_t Bytes() const { return sizeof(PvEdgeBlock) + capacity * sizeof(PvCompactEdge) + kPvAllocationEnvelope; }
};
struct PvPooledTerminal : PvProofCertificateNode {
  PvCompletedState value;
};
struct PvPooledSingle : PvProofCertificateNode {
  std::uint64_t count;
  const PvWitnessNode* witness;
  std::uint32_t witness_id;
  PvCompactEdge child;
};
struct PvPooledMulti : PvProofCertificateNode {
  std::uint64_t count;
  const PvWitnessNode* witness;
  std::uint32_t witness_id;
  PvEdgeBlock* children;
};
struct PvPooledRepair {
  std::shared_ptr<const PvSelectionRepair> value;
};
static_assert(sizeof(PvCompactEdge) == 8);
// タグ付きpointerのheaderと、ABIのpointer幅・uint64 alignmentに応じたcompact配置を固定する。
static_assert(sizeof(PvProofCertificateNode) == sizeof(std::uintptr_t));
static_assert(sizeof(PvCompletedState) == 40);
static_assert(sizeof(PvPooledTerminal) == (alignof(std::uint64_t) == 8 ? 48 : 44));
static_assert(sizeof(PvPooledSingle) == (sizeof(void*) == 8 ? 40 : (alignof(std::uint64_t) == 8 ? 32 : 28)));
static_assert(sizeof(PvPooledMulti) == (sizeof(void*) == 8 ? 40 : (alignof(std::uint64_t) == 8 ? 32 : 24)));
static_assert(sizeof(PvWitnessNode) == (alignof(std::uint64_t) == 8 ? 56 : 52));

// 退役した証明nodeは、破棄が終わるまで本体に次のnodeとidを置く。破棄で読むwitness_id以降には重ねない。
constexpr std::size_t kPvRetiredNextOffset = 8;
constexpr std::size_t kPvRetiredIdOffset = kPvRetiredNextOffset + sizeof(PvProofCertificateNode*);
constexpr std::size_t kPvRetiredEnd = kPvRetiredIdOffset + sizeof(std::uint32_t);
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"  // 非standard-layoutだが、対象のGCC/Clangは対応する。
static_assert(kPvRetiredEnd <= offsetof(PvPooledSingle, witness_id));
static_assert(offsetof(PvPooledSingle, witness_id) < offsetof(PvPooledSingle, child));
static_assert(kPvRetiredEnd <= offsetof(PvPooledMulti, witness_id));
static_assert(offsetof(PvPooledMulti, witness_id) < offsetof(PvPooledMulti, children));
#pragma GCC diagnostic pop

template <typename T>
class PvSlotTable {
 public:
  static constexpr std::uint32_t kSlots = 1024, kPageSize = 256, kPages = 256;
  struct Slot {
    alignas(T) unsigned char data[sizeof(T)];
    std::uint32_t refs_or_next{}, generation{};
    T* Value() { return std::launder(reinterpret_cast<T*>(data)); }
  };
  struct Chunk {
    Slot slots[kSlots];
    std::uint32_t free_head{}, occupied{};
    Chunk() {
      for (unsigned i = 0; i < kSlots; ++i) {
        slots[i].refs_or_next = i + 1 < kSlots ? i + 1 : kPvFreeEnd;
      }
    }
  };
  struct Entry {
    Chunk* chunk{};
    std::uint32_t next{kPvNoId}, reserved{};
  };
  struct Page {
    Entry entries[kPageSize];
  };
  struct Reservation {
    T* pointer{};
    std::uint32_t id{}, generation{};
  };
  struct EmptyChunk {
    Chunk* pointer{};
  };
  explicit PvSlotTable(std::shared_ptr<PvMemoryBudget> budget) : budget_{std::move(budget)} {}
  ~PvSlotTable() {
    PvPoolRequire(live_ == 0 && retiring_ == 0 && chunks_ == 0);
    for (auto* page : pages_) {
      if (page) {
        delete page;
        budget_->ReleasePool(sizeof(Page) + kPvAllocationEnvelope);
      }
    }
  }
  std::uint32_t ClaimIndexLocked() {
    if (empty_ != kPvNoId) {
      const auto index = empty_;
      empty_ = At(index).next;
      return index;
    }
    return highwater_ < kPageSize * kPages ? highwater_++ : kPvNoId;
  }
  bool MissingPageLocked(std::uint32_t index) const { return !pages_[index / kPageSize]; }
  void InstallPageLocked(std::uint32_t index, Page* page) {
    PvPoolRequire(!pages_[index / kPageSize]);
    pages_[index / kPageSize] = page;
    ++page_count_;
  }
  void AbandonIndexLocked(std::uint32_t index, bool page_exists) {
    if (!page_exists) {
      PvPoolRequire(index + 1 == highwater_);
      --highwater_;
      return;
    }
    At(index).next = empty_;
    empty_ = index;
  }
  void InstallChunkLocked(std::uint32_t index, Chunk* chunk) {
    auto& e = At(index);
    PvPoolRequire(!e.chunk);
    e.chunk = chunk;
    e.next = available_;
    available_ = index;
    ++chunks_;
  }
  Reservation ReserveSlotLocked(std::uint32_t generation) {
    if (available_ == kPvNoId) {
      return {};
    }
    const auto ci = available_;
    auto& e = At(ci);
    auto& chunk = *e.chunk;
    const auto si = chunk.free_head;
    auto& slot = chunk.slots[si];
    chunk.free_head = slot.refs_or_next;
    if (chunk.free_head == kPvFreeEnd) {
      available_ = e.next;
      e.next = kPvNoId;
    }
    slot.refs_or_next = kPvRcLive | 1U;
    slot.generation = generation;
    ++chunk.occupied;
    ++live_;
    return {reinterpret_cast<T*>(slot.data), ci * kSlots + si, generation};
  }
  Slot* LiveSlotLocked(std::uint32_t id, std::uint32_t generation = 0) {
    const auto ci = id / kSlots;
    if (ci >= highwater_ || !pages_[ci / kPageSize] || !At(ci).chunk) {
      return nullptr;
    }
    auto& slot = At(ci).chunk->slots[id % kSlots];
    if (!(slot.refs_or_next & kPvRcLive) || !(slot.refs_or_next & ~kPvRcLive) ||
        (generation && slot.generation != generation)) {
      return nullptr;
    }
    return &slot;
  }
  T* DropLocked(std::uint32_t id, std::uint32_t generation = 0) {
    auto* slot = LiveSlotLocked(id, generation);
    PvPoolRequire(slot != nullptr);
    if (--slot->refs_or_next != kPvRcLive) {
      return nullptr;
    }
    --live_;
    ++retiring_;
    return slot->Value();
  }
  EmptyChunk RecycleLocked(std::uint32_t id) {
    const auto ci = id / kSlots;
    auto& e = At(ci);
    auto& chunk = *e.chunk;
    auto& slot = chunk.slots[id % kSlots];
    PvPoolRequire(slot.refs_or_next == kPvRcLive && chunk.occupied);
    --retiring_;
    --chunk.occupied;
    if (!chunk.occupied) {
      if (chunk.free_head != kPvFreeEnd) {
        UnlinkLocked(ci);
      }
      auto* detached = e.chunk;
      e.chunk = nullptr;
      e.next = empty_;
      empty_ = ci;
      --chunks_;
      ++returned_;
      return {detached};
    }
    if (chunk.free_head == kPvFreeEnd) {
      e.next = available_;
      available_ = ci;
    }
    slot.refs_or_next = chunk.free_head;
    chunk.free_head = id % kSlots;
    return {};
  }
  void AddMetricsLocked(PvCanonicalPoolMetrics& m) const {
    m.live_nodes += live_;
    m.retiring_nodes += retiring_;
    m.chunks += chunks_;
    m.returned_chunks += returned_;
    m.reserved_bytes +=
        chunks_ * (sizeof(Chunk) + kPvAllocationEnvelope) + page_count_ * (sizeof(Page) + kPvAllocationEnvelope);
  }

 private:
  std::shared_ptr<PvMemoryBudget> budget_;
  std::array<Page*, kPages> pages_{};
  std::uint32_t available_{kPvNoId}, empty_{kPvNoId}, highwater_{};
  std::uint64_t live_{}, retiring_{}, chunks_{}, returned_{}, page_count_{};
  Entry& At(std::uint32_t index) { return pages_[index / kPageSize]->entries[index % kPageSize]; }
  void UnlinkLocked(std::uint32_t index) {
    auto* link = &available_;
    while (*link != index) {
      PvPoolRequire(*link != kPvNoId);
      link = &At(*link).next;
    }
    *link = At(index).next;
  }
};

struct PvOwnerCommon : PvNodeOwner {
  std::shared_ptr<PvMemoryBudget> budget;
  const std::thread::id creator{std::this_thread::get_id()};
  mutable std::mutex mutex;
  PvCanonicalPoolMetrics counters;
  std::uint32_t generation{};
  std::uint64_t owner_bytes{};
  explicit PvOwnerCommon(std::shared_ptr<PvMemoryBudget> b, std::uint64_t bytes)
      : budget{std::move(b)}, owner_bytes{bytes} {}
  ~PvOwnerCommon() override { budget->ReleasePool(owner_bytes); }
  void CheckCreator() const {
    PvPoolRequire(creator == std::this_thread::get_id() && budget == PvMemoryBudget::Current());
  }
  template <typename T>
  typename PvSlotTable<T>::Reservation Allocate(PvSlotTable<T>& table, bool external) {
    CheckCreator();
    if (generation == UINT32_MAX) {
      budget->RejectPoolCapacity();
      return {};
    }
    const auto gen = ++generation;
    typename PvSlotTable<T>::Reservation slot;
    {
      const std::lock_guard lock{mutex};
      ++counters.allocation_locks;
      slot = table.ReserveSlotLocked(gen);
      if (slot.pointer && external) {
        ++counters.external_handles;
        budget->PoolExternal(1);
      }
    }
    if (slot.pointer) {
      return slot;
    }
    std::uint32_t index;
    bool need_page;
    {
      const std::lock_guard lock{mutex};
      ++counters.allocation_locks;
      index = table.ClaimIndexLocked();
      if (index == kPvNoId) {
        budget->RejectPoolCapacity();
        return {};
      }
      need_page = table.MissingPageLocked(index);
    }
    if (need_page) {
      if (!budget->ReservePool(sizeof(typename PvSlotTable<T>::Page) + kPvAllocationEnvelope)) {
        const std::lock_guard lock{mutex};
        ++counters.allocation_locks;
        table.AbandonIndexLocked(index, false);
        return {};
      }
      auto* page = new typename PvSlotTable<T>::Page;
      {
        const std::lock_guard lock{mutex};
        ++counters.allocation_locks;
        table.InstallPageLocked(index, page);
      }
    }
    if (!budget->ReservePool(sizeof(typename PvSlotTable<T>::Chunk) + kPvAllocationEnvelope)) {
      const std::lock_guard lock{mutex};
      ++counters.allocation_locks;
      table.AbandonIndexLocked(index, true);
      return {};
    }
    auto* chunk = new typename PvSlotTable<T>::Chunk;
    {
      const std::lock_guard lock{mutex};
      ++counters.allocation_locks;
      table.InstallChunkLocked(index, chunk);
      slot = table.ReserveSlotLocked(gen);
      if (external) {
        ++counters.external_handles;
        budget->PoolExternal(1);
      }
    }
    return slot;
  }
  template <typename T>
  void Finish(PvSlotTable<T>& table, std::uint32_t id) {
    typename PvSlotTable<T>::EmptyChunk detached;
    {
      const std::lock_guard lock{mutex};
      ++counters.recycle_locks;
      detached = table.RecycleLocked(id);
    }
    if (detached.pointer) {
      delete detached.pointer;  // payloadは既にlock外で破棄済み。
      budget->ReleasePool(sizeof(typename PvSlotTable<T>::Chunk) + kPvAllocationEnvelope);
    }
  }
  void ExternalAddLocked() {
    ++counters.external_handles;
    budget->PoolExternal(1);
  }
  void ExternalRemoveLocked() {
    PvPoolRequire(counters.external_handles != 0);
    --counters.external_handles;
    budget->PoolExternal(-1);
  }
};
}  // namespace

struct PvCanonicalAccess {
  static void Header(PvProofCertificateNode& h, PvNodeOwner* owner, unsigned kind) {
    h.payload_ = reinterpret_cast<std::uintptr_t>(owner) | kind;
  }
  static PvNodeOwner* HOwner(const PvProofCertificateNode& h) {
    return reinterpret_cast<PvNodeOwner*>(h.payload_ & ~std::uintptr_t{7});
  }
  static unsigned HKind(const PvProofCertificateNode& h) { return h.payload_ & 6U; }
  static void Header(PvWitnessNode& w, PvNodeOwner* owner, std::uint32_t next, std::uint32_t repair) {
    w.links_ = reinterpret_cast<std::uintptr_t>(owner);
    w.next_id_ = next;
    w.repair_id_ = repair;
  }
  static PvNodeOwner* WOwner(const PvWitnessNode& w) { return reinterpret_cast<PvNodeOwner*>(w.links_); }
  static std::uint32_t WNext(const PvWitnessNode& w) { return w.next_id_; }
  static std::uint32_t WRepair(const PvWitnessNode& w) { return w.repair_id_; }
  static PvNodePtr<const PvProofCertificateNode> Terminal(PvCompletedState state);
  static PvNodePtr<const PvProofCertificateNode> Single(PvCompletedState state,
                                                        PvProofCertificateNode::Edge child,
                                                        const PvNodePtr<const PvWitnessNode>& witness,
                                                        std::uint64_t count);
  static PvNodePtr<const PvProofCertificateNode> Multi(PvCompletedState state,
                                                       std::vector<PvProofCertificateNode::Edge> children,
                                                       const PvNodePtr<const PvWitnessNode>& witness,
                                                       std::uint64_t count);
};

struct PvCanonicalWOwner final : PvOwnerCommon {
  PvSlotTable<PvWitnessNode> nodes;
  PvSlotTable<PvPooledRepair> repairs;
  explicit PvCanonicalWOwner(const std::shared_ptr<PvMemoryBudget>& b)
      : PvOwnerCommon{b, sizeof(PvCanonicalWOwner) + kPvAllocationEnvelope}, nodes{b}, repairs{b} {}
  bool TryRetain(std::uint64_t ticket) override {
    const std::lock_guard lock{mutex};
    ++counters.retain_locks;
    auto* slot = nodes.LiveSlotLocked(static_cast<std::uint32_t>(ticket), ticket >> 32);
    if (!slot || (slot->refs_or_next & ~kPvRcLive) == kPvFreeEnd) {
      return false;
    }
    ++slot->refs_or_next;
    ExternalAddLocked();
    return true;
  }
  PvNodeLookup RetainInternal(std::uint32_t id) override {
    const std::lock_guard lock{mutex};
    ++counters.retain_locks;
    auto* slot = nodes.LiveSlotLocked(id);
    PvPoolRequire(slot && (slot->refs_or_next & ~kPvRcLive) != kPvFreeEnd);
    ++slot->refs_or_next;
    ExternalAddLocked();
    return {slot->Value(), (static_cast<std::uint64_t>(slot->generation) << 32) | id};
  }
  PvNodeLookup Lookup(std::uint32_t id) override {
    const std::lock_guard lock{mutex};
    ++counters.lookup_locks;
    auto* slot = nodes.LiveSlotLocked(id);
    PvPoolRequire(slot != nullptr);
    return {slot->Value(), (static_cast<std::uint64_t>(slot->generation) << 32) | id};
  }
  bool Alive(std::uint64_t ticket) override {
    const std::lock_guard lock{mutex};
    ++counters.lookup_locks;
    return nodes.LiveSlotLocked(static_cast<std::uint32_t>(ticket), ticket >> 32) != nullptr;
  }
  void Internalize(std::uint64_t ticket) override {
    const std::lock_guard lock{mutex};
    ++counters.retain_locks;
    PvPoolRequire(nodes.LiveSlotLocked(static_cast<std::uint32_t>(ticket), ticket >> 32));
    ExternalRemoveLocked();
  }
  void RetainForInternal(std::uint64_t ticket) override {
    const std::lock_guard lock{mutex};
    ++counters.retain_locks;
    auto* slot = nodes.LiveSlotLocked(static_cast<std::uint32_t>(ticket), ticket >> 32);
    PvPoolRequire(slot && (slot->refs_or_next & ~kPvRcLive) != kPvFreeEnd);
    ++slot->refs_or_next;
  }
  long UseCount(std::uint64_t ticket) override {  // NOLINT(google-runtime-int)
    const std::lock_guard lock{mutex};
    ++counters.lookup_locks;
    const auto* slot = nodes.LiveSlotLocked(static_cast<std::uint32_t>(ticket), ticket >> 32);
    return slot ? slot->refs_or_next & ~kPvRcLive : 0;
  }
  void Release(std::uint64_t ticket) override { Drop(static_cast<std::uint32_t>(ticket), ticket >> 32, true); }
  void ReleaseInternal(std::uint32_t id) {
    if (id != kPvNoId) {
      Drop(id, 0, false);
    }
  }
  const std::shared_ptr<const PvSelectionRepair>& Repair(std::uint32_t id) {
    const std::lock_guard lock{mutex};
    ++counters.lookup_locks;
    auto* slot = repairs.LiveSlotLocked(id);
    PvPoolRequire(slot != nullptr);
    return slot->Value()->value;  // Wのpinがentryを所有し、getterでコピー/RCを増やさない。
  }
  void DropRepair(std::uint32_t id) {
    if (id == kPvNoId) {
      return;
    }
    PvPooledRepair* retired;
    {
      const std::lock_guard lock{mutex};
      ++counters.release_locks;
      retired = repairs.DropLocked(id);
    }
    if (!retired) {
      return;
    }
    retired->~PvPooledRepair();  // repairの最後のdestructor/callbackはmutexの外。
    Finish(repairs, id);
  }
  PvNodePtr<const PvWitnessNode> Make(PvCompletedState state,
                                      const PvNodePtr<const PvWitnessNode>& next,
                                      std::shared_ptr<const PvSelectionRepair> repair) {
    CheckCreator();
    typename PvSlotTable<PvPooledRepair>::Reservation r;
    if (repair) {
      r = Allocate(repairs, false);
      if (!r.pointer) {
        return {};
      }
      new (r.pointer) PvPooledRepair{std::move(repair)};
    }
    const auto slot = Allocate(nodes, true);
    if (!slot.pointer) {
      if (r.pointer) {
        DropRepair(r.id);
      }
      return {};
    }
    auto* value = new (slot.pointer) PvWitnessNode;
    value->state = state;
    PvCanonicalAccess::Header(*value, this, next ? next.InternalId() : kPvNoId, r.pointer ? r.id : kPvNoId);
    if (next) {
      next.RetainForInternal(this);
    }
    return PvNodePtr<const PvWitnessNode>::Adopt(shared_from_this(), value,
                                                 (static_cast<std::uint64_t>(slot.generation) << 32) | slot.id);
  }
  PvCanonicalPoolMetrics Metrics() {
    const std::lock_guard lock{mutex};
    auto result = counters;
    result.reserved_bytes = owner_bytes;
    nodes.AddMetricsLocked(result);
    repairs.AddMetricsLocked(result);
    return result;
  }

 private:
  // NOLINTBEGIN(bugprone-multi-level-implicit-pointer-conversion)
  static void* NextRetired(const PvWitnessNode* w) {
    void* next;
    std::memcpy(&next, &w->state, sizeof(next));
    return next;
  }
  static std::uint32_t RetiredId(const PvWitnessNode* w) {
    std::uint32_t id;
    std::memcpy(&id, reinterpret_cast<const unsigned char*>(&w->state) + 8, sizeof(id));
    return id;
  }
  static void Queue(PvWitnessNode* node, std::uint32_t id, PvWitnessNode*& head) {
    std::memcpy(static_cast<void*>(&node->state), &head, sizeof(head));  // NOLINT(bugprone-sizeof-expression)
    std::memcpy(reinterpret_cast<unsigned char*>(&node->state) + 8, &id, sizeof(id));
    head = node;
  }
  // NOLINTEND(bugprone-multi-level-implicit-pointer-conversion)
  void Drop(std::uint32_t first, std::uint32_t gen, bool external) {
    PvWitnessNode* head{};
    PvWitnessNode* retired;
    {
      const std::lock_guard lock{mutex};
      ++counters.release_locks;
      if (external) {
        ExternalRemoveLocked();
      }
      retired = nodes.DropLocked(first, gen);
    }
    if (retired) {
      Queue(retired, first, head);
    }
    while (head) {
      auto* value = head;
      head = static_cast<PvWitnessNode*>(NextRetired(value));
      const auto id = RetiredId(value);
      const auto next = PvCanonicalAccess::WNext(*value);
      const auto repair = PvCanonicalAccess::WRepair(*value);
      if (next != kPvNoId) {
        {
          const std::lock_guard lock{mutex};
          ++counters.release_locks;
          retired = nodes.DropLocked(next);
        }
        if (retired) {
          Queue(retired, next, head);
        }
      }
      DropRepair(repair);
      value->~PvWitnessNode();
      Finish(nodes, id);  // destructor完了後にだけslot/空chunkを再利用へ渡す。
    }
  }
};

struct PvCanonicalHOwner final : PvOwnerCommon {
  std::shared_ptr<PvCanonicalWOwner> witnesses;
  PvSlotTable<PvPooledTerminal> terminals;
  PvSlotTable<PvPooledSingle> singles;
  PvSlotTable<PvPooledMulti> multis;
  std::atomic<std::uint64_t> edge_bytes{0};
  PvCanonicalHOwner(const std::shared_ptr<PvMemoryBudget>& b, std::shared_ptr<PvCanonicalWOwner> w)
      : PvOwnerCommon{b, sizeof(PvCanonicalHOwner) + kPvAllocationEnvelope},
        witnesses{std::move(w)},
        terminals{b},
        singles{b},
        multis{b} {}
  template <typename Fn>
  decltype(auto) Visit(std::uint32_t id, Fn&& fn) {
    if ((id >> 30) == 0) {
      return fn(terminals);
    }
    if ((id >> 30) == 1) {
      return fn(singles);
    }
    PvPoolRequire((id >> 30) == 2);
    return fn(multis);
  }
  bool TryRetain(std::uint64_t ticket) override {
    const auto id = static_cast<std::uint32_t>(ticket);
    const std::lock_guard lock{mutex};
    ++counters.retain_locks;
    return Visit(id, [&](auto& table) {
      auto* slot = table.LiveSlotLocked(id & kPvLocalMask, ticket >> 32);
      if (!slot || (slot->refs_or_next & ~kPvRcLive) == kPvFreeEnd) {
        return false;
      }
      ++slot->refs_or_next;
      ExternalAddLocked();
      return true;
    });
  }
  PvNodeLookup RetainInternal(std::uint32_t id) override {
    const std::lock_guard lock{mutex};
    ++counters.retain_locks;
    return Visit(id, [&](auto& table) -> PvNodeLookup {
      auto* slot = table.LiveSlotLocked(id & kPvLocalMask);
      PvPoolRequire(slot && (slot->refs_or_next & ~kPvRcLive) != kPvFreeEnd);
      ++slot->refs_or_next;
      ExternalAddLocked();
      return {static_cast<PvProofCertificateNode*>(slot->Value()),
              (static_cast<std::uint64_t>(slot->generation) << 32) | id};
    });
  }
  PvNodeLookup Lookup(std::uint32_t id) override {
    const std::lock_guard lock{mutex};
    ++counters.lookup_locks;
    return Visit(id, [&](auto& table) -> PvNodeLookup {
      auto* slot = table.LiveSlotLocked(id & kPvLocalMask);
      PvPoolRequire(slot != nullptr);
      return {static_cast<PvProofCertificateNode*>(slot->Value()),
              (static_cast<std::uint64_t>(slot->generation) << 32) | id};
    });
  }
  bool Alive(std::uint64_t ticket) override {
    const auto id = static_cast<std::uint32_t>(ticket);
    const std::lock_guard lock{mutex};
    ++counters.lookup_locks;
    return Visit(id, [&](auto& table) { return table.LiveSlotLocked(id & kPvLocalMask, ticket >> 32) != nullptr; });
  }
  void Internalize(std::uint64_t ticket) override {
    const auto id = static_cast<std::uint32_t>(ticket);
    const std::lock_guard lock{mutex};
    ++counters.retain_locks;
    PvPoolRequire(
        Visit(id, [&](auto& table) { return table.LiveSlotLocked(id & kPvLocalMask, ticket >> 32) != nullptr; }));
    ExternalRemoveLocked();
  }
  void RetainForInternal(std::uint64_t ticket) override {
    const auto id = static_cast<std::uint32_t>(ticket);
    const std::lock_guard lock{mutex};
    ++counters.retain_locks;
    Visit(id, [&](auto& table) {
      auto* slot = table.LiveSlotLocked(id & kPvLocalMask, ticket >> 32);
      PvPoolRequire(slot && (slot->refs_or_next & ~kPvRcLive) != kPvFreeEnd);
      ++slot->refs_or_next;
      return true;
    });
  }
  long UseCount(std::uint64_t ticket) override {  // NOLINT(google-runtime-int)
    const auto id = static_cast<std::uint32_t>(ticket);
    const std::lock_guard lock{mutex};
    ++counters.lookup_locks;
    return Visit(id, [&](auto& table) -> long {  // NOLINT(google-runtime-int)
      const auto* slot = table.LiveSlotLocked(id & kPvLocalMask, ticket >> 32);
      return slot ? slot->refs_or_next & ~kPvRcLive : 0;
    });
  }
  void Release(std::uint64_t ticket) override { Drop(static_cast<std::uint32_t>(ticket), ticket >> 32, true); }
  bool Compatible(const PvNodePtr<const PvWitnessNode>& w) const {
    return w.IsPooled() && w.OwnerIdentity() == witnesses.get();
  }
  bool Compatible(const PvNodePtr<const PvProofCertificateNode>& h) const {
    return h.IsPooled() && h.OwnerIdentity() == this;
  }
  PvNodePtr<const PvProofCertificateNode> MakeTerminal(PvCompletedState state) {
    const auto slot = Allocate(terminals, true);
    if (!slot.pointer) {
      return {};
    }
    auto* value = new (slot.pointer) PvPooledTerminal;
    value->value = state;
    PvCanonicalAccess::Header(*value, this, 0);
    return PvNodePtr<const PvProofCertificateNode>::Adopt(
        shared_from_this(), value, (static_cast<std::uint64_t>(slot.generation) << 32) | slot.id);
  }
  PvNodePtr<const PvProofCertificateNode> MakeSingle(PvProofCertificateNode::Edge child,
                                                     const PvNodePtr<const PvWitnessNode>& w,
                                                     std::uint64_t count) {
    const auto slot = Allocate(singles, true);
    if (!slot.pointer) {
      return {};
    }
    auto* value = new (slot.pointer) PvPooledSingle;
    value->count = count;
    value->witness = w.get();
    value->witness_id = w.InternalId();
    value->child = {child.first, child.second.InternalId()};
    PvCanonicalAccess::Header(*value, this, 2);
    child.second.TransferToInternal(this);
    w.RetainForInternal(witnesses.get());
    return PvNodePtr<const PvProofCertificateNode>::Adopt(
        shared_from_this(), value, (static_cast<std::uint64_t>(slot.generation) << 32) | (1U << 30) | slot.id);
  }
  PvNodePtr<const PvProofCertificateNode> MakeMulti(std::vector<PvProofCertificateNode::Edge> children,
                                                    const PvNodePtr<const PvWitnessNode>& w,
                                                    std::uint64_t count) {
    CheckCreator();
    if (children.capacity() > UINT32_MAX) {
      budget->RejectPoolCapacity();
      return {};
    }
    const auto capacity = static_cast<std::uint32_t>(children.capacity());
    const auto bytes = sizeof(PvEdgeBlock) + sizeof(PvCompactEdge) * capacity + kPvAllocationEnvelope;
    if (!budget->ReservePool(bytes)) {
      return {};
    }
    auto* block = new (::operator new(bytes - kPvAllocationEnvelope))
        PvEdgeBlock{static_cast<std::uint32_t>(children.size()), capacity};
    edge_bytes.fetch_add(bytes, std::memory_order_relaxed);
    const auto slot = Allocate(multis, true);
    if (!slot.pointer) {
      ::operator delete(block);
      edge_bytes.fetch_sub(bytes, std::memory_order_relaxed);
      budget->ReleasePool(bytes);
      return {};
    }
    auto* value = new (slot.pointer) PvPooledMulti;
    value->count = count;
    value->witness = w.get();
    value->witness_id = w.InternalId();
    value->children = block;
    PvCanonicalAccess::Header(*value, this, 4);
    for (std::uint32_t i = 0; i < children.size(); ++i) {
      new (block->Data() + i) PvCompactEdge{children[i].first, children[i].second.InternalId()};
      children[i].second.TransferToInternal(this);
    }
    w.RetainForInternal(witnesses.get());
    return PvNodePtr<const PvProofCertificateNode>::Adopt(
        shared_from_this(), value, (static_cast<std::uint64_t>(slot.generation) << 32) | (2U << 30) | slot.id);
  }
  PvCanonicalPoolMetrics Metrics() {
    const std::lock_guard lock{mutex};
    auto result = counters;
    result.reserved_bytes = owner_bytes + edge_bytes.load(std::memory_order_relaxed);
    terminals.AddMetricsLocked(result);
    singles.AddMetricsLocked(result);
    multis.AddMetricsLocked(result);
    return result;
  }

 private:
  // NOLINTBEGIN(bugprone-multi-level-implicit-pointer-conversion)
  static PvProofCertificateNode* NextRetired(const PvProofCertificateNode* value) {
    PvProofCertificateNode* next;
    std::memcpy(&next, reinterpret_cast<const unsigned char*>(value) + kPvRetiredNextOffset,
                sizeof(next));  // NOLINT(bugprone-sizeof-expression)
    return next;
  }
  static std::uint32_t RetiredId(const PvProofCertificateNode* value) {
    std::uint32_t id;
    std::memcpy(&id, reinterpret_cast<const unsigned char*>(value) + kPvRetiredIdOffset, sizeof(id));
    return id;
  }
  static void Queue(PvProofCertificateNode* value, std::uint32_t id, PvProofCertificateNode*& head) {
    std::memcpy(reinterpret_cast<unsigned char*>(value) + kPvRetiredNextOffset, &head,
                sizeof(head));  // NOLINT(bugprone-sizeof-expression)
    std::memcpy(reinterpret_cast<unsigned char*>(value) + kPvRetiredIdOffset, &id, sizeof(id));
    head = value;
  }
  // NOLINTEND(bugprone-multi-level-implicit-pointer-conversion)
  void Drop(std::uint32_t first, std::uint32_t gen, bool external) {
    PvProofCertificateNode* head{};
    auto decrement = [&](std::uint32_t id, std::uint32_t generation, bool outer) {
      PvProofCertificateNode* retired;
      {
        const std::lock_guard lock{mutex};
        ++counters.release_locks;
        if (outer) {
          ExternalRemoveLocked();
        }
        retired = Visit(id, [&](auto& table) -> PvProofCertificateNode* {
          return table.DropLocked(id & kPvLocalMask, generation);
        });
      }
      if (retired) {
        Queue(retired, id, head);
      }
    };
    decrement(first, gen, external);
    while (head) {
      auto* node = head;
      head = NextRetired(node);
      const auto id = RetiredId(node), local = id & kPvLocalMask;
      if ((id >> 30) == 0) {
        static_cast<PvPooledTerminal*>(node)->~PvPooledTerminal();
        Finish(terminals, local);
      } else if ((id >> 30) == 1) {
        auto* value = static_cast<PvPooledSingle*>(node);
        const auto wid = value->witness_id, child = value->child.child;
        decrement(child, 0, false);
        witnesses->ReleaseInternal(wid);
        value->~PvPooledSingle();
        Finish(singles, local);
      } else {
        auto* value = static_cast<PvPooledMulti*>(node);
        auto* block = value->children;
        const auto wid = value->witness_id;
        for (std::uint32_t i = 0; i < block->size; ++i) {
          decrement(block->Data()[i].child, 0, false);
        }
        witnesses->ReleaseInternal(wid);
        const auto bytes = block->Bytes();
        ::operator delete(block);
        edge_bytes.fetch_sub(bytes, std::memory_order_relaxed);
        budget->ReleasePool(bytes);
        value->~PvPooledMulti();
        Finish(multis, local);
      }
    }
  }
};

struct PvWitnessNode::RawLinks {
  PvNodePtr<const PvWitnessNode> next;
  std::shared_ptr<const PvSelectionRepair> repair;
  mutable std::shared_ptr<PvMemoryBudget> budget;
  bool Adopt() const {
    if (!budget && PvMemoryBudget::Current()) {
      const auto requested = PvMemoryBudget::Current();
      if (!requested->Reserve(sizeof(RawLinks) + kPvAllocationEnvelope)) {
        return false;
      }
      budget = requested;
    }
    return true;
  }
  ~RawLinks() {
    auto owner = std::move(budget);
    next.reset();
    repair.reset();
    if (owner) {
      owner->Release(sizeof(RawLinks) + kPvAllocationEnvelope);
    }
  }
};
PvWitnessNode::PvWitnessNode(PvCompletedState value,
                             PvNodePtr<const PvWitnessNode> next,
                             std::shared_ptr<const PvSelectionRepair> repair)
    : state{value} {
  if (next || repair) {
    links_ = reinterpret_cast<std::uintptr_t>(new RawLinks{std::move(next), std::move(repair), {}}) | 1U;
  }
}
PvWitnessNode::PvWitnessNode(const PvWitnessNode& value)
    : PvWitnessNode{value.state, static_cast<PvNodePtr<const PvWitnessNode>>(value.Next()), value.Repair()} {}
PvWitnessNode& PvWitnessNode::operator=(const PvWitnessNode& value) {
  PvPoolRequire(!IsPooled());
  if (this != &value) {
    PvWitnessNode copy{value};
    std::swap(state, copy.state);
    std::swap(links_, copy.links_);
    std::swap(next_id_, copy.next_id_);
    std::swap(repair_id_, copy.repair_id_);
  }
  return *this;
}
PvWitnessNode::~PvWitnessNode() {
  if (links_ & 1U) {
    delete reinterpret_cast<RawLinks*>(links_ & ~std::uintptr_t{1});
  }
}
PvNodeBorrow<const PvWitnessNode> PvWitnessNode::Next() const {
  if (!links_) {
    return {};
  }
  if (links_ & 1U) {
    return reinterpret_cast<const RawLinks*>(links_ & ~std::uintptr_t{1})->next.Borrow();
  }
  if (next_id_ == kPvNoId) {
    return {};
  }
  auto* owner = PvCanonicalAccess::WOwner(*this);
  const auto value = owner->Lookup(next_id_);
  return PvNodeBorrow<const PvWitnessNode>::Internal(owner, static_cast<const PvWitnessNode*>(value.pointer), next_id_);
}
const std::shared_ptr<const PvSelectionRepair>& PvWitnessNode::Repair() const {
  static const std::shared_ptr<const PvSelectionRepair> empty;
  if (!links_) {
    return empty;
  }
  if (links_ & 1U) {
    return reinterpret_cast<const RawLinks*>(links_ & ~std::uintptr_t{1})->repair;
  }
  return repair_id_ == kPvNoId ? empty
                               : static_cast<PvCanonicalWOwner*>(PvCanonicalAccess::WOwner(*this))->Repair(repair_id_);
}
bool PvWitnessNode::SetNext(PvNodePtr<const PvWitnessNode> value) {
  if (IsPooled()) {
    return false;
  }
  if (!links_) {
    if (!value) {
      return true;
    }
    auto* links = new RawLinks;
    if (!links->Adopt()) {
      delete links;
      return false;
    }
    links_ = reinterpret_cast<std::uintptr_t>(links) | 1U;
  }
  reinterpret_cast<RawLinks*>(links_ & ~std::uintptr_t{1})->next = std::move(value);
  return true;
}
bool PvWitnessNode::SetRepair(std::shared_ptr<const PvSelectionRepair> value) {
  if (IsPooled()) {
    return false;
  }
  if (!links_) {
    if (!value) {
      return true;
    }
    auto* links = new RawLinks;
    if (!links->Adopt()) {
      delete links;
      return false;
    }
    links_ = reinterpret_cast<std::uintptr_t>(links) | 1U;
  }
  reinterpret_cast<RawLinks*>(links_ & ~std::uintptr_t{1})->repair = std::move(value);
  return true;
}
bool PvWitnessNode::PvMemoryReady() const {
  return !links_ || IsPooled() || reinterpret_cast<const RawLinks*>(links_ & ~std::uintptr_t{1})->Adopt();
}

struct PvProofCertificateNode::RawSnapshot {
  std::atomic<std::uint32_t> refs{1};
  PvCompletedState state;
  std::uint64_t count;
  std::vector<Edge> children;
  PvNodePtr<const PvWitnessNode> witness;
  mutable std::shared_ptr<PvMemoryBudget> budget;
  mutable std::atomic<bool> adopted{false}, not_ready{false};
  RawSnapshot(PvCompletedState value, std::vector<Edge> edges, PvNodePtr<const PvWitnessNode> line, std::uint64_t n)
      : state{value}, count{n}, children{std::move(edges)}, witness{std::move(line)} {}
  std::uint64_t Bytes() const {
    return sizeof(RawSnapshot) + kPvAllocationEnvelope + children.capacity() * sizeof(Edge);
  }
  bool Adopt() const {
    // 公開後の準備済み検査は読取りだけ。budgetの非atomic読取りも行わない。
    if (adopted.load(std::memory_order_acquire)) {
      return true;
    }
    const auto requested = PvMemoryBudget::Current();
    if (!requested && !not_ready.load(std::memory_order_acquire)) {
      return true;
    }
    // 初回課金だけを直列化する。各snapshotにmutex領域は追加しない。
    static std::mutex adoption_mutex;
    const std::lock_guard lock{adoption_mutex};
    if (adopted.load(std::memory_order_relaxed)) {
      return true;
    }
    if (requested) {
      // 課金拒否では既存の状態/準備フラグを変更しない。
      if (!requested->Reserve(Bytes())) {
        return false;
      }
      budget = requested;
    }
    if (not_ready.load(std::memory_order_relaxed)) {
      not_ready.store(false, std::memory_order_release);
    }
    if (requested) {
      adopted.store(true, std::memory_order_release);
    }
    return true;
  }
  ~RawSnapshot() {
    const auto bytes = Bytes();
    auto owner = std::move(budget);
    children.clear();
    std::vector<Edge>{}.swap(children);
    witness.reset();
    if (owner) {
      owner->Release(bytes);
    }
  }
};
PvProofCertificateNode::PvProofCertificateNode(PvCompletedState state,
                                               std::vector<Edge> children,
                                               PvNodePtr<const PvWitnessNode> witness,
                                               std::uint64_t count) {
  auto* raw = new RawSnapshot{state, std::move(children), std::move(witness), count};
  raw->not_ready = !raw->Adopt();  // 構築時の不足だけを未完成として保持する。
  payload_ = reinterpret_cast<std::uintptr_t>(raw) | 1U;
}
PvProofCertificateNode::PvProofCertificateNode(const PvProofCertificateNode& value) {
  if (value.payload_ & 1U) {
    auto* raw = reinterpret_cast<RawSnapshot*>(value.payload_ & ~std::uintptr_t{1});
    if (raw->refs.fetch_add(1, std::memory_order_relaxed) == UINT32_MAX) {
      PvPoolInvariant();
    }
    payload_ = value.payload_;
  } else if (value.IsPooled()) {
    auto* raw = new RawSnapshot{*value.State(), value.CopyChildren(), value.Witness(), value.NodeCount()};
    raw->not_ready = !raw->Adopt();
    payload_ = reinterpret_cast<std::uintptr_t>(raw) | 1U;
  }
}
PvProofCertificateNode::PvProofCertificateNode(PvProofCertificateNode&& value) noexcept
    : payload_{std::exchange(value.payload_, 0)} {}
PvProofCertificateNode& PvProofCertificateNode::operator=(PvProofCertificateNode value) {
  PvPoolRequire(!IsPooled());
  std::swap(payload_, value.payload_);
  return *this;
}
PvProofCertificateNode::~PvProofCertificateNode() {
  if (payload_ & 1U) {
    auto* raw = reinterpret_cast<RawSnapshot*>(payload_ & ~std::uintptr_t{1});
    if (raw->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      delete raw;
    }
  }
}
const PvCompletedState* PvProofCertificateNode::State() const {
  static const PvCompletedState empty;
  if (!payload_) {
    return &empty;
  }
  if (payload_ & 1U) {
    const auto* raw = reinterpret_cast<const RawSnapshot*>(payload_ & ~std::uintptr_t{1});
    return raw->not_ready.load(std::memory_order_acquire) ? nullptr : &raw->state;
  }
  const auto kind = PvCanonicalAccess::HKind(*this);
  if (kind == 0) {
    return &(static_cast<const PvPooledTerminal*>(this)->value);
  }
  if (kind == 2) {
    return &(static_cast<const PvPooledSingle*>(this)->witness->state);
  }
  return &(static_cast<const PvPooledMulti*>(this)->witness->state);
}
const PvWitnessContext PvProofCertificateNode::Context() const {
  const auto* state = State();
  return state ? state->Context() : PvWitnessContext{0, 0, HAND_ZERO, HAND_ZERO, -1, NodeType::kAndNode};
}
const PvCompletedUpdate PvProofCertificateNode::Update() const {
  const auto* s = State();
  return s ? s->Update() : PvCompletedUpdate{};
}
Move PvProofCertificateNode::Selected() const {
  const auto* s = State();
  return s ? s->GetMove() : MOVE_NONE;
}
PvNodeBorrow<const PvWitnessNode> PvProofCertificateNode::Witness() const {
  if (!payload_) {
    return {};
  }
  if (payload_ & 1U) {
    return reinterpret_cast<const RawSnapshot*>(payload_ & ~std::uintptr_t{1})->witness.Borrow();
  }
  auto* owner = static_cast<PvCanonicalHOwner*>(PvCanonicalAccess::HOwner(*this));
  if (PvCanonicalAccess::HKind(*this) == 0) {
    return {};
  }
  if (PvCanonicalAccess::HKind(*this) == 2) {
    const auto& value = *static_cast<const PvPooledSingle*>(this);
    return PvNodeBorrow<const PvWitnessNode>::Internal(owner->witnesses.get(), value.witness, value.witness_id);
  }
  const auto& value = *static_cast<const PvPooledMulti*>(this);
  return PvNodeBorrow<const PvWitnessNode>::Internal(owner->witnesses.get(), value.witness, value.witness_id);
}
PvProofCertificateNode::ChildView PvProofCertificateNode::Children() const {
  if (!payload_) {
    return {};
  }
  if (payload_ & 1U) {
    const auto& v = reinterpret_cast<const RawSnapshot*>(payload_ & ~std::uintptr_t{1})->children;
    return {v.data(), v.size()};
  }
  auto* owner = PvCanonicalAccess::HOwner(*this);
  if (PvCanonicalAccess::HKind(*this) == 0) {
    return {};
  }
  if (PvCanonicalAccess::HKind(*this) == 2) {
    return {&(static_cast<const PvPooledSingle*>(this)->child), owner, 1};
  }
  const auto* block = static_cast<const PvPooledMulti*>(this)->children;
  return {block->Data(), owner, block->size};
}
PvProofCertificateNode::BorrowEdge PvProofCertificateNode::ChildView::operator[](std::size_t index) const {
  assert(index < size_);
  if (!owner_) {
    const auto& edge = static_cast<const Edge*>(data_)[index];
    return {edge.first, edge.second.Borrow()};
  }
  const auto edge = static_cast<const PvCompactEdge*>(data_)[index];
  const auto found = owner_->Lookup(edge.child);
  return {edge.move, PvNodeBorrow<const PvProofCertificateNode>::Internal(
                         owner_, static_cast<const PvProofCertificateNode*>(found.pointer), edge.child)};
}
std::uint64_t PvProofCertificateNode::NodeCount() const {
  if (!payload_) {
    return 1;
  }
  if (payload_ & 1U) {
    return reinterpret_cast<const RawSnapshot*>(payload_ & ~std::uintptr_t{1})->count;
  }
  if (PvCanonicalAccess::HKind(*this) == 0) {
    return 1;
  }
  return PvCanonicalAccess::HKind(*this) == 2 ? static_cast<const PvPooledSingle*>(this)->count
                                              : static_cast<const PvPooledMulti*>(this)->count;
}
std::vector<PvProofCertificateNode::Edge> PvProofCertificateNode::CopyChildren() const {
  std::vector<Edge> result;
  const auto view = Children();
  result.reserve(view.size());
  for (const auto& edge : view) {
    result.emplace_back(edge.first, static_cast<PvNodePtr<const PvProofCertificateNode>>(edge.second));
  }
  return result;
}
bool PvProofCertificateNode::PvMemoryReady() const {
  return !(payload_ & 1U) || reinterpret_cast<const RawSnapshot*>(payload_ & ~std::uintptr_t{1})->Adopt();
}
std::uint64_t PvProofCertificateNode::ChildCapacityBytes() const {
  return IsPooled() && PvCanonicalAccess::HKind(*this) == 4
             ? static_cast<const PvPooledMulti*>(this)->children->capacity * sizeof(PvCompactEdge)
             : 0;
}
std::uint64_t PvProofCertificateNode::RetainedBytes() const {
  return sizeof(PvProofCertificateNode) + kPvAllocationEnvelope;
}

namespace {
std::shared_ptr<PvCanonicalHOwner>& PvActiveCanonicalOwner() {
  static thread_local std::shared_ptr<PvCanonicalHOwner> value;
  return value;
}
std::weak_ptr<PvCanonicalHOwner>& PvCachedCanonicalOwner() {
  static thread_local std::weak_ptr<PvCanonicalHOwner> value;
  return value;
}
PvNodePtr<const PvProofCertificateNode> PvStandaloneCanonical(PvCompletedState state,
                                                              std::vector<PvProofCertificateNode::Edge> children,
                                                              const PvNodePtr<const PvWitnessNode>& witness,
                                                              std::uint64_t count) {
  return MakePvMemoryOwned<const PvProofCertificateNode>(
      sizeof(PvProofCertificateNode) + kPvAllocationEnvelope,
      PvProofCertificateNode{state, std::move(children), witness, count});
}
}  // namespace
PvCanonicalPoolScope::PvCanonicalPoolScope() : previous_{PvActiveCanonicalOwner()} {
  const auto budget = PvMemoryBudget::Current();
  if (!budget) {
    PvActiveCanonicalOwner().reset();
    return;
  }
  auto owner = PvActiveCanonicalOwner();
  if (!owner || owner->budget != budget) {
    owner = PvCachedCanonicalOwner().lock();
  }
  if (owner && (owner->budget != budget || owner->creator != std::this_thread::get_id())) {
    owner.reset();
  }
  if (!owner) {
    if (!budget->ReservePool(sizeof(PvCanonicalWOwner) + kPvAllocationEnvelope)) {
      ready_ = false;
      return;
    }
    auto w = std::make_shared<PvCanonicalWOwner>(budget);
    if (!budget->ReservePool(sizeof(PvCanonicalHOwner) + kPvAllocationEnvelope)) {
      ready_ = false;
      return;
    }
    owner = std::make_shared<PvCanonicalHOwner>(budget, std::move(w));
  }
  PvCachedCanonicalOwner() = owner;
  PvActiveCanonicalOwner() = owner;
  current_ = std::move(owner);
}
PvCanonicalPoolScope::~PvCanonicalPoolScope() {
  PvActiveCanonicalOwner() = std::static_pointer_cast<PvCanonicalHOwner>(previous_);
}
PvNodePtr<const PvWitnessNode> MakePvCanonicalWitness(PvCompletedState state,
                                                      const PvNodePtr<const PvWitnessNode>& next,
                                                      std::shared_ptr<const PvSelectionRepair> repair) {
  const auto owner = PvActiveCanonicalOwner();
  if (owner && (!next || (next.IsPooled() && next.OwnerIdentity() == owner->witnesses.get()))) {
    return owner->witnesses->Make(state, next, std::move(repair));
  }
  return MakePvMemoryOwned<const PvWitnessNode>(sizeof(PvWitnessNode) + kPvAllocationEnvelope,
                                                PvWitnessNode{state, next, std::move(repair)});
}
PvNodePtr<const PvProofCertificateNode> PvCanonicalAccess::Terminal(PvCompletedState state) {
  const auto owner = PvActiveCanonicalOwner();
  return owner ? owner->MakeTerminal(state) : PvStandaloneCanonical(state, {}, {}, 1);
}
PvNodePtr<const PvProofCertificateNode> PvCanonicalAccess::Single(PvCompletedState state,
                                                                  PvProofCertificateNode::Edge child,
                                                                  const PvNodePtr<const PvWitnessNode>& witness,
                                                                  std::uint64_t count) {
  const auto owner = PvActiveCanonicalOwner();
  if (owner && owner->Compatible(witness) && owner->Compatible(child.second)) {
    return owner->MakeSingle(std::move(child), witness, count);
  }
  std::vector<PvProofCertificateNode::Edge> children;
  children.push_back(std::move(child));
  return PvStandaloneCanonical(state, std::move(children), witness, count);
}
PvNodePtr<const PvProofCertificateNode> PvCanonicalAccess::Multi(PvCompletedState state,
                                                                 std::vector<PvProofCertificateNode::Edge> children,
                                                                 const PvNodePtr<const PvWitnessNode>& witness,
                                                                 std::uint64_t count) {
  const auto owner = PvActiveCanonicalOwner();
  if (owner && owner->Compatible(witness) && std::all_of(children.begin(), children.end(), [&](const auto& child) {
        return owner->Compatible(child.second);
      })) {
    return owner->MakeMulti(std::move(children), witness, count);
  }
  return PvStandaloneCanonical(state, std::move(children), witness, count);
}
PvCanonicalPoolMetrics PvCurrentCanonicalPoolMetrics() {
  const auto owner = PvActiveCanonicalOwner();
  if (!owner) {
    return {};
  }
  auto h = owner->Metrics();
  const auto w = owner->witnesses->Metrics();
  h.lookup_locks += w.lookup_locks;
  h.retain_locks += w.retain_locks;
  h.release_locks += w.release_locks;
  h.allocation_locks += w.allocation_locks;
  h.recycle_locks += w.recycle_locks;
  h.live_nodes += w.live_nodes;
  h.retiring_nodes += w.retiring_nodes;
  h.chunks += w.chunks;
  h.reserved_bytes += w.reserved_bytes;
  h.external_handles += w.external_handles;
  h.returned_chunks += w.returned_chunks;
  return h;
}
std::string PvCanonicalPoolSummary() {
  const auto m = PvCurrentCanonicalPoolMetrics();
  const auto b = PvMemoryBudget::Current();
  const auto packed = b ? b->PoolPacked() : 0, peak = b ? b->PoolPeakPacked() : 0;
  std::ostringstream out;
  out << "pv canonical pool current_reserved=" << static_cast<std::uint32_t>(packed) << " external=" << (packed >> 32)
      << " graph_peak_reserved=" << static_cast<std::uint32_t>(peak) << " graph_peak_external=" << (peak >> 32)
      << " graph_peak_bytes=" << PvMemoryBudget::PoolFootprint(peak) << " lookup_locks=" << m.lookup_locks
      << " retain_locks=" << m.retain_locks << " release_locks=" << m.release_locks
      << " allocation_locks=" << m.allocation_locks << " recycle_locks=" << m.recycle_locks
      << " live_slots=" << m.live_nodes << " retiring_slots=" << m.retiring_nodes << " chunks=" << m.chunks
      << " returned_chunks=" << m.returned_chunks;
  return out.str();
}

PvNodePtr<const PvProofCertificateFactory::H> PvProofCertificateFactory::Build(
    const PvCompletedState& state,
    Children children,
    const PvNodePtr<const PvWitnessNode>& witness,
    std::uint64_t count) {
  const auto context = state.Context();
  const auto update = state.Update();
  if (children.type != context.type) {
    return {};
  }
  if (update.len == MateLen::Zero()) {
    if (context.type != NodeType::kAndNode || state.GetMove() != MOVE_NONE || witness || !children.View().empty() ||
        count != 1) {
      return {};
    }
    return PvCanonicalAccess::Terminal(state);
  }
  if (!witness || children.View().empty() || count <= 1 || witness->Context() != context ||
      witness->GetMove() != state.GetMove()) {
    return {};
  }
  const auto w = witness->Update();
  if (w.hand != update.hand || w.len != update.len || w.unused != update.unused ||
      w.effective_unused != update.effective_unused) {
    return {};
  }
  for (const auto& edge : children.View()) {
    if (!edge.second || !edge.second->PvMemoryReady()) {
      return {};
    }
  }
  if (context.type == NodeType::kOrNode) {
    if (!children.single || children.single->first != state.GetMove()) {
      return {};
    }
    return PvCanonicalAccess::Single(state, std::move(*children.single), witness, count);
  }
  if (children.all.size() == 1) {
    return PvCanonicalAccess::Single(state, std::move(children.all.front()), witness, count);
  }
  return PvCanonicalAccess::Multi(state, std::move(children.all), witness, count);
}
}  // namespace komori::search
