# The contract: Kalshi `KXAAAGASD`, the national gas price ladder

Checked on 2026-12-05 against Kalshi's public API (`/series/KXAAAGASD`,
`/markets`, `/events`, `/markets/trades`, `/exchange/schedule`) and the
API docs at docs.kalshi.com. Where a fact comes from earlier work, it says
so. **Unconfirmed** marks what neither the docs nor a live response
settles; each has an entry in `open-questions.md`.

## What is traded

| | |
|---|---|
| Series | `KXAAAGASD`, "US gas price up", category Economics, frequency daily |
| Event | `KXAAAGASD-26DEC05`: one per day; the date is the settlement date D |
| Market | `KXAAAGASD-26DEC05-3.4800`: one per strike (a "rung") |
| Rungs per event | 13 to 17 in late November 2026; 17 on 2026-12-05 (3.455 to 3.535) |
| Strike spacing | $0.005 |
| `strike_type` | `greater` on every rung (200 settled markets checked) |
| Payout | $1 per contract if Yes, else 0 (`notional_value_dollars` "1.0000") |

It is the **only** gas ladder listed. The 50 state ladders (`KXAAAGASD` +
state code) stopped after event date 2026-11-14; each state now has a
5-bucket market on the day's *change* (`KXAAAGASCD` + state), which is a
different contract (`AAAGASNEW.pdf`) and out of scope here.

## What a rung pays on

`rules_primary`, live on `KXAAAGASD-26DEC05-3.4800`:

> If average regular gas prices for United States are strictly greater
> than $3.4800 on Dec 5, 2026 according to AAA, then the market resolves
> to Yes.

So a rung with strike K pays on **V > K, strictly**, where V is AAA's
national average price of regular gasoline as published for date D.

- **V has 4 decimals** (`expiration_value` "3.5065" on 2026-11-30). AAA
  has published 4 decimals since 2026-06-04.
- **A value exactly on a strike settles No.** Checked on 52,244 of 52,245
  settled rungs (gas research, 2026-11-13; the exception was a 2023
  non-ladder market). Strikes are multiples of $0.005, so V = K happens
  whenever the 4-decimal value ends in 0 or 5 in its last two digits.
- **Rungs are nested.** If V > K2 and K1 < K2, then V > K1. So for any
  K1 < K2, P(Yes on K1) >= P(Yes on K2): the ladder's probabilities fall
  as the strike rises. `core/consistency` checks the books against this,
  and `core/ladder_model` builds it in.

## Settlement source and timing

| | |
|---|---|
| Source agency | AAA (`settlement_sources`: gasprices.aaa.com), compiled by OPIS |
| Contract terms | https://assets.kalshi.com/contract_terms/AAAGAS.pdf |
| AAA publishes D's value | about 03:17-03:30 ET on D (archived AAA pages, March-November 2026; occasional late updates of a few hours) |
| `open_time` | D-1 13:00Z (08:00 ET) |
| `close_time` | D 04:59Z (23:59 ET on D-1) |
| `expected_expiration_time` | D 15:00Z (10:00 ET) |
| `latest_expiration_time` | D+7 15:00Z |
| Settled at (`settlement_ts`) | about 12:05-12:06Z (07:05 ET) on D, every event Nov 23-30 |
| `can_close_early` | true |

Trading stops at least three hours before AAA publishes. There is no
window in which the value is known and the market is still open.

The contract terms (quoted in the gas research, 2026-11-13; the rule text
above was re-read live today) add the following:

- "If no data is available on the Expiration Date at the Expiration
  time, then the market will resolve based on the last available day's
  data." One state market in 2,604 (FL, 2026-09-03) settled on the previous
  day's figure.
- "Revisions to the Underlying made after Expiration will not be
  accounted for."

## Prices, sizes, ticks

| | |
|---|---|
| `price_level_structure` | `linear_cent` |
| `price_ranges` | one range, $0.00-$1.00, `step` $0.01 |
| Tick | **1 cent = 100 bps**. Orders are quoted at 100 bps multiples, 1c to 99c |
| Sizes | fractional: `count_fp` has 2 decimals (`"1013.00"`, `"104.17"`). 1,382 of the 3,514 trades on `KXAAAGASD-26DEC04` (39%) were for a fractional count, so a whole-contract order can fill in fractions. Book sizes, our fills and our positions are kept in hundredths of a contract; our orders are whole contracts |
| Book | Kalshi publishes YES bids and NO bids. A NO bid at p is a YES ask at 10000 - p |

## Hours

The exchange schedule (`/exchange/schedule`) shows trading 24 hours a day,
every day, except Thursdays 03:00-05:00 (**unconfirmed:** the time zone is
not stated in the response; ET is assumed). Neither window overlaps the
ladder's session, 08:00-23:59 ET.

## Fees

| | |
|---|---|
| `fee_type` | `quadratic` (GET /series/KXAAAGASD; `mm_live` reads it at startup) |
| `fee_multiplier` | 1 (same) |
| Taker fee | `roundup(0.07 x C x P x (1 - P))` to the next cent, per order, with C contracts at price P in dollars. From Kalshi's fee schedule PDF, as PMDE's `fees.yaml` records it (checked 2026-10-22) |
| Maker fee | None. The API docs define maker fees only for `fee_type` `quadratic_with_maker_fees` and `quadratic_with_combo_maker_fees`, and the API has no separate maker multiplier. ladder-mm reads `fee_type` and `fee_multiplier` from the series at startup and refuses every type but `quadratic` (decisions D38). The first live maker fill's `fee_cost` confirms it (open-questions Q2). |
| Rounding | Per the docs (`fee_rounding`), fees are computed to $0.000001, and a rounding fee aligns the balance to $0.0001 for direct members or $0.01 for others, with a per-order accumulator that rebates the excess. ladder-mm rounds each fill's fee up to the cent, never less than the true fee. Unconfirmed against a real fill (open-questions Q3). |

