# Strategies

Prices are in ticks of $0.01. Fees default to a 0.20-tick maker rebate and a
0.30-tick taker fee per share.

The simulated symbols are ACME, ZETA (cointegrated with ACME) and ACME.B (ACME on
a slower venue).

## Writing one

A strategy is a class with four templated callbacks. No base class is needed:

```cpp
struct MyStrategy {
  template <class Ctx> void on_book(Ctx& ctx, SymbolId symbol) {
    const OrderBook& b = ctx.book(symbol);
    if (b.two_sided() && ctx.idle(symbol)) ctx.send(symbol, Side::Buy, b.bid(), 100);
  }
  template <class Ctx> void on_trade(Ctx&, const TradePrint&) {}
  template <class Ctx> void on_fill(Ctx&, const ExecReport&) {}
  template <class Ctx> void on_timer(Ctx&) {}
};
```

Add it to `strategy/registry.hpp` and both `hft_backtest` and `hft_trader` can run it.
`ctx.send` returns 0 when risk refuses the order.

## Market maker

[`market_maker.hpp`](../include/hft/strategy/market_maker.hpp), after Avellaneda and
Stoikov, *High-frequency trading in a limit order book* (2008).

```
reservation price   r = s - q γ σ² τ
half spread         h = γ σ² τ / 2 + ln(1 + γ/k) / γ
quotes              floor(r - h), ceil(r + h)
```

`s` is the microprice, `q` the inventory in lots, `σ` a running volatility estimate,
`k` how fast fill probability falls with distance, and `γ` risk aversion. Being long
lowers both quotes, so the next trade is more likely to be a sale.

**Quote hysteresis matters.** The strategy's own orders are part of the book it
reads fair value from. An early version chased itself: it sent about 256,000
orders in half an hour. Letting a quote sit one tick from its target cut that to
about 6,000 and raised P&L by half, because orders now lived long enough to reach
the front of the queue. (Average of six development seeds.)

## Order flow

[`order_flow.hpp`](../include/hft/strategy/order_flow.hpp)

Predicts the mid move over the next 10 seconds from three features:

- a decaying count of buyer- minus seller-initiated trades,
- order flow imbalance at the touch (Cont, Kukanov and Stoikov, 2014),
- the microprice's distance from mid.

Weights come from recursive least squares. A sample is only learned from once its
horizon has passed, which rules out look-ahead. The strategy crosses the spread
when `|prediction| > half spread + fee + 0.75`, and leaves when the prediction has expired.

One aggressive order can print against many resting orders. Counting prints or
volume lets a single sweep drown out a steady stream of small trades, so orders
are counted once each.

## Pairs

[`pairs.hpp`](../include/hft/strategy/pairs.hpp)

A Kalman filter tracks `y = α + βx` with slowly drifting coefficients. The
innovation, divided by its running standard deviation, is the z-score.

- **Enter** when `|z| > 2` and the deviation also exceeds the full round-trip cost.
  Statistical significance alone does not pay for four spread crossings.
- **Exit** when the deviation changes sign.

The drift setting is critical. If `α` adapts faster than the spread reverts, the
filter absorbs the very deviation being traded.

## Latency arbitrage

[`latency_arb.hpp`](../include/hft/strategy/latency_arb.hpp)

When the fast venue's bid exceeds the slow venue's ask by more than two taker fees
plus a margin, buy slow and sell fast. The slow leg goes first because it is the
one being raced for. If only one leg fills, the position is flattened after 2 ms.

Competitors correct stale quotes on the slow venue after a random delay averaging
400 µs. `hft_backtest --sweep-latency --strategy latency_arb` shows the profit
disappearing as latency grows.

## TWAP

[`twap.hpp`](../include/hft/strategy/twap.hpp)

Buys or sells a fixed quantity evenly over a period. Child orders rest at the
touch, and the algorithm crosses only when it falls too far behind schedule. It
reports two costs: shortfall against the arrival price, which includes market
drift, and slippage against the time-weighted mid, which does not.

## Market model

[`market_model.hpp`](../include/hft/sim/market_model.hpp)

| Component | Model | Effect it creates |
|---|---|---|
| Fair value | Brownian factor plus news jumps | stale quotes, adverse selection |
| ZETA | 0.8 × factor plus an Ornstein-Uhlenbeck spread | cointegration |
| Limit orders | Poisson, exponential distance from fair value | a realistic book shape |
| Market orders | Hawkes process, simulated by thinning | clustered trading |
| Metaorders | large parents in small pieces, with permanent impact | persistent order flow |
| Sweepers | take stale quotes after a random reaction time | a latency race |

Each strategy has an effect to find by design, so profits here say nothing about
real markets. What the model is good for is testing mechanics, and comparing
variants of one strategy on equal terms.

## Reading the results

- **Markout** is how far the mid moved in your favour after a fill. For a passive
  strategy, negative means adverse selection. For a taker it starts at minus half
  the spread.
- **Mean and standard error over seeds** say more than one equity curve. Choose
  parameters on one set of seeds and report another.
- **Minute Sharpe** is the mean over the standard deviation of one-minute P&L
  changes. It is not annualised, on purpose.
