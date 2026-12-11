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
- [ ] `--spin` on a server: user-space timers (deadline check each pass on
      the TSC / `CNTVCT_EL0`) instead of kernel timers, so a pass costs no
      `kevent`/`epoll_wait` syscall just to learn a timer expired. Measure
      whether TSC timestamps in the log are worth it vs `clock_gettime`
      (~20-30 ns via vDSO). Needs invariant TSC, calibration, VM check.

## Strategy (step 10, paper mode)

- [ ] Paper fills ignore queue position (optimistic) and fees: fine for
      checking the logic, not for judging profitability (step 14 simulator).
- [ ] Churn: 287 places / 218 cancels in 2 min at `--requote-bps 1` on BTC.
      Tune hysteresis; count cancel/replace per fill (step 13).
- [ ] Fair price = plain mid for now; try microprice / other venue (10b, 12).
- [ ] Polymarket price rules (0.01 tick, prices 0.01-0.99) when that venue is
      added: `price_rules()` already falls back to a 0.01 tick.

## Orders

- [ ] Real price/size rules: tick size (5 significant figures, max decimals),
      size decimals and minimum order value per coin from Hyperliquid's `meta`
      (step 5). `dry-once` uses 5 significant figures and 4 size decimals.

## Log

- [x] Queue interface (step 9) and our own Chronicle-style mmap queue
      (`event_queue.*`): ~0.08 us p50 / 0.21 us p99 append -> reader on the
      Mac, vs 1.5 / 5.4 us with write()+read() (`build/queue_test`).
- [ ] Queue index (message number -> segment + offset) to replay from the
      middle of a long session.
- [x] Background pre-toucher (`event_queue.cpp`): touches 8 MB ahead of the
      writer, prepares the next segment at 50 %, unmaps old ones. append()
      on the Mac: p99 3 us -> 0.08 us, p99.9 9.5 us -> 0.17 us, worst case
      (segment roll) 4.4 ms -> ~30 us (`build/queue_test`).
- [x] Reader side touch-ahead: the tailer faults its own mapping in while it
      waits for data (one page per check). No measurable change on the Mac:
      reader p99.9 stays ~2-6 us, max up to ~0.5 ms, so page faults were not
      the main cause of that tail. Suspects (unverified): scheduler
      preemption with 3 busy threads, efficiency cores on Apple Silicon.
      Re-measure on Linux with pinned, isolated cores; keep or drop the
      tailer touch-ahead based on that.
- [ ] Huge pages for the queue: regular files on ext4/APFS can't use them;
      needs a hugetlbfs or tmpfs (`huge=always`) directory for the queue,
      then copying finished segments to disk. Only if page-table/TLB costs
      show up in measurements on the server.
- [ ] Pin the pre-toucher to a non-critical core on the server (it must not
      share a core with the networking thread).
- [ ] `msync` policy, if a machine crash (not just a process crash) must not
      lose the last seconds.
- [ ] Clock note: CLOCK_REALTIME has only 1 us resolution on macOS, so log
      timestamps on the Mac are microsecond-granular (Linux: nanoseconds).
- [ ] zstd-compress finished logs for archiving (24h captures, step 13).

## Polymarket

- [ ] The plan for Polymarket windows (Binance feed, lead-lag, recorder,
      fair value, honest paper fills, strategy) is in `docs/polymarket-plan.md`.
      Start there.
