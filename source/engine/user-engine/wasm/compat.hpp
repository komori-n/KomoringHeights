#ifndef KOMORI_WASM_COMPAT_HPP_
#define KOMORI_WASM_COMPAT_HPP_

#include <cassert>
#include <cstdint>

// The upstream bitboard header does not select its generic bit scans on wasm32.
inline int LSB32(std::uint32_t value) {
  assert(value);
  return __builtin_ctz(value);
}
inline int LSB64(std::uint64_t value) {
  assert(value);
  return __builtin_ctzll(value);
}
inline int MSB32(std::uint32_t value) {
  assert(value);
  return 31 - __builtin_clz(value);
}
inline int MSB64(std::uint64_t value) {
  assert(value);
  return 63 - __builtin_clzll(value);
}

#endif  // KOMORI_WASM_COMPAT_HPP_
