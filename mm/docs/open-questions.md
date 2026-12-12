# Open questions

What could not be confirmed from Kalshi's docs or a live response, the
assumption used instead, and what would settle it. Resolved items move to
the bottom with how they were resolved.

## Open

### Q1. A parametric forecast from the gas model (future work; (a) done 2026-12-05)

The gas model (`pmde/gas`) estimates P(change > c) on a grid of 33
thresholds with one logistic regression each. It has no mean, scale, tail
parameter or forecast standard error, and nationally it is fitted only
for c from -2.5c to +6.0c.
**Decided (a), built (decisions D42).** ladder-mm reads the model's own
per-strike probabilities, its fitted range and its per-threshold
calibration error (docs/model-params.md), written by `gas.mm_params`.
**Still open, (b), future work.** A distributional output from the gas
model (for example a Student-t fitted to its walk-forward residuals),
validated walk-forward against the grid's Brier before ladder-mm uses it.
It would give probabilities for strikes the model did not price (rungs
Kalshi adds during the day, which are not quoted now) and a principled
width. It would be written in the same per-strike format, so the engine
would not change.

### Q2. Do makers pay a fee on a `quadratic` series? (closed 2026-12-05, pending one fill)

Kalshi's series API gives `fee_type` and one `fee_multiplier`. There is no
maker multiplier field anywhere in the API. The docs define `fee_type` as
`quadratic` (General Trading Fees Table), `quadratic_with_maker_fees` (the
same "with maker fees described in the Maker Fees section"),
`quadratic_with_combo_maker_fees` (a 0.5 maker multiplier instead of
0.25) or `flat`. So maker fees are a property of the fee type, and
`quadratic` has none. KXAAAGASD and every state gas series were
`quadratic` x1 on 2026-12-05, with no scheduled series fee change and no
event override.
**Now.** Fees come from the series API at startup (decisions D38): taker
0.07 x multiplier, maker 0. Every other fee type is refused. For those,
the docs do not say whether `fee_multiplier` scales the maker rate.
**Still to confirm.** `mm_live` logs a `fee_check` line on every real fill,
with Kalshi's `fee_cost` next to ours. The first maker fill shows whether
it is 0.

### Q3. Fee rounding: to the cent or to $0.0001?

The docs (`getting_started/fee_rounding`) compute each trade's fee to
$0.000001, rounded up. A rounding fee then aligns the balance to $0.0001
for direct members or to $0.01 for everyone else, and a per-order
accumulator rebates what the rounding overcharged. PMDE's `fees.yaml` reads
the fee schedule as "round each order's fee up to the next cent". Which
precision applies to this account is not known.
**Assumption.** Each fill's fee is rounded up to the cent. That is never
less than either reading, so backtest P&L errs low, by at most 1c a fill.
Live P&L is not affected: the inventory books Kalshi's `fee_cost`.
**To settle.** The first real taker fill: its `fee_check` line compares
`fee_cost` with ours. With no maker fee on KXAAAGASD, only taker fills
(which ladder-mm does not seek) can settle it.

### Q4. What `post_only` does

The V2 create-order schema has `post_only: boolean` with no description.
**Assumption.** A post-only order that would cross is rejected, not
repriced. The quoter never sends a price that crosses the book it sees,
whatever `post_only` does, so neither reading changes behaviour.
**To settle.** One demo order (needs demo keys, see Q6).

### Q5. Exchange schedule time zone

`/exchange/schedule` shows a Thursday gap from 03:00 to 05:00 and gives no
time zone.
**Assumption.** ET. Under either reading it does not overlap the ladder's
session (13:00Z to 04:59Z).

### Q6. Demo environment keys

Kalshi's demo REST and WS endpoints exist
(`https://external-api.demo.kalshi.co/trade-api/v2`), but "demo API keys only
work against demo endpoints", and no demo key is configured here.
**Assumption.** Order create and cancel are tested against a local HTTP
server in CI. The demo run is a checklist item before going live.

### Q7. Late-added rungs

