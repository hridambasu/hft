#!/usr/bin/env bash
# End-to-end check over real sockets: starts an exchange that drops 5% of the
# packets on each feed line, trades against it, then replays the recorded feed.
# Uses unicast on loopback so that it also runs where multicast is unavailable.
set -euo pipefail

bin=${1:-build}
work=$(mktemp -d)
exchange_pid=
cleanup() {
  [[ -n $exchange_pid ]] && kill "$exchange_pid" 2>/dev/null || true
  rm -rf "$work"
}
trap cleanup EXIT

feeds=(--feed-a 127.0.0.1:31001 --feed-b 127.0.0.1:31002)
ports=(--orders 127.0.0.1:19001 --rewind 127.0.0.1:19002)

"$bin/hft_exchange" "${feeds[@]}" "${ports[@]}" --drop 0.05 --seconds 14 \
  --record "$work/session.itch" >"$work/exchange.log" 2>&1 &
exchange_pid=$!
sleep 1

# Joining late means the first second must be recovered through the rewinder.
"$bin/hft_trader" "${feeds[@]}" "${ports[@]}" --strategy market_maker --seconds 10 \
  --drop-copy "$work/fills.fix" | tee "$work/trader.log"
wait "$exchange_pid"
exchange_pid=

fail() { echo "FAIL: $1" >&2; cat "$work/exchange.log" >&2; exit 1; }
grep -q ' 0 lost$' "$work/trader.log" || fail "messages were lost for good"
grep -Eq ' [1-9][0-9]* gaps' "$work/trader.log" || fail "no gap was exercised"
grep -Eq 'packet to order on socket +n=[1-9]' "$work/trader.log" || fail "no order was sent"
grep -q 'clients 0' "$work/exchange.log" || fail "the client did not disconnect"
"$bin/hft_replay" --file "$work/session.itch" | grep -q 'book errors: 0' || fail "replay diverged"
echo "live session OK"
