#ifndef KOMORI_DIAGNOSTIC_FIXTURE_IO_HPP_
#define KOMORI_DIAGNOSTIC_FIXTURE_IO_HPP_
#include <array>
#include <cstdint>
#include <istream>
#include <ostream>
#include <string>
#include <type_traits>
#include <utility>

namespace komori::diagnostic {
/// サイズ制限付きの論理値 I/O。生オブジェクト、pointer、lock 状態は保存しない。
/// input 指定時は読取り、output だけなら書込み、両方 nullptr なら同じ byte 列の hash を計算する。
/// stream は非所有で呼出し中は caller が生存を保証し、失敗は Good() へ累積して処理済み領域は巻き戻さない。
/// Hash() は FNV-1a の破損検出値であり、暗号学的な認証値ではない。
class FixtureIo {
 public:
  /// input があれば output より優先する。
  explicit FixtureIo(std::ostream* output, std::istream* input = nullptr, std::uint64_t limit = 256ULL * 1024 * 1024)
      : output_{output}, input_{input}, limit_{limit} {}
  bool Reading() const { return input_ != nullptr; }
  bool Good() const { return good_; }
  /// 最初の失敗だけを Failure() へ記録し、以後の失敗状態を保持する。
  void Require(bool condition, const char* what = "unlabeled check") {
    if (good_ && !condition) {
      Fail(what, size_);
    }
  }
  /// 最初の失敗時だけ detail() で値を整形して理由へ足す（成功時は呼ばない）。
  template <typename Detail>
  void RequireWith(bool condition, const char* what, Detail&& detail) {
    RequireAt(size_, condition, what, std::forward<Detail>(detail));
  }
  /// 失敗の位置を position とする `RequireWith()`。`Records()` の後で記録を 1 件ずつ検査するときに使う。
  template <typename Detail>
  void RequireAt(std::uint64_t position, bool condition, const char* what, Detail&& detail) {
    if (good_ && !condition) {
      Fail(std::string{what} + " (" + std::forward<Detail>(detail)() + ")", position);
    }
  }
  const std::string& Failure() const { return failure_; }
  std::uint64_t Size() const { return size_; }
  std::uint64_t Hash() const { return hash_; }
  /// Integer() の canonical_mask で絞った byte 列の FNV-1a 値。Records() の分は含まない。
  /// 旧版の無視欄を除いた再書込み状態との照合に使い、書込み・hash 計算で Records() を使わなければ Hash() と一致する。
  std::uint64_t CanonicalHash() const { return canonical_hash_; }
  /// Hash() と CanonicalHash() だけを初期値へ戻す（Size() と失敗状態は保つ）。
  void BeginSection() {
    hash_ = kHashSeed;
    canonical_hash_ = kHashSeed;
  }
  /// 幅 1〜8 byte の符号なし整数を little-endian で処理する（読取り失敗時は value を返す）。
  /// 上位 bit は保存しないため値域は caller が検査し、canonical_mask で CanonicalHash() に含める bit を絞る。
  std::uint64_t Integer(std::uint64_t value, unsigned width = 8, std::uint64_t canonical_mask = ~std::uint64_t{0}) {
    RequireWith(width > 0 && width <= 8 && size_ <= limit_ && width <= limit_ - size_, "payload limit",
                [&] { return "width=" + std::to_string(width) + " limit=" + std::to_string(limit_); });
    if (!good_) {
      return value;
    }
    std::uint64_t result = 0;
    for (unsigned i = 0; i < width; ++i) {
      unsigned char byte = static_cast<unsigned char>(value >> (8 * i));
      if (input_) {
        const int ch = input_->get();
        Require(ch != std::char_traits<char>::eof(), "unexpected end of input");
        if (!good_) {
          return value;
        }
        byte = static_cast<unsigned char>(ch);
      } else if (output_) {
        output_->put(static_cast<char>(byte));
        Require(static_cast<bool>(*output_), "output stream write failed");
      }
      hash_ = (hash_ ^ byte) * kHashPrime;
      const auto canonical_byte = static_cast<unsigned char>(byte & (canonical_mask >> (8 * i)));
      canonical_hash_ = (canonical_hash_ ^ canonical_byte) * kHashPrime;
      result |= static_cast<std::uint64_t>(byte) << (8 * i);
    }
    size_ += width;
    return result;
  }
  /// 整数だけを詰めて並べた型 T の記録を count 件処理する。byte 列と Hash() は、欄ごとに Integer() を呼ぶ場合と同じ。
  /// CanonicalHash() には含めないので、読んだ値は caller が照合する。失敗すると、読取り先の値は不定になる。
  // 再生は 2 GB の表を何度も走査するので、stream の読み書きと hash の計算を記録ごとに分けない。
  template <typename T>
  void Records(T* records, std::size_t count) {
    static_assert(std::is_trivially_copyable_v<T> && alignof(T) == 1);
    const std::size_t size = count * sizeof(T);
    RequireWith(size_ <= limit_ && size <= limit_ - size_, "payload limit",
                [&] { return "width=" + std::to_string(size) + " limit=" + std::to_string(limit_); });
    if (good_ && input_) {
      input_->read(reinterpret_cast<char*>(records), static_cast<std::streamsize>(size));
      Require(input_->gcount() == static_cast<std::streamsize>(size), "unexpected end of input");
    } else if (good_ && output_) {
      output_->write(reinterpret_cast<const char*>(records), static_cast<std::streamsize>(size));
      Require(static_cast<bool>(*output_), "output stream write failed");
    }
    if (!good_) {
      return;
    }
    const auto* const bytes = reinterpret_cast<const unsigned char*>(records);
    auto hash = hash_;
    for (std::size_t i = 0; i < size; ++i) {
      hash = (hash ^ bytes[i]) * kHashPrime;
    }
    hash_ = hash;
    size_ += size;
  }
  bool Boolean(bool value) {
    const auto result = Integer(value, 1);
    RequireWith(result <= 1, "boolean byte must be 0 or 1", [&] { return "value=" + std::to_string(result); });
    return result != 0;
  }
  /// 4 byte 長と byte 列を処理する。max は許容 byte 数（文字数ではない）で、text が true なら NUL を拒否する。
  std::string String(const std::string& value, std::uint32_t max = 4096, bool text = true) {
    const auto size = Integer(value.size(), 4);
    RequireWith(size <= max && size <= limit_ - size_, "string length", [&] {
      return "length=" + std::to_string(size) + " max=" + std::to_string(max) +
             " remaining=" + std::to_string(limit_ - size_);
    });
    if (!good_) {
      return {};
    }
    std::string result;
    if (Reading()) {
      result.resize(size);
    }
    for (std::size_t i = 0; i < size; ++i) {
      const auto byte = Integer(Reading() ? 0 : static_cast<unsigned char>(value[i]), 1);
      if (Reading()) {
        result[i] = static_cast<char>(byte);
      }
      Require(!text || byte != 0, "NUL byte in text string");
    }
    return Reading() ? result : value;
  }

 private:
  std::ostream* output_;
  std::istream* input_;
  void Fail(std::string what, std::uint64_t position) {
    good_ = false;
    failure_ = std::move(what) + " at byte " + std::to_string(position);
  }

  std::uint64_t limit_;
  std::uint64_t size_{};
  static constexpr std::uint64_t kHashSeed = 14695981039346656037ULL;
  static constexpr std::uint64_t kHashPrime = 1099511628211ULL;
  std::uint64_t hash_{kHashSeed};
  std::uint64_t canonical_hash_{kHashSeed};
  bool good_{true};
  std::string failure_;
};
}  // namespace komori::diagnostic
#endif  // KOMORI_DIAGNOSTIC_FIXTURE_IO_HPP_
