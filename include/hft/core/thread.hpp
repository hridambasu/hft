#pragma once

#include <pthread.h>
#include <sched.h>
#include <thread>

#if defined(__x86_64__)
#include <immintrin.h>
#endif

namespace hft {

// Pins the calling thread to one core. Returns false if the core does not exist
// or the process is not allowed to use it.
inline bool pin_to_core(int core) noexcept {
#if defined(__linux__)
  if (core < 0 || core >= CPU_SETSIZE) return false;
  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(static_cast<unsigned>(core), &set);
  return pthread_setaffinity_np(pthread_self(), sizeof(set), &set) == 0;
#else
  (void)core;
  return false;
#endif
}

inline void cpu_relax() noexcept {
#if defined(__x86_64__)
  _mm_pause();
#elif defined(__aarch64__)
  __asm__ __volatile__("yield");
#endif
}

// Spins briefly, then yields. On an isolated core you would spin forever; this
// keeps the demo usable on a laptop where threads outnumber free cores.
class Backoff {
 public:
  explicit Backoff(unsigned spin_limit = 256) noexcept : limit_(spin_limit) {}
  void idle() noexcept {
    if (spins_ < limit_) {
      ++spins_;
      cpu_relax();
    } else {
      std::this_thread::yield();
    }
  }
  void reset() noexcept { spins_ = 0; }

 private:
  unsigned limit_;
  unsigned spins_{0};
};

}  // namespace hft
