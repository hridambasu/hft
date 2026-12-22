#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <string>
#include <thread>
#include <type_traits>

#include "hft/core/clock.hpp"
#include "hft/core/mpmc_queue.hpp"

namespace hft {

// Deferred-formatting logger. The calling thread copies a pointer to the format
// literal plus up to five raw arguments into a queue; a background thread does
// the formatting and I/O. If the queue is full the record is dropped and
// counted, because a trading thread must never block on a disk.
class AsyncLogger {
 public:
  explicit AsyncLogger(std::FILE* out, std::size_t capacity = 8192)
      : out_(out), queue_(capacity), worker_([this] { run(); }) {}

  ~AsyncLogger() {
    stop_.store(true, std::memory_order_release);
    worker_.join();
  }
  AsyncLogger(const AsyncLogger&) = delete;
  AsyncLogger& operator=(const AsyncLogger&) = delete;

  // `fmt` must be a string literal (only the pointer is stored). Each "{}" is
  // replaced by the next argument; string arguments must also be literals.
  template <std::size_t N, class... Args>
  void log(const char (&fmt)[N], Args... args) noexcept {
    static_assert(sizeof...(Args) <= kMaxArgs);
    Record r;
    r.ts = nanos_since_midnight();
    r.fmt = fmt;
    [[maybe_unused]] std::size_t i = 0;
    ((r.args[i++] = pack(args)), ...);
    r.count = static_cast<std::uint8_t>(sizeof...(Args));
    if (!queue_.try_push(r)) dropped_.fetch_add(1, std::memory_order_relaxed);
  }

  [[nodiscard]] std::uint64_t dropped() const noexcept {
    return dropped_.load(std::memory_order_relaxed);
  }

 private:
  static constexpr std::size_t kMaxArgs = 5;

  struct Arg {
    enum class Kind : std::uint8_t { Int, Uint, Double, Str } kind{Kind::Int};
    union {
      std::int64_t i;
      std::uint64_t u;
      double d;
      const char* s;
    };
    Arg() noexcept : i(0) {}
  };
  struct Record {
    Nanos ts{};
    const char* fmt{};
    std::array<Arg, kMaxArgs> args{};
    std::uint8_t count{0};
  };

  template <class A>
  static Arg pack(A a) noexcept {
    Arg out;
    if constexpr (std::is_same_v<A, const char*>) {
      out.kind = Arg::Kind::Str;
      out.s = a;
    } else if constexpr (std::is_floating_point_v<A>) {
      out.kind = Arg::Kind::Double;
      out.d = static_cast<double>(a);
    } else if constexpr (std::is_signed_v<A>) {
      out.i = static_cast<std::int64_t>(a);
    } else {
      out.kind = Arg::Kind::Uint;
      out.u = static_cast<std::uint64_t>(a);
    }
    return out;
  }

  void run() {
    Record r;
    std::string line;
    for (;;) {
      const bool stopping = stop_.load(std::memory_order_acquire);
      bool any = false;
      while (queue_.try_pop(r)) {
        any = true;
        format(r, line);
        std::fwrite(line.data(), 1, line.size(), out_);
      }
      if (any) std::fflush(out_);
      if (stopping) return;
      if (!any) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }

  static void format(const Record& r, std::string& line) {
    char buf[64];
    const Nanos s = r.ts / kSecond;
    std::snprintf(buf, sizeof buf, "%02d:%02d:%02d.%06d ", static_cast<int>(s / 3600),
                  static_cast<int>(s / 60 % 60), static_cast<int>(s % 60),
                  static_cast<int>(r.ts % kSecond / 1000));
    line = buf;
    std::size_t next = 0;
    for (const char* p = r.fmt; *p != '\0'; ++p) {
      if (p[0] != '{' || p[1] != '}' || next >= r.count) {
        line += *p;
        continue;
      }
      const Arg& a = r.args[next++];
      switch (a.kind) {
        case Arg::Kind::Int: line += std::to_string(a.i); break;
        case Arg::Kind::Uint: line += std::to_string(a.u); break;
        case Arg::Kind::Str: line += a.s; break;
        case Arg::Kind::Double:
          std::snprintf(buf, sizeof buf, "%.4f", a.d);
          line += buf;
          break;
      }
      ++p;
    }
    line += '\n';
  }

  std::FILE* out_;
  MpmcQueue<Record> queue_;
  std::atomic<std::uint64_t> dropped_{0};
  std::atomic<bool> stop_{false};
  std::thread worker_;  // last: starts after every other member is ready
};

}  // namespace hft
