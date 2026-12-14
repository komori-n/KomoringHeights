#ifndef KOMORI_SEARCH_PV_BYTE_BOUNDED_STATE_SET_HPP_
#define KOMORI_SEARCH_PV_BYTE_BOUNDED_STATE_SET_HPP_

#include <array>
#include <cstddef>
#include <cstdint>
#include <unordered_set>

#include "komori/search/pv/rule/validation.hpp"

namespace komori::search {

/// 領域の概算の合計に上限を置いた、`kSets` 個の局面集合。
/// 領域は、node(次の node への指しと値を malloc の 16 byte 境界へ丸めた値)と bucket 配列を数える。
/// 足すと上限を超える見込みのときは何も足さず、`Insert` が false を返す。bucket 配列の取り直しは約 2 倍で見込むので、
/// 実際の領域は上限を数 % 超えうる。
template <std::size_t kSets>
class ByteBoundedStateSets {
 public:
  explicit ByteBoundedStateSets(std::uint64_t max_bytes) : max_bytes_{max_bytes} {}

  bool Contains(std::size_t set, const PvValidationState& state) const { return sets_[set].count(state) != 0; }

  /// 入っている(既に入っていた場合を含む)ときに true。
  bool Insert(std::size_t set, const PvValidationState& state) {
    if (Contains(set, state)) {
      return true;
    }
    if (Bytes() - BytesOf(sets_[set]) + BytesAfterInsert(sets_[set]) > max_bytes_) {
      return false;
    }
    sets_[set].insert(state);
    return true;
  }

  std::uint64_t Bytes() const {
    std::uint64_t sum = 0;
    for (const auto& s : sets_) {
      sum += BytesOf(s);
    }
    return sum;
  }

 private:
  using Set = std::unordered_set<PvValidationState, PvValidationStateHash>;
  static constexpr std::uint64_t kNodeBytes = (sizeof(void*) + sizeof(PvValidationState) + 8 + 15) / 16 * 16;

  static std::uint64_t BytesOf(const Set& s) { return s.size() * kNodeBytes + s.bucket_count() * sizeof(void*); }

  // bucket 配列は、load factor が 1 を超えるときに約 2 倍へ取り直され、取り直す間は新旧が同時にある。
  static std::uint64_t BytesAfterInsert(const Set& s) {
    const bool grows = static_cast<float>(s.size() + 1) > static_cast<float>(s.bucket_count()) * s.max_load_factor();
    const std::uint64_t new_buckets = grows ? s.bucket_count() * 2 + 1 : s.bucket_count();
    return (s.size() + 1) * kNodeBytes + (s.bucket_count() + new_buckets) * sizeof(void*);
  }

  std::uint64_t max_bytes_;
  std::array<Set, kSets> sets_;
};

}  // namespace komori::search

#endif  // KOMORI_SEARCH_PV_BYTE_BOUNDED_STATE_SET_HPP_
