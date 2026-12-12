# The event log

`mm_replay --log` and `mm_live` write one JSON object per line. Every
object has `t` (Unix ms on Kalshi's clock) and `kind`. Prices are bps
(100 = 1c). Order sizes (`place`, `quote`, `risk_reject`) are whole
contracts. Fields ending in `_centi` are hundredths of a contract: the
market's sizes, and our fills and positions, because Kalshi fills
fractions even of whole-contract orders. Money ends in `_e4`
(ten-thousandths of a dollar).

In `mm_live`, `t` is local time plus the offset to Kalshi's clock seen in
the latest market data. The `run` and `exit` lines are local time.

| kind | when | fields |
|---|---|---|
| `run` | first line | `mode` (replay/live/dry_run), `event`, `queue`, `latency_ms`, `params` |
| `fair` | new params or a new rung | `event`, `rungs`: `market`, `strike_e4`, `quoted`, `why` (`outside_fitted_range`, `no_forecast`, or null); if the model priced the strike, also `c`, `p_raw` (as written), `p_above` (after the isotonic fit), `fair`, `moved` (bps the fit moved it), `calibration_error`, `half_spread` |
| `top` | a rung's best bid/ask, size or trust changed | `market`, `bid`, `ask` (null if empty), `bid_size_centi`, `ask_size_centi`, `trusted` |
| `quote` | our target on a rung changed | `market`, `bid`, `ask` (null: not quoting that side), `size`, `fair` (the fair quoted around), `half_spread`, `skew`; what `fair` was made from (decisions D45): `fair_mode` (`mid_anchored` or `model`), `w`, `model_fair` (the model's fair, bps), `market_mid` (the book's mid without our own orders; null in `model` mode, and in `mid_anchored` mode when one side has no one else's order, in which case the rung is not quoted) |
| `place` | an order sent | `client_id`, `market`, `side` (buy/sell YES), `price`, `size` |
| `cancel` | a cancel sent | `client_id`, `market` |
| `ack` / `cancel_ack` | the exchange (or fill_sim) confirmed | `client_id`, `market` |
| `reject` / `cancel_reject` | the exchange refused | `client_id`, `market`, `reason` |
| `fill` | some of our order traded | `client_id`, `market`, `side`, `price`, `size_centi`, `maker`, `fee_e4`, `position_after_centi` |
| `risk_reject` | an order failed the pre-send check and was not sent | `market`, `side`, `price`, `size`, `reason` (killed, stale_book, price, size, strike_position, net_exposure, gross_exposure, daily_loss) |
| `kill` | stopped quoting for good | `reason` |
| `fee_check` | live: one of our real fills, Kalshi's fee next to our model's | `trade_id`, `market`, `maker`, `price`, `size_centi`, `fee_e4` (Kalshi's `fee_cost`, rounded up to 1e-4), `expected_e4`, `ok` |
| `skip` / `skip_end` | a rung stopped / restarted quoting because its fair is more than `threshold` from the market (decisions D39); logged when the state changes, not on every requote | `market`, `strike_e4`, `fair`, `mid` (null unless two-sided), `bid`, `ask`, `gap`, `threshold` |
| `halt` / `resume` | live: quoting paused (everything cancelled) or restarted | `reason` (halt) |
| `run` | first line | `mode` (replay, dry_run, live), `event`, `queue`, `latency_ms`, `params`, `fees` (series, fee_type, fee_multiplier_ppm, taker/maker rate ppm), `max_fair_market_gap`, `limits` (the active profile); mm_live adds `collateral` (`worst_e4`, `balance_e4`, `strikes`, `fits`), `env`, `markets`, `order_prefix`, `close` |
| `feed` | mm_live: a websocket feed connected or was lost | `feed` (market, user), `up`, `reason`, `drops` |
| `reconcile` | live: REST positions compared with the inventory | `ok`; on a mismatch `market`, `ours_centi`, `exchange_centi`; on failure `error` |
| `orphan` | live: a resting order of ours the strategy did not know, being cancelled | `client_id`, `market` |
| `sender_fatal` | live: an order's outcome is unknown (the strategy kills) | `reason` |
| `exit` | mm_live's last line | `pnl_e4`, `fees_e4`, `open_orders`, `market_drops` |
| `settle` | a market settled | `market`, `result`, `position_centi` |
| `violation` | a ladder inconsistency ended | as in `core/consistency.h`: `easy_market`, `hard_market`, `start_ms`, `end_ms`, `duration_ms`, `max_edge_bps`, `max_top_size_centi`, `max_crossable_size_centi`, `max_crossable_gross_e4`, `max_crossable_net_e4`, ... |

A `risk_reject` is logged when an order is first refused for a reason, not
again while the same reason repeats on the same market and side.

## mm_alert

`mm_alert` writes its own log, in the same conventions (`t` is local
time). gas's weekly markouts read its `fill` lines.

| kind | when | fields |
|---|---|---|
| `run` | first line | `mode` (live/dry_run), `env`, `order_prefix`, `limits`, `rule` (`limit`, `size`, `window_ms`), `collateral` (`worst_e4`, `balance_e4`) |
| `alert` | a new alert line in posts.jsonl | `alert` (`IN-2026-12-11`), `recv_ms` |
| `alert_added` | its LI market found | `alert`, `market`, `open_ms`, `close_ms` |
| `alert_dropped` | not listed a day after the alert | `alert`, `detail` |
| `order` | an IOC order sent (dry run: simulated) | `mode`, `client_id`, `market`, `price`, `size`, `tif` (`ioc`); also a note line with the same kind and `alert`, `detail` (best ask) |
| `order_done` | the create response (live) | `client_id`, `order_id`, `filled_centi` |
| `order_rejected` | Kalshi refused the order | `client_id`, `reason` |
| `fill` | one fill of ours | `mode`, `source` (`fill_feed` live, `simulated` dry run), `alert`, `market`, `order_id` (empty in a dry run), `price`, `size_centi`, `fee_e4` |
| `risk_reject` | core/risk refused an order (logged once per reason per alert) | `alert`, `detail` (the reason) |
| `done` | an alert's window is over or it is filled | `alert`, `detail` |
| `killed` | the daily loss cap, or a position mismatch after the fill feed came back: no more orders that New York day | `alert` (may be empty), `detail` |
| `feed` | the fill feed went up or down (live) | `feed`, `up`, `reason` |
| `fatal` | an order whose outcome is unknown: mm_alert stops | `detail` |
| `exit` | last line | `pnl_today_e4`, `fatal` |
