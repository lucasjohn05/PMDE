# First finding: KXAAAGASD-26DEC05

The first ladder recorded end to end and run through ladder-mm: the
inconsistency report (Step 4) and a backtest of the full strategy (Step 5),
scored by `analysis/mm_report.py` (Step 6). Written 2026-12-05 05:10Z,
after the close and before settlement. Rerun 13:05Z with the fees Kalshi's
series API gives (decisions D38): no maker fee.

## What the data covers

- **Books: 03:14:22Z to the close at 04:59Z (1 h 45 m), all 17 rungs**
  (3.455 to 3.535). The droplet's all-day recorder (Step 0) is not
  deployed yet, so this is a local PMDE recorder started late in the
  session. 54,387 book events: 0 stale, 0 deltas rejected, 0 resyncs.
- **Trades: the whole session, 13:00Z to 04:59Z.** 3,282 prints from
  REST `/markets/trades`. Before 03:14Z there is no book, so the strategy
  cannot quote and the trades fill nothing.
- **Params:** `analysis/baseline_params.py`, a drift baseline (location
  $3.4978, scale 0.0144, Student-t df 4). **This is not the gas model's
  forecast**: the paper trader made no prediction for 26DEC05 (the
  droplet's disk was full). Since decisions D42-D43 the baseline writes
  per-strike probabilities with a flat 2c calibration error. Rerun in that
  format, the guarded result is unchanged: 0 fills, the same seven strikes
  skipped. The width (2c base plus `mean_se`) behind the table below is
  gone.
- **Fees:** `quadratic` x1, from GET /series/KXAAAGASD: taker 0.07 x C x
  P x (1-P), no maker fee. The first version charged an assumed 0.0175 on
  maker fills (the old open-questions Q2): $0.08 and $0.11 that do not
  exist.
- **Settlement:** not published at 13:05Z. Every position below is marked,
  not settled.

## Ladder inconsistencies: none

0 episodes. In 1 h 45 m of the last part of the session, no pair of rungs
ever priced a higher strike's YES above a lower one's at the top of book,
even before fees (`core/consistency.h`).

What this does not show: the session's first hours, when books are
thinnest and the forecast is most uncertain, are not in the data. A claim
about the whole day needs the droplet's recordings. Late-evening books on
this ladder look internally consistent.

## Backtest: both bounds on paper fills

Limits (now the `full` profile, decisions D40): 5 contracts an order, 25 per strike, 50
net, $25 daily loss cap.

| | front_of_queue (optimistic) | through_only (pessimistic) |
|---|---:|---:|
| fills / contracts | 5 / 25 | 7 / 25 |
| where | 3.480 (15), 3.485 (10) | 3.480 (25) |
| fees | $0.00 (all maker) | $0.00 (all maker) |
| P&L marked to mid | +$1.65 | +$3.10 |
| P&L marked to liquidation (bid) | -$3.60 | -$5.40 |
| markout 1 min | +0.38c | -1.20c |
| markout 15 min | -4.00c | -7.90c |
| max drawdown (to mid) | $5.22 | $8.38 |
| risk rejects | net_exposure 6 | net_exposure 6, strike_position 1 |

Every fill was a buy of YES on 3.480 or 3.485 at 1c to 24c. The model's
fair on 3.480 was about 86c, against a market mid of mostly 24c to 34c
(2.5c to 44c over the window). The baseline put the mean about 2c above
where the market did. The quoter's width grows with the forecast's
uncertainty, but a disagreement of more than 50c is far outside it. So the strategy bid
far below its own fair value, yet still at the market, and was filled by
sellers who were right for the next 15 minutes. That is adverse
selection, not spread capture: the 15-minute markouts are negative under
both queue models.

The risk limits did their job. Position stopped at the per-strike cap
(through_only) and at the net exposure cap. The worst drawdown was $8.38,
a third of the daily loss cap.

The two queue models are bounds per order, not per run. Once their fills
differ, the strategy's later quotes differ too, which is why the
pessimistic run filled more contracts on 3.480.

## What it means

1. **Do not quote on baseline params.** The baseline's mean was about 2c
   of gas from the market's, four rung spacings. The quoter then trades
   against the market on the rung where they disagree most. Live trading needs the gas model's params (see
   `docs/model-params.md`).
2. **A guard against quoting where the model and the market disagree.**
   Built since (decisions D39): a strike is not quoted while its fair is
   more than 15c from the market. Rerun with it, the same day trades
   nothing under either queue model. The baseline was 21c to 77c away on
   seven strikes, 3.480 to 3.510, for the whole recording:

   | strike | largest gap | fair | market mid |
   |---|---:|---:|---:|
   | 3.480 | 61.7c | 85.7c | 24c |
   | 3.485 | 77.2c | 78.7c | 1.5c |
   | 3.490 | 68.1c | 69.1c | ask only, 1c |
   | 3.495 | 56.1c | 57.1c | ask only, 1c |
   | 3.500 | 43.2c | 44.2c | ask only, 1c |
   | 3.505 | 31.1c | 32.1c | ask only, 1c |
   | 3.510 | 21.1c | 22.1c | ask only, 1c |

   On the one-sided strikes the only offer was YES at 1c: the market
   priced them near zero, and the model put them at 22c to 69c. The other
   ten strikes stayed quoted and drew no fills.
3. **The inconsistency hunt needs the full day.** Deploy the Step 0
   recorder and rerun this on a week of complete sessions.

## Reproduce

The table above predates the fair-market gap guard (D39) and the limits
profiles (D40). To reproduce it, pass `--limits full` and a config with
`"max_fair_market_gap": 10000`. The commands below, with the checked-in
config, give the guarded result: no fills.

```
python -m analysis.fetch_trades KXAAAGASD-26DEC05 --out data/mm   # trades, markets, series
build/app/mm_replay --session KXAAAGASD-26DEC05.jsonl \
      --series data/mm/KXAAAGASD-26DEC05.series.json \
      --trades data/mm/KXAAAGASD-26DEC05.trades.jsonl
for q in front_of_queue through_only; do
  build/app/mm_replay --session KXAAAGASD-26DEC05.jsonl \
      --params data/mm/KXAAAGASD-26DEC05.params.json \
      --series data/mm/KXAAAGASD-26DEC05.series.json \
      --trades data/mm/KXAAAGASD-26DEC05.trades.jsonl \
      --markets data/mm/KXAAAGASD-26DEC05.markets.json \
      --config config/ladder-mm.json --queue $q --log data/mm/events.$q.jsonl
  python -m analysis.mm_report data/mm/events.$q.jsonl \
      --markets data/mm/KXAAAGASD-26DEC05.markets.json --out data/mm/report.$q
done
```

Once the results are published, fetch the markets again and rerun:
`mm_replay` then settles the positions, and `mm_report` adds the
settlement markouts and calibration.
