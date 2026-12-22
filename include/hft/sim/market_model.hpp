#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

#include "hft/book/order_book.hpp"
#include "hft/core/rng.hpp"
#include "hft/core/types.hpp"

namespace hft {

struct SymbolModel {
  double base{10'000};           // ticks
  double beta{1.0};              // exposure to the common factor
  double spread_stdev{0};        // stationary stdev of the mean-reverting part, ticks
  double spread_half_life{20};   // seconds
  double limit_rate{120};        // new limit orders per second
  double cancel_rate{1.0};       // per resting order per second
  double market_rate{4};         // baseline market orders per second
  double excitation{2.5};        // Hawkes jump per market order, per second
  double excitation_decay{5.0};  // per second; branching ratio = jump / decay
  double depth{2.0};             // mean distance behind fair value, ticks
  Nanos reaction{20 * kMicro};   // mean time for others to correct stale quotes
};

struct MarketModel {
  // ACME; ZETA, cointegrated with it; and ACME again on a slower venue.
  std::vector<SymbolModel> symbols{
      SymbolModel{},
      SymbolModel{.base = 8'000, .beta = 0.8, .spread_stdev = 5.0},
      SymbolModel{.limit_rate = 80, .market_rate = 2, .reaction = 400 * kMicro},
  };
  double factor_vol{1.2};  // ticks per sqrt(second)
  double jump_rate{0.2};   // news arrivals per second
  double jump_stdev{2.5};  // ticks
  Nanos step{5 * kMilli};  // fair value update interval

  // Metaorders: large parents worked in small pieces on the first symbol, each
  // piece nudging fair value. Order splitting is the usual explanation for why
  // real order flow is autocorrelated over long horizons.
  double meta_rate{1.0 / 45};       // new parents per second
  double meta_duration{20.0};       // mean, seconds
  double meta_child_rate{6.0};      // child orders per second
  double meta_impact{0.10};         // ticks of permanent impact per child
};

// Synthetic order flow for every symbol.
//
// A hidden fair value (common factor with news jumps, plus a mean-reverting
// component) drives three kinds of participant:
//   makers    post around fair value and cancel at random
//   takers    send market orders that cluster in time (a Hawkes process) and
//             tend to repeat the last direction; some belong to metaorders that
//             lean one way for several seconds and move the price
//   sweepers  correct quotes that fair value has moved through, after a random
//             reaction time; they are the competition in the latency race
//
// This is a test bench, not a claim about any real market. Its structure is
// known, so a strategy that fails to find it has a bug.
class MarketSimulator {
 public:
  static constexpr OwnerId kMakers = 1001;
  static constexpr OwnerId kTakers = 1002;
  static constexpr OwnerId kSweepers = 1003;

  MarketSimulator(const MarketModel& model, std::uint64_t seed, Nanos start)
      : model_(model), rng_(seed), next_step_(start) {
    for (const SymbolModel& m : model_.symbols) {
      State s;
      s.fair = m.base;
      if (m.spread_stdev > 0) s.spread = m.spread_stdev * rng_.normal();
      s.last_event = start;
      s.next_arrival = start;
      states_.push_back(std::move(s));
    }
    update_fair();
    next_meta_ = after(start, rng_.exponential(model_.meta_rate));
  }

  // Fills the books before trading starts.
  template <class Ex>
  void seed_book(Ex& ex, Nanos now, int orders_per_symbol = 100) {
    for (std::size_t i = 0; i < states_.size(); ++i) {
      for (int k = 0; k < orders_per_symbol; ++k) post_limit(ex, i, now);
      ex.flush();
    }
  }

  [[nodiscard]] Nanos next_time() const noexcept {
    Nanos t = std::min(next_step_, next_meta_);
    for (const State& s : states_) t = std::min({t, s.next_arrival, s.next_sweep});
    return t;
  }

