#pragma once

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "hft/md/wire.hpp"

namespace hft::net {

class Fd {
 public:
  Fd() = default;
  explicit Fd(int fd) noexcept : fd_(fd) {}
  ~Fd() { reset(); }
  Fd(Fd&& o) noexcept : fd_(std::exchange(o.fd_, -1)) {}
  Fd& operator=(Fd&& o) noexcept {
    if (this != &o) {
      reset();
      fd_ = std::exchange(o.fd_, -1);
    }
    return *this;
  }
  [[nodiscard]] int get() const noexcept { return fd_; }
  explicit operator bool() const noexcept { return fd_ >= 0; }
  void reset() noexcept {
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
  }

 private:
  int fd_{-1};
};

[[noreturn]] inline void fail(const std::string& what) {
  throw std::system_error(errno, std::generic_category(), what);
}

// Parses "1.2.3.4:5678". Throws std::invalid_argument on anything else.
[[nodiscard]] inline sockaddr_in parse_endpoint(std::string_view text) {
  const std::size_t colon = text.rfind(':');
  sockaddr_in a{};
  a.sin_family = AF_INET;
  std::uint16_t port = 0;
  if (colon != std::string_view::npos) {
    const std::string host(text.substr(0, colon));
    const char* first = text.data() + colon + 1;
    const char* last = text.data() + text.size();
    const auto [end, ec] = std::from_chars(first, last, port);
    if (ec == std::errc{} && end == last && port != 0 &&
        ::inet_pton(AF_INET, host.c_str(), &a.sin_addr) == 1) {
      a.sin_port = htons(port);
      return a;
    }
  }
  throw std::invalid_argument("expected IPv4 address:port, got '" + std::string(text) + "'");
}

[[nodiscard]] inline bool is_multicast(const sockaddr_in& a) noexcept {
  return IN_MULTICAST(ntohl(a.sin_addr.s_addr));
}

template <class T>
void set_option(int fd, int level, int name, const T& value, const char* what) {
  if (::setsockopt(fd, level, name, &value, sizeof value) != 0) fail(what);
}

inline void set_nonblocking(int fd) {
  const int flags = ::fcntl(fd, F_GETFL, 0);
  if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) fail("fcntl(O_NONBLOCK)");
}

// Sends datagrams to one destination, unicast or multicast.
class UdpSender {
 public:
  UdpSender(std::string_view dest, const std::string& interface) : dest_(parse_endpoint(dest)) {
    fd_ = Fd(::socket(AF_INET, SOCK_DGRAM, 0));
    if (!fd_) fail("socket(udp)");
    if (is_multicast(dest_)) {
      in_addr ifc{};
      if (::inet_pton(AF_INET, interface.c_str(), &ifc) != 1) {
        throw std::invalid_argument("bad interface address '" + interface + "'");
      }
      set_option(fd_.get(), IPPROTO_IP, IP_MULTICAST_IF, ifc, "IP_MULTICAST_IF");
      set_option(fd_.get(), IPPROTO_IP, IP_MULTICAST_TTL, 1, "IP_MULTICAST_TTL");
      set_option(fd_.get(), IPPROTO_IP, IP_MULTICAST_LOOP, 1, "IP_MULTICAST_LOOP");
    }
    if (::connect(fd_.get(), reinterpret_cast<const sockaddr*>(&dest_), sizeof dest_) != 0) {
      fail("connect(udp)");
    }
  }
  // Fire and forget, as a multicast publisher is: loss is the receiver's to repair.
  void send(Bytes b) noexcept { (void)::send(fd_.get(), b.data(), b.size(), MSG_DONTWAIT); }

 private:
  sockaddr_in dest_;
  Fd fd_;
};