At P = 0.50, C = 10, the taker fee is roundup(0.175) = $0.18, or 180 bps
on 10 contracts. That is 18 bps a contract, about 2c of edge needed per
round trip at mid-ladder.

## Activity

`KXAAAGASD-26DEC04`: 3,514 trades and 670,700 contracts across 17 rungs,
almost all on the 6 rungs nearest the settled value (3.4900-3.5150).
Trades run all session, heaviest at 13:00-15:00Z (just after the open) and
03:00-05:00Z (the last two hours).

## Market list (`GET /markets?event_ticker=`)

`io/kalshi_rest` reads each rung's `ticker`, `strike_type`, `floor_strike`
(a JSON number, e.g. `3.455`), `status`, `result`, `open_time` and
`close_time`. A trading market's `status` reads `active` in responses,
although the list filter for it is `status=open`. Checked live with
`kalshi_check --event KXAAAGASD-26DEC05` on 2026-12-05.

## Trades (`GET /markets/trades`)

```json
{"count_fp": "1.00", "created_time": "2026-12-04T00:45:59.746728Z", "is_block_trade": false,
 "no_price_dollars": "0.0100", "taker_book_side": "ask", "taker_outcome_side": "no",
 "taker_side": "no", "ticker": "KXAAAGASD-26DEC04-3.4650",
 "trade_id": "072ac774-6d79-a306-6030-cbd0a09ad882", "yes_price_dollars": "0.9900"}
```

`taker_book_side` is the taker's side of the YES book. `ask` means the
taker sold YES (here, by buying NO at 1c), so a resting YES **bid** at or
above `yes_price` traded. `bid` means a resting YES **ask** at or below
`yes_price` traded. `taker_side` is deprecated. `created_time` has
microseconds. `min_ts`/`max_ts` filters take seconds.

PMDE does not record trades over the websocket. ladder-mm's paper fills
use trades fetched from this endpoint after the fact.

## PMDE's recorded book lines

Written by `pmde-scan` (PMDE Step 0) to
`opens/sessions/KXAAAGASD/<event>.jsonl`, one file per event and one
JSON object per line, in the order received. A summary line per market
goes to `opens/sessions.jsonl` when its recording ends. Field names come
from `internal/opens/capture.go` (`EventRecord`); the lines below are
real, from 2026-12-05.

Snapshot (the full book; levels are `[price_bps, size_centi]` ascending):

```json
{"market":"KXAAAGASD-26DEC05-3.4550","series":"KXAAAGASD","event":"KXAAAGASD-26DEC05",
 "rung":"Above 3.4550","strike_type":"greater","floor":"3.455","open_ms":1796389200000,
 "type":"snapshot","seq":1,"recv_ms":1796439311498,
 "yes":[[100,468700],[200,12200],...,[9900,1272545]],"bid":9900,"bid_sz":1272545}
```

Delta (one level's signed change):

```json
{"market":"KXAAAGASD-26DEC05-3.4850","series":"KXAAAGASD","event":"KXAAAGASD-26DEC05",
 "rung":"Above 3.4850","strike_type":"greater","floor":"3.485","open_ms":1796389200000,
 "type":"delta","seq":18,"ts_ms":1796439314000,"recv_ms":1796439316762,
 "side":"no","price":9600,"delta":-500,"ask":200,"ask_sz":1562838}
```

| Field | Meaning |
|---|---|
| `market`, `series`, `event` | tickers |
| `rung`, `strike_type`, `floor`, `cap` | Kalshi's `yes_sub_title` and strike fields, as strings. `floor` is the strike in dollars ("3.485"); it is not a price |
| `open_ms` | the market's `open_time`, Unix ms |
| `type` | `snapshot`, `delta` or `stale` |
| `seq` | the subscription's sequence number, shared by every market on the connection, so one market's lines skip numbers |
| `ts_ms` | Kalshi's timestamp (deltas only) |
| `recv_ms` | when PMDE read the message, Unix ms |
| `side`, `price`, `delta` | a delta: the book (`yes` or `no` bids), the level's price in bps **on that side**, and the signed size change in hundredths of a contract |
| `yes`, `no` | a snapshot: each side's bid levels, `[price_bps, size_centi]` |
| `bid`, `bid_sz`, `ask`, `ask_sz` | PMDE's best YES bid and ask after the line, each present only if that side has size. Derived; the replay rebuilds the book and does not trust these |
| `stale` | set on the line after which the book is untrusted (`seq_gap`, `dropped`, `invalid_update`, `reconnect`; `unsynced` before the first snapshot). Every book is a hole from here to its next snapshot |

The yes and no prices in a delta are on their own sides. A `no` level at
9600 is a NO bid at 96c, which is a YES ask at 4c (10000 - 9600 = 400).
In the line above, PMDE's `ask` is 200 after the change, because a better
NO bid at 98c remains.

Two observations from the smoke run:

- `recv_ms` ran about 2.7 s behind `ts_ms` on a Windows laptop: either
  clock skew or batching. The replay orders events by line order (seq),
  not by either clock. It uses `ts_ms` when matching trades, which carry
  Kalshi's clock.
- Rungs Kalshi adds during the day arrive on their own connection and
  have their own `seq` run. They are still in the event's file.