  // Runs every event due at or before `now`.
  template <class Ex>
  void run_until(Ex& ex, Nanos now) {
    for (Nanos t = next_time(); t <= now; t = next_time()) {
      if (t == next_step_) step(ex, t);
      if (t == next_meta_) metaorder(ex, t);
      for (std::size_t i = 0; i < states_.size(); ++i) {
        if (t == states_[i].next_sweep) sweep(ex, i, t);
        if (t == states_[i].next_arrival) arrival(ex, i, t);
      }
      ex.flush();
    }
  }

  [[nodiscard]] double fair(std::size_t i) const noexcept { return states_[i].fair; }

 private:
  static constexpr Nanos kNever = std::numeric_limits<Nanos>::max();

  struct State {
    double fair{0};
    double spread{0};
    double excitement{0};  // Hawkes intensity above baseline
    double rate{0};        // upper bound used to draw the next arrival
    Side last_taker{Side::Buy};
    Nanos last_event{0};
    Nanos next_arrival{0};
    Nanos next_sweep{kNever};
    std::vector<OrderId> resting;  // may hold ids that have since filled
  };

  static double seconds(Nanos d) noexcept { return static_cast<double>(d) * 1e-9; }
  Nanos after(Nanos now, double secs) noexcept {
    return now + std::max<Nanos>(1, static_cast<Nanos>(secs * 1e9));
  }

  void update_fair() {
    for (std::size_t i = 0; i < states_.size(); ++i) {
      const SymbolModel& m = model_.symbols[i];
      states_[i].fair = m.base + m.beta * factor_ + states_[i].spread;
    }
  }

  template <class Ex>
  void step(Ex& ex, Nanos now) {
    const double dt = seconds(model_.step);
    factor_ += model_.factor_vol * std::sqrt(dt) * rng_.normal();
    if (rng_.chance(model_.jump_rate * dt)) factor_ += model_.jump_stdev * rng_.normal();
    for (std::size_t i = 0; i < states_.size(); ++i) {
      const SymbolModel& m = model_.symbols[i];
      if (m.spread_stdev > 0) {  // exact Ornstein-Uhlenbeck transition
        const double decay = std::exp(-M_LN2 * dt / m.spread_half_life);
        states_[i].spread = decay * states_[i].spread +
                            m.spread_stdev * std::sqrt(1 - decay * decay) * rng_.normal();
      }
    }
    update_fair();
    for (std::size_t i = 0; i < states_.size(); ++i) {
      State& s = states_[i];
      if (s.next_sweep == kNever && stale(ex.book(static_cast<SymbolId>(i)), s.fair)) {
        s.next_sweep = after(now, rng_.exponential(1.0 / seconds(model_.symbols[i].reaction)));
      }
    }
    next_step_ = now + model_.step;
  }

  // Either starts a parent order or sends the next child of the active one.
  template <class Ex>
  void metaorder(Ex& ex, Nanos now) {
    if (now >= meta_end_) {
      if (meta_active_) {
        meta_active_ = false;
        next_meta_ = after(now, rng_.exponential(model_.meta_rate));
        return;
      }
      meta_active_ = true;
      meta_side_ = rng_.chance(0.5) ? Side::Buy : Side::Sell;
      meta_end_ = after(now, rng_.exponential(1.0 / model_.meta_duration));
    }
    market_order(ex, 0, meta_side_, now);
    factor_ += sign(meta_side_) * model_.meta_impact;
    next_meta_ = after(now, rng_.exponential(model_.meta_child_rate));
  }

  static bool stale(const OrderBook& b, double fair) noexcept {
    return (b.has(Side::Sell) && static_cast<double>(b.ask()) < fair) ||
           (b.has(Side::Buy) && static_cast<double>(b.bid()) > fair);
  }

