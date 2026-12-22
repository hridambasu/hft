#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

#include "hft/book/order_book.hpp"
#include "hft/core/types.hpp"

namespace hft {

// Mean and variance with exponential forgetting, for evenly spaced samples.
class EwmaStats {
 public:
  explicit EwmaStats(double half_life_samples) noexcept
      : alpha_(1.0 - std::exp2(-1.0 / half_life_samples)) {}

  void add(double x) noexcept {
    if (n_++ == 0) {
      mean_ = x;
      return;
    }
    const double d = x - mean_;
    mean_ += alpha_ * d;
    var_ = (1.0 - alpha_) * (var_ + alpha_ * d * d);
  }
  [[nodiscard]] double mean() const noexcept { return mean_; }
  [[nodiscard]] double variance() const noexcept { return var_; }
  [[nodiscard]] double stdev() const noexcept { return std::sqrt(var_); }
  [[nodiscard]] std::uint64_t count() const noexcept { return n_; }

 private:
  double alpha_;
  double mean_{0};
  double var_{0};
  std::uint64_t n_{0};
};

// A sum whose terms decay with age. Events arrive at irregular times, so the
// decay uses elapsed time instead of a sample count.
class DecayingSum {
 public:
  explicit DecayingSum(Nanos half_life) noexcept : rate_(M_LN2 / static_cast<double>(half_life)) {}
  void add(double x, Nanos now) noexcept {
    value_ = at(now) + x;
    last_ = now;
  }
  [[nodiscard]] double at(Nanos now) const noexcept {
    return value_ * std::exp(-rate_ * static_cast<double>(now - last_));
  }

 private:
  double rate_;
  double value_{0};
  Nanos last_{0};
};

// Order flow imbalance at the touch (Cont, Kukanov and Stoikov, 2014). Each book
// update contributes the change in demand at the best bid minus the change in
// supply at the best ask; positive values mean net buying pressure.
class OrderFlowImbalance {
 public:
  [[nodiscard]] double update(const OrderBook& b) noexcept {
    const Price bid = b.bid();
    const Price ask = b.ask();
    const auto bq = static_cast<double>(b.best_qty(Side::Buy));
    const auto aq = static_cast<double>(b.best_qty(Side::Sell));
    double e = 0;
    if (ready_) {
      if (bid >= bid_) e += bq;
      if (bid <= bid_) e -= bid_qty_;
      if (ask <= ask_) e -= aq;
      if (ask >= ask_) e += ask_qty_;
    }
    bid_ = bid;
    ask_ = ask;
    bid_qty_ = bq;
    ask_qty_ = aq;
    ready_ = true;
    return e;
  }

 private:
  Price bid_{0}, ask_{0};
  double bid_qty_{0}, ask_qty_{0};
  bool ready_{false};
};

// Recursive least squares with exponential forgetting: linear regression kept
// up to date in O(N^2) per sample, with no history and no matrix inversion.
template <std::size_t N>
class RecursiveLeastSquares {
 public:
  using Vec = std::array<double, N>;

  explicit RecursiveLeastSquares(double forgetting = 0.9999, double prior_variance = 1.0) noexcept
      : lambda_(forgetting) {
    for (std::size_t i = 0; i < N; ++i) p_[i][i] = prior_variance;
  }

  [[nodiscard]] double predict(const Vec& x) const noexcept {
    double y = 0;
    for (std::size_t i = 0; i < N; ++i) y += w_[i] * x[i];
    return y;
  }

  void update(const Vec& x, double y) noexcept {
    Vec px{};
    double denom = lambda_;
    for (std::size_t i = 0; i < N; ++i) {
      for (std::size_t j = 0; j < N; ++j) px[i] += p_[i][j] * x[j];
      denom += x[i] * px[i];
    }
    const double err = y - predict(x);
    for (std::size_t i = 0; i < N; ++i) w_[i] += px[i] / denom * err;
    for (std::size_t i = 0; i < N; ++i) {
      for (std::size_t j = 0; j < N; ++j) p_[i][j] = (p_[i][j] - px[i] * px[j] / denom) / lambda_;
    }
    ++n_;
  }

  [[nodiscard]] const Vec& weights() const noexcept { return w_; }
  [[nodiscard]] std::uint64_t count() const noexcept { return n_; }

 private:
  double lambda_;
  Vec w_{};
  std::array<Vec, N> p_{};
  std::uint64_t n_{0};
};

// Kalman filter for y = alpha + beta * x where alpha and beta follow random
// walks. Gives a hedge ratio that adapts without choosing a window length.
class KalmanHedge {
 public:
  struct Params {
    double alpha_drift{1e-6};  // process variance per step
    double beta_drift{1e-9};
    double noise{16.0};        // observation variance
  };
  explicit KalmanHedge(const Params& p) noexcept : q_(p) {}

  // Returns the innovation: y minus its prediction from before this sample.
  double update(double x, double y) noexcept {
    p00_ += q_.alpha_drift;
    p11_ += q_.beta_drift;
    const double innovation = y - (alpha_ + beta_ * x);
    const double h0 = p00_ + p01_ * x;  // P * [1, x]'
    const double h1 = p01_ + p11_ * x;
    const double s = h0 + h1 * x + q_.noise;
    const double k0 = h0 / s;
    const double k1 = h1 / s;
    alpha_ += k0 * innovation;
    beta_ += k1 * innovation;
    p00_ -= k0 * h0;
    p01_ -= k0 * h1;
    p11_ -= k1 * h1;
    return innovation;
  }
  [[nodiscard]] double alpha() const noexcept { return alpha_; }
  [[nodiscard]] double beta() const noexcept { return beta_; }

 private:
  Params q_;
  double alpha_{0};
  double beta_{1};
  double p00_{100.0}, p01_{0}, p11_{1.0};
};

}  // namespace hft
