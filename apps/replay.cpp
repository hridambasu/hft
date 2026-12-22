// hft_replay: rebuild order books from an ITCH capture and report on them.

#include <cstdio>
#include <string>
#include <vector>

#include "cli.hpp"
#include "hft/core/clock.hpp"
#include "hft/md/book_builder.hpp"
#include "hft/md/capture.hpp"

using namespace hft;

namespace {

constexpr std::string_view kUsage =
    "usage: hft_replay --file FILE [options]\n"
    "  --file FILE     capture written by hft_exchange or hft_backtest --record\n"
    "  --symbols N     number of symbols to track (default 3)\n"
    "  --depth N       levels to print per side (default 5)\n";

struct Tape {
  std::vector<std::uint64_t> trades;
  std::vector<std::uint64_t> volume;
  std::vector<double> notional;

  void on_trade_print(const TradePrint& t) {
    ++trades[t.symbol];
    volume[t.symbol] += t.qty;
    notional[t.symbol] += static_cast<double>(t.price) * kTickDollars * t.qty;
  }
};

void print_ladder(const OrderBook& b, std::uint32_t depth) {
  struct Row { Price px; std::uint64_t qty; std::uint32_t orders; };
  std::vector<Row> bids, asks;
  b.for_each_level(Side::Buy, depth, [&](Price p, std::uint64_t q, std::uint32_t n) {
    bids.push_back({p, q, n});
  });
  b.for_each_level(Side::Sell, depth, [&](Price p, std::uint64_t q, std::uint32_t n) {
    asks.push_back({p, q, n});
  });
  std::printf("  %7s %9s %10s | %-10s %-9s %-7s\n", "orders", "shares", "bid", "ask", "shares",
              "orders");
  for (std::size_t i = 0; i < std::max(bids.size(), asks.size()); ++i) {
    if (i < bids.size()) {
      std::printf("  %7u %9llu %10.2f |", bids[i].orders,
                  static_cast<unsigned long long>(bids[i].qty),
                  static_cast<double>(bids[i].px) * kTickDollars);
    } else {
      std::printf("  %28s |", "");
    }
    if (i < asks.size()) {
      std::printf(" %-10.2f %-9llu %-7u", static_cast<double>(asks[i].px) * kTickDollars,
                  static_cast<unsigned long long>(asks[i].qty), asks[i].orders);
    }
    std::printf("\n");
  }
}

}  // namespace

int main(int argc, char** argv) {
  cli::Args args(argc, argv, kUsage);
  const std::string path = args.str("file", "");
  const double symbols_arg = args.num("symbols", 3);
  const double depth = args.num("depth", 5);
  args.done();
  if (path.empty()) args.fail("missing option", "--file");
  if (symbols_arg < 1 || symbols_arg > 1024) args.fail("out of range", "--symbols");
  const auto symbols = static_cast<std::size_t>(symbols_arg);

  Capture capture;
  if (!capture.load(path)) {
    std::fprintf(stderr, "error: cannot read %s\n", path.c_str());
    return 1;
  }
  Tape tape{std::vector<std::uint64_t>(symbols), std::vector<std::uint64_t>(symbols),
            std::vector<double>(symbols)};
  BookBuilder<Tape> books(symbols, BookConfig{}, tape);

  const Nanos t0 = steady_now();
  const std::int64_t n = capture.for_each([&](Bytes m) { books.on_message(m); });
  const double secs = static_cast<double>(steady_now() - t0) * 1e-9;
  if (n < 0) {
    std::fprintf(stderr, "error: %s ends in the middle of a message\n", path.c_str());
    return 1;
  }

  std::printf("%lld messages (%.1f MB) in %.3fs: %.1fM messages/s, %.0f ns each\n",
              static_cast<long long>(n), static_cast<double>(capture.bytes()) / 1e6, secs,
              static_cast<double>(n) / secs / 1e6, secs * 1e9 / static_cast<double>(n > 0 ? n : 1));
  std::printf("book errors: %llu\n", static_cast<unsigned long long>(books.errors()));
  for (std::size_t s = 0; s < symbols; ++s) {
    const auto sym = static_cast<SymbolId>(s);
    std::printf("\n%s  %llu trades, %llu shares, VWAP %.4f, %u resting orders\n",
                books.name(sym).c_str(), static_cast<unsigned long long>(tape.trades[s]),
                static_cast<unsigned long long>(tape.volume[s]),
                tape.volume[s] ? tape.notional[s] / static_cast<double>(tape.volume[s]) : 0.0,
                books.book(sym).size());
    print_ladder(books.book(sym), static_cast<std::uint32_t>(depth));
  }
  return books.errors() == 0 ? 0 : 1;
}