// Non-blocking datagram socket bound to a local port or joined to a group.
[[nodiscard]] inline Fd udp_receiver(std::string_view listen, const std::string& interface) {
  const sockaddr_in addr = parse_endpoint(listen);
  Fd fd(::socket(AF_INET, SOCK_DGRAM, 0));
  if (!fd) fail("socket(udp)");
  set_option(fd.get(), SOL_SOCKET, SO_REUSEADDR, 1, "SO_REUSEADDR");
  const int buffer = 8 << 20;  // the kernel may cap this; a burst must fit somewhere
  (void)::setsockopt(fd.get(), SOL_SOCKET, SO_RCVBUF, &buffer, sizeof buffer);
  // Binding to the group address keeps other groups on the same port out.
  if (::bind(fd.get(), reinterpret_cast<const sockaddr*>(&addr), sizeof addr) != 0) {
    fail("bind " + std::string(listen));
  }
  if (is_multicast(addr)) {
    ip_mreq m{};
    m.imr_multiaddr = addr.sin_addr;
    if (::inet_pton(AF_INET, interface.c_str(), &m.imr_interface) != 1) {
      throw std::invalid_argument("bad interface address '" + interface + "'");
    }
    set_option(fd.get(), IPPROTO_IP, IP_ADD_MEMBERSHIP, m, "IP_ADD_MEMBERSHIP");
  }
  set_nonblocking(fd.get());
  return fd;
}

[[nodiscard]] inline Fd tcp_listen(std::string_view listen) {
  const sockaddr_in addr = parse_endpoint(listen);
  Fd fd(::socket(AF_INET, SOCK_STREAM, 0));
  if (!fd) fail("socket(tcp)");
  set_option(fd.get(), SOL_SOCKET, SO_REUSEADDR, 1, "SO_REUSEADDR");
  if (::bind(fd.get(), reinterpret_cast<const sockaddr*>(&addr), sizeof addr) != 0) {
    fail("bind " + std::string(listen));
  }
  if (::listen(fd.get(), 16) != 0) fail("listen");
  set_nonblocking(fd.get());
  return fd;
}

// Nagle's algorithm would hold a small order back waiting for more data.
inline void prepare_session(int fd) {
  set_option(fd, IPPROTO_TCP, TCP_NODELAY, 1, "TCP_NODELAY");
  set_nonblocking(fd);
}

[[nodiscard]] inline Fd tcp_connect(std::string_view peer) {
  const sockaddr_in addr = parse_endpoint(peer);
  Fd fd(::socket(AF_INET, SOCK_STREAM, 0));
  if (!fd) fail("socket(tcp)");
  if (::connect(fd.get(), reinterpret_cast<const sockaddr*>(&addr), sizeof addr) != 0) {
    fail("connect " + std::string(peer));
  }
  prepare_session(fd.get());
  return fd;
}

enum class IoStatus : std::uint8_t { Ok, WouldBlock, Closed };

struct IoResult {
  IoStatus status;
  std::size_t bytes{0};
};

[[nodiscard]] inline IoResult classify(ssize_t n, bool stream) noexcept {
  if (n > 0) return {IoStatus::Ok, static_cast<std::size_t>(n)};
  if (n == 0) return {stream ? IoStatus::Closed : IoStatus::Ok, 0};
  if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return {IoStatus::WouldBlock};
  // An ICMP error from an earlier datagram says nothing about this socket.
  if (!stream) return {IoStatus::WouldBlock};
  return {IoStatus::Closed};
}

[[nodiscard]] inline IoResult read_stream(int fd, std::span<std::byte> into) noexcept {
  return classify(::recv(fd, into.data(), into.size(), 0), true);
}
[[nodiscard]] inline IoResult write_stream(int fd, Bytes b) noexcept {
  return classify(::send(fd, b.data(), b.size(), MSG_NOSIGNAL), true);
}
[[nodiscard]] inline IoResult read_datagram(int fd, std::span<std::byte> into,
                                            sockaddr_in* from = nullptr) noexcept {
  socklen_t len = sizeof(sockaddr_in);
  return classify(::recvfrom(fd, into.data(), into.size(), 0, reinterpret_cast<sockaddr*>(from),
                             from ? &len : nullptr),
                  false);
}

}  // namespace hft::net
