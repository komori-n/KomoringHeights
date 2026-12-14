#ifndef KOMORI_COMMON_DEFER_HPP_
#define KOMORI_COMMON_DEFER_HPP_

#include <cassert>
#include <utility>

#include "komori/common/type_traits.hpp"

namespace komori {
/// 破棄時に登録した関数を実行する RAII ガード。
template <typename F>
class Defer {
 public:
  template <typename FF = F, Constraints<decltype(std::declval<FF>()())> = nullptr>
  explicit Defer(FF&& f) : f_(std::forward<FF>(f)) {}

  Defer() = delete;
  Defer(const Defer&) = delete;
  Defer(Defer&&) = delete;
  Defer& operator=(const Defer&) = delete;
  Defer& operator=(Defer&&) = delete;

  ~Defer() { f_(); }

 private:
  F f_{};
};

template <typename F, Constraints<decltype(std::declval<F>()())> = nullptr>
Defer(F&&) -> Defer<std::decay_t<F>>;
}  // namespace komori

#endif  // KOMORI_COMMON_DEFER_HPP_
