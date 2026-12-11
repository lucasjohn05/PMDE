# Open scanner

The open scanner looks for Kalshi series where one market maker posts
the opening quotes from a crude model. It records market opens, joins
them with how the markets settled, and ranks series. It is record-only:
there is no order placement and no trading code anywhere in it.

The signature it looks for, per series:

- the same opening size on both sides, open after open (one maker,
  one script);
- opening mids across an event's rungs that sit on a two-parameter
  normal CDF (a crude model);
- opening mids that are miscalibrated against results (the model is
  wrong in a repeatable way);
- enough opens a day, at enough size, for that to matter.

## Pipeline

```
Kalshi REST ──> discovery ──> schedule ──> capture (one connection per event)
  /series         daily series snapshot        │ bounded queue, blocks
  /markets        new-series log               ▼
  /events                                   recorder ──> opens/events/<series>/<day>.jsonl
                                                         opens/captures.jsonl
Kalshi REST ──> pmde-opens backfill ──> opens/backfill.jsonl ──> pmde-opens report ──> table + CSV
  /markets, /markets/trades, candlesticks, /historical/*
```

| Step | Code | Command |
|---|---|---|
| 1. Discovery | `internal/kalshi/rest.go`, `internal/opens/discovery.go`, `schedule.go` | `pmde-scan` |
| 2. Open capture | `internal/kalshi/multifeed.go`, `eventclient.go`, `bookevent.go`, `internal/opens/capture.go` | `pmde-scan` |
| 3. Settlement backfill | `internal/opens/backfill.go` | `pmde-opens backfill` |
| 4. Analysis | `internal/opens/report.go`, `calibration.go`, `fees.go`, `reporttext.go` | `pmde-opens report` |
| Triage | `internal/opens/triage.go` | `pmde-opens series`, `pmde-opens triage` |

What is reused rather than duplicated: the capture uses the same
`Book`, `Queue`, backoff and drop-and-mark-stale rule as `cmd/pmde`.
The connection type is new: `kalshi.EventClient` holds the books of
several markets on one subscription, next to the one-market `Client`
that `cmd/pmde` runs, which is unchanged. The JSONL files go through
`storage.Appender`, which wraps the tick segments' open/repair/flush
code. The REST client retries with the websocket client's `backoff`.

## How an event is captured

The rungs of an event that open together are one capture: one
connection, one `orderbook_delta` subscription naming every rung
(`market_tickers`).

- **Grouping.** When any rung of an event comes within `lead` of its
  `open_time`, every scheduled rung of that event opening within
  `window` of the earliest one is taken with it. The capture subscribes
  `lead` before the first open and records until `window` after the
  last. A rung opening later than that is a separate capture.
- **Whole or not at all.** `max_concurrent` counts connections. An
  event that comes due with every slot taken is skipped whole, and so is
  one whose first rung has already opened. No event is captured in part.
  `opens_skipped_total` counts the rungs.
- **Shared seq.** Kalshi numbers every message of a subscription with
  one `seq`: one snapshot per market first, then the deltas of all the
  markets interleaved. A gap therefore cannot be pinned on a market, so
  a gap, a dropped message or a bad update marks every book on the
  connection stale. Each rung's record gets a `stale` line, each rung is
  flagged incomplete, and the connection is replaced; the new
  subscription starts with a fresh snapshot per rung.
- **Unsubscribing** is closing the connection.

## What counts as a quote

One definition is used everywhere: triage, backfill, report, the
new-series alert and the bad-maker evaluation. It is `quote` in
`opens.yaml`.

- A **two-sided quote** is a best bid and a best ask no more than
  `quote.max_spread_bps` apart (default 1000, 10c), each with at least
  `quote.min_size` contracts resting at its price (default 10; at least
  1).
- Price levels with less than the minimum size are **passed over**, not
  disqualifying: half a contract bid at 45c in front of 20 at 40c leaves
  the quote at 40c. A 1c bid and a 99c ask (a stub book) fail the spread
  cap whatever their size.
- From a **capture**, the book is rebuilt level by level from the
  snapshot and deltas, and the opening quote is the first moment the
  rule is met.
- **Candlesticks have no sizes**, so a quote read from one (triage, and
  backfilled markets with no capture) is held to the spread cap only.
  The report marks where that is the case (`capt`, `cal_from_candles`).
- Each backfill and triage row records the rule it was built under
  (`rule_spread_bps`, `rule_min_size`). A row built under another rule
  is rebuilt on the next run. The report holds every row to the current
  rule and says how many were built under a different one.

## The new-series alert

When a series detected as new (see Assumptions) gets a two-sided quote
under the quote rule on any of its markets within its first
`new_series_days` (14), the scanner records it once per series:

- a log line, `opens: NEW SERIES QUOTED <ticker> (<title>, first seen
  <time>): <market> bid <price> x <size>, ask <price> x <size>
  contracts, spread <bps> bps, <seconds> after its open`;
- a line in `opens/new_series_quotes.jsonl`;
- the gauge `opens_new_series_quoted`, whose value is the quote's Unix
  time and whose labels are `series`, `title`, `market`, `bid`, `ask`
  (cents), `bid_size`, `ask_size` (contracts) and `spread_bps`, **only for
  a series whose profile lists 10 or more events a day**
  (`SingleAlertEventsPerDay`, `internal/opens/tracker.go`). A series
  whose profile shows that only later (the +5m follow-up refreshes it) is
  exposed then. Every other quoted series is in the daily digest below.

The check runs live in the capture: for a new series still waiting for
its quote, each rung's full book is rebuilt from the events and held to
the rule after every one. Only captured opens are seen, so a new series
with more events opening at once than `max_concurrent` allows can be
missed.

**Late quotes** (2026-12-09). A maker that quotes minutes after the
open is not seen by a 60 s capture. When a new series' capture ends
without its first quote, the event is handed to the tracker
(`Tracker.WatchLate`), which looks at the event's top of book over REST
(`/markets?event_ticker=`, one call per check on its 1 req/s client) at
**+5m, +15m and +1h** after the open (`LateQuoteChecks`). The first
check whose best market meets the quote rule (the narrowest spread,
then the larger smaller side) is recorded as the series' first quote,
with `late: true` and `source` (`rest+15m`); the log line, the single
alert and the digest treat it like any other, and the digest marks it
`(late, rest+15m, +16 min after open)`. Its time is when the check saw
it, not when it was posted, and a REST top of book is one level, so its
size is the best price's only. A check that fell behind is folded into
the latest one due; a series quoted meanwhile is dropped. Pending checks
are saved to `opens/late_checks.json` on every change and read back at
startup, so a restart keeps them; one whose last check fell due more
than 6 hours (`followUpGiveUp`) before the restart is dropped. The gauge stays exposed until the series is past its 14 days,
across restarts (the file is read back at startup), so the alert fires
once.

Grafana: rule `pmde-new-series-quoted` in the PMDE folder
(`deploy/monitoring/alerts.yaml`), on `opens_new_series_quoted{job="pmde-scan"}`,
to the `pmde-email` contact point. Its email subject names the series
and title, and the body has the market, both sides and the spread. It
groups by series, repeats at most every 30 days, and keeps firing for
15 minutes across scrape gaps, so a scanner restart does not send it
again.

### Which new series are watched

