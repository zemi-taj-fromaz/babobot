# Polymarket plan: handoff for the next session

Written 11 Dec 2026 at the end of a planning conversation. It records what was
decided and what to build next, in order. Read `TODO.md` and
`docs/infrastructure.html` first for the current state of the code.

## What was decided

- **Goal:** trade Polymarket's short crypto "Up/Down" windows (15 minutes,
  ETH/SOL/XRP before BTC), later metals. Hyperliquid BTC stays as the test
  bench for the engine.
- **Style:** quote wide (several cents, not 1 cent), hold a small capped
  position, skew quotes against inventory, pull quotes when the lead venue
  moves. No hedging at first; a perp hedge only if variance stops sizing up.
- **Directional variant:** same fair value, but take (or quote one side) when
  the market is off by more than spread plus fee. Decide between quoting and
  taking only after step 5.
- **Fair value:** an "Up" contract is a cash-or-nothing digital option:
  `P(Up) = N( ln(S/K) / (sigma * sqrt(T)) )`, with S the reference price, K the
  price to beat, T the time left, sigma the volatility over T. The edge is in
  the inputs: predicting S from the lead venue, estimating sigma (time of day,
  bursts), fat tails, and the settlement rules.
- **No ML yet.** Order: formula, then linear regression for the lead, then a
  fixed pull rule, then trees once there are thousands of labelled fills.
- **Sports:** skipped for now. If ever, pre-game only, judged by closing line.

## Limits (do not cross)

- Paper mode only. No account, signing or real orders in this plan (step 5 of
  the guide stays skipped).
- No working around geoblocks, rate limits or bot protection. One connection
  set, the venue's documented API, its documented limits.
- Public information only; no promoting positions.

## Not verified yet: check before relying on it

- [ ] Polymarket allows trading from Croatia. Third-party lists say it is not
      restricted; Polymarket's own geoblock check must confirm it from the
      machine that will run the bot.
- [ ] The settlement source of each window type (believed: a Chainlink data
      stream for crypto and metals windows) and the exact rule ("at or above
      the price to beat"). Read the market rules.
- [ ] Current taker fees and maker rebates on these markets. A fee change on
      21 Nov 2026 reportedly cut taker fees by about 70 %.
- [ ] How to get the reference price in real time: Chainlink Data Streams
      access, or Polymarket's own real-time crypto price feed.
- [ ] Whether Hyperliquid lists gold and silver perps usable as a metals
      reference.

## Steps, in order

Each step is done when its check passes. Do not start a step before the one
above it is done, except 1 and 3, which are independent.

### 1. Binance as a second venue

- [ ] Add a Binance feed (USD-M futures `bookTicker` for BTC, ETH, SOL, XRP):
      a second `Feed` and a parser producing the same events as `HlParser`.
- [ ] Records carry the venue, so replay stays byte-for-byte identical
      (`scripts/check_replay.sh` with both venues).

Done when: one recording holds Hyperliquid and Binance data for an hour and
replays identically.

### 2. Lead-lag measurement (offline)

- [ ] A small tool over a recording: for each Binance mid change, what does
      the Hyperliquid mid do over the next 50 ms, 200 ms, 1 s?
- [ ] Report the lag at which the correlation peaks, and the regression
      coefficient of Hyperliquid's next return on Binance's last return.

Done when: there is a number for "who leads, by how long", from at least a few
hours of data. This is also the first test of the linear-regression fair value
listed in `TODO.md` (strategy section).

### 3. Polymarket recorder

- [ ] Market discovery: each window is a new market with new token ids. Look
      up the live and the next window over the REST API on a helper thread
      (like `Resolver`), never on the networking thread.
- [ ] Subscribe to the order-book WebSocket for the live windows; parse into
      book snapshot, book delta and trade events. Prices use a 0.01 tick
      (`price_rules()` already falls back to that).
- [ ] Record the reference price stream alongside (see "not verified").
- [ ] Record the window's price to beat and its final resolution.
- [ ] Handle the roll: subscribe to the next window before the current one
      ends; mark a window's book invalid after it closes.

Done when: two weeks of ETH, SOL, XRP and BTC windows are recorded without
gaps, with the reference price, and replay reproduces the books.

### 4. Market analysis (offline, on the recordings)

Per market and per hour of day:

- [ ] Taker volume and the distribution of trade sizes.
- [ ] Quoted spread over the life of a window.
- [ ] Markouts: mid 1 s, 10 s and 60 s after each trade, signed by the taker's
      side. Takers who are wrong on average after 60 s are the flow to quote.
- [ ] Spread that a resting quote would have captured, minus the markout.

Done when: there is a table of market-hours ranked by expected edge per
contract, and a short list of the ones worth quoting.

### 5. Fair value model

- [ ] The digital-option price above, with sigma from recent realized
      volatility of the reference, scaled by time of day.
- [ ] Compare model price with Polymarket's mid across recorded windows: mean
      error, error by time left, error by distance to the strike.
- [ ] Add the Binance lead from step 2 to S and check whether the error and
      the markouts improve.

Done when: the model tracks the mid closely away from expiry, and the report
shows where it disagrees and who was right at resolution.

### 6. Honest paper fills

- [ ] Queue position: a paper order joins the back of its level and fills only
      after the size ahead of it has traded (`TODO.md`, strategy section).
- [ ] Fees and rebates as they are on the venue.
- [ ] Settlement: the position left at the end of a window pays 1 or 0.
- [ ] Report per window: PnL, t-stat, number of fills, markouts of our fills.

Done when: paper results for a naive strategy are clearly worse than with
today's optimistic fills, and the report runs on any recording.

### 7. Strategy for the windows

- [ ] Quotes around the model's fair value, width as a parameter (start at 4
      cents each side), position cap, inventory skew.
- [ ] Pull rule: cancel when the lead venue moves more than X bp within Y ms.
      Test settings in replay, same recording with and without the rule.
- [ ] No quoting in the last N minutes of a window or within a set distance of
      the strike (high gamma).
- [ ] Directional variant: act only when model and market differ by more than
      spread plus fee.
- [ ] A change counts only if it beats the current version on the same
      recordings by more than the replay's own noise.

Done when: positive and stable per-window results in paper mode across at
least two weeks of recordings, with the step 6 fill model.

### Later

- Metals windows, with a gold reference price and a volatility model that
  knows the sessions (London open, COMEX open, US data releases).
- Pre-game sports against sharp bookmaker lines, judged by closing line.
- Tree models for the pull decision, once there are enough labelled fills.

## Notes for whoever picks this up

- The code builds on macOS (kqueue) and Linux (epoll, untested). It does not
  build on Windows.
- Lead-lag background: Albers, Cucuringu, Howison, Shestopaloff,
  "Fragmentation, Price Formation, and Cross-Impact in Bitcoin Markets"
  (2021). Read the feature construction and the maker strategy sections.
- `docs/infrastructure.html` was updated on 11 Dec 2026 (pre-toucher thread)
  and matches the published artifact.
