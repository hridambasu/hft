// hft_backtest: run strategies against the simulated exchange.

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "cli.hpp"
#include "hft/core/clock.hpp"
#include "hft/md/capture.hpp"
#include "hft/sim/backtest.hpp"
#include "hft/strategy/registry.hpp"

using namespace hft;

namespace {

constexpr std::string_view kUsage =
    "usage: hft_backtest [options]\n"
    "  --strategy NAME     market_maker | order_flow | pairs | latency_arb | twap | all (default all)\n"
    "  --minutes N         simulated minutes per run (default 60)\n"
    "  --seed N            first seed (default 1)\n"
    "  --seeds N           number of independent seeds (default 1)\n"
    "  --latency-us N      one-way latency on every hop (default 10)\n"
    "  --sweep-latency     repeat at a range of latencies\n"
    "  --csv FILE          write the equity curve (first seed), or the sweep table\n"
    "  --record FILE       write the market data as a length-prefixed ITCH capture\n";

struct Outcome {
  BacktestResult result;
  double twap_shortfall{0};
  double twap_slippage{0};
};

Outcome run(std::string_view name, const BacktestConfig& cfg) {
  Outcome out;
  with_strategy(name, [&](auto& strategy) {
    using S = std::remove_reference_t<decltype(strategy)>;
    BacktestConfig c = cfg;
    if constexpr (std::is_same_v<S, Twap>) {
      // A TWAP builds a position by design, so its limits must allow for one.
      c.engine.risk.max_position = strategy.quantity();
      c.engine.risk.max_loss = 1e6;
    }
    Backtest<S> bt(c, strategy);
    out.result = bt.run();
    if constexpr (std::is_same_v<S, Twap>) {
      out.twap_shortfall = strategy.shortfall_bps();
      out.twap_slippage = strategy.twap_slippage_bps();
    }
  });
  return out;
}

void set_latency(BacktestConfig& cfg, double us) {
  cfg.latency.market_data = static_cast<Nanos>(us * 1000);
  cfg.latency.order_entry = static_cast<Nanos>(us * 1000);
  cfg.latency.jitter = static_cast<Nanos>(us * 200);
}

struct Summary {
  double mean{0};
  double stderr_{0};
  int winners{0};
  std::size_t n{0};
};
Summary summarise(const std::vector<Outcome>& runs) {
  Summary s;
  s.n = runs.size();
  for (const Outcome& o : runs) {
    s.mean += o.result.pnl / static_cast<double>(s.n);
    s.winners += o.result.pnl > 0 ? 1 : 0;
  }
  double var = 0;
  for (const Outcome& o : runs) var += (o.result.pnl - s.mean) * (o.result.pnl - s.mean);
  if (s.n > 1) s.stderr_ = std::sqrt(var / static_cast<double>(s.n - 1) / static_cast<double>(s.n));
  return s;
}

void print_detail(std::string_view name, const Outcome& o) {
  const BacktestResult& r = o.result;
  std::printf("\n%.*s\n", static_cast<int>(name.size()), name.data());
  std::printf("  P&L            $%.2f after $%.2f in fees%s\n", r.pnl, r.fees,
              r.killed ? "  [KILL SWITCH]" : "");
  std::printf("  max drawdown   $%.2f\n", r.max_drawdown);
  std::printf("  minute Sharpe  %.3f\n", r.minute_sharpe);
  std::printf("  fills          %llu (%llu shares, %.0f%% maker)\n",
              static_cast<unsigned long long>(r.fills), static_cast<unsigned long long>(r.volume),
              100 * r.maker_share);
  std::printf("  max position   %lld shares\n", static_cast<long long>(r.max_abs_position));
  std::printf("  markout        %+.3f @10ms  %+.3f @100ms  %+.3f @1s  %+.3f @10s  (ticks/share)\n",
              r.markout[0], r.markout[1], r.markout[2], r.markout[3]);
  std::printf("  orders         %llu sent, %llu cancels, %llu stopped by risk\n",
              static_cast<unsigned long long>(r.orders), static_cast<unsigned long long>(r.cancels),
              static_cast<unsigned long long>(r.risk_rejects));
  if (name == "twap") {
    std::printf("  slippage       %+.2f bps vs time-weighted mid, %+.2f bps vs arrival\n",
                o.twap_slippage, o.twap_shortfall);
    std::printf("  (it buys and holds a position, so its P&L is just the market's direction)\n");
  }
}

FilePtr open_csv(const std::string& path) {
  FilePtr f(std::fopen(path.c_str(), "w"));
  if (!f) {
    std::fprintf(stderr, "error: cannot write %s\n", path.c_str());
    std::exit(1);
  }
  return f;
}

int sweep(const std::vector<std::string>& names, BacktestConfig cfg, std::uint64_t seed, int seeds,
          const std::string& csv) {
  const FilePtr f = csv.empty() ? nullptr : open_csv(csv);
  if (f) std::fprintf(f.get(), "strategy,latency_us,mean_pnl,stderr\n");
  std::printf("%-14s %11s %14s %10s %8s\n", "strategy", "latency us", "mean P&L $", "s.e.", "wins");
  for (const std::string& name : names) {
    for (const double us : {1.0, 5.0, 20.0, 50.0, 100.0, 200.0, 500.0, 1000.0, 2000.0}) {
      set_latency(cfg, us);
      std::vector<Outcome> runs;
      for (int i = 0; i < seeds; ++i) {
        cfg.seed = seed + static_cast<std::uint64_t>(i);
        runs.push_back(run(name, cfg));
      }
      const Summary s = summarise(runs);
      std::printf("%-14s %11.0f %14.2f %10.2f %5d/%zu\n", name.c_str(), us, s.mean, s.stderr_,
                  s.winners, s.n);
      if (f) std::fprintf(f.get(), "%s,%.0f,%.4f,%.4f\n", name.c_str(), us, s.mean, s.stderr_);
    }
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  cli::Args args(argc, argv, kUsage);
  const std::string which = args.str("strategy", "all");
  BacktestConfig cfg;
  const double minutes = args.num("minutes", 60);
  const auto seed = static_cast<std::uint64_t>(args.num("seed", 1));
  const int seeds = static_cast<int>(args.num("seeds", 1));
  const double latency_us = args.num("latency-us", 10);
  const bool do_sweep = args.flag("sweep-latency");
  const std::string csv = args.str("csv", "");
  const std::string record = args.str("record", "");
  args.done();
  if (minutes <= 0 || seeds < 1 || latency_us < 0) args.fail("out of range", "minutes, seeds or latency-us");

  cfg.duration = static_cast<Nanos>(minutes * 60 * static_cast<double>(kSecond));
  set_latency(cfg, latency_us);

  std::vector<std::string> names;
  if (which == "all") {
    names.assign(kStrategyNames.begin(), kStrategyNames.end());
  } else if (with_strategy(which, [](auto&) {})) {
    names.push_back(which);
  } else {
    args.fail("unknown strategy", which);
  }
  if (do_sweep) return sweep(names, cfg, seed, seeds, csv);

  std::unique_ptr<CaptureWriter> writer;
  if (!record.empty()) {
    if (names.size() != 1 || seeds != 1) args.fail("--record needs", "one strategy and one seed");
    writer = std::make_unique<CaptureWriter>(record);
    if (!writer->ok()) args.fail("cannot write", record);
    cfg.on_packet = [&](Bytes p) { writer->write_packet(p); };
  }

  const FilePtr f = csv.empty() ? nullptr : open_csv(csv);
  if (f) std::fprintf(f.get(), "strategy,seconds,pnl,mid,position\n");

  const Nanos t0 = steady_now();
  std::uint64_t messages = 0;
  std::vector<std::vector<Outcome>> all;
  for (const std::string& name : names) {
    std::vector<Outcome> runs;
    for (int i = 0; i < seeds; ++i) {
      cfg.seed = seed + static_cast<std::uint64_t>(i);
      runs.push_back(run(name, cfg));
      messages += runs.back().result.market_messages;
      if (runs.back().result.book_errors > 0) {
        std::fprintf(stderr, "error: client book diverged from the feed\n");
        return 1;
      }
    }
    if (f) {
      for (const EquityPoint& p : runs.front().result.curve) {
        std::fprintf(f.get(), "%s,%.0f,%.4f,%.1f,%lld\n", name.c_str(), p.seconds, p.pnl, p.mid,
                     static_cast<long long>(p.position));
      }
    }
    if (seeds == 1) print_detail(name, runs.front());
    all.push_back(std::move(runs));
  }

  if (seeds > 1) {
    std::printf("%-14s %12s %8s %8s %9s %8s %10s %11s\n", "strategy", "mean P&L $", "s.e.", "wins",
                "fills", "maker", "max DD $", "markout 1s");
    for (std::size_t i = 0; i < names.size(); ++i) {
      const Summary s = summarise(all[i]);
      double fills = 0, maker = 0, dd = 0, markout = 0, slippage = 0;
      for (const Outcome& o : all[i]) {
        const auto n = static_cast<double>(s.n);
        fills += static_cast<double>(o.result.fills) / n;
        maker += o.result.maker_share / n;
        dd += o.result.max_drawdown / n;
        markout += o.result.markout[2] / n;
        slippage += o.twap_slippage / n;
      }
      if (names[i] == "twap") {  // P&L of a one-way order is only market direction
        std::printf("%-14s %12s %8s %8s %9.0f %7.0f%% %10s %+11.3f   %+.2f bps vs time-weighted mid\n",
                    names[i].c_str(), "-", "-", "-", fills, 100 * maker, "-", markout, slippage);
        continue;
      }
      std::printf("%-14s %12.2f %8.2f %4d/%-3zu %9.0f %7.0f%% %10.2f %+11.3f\n", names[i].c_str(),
                  s.mean, s.stderr_, s.winners, s.n, fills, 100 * maker, dd, markout);
    }
  }
  const double secs = static_cast<double>(steady_now() - t0) * 1e-9;
  std::printf("\n%.1fM market data messages in %.2fs (%.2fM/s)\n", static_cast<double>(messages) / 1e6,
              secs, static_cast<double>(messages) / 1e6 / secs);
  return 0;
}
