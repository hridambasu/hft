#pragma once

#include <array>
#include <string_view>

#include "hft/strategy/latency_arb.hpp"
#include "hft/strategy/market_maker.hpp"
#include "hft/strategy/order_flow.hpp"
#include "hft/strategy/pairs.hpp"
#include "hft/strategy/twap.hpp"

namespace hft {

inline constexpr std::array<std::string_view, 5> kStrategyNames{
    "market_maker", "order_flow", "pairs", "latency_arb", "twap"};

// Turns a runtime name into a compile-time strategy type: the dispatch happens
// once at start-up instead of on every event. Returns false for unknown names.
template <class Fn>
bool with_strategy(std::string_view name, Fn&& fn) {
  if (name == "market_maker") {
    MarketMaker s;
    fn(s);
  } else if (name == "order_flow") {
    OrderFlowTaker s;
    fn(s);
  } else if (name == "pairs") {
    PairsTrader s;
    fn(s);
  } else if (name == "latency_arb") {
    LatencyArb s;
    fn(s);
  } else if (name == "twap") {
    Twap s;
    fn(s);
  } else {
    return false;
  }
  return true;
}

}  // namespace hft
