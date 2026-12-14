#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <utility>

#include <gtest/gtest.h>

#include "komori/search/pv/certificate/virtual_proof_ledger.hpp"

#if defined(__GLIBC__)
#include <malloc.h>
#endif

namespace komori::search {
namespace {
using Ledger = PvVirtualProofLedger;

TEST(PvLedgerAllocatorAccountingTest, EachAllocationHasItsOwnEnvelopeAndAlignment) {
  EXPECT_EQ(Ledger::MetadataAllocationBytes(0), 0U);
  for (std::uint64_t payload : {1, 4, 15, 16, 17, 63, 64, 80, 81, 160, 1024, 16384, 65536}) {
    const auto cost = Ledger::MetadataAllocationBytes(payload);
    EXPECT_GE(cost, payload + Ledger::kAllocatorEnvelope);
    EXPECT_EQ(cost % Ledger::kMetadataAlignment, 0U);
  }
  EXPECT_GT(Ledger::MetadataAllocationBytes(Ledger::kByteLimit), Ledger::kByteLimit);
  EXPECT_GT(Ledger::MetadataAllocationBytes(UINT64_MAX), Ledger::kByteLimit);
}

#if defined(__GLIBC__)
std::uint64_t UsableBytes(const void* p) {
  return p ? ::malloc_usable_size(const_cast<void*>(p)) : 0;
}
struct AllocationProbe {
  std::uint64_t usable{}, allocations{}, max_requested{}, released{};
};
template <typename T>
struct ProbeAllocator {
  using value_type = T;
  AllocationProbe* probe{};
  ProbeAllocator() = default;
  explicit ProbeAllocator(AllocationProbe* p) : probe{p} {}
  template <typename U>
  ProbeAllocator(const ProbeAllocator<U>& other) : probe{other.probe} {}  // NOLINT(google-explicit-constructor)
  T* allocate(std::size_t count) {
    auto* p = std::allocator<T>{}.allocate(count);
    probe->usable += UsableBytes(p);
    ++probe->allocations;
    probe->max_requested = std::max(probe->max_requested, count * sizeof(T));
    return p;
  }
  void deallocate(T* p, std::size_t count) {
    probe->released += UsableBytes(p);
    std::allocator<T>{}.deallocate(p, count);
  }
  template <typename U>
  bool operator==(const ProbeAllocator<U>& other) const {
    return probe == other.probe;
  }
  template <typename U>
  bool operator!=(const ProbeAllocator<U>& other) const {
    return !(*this == other);
  }
};
template <typename Value>
using ProbeMap = std::
    map<PvWitnessContext, Value, std::less<PvWitnessContext>, ProbeAllocator<std::pair<const PvWitnessContext, Value>>>;

TEST(PvLedgerAllocatorAccountingTest, Synthetic128CaptureAndOtherMetadataCoverRealDefaultAllocations) {
  // malloc固有の観測はunitだけ。製品の式はusable_sizeやglibc chunk値に依存しない。
  for (std::size_t payload : {1, 4, 15, 16, 17, 63, 64, 80, 81, 160, 1024, 16384, 65536}) {
    void* p = ::operator new(payload);
    const auto chunk_upper = UsableBytes(p) + 2 * sizeof(std::size_t);
    EXPECT_GE(Ledger::MetadataAllocationBytes(payload), chunk_upper) << payload;
    ::operator delete(p);
  }
  AllocationProbe capture;
  std::uint64_t capture_cost{}, legacy_cost{}, variable_usable{};
  {
    ProbeMap<Ledger::CaptureFrame> frames{std::less<PvWitnessContext>{},
                                          ProbeAllocator<ProbeMap<Ledger::CaptureFrame>::value_type>{&capture}};
    for (std::uint64_t i = 0; i < 128; ++i) {
      Ledger::CaptureFrame frame;
      frame.sfen.reserve(80);
      frame.sfen.assign(80, 'x');
      frame.history.reserve(40);
      frame.history.resize(40, MOVE_NONE);
      frame.moves.reserve(1);
      frame.moves.resize(1, MOVE_NONE);
      EXPECT_EQ(frame.sfen.capacity(), 80U);
      EXPECT_EQ(frame.history.capacity(), 40U);
      EXPECT_EQ(frame.moves.capacity(), 1U);
      PvWitnessContext key{};
      key.board_key = i;
      frames.emplace(key, std::move(frame));
    }
    for (const auto& [key, frame] : frames) {
      capture_cost += Ledger::CaptureMetadataBytes(frame);
      legacy_cost += sizeof(PvWitnessContext) + sizeof(Ledger::CaptureFrame) + 64 + frame.sfen.capacity() + 1 +
                     (frame.history.capacity() + frame.moves.capacity()) * sizeof(Move);
      variable_usable +=
          UsableBytes(frame.sfen.data()) + UsableBytes(frame.history.data()) + UsableBytes(frame.moves.data());
    }
    EXPECT_EQ(capture.allocations, 128U);
    EXPECT_LE(capture.max_requested, sizeof(ProbeMap<Ledger::CaptureFrame>::value_type) + Ledger::kMapNodeEnvelope);
    const auto usable = capture.usable + variable_usable;
    const auto blocks = capture.allocations + 3 * frames.size();
    const auto chunk_upper = usable + blocks * 2 * sizeof(std::size_t);
    EXPECT_GT(usable, legacy_cost + 96);  // 本体余裕を全額回しても旧式は128件のusableさえ覆えない。
    EXPECT_GE(capture_cost, chunk_upper);
  }
  EXPECT_EQ(capture.usable, capture.released);

  AllocationProbe request;
  {
    ProbeMap<Ledger::Request> requests{std::less<PvWitnessContext>{},
                                       ProbeAllocator<ProbeMap<Ledger::Request>::value_type>{&request}};
    std::uint64_t cost{}, buffers{};
    for (std::uint64_t i = 0; i < 128; ++i) {
      Ledger::Request row;
      row.parent_sfen.reserve(80);
      row.parent_sfen.assign(80, 'p');
      row.native_sfen.reserve(96);
      row.native_sfen.assign(96, 'n');
      row.adjusted_sfen.reserve(160);
      row.adjusted_sfen.assign(160, 'a');
      row.history.reserve(40);
      row.history.resize(40, MOVE_NONE);
      PvWitnessContext key{};
      key.board_key = i;
      requests.emplace(key, std::move(row));
    }
    for (const auto& [key, row] : requests) {
      cost += Ledger::RequestMetadataBytes(row);
      buffers += UsableBytes(row.parent_sfen.data()) + UsableBytes(row.native_sfen.data()) +
                 UsableBytes(row.adjusted_sfen.data()) + UsableBytes(row.history.data());
    }
    EXPECT_EQ(request.allocations, 128U);
    EXPECT_LE(request.max_requested, sizeof(ProbeMap<Ledger::Request>::value_type) + Ledger::kMapNodeEnvelope);
    const auto upper = request.usable + buffers + (request.allocations + 4 * requests.size()) * 2 * sizeof(std::size_t);
    EXPECT_GE(cost, upper);
  }
  EXPECT_EQ(request.usable, request.released);

  AllocationProbe source;
  {
    using Value = PvNodePtr<const PvProofCertificateNode>;
    ProbeMap<Value> sources{std::less<PvWitnessContext>{}, ProbeAllocator<ProbeMap<Value>::value_type>{&source}};
    for (std::uint64_t i = 0; i < 128; ++i) {
      PvWitnessContext key{};
      key.board_key = i;
      sources.emplace(key, nullptr);
    }
    EXPECT_EQ(source.allocations, 128U);
    EXPECT_LE(source.max_requested, sizeof(ProbeMap<Value>::value_type) + Ledger::kMapNodeEnvelope);
    EXPECT_GE(128 * Ledger::SourceMetadataBytes(), source.usable + source.allocations * 2 * sizeof(std::size_t));
  }
  EXPECT_EQ(source.usable, source.released);
}
#endif
}  // namespace
}  // namespace komori::search
