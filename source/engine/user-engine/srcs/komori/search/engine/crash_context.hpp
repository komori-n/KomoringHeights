#ifndef KOMORI_SEARCH_ENGINE_CRASH_CONTEXT_HPP_
#define KOMORI_SEARCH_ENGINE_CRASH_CONTEXT_HPP_

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string_view>

#if !defined(_WIN32)
#include <signal.h>
#include <unistd.h>
#endif

namespace komori::search {
namespace detail {

// シグナルハンドラを async-signal-safe な固定長バッファと write() だけで構成するため、低レベル配列操作を維持する。
// NOLINTBEGIN(cppcoreguidelines-avoid-c-arrays,cppcoreguidelines-pro-bounds-array-to-pointer-decay,
//             cppcoreguidelines-pro-bounds-constant-array-index,cppcoreguidelines-pro-bounds-pointer-arithmetic)
template <std::size_t N>
struct CrashField {
  std::array<std::atomic<unsigned char>, N> text{};
  std::atomic<std::uint32_t> size{0};
};

inline CrashField<64> g_crash_phase;
inline CrashField<512> g_crash_root;
inline CrashField<160> g_crash_option;
inline CrashField<160> g_crash_pv;
inline std::atomic_bool g_crash_handler_installed{false};

template <std::size_t N>
void SetCrashField(CrashField<N>& field, std::string_view value) {
  const std::size_t size = value.size() < N - 1 ? value.size() : N - 1;
  for (std::size_t i = 0; i < size; ++i) {
    field.text[i].store(static_cast<unsigned char>(value[i]), std::memory_order_relaxed);
  }
  field.text[size].store('\0', std::memory_order_relaxed);
  field.size.store(static_cast<std::uint32_t>(size), std::memory_order_release);
}

#if !defined(_WIN32)
inline void WriteBytes(int fd, const char* text, std::size_t size) {
  while (size > 0) {
    const ssize_t written = write(fd, text, size);
    if (written <= 0) {
      return;
    }
    text += written;
    size -= static_cast<std::size_t>(written);
  }
}

template <std::size_t N>
inline void WriteLiteral(int fd, const char (&text)[N]) {
  WriteBytes(fd, text, N - 1);
}

inline void WriteUnsigned(int fd, unsigned value) {
  char buf[16];
  std::size_t size = 0;
  do {
    buf[size++] = static_cast<char>('0' + value % 10);
    value /= 10;
  } while (value > 0 && size < sizeof(buf));

  while (size > 0) {
    --size;
    WriteBytes(fd, &buf[size], 1);
  }
}

template <std::size_t N>
inline void WriteField(int fd, const CrashField<N>& field) {
  const std::uint32_t size = field.size.load(std::memory_order_acquire);
  for (std::uint32_t i = 0; i < size && i < N; ++i) {
    const char ch = static_cast<char>(field.text[i].load(std::memory_order_relaxed));
    WriteBytes(fd, &ch, 1);
  }
}

inline void WriteCrashReport(int fd, int signal_number) {
  WriteLiteral(fd, "\ninfo string kh crash signal=");
  WriteUnsigned(fd, static_cast<unsigned>(signal_number));
  WriteLiteral(fd, " phase=");
  WriteField(fd, g_crash_phase);
  WriteLiteral(fd, " root=");
  WriteField(fd, g_crash_root);
  WriteLiteral(fd, " option=");
  WriteField(fd, g_crash_option);
  WriteLiteral(fd, " pv=");
  WriteField(fd, g_crash_pv);
  WriteLiteral(fd, "\n");
}

inline void CrashSignalHandler(int signal_number) {
  WriteCrashReport(STDERR_FILENO, signal_number);
  WriteCrashReport(STDOUT_FILENO, signal_number);
  kill(getpid(), signal_number);
}
#endif
// NOLINTEND(cppcoreguidelines-avoid-c-arrays,cppcoreguidelines-pro-bounds-array-to-pointer-decay,
//           cppcoreguidelines-pro-bounds-constant-array-index,cppcoreguidelines-pro-bounds-pointer-arithmetic)

}  // namespace detail

inline void SetCrashLogPhase(std::string_view phase) {
  detail::SetCrashField(detail::g_crash_phase, phase);
}

inline void SetCrashLogRoot(std::string_view root) {
  detail::SetCrashField(detail::g_crash_root, root);
}

inline void SetCrashLogOption(std::string_view option) {
  detail::SetCrashField(detail::g_crash_option, option);
}

inline void SetCrashLogPv(std::string_view pv) {
  detail::SetCrashField(detail::g_crash_pv, pv);
}

inline void InstallCrashLogHandler() {
#if !defined(_WIN32)
  bool expected = false;
  if (!detail::g_crash_handler_installed.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return;
  }

  struct sigaction action{};
  action.sa_handler = detail::CrashSignalHandler;
  sigemptyset(&action.sa_mask);
  action.sa_flags = SA_RESETHAND;
  sigaction(SIGABRT, &action, nullptr);
  sigaction(SIGBUS, &action, nullptr);
  sigaction(SIGFPE, &action, nullptr);
  sigaction(SIGILL, &action, nullptr);
  sigaction(SIGSEGV, &action, nullptr);
#endif
}

}  // namespace komori::search

#endif  // KOMORI_SEARCH_ENGINE_CRASH_CONTEXT_HPP_
