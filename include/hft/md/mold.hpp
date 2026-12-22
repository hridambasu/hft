#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <optional>
#include <vector>

#include "hft/core/types.hpp"
#include "hft/md/wire.hpp"

namespace hft::mold {

// MoldUDP64 framing: session(10) sequence(8) count(2), then `count` blocks of
// length(2) + message. The sequence number belongs to the first message in the
// packet. A request packet is the header alone, sent by the client, asking for
// `count` messages starting at `sequence`.

inline constexpr std::size_t kHeader = 20;
inline constexpr std::size_t kMaxPacket = 1400;  // below the Ethernet MTU: no IP fragments
inline constexpr std::uint16_t kEndOfSession = 0xFFFF;

using Session = std::array<char, 10>;

inline void write_header(std::byte* out, const Session& session, std::uint64_t seq,
                         std::uint16_t count) noexcept {
  std::memcpy(out, session.data(), session.size());
  store_be(out + 10, seq);
  store_be(out + 18, count);
}

struct Header {
  std::uint64_t seq;
  std::uint16_t count;
};
[[nodiscard]] inline std::optional<Header> read_header(Bytes pkt) noexcept {
  if (pkt.size() < kHeader) return std::nullopt;
  return Header{load_be<std::uint64_t>(pkt.data() + 10), load_be<std::uint16_t>(pkt.data() + 18)};
}

// Calls fn(index, message) for each block. Returns false if the packet is
// malformed; blocks before the damage have already been delivered.
template <class Fn>
bool for_each_block(Bytes pkt, std::uint16_t count, Fn&& fn) {
  std::size_t pos = kHeader;
  for (std::uint16_t i = 0; i < count; ++i) {
    if (pos + 2 > pkt.size()) return false;
    const std::size_t len = load_be<std::uint16_t>(pkt.data() + pos);
    pos += 2;
    if (pos + len > pkt.size()) return false;
    fn(i, pkt.subspan(pos, len));
    pos += len;
  }
  return true;
}

// Batches messages into packets. Everything one matching event produces leaves
// together, so receivers see the book in a consistent state at packet end.
class PacketBuilder {
 public:
  explicit PacketBuilder(const Session& session, std::uint64_t first_seq = 1)
      : session_(session), seq_(first_seq) {}

  [[nodiscard]] bool fits(std::size_t len) const noexcept {
    return size_ + 2 + len <= kMaxPacket;
  }
  // Precondition: fits(msg.size()).
  void append(Bytes msg) noexcept {
    store_be(buf_.data() + size_, static_cast<std::uint16_t>(msg.size()));
    std::memcpy(buf_.data() + size_ + 2, msg.data(), msg.size());
    size_ += 2 + msg.size();
    ++count_;
  }
  [[nodiscard]] bool empty() const noexcept { return count_ == 0; }

  // Returns the finished packet and starts the next one. The span stays valid
  // until the next append().
  [[nodiscard]] Bytes finish() noexcept {
    write_header(buf_.data(), session_, seq_, count_);
    const Bytes out(buf_.data(), size_);
    seq_ += count_;
    count_ = 0;
    size_ = kHeader;
    return out;
  }
  // Heartbeats carry the next sequence number, so a receiver can detect that the
  // last packet before a quiet period went missing.
  [[nodiscard]] Bytes heartbeat() noexcept {
    write_header(buf_.data(), session_, seq_, 0);
    return Bytes(buf_.data(), kHeader);
  }
  [[nodiscard]] std::uint64_t next_seq() const noexcept { return seq_ + count_; }

 private:
  Session session_;
  std::uint64_t seq_;
  std::uint16_t count_{0};
  std::size_t size_{kHeader};
  std::array<std::byte, kMaxPacket> buf_{};
};

// Turns packets from redundant A/B lines into one gap-free message stream.
//
//  * Whichever copy arrives first wins; the other is dropped as a duplicate.
//  * A packet from the future is parked until the hole in front of it is filled
//    by the other line or by a retransmission.
//  * While gap() is set, the owner should request those messages again, or call
//    declare_loss() to give up on them.
//
// Handler: void on_message(Bytes);  void on_packet_end();
template <class Handler>
class SequencedFeed {
 public:
  struct Stats {
    std::uint64_t packets{0};
    std::uint64_t messages{0};
    std::uint64_t duplicates{0};  // packets that added nothing new
    std::uint64_t parked{0};
    std::uint64_t gaps{0};
    std::uint64_t lost{0};        // messages given up on
    std::uint64_t malformed{0};
  };
  struct Gap {
    std::uint64_t first;
    std::uint64_t count;
  };

