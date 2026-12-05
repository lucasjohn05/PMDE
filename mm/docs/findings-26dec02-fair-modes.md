# 26DEC02: model-only vs mid-anchored fair

The same replay of KXAAAGASD-26DEC02 in both fair-value modes (decisions
D45), with the checked-in config (`small` limits, the gap guard at 15c).

**What the data allows.** PMDE recorded this event's open only: the
books from the snapshot to 60 s after the 13:00Z open (the full-session
recorder started on 2026-12-05). 16 of the day's 5,050 trades fall in
that minute. So this compares how each mode quotes a thin opening book,
and the one fill each mode got. It says nothing about w.

```
python -m analysis.fetch_trades KXAAAGASD-26DEC02 --out ../data/mm/
# trades cut to the capture's last record (13:00:59.962Z): 16 of 5,050
for mode in model mid_anchored; do for q in front_of_queue through_only; do
  mm_replay --session ../data/droplet-20261205/opens-KXAAAGASD/2026-12-01.jsonl \
    --params ../data/mm/KXAAAGASD-26DEC02.params.json \
    --series ../data/mm/KXAAAGASD-26DEC02.series.json \
    --trades ../data/mm/KXAAAGASD-26DEC02.trades.capture.jsonl \
    --markets ../data/mm/KXAAAGASD-26DEC02.markets.json \
    --config config/ladder-mm.json --fair-mode $mode --queue $q \
    --log ../data/mm/events.26DEC02.$mode.$q.jsonl
done; done
```

## Result

| | model | mid_anchored (w = 0.2) |
|---|---|---|
| orders placed | 38 | 45 |
| rungs quoted at the end of the minute | 11 (3 two-sided, 8 ask only) | 5 (2 two-sided, 3 ask only) |
| rungs skipped by the gap guard (ever / at the end) | 3.465-3.480 / 3.465, 3.470 | the same |
| fills | 1: sold 2 of 3.480 at 19c | 1: sold 2 of 3.480 at 8c |
| P&L after fees, settled | -$1.62 | -$1.84 |

Both queue models (`front_of_queue`, `through_only`) gave the same fills.

The event settled at $3.4961, a large rise: every rung up to 3.495 paid
Yes. The rungs that had a two-sided mid at the end of the minute:

| rung | result | model | market mid | anchored |
|---|---|---|---|---|
| 3.465 | yes | 0.745 | 0.910 | 0.877 (skipped: model 16.5c from the mid) |
| 3.470 | yes | 0.555 | 0.295 | 0.347 (skipped: model 26c from the mid) |
| 3.475 | yes | 0.360 | 0.305 | 0.316 |
| 3.480 | yes | 0.164 | 0.040 | 0.065 |
| 3.495 | yes | 0.008 | 0.015 | 0.014 |
| 3.510 | no | 0.003 | 0.020 | 0.017 |
| 3.515 | no | 0.003 | 0.020 | 0.017 |

## Reading

- **Mid-anchored quotes fewer rungs in a thin book.** In the first
  minute most books are one-sided; with no one else on one side there is
  no mid to anchor to, and the rung is not quoted. Model-only quoted the
  far rungs' asks at 2c-4c against no bid at all.
- **The one fill went the same way in both modes.** Both sold 3.480,
  which paid Yes. The market's 4c mid was further from the outcome than
  the model's 16c, so the anchored fair (6.5c) sold cheaper and lost 22c
  more. On this day, on the middle rungs, the model was closer to the
  outcome than the market; over the 18 live days the market was as good
  or better (docs/edge-check.md). One day and one fill decide nothing.
- **What would.** The full-session recordings (from 26DEC06 on) replayed
  in both modes over many days, scored the way the edge check scores the
  opening mid.
