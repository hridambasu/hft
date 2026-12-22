#include <gtest/gtest.h>

#include <vector>

#include "hft/core/rng.hpp"
#include "hft/exchange/exchange.hpp"
#include "hft/md/book_builder.hpp"
#include "reference_engine.hpp"

namespace hft {
namespace {

// Collects everything an Exchange emits and mirrors the public feed into a
// client-side book.
struct Harness {
  std::vector<ExecReport> reports;
  std::vector<TradePrint> prints;
  BookBuilder<Harness> client;
  mold::SequencedFeed<Harness> feed;
  Exchange<Harness> exchange;

  explicit Harness(BookConfig cfg = {})
      : client(1, cfg, *this), feed(*this), exchange({.symbols = {"TEST"}, .book = cfg}, *this) {
    exchange.open(0);
  }
  Harness(const Harness&) = delete;

  void on_packet(Bytes p) { feed.on_packet(p); }
  void on_exec(const ExecReport& r) { reports.push_back(r); }
  void on_message(Bytes m) { client.on_message(m); }
  void on_packet_end() {}
  void on_trade_print(const TradePrint& t) { prints.push_back(t); }

  std::vector<ExecReport> submit(const OrderRequest& r) {
    reports.clear();
    exchange.submit(r, 1);
    exchange.flush();
    return reports;
  }
  std::vector<ExecReport> limit(OrderId id, Side s, Price p, Qty q,
                                TimeInForce tif = TimeInForce::Day, bool post = false) {
    return submit({.id = id, .price = p, .qty = q, .side = s, .tif = tif, .post_only = post});
  }
  const OrderBook& book() const { return exchange.book(0); }
};

constexpr OrderId A(std::uint64_t t) { return make_order_id(1, t); }
constexpr OrderId B(std::uint64_t t) { return make_order_id(2, t); }

TEST(Matching, RestsThenFillsInPriceTimeOrder) {
  Harness h;
  h.limit(A(1), Side::Sell, 101, 100);
  h.limit(A(2), Side::Sell, 100, 100);
  h.limit(A(3), Side::Sell, 100, 100);
  const auto r = h.limit(B(1), Side::Buy, 101, 250);
  ASSERT_EQ(r.size(), 7U);  // accept, then three maker/taker pairs
  EXPECT_EQ(r[1].id, A(2));
  EXPECT_EQ(r[1].price, 100);
  EXPECT_EQ(r[3].id, A(3));
  EXPECT_EQ(r[5].id, A(1));
  EXPECT_EQ(r[5].price, 101);
  EXPECT_EQ(r[5].leaves, 50U);
  EXPECT_EQ(r[6].leaves, 0U);
  EXPECT_EQ(h.book().ask(), 101);
  EXPECT_EQ(h.book().best_qty(Side::Sell), 50U);
}

TEST(Matching, TakerGetsTheRestingPrice) {
  Harness h;
  h.limit(A(1), Side::Buy, 105, 10);
  const auto r = h.limit(B(1), Side::Sell, 100, 10);
  EXPECT_EQ(r.at(2).price, 105);
  EXPECT_EQ(r.at(2).liquidity, Liquidity::Taker);
}

TEST(Matching, IocCancelsTheRemainder) {
  Harness h;
  h.limit(A(1), Side::Sell, 100, 30);
  const auto r = h.limit(B(1), Side::Buy, 100, 50, TimeInForce::IOC);
  EXPECT_EQ(r.back().type, ExecType::Canceled);
  EXPECT_EQ(r.back().reason, Reason::IocRemainder);
  EXPECT_EQ(r.back().qty, 20U);
  EXPECT_FALSE(h.book().has(Side::Buy));
}

TEST(Matching, FokIsAllOrNothing) {
  Harness h;
  h.limit(A(1), Side::Sell, 100, 30);
  h.limit(A(2), Side::Sell, 101, 30);
  auto r = h.limit(B(1), Side::Buy, 100, 40, TimeInForce::FOK);
  ASSERT_EQ(r.size(), 1U);
  EXPECT_EQ(r[0].reason, Reason::FokUnfillable);
  EXPECT_EQ(h.book().best_qty(Side::Sell), 30U);
  r = h.limit(B(2), Side::Buy, 101, 40, TimeInForce::FOK);
  EXPECT_EQ(r.back().type, ExecType::Filled);
  EXPECT_EQ(r.back().leaves, 0U);
}

TEST(Matching, FokDoesNotCountOwnOrders) {
  Harness h;
  h.limit(B(1), Side::Sell, 100, 50);
  h.limit(A(1), Side::Sell, 100, 10);
  const auto r = h.limit(B(2), Side::Buy, 100, 50, TimeInForce::FOK);
  EXPECT_EQ(r.at(0).reason, Reason::FokUnfillable);
  EXPECT_EQ(h.book().best_qty(Side::Sell), 60U);  // nothing was touched
}

TEST(Matching, PostOnlyNeverTakes) {
  Harness h;
  h.limit(A(1), Side::Sell, 100, 10);
  EXPECT_EQ(h.limit(B(1), Side::Buy, 100, 10, TimeInForce::Day, true).at(0).reason,
            Reason::WouldCross);
  EXPECT_EQ(h.limit(B(2), Side::Buy, 99, 10, TimeInForce::Day, true).at(0).type,
            ExecType::Accepted);
}

TEST(Matching, MarketOrderWalksTheBook) {
  Harness h;
  h.limit(A(1), Side::Buy, 99, 10);
  h.limit(A(2), Side::Buy, 90, 10);
  const auto r = h.submit({.id = B(1), .qty = 25, .side = Side::Sell, .type = OrderType::Market});
  EXPECT_EQ(r.back().reason, Reason::IocRemainder);
  EXPECT_EQ(r.back().qty, 5U);
  EXPECT_FALSE(h.book().has(Side::Buy));
}

TEST(Matching, SelfTradePreventionCancelsTheRestingOrder) {
  Harness h;
  h.limit(B(1), Side::Sell, 100, 10);
  h.limit(A(1), Side::Sell, 100, 10);
  const auto r = h.limit(B(2), Side::Buy, 100, 10);
  EXPECT_EQ(r.at(1).id, B(1));
  EXPECT_EQ(r.at(1).reason, Reason::SelfTrade);
  EXPECT_EQ(r.at(2).id, A(1));
  EXPECT_EQ(h.book().size(), 0U);
}

TEST(Matching, ReplaceKeepsPriorityOnlyWhenShrinking) {
  Harness h;
  h.limit(A(1), Side::Buy, 100, 50);
  h.limit(A(2), Side::Buy, 100, 50);
  h.exchange.replace(0, A(1), A(3), 100, 20, 1);  // smaller: keeps its place
  EXPECT_EQ(h.book().front(Side::Buy)->id, A(3));
  h.exchange.replace(0, A(3), A(4), 100, 60, 1);  // larger: goes to the back
  EXPECT_EQ(h.book().front(Side::Buy)->id, A(2));
  EXPECT_EQ(h.book().best_qty(Side::Buy), 110U);
}

TEST(Matching, ReplaceCanTrade) {
  Harness h;
  h.limit(A(1), Side::Sell, 105, 10);
  h.limit(B(1), Side::Buy, 100, 10);
  h.reports.clear();
  h.exchange.replace(0, B(1), B(2), 105, 10, 1);
  h.exchange.flush();
  EXPECT_EQ(h.reports.at(0).type, ExecType::Replaced);
  EXPECT_EQ(h.reports.at(0).orig_id, B(1));
  EXPECT_EQ(h.reports.back().type, ExecType::Filled);
  EXPECT_EQ(h.book().size(), 0U);
  EXPECT_EQ(h.client.book(0).size(), 0U);
}

TEST(Matching, RejectsBadInput) {
  Harness h({.min_price = 100, .levels = 100, .max_orders = 2});
  EXPECT_EQ(h.limit(A(1), Side::Buy, 99, 1).at(0).reason, Reason::BadPrice);
  EXPECT_EQ(h.limit(A(1), Side::Buy, 200, 1).at(0).reason, Reason::BadPrice);
  EXPECT_EQ(h.limit(A(1), Side::Buy, 150, 0).at(0).reason, Reason::BadQty);
  h.limit(A(1), Side::Buy, 150, 1);
  EXPECT_EQ(h.limit(A(1), Side::Buy, 150, 1).at(0).reason, Reason::DuplicateId);
  h.limit(A(2), Side::Buy, 151, 1);
  EXPECT_EQ(h.limit(A(3), Side::Buy, 152, 1).at(0).reason, Reason::BookFull);
  h.reports.clear();
  h.exchange.cancel(0, A(9), 1);
  h.exchange.cancel(7, A(1), 1);
  EXPECT_EQ(h.reports.at(0).reason, Reason::UnknownOrder);
  EXPECT_EQ(h.reports.at(1).reason, Reason::UnknownSymbol);
}

TEST(Matching, CancelOnDisconnectTakesOnlyThatOwner) {
  Harness h;
  h.limit(A(1), Side::Buy, 100, 1);
  h.limit(A(2), Side::Sell, 110, 1);
  h.limit(B(1), Side::Buy, 100, 1);
  h.exchange.cancel_all(1, 1);
  EXPECT_EQ(h.book().size(), 1U);
  EXPECT_NE(h.book().find(B(1)), nullptr);
}

TEST(Matching, FeedCarriesPrintsButNoOwnerIds) {
  Harness h;
  h.limit(A(1), Side::Sell, 100, 30);
  h.limit(B(1), Side::Buy, 100, 10);
  ASSERT_EQ(h.prints.size(), 1U);
  EXPECT_EQ(h.prints[0].aggressor, Side::Buy);
  EXPECT_EQ(h.prints[0].price, 100);
  EXPECT_EQ(h.prints[0].qty, 10U);
  EXPECT_EQ(h.client.book(0).find(A(1)), nullptr);
  EXPECT_NE(h.client.book(0).find(1), nullptr);
}

ref::ReferenceEngine::Levels levels(const OrderBook& b, Side s) {
  ref::ReferenceEngine::Levels out;
  b.for_each_level(s, ~0U, [&](Price p, std::uint64_t q, std::uint32_t) { out.emplace_back(p, q); });
  return out;
}

// Random orders through the engine and an independent implementation. Every
// execution report must match, and the book a client rebuilds from the public
// feed must equal the exchange's own.
class Differential : public ::testing::TestWithParam<std::uint64_t> {};

TEST_P(Differential, MatchesReferenceAndFeedRebuildsTheBook) {
  const BookConfig cfg{.min_price = 1, .levels = 200, .max_orders = 4096};
  Harness h(cfg);
  ref::ReferenceEngine model(cfg);
  Rng rng(GetParam());
  std::vector<OrderId> ids;
  std::uint64_t token = 1;

  for (int i = 0; i < 30'000; ++i) {
    h.reports.clear();
    model.reports.clear();
    const double u = rng.uniform();
    const auto owner = static_cast<OwnerId>(1 + rng.below(3));
    const auto price = static_cast<Price>(90 + rng.below(21));
    const auto qty = static_cast<Qty>(rng.below(20));  // sometimes zero
    if (u < 0.60 || ids.empty()) {
      OrderRequest r{.id = make_order_id(owner, token++), .price = price, .qty = qty,
                     .side = rng.chance(0.5) ? Side::Buy : Side::Sell};
      if (rng.chance(0.1)) r.type = OrderType::Market;
      if (rng.chance(0.2)) r.tif = rng.chance(0.5) ? TimeInForce::IOC : TimeInForce::FOK;
      if (rng.chance(0.1)) r.post_only = true;
      if (rng.chance(0.02)) r.price = 500;
      ids.push_back(r.id);
      h.exchange.submit(r, 0);
      model.submit(r);
    } else if (u < 0.85) {
      const OrderId id = ids[rng.below(ids.size())];
      h.exchange.cancel(0, id, 0);
      model.cancel(id);
    } else {
      const OrderId old_id = ids[ids.size() - 1 - rng.below(std::min<std::size_t>(ids.size(), 50))];
      const OrderId new_id = make_order_id(rng.chance(0.98) ? owner_of(old_id) : owner, token++);
      ids.push_back(new_id);
      h.exchange.replace(0, old_id, new_id, price, qty, 0);
      model.replace(old_id, new_id, price, qty);
    }
    h.exchange.flush();
    ASSERT_EQ(h.reports, model.reports) << "step " << i;
    if (i % 100 != 0) continue;
    ASSERT_TRUE(h.book().validate());
    ASSERT_TRUE(h.client.book(0).validate());
    ASSERT_EQ(h.client.errors(), 0U);
    ASSERT_EQ(h.book().size(), model.size());
    for (const Side s : {Side::Buy, Side::Sell}) {
      ASSERT_EQ(levels(h.book(), s), model.levels(s));
      ASSERT_EQ(levels(h.client.book(0), s), model.levels(s));
    }
    if (h.book().two_sided()) {
      ASSERT_LT(h.book().bid(), h.book().ask());
    }
  }
}
INSTANTIATE_TEST_SUITE_P(Seeds, Differential, ::testing::Range<std::uint64_t>(1, 9));

}  // namespace
}  // namespace hft
