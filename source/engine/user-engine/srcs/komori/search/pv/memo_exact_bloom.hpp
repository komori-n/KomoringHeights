#ifndef KOMORI_SEARCH_PV_MEMO_EXACT_BLOOM_HPP_
#define KOMORI_SEARCH_PV_MEMO_EXACT_BLOOM_HPP_

#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

#include "komori/shogi/typedefs.hpp"

namespace komori::search::memo_exact {

// 証明が依存した局面(盤面のキー)の bloom。詰みの再利用は、これが今の経路の bloom と重ならないときに限る。
// 512 ビットでは数百局面の証明で bit が埋まり、経路と偽に重なって詰みの記録を読み直す。v6 unsound rank 2623
// は根の返却則の読みが800万読みでも尽きたが、4096 ビットなら約700万読みで読み切る。
class Bloom {
 public:
  static constexpr int kWords = 64;
  static constexpr int kBits = 64 * kWords;
  static int IndexOf(Key k) { return static_cast<int>((k ^ (k >> 17)) & (kBits - 1)); }
  static Bloom Of(Key k) {
    Bloom b;
    b.Set(IndexOf(k));
    return b;
  }
  bool Test(int i) const { return (w_[i / 64] >> (i % 64) & 1) != 0; }
  void Set(int i) { w_[i / 64] |= 1ULL << (i % 64); }
  void Reset(int i) { w_[i / 64] &= ~(1ULL << (i % 64)); }
  int Count() const {
    int c = 0;
    for (const auto w : w_) {
      c += __builtin_popcountll(w);
    }
    return c;
  }
  template <typename F>
  void ForEachBit(F&& f) const {
    for (int i = 0; i < kWords; ++i) {
      for (std::uint64_t w = w_[i]; w != 0; w &= w - 1) {
        f(i * 64 + __builtin_ctzll(w));
      }
    }
  }
  std::uint64_t Word(int i) const { return w_[i]; }
  void OrWord(int i, std::uint64_t w) { w_[i] |= w; }
  Bloom& operator|=(const Bloom& o) {
    for (int i = 0; i < kWords; ++i) {
      w_[i] |= o.w_[i];
    }
    return *this;
  }
  friend Bloom operator|(Bloom a, const Bloom& b) { return a |= b; }
  bool Intersects(const Bloom& o) const {
    std::uint64_t x = 0;
    for (int i = 0; i < kWords; ++i) {
      x |= w_[i] & o.w_[i];
    }
    return x != 0;
  }

 private:
  std::array<std::uint64_t, kWords> w_{};
};

// 表に残す bloom。詰みの記録の8割は bit が8個以下なので、bit が少なければ bit の番号の並びで持つ。
// 置き換えた記録の領域は表を捨てるまで残す。
class BloomStore {
 public:
  using Handle = std::uint32_t;

  Handle Add(const Bloom& b) {
    const auto h = static_cast<Handle>(data_.size());
    const int count = b.Count();
    if (count < kDense) {
      data_.push_back(static_cast<std::uint16_t>(count));
      b.ForEachBit([&](int i) { data_.push_back(static_cast<std::uint16_t>(i)); });
    } else {
      data_.push_back(kDense);
      for (int i = 0; i < Bloom::kWords; ++i) {
        for (int j = 0; j < 4; ++j) {
          data_.push_back(static_cast<std::uint16_t>(b.Word(i) >> (16 * j)));
        }
      }
    }
    return h;
  }
  bool Intersects(Handle h, const Bloom& o) const {
    const std::uint16_t* p = &data_[h];
    if (p[0] != kDense) {
      return std::any_of(p + 1, p + 1 + p[0], [&](std::uint16_t i) { return o.Test(i); });
    }
    for (int i = 0; i < Bloom::kWords; ++i) {
      if ((DenseWord(p, i) & o.Word(i)) != 0) {
        return true;
      }
    }
    return false;
  }
  void OrInto(Handle h, Bloom& o) const {
    const std::uint16_t* p = &data_[h];
    if (p[0] != kDense) {
      std::for_each(p + 1, p + 1 + p[0], [&](std::uint16_t i) { o.Set(i); });
      return;
    }
    for (int i = 0; i < Bloom::kWords; ++i) {
      o.OrWord(i, DenseWord(p, i));
    }
  }
  std::uint64_t Bytes() const { return data_.capacity() * sizeof(std::uint16_t); }

 private:
  // 番号の並びが語の並び(1 + 4 * kWords 個)より長くならない bit の数。
  static constexpr std::uint16_t kDense = 4 * Bloom::kWords;
  static std::uint64_t DenseWord(const std::uint16_t* p, int i) {
    std::uint64_t w = 0;
    for (int j = 0; j < 4; ++j) {
      w |= static_cast<std::uint64_t>(p[1 + 4 * i + j]) << (16 * j);
    }
    return w;
  }

  std::vector<std::uint16_t> data_;
};

}  // namespace komori::search::memo_exact

#endif  // KOMORI_SEARCH_PV_MEMO_EXACT_BLOOM_HPP_