Under `max_new_series`, new series are ranked by what they are likely
to give, not by age alone (2026-12-09). On 12-05 a restart after the
disk-full outage detected 166 series at one instant; the old rule (most
recent first, ties by ticker) kept the first 100 by name, and 65 of them
had no markets and 93 had already opened, while 8 with opens to come
were never captured. `Discovery.Watched` now sorts by:

1. markets still to open (the last market poll found some), then
   unchecked (never polled, or found empty over an hour ago,
   `emptyRecheck`), then found empty;
2. more events a day (the tracker's profile, else Kalshi's frequency
   label);
3. more recently detected;
4. ticker.

A series found empty leaves its slot to an unchecked one at the next
market poll (every minute), so a big batch is sorted out in a few
minutes. A series only counts as empty for an hour, then gets a slot
again when one is free, so one that lists events later is seen.

## New series: profile, opening, follow-ups and the digest

Since 2026-12-09 (`internal/opens/tracker.go`, a goroutine of pmde-scan
with its own REST client at one request a second):

- **Profile** (`new_series_profiles.jsonl`, last line per series is
  current): every new series is profiled when detected, and a quoted one
  again at +5m and +24h. From its open and unopened markets:
  - **Events a day and a week.** These are events per distinct event close
    time, divided by the median gap between close times in days (`from:
    listing`). With fewer than two close times they come from Kalshi's
    `frequency` label instead (`from: frequency`: fifteen_min 96, hourly
    24, daily 1, weekly 1/7, monthly 12/365, quarterly 4/365, annual
    1/365). Otherwise they are unknown.
  - **Strikes per event**: the median and the maximum number of markets.
  - **Settlement source**: the series' `settlement_sources`, plus one
    market's `rules_primary`.
  - **`public_source`**: `yes` if a source has a URL off kalshi.com and off
    a short list of paid-data hosts, `no` if not, `unknown` if none is
    listed. It is a heuristic.
- **Opening** (`new_series_openings.jsonl`): in the capture where a new
  series gets its first quote, every rung of that event is watched to the
  end of the capture, and each rung's first qualifying quote is kept.
  **Mechanical** is `yes` when:
  - at least two rungs are quoted;
  - at least 80% of them have equal bid and ask sizes;
  - at least 80% are at the event's most common spread;
  - all were posted within one second.

  It is `no` otherwise, and `n/a` with one quoted rung.
- **Follow-ups** (`new_series_followups.jsonl`): at +5m, +1h and +24h after
  the first quote, the first-quoted event's markets are listed from REST.
  A series of 6 or more events a day also gets a `15m` one, for the
  weather-class alert (below).
  Each follow-up records:
  - the first-quoted market's best bid and ask, sizes and spread;
  - how many of the event's markets are two-sided, and their median
    spread.

  A follow-up not taken within 6 hours of due (the scanner was down) is
  recorded as `missed`.
- **Digest** (`digest/<day>.md`, daily at 14:00 UTC): the series first
  quoted in the 24 hours ending 13:00 UTC, so each has its +1h follow-up.
  They are ranked by:
  1. events a day, by tier: 10+, 1-10, weekly to daily, less, unknown;
  2. a spread still wider than the quote rule's 10c an hour after the
     first quote, or one-sided;
  3. a mechanical opening;
  4. a public settlement source;
  5. events a day exactly.

  The file has the ranked table and each series' detail. For the email,
  the scanner exposes `opens_new_series_digest` (one series per entry,
  labelled with its rank and what it was ranked on) for 3 hours. Grafana
  rule `pmde-new-series-digest` groups it into one email to
  `pmde-digest-email` (no resolve messages). If the scanner was down at
  14:00, the file is written when it comes back but no email is sent.
  The email's lines carry their rank; Grafana may list them in another
  order.

## The weather-class alert

A new series that looks like the hourly temperature markets did when
Lesniak traded them. The tracker checks it each time the series' profile
or follow-ups update, and fires once per series
(`new_series_weather_class.jsonl`). Only a series still new is checked:
detected within `new_series_for` (14 days). A series older than that,
such as KXTEMPMIAH, never fires, and a late follow-up of one quoted near
the end of its window doesn't either. All four conditions must hold:

- at least 6 events a day. The rate comes from the listing when it rests
  on at least 3 close times, otherwise from the frequency label. The 3
  is a guard: KXMEDIACOVER's 2 close times in 2028 gave it 36 a day.
- a public settlement source: one listed; or, failing that, a public
  agency named in the market's primary rules (NWS, NOAA, USDA, BLS, EIA,
  AAA, the Federal Reserve, Synoptic Data and others), since KXTEMPCHIHS
  lists only "Kalshi" but its rules name Synoptic Data. A source listed
  only as Kalshi, or blank, is "unknown": it passes, and the email says
  "settlement source unknown, check rules". Only a listed paid vendor
  (Bloomberg, LSEG, S&P, OPIS, ...) fails. The secondary rules aren't
  scanned, because the weather markets' secondary rules name NWS as a
  reference that is "not authoritative";
- 15 minutes after the first quote (a `15m` follow-up, taken only for a
  series of 6 or more events a day), the first-quoted market is wider
  than 5c, or not two-sided. If that market has closed by then, the
  series' open event decides, read once it has been open 15 minutes:
  wide if its median two-sided spread is over 5c, or none of its markets
  is two-sided. A closed market shows bid 0 and ask $1, which would
  otherwise count as one-sided. Until 12-11 this was read at +1h, which
  for an hourly series lands a few minutes into the next event, before
  its makers quote: whether it fired depended on the minute (below);
- a median of at least 5 strikes per event.

Whether the opening looked mechanical is reported in the alert but not
required. A fired series is exposed as `opens_weather_class` for a day;
the Grafana rule `pmde-weather-class` (severity critical) emails it, to
the pmde-email address, with the subject "WEATHER-CLASS MARKET: <series>
(<title>)".
Its contact point and rule are pushed by
`deploy/monitoring/push_weather_class_rule.py`, which has a `--test`
option. A restart evaluates nothing on its own, so a deploy doesn't fire
for older series. Backtest on 12-10: none of the 43 series quoted in the
previous 14 days would have fired; 6 of them had a +1h follow-up, which
was first recorded on 12-09. Positive control on the live hourly
temperature series (12-10): all four labelled "hourly", 24 events a day
from the label with 1-2 close times listed and from the listing with 3;
every condition holds but the spread. That depends on the minute: a real
+1h follow-up lands about 7 minutes into the next hourly event. At
18:08Z the open events' medians were 2-5c (no fire); at 17:39Z, Miami's
was 5.5c (fire); at 18:00Z nothing was quoted yet (all fire). Hence the
+15m read (12-11): the hourly temperature books had settled to 4-5c by
15 minutes into an event, so a mature hourly series doesn't fire.

## The bad-maker alert

`pmde-opens badmakers` runs every day after the backfill (same cron
line) and evaluates every series with backfilled opens over the
trailing `bad_maker.window_days` (30). A series is a **candidate** when
all of these hold, each threshold set under `bad_maker` in `opens.yaml`:

