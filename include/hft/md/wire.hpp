#pragma once

#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <type_traits>

namespace hft {

using Bytes = std::span<const std::byte>;

// Network byte order loads and stores. memcpy avoids the undefined behaviour of
// casting a packet pointer to an integer pointer, and compiles to one mov+bswap.
template <std::unsigned_integral T>
[[nodiscard]] constexpr T byteswap(T v) noexcept {
  if constexpr (sizeof(T) == 1) return v;
  else if constexpr (sizeof(T) == 2) return __builtin_bswap16(v);
  else if constexpr (sizeof(T) == 4) return __builtin_bswap32(v);
  else return __builtin_bswap64(v);
}

template <std::unsigned_integral T>
[[nodiscard]] inline T load_be(const std::byte* p) noexcept {
  T v;
  std::memcpy(&v, p, sizeof(T));
  if constexpr (std::endian::native == std::endian::little) v = byteswap(v);
  return v;
}

template <std::unsigned_integral T>
inline void store_be(std::byte* p, T v) noexcept {
  if constexpr (std::endian::native == std::endian::little) v = byteswap(v);
  std::memcpy(p, &v, sizeof(T));
}

// ITCH timestamps are 48-bit.
[[nodiscard]] inline std::uint64_t load_be48(const std::byte* p) noexcept {
  return (static_cast<std::uint64_t>(load_be<std::uint16_t>(p)) << 32) |
         load_be<std::uint32_t>(p + 2);
}
inline void store_be48(std::byte* p, std::uint64_t v) noexcept {
  store_be<std::uint16_t>(p, static_cast<std::uint16_t>(v >> 32));
  store_be<std::uint32_t>(p + 2, static_cast<std::uint32_t>(v));
}

// Sequential writer/reader for fixed-layout messages. Bounds are the caller's
// job: messages have constant sizes that are checked once, up front.
class Writer {
 public:
  explicit Writer(std::byte* p) noexcept : p_(p) {}
  template <std::unsigned_integral T>
  Writer& put(T v) noexcept {
    store_be(p_, v);
    p_ += sizeof(T);
    return *this;
  }
  template <class E>
    requires std::is_enum_v<E>
  Writer& put(E e) noexcept {
    return put(static_cast<std::make_unsigned_t<std::underlying_type_t<E>>>(e));
  }
  Writer& put_char(char c) noexcept { return put(static_cast<std::uint8_t>(c)); }
  Writer& put48(std::uint64_t v) noexcept {
    store_be48(p_, v);
    p_ += 6;
    return *this;
  }

 private:
  std::byte* p_;
};

class Reader {
 public:
  explicit Reader(const std::byte* p) noexcept : p_(p) {}
  template <std::unsigned_integral T>
  [[nodiscard]] T get() noexcept {
    const T v = load_be<T>(p_);
    p_ += sizeof(T);
    return v;
  }
  [[nodiscard]] char get_char() noexcept { return static_cast<char>(get<std::uint8_t>()); }
  [[nodiscard]] std::uint64_t get48() noexcept {
    const std::uint64_t v = load_be48(p_);
    p_ += 6;
    return v;
  }
  Reader& skip(std::size_t n) noexcept {
    p_ += n;
    return *this;
  }

 private:
  const std::byte* p_;
};

}  // namespace hft
