# alert-live (registered 2026-12-12)

The pre-registered alert strategy (gas/docs/alert-strategy.md, gas
2109ea8) with real orders. Changed from it, so registered on its own, as
that document requires; the paper strategy keeps running unchanged.

- **Signal, day, contract, one trade per state and day, hold to
  settlement:** as the paper rule.
- **Size:** 10 contracts an alert (paper: 100).
- **Orders:** buy YES, immediate-or-cancel, limit 80c, from T =
  max(received, open) + 2 s for 60 minutes or to the close: an order is
  sent when the best YES ask is at or under 80c, for what is left of the
  10, one at a time, and again only after the book changes.
- **Risk:** every order passes core/risk (`alert` profile: 10 an order,
  10 a market, 30 across alerts until the user has deposited, user 2026-12-12). The daily loss cap is $25: P&L after
  fees, marked to the YES bid, on the New York day's alerts; past it, no
  more orders that day.
- **Fees:** each fill's fee is logged (`fill`, `fee_e4`); live, as
  Kalshi charges it; dry run, Kalshi's taker fee.
- **Default:** `--dry-run`. Only the user turns on `--live`.

Results are reported apart from the paper rule, led by markouts (gas
weekly report, "Headline: markouts").