  explicit SequencedFeed(Handler& handler, std::uint64_t first_seq = 1, std::size_t max_parked = 512)
      : handler_(&handler), expected_(first_seq), parked_(max_parked) {}

  void on_packet(Bytes pkt) {
    const auto h = read_header(pkt);
    if (!h || pkt.size() > kMaxPacket) {
      ++stats_.malformed;
      return;
    }
    ++stats_.packets;
    const std::uint64_t count = h->count == kEndOfSession ? 0 : h->count;
    highest_ = std::max(highest_, h->seq + count);
    if (h->seq > expected_) {
      if (!in_gap_) {
        in_gap_ = true;
        ++stats_.gaps;
      }
      if (count > 0) park(pkt, *h);
      return;
    }
    if (h->seq + count <= expected_) {
      if (count > 0) ++stats_.duplicates;
      return;
    }
    deliver(pkt, *h);
    if (in_gap_) drain_parked();
  }

  // The hole at the front of the stream, if any.
  [[nodiscard]] std::optional<Gap> gap() const noexcept {
    if (!in_gap_) return std::nullopt;
    std::uint64_t end = highest_;
    for (const Parked& p : parked_) {
      if (p.used && p.header.seq < end) end = p.header.seq;
    }
    return Gap{expected_, end - expected_};
  }

  // Skips the current hole. Anything built from the stream is suspect afterwards.
  void declare_loss() {
    const auto g = gap();
    if (!g) return;
    stats_.lost += g->count;
    expected_ += g->count;
    drain_parked();
  }

  [[nodiscard]] std::uint64_t expected() const noexcept { return expected_; }
  [[nodiscard]] const Stats& stats() const noexcept { return stats_; }

 private:
  struct Parked {
    Header header{};
    std::uint16_t size{0};
    bool used{false};
    std::array<std::byte, kMaxPacket> data;
  };

  void deliver(Bytes pkt, const Header& h) {
    // The packet may straddle `expected_`: skip the messages already seen.
    const std::uint64_t skip = expected_ - h.seq;
    const bool ok = for_each_block(pkt, h.count, [&](std::uint16_t i, Bytes msg) {
      if (i < skip) return;
      handler_->on_message(msg);
      ++expected_;
      ++stats_.messages;
    });
    if (!ok) ++stats_.malformed;
    handler_->on_packet_end();
  }

  void park(Bytes pkt, const Header& h) {
    Parked* slot = nullptr;
    for (Parked& p : parked_) {
      if (p.used && p.header.seq == h.seq && p.header.count >= h.count) return;  // other line's copy
      if (!p.used && slot == nullptr) slot = &p;
    }
    if (slot == nullptr) return;  // full: retransmission will bring it back later
    slot->header = h;
    slot->size = static_cast<std::uint16_t>(pkt.size());
    slot->used = true;
    std::memcpy(slot->data.data(), pkt.data(), pkt.size());
    ++stats_.parked;
  }

  void drain_parked() {
    for (bool progress = true; progress;) {
      progress = false;
      for (Parked& p : parked_) {
        if (!p.used || p.header.seq > expected_) continue;
        p.used = false;
        if (p.header.seq + p.header.count > expected_) {
          deliver(Bytes(p.data.data(), p.size), p.header);
          progress = true;
        }
      }
    }
    in_gap_ = expected_ < highest_;
  }

  Handler* handler_;
  std::uint64_t expected_;
  std::uint64_t highest_{0};
  bool in_gap_{false};
  std::vector<Parked> parked_;
  Stats stats_;
};

}  // namespace hft::mold
