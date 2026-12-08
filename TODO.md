# TODO

Things deliberately left for later, so they don't get lost. Step numbers
refer to the "How to HFT" guide.

## Market data

- [ ] **Subscribe to `bbo`** (Hyperliquid best bid/offer). Docs: "sent only if
      the bbo changes on a block". `l2` comes about every 0.5 s; `bbo` may show
      top-of-book changes sooner. Measure which arrives first (step 13).
- [ ] **Trades snapshot on subscribe**: the first `trades` message holds ~30
      past trades (some a minute old). Don't treat them as new trades once
      trades drive decisions. Check for an `isSnapshot` flag.
- [ ] **Redundant connections** (step 13): books are tracked per (venue, coin),
      so two connections to one venue would write into the same book. Track
      books per connection, or merge (first copy wins, drop duplicates).
- [ ] **l2 desync recovery**: a bad diff marks the book `book_invalid`, but
      nothing requests a fresh snapshot yet. Resubscribe (or reconnect) once
      the state machine can act (step 4).
- [ ] Confirm the reverse-engineered `l2` diff format over a long (24h) run,
      comparing against `l2Book` snapshots now and then.

## Networking

- [ ] DNS lookup blocks the loop on (re)connect (step 7).
- [ ] Only the first DNS address is tried; fall back to the others.
- [ ] Replace `poll()` with a kqueue/epoll reactor, 1-second timer event (step 7).
- [ ] Kernel timestamps on received data (step 8).

## Log

- [ ] Wrap the file in a queue interface; later a Chronicle-style
      memory-mapped queue (step 9).
- [ ] zstd-compress finished logs for archiving (24h captures, step 13).
