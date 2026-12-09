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

- [x] DNS lookup blocks the loop on (re)connect: now on a resolver thread (step 7).
- [x] Only the first DNS address is tried: now all, then the last good ones as fallback.
- [x] Replace `poll()` with a kqueue/epoll reactor, 1-second timer event (step 7).
- [x] Network-loop timers on the wall clock: now kernel timers / monotonic clock.
- [ ] **Test the epoll backend on Linux** (`reactor_epoll.cpp`): written but
      not yet compiled or run. Start Docker Desktop, or use the Tokyo server.
- [x] Kernel timestamps on received data (step 8): `kt` in log format v2,
      `babodump -s` summarizes `t - kt`. Linux only: macOS gives no receive
      timestamps for TCP.
- [ ] **Test kernel timestamps on Linux** (Docker or the server) and look at
      the first real `t - kt` numbers.
- [ ] Hardware RX timestamps (NIC support needed; check what the server offers).
- [ ] TCP keepalive / smaller `SO_RCVBUF` tuning, measured once on the server.

## Orders

- [ ] Real price/size rules: tick size (5 significant figures, max decimals),
      size decimals and minimum order value per coin from Hyperliquid's `meta`
      (step 5). `dry-once` uses 5 significant figures and 4 size decimals.

## Log

- [ ] Wrap the file in a queue interface; later a Chronicle-style
      memory-mapped queue (step 9).
- [ ] zstd-compress finished logs for archiving (24h captures, step 13).
