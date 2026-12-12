# TODO

Things deliberately left for later, so they don't get lost. Step numbers
refer to the "How to HFT" guide.

## Market data

- [x] Staleness measurement (`babodump -s`): local arrival - exchange
      timestamp for book updates and trades. First numbers (Mac, Croatia,
      Dec 2026): ~270-310 ms minimum, ~390-450 ms median, p99 ~630-1130 ms.
      Our clock was within ~14 ms of NTP. The TCP handshake goes to a nearby
      CDN edge (3.167.19.x, ~8-11 ms round trip), so most of the delay is
      behind that edge: CDN -> Hyperliquid origin plus Hyperliquid's own
      pipeline. Re-measure from a server in Tokyo to see how much of it goes
      away, and compare with Polymarket.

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

## Hot-path allocations

- [x] `unconfirmed_`: std::deque (allocates/frees a block every ~64
      actions) -> fixed ring (`ring.h`); `orders_` capacity reserved.
- [ ] **Make the l2 book sequential (contiguous memory).** Today each side is
      a `std::map<Px, Level>`: a tree of separately allocated nodes scattered
      in memory, a node allocated per new price level and freed on removal
      (many times a second on BTC). Replace with a fixed, sorted array per
      side (Hyperliquid: at most 20 levels, best at index 0): insert/remove by
      shifting a few elements, no allocation, the whole book in a few cache
      lines. Iteration order stays deterministic. Check with the baseline
      replays (identical output and digest).
- [x] Own strict JSON scanner (`json_scan.h`, SWAR string scanning) + CRTP
      venue parser base (`venue_parser.h`); simdjson removed. Decode-only on
      mm_old, interleaved vs simdjson: mean 1195 vs 1322 ns, p50 292 vs 333,
      p99 7.3 vs 8.1 us. Events identical on all recordings (`decode_dump`).
      All-or-nothing per message; a malformed l2 message invalidates the book.
- [x] Static dispatch for decoder/parser -> tracker: `EventSink` is a C++20
      concept, `Decoder::decode` / `HlParser::parse` are templates over the
      sink. Measured with `build/replay_bench` (mm_old recording, 5 x 30
      passes): no difference within noise (ws_in update mean ~1.95 us before
      and after; a virtual call is a few ns next to base64 + zlib + JSON).
      Kept for type safety (the concept is checked at compile time).
- [x] Schema monitoring: unknown fields/channels -> `schema_change` (breaking,
      halts trading: strategy wants nothing, order manager cancels all, until
      restart); different trade field order -> `schema_warning`. Decode errors
      halt too. ALERT lines on stderr. Reported once per distinct change.
- [x] Uncompressed l2 diff under `u`: documented by HL ("u: uncompressed
      diff"); sent when compression wouldn't shrink it (the one seen: 113 B raw
      vs 116 B compressed; all 1,856 `c` diffs are smaller compressed). Now
      parsed like `c`.
- [x] `schema_inventory` tool (tools/): every key path in a recording with
      counts, presence, types, values; unpack hook for HL's `c`. Run it on new
      recordings / before writing a new venue's parser.
- [ ] Measure the `bbo` subscription against our `l2` diffs: per-block BBO vs
      ~2/s diffs. Same top-of-book change, which arrives first and by how much?
- [x] Measured hot-path allocations (`babobot_allocs`, `replay_bench`, via a
      counting operator new + OpenSSL's CRYPTO_set_mem_functions): the state
      machine thread makes 0 allocations in steady state (book on fixed arrays,
      order manager scratch reused, text built in stack buffers); our network
      code makes 0 (reused frame/ciphertext buffers).
- [ ] **OpenSSL still allocates on the network thread**: TLS 1.3 record
      decryption (`tls13_cipher` -> `wpacket_intern_init_len`, ~1 per message
      received) and encrypting each outgoing record (1.2 and 1.3). With TLS 1.2
      the receive path allocates nothing. Options: cap at TLS 1.2, or give
      OpenSSL a preallocated pool allocator (CRYPTO_set_mem_functions).
- [ ] `std::string` in BookKey lookups (`std::string(coin)` per event) and
      `Order::coin`: within the small-string buffer for coin names (no heap),
      but a fixed char array would make that independent of the library.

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