Kalshi adds rungs during the day when the price nears the edge of the
ladder (30 of 234 national events in 2026, per the gas research). A late
rung has no fair value until it is seen, and its book starts later than
the others.
**Assumption.** The ladder is the set of rungs seen so far. A new rung
joins the ladder on its first snapshot. Consistency checks and quoting
cover whatever rungs have trusted books.

### Q8. The clock skew between `recv_ms` and `ts_ms`

In a 60 s local smoke recording, `recv_ms` ran about 2.7 s behind `ts_ms`.
**Assumption.** Book replay is ordered by line order, and trades (Kalshi's
clock) are matched against `ts_ms` (also Kalshi's clock). Records without
`ts_ms` (snapshots, stale markers) take the last `ts_ms` seen on that
connection.

### Q9. Order endpoints and fields are unconfirmed by a live response

`io/kalshi_rest` sends orders to `POST /portfolio/events/orders` with
`{ticker, client_order_id, side: bid|ask, count: "5.00", price: "0.4100",
time_in_force: good_till_canceled, post_only: true}` and cancels with
`DELETE /portfolio/events/orders/{order_id}?market_ticker=`. All of it
comes from docs.kalshi.com (the legacy `/portfolio/orders` writes return
410). No order has been sent: there are no demo keys (Q6), and no live
order is sent without your approval.
**Assumptions.** `fill_count`, `remaining_count` and `reduced_by` may come
back as fixed-point strings or as numbers, and both are accepted. A 201
means accepted, not necessarily resting. `post_only` is sent as true (Q4).
**To settle.** One demo order and cancel, or the first live order, read
together with the `user_orders` and `fill` websocket messages it produces.

### Q10. Which production host

PMDE has always used `api.elections.kalshi.com/trade-api/v2`, which works
for public and signed requests (PMDE's websocket auth). The docs now list
`external-api.kalshi.com/trade-api/v2`.
**Assumption.** Keep `api.elections.kalshi.com`, the host that is proven
to work. `kalshi_check` read the 26DEC05 markets from it on 2026-12-05.
The websocket uses `wss://external-api-ws.kalshi.com/trade-api/ws/v2`,
the docs' host and the one PMDE records from.
**To settle.** Ask Kalshi support whether the elections host is being
retired, and move REST to `external-api.kalshi.com` if it is.

### Q11. Rungs added during a live session

Kalshi adds rungs during the day (Q7). `mm_live` reads the event's
markets at start and subscribes to those only.
**Assumption.** A rung added later is not quoted in that session.
Restarting `mm_live` picks it up. Fewer rungs is the safe direction: it
can only leave edge untaken.
**To settle.** Measure how often a late rung would have been worth
quoting, then add a periodic market refresh.

### Q12. Cancel of an order that is no longer resting

The docs give `DELETE /portfolio/events/orders/{id}` but do not say what
it returns for an order that already filled or was cancelled.
**Assumption.** A 404 means nothing rests under that id, so it is treated
as a confirmed cancel. A fill that raced the cancel still arrives on the
fill feed and is counted. Any other error is a failed cancel, and the
cancel is sent again.
**To settle.** The first live cancel of a filled order.

### Q13. Unknown outcome of a create

A create that times out or returns 5xx may or may not have placed the
order. The docs do not say whether `client_order_id` makes a retry
idempotent.
**Assumption.** The strategy kills (D33). Any order that did rest shows
up on `user_orders` and is cancelled as an orphan.
**To settle.** Whether a duplicate `client_order_id` is refused. If it is,
a timed-out create can be retried safely instead of killing.

### Q14. Quoting where the model and the market disagree widely (closed 2026-12-05)

On 26DEC05 (docs/findings-26dec05.md), with baseline params, the model's
fair on one rung was about 86c against a market mid near 30c. All the
backtest's fills came from that rung, with negative 15-minute markouts.
**Decided (you).** Stop quoting a strike while |fair - market mid| exceeds
a configurable threshold, 15c by default (decisions D39).
**Still open.** What the guard does on a one-sided book is our choice: see
D39. Most strikes were one-sided all session on 26DEC05.

### Q15. How much collateral Kalshi holds for our positions and orders

`mm_live` refuses `--live` when the worst-case collateral of the active
limits is over the balance (decisions D40). How Kalshi computes
collateral is not documented in what was read. In particular, it is not
known whether a resting sell of YES we hold reserves cash, or whether
offsetting positions on one event are netted. The event object carries
`collateral_return_type: "DIRECNET"` (KXAAAGASD-26DEC05), undocumented in
what was read.
**Assumption.** No netting at all: every contract held and every open
order is fully funded at up to 99c. This can only overstate collateral.
**To settle.** Kalshi's margin and collateral docs, or the balance moves
around the first live orders and fills.


### Q16. Does Kalshi's order book include our own resting orders?

The mid-anchored fair (decisions D45) anchors to the market's mid, which
must not include our own quotes: otherwise the fair drifts to whatever we
quote, and at any w > 0 back to the model's own probability within a few
requotes. Whether the `orderbook_delta` channel's levels include the
subscriber's own resting orders is not stated in what was read.
**Assumption.** They do: the book is every resting order. In a live run
(`--live`), the anchor mid takes our acknowledged orders' remaining size
off the levels they rest at (`others_mid`, core/quoter.h). A dry run and
a replay take nothing off: their orders are simulated. If the
assumption is wrong, a level we think is only ours still holds someone
else's size and is skipped, so the anchor comes from the next level:
a wider mid, never one made of our own quotes.
**To settle.** The first live minutes: a level's size should drop by our
size when our order there is cancelled.

### Q17. Immediate-or-cancel orders and the fill channel without tickers (mm_alert)

mm_alert's orders send `"time_in_force": "immediate_or_cancel"` and no
`post_only` (io/kalshi_rest.cpp `order_body`, `PlaceOrder::take`). The
value is from Kalshi's order docs; no order has used it yet. It also
assumes the create response's `fill_count` is what the order took, and
that `remaining_count` is cancelled, not resting. Its fill feed
subscribes to `fill` with no `market_tickers`, read as every market.
**Assumption.** As above. If an IOC order did rest, it would rest at
the limit (80c), the most the rule pays, and the fills it got would be
counted from the fill feed: never more than 10 contracts an alert,
because an order's size is what is left of the 10 and only one is in
flight at a time. If `fill_count` is missing, the fills seen are used.
**To settle.** The first live alert: `order_done` lines (`filled_centi`)
against `fill` lines, and GET /portfolio/orders showing nothing resting.
**Settled for the order (2026-12-12, app/ioc_probe on the droplet).**
The first probe, without `self_trade_prevention_type`, was refused:
HTTP 400 `missing_parameters`, "Field validation for
'SelfTradePreventionType' failed on the 'required' tag". No order was
created. Kalshi's Create Order (V2) page lists it as required, with
values `taker_at_cross` or `maker`; every order now sends
`taker_at_cross` (D48). The second probe at 16:41:30Z, one IOC buy of
1 YES at 1c on KXATPMATCH-26DEC12KUMBLA-KUM (YES bid 75c, ask 76c),
was accepted:
`{"client_order_id":"probe1797093690","fill_count":"0.00","order_id":"01a26b21-8e78-7261-847a-08aae2a4ddb4","remaining_count":"0.00","ts_ms":1797093691096}`.
Nothing rested on the event and no position opened, checked before and
after. So `fill_count` is what the order took, and `remaining_count` is
0 once the rest is cancelled (the docs: "For IOC orders, this reflects
the final state after unfilled contracts are canceled"), not the
unfilled size. mm_alert reads only `fill_count`. **Still open:** the
fill feed with no `market_tickers`; settle it at the first live fill
with `python -m analysis.fill_feed_check /opt/mm/state/alert/events.jsonl`:
for each live order that filled, the feed's fills (`fill` lines,
`source` `fill_feed`) against the create response's `fill_count`. If the
feed is short, positions stay right (an order's fill is the larger of the
two) but fees go unlogged, and the subscription needs the alert markets
named.
