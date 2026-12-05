# Open questions

What could not be confirmed from Kalshi's docs or a live response, the
assumption used instead, and what would settle it. Resolved items move to
the bottom with how they were resolved.

## Open

### Q1. The gas model cannot write a params file (reviewed 2026-12-05)

`CLAUDE.md` says the gas model (`pmde/gas`) writes a daily params file:
mean, sigma, and df for a Student-t. It cannot. What is missing, from
`gas/paper/predict.py`, `gas/paper/model.json` (exported 2026-11-13) and
`gas/reports/model.md`:

1. **No distribution parameters.** The model estimates
   `P(change > c)` for the one-day change, one logistic regression per
   threshold c = -8.0, -7.5, ..., +8.0 cents (33 of them). The
   probabilities are Platt-calibrated and forced monotone. Nothing in it
   estimates a mean, a scale or a tail parameter.
2. **No `mean_se`.** There is no uncertainty estimate for the forecast
   itself, which the quoter uses to widen quotes.
3. **Fitted only near the middle.** Nationally the classifiers are fitted
   for c from -2.5c to +6.0c. Outside that range each threshold is a
   constant base rate that knows nothing about today. A 17-strike ladder
   spans 8c, so some rungs usually fall outside it.
4. **Where it runs.** The predictions are made by the paper trader on
   the droplet (`python3 -m paper.run`). It writes a probability per rung
   for every ladder, national included, to `/opt/gas/state/days/<date>.json`
   before the open. `gas/` is a separate repo, excluded from this one, and
   its `CLAUDE.md` keeps the droplet read-only.

Turning the grid into (mean, sigma, df) means fitting a distribution to it.
That is a new model that has not been validated walk-forward. The model's
scores (Brier 0.0474 nationally) are for the grid probabilities, not for
any fitted curve. So none was fitted.

**Assumption.** Until this is settled, ladder-mm quotes only from
`analysis/baseline_params.py`'s drift baseline, and the 26DEC05 finding
says not to quote on it (docs/findings-26dec05.md).
**To settle (your call).**
(a) ladder-mm reads the model's per-strike probabilities in place of
(mean, sigma, df). This changes the model boundary in CLAUDE.md. Quote
width would need a new source, since there is no `mean_se`.
(b) The gas model gains a distributional output, such as a Student-t
fitted to its walk-forward residuals. It would be validated against the
grid's Brier before ladder-mm uses it.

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

