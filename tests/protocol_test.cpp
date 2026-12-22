#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <vector>

#include "hft/core/rng.hpp"
#include "hft/md/itch.hpp"
#include "hft/md/mold.hpp"
#include "hft/oe/fix.hpp"
#include "hft/oe/order_entry.hpp"

namespace hft {
namespace {

using Buffer = std::vector<std::byte>;

// ---- ITCH -------------------------------------------------------------------

struct ItchSink : itch::HandlerBase {
  using HandlerBase::on;
  std::vector<itch::Add> adds;
  std::vector<itch::Replace> replaces;
  std::vector<itch::ExecutePrice> priced;
  void on(const itch::Add& m) { adds.push_back(m); }
  void on(const itch::Replace& m) { replaces.push_back(m); }
  void on(const itch::ExecutePrice& m) { priced.push_back(m); }
};

TEST(Itch, AddOrderMatchesThePublishedLayout) {
  std::array<std::byte, 64> b{};
  const Nanos ts = 34'200'000'000'123;  // 09:30:00, needs more than 32 bits
  ASSERT_EQ(itch::encode_add(b.data(), 7, 0x0102030405060708, Side::Sell, 300,
                             itch::make_stock("ACME"), 10'025, ts),
            36U);
  const auto at = [&](std::size_t i) { return static_cast<int>(b[i]); };
  EXPECT_EQ(at(0), 'A');
  EXPECT_EQ(at(2), 7);  // big-endian locate code
  EXPECT_EQ(at(11), 1);
  EXPECT_EQ(at(18), 8);
  EXPECT_EQ(at(19), 'S');
  EXPECT_EQ(std::string(reinterpret_cast<const char*>(&b[24]), 8), "ACME    ");
  EXPECT_EQ(load_be<std::uint32_t>(&b[32]), 1'002'500U);  // $100.25, four decimals

  ItchSink sink;
  ASSERT_TRUE(itch::decode(Bytes(b.data(), 36), sink));
  ASSERT_EQ(sink.adds.size(), 1U);
  EXPECT_EQ(sink.adds[0].ts, ts);
  EXPECT_EQ(sink.adds[0].qty, 300U);
}

TEST(Itch, DecodesTypesOurExchangeNeverSends) {
  std::array<std::byte, 64> b{};
  Writer w(b.data());
  w.put_char('C').put(std::uint16_t{1}).put(std::uint16_t{0}).put48(5);
  w.put(std::uint64_t{9}).put(std::uint32_t{40}).put(std::uint64_t{77}).put_char('Y');
  w.put(std::uint32_t{990'000});
  ItchSink sink;
  ASSERT_TRUE(itch::decode(Bytes(b.data(), 36), sink));
  ASSERT_EQ(sink.priced.size(), 1U);
  EXPECT_EQ(sink.priced[0].wire_price, 990'000U);
  EXPECT_TRUE(sink.priced[0].printable);
}

TEST(Itch, RejectsTruncatedAndSkipsUnknown) {
  std::array<std::byte, 64> b{};
  ItchSink sink;
  itch::encode_add(b.data(), 0, 1, Side::Buy, 1, itch::make_stock("X"), 1, 0);
  EXPECT_FALSE(itch::decode(Bytes(b.data(), 35), sink));
  EXPECT_FALSE(itch::decode(Bytes{}, sink));
  b[0] = std::byte{'?'};
  EXPECT_TRUE(itch::decode(Bytes(b.data(), 36), sink));
  EXPECT_TRUE(sink.adds.empty());
}

// ---- MoldUDP64 ----------------------------------------------------------------

struct Collector {
  std::vector<std::uint32_t> got;
  int packets{0};
  void on_message(Bytes m) { got.push_back(load_be<std::uint32_t>(m.data())); }
  void on_packet_end() { ++packets; }
};

std::vector<Buffer> make_packets(std::uint32_t messages, Rng& rng) {
  mold::PacketBuilder pb(mold::Session{});
  std::vector<Buffer> out;
  for (std::uint32_t i = 0; i < messages; ++i) {
    std::array<std::byte, 4> m;
    store_be(m.data(), i);
    pb.append(m);
    if (rng.chance(0.4) || i + 1 == messages) {
      const Bytes p = pb.finish();
      out.emplace_back(p.begin(), p.end());
    }
  }
  return out;
}

void expect_in_order(const std::vector<std::uint32_t>& got, std::size_t n) {
  ASSERT_EQ(got.size(), n);
  for (std::size_t i = 0; i < n; ++i) ASSERT_EQ(got[i], i);
}

TEST(SequencedFeed, ArbitratesTwoLossyLines) {
  for (std::uint64_t seed = 1; seed <= 20; ++seed) {
    Rng rng(seed);
    const auto packets = make_packets(2'000, rng);
    Collector c;
    mold::SequencedFeed<Collector> feed(c);
    // Each packet is lost on at most one line, and line B runs behind line A.
    for (std::size_t i = 0; i < packets.size() + 5; ++i) {
      if (i < packets.size() && i % 7 != 3) feed.on_packet(packets[i]);
      if (i >= 5 && (i - 5) % 7 != 5) feed.on_packet(packets[i - 5]);
    }
    expect_in_order(c.got, 2'000);
    EXPECT_FALSE(feed.gap().has_value());
    EXPECT_GT(feed.stats().duplicates, 0U);
    EXPECT_GT(feed.stats().gaps, 0U);
    EXPECT_EQ(feed.stats().lost, 0U);
  }
}

TEST(SequencedFeed, SurvivesArbitraryReordering) {
  Rng rng(5);
  auto packets = make_packets(1'000, rng);
  for (std::size_t i = packets.size() - 1; i > 0; --i) std::swap(packets[i], packets[rng.below(i + 1)]);
  Collector c;
  mold::SequencedFeed<Collector> feed(c, 1, 2'000);
  for (const auto& p : packets) feed.on_packet(p);
  expect_in_order(c.got, 1'000);
}

TEST(SequencedFeed, ReportsTheExactGapForRetransmission) {
  Rng rng(1);
  mold::PacketBuilder pb(mold::Session{});
  std::vector<Buffer> p;
  for (std::uint32_t i = 0; i < 10; ++i) {
    std::array<std::byte, 4> m;
    store_be(m.data(), i);
    pb.append(m);
    const Bytes b = pb.finish();
    p.emplace_back(b.begin(), b.end());
  }
  Collector c;
  mold::SequencedFeed<Collector> feed(c);
  feed.on_packet(p[0]);
  feed.on_packet(p[4]);
  feed.on_packet(p[7]);
  ASSERT_TRUE(feed.gap());
  EXPECT_EQ(feed.gap()->first, 2U);
  EXPECT_EQ(feed.gap()->count, 3U);
  feed.on_packet(p[1]);
  feed.on_packet(p[2]);
  feed.on_packet(p[3]);  // releases the parked p[4]
  EXPECT_EQ(feed.gap()->first, 6U);
  EXPECT_EQ(feed.gap()->count, 2U);
  feed.declare_loss();
  EXPECT_EQ(feed.stats().lost, 2U);
  EXPECT_EQ(c.got, (std::vector<std::uint32_t>{0, 1, 2, 3, 4, 7}));
  EXPECT_FALSE(feed.gap());
}

TEST(SequencedFeed, HeartbeatExposesALostTail) {
  Rng rng(1);
  mold::PacketBuilder pb(mold::Session{});
  std::array<std::byte, 4> m{};
  pb.append(m);
  (void)pb.finish();  // lost on both lines, and nothing follows
  Collector c;
  mold::SequencedFeed<Collector> feed(c);
  feed.on_packet(pb.heartbeat());
  ASSERT_TRUE(feed.gap());
  EXPECT_EQ(feed.gap()->first, 1U);
  EXPECT_EQ(feed.gap()->count, 1U);
}

struct ByteCounter {
  std::size_t bytes{0};
  void on_message(Bytes m) {
    for (const std::byte b : m) bytes += b != std::byte{0};  // touch it all, for ASan
  }
  void on_packet_end() {}
};

TEST(SequencedFeed, RandomBytesDoNotCrashIt) {
  Rng rng(11);
  ByteCounter c;
  mold::SequencedFeed<ByteCounter> feed(c, 1, 16);
  for (int i = 0; i < 20'000; ++i) {
    Buffer b(rng.below(80));
    for (auto& x : b) x = static_cast<std::byte>(rng.next());
    if (b.size() >= 20) {  // plausible header, damaged body
      store_be(b.data() + 10, feed.expected() + rng.below(3));
      store_be(b.data() + 18, static_cast<std::uint16_t>(rng.below(5)));
      for (std::size_t k = 20; k + 6 < b.size(); k += 6) {
        store_be(b.data() + k, static_cast<std::uint16_t>(rng.chance(0.9) ? 4 : rng.below(100)));
      }
    }
    feed.on_packet(b);
    if (feed.gap() && rng.chance(0.1)) feed.declare_loss();
  }
  EXPECT_GT(feed.stats().malformed, 0U);
}

// ---- Order entry ----------------------------------------------------------------

struct OeSink {
  std::vector<OrderRequest> orders;
  std::vector<oe::Cancel> cancels;
  std::vector<oe::Replace> replaces;
  std::vector<ExecReport> reports;
  std::vector<oe::Welcome> welcomes;
  int logins{0};
  void on(const oe::Login&) { ++logins; }
  void on(const oe::Welcome& m) { welcomes.push_back(m); }
  void on(const OrderRequest& m) { orders.push_back(m); }
  void on(const oe::Cancel& m) { cancels.push_back(m); }
  void on(const oe::Replace& m) { replaces.push_back(m); }
  void on(const ExecReport& m) { reports.push_back(m); }
};

TEST(OrderEntry, RoundTripsThroughAnyTcpSegmentation) {
  const OrderRequest order{.id = make_order_id(3, 9), .price = -5, .qty = 70, .symbol = 2,
                           .side = Side::Sell, .type = OrderType::Limit, .tif = TimeInForce::FOK,
                           .post_only = true};
  const ExecReport report{.type = ExecType::Filled, .reason = Reason::SelfTrade,
                          .liquidity = Liquidity::Maker, .side = Side::Sell, .symbol = 1,
                          .qty = 10, .leaves = 20, .id = 30, .orig_id = 40, .price = 50,
                          .match_id = 60, .ts = 70};
  Buffer stream;
  const auto add = [&](const oe::Frame& f) {
    stream.insert(stream.end(), f.data.begin(), f.data.begin() + static_cast<long>(f.size));
  };
  for (int i = 0; i < 50; ++i) {
    add(oe::encode(oe::Login{}));
    add(oe::encode(oe::Welcome{5, 3}));
    add(oe::encode(order));
    add(oe::encode(oe::Cancel{4, 99}));
    add(oe::encode(oe::Replace{1, 2, 3, 4, 5}));
    add(oe::encode(report));
  }
  Rng rng(2);
  OeSink sink;
  oe::FrameReader reader(256);
  for (std::size_t pos = 0; pos < stream.size();) {
    const auto room = reader.writable();
    const std::size_t n = std::min({room.size(), stream.size() - pos, 1 + rng.below(90)});
    std::copy_n(stream.begin() + static_cast<long>(pos), n, room.begin());
    reader.commit(n);
    pos += n;
    while (const auto body = reader.next()) ASSERT_TRUE(oe::decode(*body, sink));
    ASSERT_FALSE(reader.corrupt());
  }
  EXPECT_EQ(sink.logins, 50);
  ASSERT_EQ(sink.orders.size(), 50U);
  EXPECT_EQ(sink.orders[49].id, order.id);
  EXPECT_EQ(sink.orders[49].price, -5);
  EXPECT_EQ(sink.orders[49].tif, TimeInForce::FOK);
  EXPECT_TRUE(sink.orders[49].post_only);
  EXPECT_EQ(sink.cancels.at(49).id, 99U);
  EXPECT_EQ(sink.replaces.at(49).new_id, 3U);
  EXPECT_EQ(sink.reports.at(49), report);
  EXPECT_EQ(sink.welcomes.at(49).owner, 5U);
}

TEST(OrderEntry, RefusesBadEnumsAndSizes) {
  OeSink sink;
  oe::Frame f = oe::encode(OrderRequest{.id = 1, .price = 1, .qty = 1});
  EXPECT_FALSE(oe::decode(f.bytes().subspan(2, f.size - 3), sink));
  f.data[2 + 1 + 22] = std::byte{9};  // side
  EXPECT_FALSE(oe::decode(f.bytes().subspan(2), sink));
  EXPECT_FALSE(oe::decode(Bytes{}, sink));
  EXPECT_TRUE(sink.orders.empty());
}

TEST(OrderEntry, FlagsOversizedFrames) {
  oe::FrameReader r(1024);
  store_be(r.writable().data(), std::uint16_t{60'000});
  r.commit(2);
  EXPECT_FALSE(r.next());
  EXPECT_TRUE(r.corrupt());
}

// ---- FIX --------------------------------------------------------------------------

std::string soh(std::string s) {
  std::replace(s.begin(), s.end(), '|', fix::kSoh);
  return s;
}

TEST(Fix, ParsesAKnownMessage) {
  // Checksum worked out by hand: byte sum of everything before "10=", mod 256.
  const std::string body = soh("35=0|49=A|56=B|34=1|");
  const std::string head = soh("8=FIX.4.4|9=" + std::to_string(body.size()) + "|") + body;
  unsigned sum = 0;
  for (const char ch : head) sum += static_cast<unsigned char>(ch);
  char tail[8];
  std::snprintf(tail, sizeof tail, "10=%03u", sum % 256);
  fix::Message m;
  const std::string text = head + tail + fix::kSoh;
  ASSERT_EQ(m.parse(text), fix::Error::None);
  EXPECT_EQ(m.get(35), "0");
  EXPECT_EQ(m.get_uint(34), 1U);
  EXPECT_EQ(m.get(999), "");
  EXPECT_EQ(m.field_count(), 6U);
}

TEST(Fix, BuilderAndParserAgree) {
  const std::string s =
      fix::Builder().add(35, "D").add(55, "ACME").add(38, 500).add_price(44, 10'005).finish();
  fix::Message m;
  const std::string two = s + s;  // back to back in one buffer
  ASSERT_EQ(m.parse(two), fix::Error::None);
  EXPECT_EQ(m.size(), s.size());
  EXPECT_EQ(m.get(44), "100.05");
  EXPECT_EQ(m.get_price(44), 10'005);
  EXPECT_EQ(m.parse(std::string_view(two).substr(m.size())), fix::Error::None);
}

TEST(Fix, EveryPrefixIsIncompleteAndEveryBitFlipIsCaught) {
  const std::string s = fix::Builder().add(35, "D").add(55, "ACME").add(38, 500).finish();
  fix::Message m;
  for (std::size_t n = 0; n < s.size(); ++n) {
    EXPECT_EQ(m.parse(std::string_view(s).substr(0, n)), fix::Error::Incomplete) << n;
  }
  for (std::size_t i = 0; i < s.size(); ++i) {
    std::string bad = s;
    bad[i] = static_cast<char>(bad[i] ^ 1);
    EXPECT_NE(m.parse(bad), fix::Error::None) << i;
  }
}

TEST(Fix, PricesConvertExactly) {
  using M = fix::Message;
  EXPECT_EQ(M::to_ticks("100"), 10'000);
  EXPECT_EQ(M::to_ticks("100.5"), 10'050);
  EXPECT_EQ(M::to_ticks("0.07"), 7);
  EXPECT_EQ(M::to_ticks("-1.25"), -125);
  EXPECT_EQ(M::to_ticks("1.2500"), 125);
  EXPECT_FALSE(M::to_ticks("1.255"));
  EXPECT_FALSE(M::to_ticks(""));
  EXPECT_FALSE(M::to_ticks("1.x"));
  EXPECT_FALSE(M::to_ticks("abc"));
}

TEST(Fix, DropCopyIsValid) {
  const ExecReport r{.type = ExecType::Filled, .liquidity = Liquidity::Maker, .side = Side::Sell,
                     .qty = 100, .leaves = 50, .id = 7, .price = 9'999, .match_id = 3};
  fix::Message m;
  const std::string text = fix::drop_copy(r, "ACME", "HFT", 1);
  ASSERT_EQ(m.parse(text), fix::Error::None);
  EXPECT_EQ(m.get(39), "1");
  EXPECT_EQ(m.get(54), "2");
  EXPECT_EQ(m.get_price(31), 9'999);
}

}  // namespace
}  // namespace hft