  // Lifts offers below fair value and hits bids above it, then posts fresh
  // quotes where the stale ones used to be.
  template <class Ex>
  void sweep(Ex& ex, std::size_t i, Nanos now) {
    State& s = states_[i];
    s.next_sweep = kNever;
    const auto sym = static_cast<SymbolId>(i);
    for (const Side side : {Side::Buy, Side::Sell}) {
      const auto limit = static_cast<Price>(side == Side::Buy ? std::ceil(s.fair) - 1
                                                              : std::floor(s.fair) + 1);
      std::uint64_t qty = 0;
      ex.book(sym).for_each_level(opposite(side), 64, [&](Price p, std::uint64_t q, std::uint32_t) {
        if (side == Side::Buy ? p <= limit : p >= limit) qty += q;
      });
      if (qty == 0) continue;
      ex.submit({.id = new_id(kSweepers), .price = limit, .qty = static_cast<Qty>(qty),
                 .symbol = sym, .side = side, .tif = TimeInForce::IOC}, now);
      for (int k = 0; k < 3; ++k) post_limit(ex, i, now);
    }
  }

  // Ogata thinning: draw arrivals at an upper-bound rate and discard the excess,
  // because the true rate falls as the excitement from past trades decays.
  template <class Ex>
  void arrival(Ex& ex, std::size_t i, Nanos now) {
    State& s = states_[i];
    const SymbolModel& m = model_.symbols[i];
    s.excitement *= std::exp(-m.excitation_decay * seconds(now - s.last_event));
    s.last_event = now;

    double u = rng_.uniform() * s.rate;
    if ((u -= m.limit_rate) < 0) {
      post_limit(ex, i, now);
    } else if ((u -= m.cancel_rate * static_cast<double>(s.resting.size())) < 0) {
      cancel_random(ex, i, now);
    } else if ((u -= m.market_rate + s.excitement) < 0) {
      take(ex, i, now);
      s.excitement += m.excitation;
    }
    s.rate = m.limit_rate + m.cancel_rate * static_cast<double>(s.resting.size()) + m.market_rate +
             s.excitement;
    s.next_arrival = after(now, rng_.exponential(s.rate));
  }

  template <class Ex>
  void post_limit(Ex& ex, std::size_t i, Nanos now) {
    State& s = states_[i];
    const Side side = rng_.chance(0.5) ? Side::Buy : Side::Sell;
    const double away = 0.25 + rng_.exponential(1.0 / model_.symbols[i].depth);
    const auto price = static_cast<Price>(side == Side::Buy ? std::floor(s.fair - away)
                                                            : std::ceil(s.fair + away));
    const OrderId id = new_id(kMakers);
    ex.submit({.id = id, .price = price, .qty = static_cast<Qty>(100 * (1 + rng_.below(5))),
               .symbol = static_cast<SymbolId>(i), .side = side, .post_only = true}, now);
    s.resting.push_back(id);
  }

  template <class Ex>
  void cancel_random(Ex& ex, std::size_t i, Nanos now) {
    State& s = states_[i];
    if (s.resting.empty()) return;
    const std::size_t k = rng_.below(s.resting.size());
    const OrderId id = s.resting[k];
    s.resting[k] = s.resting.back();
    s.resting.pop_back();
    const auto sym = static_cast<SymbolId>(i);
    if (ex.book(sym).find(id) != nullptr) ex.cancel(sym, id, now);
  }

  template <class Ex>
  void take(Ex& ex, std::size_t i, Nanos now) {
    State& s = states_[i];
    if (!rng_.chance(0.7)) s.last_taker = opposite(s.last_taker);
    market_order(ex, i, s.last_taker, now);
  }

  template <class Ex>
  void market_order(Ex& ex, std::size_t i, Side side, Nanos now) {
    Qty qty = 100;
    while (qty < 1000 && rng_.chance(0.5)) qty += 100;
    ex.submit({.id = new_id(kTakers), .qty = qty, .symbol = static_cast<SymbolId>(i),
               .side = side, .type = OrderType::Market, .tif = TimeInForce::IOC}, now);
  }

  OrderId new_id(OwnerId owner) noexcept { return make_order_id(owner, next_token_++); }

  MarketModel model_;
  Rng rng_;
  std::vector<State> states_;
  double factor_{0};
  Nanos next_step_;
  Nanos next_meta_{0};
  Nanos meta_end_{0};
  Side meta_side_{Side::Buy};
  bool meta_active_{false};
  std::uint64_t next_token_{1};
};

}  // namespace hft