| # | Condition | Default | How it is measured |
|---|---|---|---|
| 1 | Quoted | 70% | Of the captured opens in the window, the share with an opening quote under the quote rule. Only captures have sizes, so candle-sourced opens are not counted either way. |
| 2 | Capacity | 200 | Median daily capacity in contracts (the report's `cap/day`). |
| 3 | One maker, one script | 70% | The share of captured opening quotes that are exactly the most common bid size, ask size and spread together. |
| 4 | Events | 30 | Settled events (not rungs) with an opening quote. |
| 5 | Wrong | | Either the **net edge** is above zero and so is its lower bound, the 90% interval's low end of the miscalibration less the null, half the median spread and the fee; or the **wing test**: of the rungs whose opening mid was under 10c or over 90c, more settled against their opening price (a low rung yes, a high one no) than the top of the `wing_interval` (90%) interval of that count for calibrated quotes. The interval comes from the same event simulation as the null (one draw per event). |

The run prints one line per series with the numbers behind each
condition, and writes `opens/bad_makers.json` (every series) and, for
each candidate notified, a line in `opens/bad_maker_flags.jsonl`.

**Notification.** A candidate is notified when it is first flagged, and
again after `notify_every_days` (7) if it is still a candidate. Its
alert fires from the notification until a day before the next one may
go out, then resolves with no email, so a renewed notification is a new
email: at most one per series per week. pmde-scan reads
`bad_makers.json` every minute and exposes the candidates as
`opens_bad_maker_alert_until_timestamp_seconds{series,title,thresholds}`
(when the alert stops) and `opens_bad_maker_stat{series,title,thresholds,stat}`
(the numbers). Grafana's rule `pmde-bad-maker` fires while the first
is ahead of now, and its email has the ticker, title, the rule, every
condition's number and the event count. It goes to the
`pmde-bad-maker-email` contact point, which sends no "resolved" email.

`pmde-opens badmakers -test-candidate` adds a made-up candidate,
`TEST-BAD-MAKER`, to check that the email arrives. The next run drops
it.

## The weekly summary

`pmde-opens weekly` writes a short markdown report on the week ending
when it runs, to `opens/weekly/<YYYY-MM-DD>.md` and
`opens/weekly/latest.md`. It reads only files; no network.

- **Bad-maker candidates** from the latest `badmakers` run, or "None".
- **Top 10 series by capacity** this week: median daily contracts and
  dollars at risk (near the money / wings), quoted of captured opens,
  spread, contracts traded per day in the window, and the opening
  quotes' traded/pulled shares.
- **New series** detected this week: title, category, frequency, opens
  captured, and whether they got a qualifying quote (with it, if so).
- **Wing calibration so far**, over every settled open on record: per
  series and for all together, the rungs (and events) with an opening
  mid under 10c and over 90c, their mean mid, how often they resolved
  yes, and how many settled against their opening price against what
  calibrated quotes would give, with the 90% interval from the event
  simulation. "above" marks a count over the interval.
- **Scanner health**: captures, markets, incomplete captures and
  resyncs (from `captures.jsonl`), skipped opens by reason (from
  `skips.jsonl`, which the scanner writes alongside
  `opens_skipped_total`), disk free and the data directory's size.
- **Gas model edge check (ladder-mm)**: `opens/weekly/edge-check.md` as
  written by ladder-mm's weekly job (`mm/deploy/edge-check-weekly.sh`,
  root's crontab, Mondays 11:00 UTC), included as it is with its headings
  nested, and flagged stale if over 8 days old. pmde computes none of it:
  it is the gas model against the market's opening mid on every live
  day so far, the best mid-anchored weight w, and the trial's progress to
  30 live days (mm/docs/edge-check.md).
- **Gas alert strategy (paper)**: `opens/weekly/alert-strategy.md`, the
  same way, written by the gas paper trader's weekly job (`python3 -m
  paper.alerts weekly`, root's crontab, Mondays 11:30 UTC): the
  pre-registered De Haan alert strategy's paper results
  (gas/docs/alert-strategy.md).

**Delivery.** There is no route from the droplet to an inbox with what
is installed: no mail transfer agent or client (no `sendmail`,
`mail`, `msmtp`), and Grafana Cloud emails only alert notifications to
org members, not documents. So the summary stays on the data volume.
To read the latest:

```
ssh root@<droplet> cat /var/lib/docker/volumes/pmde_data/_data/opens/weekly/latest.md
scp root@<droplet>:/var/lib/docker/volumes/pmde_data/_data/opens/weekly/latest.md .
```

It runs from root's crontab on Mondays at 12:00 UTC, after the daily
backfill and before the 15:00Z opens:

```
0 12 * * 1 cd /opt/pmde && flock -n /run/pmde-weekly.lock docker compose -f deploy/compose.yaml --profile scan run --rm -T --entrypoint /usr/local/bin/pmde-opens scan weekly -config /etc/pmde/opens.yaml -data-dir /data >> /var/log/pmde-weekly.log 2>&1
```

## Running it

```
go build ./cmd/pmde-scan && go build ./cmd/pmde-opens

# record opens (needs the Kalshi key, like pmde; metrics on :9101)
KALSHI_KEY_PATH=/path/to/key.pem KALSHI_KEY_ID=<key id> \
  ./pmde-scan -config opens.yaml -data-dir data

# results and earliest prices, for captured markets and for the
# allowlist's markets settled since a date (public REST; no key)
./pmde-opens backfill -config opens.yaml -data-dir data -since 2026-10-15

# the ranked table, plus data/opens/report.csv (reads fees.yaml for the
# net edge and opens.yaml for the quote rule; -seed fixes the bootstrap)
./pmde-opens report -config opens.yaml -data-dir data -deciles

# the bad-maker evaluation over the trailing 30 days (fees.yaml for the
# net edge); writes data/opens/bad_makers.json
./pmde-opens badmakers -config opens.yaml -data-dir data

# the weekly summary, to data/opens/weekly/ (-out - for stdout)
./pmde-opens weekly -config opens.yaml -data-dir data
```

On the droplet the scanner is a second service in `deploy/compose.yaml`,
behind the `scan` profile so a plain `up` does not start it. It shares
the image, the Kalshi key and the data volume with `pmde`.

```
cd /opt/pmde && git pull       # once the open-scanner branch is on main
# edit opens.yaml (the allowlist) if needed; it is mounted, not baked in

# build the image and start both services. The rebuild restarts pmde
# too: a few seconds' gap in its ticks while its books resync.
GIT_COMMIT=$(git rev-parse HEAD) docker compose -f deploy/compose.yaml --profile scan up -d --build

docker compose -f deploy/compose.yaml --profile scan logs -f scan
curl -s localhost:9101/metrics | grep '^opens_'

# backfill and report, run in a throwaway container on the same volume
docker compose -f deploy/compose.yaml --profile scan run --rm \
  --entrypoint /usr/local/bin/pmde-opens scan backfill -config /etc/pmde/opens.yaml -data-dir /data
docker compose -f deploy/compose.yaml --profile scan run --rm \
  --entrypoint /usr/local/bin/pmde-opens scan report -config /etc/pmde/opens.yaml -data-dir /data -fees /etc/pmde/fees.yaml -deciles
```

The backfill takes the `series` and `backfill_only` lists. It is
incremental, so it runs from root's crontab on the
droplet once a day, at 06:30 UTC, away from the 15:00Z burst of opens,
followed by the bad-maker evaluation, which runs even if the backfill
failed part way (`;`). `flock` keeps a slow run from overlapping the
next one:

```
30 6 * * * cd /opt/pmde && flock -n /run/pmde-backfill.lock sh -c 'C="docker compose -f deploy/compose.yaml --profile scan run --rm -T --entrypoint /usr/local/bin/pmde-opens scan"; $C backfill -config /etc/pmde/opens.yaml -data-dir /data; $C badmakers -config /etc/pmde/opens.yaml -data-dir /data -fees /etc/pmde/fees.yaml' >> /var/log/pmde-backfill.log 2>&1
```

`-T` because cron has no terminal. The first run takes the default 30
days of the allowlist, several thousand markets at about three REST
calls each, so expect it to take a few hours; later runs fetch only
what settled since. It shares the droplet's IP, and so its rate budget,
with the scanner's polls; both back off on 429s.

To stop the scanner alone: `docker compose -f deploy/compose.yaml
--profile scan stop scan`.

Alloy scrapes `127.0.0.1:9101` as `job="pmde-scan"`
(`prometheus.scrape "pmde_scan"` in `deploy/monitoring/config.alloy`,
next to the `:9100` one), so the `opens_*` series reach Grafana. To
change the live copy, which holds the token: back up
`/etc/alloy/config.alloy`, build the new file in /tmp, install it only
if `alloy fmt` passes, keep it root:alloy 640, and `systemctl reload
alloy`. A file that fails to parse is rejected by the reload (Alloy keeps
running the old config), but would stop Alloy at its next restart.

## Triage: choosing what to scan

Triage is a cheap first pass over many series, to pick the allowlist.
It needs no key and no captures, only Kalshi's public REST API.

```
# candidate series from the latest series snapshot, by frequency
# (fetches a snapshot if the data directory has none)
./pmde-opens series -data-dir data -frequency hourly,daily > candidates.txt

# one line per series; the ones that pass go to a ready-to-use config
./pmde-opens triage -data-dir data -series-file candidates.txt \
  -min-quoted-share 0.5 -out opens-triage.yaml
```

`series` prints `ticker<TAB>frequency<TAB>title`, one series a line,
under a `#` comment. `-fetch` takes a fresh snapshot first; it runs the
scanner's own series poll, so on a scanner's data directory it logs new
series just as `pmde-scan` would. `triage` takes `-series A,B`, a
`-series-file` in that format (only the first field of a line is read;
`-` is stdin), or both.

Per series, triage prints:

| Column | Meaning |
|---|---|
| opens/day, events/day | Markets settled in the period, and the events they belong to, per UTC day over the span of their open times. |
| sampled | Markets whose candles were read. |
| quoted 1m | Share of sampled opens with a two-sided quote (within the spread cap; candles have no sizes) at the close of the 1-minute candle ending within 60s of `open_time`: is anyone making the open? |
| quoted | The same within the whole horizon (`-horizon`, default 10m). |
| spread | Median opening spread, bps. |
| fit rmse | Median RMSE of the normal-CDF fit across an event's rungs, and the events fitted. |

How it stays cheap:

- **Counts come from the full listing** of the series' settled
  markets; **candles from a sample** of whole events, evenly spaced over
  the period (`-sample-events`, default 20; `-1` for all). A series
  with thousands of markets costs about what one with dozens does.
- **One request per event.** `GET /markets/candlesticks` returns the
  candles of up to 100 markets over one window, and an event's rungs
  share a window.
- **Rows are kept** in `opens/triage.jsonl`, so a rerun, or a run that
  was stopped, fetches only what is new. They are candle-only by design
  (no trades, no sizes) and separate from `backfill.jsonl`.

Triage reads the quote rule from `-config` (default: none, so the
defaults), and writes it into the config it produces.

`-since` defaults to Kalshi's historical cutoff, which is as far back as
the live endpoints triage uses reach. `-min-quoted-share X` writes the
series with at least that share (0 to 1) quoted in the first minute to
`-out` as a complete scanner config: the allowlist plus every other
setting at its default. Nothing is written if the run was cut short.

Limits to keep in mind: every number is from 1-minute candle closes, so
"quoted in the first minute" is a close, not the first quote; markets
that do not open on a minute boundary have a first candle shorter than
a minute, which pushes that share down; and a series whose listing
passes 200,000 markets is counted on what was listed (marked `+`).

## Config (`opens.yaml`)

| Key | Default | Meaning |
|---|---|---|
| `series` | none | The allowlist of series tickers. |
| `backfill_only` | none | Series backfilled and reported on but not captured (no sizes). |
| `include_new_series` | `true` | Also capture series first seen after the first snapshot. |
| `new_series_days` | 14 | How long a new series stays watched. |
| `max_new_series` | 100 | At most this many new series, ranked (see "Which new series are watched"). |
| `lead` | `5s` | Subscribe this long before `open_time`. |
| `window` | `60s` | Record until this long after `open_time`. |
| `sessions` | none | Series recorded for their whole trading session, open to close, to `sessions/` (see "Session recordings"). Independent of the open capture. |
| `series_windows` | none | `{prefix, window}` entries: series whose ticker starts with `prefix` record for `window` (at least `window`, at most 2h; the longest prefix wins). Only the recording; grouping and the backfill's flow window use `window`. |
| `screen.*` | see "The screening band" | `min_window_notional` 1000, `max_window_notional` 50000 (dollars a day), `min_top_quoter_share` 0.7, `min_spread_bps` 300. |
| `max_concurrent` | 50 | Captures at once. One capture is one connection, covering one event's rungs. |
| `market_poll` | `1m` | Poll interval for the watched series' unopened markets. |
| `series_poll` | `15m` | Poll interval for the series list. |
| `quote.max_spread_bps` | 1000 | Widest spread that is a quote. See "What counts as a quote". |
| `quote.min_size` | 10 | Fewest contracts at a price, each side, that make a quote. |
| `bad_maker.*` | see "The bad-maker alert" | `window_days` 30, `min_quoted_share` 0.7, `min_median_capacity` 200, `min_modal_share` 0.7, `min_events` 30, `wing_interval` 0.9, `notify_every_days` 7 (at least 2). |

Unknown keys are errors. The checked-in allowlist is 105 series. 55 (48
daily temperature ladders, plus KXAAAGASD, KXBIGGESTQUAKE, KXBRENTD,
KXWTI, KXEURUSD, KXUSDJPY and KXTRUTHSOCIALD) were chosen from a triage
of all 481 hourly and daily series on 2026-11-13. The other 50 are the
state gas bucket markets (KXAAAGASCD + state), for the gas paper
trader, which needs their opening books with sizes. They replaced the
KXAAAGASD?? state ladders from event date 2026-11-15; those 50 are in
`backfill_only` for their settled history, with the 7 series that
passed the triage only on 1c/99c stub books, for the flow columns.
`series_windows` records the bucket series for 30m instead of 60s:
their maker quotes 5-20 minutes after the open.
`max_concurrent` is 140 (2026-12-09; 160 before, 100 before that). 50
daily events open at the same instant (15:00Z) and the 51 gas events at
13:00Z, with new-series events on top; the 7-day peak before the change
was 56. The cap is set by the account's connection budget, not the
worst burst: see "Connection budget" below.

### Connection budget

Kalshi limits concurrent websocket connections per account, across all
of its API keys: 200 on the Basic, Advanced and Expert tiers; past it a
handshake gets 429. pmde, the scanner and mm_live share one account.
The budget is `max_concurrent` (140) + session recordings (at most 32)
+ pmde's allowance (4; one per Kalshi market in pairs.yaml, 2 now) + 10
reserved for live trading (mm_live uses 2) = 186. `ParseConfig`
refuses a `max_concurrent` that takes this past 200
(`opens.ConnectionBudget`), so pmde-scan does not start, and it logs
the budget at startup. A test keeps pairs.yaml within pmde's
allowance. On a burst over the cap, whole events are skipped and
counted in `opens_skipped_total`.

## Session recordings

The open capture keeps a minute (or `series_windows`) of each open.
Series under `sessions` are also recorded for their whole trading day,
for strategy research on the full book (ladder-mm, in `mm/`, replays
them). It is separate code (`internal/opens/session.go`) and touches
nothing the open capture, backfill or reports read.

- **From the markets' state.** Every `market_poll`, each session series'
  `open` markets, and its `unopened` ones opening within two polls, are
  listed; any not already being recorded are subscribed, grouped by
  event on one connection. A restart mid-day resumes from a fresh
  snapshot; rungs Kalshi adds during the day get a connection of their
  own when they are listed.
- **Until the close.** A recording runs to the latest `close_time` of
  its markets plus 30s (at most 24h; a market still open then is picked
  up again by the next poll), or until Kalshi closes it, whichever is
  first. A recording none of whose markets is listed open or unopened
  any more has its markets fetched by ticker; if Kalshi returns every
  one closed (closed, determined, finalized, ...), the recording ends at
  that poll and frees its connection. The gas state events list a
  close_time a week out and finalize within hours; before 12-11 they
  held their connections to the 24h cap.
- **Same records, one file per event**: `sessions/<series>/<event>.jsonl`,
  the `events/` record shape. Holes are marked the same way, with a
  `stale` record per market and a fresh snapshot after the reconnect.
  `sessions.jsonl` gets one line per market when a recording ends;
  `complete` is true only if it was subscribed before the open and
  never resynced, so a long day with a reconnect is `false`: read the
  `stale` records for where the holes are.
- **Connections.** Not counted in `max_concurrent`; at most 32 at once,
  counted in the connection budget.
- **Compressed** to `.jsonl.gz` by pmde once a file has gone 48 hours
  unmodified (docs/reference.md, "Disk"). `mm_replay` reads one piped:
  `zcat x.jsonl.gz | mm_replay --session - ...`.

## Files, under `<data-dir>/opens`

| File | Written by | Contents |
|---|---|---|
| `series/<YYYY-MM-DD>.jsonl` | scan, `series` | Kalshi's whole series list, once per UTC day (about 16,000 series, 4MB), with each series' frequency, `fee_type` and `fee_multiplier`. |
| `new_series.jsonl` | scan | One line per series that was in no earlier snapshot. |
| `new_series_weather_class.jsonl` | scan | Series the weather-class alert fired for, with what it fired on. |
| `late_checks.json` | scan | Pending late-quote checks (series, event, open, next check), rewritten atomically on each change. |
| `new_series_quotes.jsonl` | scan | A new series' first qualifying quote, one line per series (with its event since 2026-12-09; `late` and `source` when a REST check after the window found it). |
| `new_series_profiles.jsonl` | scan | New-series profiles: events a day and week, strikes per event, settlement sources and rules. Last line per series is current. |
| `new_series_openings.jsonl` | scan | The opening in which a new series was first quoted: each rung's first quote and the mechanical verdict. |
| `new_series_followups.jsonl` | scan | +5m, +1h and +24h books of a new series' first-quoted event. |
| `digest/<day>.md` | scan | The daily new-series digest. |
| `events.jsonl` | scan | The events of scheduled markets: title, `mutually_exclusive`. |
| `events/<series>/<YYYY-MM-DD>.jsonl` | scan | Captured book events; the day is the market's open day (UTC). |
| `captures.jsonl` | scan | One line per captured market: counts, resyncs, `rungs` sharing its connection, `complete`. |
| `sessions/<series>/<event>.jsonl` | scan | Session recordings: every book event of a `sessions` series' markets, open to close, one file per event, same record shape as `events/`. |
| `sessions.jsonl` | scan | One line per market per session recording, as in `captures.jsonl`. |
| `backfill.jsonl` | backfill | One row per market. Rewritten atomically each run. |
| `triage.jsonl` | triage | Candle-only rows for the events triage sampled. |
| `report.csv` | report | The ranked table. |
| `skips.jsonl` | scan | One line per skipped event (or, for `vanished`, per series and poll): markets and reason. |
| `weekly/<YYYY-MM-DD>.md`, `weekly/latest.md` | weekly | The weekly summary. |
| `bad_makers.json` | badmakers | The latest bad-maker evaluation of every series. Rewritten atomically each run. |
| `bad_maker_flags.jsonl` | badmakers | One line per candidate notification. |

A book event record (an illustrative delta; the field names are the
real ones):

```json
{"market":"KXWTI-26NOV1614-T86.99","series":"KXWTI","event":"KXWTI-26NOV1614",
 "rung":"Above $86.99","strike_type":"greater","floor":"86.99","open_ms":1794529800000,
 "type":"delta","seq":2,"ts_ms":1794529800120,"recv_ms":1794529800151,
 "side":"no","price":5600,"delta":25000,"ask":4400,"ask_sz":25000}
```

`type` is `snapshot`, `delta` or `stale`. `seq` is the subscription's,
shared by the rungs of the event, so one market's records skip numbers.
`ts_ms` is Kalshi's timestamp
(snapshots have none), `recv_ms` this host's receive time. `price` is
in bps on the side named; `delta` and sizes are hundredths of a
contract. `bid`/`ask` are the best yes bid and ask after the event, each
present only if that side has size. A `stale` field marks a record after
which the book is untrusted, until the next snapshot.

A backfill row has the market's identity and strike, `open_ms`,
`source` (`capture` or `candles`), `quote_ms`, `bid`, `ask`, `mid` (bps),
`bid_sz`, `ask_sz` (the opening quote under the quote rule),
`rule_spread_bps` and `rule_min_size` (that rule), the flow
(`flow_window_ms`, `window_traded`, `open_traded`, `open_pulled`), the
first trade (`trade_ms`, `trade_price`,
`trade_count`, `taker_yes`), `mid_before`, `mid_after`, `result`,
`settle_bps` and `settled_ms`. A row with a `result` is final; a row
built before its market's capture existed is rebuilt once.

## Metrics (`pmde-scan`, `:9101`)

| Metric | Meaning |
|---|---|
| `opens_skipped_total{reason}` | Market opens scheduled but not captured: `concurrency` (cap reached), `late` (already open when due), `vanished` (left the unopened list before `open_time`). Counts markets; an event skipped whole adds one per rung. |
| `opens_captures_total`, `opens_captures_active` | Captures (connections) started; running now. |
| `opens_captured_markets_total` | Market opens covered by those captures. |
| `opens_events_total` | Book events recorded. |
| `opens_capture_resyncs_total{reason}` | A captured market lost its book mid-window. One break counts once per rung on the connection. |
| `opens_scheduled_markets`, `opens_watched_series` | Discovery state. |
| `opens_new_series_total` | Series detected as new. |
| `opens_rest_responses_total{code}` | REST responses, retries included; watch `429`. |
| `opens_poll_errors_total{kind}` | Polls that failed after retries. |
| `opens_writer_blocked_seconds_total` | Book goroutines blocked on the recorder's queue. |
| `opens_new_series_quoted{series,title,market,bid,ask,bid_size,ask_size,spread_bps}` | A new series' first qualifying quote, for series listing 10+ events a day; the value is its Unix time. See "The new-series alert". |
| `opens_new_series_digest{rank,series,title,events_per_day,spread_1h,mechanical,public_source,first_quote}` | The day's digest, for 3 hours after it is written; the value is its Unix time. |
| `opens_weather_class{series,title,events_per_day,strikes,spread_15m,first_quote,mechanical,source,url}` | A series the weather-class alert fired for, for a day after; the value is when it fired. |
| `opens_bad_maker_alert_until_timestamp_seconds{series,title,thresholds}`, `opens_bad_maker_stat{series,title,thresholds,stat}` | Bad-maker candidates from the last `badmakers` run, and their numbers. See "The bad-maker alert". |

Apart from `opens_new_series_quoted` and the bad-maker pair, they
carry no market or series label: the scanner touches thousands of short-lived markets, and
per-market series would grow without bound. Those have a series per new
series quoted (for 14 days) and per candidate.

## The report's columns

- **opens, /day**: markets with a row, per UTC day over the span seen.
- **quoted**: opens with an opening quote under the quote rule.
- **t→quote**: median time from `open_time` to the opening quote. Exact from captures; from candlesticks it is an upper bound to
  the minute and is printed with `≤`.
- **bid sz / ask sz, share**: the modal opening size per side, and the
  share of captured opens with exactly that size.
- **spread**: median opening spread, bps.
- **fit rmse**: per event with at least 3 quoted rungs, a normal CDF is
  least-squares fitted to the opening mids across strikes; the column is
  the median RMSE in bps and the number of events. Low means the ladder
  came off a normal model.
- **impact**: median mid change after the first trade, in the taker's
  direction, in bps per contract traded.
- **settled, events**: opens with a yes/no result and an opening quote,
  and the events they belong to. One outcome decides every rung of an
  event, so the event count is the sample size, not the row count.
- **brier**: opening mid against the yes/no result.
- **miscal [90%]**: the decile-weighted mean of |mean mid − realized
  frequency|, in bps, with a 90% interval. `-deciles` prints the table
  behind it.
- **null, excess**: see the next section.
- **fee**: the taker fee per contract, in bps, at the median opening
  mid. See "Net of cost" below.
- **net edge** = excess − half the median opening spread − fee, floored
  at zero, in bps.
- **score** = net edge (as a fraction of $1) × modal opening size
  (contracts, mean of the two sides) × opens per day. Roughly dollars a
  day after costs. It is blank until a series has settled opens,
  captured sizes and a known fee; such series rank below scored ones,
  by capacity (`cap/day`), then net edge × opens/day, then excess ×
  opens/day.
- **gross** = miscal × modal opening size × opens per day: the score as
  it was first defined, with nothing taken off for the noise floor, the
  spread or fees. Kept for comparison; it overstates.
- **cap/day (ntm/wing)**: capacity. Per UTC day, the contracts resting
  at the opening quote's bid and ask (both sides), summed across every
  rung that opened that day, on quotes that meet the quote rule. Near
  the money (ntm) is an opening mid from 10c to 90c, the wings the
  rest. Each figure is the median over the days with a captured open,
  taken separately, so ntm and wing need not add up to the total. A
  captured open with no qualifying quote adds nothing to its day.
  Captures only: blank without any. CSV: `cap_days`, `cap_contracts`,
  `cap_ntm_contracts`, `cap_wing_contracts`.
- **$risk/day (ntm/wing)**: the same in dollars at risk, the maker's
  collateral on those quotes: bid × size on the bid, (1 − ask) × size on
  the ask. It is also the most a taker of the whole quote could win.
  CSV: `risk_dollars`, `risk_ntm_dollars`, `risk_wing_dollars`.
- **traded/day**: contracts traded in the capture window, from
  `open_time` to `window` after it, per UTC day over the span seen. From
  Kalshi's trades, so it is there for every backfilled open, captured or
  not, stub books included.
- **opens traded**: opens with at least one trade in the window, of the
  opens whose trades were read.
- **quote traded/pulled**: of the opening quotes' size (bid plus ask),
  the share traded against and the share pulled by the end of the
  window; the rest was still resting. Captured opens only, followed
  through the window: the two opening price levels are tracked delta by
  delta, each taken down opening size first (Kalshi fills a level in
  time priority) and capped at its opening size, so size added later is
  not counted. What left a level is "traded" up to the contracts that
  printed at its price with the taker on the other side (a taker selling
  yes at the bid, buying yes at the ask) between the quote and the end
  of the window, and "pulled" for the rest. An open whose capture lost
  its book in the window is left out. The count of opens is in brackets.
- **window $/day**: notional traded in the capture window: each trade's
  contracts times the price its taker paid (the yes price for a yes
  buyer, the no price for a no buyer), per UTC day. The window is the
  series' own (`series_windows`), so 30 minutes for the gas buckets.
  This is the flow a taker at the open competes for. CSV:
  `window_notional_per_day`, `window_days`.
- **life $/day (contracts)**: the same over every trade from
  `open_time` to the market's close: the market's real size. `≥` when
  some markets' trades hit the endpoint's page limit (200 pages of
  1,000), so the figure is a lower bound. CSV: `life_notional_per_day`,
  `life_traded_per_day`, `life_days`, `life_truncated`.
  Both are averaged over the UTC days whose opens have the figure, not
  the whole span: rows built before 2026-11-14 have neither until the
  backfill's volume pass (`-volume-max` rows a run, newest first) fills
  them in.
- **quoters, top quoter**: see "Quoters" below. CSV: `quoters`,
  `quoter_markets`, `quoter_placements`, `one_off_share`,
  `top_quoter_share`, `top_quoter_bid_size`, `top_quoter_ask_size`,
  `top_quoter_spread_bps`.

## Quoters

Kalshi's book feed carries no account IDs, so who quotes can only be
inferred. `LoadQuoters` reads the captured book events (every capture
on file, or the evaluation's window) and:

1. Finds **two-sided placements**: a size added at a yes price and a
   size added at a no price on the same market within 250ms, bid below
   ask. In the captures of 2026-11-13/14 most such pairs were under 50ms
   apart; past 250ms they thin out. Only placements meeting the quote
   rule count (spread at most `quote.max_spread_bps`, both sides at
   least `quote.min_size`). A record with a hole ends the market.
2. Groups them by **(bid size, ask size, width)**. A group seen on at
   least two markets or two UTC days is one **quoter**; the rest are
   **one-offs**, unattributed, reported as a share of placed size.
3. Ranks quoters by placed size (bid plus ask, summed over placements).
   The largest one's share of all placed size, one-offs included, is
   the **top quoter** share.

**How reliable this is.** It is a heuristic, and its errors go both
ways:

- One quoter can show up as several. A maker who sizes or widens by
  rung (wider in the wings), or re-sizes between days, splits into one
  group per combination. So the count is an upper bound for scripted
  makers who vary their quote, and the top share understates them.
- Several quoters can show up as one. Round sizes and widths (10 x 10 at
  4c, 100 x 100 at 2c) are common choices; two makers who both use one
  are merged. So the top share can overstate one maker's grip.
- One-sided quoting is invisible: a maker who adds the bid and the ask
  more than 250ms apart, or only ever quotes one side, is not counted.
- It sees only what was captured: the first `window` after each open
  (30m for the gas buckets, 60s for the rest), for series on the
  allowlist, since the captures began (2026-11-13). Later requotes, and
  the hours after, are not in it. Two or three days of captures is a
  small sample.
- Placement timing (median delay after open) is reported per quoter but
  not used to split groups: one maker walking events one by one would
  otherwise be split by its own walk.

Read the count as "how many distinct scripted quotes", not "how many
firms".

## The screening band

`pmde-opens report` and `pmde-opens triage` flag a series as a
**candidate** when all three hold:

| condition | default (`opens.yaml` `screen:`) | why |
|---|---|---|
| window notional per day within `[min_window_notional, max_window_notional]` | $1,000 to $50,000 | enough flow at the open to matter, not so much it is crowded |
| largest quoter's share of quoted size >= `min_top_quoter_share` | 70% | one maker to compete with |
| median opening spread >= `min_spread_bps` | 300 bps | room inside the spread |

A condition that cannot be judged (no notional yet, a series never
captured, no quotes) makes the series unknown, never a candidate: the
`screen` column shows what failed (`$`, `q`, `sp`) and what is unknown
(`?: quoters`). The report prints the candidates under its table.

In triage the window notional is exact where the backfill has rows for
the series, and otherwise an estimate from the sampled 1-minute candles
(volume times the mean traded yes price, whole minutes, marked `≈`);
quoters come from the captures on file. So in triage only series the
scanner has captured can be candidates.

This is a screen for where to look, not evidence that a quote is wrong;
that is the bad-maker alert's job, with its own criteria.

## Quote staleness: not built

The idea was to measure how often the top of book fails to move within
5 minutes of a public input changing. It needs an intraday input that
PMDE already reads for the series in question. PMDE reads Kalshi and
Polymarket books for its pairs (`pairs.yaml`: KXFEDDECISION only), and
nothing else; none of the 105 scanner series is paired. The gas
ladders' input (AAA) changes once a day, at about 03:20 ET, outside every
capture window; the weather (NWS), oil (futures), FX and earthquake
series' inputs are not read by PMDE at all. So no series is covered and
nothing was built. It would take a new input feed per series, which is
a new dependency or data source, out of scope here.

### The noise floor under miscal

`miscal` is a mean of absolute gaps, so it is positive even when the
quotes are exactly right, and larger the fewer events there are: twelve
perfectly calibrated events show a miscal of well over 1000 bps. Three
numbers put it in context. All of them treat the event as the unit.

- **null**: the miscal to expect if the opening mids were perfectly
  calibrated. The mids are kept and the outcomes are simulated from
  them, one uniform draw per event deciding all its rungs: "greater"
  rungs resolve as a nested set (if "above 60" is yes, so is "above
  55"), "less" rungs nested the other way, and buckets one at a time.
  Each rung still resolves yes with exactly the probability its mid
  states. Rungs with no usable strike are treated as mutually exclusive
  alternatives.
- **excess** = miscal − null, floored at zero: the part the noise floor
  does not explain. This is the number to rank on.
- **the 90% interval** comes from resampling whole events with
  replacement. It is the basic bootstrap interval, `[2m − q95, 2m − q05]`
  floored at zero, not the percentile interval: resampling adds noise,
  which adds to a mean of absolute values, so the resamples sit above
  the estimate by about as much as the estimate sits above the truth.
  Reflecting takes that bias out, and it is why the interval can lie
  below the point estimate. With a handful of events it is unreliable;
  read the null and the event count there.

Both use a seeded generator (`-seed`, default 1; `-resamples`, default
2000), keyed on the series name as well, so the same rows give the same
report and one series' numbers do not depend on which others are in it.

**Candle-sourced calibration is a lower bound.** An opening quote read
from a candle close is up to a minute after the first quote, and a
wrong quote may already have been traded back toward fair by then. Where
any of a series' settled opens are candle-sourced, its miscal and excess
are printed with `≥`, the decile table says how many, and the CSV has
`cal_from_candles` and `miscal_is_lower_bound`.

### Net of cost

A taker who wants the miscalibration has to cross half the spread and
pay the fee, so both come off the excess before it counts as edge.

The fee is a function of price, and nothing about the schedule is
written into the scanner's code:

- the **rate** is `kalshi.taker_rate_ppm` in `fees.yaml`, the file
  `pmde-analyze` already uses, with its sources and the date it was
  checked (`-fees`, default `fees.yaml`; `-fees ""` reports without net
  figures);
- each series' **`fee_type` and `fee_multiplier`** come from Kalshi's
  series list, as saved in the latest series snapshot. The effective
  rate is rate × `fee_multiplier`;
- the **formula and rounding** are `analysis.KalshiFee`:
  `roundup(rate × C × P × (1−P))` to the next cent, per order.

The fee is priced for one order of the modal opening size at the median
opening mid (100 contracts where the series has no captured sizes), and
divided by the size. The size matters because of the round-up: at 50¢
the fee is 1.75¢ a contract on 100 contracts and 2¢ on one.

What the fee does and does not cover:

- `quadratic`, `quadratic_with_maker_fees` and
  `quadratic_with_combo_maker_fees` share the taker fee; they differ in
  what makers pay. `flat` series are priced from a different table of
  the fee schedule that this code does not have, so they get no fee and
  no net edge (none of the 16,341 series was `flat` on 2026-11-13).
- Checked on 2026-11-13: Kalshi's API docs for the meaning of
  `fee_type` and `fee_multiplier` and for fee rounding, and the live
  series list (16,145 series `quadratic` × 1; 18 at × 0.5; 14 at × 0;
  163 with maker fees).
- **Not re-checked on 2026-11-13: the 0.07 rate itself.** It is stated
  only in the fee schedule PDF, which returned HTTP 429 to every fetch
  that day. `fees.yaml` has it as read from that PDF on 2026-10-22. If
  the schedule has changed since, change `fees.yaml`.
- Kalshi's rounding page describes rounding each fill up to $0.000001
  and then aligning balances ($0.01 for most members), with a per-order
  accumulator. Rounding the order's fee up to the next cent is the same
  or slightly more: the conservative reading, as in `pmde-analyze`.
- Not applied: event-level fee overrides (`fee_type_override` on the
  event), fee waivers (`fee_waiver_expiration_time` on the market), and
  scheduled fee changes (`GET /series/fee_changes`). The fee is today's
  series-level fee, applied to all of the series' history.
- A snapshot written before the fee fields were kept has none; the
  series then have no fee until the next daily snapshot, or
  `pmde-opens series -fetch`.

## What the Kalshi API allowed, and the fallbacks

Checked against docs.kalshi.com and the live API on 2026-11-12.

**No historical order book.** Kalshi serves no past book snapshots or
deltas. So:

- Opening **size** exists only for opens the scanner captured itself.
  Backfilled history has `bid_sz`/`ask_sz` empty, and a series' score
  stays blank until captures accumulate.
- For markets without a capture, the opening quote is the **close of the
  first 1-minute candlestick that closes two-sided** (bid > 0, ask <
  $1). That is up to a minute after the true first quote, and it is the
  quote at the end of that minute, not the first one posted.
- Price impact without a capture uses the candle closes before and
  containing the first trade, which also includes every other quote
  change in that minute.

**Trades are returned newest first**, with no sort parameter and no
documented order. The backfill reads the window from `open_time` to
`open_time + horizon` (default 1h) and sorts it. A market whose first
trade comes later than the horizon has no first trade in its row.

**Historical cutoff.** Markets settled before `GET /historical/cutoff`'s
`market_settled_ts` (2026-09-13 when checked) are only in
`/historical/markets`, with candlesticks and trades under `/historical`
too. The historical candlesticks name their fields `open`/`close`, the
live ones `open_dollars`/`close_dollars`; both are decoded.
`/historical/markets` has no time filter, so reaching back past the
cutoff pages through a series' whole archive.

**Rate limits.** The documented budget is 200 read tokens/s at 10 per
request on the lowest tier, with no `Retry-After` on 429s. In practice
unauthenticated calls draw on a smaller, undocumented per-IP budget: 4
requests/s drew occasional 429s from `/markets/trades`. The REST client
defaults to 2 requests/s, at most 2 in flight, retries 429/5xx/transport
errors with jittered exponential backoff (5 retries), and a 429 holds
every caller back. The REST calls are not signed; nothing here needs
auth.

**Subscribing before the open works.** A subscription to an
`initialized` market is accepted and answered with an empty snapshot;
the first deltas are the opening orders. This is not documented; it was
observed (`testdata/kalshi_open_capture.jsonl` is that session).

**One subscription covers an event.** A subscribe with `market_tickers`
puts every market on one subscription with one `seq` across them. The
docs say only that seq "counts messages on one subscription"; the
snapshots-then-interleaved-deltas order was observed on a live
two-market subscription and then on live captures of 188 and 300
markets. Two limits are documented without numbers: a per-subscription
market limit (error 26) and a command rate limit (error 27). 300
markets on one subscription was accepted; where the limit is above
that is not known. A ladder wider than it would fail to subscribe; the
capture logs the venue's error, retries, and ends incomplete. The
connection limit is 200 per account on the lower tiers, shared with
`pmde` and mm_live (see "Connection budget").

**The market object has no series ticker.** Discovery asks for each
watched series' unopened markets by `series_ticker`, so the series is
known from the query. It never scans all unopened markets (over 12,000
when checked).

## Assumptions

- A new series is one whose ticker was in no earlier snapshot. The very
  first snapshot is the baseline and flags nothing. Between daily full
  fetches, new series are found with `min_updated_ts`, assuming a new
  series' `last_updated_ts` is its creation time; if not, it is found
  at the next day's full fetch.
- "Opening quote" means the first moment the book meets the quote rule.
  A maker who posts in several steps is read at the first step that
  meets it, so the size may be partial.
- A capture that lost its book before its first two-sided quote is not
  used for the opening quote (candles are); one that lost it later
  still is.
- All fills printed at the first trade's timestamp with the same taker
  side are treated as one order; its size is their sum.
- The impact's "after" is the book 5s after the trade, from a capture.
- The mid is `(bid + ask) / 2` in integer bps; on sub-cent ticks half a
  basis point rounds down.
- The normal fit treats each rung's opening mid as the probability of
  its strike interval. For whole-number underlyings (degrees, goals)
  the real boundaries are half a unit off the strikes; the API does not
  say which underlyings those are, so the fit runs both ways and keeps
  the better. Rungs with `functional`, `custom` or `structured` strikes
  are left out, and events need 3 fitted rungs.
- Calibration uses yes/no results only (not scalar or void). The
  decile table and miscal count rungs; the interval, the null and the
  excess treat the event as the unit, since one outcome decides all of
  an event's rungs. In the null, rungs with no usable strike are
  assumed to be mutually exclusive alternatives.
- The net edge prices one taker order of the modal size at the median
  opening mid, crossing half the median spread. It is a series-level
  summary, not a simulation of trading each open.
- Multivariate (combo) markets are excluded everywhere.

## Not built

- No splitting of an event across connections if it is wider than
  Kalshi's undocumented per-subscription market limit.
- No trade channel capture: first trades come from REST afterwards.
- No persistence of the schedule: it is rebuilt from a poll at startup,
  so an open within the first poll after a restart can be missed.
- No dashboard panels for the `opens_*` metrics, and no alerts on them
  apart from the new-series and bad-maker ones (they are scraped).
- No quote-staleness measure: PMDE reads no intraday input for any
  scanner series (see "Quote staleness").
- The series list snapshot is not pruned.

## Live runs (2026-11-13 UTC)

**Per-market capture (before events shared a connection).** A short run
of `pmde-scan` on KXWTI: 30 rungs of one event opened at 00:30:00Z. With
`max_concurrent: 20`, 20 were captured (subscribed about 4.8s before
the open, each with its empty snapshot) and 10 were counted as skipped:
the partial ladder that event capture now rules out. No order was
posted on any of the 20 in the first 60s.

**Event capture.** A run on ten crypto and commodity series with
`max_concurrent: 4`, through the 04:00:00Z opens. Nine events came due
at once. Four were captured, one connection each: KXETH (300 rungs),
KXBTC (188), KXBTCD (188) and KXBTC15M (1). Five were skipped whole,
304 rungs in all, among them the 300-rung KXETHD ladder. Every captured
rung was complete: synced before the open, no resyncs, no dropped
messages. The KXETH record holds seq 1 to 2203 without a gap across its
300 markets. The single KXBTC15M market produced 72,000 book events in
its minute (22MB of JSONL), so a busy market costs far more disk than a
wide quiet ladder.

One thing that run showed about discovery: these series list thousands
of unopened markets ahead of time (KXETH 7,200), so each market poll is
several pages per series and ten such series keep the REST client at
its 2 requests/s. Lengthen `market_poll` if the allowlist is full of
them.

**Backfill and report.** `pmde-opens backfill -since 2026-11-06` on
KXHIGHNY, KXHIGHCHI and KXWTI built 244 rows in a little over two
minutes (237 quotes from candlesticks, 7 markets with no two-sided
quote in the first hour). With a week of data and no captured sizes the
table is not yet evidence of anything; it shows the pipeline produces
every column.

The same rows through the report with the noise floor show why it was
needed. Raw miscal was 1212 bps (KXHIGHNY, 7 events), 1239 (KXWTI, 5
events) and 736 (KXHIGHCHI, 7 events). The null for those samples is
1080, 1466 and 931, so the excess is 132, 0 and 0 bps, and after half
the spread and the fee the net edge is 0 for all three. A week of
candle-sourced opens says nothing about these series either way.

**Triage.** `pmde-opens series -frequency hourly,daily` listed 481
series (80 hourly, 401 daily). `pmde-opens triage` on five of them back
to the cutoff took 15 seconds: KXHIGHCHI 97% quoted in the first
minute, KXHIGHNY 92%, KXWTI 60% (99% within ten minutes); two had no
markets settled since the cutoff. `-min-quoted-share 0.5` wrote the
three as a config that `pmde-scan` parses.
