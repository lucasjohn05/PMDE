# Kalshi on-request weather (rain) markets: research

Status, 2026-12-12: **step 1 (rules) is done. Stopped before step 2.** The rules
discourage RFQs that don't end in a trade (see "Verdict"). Nothing was created,
quoted, accepted or deleted. Only public, unauthenticated endpoints were read.

Update, 2026-12-12 evening: a passive watch is running (`pmde-wx`, see "The
watch" at the end), and the maker side, a draft taker rule and a question
for Kalshi support are written up below it. Still no RFQ, quote or order.

Update, 2026-12-14: the watch stalled 12-13 09:15Z and was fixed and extended
to 12-17 19:30Z; a forecast audit (NBM QMD, NBM core, HRRR) is in "Forecast
audit" after "The watch".

## Sources read

- docs.kalshi.com: `getting_started/rfqs`, `getting_started/weather_rfqs`,
  `getting_started/rate_limits`, `getting_started/fee_rounding`,
  `api-reference/communications/create-rfq`, `create-quote`, `accept-rfq-quote`,
  `api-reference/markets/create-weather-point-market`,
  `get-weather-point-market-availability`, `websockets/communications`
- Contract terms: `https://assets.kalshi.com/contract_terms/USPRECIPTOTAL2.pdf`
- CFTC class certification, 2026-11-19 (lists from 2026-11-20):
  `https://assets.kalshi.com/regulatory/product-certifications/USPRECIPTOTAL2.pdf`
- `GET /series/KXRFQRAIN`, `GET /series/KXRFQRAINHOURS`,
  `GET /weather_point_markets/availability` (public)
- Not read: the confirm, get-rfq and delete-rfq pages, the FIX RFQ page, and
  USPRECIPHOURS2 (the rain-hours terms).

## Products

| Series | Variable | Threshold | Terms |
|---|---|---|---|
| KXRFQRAIN | `precip_total`: window total | hundredths of an inch, 0-2000 | USPRECIPTOTAL2 |
| KXRFQRAINHOURS | `precip_hours`: hours with at least 0.01 in | whole hours | USPRECIPHOURS2 |

In production only these two rain variables are offered, and only in CONUS.
Availability (live): `enabled: true`, `max_window_hours: 24`, `max_window_days: 2`.
Temperature series (KXRFQHIGH/LOW) exist on demo only.

## Flow

**Requester**
1. `POST /weather_point_markets` with lat, lon, variable, strike_type
   (`greater`/`less`/`between`), floor/cap, date, start_hour, end_hour (exclusive)
   and an IANA timezone. It returns `market_ticker` and `created`.
2. `POST /communications/rfqs` with the ticker, the size (`contracts_fp` in steps of
   0.01 contract, or `target_cost_dollars`) and whether to rest the remainder.
3. Makers send private quotes (`yes_bid`, `no_bid`).
4. The requester accepts one side
   (`PUT /communications/rfqs/{rfq}/quotes/{q}/accept`).
5. The maker confirms within 30 s. The order executes after a 15 s timer, and
   anything left over goes to the public book.

An open RFQ closes itself after about 3 hours and cancels its quotes.

**Maker**
- Listens on the `communications` WS channel (`rfq_created`) and sends
  `POST /communications/quotes`.
- A quote is implicitly for the full RFQ size.
- Bids must be below $1, and a quote with both bids above $0.75 is rejected.
- Not confirming an accepted quote counts toward "quoting penalties". Repeat
  failures rate-limit quote creation (409 `quote_timed_out`).

**Can a regular account quote?** weather_rfqs says: "Quoting needs no approval;
weather pricing is enabled per account". The pricing *endpoint*
(`/weather_point_markets/{ticker}/pricing`) is gated and returns 403 without
access. The quoting itself is not gated. So yes, on paper; this is not verified
with your key.

## Limits

| Limit | Value |
|---|---|
| Open RFQs | about 100 per subaccount, and 1 per market (409 `already_exists`, 429 `open_rfq_limit_exceeded`) |
| Token cost | Create RFQ 10 tokens, Create Quote 2, from the Write bucket (Basic 100/s) |
| Markets per event | 40 |
| Market creation | a daily rolling-24h account limit (429 `weather_point_market_limit_exceeded`); the count is not published |
| Window start | at least 6 h from now and within 365 days, on whole UTC hours; at most 24 h long |

## Contract, payout, fees

- **Contract**: $1 notional, Settlement Value $1.00, tick $0.01, price band
  $0.01-$0.99. Max payout is $1 per contract, less the price paid.
- **Position accountability**: $25,000 per strike per member.
- **Minimum size**: not stated for weather. The RFQ size field takes 0.01-contract
  steps.
- **Fees**: the series says `fee_type: quadratic`, `fee_multiplier: 1`, which is
  Kalshi's standard taker formula, roughly ceil(0.07·C·P·(1-P)). No
  weather-specific schedule is published. The CFTC filing defers to Rulebook 3.13
  and the website. Maker fees on RFQ fills are not stated.

## Settlement (from the contract terms; these govern)

- **Product**: MRMS **`MultiSensor_QPE_01H_Pass2`** (Pass 2, 1-hour, CONUS) from
  NCEP, delivered through Sensible Weather. NCEP's own file governs if the two
  differ. Pass 1, Radar-Only, models and satellite are explicitly excluded.
- **Aggregation**: sum, in mm, of every 1 h accumulation that begins at or after
  the window start and ends at or before the window end. Divide by 25.4 and round
  to 0.01 in, with exact halves rounding up. Then apply the operator.
  - The API's `greater` means strictly above, so "above 0.10" needs 0.11 in or
    more after rounding.
- **Grid snapping**: the point is rounded to 3 decimals, and the value is the
  ~1 km MRMS cell containing it. A point on a boundary goes to the north cell,
  or to the east cell if the boundary runs north-south. The API moves such a
  point 0.001° N/E.
- **Timing**:
  - Trading closes at the end of the window.
  - Kalshi expects to settle about 2 h after.
  - Expiration moves earlier once every Pass 2 hour is published, or once the
    outcome is locked: since accumulations never go negative, a total that
    already clears the strike settles early.
  - Latest expiration is one week after the window ends, at 10:00 ET.
- **Missing data**: the docs and the contract terms disagree here.
  - The docs page says HRRR fills an MRMS hour that is still missing 24 h later.
  - The contract terms say no other product substitutes. If Pass 2 is still
    missing at expiration, the market settles at the last traded price under
    Rule 7.1.
  - The contract terms are the binding document. Worth asking Kalshi which one
    they apply.
- **Rain hours**: an hour counts at 0.01 in (0.254 mm) or more, unrounded. This
  is from the docs; the USPRECIPHOURS2 terms were not read.

## Free MRMS archive

- **Bucket**: `s3://noaa-mrms-pds` (NOAA Open Data Dissemination on AWS),
  anonymous access. Files are under
  `CONUS/MultiSensor_QPE_01H_Pass2_00.00/YYYYMMDD/MRMS_MultiSensor_QPE_01H_Pass2_00.00_YYYYMMDD-HH0000.grib2.gz`.
- **How far back**: the earliest folder is **2020-10-14**, checked 2026-12-12.
- **Latency**: files land about 56 min after the hour, from 2026-12-11
  LastModified times.
- **Live source**: `https://mrms.ncep.noaa.gov/data/2D/MultiSensor_QPE_01H_Pass2/`.
- **Older data**: the Iowa Environmental Mesonet MTArchive has older MRMS, not
  checked.

## Verdict on step 2

The stop condition was "if the rules discourage requesting quotes without intent
to trade". It is met:

1. **The RFQ guide penalises it.** Verbatim: "If you create a large number of RFQs
   and few of them end with an accepted quote, creating an RFQ can cost more tokens
   than usual from your Write budget, so you reach 429 too_many_requests sooner."
   This is an explicit disincentive aimed at exactly this pattern. It is not a
   prohibition.
2. **The listing basis is hedging.** The contract terms say iterations are listed
   "corresponding to the risk management needs of Members". Step 2 would list 15
   new public markets with no such need.
3. **Makers do real work.** "Makers price every RFQ they receive." Fifteen
   no-intent RFQs make them price 15 fake requests.

Nothing found says it is prohibited or sanctionable. The cost is a heavier
RFQ token price for the account.

## Ways forward that need no RFQs (not started)

- **Step 4 as written**: passive. Subscribing to `communications` and logging
  `rfq_created` for KXRFQRAIN*.
  - Quotes are private to each requester-maker pair, so this gives flow but not
    maker prices.
- **Public trades**: `GET /markets/trades` and the orderbooks of KXRFQRAIN*
  markets other people created.
  - Executed RFQs leave prices, and any remainder rests on the public book.
  - This gives real maker prices without our own RFQs. It also supports step 3
    (NBM comparison) and step 5 (MRMS Brier) on those markets.
- **Real RFQs**: only for trades you would actually take, at a size you'd
  accept, so that some RFQs end in an accept.

## The watch (`pmde-wx`, running 2026-12-12 19:25Z to 2026-12-17 19:30Z)

Code: `cmd/pmde-wx`, `internal/wx`. Research only: no order, quote or RFQ
code exists in it. Runs on the droplet as `pmde-wx-watch.service` (static
binary in `/opt/wx/bin`, not docker; frozen services untouched), one Kalshi
websocket connection out of the 10 reserved (mm_alert uses at most 7 of them,
so 8 of 10 worst case; the scanner's 186-of-200 total is unchanged). It stops
itself at `-until`; on any later restart it exits 0 at once.

- **Logs**, in `/opt/wx/data` (UTC days):
  - `rfq-YYYYMMDD.jsonl.gz`: every `rfq_created` / `rfq_deleted` on a `KXRFQ`
    market: receive time, RFQ id, ticker, size (`contracts` or `cost`),
    Kalshi's timestamp, and the creator id when it is not the placeholder
    (an RFQ deleted with a real creator id executed).
  - `markets-YYYYMMDD.jsonl`: once per ticker: point, window (UTC start,
    end, hours), threshold, first RFQ seen.
  - `trades-YYYYMMDD.jsonl`: public trades on those markets (raw message +
    `yes_bps`).
  - `status.jsonl`: connects, drops, Kalshi errors, hourly counts.
- **Scale, first minutes.** The communications channel carries every RFQ on
  Kalshi: ~7,500 messages/s, 99% combo RFQs. They are dropped by a byte
  prefilter before parsing (CPU 17-19% of the one vCPU; 16 MB RSS).
  Weather RFQs arrive at ~30/s on ~10/s distinct markets; median RFQ life
  3.6 s (p90 10 s); about 1 in 200 ends in an execution. Logs ~250 MB/day.
- **Trades** come live from the `trade` channel, which only sends `KXRFQ`
  markets to a subscription naming them: each market is added at its first
  RFQ and removed when its window closes. The REST list per traded market
  at scoring time is the record the scores use.

**Scoring** (`pmde-wx score`, hourly timer `pmde-wx-score.timer`): for each
market the watch saw, once its window closed 2 h ago:

- Outcome from MRMS Pass 2 (`s3://noaa-mrms-pds`, decoded with the standard
  library: PNG packing), cell and rounding per the contract terms; compared
  with Kalshi's `result`. An hour still missing 26 h after the close is
  scored `mrms_missing` (Kalshi turns to HRRR at 24 h).
- Trades over REST (`/markets/trades?ticker=`); each trade gets its price,
  the outcome and the Brier score of the price.
- NBM (`s3://noaa-nbm-grib2-pds`, QMD 6-hour APCP percentiles 0-100%) as of
  the trade: the newest 00/06/12/18Z cycle whose files were published before
  the trade (QMD posts ~7.4 h after the cycle). Windows don't line up with
  the 6-hour periods and QMD gives no joint distribution, so two bounds are
  kept: comonotonic (periods move together) and independent (Monte Carlo).
  For "any rain over 24 h" the truth lies between them. Rain-hours markets
  get no NBM number (QMD has no hourly exceedance at these thresholds).
  NBM is only computed for trades from the watch's start (19:25Z), since
  each older cycle costs ~25 MB of downloads per 6-hour period.
- **Validation (2026-12-12):**
  - **Outcomes:** 4,569 markets that settled 12-11 (3,716 totals, 853 rain
    hours, every traded one plus 3,000 untraded). The MRMS outcome
    computed here **matches Kalshi's result on all 4,569**.
  - **NBM grid lookup:** NBM 6 h p50 against MRMS at 6,000 random points.
    Skill (CSI of ≥ 0.254 mm) peaks at zero east-west shift and within one
    25 km step north-south, and falls off with distance.
  - **QMD data quirk:** QMD percentiles are sometimes slightly out of
    order in the source; they are sorted before use.
- **Cost:** about 1.7 min per NBM cycle on the droplet. The cache holds
  ~0.8 GB per cycle for 30 h. The hourly run is otherwise seconds to
  minutes (MRMS ~0.4 MB/hour file).

**Stall and fix (2026-12-13/14).** The watch stopped logging RFQs at
2026-12-13 09:15Z. The cause:
- During the droplet's daily memory pressure (08:37-09:03Z, the 06:30
  backfill cron), the watch fell behind.
- Kalshi sent error 25 ("Subscription buffer overflow") and dropped the
  communications subscription but kept the socket open.

Fix, deployed 12-14 18:36Z (user-approved):
- Reconnect on error 25 or after 2 min without RFQ traffic.
- Re-add markets without stalling the handler.
- Rain markets only: concert RFQs had slipped in.
- Go memory limit.
- Stop extended to **2026-12-17 19:30Z**.
- Scorer: skips 06-08Z, and a 429 defers markets to the next run;
  `-until` 2026-12-21.

RFQ data covers 12-12 19:25Z to 12-13 09:15Z, then from 12-14 18:36Z.

## Forecast audit (2026-12-14)

**Caveat first.** Almost all scored trades are on windows dated 12-13
(4,262 of 4,957), so this is about a day and a half of weather.
- Clusters: 28 "window date × Census division" clusters (fewer in most
  subsets), a rough stand-in for independent weather systems.
- CIs below are cluster bootstraps over those clusters. Treat every number
  as one or two weather regimes, not thousands of independent trials.

**Tools.**
- `pmde-wx audit`: QMD's own 6-hour P(> 0.254 mm) against MRMS at 4,000
  market points, 6 cycles × 5 periods, with the period shifted.
- `pmde-wx rescore`: each trade, as of its time, under four forecasts:
  - NBM QMD under three thresholds.
  - **NBM core** hourly cycles (posted ~1.5 h after the cycle):
    P(1-hour > 0.254 mm) per window hour, for "any rain" markets.
  - **HRRR**: the latest run published that reaches the window end.
    Neighborhood probability at r = 0/10/25/40 km: the share of grid
    points whose hourly amounts, rounded as MRMS stores them, would settle
    the market Yes.
- `rescore -markets`: the same forecasts for 8,665 markets as of their
  first RFQ, traded or not.
- Checks on the new code:
  - HRRR's hourly fields sum to its own 0-6 h total within 0.03 mm.
  - HRRR vs MRMS CSI is 0.59 at 18,939 points.
  - NBM core files use scan mode 0x50 (alternate rows reversed); after
    reordering, core correlates 0.94 with QMD for the same period, against
    0.39 without.

**1. The NBM comparison has no mismatch.**
- **Time alignment:** skill against MRMS peaks at zero shift. Brier by
  shift (climatology Brier in brackets):

  | Shift | −6 h | −3 h | 0 | +3 h | +6 h |
  |---|---|---|---|---|---|
  | Brier | 0.122 (0.147) | 0.100 (0.156) | **0.095 (0.169)** | 0.124 (0.178) | 0.180 (0.189) |

  QMD at the market points is skillful in general: 44 % better than
  climatology.
- **Threshold:** at MRMS's 0.1 mm steps, "> 0.00 in" means ≥ 0.15 mm, not
  0.127 mm. The rescore moves the threshold there; QMD's own lowest
  probability threshold is 0.254 mm. On 1,197 "> 0.00 in" trades the Brier
  score barely moves: 0.300 old, 0.299 settle, 0.292 at 0.254 mm.
- **Windows:** whole-6-h windows (0.293) score no better than partial ones
  (0.289).
- **Grid:** the MRMS outcome 2 km away differs in 2 % of point-periods
  (8-10 % when there's rain nearby). The 2.5 km vs 1 km difference is
  minor.
- **Staleness explains only part of it:**
  - QMD's median age at trade time is 10.9 h, NBM core's 1.4 h, HRRR's
    3.8 h.
  - On "> 0.00 in" trades the core's Brier is 0.277 (hours fully
    dependent), QMD's 0.292, and the price's 0.193.

**2. HRRR does worse than NBM.**
- On all 3,371 trades with an HRRR number, the Brier score was 0.342 at
  40 km and 0.433 at the point, against 0.186 for price.
- Deterministic neighborhood probabilities are overconfident against MRMS.
  On the 8,665 markets, HRRR r25 ≥ 90 % resolved Yes 73 % of the time.
- In the Mountain division, HRRR r25 ≥ 90 % on "any rain" markets resolved
  Yes only 28 % of the time (n = 483). The likely cause is snow and terrain,
  where MRMS under-reads and HRRR over-forecasts light precipitation.
  Elsewhere the same bucket resolved Yes 74-89 %.

**3. The forecasts fail on traded markets, not in general.** As of each
market's first RFQ:

| Markets | n | Climatology | NBM core | HRRR r25 |
|---|---|---|---|---|
| Untraded | 4,940 | 0.244 | **0.177** | 0.231 |
| Traded | 666 | 0.248 | 0.247 | 0.353 |

- **Takers come out ahead.** Trades were won by the accepting side
  (taker): YES takers paid 58.2c for 70.0 % Yes, CI on the gap
  [+5.7, +18.2]; NO takers paid 55.6c for 71.2 % No (CI on the gap includes zero).
- **Reading.** Trades happen where the public forecasts are wrong. Takers
  appear to know more than the quote and more than NBM or HRRR as of the
  trade (adverse selection against makers). An NBM-triggered taker rule
  would be drawing from the markets where NBM is least reliable.

**4. Calibration of trade prices** (all 4,957 scored trades; Brier 0.187
against climatology 0.250).
- **Prices are compressed toward 50c:**
  - 20-40c: 13.6 % Yes (gap −16.2, CI [−20.4, −4.5]).
  - < 20c: 3.0 % Yes (−12.3, CI [−14.9, −2.6]).
  - 60-80c: 77.1 % Yes (+8.5, CI [+2.4, +17.2]).
  - The same pattern holds in "> 0 h" (20-40c: 7.4 % Yes) and outside
    Florida.
- **By group:**
  - **Threshold, window length, lead:** no gap separates from zero. The
    12-24 h lead bucket is −19.5 with CI [−35.8, +4.6].
  - **Region:** Mountain is −20.0 (price 44.7c, 24.7 % Yes;
    CI [−37.2, −12.9], 4 clusters only). Midwest is +8.6 (CI [+4.5, +15.0]).
    The positive gaps in Pacific, West North Central and New England rest
    on 2-3 clusters each.
  - **Florida:** 69 trades, 3 clusters, gap −4.0 (CI [−9.3, +45.0]): no
    signal.
- **On a taker rule:** buying at the quotes taken in these trades would
  have paid off as above. The trades are themselves selected by informed
  takers, though, so the quotes a new requester would get, and which of
  them fill, are not observed.

**Florida** (Census county centroids; points near the GA/AL line can be
misassigned):
- **Markets:** 3,316 of 101,115 markets seen (3.3 %), at 1,018 points.
- **RFQs:** 31,030 of 1,136,001 (2.7 %), with 95 executions.
- **Trades:** 69 scored trades in 60 markets (1,981 contracts); 106 live
  trades logged.
- **Most-requested places** (nearest Census place within 15 km):

  | Place | RFQs | Points |
  |---|---|---|
  | North Port | 3,928 | 108 |
  | Goulding (Pensacola) | 2,472 | |
  | Crestview | 1,261 | |
  | Key West | 1,047 | |
  | Miami | 945 | |
  | Gainesville | 908 | |
  | Town 'n' Country (Tampa) | 844 | |
  | Holden Heights (Orlando) | 832 | |
  | Mangonia Park (West Palm Beach) | 818 | |
  | Jacksonville | 798 | |
  | Virginia Gardens (Miami airport) | 796 | |
  | Holly Hill (Daytona) | 741 | |
  | Tampa | 667 | |
  | Tallahassee | 645 | |

- **Trades by place:** spread thin. The most were rural near Lake Placid
  (9), then Perry (8), Jupiter Farms (6), Ebro and Niceville (5 each).

**Bottom line for the taker rule.** NBM isn't broken, and HRRR is no
better. No public forecast as of trade time beat the price on traded
markets; on untraded ones NBM core was clearly skillful. Before any rule:
- Decide whether to act on markets that would otherwise go untraded. That
  means requesting RFQs, which the rules discourage when they don't end in
  a trade.
- Recheck after the extended watch, with more weather regimes.

## Maker side: what a regular account needs (research, no code)

From docs.kalshi.com (`getting_started/rfqs`, `getting_started/weather_rfqs`,
`api-reference/communications/*`), read 2026-12-12:

- **Approval: none to quote.** "Quoting needs no approval." Any account with
  an API key can quote.
- **Channel:** authenticated websocket, `communications` channel. RFQs on
  every user's markets arrive as `rfq_created` by default (`user_filter:
  "self"` narrows it to your own). The ticker alone defines the market
  (point, UTC window, threshold). Quote events (`quote_created`,
  `quote_accepted`, `quote_executed`) go only to the maker and the requester.
  FIX also carries RFQs.
- **Create Quote:** `POST /communications/quotes` with `rfq_id`, `yes_bid`,
  `no_bid` (dollars, whole cents for single markets, each below $1, one may
  be 0 to decline that side, not both, not both above $0.75),
  `rest_remainder` (required), optional `post_only`, `subaccount`. A quote is
  for the full RFQ size; a new quote on the same RFQ replaces yours; makers
  can't see each other's quotes. Costs 2 write tokens (Basic tier: 100/s).
- **Accept / confirm:** the requester accepts one side
  (`PUT /communications/rfqs/{rfq}/quotes/{q}/accept`, `accepted_side`
  yes|no). The maker then confirms
  (`PUT /communications/rfqs/{rfq}/quotes/{q}/confirm`). **For weather
  markets the confirm window is 3 seconds, not 30**: every `KXRFQ` market is a
  High Volatility Market (confirm 3 s, execution timer 1 s; standard markets
  have 30 s / 15 s). Confirmed means committed. The order hits the book after
  the timer, and fills show in `/portfolio/fills` (match `creator_order_id`).
- **Penalties:** not confirming an accepted quote, or a post-only quote
  cancelled because it would cross, counts toward "quoting penalties".
  Repeat failures time quoting out (`409 quote_timed_out`, `X-Retry-After`
  header). `GET /communications/quotes/stats` shows the confirm rate over
  the last 10,000 accepted quotes; once an hour a would-be timeout becomes a
  3-minute burst instead.
- **What it would take for us:** a maker process that answers RFQs within
  seconds (they live a median 3.6 s) at ~10 new markets/s, holds a price
  model for any CONUS point/window/threshold, and confirms within 3 s. That
  is the mm codebase's job, not PMDE's, and would sit under core/risk. The
  balance has to cover each quote's full size on either side.

**The gated "weather pricing endpoint"**:
`GET /weather_point_markets/{market_ticker}/pricing` returns the data
provider's `yes_probability` for a rain market under the market's own
settlement rules. It also returns the exceedance curve behind it:
`source_model` (e.g. `gefs`, 30 members, or `climatology` for far windows),
`ensemble_init_time` and `generated_at`. It is a reference for makers, not
needed to quote. Without access it returns 403 `permission_denied`.

- **How to request access:** "reach out to your Kalshi contact, or to
  institutional@kalshi.com, so Kalshi can allowlist your account in each
  environment you use". Access may be restricted or withdrawn.
- **Terms:** the data is licensed. Use it only for quoting on Kalshi; don't
  redistribute or store it for other uses; `Cache-Control: no-store`, so fetch
  fresh per quote.
- **For us:** storing its numbers to backtest against NBM would breach the
  terms. If we get access, it is for live quoting only.

## Draft: pre-registered taker rule (paper only until approved)

Status: **draft for review. Not built, nothing requested.** Write-only
actions (create market, create RFQ, accept) are out of scope until you
approve a live trial.

**Universe.** KXRFQRAIN (window totals) only. Rain hours need an hourly
model we don't have.

- **Points:** a fixed list of 20 points, written down before the first run.
  Proposal: the 20 points with the most distinct RFQ'd markets in the
  watch's first 3 days. Those are where makers already quote.
- **Windows and thresholds:** the next local calendar day (the 24H window
  most RFQs use), at thresholds G0 (any rain), G10 (> 0.10 in) and L1 (none).

**Signal.** At each QMD cycle (~4 a day, once published), compute NBM's
P(Yes) for every point × threshold for windows starting 6 h or more ahead.
Use both aggregation bounds (comonotonic and independent).

- **Trigger:** *both* bounds ≤ 10% (we want No) or *both* ≥ 90% (we want
  Yes).
- **Model probability:** the bound less favourable to us. That is the
  larger P(Yes) when we buy No, the smaller when we buy Yes.

**Request.** One RFQ for 5 contracts (`contracts_fp: "5.00"`,
`rest_remainder: false`) per triggered market. At most **N = 10 RFQs a day**,
first come first served by trigger time. Never two open RFQs on one market.

**Accept.** Only if the quote implies at least **10 points of edge after
fees** on the side we want, for the full 5 contracts:

- Buying Yes at price `p`: `P_model(Yes) - p - fee(p) >= 0.10`.
- Buying No at price `q`: `(1 - P_model(Yes)) - q - fee(q) >= 0.10`.
- `fee` is the quadratic taker fee per contract (series `fee_type:
  quadratic`, multiplier 1): `ceil(0.07 * 5 * P * (1-P) * 100) / 100 / 5`.
  Maker fees on RFQ fills are unpublished, so treat ours as taker.
- **Open question:** which price you pay for a side you accept. A quote
  carries the maker's `yes_bid` and `no_bid`, and the docs don't say whether
  accepting `yes` buys Yes at `1 - no_bid` or at something else. Settle it on
  demo before any paper result is trusted.
- If no quote qualifies within 60 s, let the RFQ lapse; never chase.

**Acceptance-rate guard.** Kalshi raises the token cost of RFQs for accounts
that rarely accept. If fewer than 30% of the last 20 RFQs ended in an accept,
halve N for the next day; below 10%, stop and review. With a 10-point edge
bar, a low acceptance rate is the expected failure mode.

**Paper phase (now).** We can't see quotes without sending RFQs. So the paper
test prices each triggered market at the **public trades** the watch records
on the same market. Rule: the first trade after the trigger, at the price the
taker paid on our side.

- Count a paper fill only if that price meets the edge rule.
- Fixed before any data: 5 contracts, fees as above, outcome from MRMS Pass 2.
- Report: paper P&L per contract with a bootstrap 95% CI by day, the hit
  rate against the model probability (calibration), and how often a trigger
  had any trade at all.

**Decision rule.** Ask for live approval only after at least 50 paper fills
whose P&L per contract has a 95% CI above zero. Live would start at the same
5 contracts and N, under core/risk limits like mm_alert.

## Draft: question to Kalshi support (missing data rule)

To: support@kalshi.com
Subject: Weather cover markets (KXRFQRAIN / KXRFQRAINHOURS): which missing-data rule applies?

> Hello,
>
> I'm looking at the rain cover markets (KXRFQRAIN and KXRFQRAINHOURS) and
> found two different rules for an MRMS hour that never arrives:
>
> 1. The API docs (Weather Cover Markets, "When data is late or missing") and
>    each market's `rules_secondary` say an hour MRMS still lacks 24 hours
>    after the window ends is taken from NOAA's HRRR analysis for the point,
>    and that a market missing an hour from both is determined by the
>    exchange.
> 2. The contract terms filed with the CFTC (USPRECIPTOTAL2, certified
>    2026-11-19) name MRMS MultiSensor_QPE_01H_Pass2 as the only source, say
>    no other product substitutes, and say a market whose Pass 2 data is
>    still missing at expiration settles at the last traded price under
>    Rule 7.1.
>
> Could you tell me:
>
> - Which of the two governs markets listed today, and whether the contract
>   terms have been (or will be) amended to match the docs? Is the same true
>   for USPRECIPHOURS2?
> - If HRRR applies: which HRRR field and lead (e.g. the analysis hour's
>   1-hour accumulated precipitation), and is the grid cell chosen the same
>   way as for MRMS (cell containing the point, north/east on a boundary)?
> - If the last traded price applies: what happens to a market with no
>   trades?
>
> Thank you.

(Unsent. Send it from your account's address if you agree.)
