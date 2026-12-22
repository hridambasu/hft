#include <gtest/gtest.h>

#include <cmath>
#include <vector>

#include "hft/core/rng.hpp"
#include "hft/sim/backtest.hpp"
#include "hft/strategy/registry.hpp"

namespace hft {
namespace {

// ---- Risk ---------------------------------------------------------------------

OrderRequest order(Side s, Price p, Qty q) { return {.id = 1, .price = p, .qty = q, .side = s}; }

TEST(Risk, EnforcesEachLimit) {
  RiskManager r(RiskLimits{.max_order_qty = 100, .max_order_notional = 5'000, .max_position = 150,
                           .price_collar = 10, .max_open_orders = 2});
  const Exposure flat{.reference = 1'000};
  EXPECT_EQ(r.check(order(Side::Buy, 1'000, 100), flat, 0, 0), RiskResult::Ok);
  EXPECT_EQ(r.check(order(Side::Buy, 1'000, 101), flat, 0, 0), RiskResult::OrderQty);
  EXPECT_EQ(r.check(order(Side::Buy, 1'000, 0), flat, 0, 0), RiskResult::OrderQty);
  EXPECT_EQ(r.check(order(Side::Buy, 6'000, 100), {.reference = 6'000}, 0, 0), RiskResult::Notional);
  EXPECT_EQ(r.check(order(Side::Buy, 1'011, 10), flat, 0, 0), RiskResult::PriceCollar);
  EXPECT_EQ(r.check(order(Side::Sell, 989, 10), flat, 0, 0), RiskResult::PriceCollar);
  EXPECT_EQ(r.check(order(Side::Buy, 900, 10), flat, 0, 0), RiskResult::Ok);  // passive
  EXPECT_EQ(r.check(order(Side::Buy, 1'000, 10), flat, 2, 0), RiskResult::OpenOrders);
  EXPECT_EQ(r.check(order(Side::Buy, 1'000, 10), {}, 0, 0), RiskResult::NoReference);
}

TEST(Risk, PositionLimitCountsWorkingOrders) {
  RiskManager r(RiskLimits{.max_position = 150});
  const Exposure e{.position = 50, .open_buy = 60, .open_sell = 0, .reference = 1'000};
  EXPECT_EQ(r.check(order(Side::Buy, 1'000, 40), e, 0, 0), RiskResult::Ok);
  EXPECT_EQ(r.check(order(Side::Buy, 1'000, 41), e, 0, 0), RiskResult::Position);
  EXPECT_EQ(r.check(order(Side::Sell, 1'000, 200), e, 0, 0), RiskResult::Ok);  // to -150
  EXPECT_EQ(r.check(order(Side::Sell, 1'000, 201), e, 0, 0), RiskResult::Position);
}

TEST(Risk, RateLimitRefillsWithTime) {
  RiskManager r(RiskLimits{.max_orders_per_second = 10, .burst = 2});
  const Exposure e{.reference = 1'000};
  const auto o = order(Side::Buy, 1'000, 1);
  EXPECT_EQ(r.check(o, e, 0, 0), RiskResult::Ok);
  EXPECT_EQ(r.check(o, e, 0, 0), RiskResult::Ok);
  EXPECT_EQ(r.check(o, e, 0, 0), RiskResult::RateLimit);
  EXPECT_EQ(r.check(o, e, 0, 50 * kMilli), RiskResult::RateLimit);
  EXPECT_EQ(r.check(o, e, 0, 101 * kMilli), RiskResult::Ok);
}

TEST(Risk, KillSwitchLatches) {
  RiskManager r(RiskLimits{.max_loss = 100});
  EXPECT_FALSE(r.on_pnl(-99.0));
  EXPECT_TRUE(r.on_pnl(-100.0));
  EXPECT_FALSE(r.on_pnl(-200.0));  // reported once
  EXPECT_FALSE(r.on_pnl(500.0));
  EXPECT_EQ(r.check(order(Side::Buy, 1'000, 1), {.reference = 1'000}, 0, 0), RiskResult::Killed);
}

// ---- Position -------------------------------------------------------------------

TEST(Position, AccountsForFeesAndCrossesThroughZero) {
  const FeeSchedule fees{.maker = -0.2, .taker = 0.3};
  Position p;
  p.on_fill(Side::Buy, 1'000, 100, Liquidity::Maker, fees);
  EXPECT_NEAR(p.pnl(1'000), 0.20, 1e-9);  // the rebate: 100 * 0.2 ticks * $0.01
  p.on_fill(Side::Sell, 1'010, 150, Liquidity::Taker, fees);
  EXPECT_EQ(p.shares(), -50);
  // 100 shares made 10 ticks; 50 short from 1010 marked at 1005 make 5 more.
  EXPECT_NEAR(p.pnl(1'005), (100 * 10 + 50 * 5 + 20 - 45) * 0.01, 1e-9);
}

// ---- Order manager ----------------------------------------------------------------

TEST(OrderManager, TracksExposureThroughCancelFillRace) {
  OrderManager m(1, 8);
  ASSERT_TRUE(m.add({.id = 5, .price = 100, .qty = 100, .side = Side::Buy}, 0));
  EXPECT_EQ(m.find(5)->state, OrderState::PendingNew);
  EXPECT_EQ(m.open_qty(0, Side::Buy), 100);  // counts before any acknowledgement
  m.on_exec({.type = ExecType::Accepted, .id = 5});
  EXPECT_TRUE(m.begin_cancel(5));
  EXPECT_FALSE(m.begin_cancel(5));  // one cancel in flight is enough
  m.on_exec({.type = ExecType::Filled, .qty = 60, .leaves = 40, .id = 5});
  EXPECT_EQ(m.open_qty(0, Side::Buy), 40);
  m.on_exec({.type = ExecType::Filled, .qty = 40, .leaves = 0, .id = 5});
  EXPECT_TRUE(m.idle(0));
  // The cancel arrives too late; its rejection refers to an order long gone.
  EXPECT_FALSE(m.on_exec({.type = ExecType::Rejected, .reason = Reason::UnknownOrder, .id = 5}));
  EXPECT_EQ(m.open_orders(), 0U);
}

// ---- Signals ----------------------------------------------------------------------

TEST(Signals, OrderFlowImbalanceFollowsTheDefinition) {
  OrderBook b(BookConfig{});
  b.add(1, Side::Buy, 100, 50);
  b.add(2, Side::Sell, 101, 70);
  OrderFlowImbalance ofi;
  EXPECT_EQ(ofi.update(b), 0);
  b.add(3, Side::Buy, 100, 30);
  EXPECT_EQ(ofi.update(b), 30);   // more demand
  b.reduce(2, 20);
  EXPECT_EQ(ofi.update(b), 20);   // less supply
  b.remove(2);
  b.add(4, Side::Sell, 102, 10);
  EXPECT_EQ(ofi.update(b), 50);   // the ask was lifted: its whole queue is gone
  b.add(5, Side::Buy, 101, 5);
  EXPECT_EQ(ofi.update(b), 5);    // a new best bid
}

TEST(Signals, LeastSquaresRecoversWeights) {
  Rng rng(1);
  RecursiveLeastSquares<2> model(1.0, 1e3);
  for (int i = 0; i < 20'000; ++i) {
    const std::array<double, 2> x{rng.normal(), rng.normal()};
    model.update(x, 2.0 * x[0] - 0.5 * x[1] + 0.1 * rng.normal());
  }
  EXPECT_NEAR(model.weights()[0], 2.0, 0.01);
  EXPECT_NEAR(model.weights()[1], -0.5, 0.01);
}

TEST(Signals, KalmanFilterFindsTheHedgeRatio) {
  Rng rng(4);
  KalmanHedge k(KalmanHedge::Params{.noise = 1.0});
  double x = 0;
  for (int i = 0; i < 20'000; ++i) {
    x += rng.normal();
    k.update(x, 3.0 + 0.8 * x + rng.normal());
  }
  EXPECT_NEAR(k.beta(), 0.8, 0.02);
}

TEST(Signals, DecayingSumHalves) {
  DecayingSum s(kSecond);
  s.add(8.0, 0);
  EXPECT_NEAR(s.at(kSecond), 4.0, 1e-9);
  s.add(1.0, 2 * kSecond);
  EXPECT_NEAR(s.at(2 * kSecond), 3.0, 1e-9);
}

TEST(MarketMakerModel, SkewsAgainstInventoryAndWidensWithVolatility) {
  const MarketMaker::Params p;
  const auto flat = MarketMaker::model(p, 100, 0, 1.0);
  EXPECT_DOUBLE_EQ(flat.reservation, 100);
  EXPECT_LT(MarketMaker::model(p, 100, 3, 1.0).reservation, 100);
  EXPECT_GT(MarketMaker::model(p, 100, -3, 1.0).reservation, 100);
  EXPECT_GT(MarketMaker::model(p, 100, 0, 4.0).half_spread, flat.half_spread);
}

// ---- Backtest -----------------------------------------------------------------------

BacktestConfig short_run(std::uint64_t seed, int seconds = 240) {
  BacktestConfig c;
  c.seed = seed;
  c.duration = seconds * kSecond;
  return c;
}

class EveryStrategy : public ::testing::TestWithParam<std::string_view> {};

TEST_P(EveryStrategy, IsDeterministicAndRespectsLimits) {
  std::vector<BacktestResult> runs;
  for (int i = 0; i < 2; ++i) {
    with_strategy(GetParam(), [&](auto& s) {
      Backtest bt(short_run(5), s);
      runs.push_back(bt.run());
      EXPECT_TRUE(bt.exchange().book(0).validate());
    });
  }
  ASSERT_EQ(runs.size(), 2U);
  EXPECT_EQ(runs[0].pnl, runs[1].pnl);
  EXPECT_EQ(runs[0].fills, runs[1].fills);
  EXPECT_EQ(runs[0].orders, runs[1].orders);
  EXPECT_EQ(runs[0].market_messages, runs[1].market_messages);
  EXPECT_EQ(runs[0].book_errors, 0U);
  EXPECT_LE(runs[0].max_abs_position, RiskLimits{}.max_position);
  EXPECT_GT(runs[0].market_trades, 1'000U);
}
INSTANTIATE_TEST_SUITE_P(All, EveryStrategy, ::testing::ValuesIn(kStrategyNames),
                         [](const auto& i) { return std::string(i.param); });

// Keeps its own tally of fills and checks the engine's position against it.
struct Auditor {
  MarketMaker inner;
  std::int64_t position{0};
  template <class C> void on_book(C& c, SymbolId s) { inner.on_book(c, s); }
  template <class C> void on_trade(C& c, const TradePrint& t) { inner.on_trade(c, t); }
  template <class C> void on_timer(C& c) { inner.on_timer(c); }
  template <class C>
  void on_fill(C& c, const ExecReport& r) {
    position += sign(r.side) * static_cast<std::int64_t>(r.qty);
    EXPECT_EQ(position, c.position(0));
    inner.on_fill(c, r);
  }
};

struct Reckless {  // crosses the spread back and forth
  template <class C>
  void on_book(C& c, SymbolId s) {
    if (s == 0 && c.idle(0)) take_towards(c, 0, c.position(0) > 0 ? -500 : 500, 1'000);
  }
  template <class C> void on_trade(C&, const TradePrint&) {}
  template <class C> void on_fill(C&, const ExecReport&) {}
  template <class C> void on_timer(C&) {}
};

struct Eager {
  int calls{0};
  template <class C> void on_book(C&, SymbolId) { ++calls; }
  template <class C> void on_trade(C&, const TradePrint&) { ++calls; }
  template <class C> void on_fill(C&, const ExecReport&) {}
  template <class C> void on_timer(C&) { ++calls; }
};
struct NoGateway {
  void send_new(const OrderRequest&) {}
  void send_cancel(SymbolId, OrderId) {}
};

TEST(Backtest, MarketMakerQuotesPassively) {
  Auditor s;
  Backtest bt(short_run(2), s);
  const BacktestResult r = bt.run();
  EXPECT_GT(r.fills, 20U);
  EXPECT_EQ(r.maker_share, 1.0);  // post-only orders can never take
  EXPECT_LT(r.fees, 0.0);         // so it only ever earns rebates
  EXPECT_EQ(bt.engine().stats().unknown_execs, 0U);
}

TEST(Backtest, LossLimitStopsTrading) {
  Reckless s;
  BacktestConfig c = short_run(1);
  c.engine.risk.max_loss = 50;
  Backtest bt(c, s);
  const BacktestResult r = bt.run();
  EXPECT_TRUE(r.killed);
  EXPECT_EQ(bt.engine().orders().open_orders(), 0U);
  const auto at_stop = r.orders;
  c.duration *= 2;
  Reckless again;
  Backtest longer(c, again);
  EXPECT_EQ(longer.run().orders, at_stop);  // nothing is sent after the switch trips
}

TEST(Backtest, TwapCompletesOnSchedule) {
  Twap s({.quantity = 2'000, .start_after = kSecond, .duration = 60 * kSecond});
  BacktestConfig c = short_run(3, 120);
  Backtest bt(c, s);
  bt.run();
  EXPECT_EQ(s.executed(), 2'000);
  EXPECT_EQ(bt.engine().position(0), 2'000);
}

TEST(Backtest, PausedEngineSendsNothing) {
  Eager s;
  NoGateway gw;
  TradingEngine<Eager, NoGateway> e(EngineConfig{}, s, gw);
  std::array<std::byte, 64> m;
  const auto add = [&](std::uint64_t ref, Side side, Price px) {
    const auto n = itch::encode_add(m.data(), 0, ref, side, 100, itch::make_stock("ACME"), px, 0);
    e.on_message(Bytes(m.data(), n));
    e.on_packet_end();
  };
  e.set_paused(true);
  add(1, Side::Buy, 99);
  add(2, Side::Sell, 101);
  e.on_timer();
  EXPECT_EQ(s.calls, 0);
  EXPECT_EQ(e.book(0).bid(), 99);  // the book kept up all the same
  e.set_paused(false);
  add(3, Side::Buy, 100);
  EXPECT_EQ(s.calls, 1);
  EXPECT_EQ(e.mark(0), 100.5);
}

}  // namespace
}  // namespace hft
