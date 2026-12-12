# v0.12.0 - 12-12-2026

## Added

- `slick::sim_integration_harness`, the end-to-end harness, is a library out-of-tree venues link from
  their `INTEGRATION_TESTS` directory. `SimHarness::prepare()` writes the config and `launch()`
  starts the process, so a market-data test can join multicast groups first. A venue sets its ports
  in a `configure` callback, with `PortAllocator` handing out free TCP and UDP ports and
  `239.255.x.y` groups. The release also adds `free_udp_port()` and `SimHarness::wait_for_exit()`.

## Changed

- The harness no longer needs slick::net. The raw HTTP probes moved to a separate
  `slick_sim_integration_rest_probe` library, which the Coinbase and Alpaca suites link.
- `tests/integration/` is built whenever an out-of-tree venue declares `INTEGRATION_TESTS`, not only
  with Coinbase or Alpaca.
- `SimHarness` makes the working directory absolute and returns as soon as the simulator exits
  during startup, rather than waiting out the port timeout.

# v0.11.0 - 12-11-2026

## Added

- **Alpaca venue** (`alpaca`, `SLICK_SIM_ENABLE_ALPACA`), self-contained: clients trade stocks and
  crypto against each other, with no live feed yet. It serves the trading REST API and the `/stream`
  account stream on one port, and the stock and crypto market-data streams on another, so the
  alpaca-cpp SDK runs against it unmodified. Covers orders, positions, account, assets, clock and
  calendar. Stop orders, `notional` and order classes are refused with 422, and a replace amends the
  order in place. Replies are alpaca-cpp's own models, and request bodies are read into them, so the
  venue needs alpaca-cpp 0.3.2 or later. `config/alpaca_self_contained.json` is the sample and
  `docs/integration-alpaca.md` the guide.
- `alpaca_integration`, an end-to-end suite that drives the simulator with the alpaca-cpp SDK. The
  integration harness is now a library shared by both suites, and `SimHarness::start()` takes the
  config's port slots.

## Changed

- `parse_utc_time_ns()` moved from the pcap feed to `utils/timestamp.hpp`, so builds without pcap
  have it.
- Coinbase venue now requires coinbase-advanced-cpp 2.2.0 or later (was 2.1.1).
- Hyperliquid venue now requires hyperliquid-cpp 0.5.0 or later (was 0.4.2).

## Fixed

- Every report carries its order's creation time. The pending reports came from recycled queue
  slots, so a gateway's order store recorded whatever the slot last held, which is 1970 in a fresh
  queue.
- `OrderStore` skips cancel and replace rejects. It used to fold them into the order, marking a
  working order `REJECTED` or listing an unknown order id as a new order.
- A new order that self-match prevention refuses closes as `REJECTED` in the gateways' order stores.
  The engine acks it before matching, and the reject names no order id, so it stayed open for good.
- Every report built from an order carries its time in force, side, type and post-only flag, and no
  reject reason. The pending reports left time in force to a recycled queue slot, so a GTC order
  rejected after its ack was stored as DAY. A new-order reject carries the request's terms.
- WebSocket publishers and REST/WebSocket gateways close every socket on stop, and each WebSocket
  client gets a 1001 frame first. A connected client kept the server's loop alive, and the process
  with it, after shutdown. A stalled one held it up to 16 s, and an idle HTTP connection 10 s.
- A restarted test `ChildProcess` no longer reads as already exited. `SimHarness::stop()` skipped its
  shutdown and the simulator outlived the suite.

# v0.10.3 - 12-04-2026

## Added

- CLI `replay` takes an optional speed, `replay 0` or `pcap/cme/<feed> replay 10`. It replaces the
  feed's configured `speed` for that start, so the same loaded capture can be replayed unpaced or at
  another pace without a restart and another slow `LOADING`. Without a speed each feed keeps its
  configured one. A bad speed fails the command and starts nothing. A speed sent after the replay has
  started is ignored, and one sent while loading is kept until `READY`. The speed travels in the
  request's existing `arg`, so the wire format is unchanged and a sim older than this ignores it.
  `status` and `FEED_STATUS.speed` report the speed the replay has, or will have once it starts.
  `ReplayPacer::set_speed()` sets it.

## Changed

- A pcap feed's `LOADING` status says how far the reader is toward the window's `begin`. Until the
  first packet it says `opening the capture files`. After that it gives a percent and the capture
  time reached (`reading up to the window's begin: 42.3%, at ...`). The window's progress stays at
  0.0% until `begin`, and reading up to it can take minutes on a day's capture, so the feed used to
  look stuck. The log also says how long it took. `PcapReplaySource::positioning()` reports the
  progress.

# v0.10.2 - 12-02-2026

## Added

- CLI `watch` answers as `status`, then again under the same request id each time a pcap feed's
  status changes, until the client disconnects, so a client doesn't have to poll `status` while a
  capture loads. `CliEndpoint::changed()` tells the server, and `slick_sim_cli.py watch` prints each
  change until Ctrl+C.

# v0.10.1 - 12-01-2026

## Added

- CLI `version` reports slick-sim's version. `CliServer::set_version()` sets it, and the executable
  passes the CMake project version.

# v0.10.0 - 11-30-2026

## Added

- CLI `feeds` lists the market-data feeds every exchange enables, one `<live|pcap> <name>` per line.
  `MDFeed::feedKind()` and `feedName()` describe a feed, and `Exchange::enabledFeeds()` lists them.

## Changed

- **An exchange can't have both live and pcap feeds**, even in different segments or silos: startup
  stops with an error naming the two, though different exchanges can still differ.
- CLI `status` requests and answers are logged at `debug` instead of `info`, so a client that polls
  them over one connection no longer fills the log.
- CLI `status` and `replay` report up to 512 bytes of a pcap feed's message. They used to stop at
  `FEED_STATUS`'s 95, so a long capture path hid the reason it failed. `FEED_STATUS` is unchanged.

## Fixed

- A config error in one venue stops startup before any venue starts: the ones ahead of it used to be
  running already, and their threads could outlive their data on the way out. A CLI port that can't
  be bound did the same, and now stops them first.
- A cut CLI answer no longer ends inside a UTF-8 character.

# v0.9.0 - 11-29-2026

## Added

- CLI `replay` starts every loaded pcap feed at once, instead of a `START` on each feed's control
  port. `status` reports each feed's state, progress, capture time and window. A feed is the target
  `pcap/<venue>/<feed>`, so `pcap/cme replay` starts only CME's, and the client's bare `replay` or
  `status` means `pcap`. Each feed serves them on its control channel's thread. Only a feed whose
  channel failed to start answers from the exchange thread, at one queue check per poll.
  `MDFeed::cliEndpoint()` and `Exchange::feedCliEndpoints()` expose a feed's endpoint.
- The docs now cover a pcap feed's `name`, which logs, `FEED_STATUS` and the CLI target use. Two of a
  venue's feeds need different names, and a name over 23 characters makes the target longer than a
  request can carry.

## Changed

- `CliServer` takes a command's name from `to_string()` instead of a fixed range of values, so a new
  `CliCommandType` that has a name there is no longer refused as unknown.
- pcap replay now builds on Windows. `PcapReader` parses pcap and pcapng itself (either byte order,
  any pcapng timestamp resolution, several interfaces) and decompresses `.zst` and `.gz` in process,
  so libpcap and the `zstd`/`gzip` child processes are gone. A pcap build needs zstd and zlib instead.
  On Windows each group must list its files in `path` or `paths`, since `<address>:<port>` can't be a
  file name there.
- `begin` and `end` of a pcap feed are refused above year 9999. Parsing them with `std::chrono` would
  otherwise wrap a typo like `67562-11-06` into a valid 2026 date.
- CI installs zstd on the Linux, macOS and Windows build jobs and the sanitizer job, so the pcap feed
  tests now run there.

# v0.8.0 - 11-23-2026

## Added

- `receiver_cpu` on the live feeds (`cme_mdp3_live`, `ice_impact_live`) pins the receiver thread to a
  core. A pinned thread busy-polls, and an unpinned one sleeps 50 µs between empty sweeps. If the pin
  fails (no such core, or a core outside the process's cpuset), the failure is logged and the thread
  sleeps instead of spinning. A `receiver_cpu` that is not a number fails at construction.
- End-to-end integration tests (`tests/integration/`, `coinbase_integration` in CTest,
  [docs/integration-testing.md](docs/integration-testing.md)). The suite spawns the real `slick-sim`
  and drives it over its ports with three separate client processes running the real
  coinbase-advanced-cpp SDK. It covers startup, REST products/auth/validation, FIFO and TIF matching,
  cancel/edit/batch-cancel, the historical listing, the user and market-data channels, sequence
  numbering, heartbeats, self-match prevention, the CLI and graceful shutdown. The suite stops the
  simulator through the CLI, so a build with `SLICK_SIM_ENABLE_TCP_GATEWAY` off leaves it out.
- `slick_sim_add_venue(... INTEGRATION_TESTS <dir>)` lets an out-of-tree venue register an
  out-of-process suite. `tests/CMakeLists.txt` adds it when `SLICK_SIM_BUILD_INTEGRATION_TESTS` is
  on. Each suite defines its executable and CTest entries without changes to slick-sim's test list.
  The CME suite in slick-sim-cme is the first to use this hook.
- `config/coinbase_self_contained.json`: a Coinbase-only, feed-free sample config that the suite
  exercises, with an inline product list so startup makes no outbound call.
- `SLICK_SIM_BUILD_INTEGRATION_TESTS` (default `ON`): turn it off to build the unit tests without
  the end-to-end suites.
- `order_gateway.ws.fee_rate` and `base_url`: setting the display-only taker fee rate explicitly
  skips the startup call to Coinbase.

## Changed

- `MulticastPacketFeed` reads all its groups with one thread on slick-socket's `PolledMulticastReceiver`,
  instead of one `MulticastReceiverBase` thread per group. The old receiver sized its per-datagram read
  buffer from `receive_buffer_size` and zero-filled the whole buffer after every packet (4 MB at the old
  default). That kept the thread busy enough to fall behind in bursts, and the kernel dropped datagrams.
  `receive_buffer_size` now sets only `SO_RCVBUF`, and its default is 64 MiB (was 4 MiB). On Linux the
  kernel caps it at `net.core.rmem_max`, so raise that to get the full size.
- `MulticastPacketFeed::set_joined` hands a leave or rejoin to the receiver thread, which owns the
  sockets, and returns at once. Later polls collect the answer, so a descheduled receiver can't hold up
  the exchange thread. `change_membership()` can now return `MEMBERSHIP_PENDING` while a change is under
  way. If the venue stops wanting a change before the thread has taken it, the change is withdrawn and
  never runs. A rejoin opens a new socket instead of re-adding the group on the old one.
- A socket read error on a live feed is now logged, at most once a second per line, and counted in
  `MulticastPacketFeed::receive_error_count()`. The loop used to treat it as an empty socket.
- Calling `MulticastPacketFeed::start()` on a running feed logs a warning instead of terminating, and
  `add_line()` on a started feed returns false.
- Coinbase REST handlers no longer block the gateway's only uWebSockets event-loop thread. A create,
  cancel or edit publishes its request, registers a waiter with `PendingResponses`, and returns; a
  one-shot timer (`order_gateway.rest.response_poll_ms`, default 1 ms, armed only while something is
  in flight) drains the report stream and completes the HTTP response. Aborted connections abandon
  their waiters, and the timer is closed on stop so the loop can exit.
- `batch_cancel` publishes every cancel before awaiting any of them, instead of waiting 200 ms per
  order; a five-order batch no longer holds the loop for a second.
- The exchange drains up to 1024 queued requests per event-loop iteration instead of one, so burst
  latency no longer grows with queue depth.
- Product specs used for order validation are parsed once at construction and reused for each order.
- `order_id_to_symbol_` entries are dropped when an order reaches a terminal state; they used to
  leak for every filled or rejected order.

## Fixed

- The order-entry WebSocket gateway no longer contacts the real Coinbase API (and throws or hangs)
  when started without credentials. `fee_rate` skips the call; an unset `COINBASE_API_SECRET` skips
  it with a warning, so a feed-less simulator starts offline.
- A partially filled order is reported on the user channel as `OPEN`; it was reported as `FILLED`
  while quantity was still live.
- `completion_percentage` is scaled correctly (it divided a fixed-point quantity by the raw one, off
  by 1e8), and `number_of_fills` is the tracked fill count instead of `cum_qty / last_qty`.
- `time_in_force` on the user channel uses Coinbase's names (`GOOD_UNTIL_CANCELLED`,
  `GOOD_UNTIL_DATE_TIME`) instead of the FIX ones.
- The per-socket `sequence_num` on both WebSocket servers starts at zero instead of being
  uninitialized, which clients reported as a sequence gap on their first message.
- A market-data subscribe without `product_ids` returns an error instead of throwing out of the uWS
  callback.
- Cancelling a partly filled order aborted the process: `sendOrderCancelPending` asserted
  `leaves_qty == qty`, which is false after any fill. The report now carries the real cumulative and
  remaining quantities.
- The REST gateway accepts `limit_limit_fok`, the configuration coinbase-advanced-cpp sends for a
  limit order with `FILL_OR_KILL`; it used to reject it as unsupported before the engine saw it.
- A `ticker` market-data subscription is confirmed with its empty snapshot as documented. The
  exchange published no response for the channel at all, so a ticker-only subscriber waited forever
  and the subscription never completed its bookkeeping.
- A rejected order could abort the process. `rejectNewOrderRequest` and its modify/cancel siblings
  never initialized `error_message`, and the REST handler read that field as a C string: a recycled
  queue slot put 256 bytes of whatever the previous report had written into a `std::string`, and the
  copy ran off the end of the buffer. All three paths now terminate the field.
- `GET /orders/historical/batch` stopped answering after a cancel, and the simulator then hung on
  shutdown. Cancel reports carried recycled `error_message` bytes into the order store, the listing
  put them into JSON, and `dump()` threw on the invalid UTF-8 inside a uWebSockets callback. The
  REST gateway's only loop thread never ran again. `setOrderIdentity`, which every report builder
  goes through, now clears the field; the store copies it with a bounded read; and the gateways'
  JSON dumps replace invalid bytes instead of throwing.
- A malformed `batch_cancel` could write a second HTTP response. `order_ids` entries were
  converted one by one while the cancels were being published, so `{"order_ids":["<id>",123]}`
  registered a waiter for the first entry, threw on the second, answered 400, then
  wrote the batch response on the same connection. Every entry is validated before anything is submitted, and a
  batch answers once whatever happens afterwards.
- A rejected amendment made its order uncancellable. The report stream's routing cleanup treated
  `REJECTED` as terminal, but a rejected amendment or cancel names an order that is still working;
  cancelling it afterwards answered `UNKNOWN_ORDER`. Routing is now learned while the report stream
  is drained and only `FILLED`, `CANCELED`, `EXPIRED` and `DONE_FOR_DAY` retire it.
- An order whose client disconnected mid-request could never be cancelled. Its routing was recorded
  from the create handler's completion, which is abandoned when the connection drops, and the report
  poll ran only while an HTTP waiter existed. The accepted order's report stayed unread, and
  the order answered `UNKNOWN_ORDER` until some later request happened to drain the stream. Routing
  is now learned while the report stream is drained, the poll keeps running for as long as a
  published request still owes a report (`expected_reports_`, recorded before the request is
  published), and the cancel and edit paths drain before they look routing up. The regression test
  runs with the response poll at one second, so the lookup cannot be served by the timer.
- Abandoned requests kept their timeout records: `PendingResponses::abandon` drops the completion,
  which was the only thing that would have untracked the waiter, so `expireWaiters` matched nothing
  and the poll timer stayed armed for the life of the process. Abandoning a request now drops its
  timeout records with its waiters.
- `OrderStore::apply` bound a reference to the packed, misaligned `OrderResponse::timestamp` when it
  recorded a fill's time, which is undefined behavior. A UBSan build of `slick-sim` aborted on its
  first Coinbase fill. The value is copied first now, and `test_order_store.cpp` keeps UBSan's
  alignment check on so its fill test catches a repeat.
- Docs: `GET /orders/historical/batch` is implemented (it returned the order store but was
  documented as hanging).

# v0.7.0 - 11-16-2026

## Added

- A CLI port for changing a running simulator, turned on by a top-level `cli` block
  ([docs/cli.md](docs/cli.md)). Its server runs on its own thread and passes each command through a
  lock-free queue to the thread that owns what it changes: the main thread for `sim`, and a venue's
  order gateway threads for that venue's, so the matching loop never handles a command.
- `tools/slick_sim_cli.py`, its Python client, for one command or a prompt.
- `sim log-level` and `sim shutdown`.
- `Exchange::cliEndpoints()`, for a venue to offer commands, and `cli/reject_commands.hpp`, the per-ID
  `reject_logon` and `reject_new_orders` switches CME and ICE serve from slick-sim-cme and
  slick-sim-ice 0.5.0.
- `CLI_REQUEST` and `CLI_REPLY` control message types.

## Changed

- `PcapControlServer` frames its stream with the shared `ControlStreams` (`common/control_stream.hpp`),
  with no change in behavior.
- `common/control_messages.hpp` undefines Windows' `ERROR` macro, which broke `FeedState::ERROR`
  wherever `windows.h` was included first.

# v0.6.2 - 11-15-2026

## Changed

- Needs slick-socket 1.4.0 or later (was 1.2.0) for its multicast receiver fixes. The live feeds
  (`cme_mdp3_live`, `ice_impact_live`) get them through `MulticastPacketFeed`.
- On Linux a feed line now receives only the group it joined. A socket bound to `0.0.0.0` used to get
  every group joined on the host with the same port. A CME channel usually puts its incremental and
  snapshot groups on one port, so those two lines read each other's packets.
- Linux and macOS receivers also bind their group now, so unicast or broadcast sent to a feed's port no
  longer reaches it. slick-sim doesn't expose `bind_to_group`, so this can't be switched off. Windows
  behaves as before.

# v0.6.1 - 11-13-2026

## Added

- `Exchange::newOrderAdmission()`, a protected virtual that lets a venue refuse new and modify
  requests. The exchange calls it first when it pulls a request off the queue and rejects with
  whatever reason it returns. Cancels skip it. The default returns `NONE`, so venues that don't
  override it behave as before.
- `OrdRejectReason::LICENSE_REQUIRED`, for a venue that only trades under a license.

# v0.6.0 - 11-09-2026

## Added

- **PCAP replay** for binary-feed venues. `PcapFeedBase` loads recorded multicast captures for a
  `begin`..`end` window, builds the venue's book from the snapshot capture, and holds it until a client
  sends START. Then it replays at the capture's pace (`speed`: `1` real time, `N` times faster, `0` as fast
  as it can). It stamps the published market data with the wall clock. See `docs/pcap-replay.md`.
- A TCP **control channel** (`md_feed/pcap_control_server`, `common/control_messages.hpp`) carries
  `FEED_STATUS` (`LOADING`, `SYNCING`, `READY`, `REPLAYING`, `FINISHED`, `ERROR`, with progress and the capture
  time reached) to clients, and their one request back, `START`, which replays every loaded instrument.
- `PcapReader` reads classic pcap and pcapng, over Ethernet or raw IP, and streams `.zst` and `.gz` files
  through `zstd` and `gzip`. `PcapReplaySource` merges the groups of a channel by capture time on a
  reader thread, and skips the daily files a later one already covers. `ReplayPacer` and
  `ReplayGate` hold the pacing and whether the publisher may send yet.
- `exchange/pcap_exchange.hpp` holds what a venue's exchange instance does for a pcap feed (the gate, the
  control port claim, the live-feed conflict check, the wall-clock stamp), and `ReplayGateView` what its
  publisher channel does with the gate, so CME and ICE share them.
- The capture reader hands batches to the exchange thread through a lock-free `slick::spsc_queue`. Needs
  slick-queue 2.4.0 or later.
- `SLICK_SIM_ENABLE_PCAP_FEED` (on by default when libpcap is found) builds the `slick_sim_pcap` and
  `slick_sim_pcap_feed` targets. Venues compile their pcap feed under `SLICK_SIM_HAS_PCAP_FEED`.

# v0.5.1 - 11-03-2026

## Added

- `MulticastPacketFeed::set_joined` leaves or rejoins a line's multicast group on its open socket,
  so a venue can drop its snapshot loop while the book is live. A left line is muted too. The
  membership changes only when the socket call succeeds. A failed join or leave is logged once and
  retried every 100 ms. The receiver thread keeps running, so the exchange thread never waits on it,
  and a call with nothing pending costs two compares.

# v0.5.0 - 11-02-2026

## Added

- **Pro-rata matching** in `ProRataMatchingEngine`. At a level the aggressor cannot take whole, it
  splits the quantity by size. The `fifo_percent` slice goes FIFO first. Shares round down to
  `lot_size` and drop to 0 below `min_allocation`, and the leftover goes FIFO. SMP covers every order
  on a reached level. The market-data overload splits the same way, so a replayed trade fills a
  client order by its share of the level.
- `Exchange::configureMatching` reads `matching_algorithm` (`fifo` or `pro_rata`) and the `pro_rata`
  block, and `Exchange::assignMatching` gives a symbol the configured engine. Every venue uses
  `assignMatching`; only CME and ICE call `configureMatching`, so Coinbase and Hyperliquid stay FIFO
  and log a warning at startup if the keys are set. A bad value fails startup, and
  `configureMatching` throws once a symbol has an engine.
- `utils::mul_div_floor` (`utils/math.hpp`): floor(a * b / c) with a 128-bit product.

## Changed

- Both engines share the preamble, single-fill and trade-summary code in
  `matching_engine/match_common.hpp`. FIFO behaviour is unchanged.

## Fixed

- An order that does not rest closes its market-data event. An IOC or market order whose last fill
  left it short, or whose only effect was SMP cancels, left the event open with no `F_END_EVENT`.

# v0.4.0 - 10-30-2026

## Added

Venue-neutral helpers for binary-protocol venues, moved here from the CME venue so the ICE venue can
share them:

- **Order-by-order mirror** on `Exchange`. `applyMarketOrder`, `replayMarketTrade` and
  `flushMarketEvents` rest a live MBO/FOD feed's orders as phantom liquidity and replay its trades.
  The events are `MarketOrderEvent` and `MarketTradeEvent` (`exchange/market_events.hpp`).
- `exch::expand_instances`, `claim` and `group_key` (`exchange/instance_expansion.hpp`) split one
  config entry into several exchanges (CME segments, ICE silos) by merge-patch, and throw when two
  instances claim the same instrument, port or multicast group.
- `utils::from_decimal9` / `to_decimal9` (`utils/decimal.hpp`) convert exponent -9 wire decimals to
  and from the 1e-8 scale. `from_decimal9` refuses a digit the scale cannot hold.
- `order_gateway::RetransmitRing` (`order_gateway/retransmit_ring.hpp`) keeps sent messages by
  sequence number for a resend.
- `order_gateway::ClOrdIdIndex` (`order_gateway/cl_ord_id_index.hpp`) maps a session's ClOrdIDs to
  its working orders. A new order or replace claims its ClOrdID when sent, so no other order can take
  it before the exchange answers. Replaces of one order may share it.
- `md_feed::MulticastPacketFeed` (`md_feed/multicast_packet_feed.hpp`): one receiver thread per
  multicast group, all feeding the exchange thread through one lock-free queue, with per-line muting.
  A packet too large for the queue is refused and counted rather than thrown out of the receiver
  thread, and `loss_count()` reports the bytes a receiver overwrote before they were drained.
  Header-only, so only a venue that uses it links slick-socket.

## Fixed

- A market order's unfilled remainder is cancelled, as an IOC's is. A DAY or GTC one rested at
  `NULL_PRICE`, and the next order to reach it failed an assertion in the matching loop.
- An amendment that changes the price or raises the quantity sends the order to the back of its level.
  The engine wrote the new price onto the order before the book compared prices, so every amended
  order kept its priority, even at a new price, where it went ahead of orders already queued there.
- An amendment no longer records a partly filled order's leaves as its total. The total shrank with
  every amendment, so the order's fills reported the smaller figure, and cutting it again looked like
  an increase that cost it its place.

# v0.3.0 - 10-12-2026

## Added

- **Out-of-tree venues.** `-DSLICK_SIM_EXTERNAL_VENUES=/path/to/venue` (`;`-separated for several)
  builds venue directories kept in their own repositories into `slick-sim`. Each one calls
  `slick_sim_add_venue()` exactly like an in-tree venue, and no file in slick-sim changes. Configure
  prints every directory as it is added and the venue names it registered, and warns about a
  directory that registered none. See `docs/extending.md`.
- `slick_sim_add_venue()` takes a `TESTS` list. The sources are compiled into `slick_sim_tests`, so a
  venue's suite travels with the venue and an external one needs no edit to `tests/CMakeLists.txt`.
- **Order-by-order market data.** `Exchange::flushMarketDataCaches` publishes the book's per-order
  changes as `MDUpdateType::ORDER` frames (`MDOrderUpdate`) for an adapter that sets
  `publish_order_updates_`. They were collected for every venue and then discarded behind a `TODO`.
  The frame is published last, after the event's `TRADE_SUMMARY` and `LEVEL` frames, so for such a
  venue it marks the end of an event. `MDOrder::update_action` says whether the order entered the
  book, changed, or left it. Off by default, and no in-tree adapter turns it on: Coinbase and
  Hyperliquid clients still receive level data only.
- **One venue config entry can create several exchanges.** `ExchangeRegistry::Factory` returns a
  vector, and an adapter that declares `static create_instances(const nlohmann::json &)` decides how
  many instances its entry describes, for a venue split into independent market segments. Every other
  adapter still yields exactly one.
- `Request::request_tag`, an opaque correlation token a gateway sets on a request and gets back on
  every `OrderResponse` that request produces. A passive fill carries the tag of the last request the
  order accepted, and a rejected amendment does not replace it.
- `OrderResponse::order_num`, the order's numeric id. It is the same number the order carries in
  order-by-order market data, so a client can find its own orders in that feed. `0` on a reject of a
  new order.
- `OrderResponse::aggressor`, set on a fill for the order that crossed the spread.
- `SLICK_SIM_ENABLE_FIX_JSON_PARSERS` (default `OFF`) builds the generic FIX and JSON message parsers
  as their own `slick_sim_message_parsers` target.
- `TcpOrderGateway::listen_port()` returns the bound port, which is the one the OS assigned when the
  configured port is `0`.
- Test helpers `makeTestQueue<T>(size, name)` and `makeTestExchange<T>(config)` in
  `tests/unit/test_helpers.hpp`, for a fixture that names a shared-memory segment. See *Fixed*.

## Fixed

- The shared order-priority sequence is drawn atomically. Every exchange runs its books on its own
  thread and all of them share one counter, so a plain increment could hand a book a priority lower
  than one it had already issued, and its FIFO order would run backwards.
- A venue that rejects its config by throwing now stops startup with an error naming the `exchanges`
  key, instead of terminating the process on an uncaught exception.
- Unit tests no longer read each other's shared-memory queues on Linux and macOS. slick-queue 2.3.0
  stopped unlinking a named segment in the queue's destructor, so every fixture that named one left
  it in `/dev/shm`, and the next test attached to it and read the previous test's responses. Those
  fixtures build their queues and exchanges with the new test helpers, which unlink the segments when
  the test ends and clear any a crashed run left behind.
- Configure no longer fails when slick-logger is built from source. `slick_sim_core` links
  `slick::queue` by name but relied on slick-logger's package config to bring it in, which does not
  happen on the FetchContent path. slick-queue is now resolved explicitly at the top level.
- Configure no longer fails when an installed slick-queue is older than the required version. The
  fetched copy and the installed package were both picked up, and the installed config failed with
  `cannot create ALIAS target "slick::slick-queue"`. The fetch is declared with
  `OVERRIDE_FIND_PACKAGE`, so every later `find_package(slick-queue)` gets the fetched copy.

## Changed

- **`TcpOrderGateway` is rebuilt as a transport base for venues on a binary session protocol.** It
  runs the slick-socket server thread, keeps the unconsumed tail of each connection's stream so a
  protocol only ever sees bytes starting at a message boundary, and drains `response_queue_` on the
  server thread so a protocol can answer from `on_response` with `send()`. A venue derives from it
  and implements `on_data` and `on_response`; framing, sessions and sequencing are the venue's. The
  constructor no longer takes a `ProtocolType`, and the per-client parser API is gone:
  `set_order_callback`, `send_execution_report`, `set_client_protocol`,
  `enable_auto_protocol_detection` and `get_client_protocols`. A derived class must call `stop()` in
  its own destructor.
- The FIX and JSON parsers are no longer part of `order_gateway`, and `order_gateway.hpp` no longer
  includes `message_parser.hpp`. QuickFIX is needed only with `SLICK_SIM_ENABLE_FIX_JSON_PARSERS`,
  and `SLICK_SIM_ENABLE_TCP_GATEWAY` now needs slick-socket and nothing else.
- **`Request`, `OrderResponse`, `MDOrder` and `Order` gained fields**, so their layouts changed. A
  process that reads the queues over shared memory must be rebuilt against this version.
- `SLICK_SIM_REGISTER_VENUE` registers a factory that returns
  `std::vector<std::unique_ptr<Exchange>>`. An adapter that uses the macro needs no change; code that
  calls a registry factory directly does.
- `MatchingEngine::publishOrderExecution` takes a second argument, whether the order was the
  aggressor.
- `OrderBook::nextOrderPriority()` is public, so a feed can draw a market order's place in the queue
  when the order joins and re-add it under the same priority later.
- **A named shared-memory queue is no longer removed at shutdown.** This follows slick-queue 2.3.0.
  On Linux and macOS the segment stays in `/dev/shm`, and a simulator restarted with the same
  `*_shm_name` attaches to the old segment and whatever is still in it. See `docs/configuration.md`.
- Dependencies: slick-queue 2.3.0 (new as a direct requirement), slick-logger 1.1.4 to 2.2.1,
  slick-object-pool 0.1.3 to 0.2.0, slick-orderbook 1.0.5 to 1.1.0, slick-socket 1.0.6 to 1.2.0,
  coinbase-advanced-cpp 1.0.0 to 2.1.0 and hyperliquid-cpp 0.3.0 to 0.4.1. The Coinbase SDK is fetched
  at a release tag instead of `main`. slick headers are included as `.hpp`; the `.h` spellings are
  deprecated upstream.
- `cmake/SlickSimVenue.cmake` is renamed `cmake/slick_sim_venue.cmake`.
- The sample config carries an explicit `"enabled"` key on each venue and on the Coinbase feed. It
  ships with Coinbase enabled and its live feed off, and with Hyperliquid disabled.

## Removed

- `SbeParser` (`src/order_gateway/sbe_parser.hpp`, `.cpp`). SBE is a family of venue schemas, each
  with its own session layer, so a venue adapter decodes it. `MessageParserFactory` returns `nullptr`
  for `ProtocolType::SBE`.

# v0.2.0 - 08-23-2026

## Added

- Trade updates on both venues' market-data channels. Coinbase `market_trades` and Hyperliquid
  `trades` now deliver a recent-trades snapshot on subscribe followed by a message per executed
  trade. Previously a subscriber got an empty snapshot and then silence: the Coinbase publisher had
  no case for trades at all, and neither publisher handled `MDUpdateType::TRADE_SUMMARY`, so every
  fill the matching engine produced was written to `md_queue_` and dropped.
- A venue's own trade print is replayed through the matching engine as an incoming aggressor order
  instead of being relayed verbatim, so it takes liquidity exactly as the real trade did and fills any
  simulator order ahead of the phantom liquidity it sweeps. Only the resulting fills are published;
  anything the print cannot fill rests on the aggressor's side at the print price.
- `MDTrade::trade_id`, an independent sequence per venue, so a live print and the same trade replayed
  in a snapshot carry the same id for every client. When shadowing a live feed, Coinbase's own ids are
  preserved and the simulator numbers from above the highest seen.
- The subscribe-time trade snapshot is split against the book snapshot the subscriber receives
  (`MDTradeSnapshotResponse`): trades that book does not reflect are delivered as a normal update
  rather than as settled history, keyed on the new `UpdateFlags::F_NOT_IN_BOOK`.
  `order_book_->lastUpdateTime()` cannot draw the boundary because it tracks level updates only, and
  the flag is not monotonic over the trade history, so the response is built by partitioning into two
  contiguous blocks — copying in history order would interleave them while the counts said otherwise.
- `HyperliquidExchange` answers `trades` subscriptions. It handled only `l2Book`/`l2`, so a `trades`
  subscriber never received a SUB_RESPONSE, and therefore never the subscription confirmation that
  the publisher only emits on one.
- Self-match prevention is reachable from a running simulator. It was implemented and unit tested but
  inert: nothing outside the tests assigned `Order::client_id`, `Symbol::smp_mode_` had no
  configuration key, and `Symbol::modifyOrder` dropped the mode. A `self_match_prevention` key
  (`"none"` | `"cancel_resting"` | `"cancel_newest"`) on an exchange now applies to every symbol it
  creates and to both order paths, with `Exchange::clientIdFor` deriving the identity from the
  authenticated `user_id`. Orders with no `user_id` stay exempt, including from each other.
- `utils::fixed_string<N>` (`src/utils/fixed_string.hpp`): a null-terminated buffer stored inline, laid
  out as exactly `char[N]` so a run of them matches a run of fixed-width wire fields byte for byte.
  `utils::copy_wire_field(dst_array, src_view)` replaces every hand-written wire-field copy in the
  tree. **When logging one, pass `.view()`** — slick-logger dispatches on exact argument types and
  falls through to `std::to_string`, so passing a `fixed_string` is a compile error. `std::format` and
  `operator<<` work directly.
- `order_gateway::PendingResponses` (`src/order_gateway/pending_responses.hpp`): correlates an
  in-flight HTTP request with the execution report that answers it, so a REST handler can register
  what it waits for and return instead of polling — the first half of removing the blocking waits in
  [known gaps](docs/known-gaps.md). Nothing calls it yet: the uWebSockets side (holding an
  `HttpResponse` past handler return, the abort path, the per-request timer) is its own change with an
  integration test. Waiters match by predicate rather than a keyed lookup because handlers correlate
  on different things — a create knows its `client_order_id`, a cancel only the timestamp it stamped.
  A timer that fires after its report arrived is a no-op and an abandoned waiter is never completed,
  so neither can answer a request twice or write to a closed socket.
- `order_gateway::OrderStore` (`src/order_gateway/order_store.hpp`): a gateway-side projection of
  order state folded from the execution-report stream, so a gateway can answer "list this user's
  orders" without touching the order books the exchange thread owns. One instance per gateway with its
  own queue cursor, so it never disturbs handlers polling the same queue, and no locking, since a
  gateway touches it only from its own event loop. A store constructed with a queue drains it on
  demand (the REST gateway, which has no continuous reader); a default-constructed one is fed through
  `apply()` by an owner already reading the stream (the WebSocket gateway).
- MD feed enable/disable config support.

## Fixed

- A cancel publishes the level update it produces. `Symbol::cancelOrder` parks the shrunk level in
  `md_level_update_cache_` like every other book mutation, and the caches are drained only at the end
  of a request handler — but `handleCancelOrderRequest` was the one handler that never drained them.
  A cancel's delta therefore went out only if a later add or modify happened to flush it, and not at
  all when the cancel was the last request, leaving every subscriber's incrementally-maintained book
  showing quantity at a price where nothing rested any more. Withdrawing a resting quote is exactly
  that shape, so a market maker pulling the tail of its ladder left phantom levels on every client's
  book indefinitely. The drain is now `Exchange::flushMarketDataCaches()`, called from all three order
  handlers and from the Coinbase feed paths that had the block copy-pasted.

- `split_book_snapshot()` no longer binds references to underaligned `MDLevel` members. `MDLevel`
  is byte-packed (41 bytes), so only the first level of a frame is naturally aligned; passing
  `level.num_orders` into nlohmann's converting constructor and `level.price`/`level.qty` into
  `emplace_back` bound `const T&` to members at odd offsets, which is UB and failed the
  UBSan CI job on every snapshot carrying more than one level. The members are loaded into locals
  first — reading a packed member by value is well-defined. The packing hazard is now documented at
  the `#pragma pack` in `market_data.hpp`.

- Hyperliquid prices and sizes go out with the venue's trailing fractional digit: a whole `77052`
  renders as `"77052.0"`, not `"77052"`. The shared `to_fixed_string` trims a whole number down to
  the integer, which is right for Coinbase but not for Hyperliquid, whose serialiser always leaves
  one digit behind — across a session capture all 201 distinct prices ended in `".0"`, and not one
  of 8807 distinct sizes carried a trailing zero. Nothing is padded past that floor. Only a client
  keying levels by the received price string rather than a parsed number can tell, and that client
  broke on it. `to_fixed_string` gained a `min_frac_digits` floor, defaulting to the old behaviour;
  `to_hyperliquid_number()` applies it for that venue's `l2Book`, `l2` and `trades` encoders.

- The Hyperliquid publisher truncates `l2Book` and `l2` to the 20 levels a side the live venue
  publishes. It served the simulator's whole book instead, which is not depth-limited — it holds
  every level the feed ever named plus anything a trade print left resting — so subscribers saw a
  deeper book than Hyperliquid ever sends. `split_book_snapshot()` now builds the wire JSON and the
  `l2` diff baseline from the same truncation, so removal indices keep addressing the array the
  subscriber actually holds.

- The Hyperliquid publisher emits `l2` removal indices (`r`) in the live venue's own order:
  ascending price, so bid indices descend and ask indices ascend. They went out in ascending index
  order on both sides. A client that splices each index off as it reads it — correct against the
  venue, because Hyperliquid's bid removals descend and no deletion then moves an entry a later index
  still refers to — desynced on the first multi-index bid removal, dropping the wrong level and
  keeping one the venue had retired. The kept level went on resting **above the best ask**, and every
  later index-based removal on that side landed one slot off. `processL2Diff` was already correct on
  the way in, resolving all indices against the pre-mutation array; only the outbound encoder was
  wrong.

- Self-match prevention under `CANCEL_NEWEST` is decided before the order is acked, mutated or
  reported on, so a rejected order leaves no trace. The check ran inside the matching loop, after a
  new order was acked and after an amendment had written its new price and quantity onto the stored
  order and reported `REPLACED` — leaving a rejected amendment half-applied against a book that never
  moved, and the client holding `REPLACED`, `CANCELED` and `REJECTED` for one request. There is now a
  single terminal response, and a fill-or-kill order blocked by SMP reports `SMP` rather than
  `FOK_CANNOT_FILL`, since the liquidity existed.
- The `CANCEL_NEWEST` pre-check scans only as deep as the order will actually trade. It used total
  quantity, which for a partially filled amendment exceeds its remaining leaves, so it could reach one
  of the owner's resting orders the amendment would never touch and reject a fill that should have
  happened.
- `CANCEL_RESTING` publishes `CANCELED` to the resting order's owner and returns the `Order` to the
  pool, instead of only removing it from the book — which left the client believing its order was live
  and leaked the allocation.
- Orders that do not rest are returned to the pool. `Symbol::addOrder` freed only fully filled orders,
  leaking every reject (SMP, FOK) and every IOC remainder, and `OrderBook::executeOrder` dropped a
  fully filled resting order from its three lookup maps without calling `freeOrder`, leaking every
  completed passive fill. `slick::ObjectPool` falls back to heap allocation once exhausted, so both
  leaks degraded silently instead of failing.
- The resting side of a trade gets an execution report. `match()` published for the aggressor and then
  called `book.executeOrder()`, which books the fill but cannot publish — `OrderBook` holds no
  reference to the matching engine — so the resting client saw its order disappear from the book with
  no `TRADE` report, fill price or quantity. Only the aggressor path was affected; the market-data
  replay overload always reported both sides, as did `CANCEL_RESTING`.
- An amendment recomputes `leaves_quantity` from `cum_quantity` instead of adjusting it by the
  quantity delta, so it cannot drift from the fill state. An order amended to at or below what it has
  already filled settles at zero leaves and is cancelled, rather than relying on a negative-value
  guard after the fact.
- `rejectModifyOrderRequest` and `rejectCancelOrderRequest` read the correct union member of
  `Request`. Both read `add_order`, so the reject carried the *order id* in its `client_order_id`
  field and read price and quantity from the wrong offsets — neither of which a cancel even has.
- The market-data replay overload of `match()` marks the end of a batch. `is_last_in_batch` was passed
  as `qty == 0` but read *before* the fill was subtracted, and the loop only runs while `qty > 0`, so
  it was permanently false: the level update carrying the final fill of a replayed print never set
  `UpdateFlags::F_END_EVENT`, and a client batching until that marker never saw its batch close. The
  order-driven overload already subtracted first; the two now agree.
- A venue trade and the level update reflecting it no longer reduce the same price level twice. The
  quantity a trade removes from phantom liquidity is credited per price level and per trade timestamp,
  so a level update landing between two trades at the same price offsets by the later one alone.
  `CoinbaseExchange::EventCompare` also breaks timestamp ties by applying trades ahead of level
  updates.
- Coinbase `l2_data` deltas carry the level's `total_quantity` as the book actually holds it, not the
  venue's raw `event.qty`. The book may decline an update at face value (a stale one whose target
  `reconcilePhantomQty` lowered, or a new level that rested only what survived matching), and the raw
  figure omitted the simulator's own resting orders, which a real venue's L2 would show. Deltas now
  share one basis with `Symbol::onPriceLevelUpdate` and `populateL2Snapshot`, so a re-read snapshot is
  consistent with the deltas a client has been applying.
- `HyperliquidExchange` no longer discards the trade summaries returned by `match()` in
  `processL2Snapshot` and `applyPhantomLevelUpdate`. Fills caused by feed-driven level crossings were
  invisible on the public tape, even though the client's own fill report was sent.
- `CoinbaseExchange::onMarketTradesSnapshot` no longer writes past the end of its queue reservation: a
  second loop wrote another `snapshots.size()` trades through the already-advanced pointer. Reached
  whenever a `market_trades` subscription was pending and a trades snapshot arrived.
- `TradeSummary::security_id` is populated. It was never written, so consumers read uninitialised
  queue memory.
- `MDTrade::event_time`, `seq_num` and `flags` are set on every trade written to a subscription
  snapshot. Two of the three Coinbase producers left them as whatever the recycled queue slot held.
- `MDSubscriptionResponse::reject_reason` is written on every path and checked before the payload
  behind it is read. Three gaps lined up: `rejectMdSubscription` marked the reason `[[maybe_unused]]`,
  the L2 accept path set only `channel`, and both publishers cast `response->data` to a `BookSnapshot`
  without consulting the field — but a reject reserves room for the response header alone, so a
  publisher reaching past it reads `num_bid`/`num_ask` from beyond the frame and walks that many
  levels (Hyperliquid also `reserve()`s on those counts). Latent rather than live: nothing calls
  `rejectMdSubscription` yet. Publishers now report the rejection to the channel's subscribers via the
  venue's own error message, and `to_string(MDSubscriptionRejectReason)` names it.
- Every publish path read past the end of the name it was copying. `memcpy(dst, name.c_str(),
  sizeof(dst))` copies the full width of the wire field out of a buffer holding only the name's own
  characters — 32 bytes read from a 7-character `"BTC-USD"`. It appeared on `Order`'s four identity
  fields (once per field, four times per response, in all seven response builders), on
  `Symbol::symbol_` in `publishTradeSummary`, `publishTradeSubscriptionResponse`, `publishLevelUpdate`
  and `publishMDOrderUpdate`, on `OrderBook::symbol_` in both `populateL2*` methods, and on both
  publishers' subscribe and unsubscribe paths. Names are now held at their wire width, so the copy is
  in bounds by construction.
- On the publishers' subscribe/unsubscribe paths that over-read also skipped the zero-fill: whatever
  followed the name in memory landed in `Request::symbol`, which the exchange thread reads as a C
  string, so one non-zero byte there changed the symbol being subscribed to. It worked only because a
  short `std::string`'s inline buffer happens to be zero-padded.
- The REST gateways left wire fields unterminated. Both used
  `memcpy(dst, s.c_str(), std::min(sizeof(dst), s.size()))`, which is bounded but clamps one byte too
  late: a value that exactly fills the field overwrites the last zero the preceding `memset` wrote,
  and the reader runs past the end. It affected `symbol`, `user_id` and `order_id` on Coinbase and
  `symbol` on Hyperliquid; only Coinbase's `client_order_id` had a hand-written guard. All 24 such
  copies now go through `utils::copy_wire_field`, which truncates to N-1, zero-fills the remainder and
  reports truncation so the existing `client_order_id` warning still fires.
- `to_price_t`/`to_qty_t` round to the nearest tick instead of truncating. `value * 1e8` is a binary
  floating-point multiply and most decimal fractions have no exact binary form, so the product landed
  just below the intended integer and the cast threw the remainder away: 8.2 became 819999999, a price
  of 8.19999999. 0.29 and 4.35 went the same way, on prices and quantities alike, for every value
  parsed off a venue feed or a client order.
- Fixed-point values render onto the wire straight from the integer, through the new
  `to_price_string`/`to_qty_string`, instead of `std::to_string(double)` — which formats with `%f`,
  exactly six fractional digits against a scale of eight, so a size of 0.00011628 was published as
  "0.000116" and a single tick as "0.000000", which a receiver reads as zero. All 41 outbound sites
  across the publishers, encoders and REST/WS gateways use the exact form; genuine doubles (fees,
  notionals, completion percentages) are unchanged. Whole numbers render without a decimal point and
  trailing fractional zeros are trimmed, so 99.0 is "99" and 8.2 is "8.2".
- The Coinbase WebSocket `user` channel sends the subscriber its real orders. The snapshot read
  `orders_by_client_id_`, which was declared but never written, so it was always empty whatever the
  client had traded. That container and two more beside it (`orders_`, `order_fills_`) were dead and
  are gone, replaced by the shared `OrderStore` — fed from `process_all_responses()`, which already
  reads every execution report, so the gateway takes no second pass over the queue.
- Coinbase `GET /api/v3/brokerage/orders/historical/batch` answers. The authenticated path built a
  response body and returned without calling `end()`, so the request was never completed and the
  client blocked until its own timeout; only the 401 path replied. It also had nothing to report — the
  endpoint was a stub whose orders array was always empty.
- Both REST gateways' create-order handlers capture the response cursor *before* publishing the
  request. `slick::queue::initial_reading_index()` returns the queue's current write cursor, and the
  exchange thread is a spin loop, so it could consume the request and publish `PENDING_NEW` in the gap
  — leaving the handler polling from past its own response until it returned a 504 for an order that
  had actually been accepted, and might already have filled. The cancel and modify handlers already
  did this.
- Both heartbeat timers wrote their `this` pointer past the end of the timer allocation.
  `us_create_timer(loop, fallthrough, ext_size)` takes the extension size as its **third** argument,
  and both call sites passed `0` before storing a pointer at `us_timer_ext(timer)` — an out-of-bounds
  heap write of `sizeof(void*)` bytes, read back on every ping. It affected
  `WebsocketMarketDataPublisher` (so every venue's market-data publisher) and
  `CoinbaseWebsocketOrderGateway`; both now request `sizeof(T*)`.
- `HyperliquidPublisher` re-declared nine members that already exist in `WebsocketMarketDataPublisher`
  (`ws_thread_`, `listen_socket_`, `loop_`, `heartbeat_timer_`, `port_`, `running_`, `data_cursor_`,
  `ping_interval_ms_`, `pong_timeout_`), shadowing the base copies that the inherited `start()`/`stop()`
  actually drive; `check_heartbeats()` read the shadowed `pong_timeout_`. `publish_market_data_update`
  also gained a missing `override`.
- `SymbolManager` handed out `Symbol*` that went stale. It owned its instruments in a `std::vector`
  reserved for 512 while storing raw pointers to them in its lookup map, so creating the 513th
  relocated every element and dangled the map's entries, the pointers exchanges had stored at
  subscription time, and the return value of the create that triggered it, all at once. Storage is now
  a `std::deque`, which never moves an element it already holds.
- `SymbolManager`'s lookup was keyed on the instrument name alone, so the same ticker on two venues
  collided: the second `createSymbol` found the name present and its `Symbol` never became reachable,
  so every lookup returned the other venue's instrument, routing orders and market data to the wrong
  book. The map is keyed by `(Venue, name)` now and `getSymbol` takes the venue; re-creating an
  existing instrument returns it rather than stranding a duplicate.
- `Symbol`'s move constructor and move assignment move `md_level_update_cache_` and
  `md_order_update_cache_` instead of dropping them. `SymbolManager::createSymbol` builds a `Symbol` on
  the stack and moves it into its container, so every symbol in the process ran with zero reserved
  capacity and both caches reallocated from scratch as market data arrived.
- `Exchange::stop()` stops the market-data feeds — the base class knew only the singular `md_feed_`
  while both adapters kept their own `md_feeds_` vector — and joins the exchange thread *before*
  touching them, since `poll()` and `handleMdUnsubscription` both access that vector on it. It is also
  idempotent now, because `main()` stops each exchange and `~Exchange()` stops it again, which was
  harmless only while every step was individually guarded, and stopping the feeds is not:
  `CoinbaseLiveWSFeed::stop()` unsubscribes upstream. It no longer dereferences `md_publisher_`
  unconditionally either, despite `start()` null-checking it.
- `Boost::multiprecision` is linked rather than relying on Boost being on the default include path.
- `order_gateway`'s `PUBLIC` include directories, which every other target silently depended on to
  resolve `<common/...>`, are replaced by a deliberate `slick_sim_core` INTERFACE target.
- `BUILD_COINBASE_ADVANCED_TESTS=OFF` moved from the top-level slick-orderbook block, where it ran
  *after* the Coinbase SDK had already been populated and so never reached it, into the Coinbase
  FetchContent path it names.
- Every live Coinbase market-data feed gets its own block of multiplexer producer ids. The feeds share
  `CoinbaseExchange::ws_mux_` but each took the default `producer_offset` of 0, so the second feed's
  `WebSocketClient` claimed producer ids that the first had already registered, and
  `stream_buffer_multiplexer::add_producer` throws `std::invalid_argument` on a duplicate id — uncaught
  on the exchange thread, so subscribing a second symbol to a live feed terminated the process.
  `handleMdSubscription` now passes `symbol->id_ * coinbase::ProducerType::_PRODUCER_TYPE_COUNT_`,
  reserving one id per producer type (market/user data and their control streams) per symbol, and
  `CoinbaseLiveWSFeed` forwards the offset to the SDK client along with the two default endpoint URLs
  it has to name to reach that argument.

- The Coinbase book is stamped with dispatch order rather than the venue's `sequence_num`. Every
  `OrderBookL3` mutator discards a call whose sequence regresses and says so only through a `bool`
  return that nothing checked, and the event queue reorders into `event_time` order — a different
  order from the arrival order that sequence counts. Coinbase's l2 `event_time` lags its message
  timestamp by 100–200 ms while a trade's is near-live, so a trade routinely dispatched ahead of an
  l2 batch that arrived before it and sank the whole batch, every update in one sharing a
  `sequence_num`. A recorded session lost 38.6% of level updates and 16.1% of trade replays that way:
  levels never retired (a bid left resting 35 dollars above the market ten minutes after the venue
  removed it) and the matching loop re-filled the same phantom order 98 times in 217 ms, publishing a
  fabricated trade print each pass. `processSequencedEvents` now hands `dispatchEvent` a per-symbol
  counter that is monotonic in dispatch order by construction; `event.seq_num` stays the venue's
  number for `MDLevel`, `setLastUpdate` and the publish batching. `onLevel2Snapshot` draws from the
  same counter — it bypasses the queue, and `clear()` does not reset the book's sequence. An
  enqueue-time counter cannot serve: `sequence_id` regresses harder still, because the tie-break pops
  the highest first and 90% of events share an `(event_time, type)`.
- Phantom liquidity is rested through `OrderBook::addBookOrder()` rather than the inherited
  `OrderBookL3::addOrder()`. That one takes `priority` sixth, so the seven-argument calls in
  `dispatchEvent` and `onLevel2Snapshot` were passing the sequence as a priority and
  `flags & F_END_EVENT` — 0 or 2 — as the sequence, which pinned the book's sequence at 2 and gave
  every phantom order a priority from the venue's counter instead of `nextOrderPriority()`.
  `addBookOrder` now takes `is_last_in_batch` so the end-of-event flag survives the move.
- Coinbase's `level_update_buffer_` moved into `SymbolEventState`, one per symbol. It is flushed only
  when a later event carries a different sequence, so a single shared buffer still held one symbol's
  rows when `processSequencedEvents` moved on to the next symbol's queue — and the flush publishes
  under whichever symbol is dispatching. Rows went out under the wrong instrument, quoting prices
  belonging to another one, while the symbol that produced them never published them at all. It
  contaminated both directions and needed only two subscribed symbols.
- A Coinbase l2 snapshot discards the level-update batch in flight. `level_update_buffer_` is only
  flushed downstream when a later event carries a different sequence, so rows buffered before a
  snapshot were published *after* the snapshot frame as an ordinary incremental update, telling a
  client to restore liquidity the reset had removed. The snapshot's own levels are no longer buffered
  either: `populateL2Snapshot()` already publishes the rebuilt book in full, so those rows only
  duplicated it, arrived whenever the next event happened to change sequence, and carried a
  `level_index` read while the rebuild was still in progress. The publish boundary
  (`last_published_level_seq_num`) is re-primed so the first event after a snapshot starts a batch as
  it would on a fresh subscription.
- A Coinbase l2 snapshot rebuilds through `OrderBook::clearMDOrders()` rather than
  `OrderBookL3::clear()` — the contract that method documents, and what Hyperliquid's snapshot path
  already called. `clear()` unlinks orders without notifying observers, so `feed_md_level_quantity_`
  kept every pre-snapshot price and the rebuild added the snapshot's quantities on top of stale ones,
  leaving `reconcilePhantomQty` measuring every later update against a level quantity the book never
  held. It also wiped the simulator's own resting orders out of the L3 book while `orders_` went on
  holding them, so after a reconnect a client's live order was absent from the book — unable to fill
  or be swept by a trade — yet still reported as resting.
- `Exchange::reconcilePhantomQty` chooses every reduction before applying any of them. It walked
  `level->orders` in reverse and reduced as it went, but `modifyOrder(..., 0)` delegates to
  `deleteOrder`, which unlinks the order from the very intrusive list being walked — so advancing past
  it was undefined, and in practice the walk ended there. Only the level's last phantom order was ever
  removed; everything ahead of it stayed resting, and no later update could clear it, because
  reconcile then measured a level quantity that already agreed with the venue's. A level the venue had
  retired outright kept whatever its earlier orders held and sat at a price the market had left,
  crossing the other side as it moved away. Affects Hyperliquid equally — the helper is shared.
- A dropped Coinbase market-data connection restarts the feed it had rather than building a
  replacement. `WebSocketClient` registers its producers on the shared multiplexer from its
  constructor and `stream_buffer_multiplexer` cannot unregister them, so the replacement threw
  `std::invalid_argument` on the first duplicate id, uncaught on the exchange thread. Handing it a
  fresh offset would only have traded that for a leak — the multiplexer owns each producer's
  stream_buffer, so every reconnect stranded the outgoing client's 64MB market-data and 16MB
  user-data rings. Neither is needed: `WebSocketClient::subscribe()` reopens a socket whose status is
  past `CONNECTED`, which is what `CoinbaseLiveWSFeed::start()` calls.
- The end-of-event marker sits on the update a batch dispatches **last**. Both enqueue loops walk
  their batch in reverse dispatch order — the element enqueued first takes the lowest `sequence_id`
  and `EventCompare` pops the highest first — so `onLevel2Updates` flagging `std::prev(rend())`
  put `F_END_EVENT` on the element dispatched *first*. Every batch closed on its opening update, and a
  client batching until the marker acted on one update out of the whole batch. `onLevel2Snapshot` was
  already correct: it applies its batch inline, with no queue to reverse it.
- `onMarketTrades` sets `Event::flags`, which it never assigned. `Event evt;` default-initialises, so
  `dispatchEvent`'s trade branch decided `is_last_in_batch` for a resting remainder from an
  indeterminate value. The field now also carries a default initialiser.
- A Coinbase l2 snapshot discards the events still queued for that symbol. A snapshot is a reset: it
  clears the book, and `poll()` drains the callbacks that delivered it before running
  `processSequencedEvents`, so anything left in the queue replayed onto the rebuilt book. A trade
  received before a reconnect would match against fresh liquidity, fabricate fills and remove
  quantity that was genuinely there — `dispatchEvent`'s TRADE branch has no stale-timestamp guard, and
  the level branch's compares only against the rebuilt book. Everything queued when the snapshot
  arrives does predate it, since callbacks run on the exchange thread in arrival order.
- `Exchange::reconcilePhantomQty` forwards `end_event` when a level's quantity increases, as its
  decrease branch already did. It reaches the book as `ChangeFlag::LastInBatch`, which
  `Symbol::onPriceLevelUpdate` republishes as `F_END_EVENT`, so an increase that was not its batch's
  final update closed the batch early and a client batching until the marker acted on half of one.
- A rejected `executeOrder` ends the match loop instead of silently re-matching. Both
  `FifoMatchingEngine::match` overloads discarded the return value, so a declined execution left the
  resting order at full quantity and the next pass matched it again — spinning until the aggressor's
  quantity ran out and publishing a fill every pass. The replay overload also gives back the quantity
  it had already deducted, so the caller does not rest a short remainder.
- `OrderBook::executeOrder` checks the sequence before booking anything. It applied the fill to the
  simulator's own `Order` first and only then called the base, so a rejected execution still reported
  a fill to the client and, once `leaves_quantity` reached zero, erased the order from the lookup maps
  while the L3 book kept it resting — phantom liquidity nothing could find again. The two mutations
  cannot simply be swapped: the base fires `onOrderUpdate`, which zeroes `leaves_quantity` on a full
  execution, and `utils::executeOrder` would then subtract from zero.

## Changed

- `Exchange::publishTradeSummary` takes a `Symbol*` rather than a symbol name, so it can stamp the
  security id and record the trade in the symbol's history.
- Level reconciliation is shared: `Exchange::reconcilePhantomQty` replaces the near-identical
  increase/decrease bodies in `CoinbaseExchange::dispatchEvent` and
  `HyperliquidExchange::applyPhantomLevelUpdate`, and is where the double-reduction guard lives.
- `Exchange::publishMDTrades` and `HyperliquidPublisher::publish_trade_update` are gone, along with
  both `trade_update_buffer_` members and `CoinbaseExchange::trade_snapshots_`. Their recent-trades
  role is served by the bounded per-symbol `Symbol::trade_history_`, fed by every published trade
  rather than only by relayed venue prints. `MDUpdateType::TRADE` is retained as a reserved enumerator
  so the values after it keep their numbering.
- `Order`'s `symbol`, `user_id`, `client_order_id` and `order_id` are `utils::fixed_string` instead of
  `std::string`, grouped into an `OrderIdentity` base. Assignment, `.empty()`, comparison and
  formatting are unchanged at the call site. Two consequences: the order path no longer allocates for
  them — the 36-character `order_id` always exceeded the small-string buffer — and a response header
  is filled by one `setOrderIdentity()` memcpy of the whole block rather than four copies out of four
  unrelated heap blocks. `messages.hpp` static_asserts the layout against `OrderResponse`, so resizing
  a field on either side fails the build.
- `Symbol::symbol_` and `OrderBook::symbol_` are `symbol_name_t`, declared in `market_data.hpp` as
  `utils::fixed_string<sizeof(MarketDataUpdate::symbol)>` — derived from the wire field rather than
  spelled out, so widening that field widens the storage with it instead of silently reintroducing the
  over-read at every publish site. `OrderBook::symbolName()` returns it, and
  `Exchange::publishLevelUpdate`/`publishMDOrderUpdate` take it in place of a bare `const char*`, so
  the width guarantee survives the call.
- `OrderBook`'s `orders_by_client_order_id_` and `orders_by_order_id_` are keyed by
  `utils::fixed_string<37>` rather than `std::string`, removing a second heap allocation per resting
  order; the transparent `StringViewHash`/`StringViewEq` functors take `std::string_view`, so lookups
  by `string_view` still find a `fixed_string` key unchanged. Both functors moved from private members
  of `OrderBook` to `utils`, since `client_ids_` now needs the same transparent lookup; `OrderBook`
  keeps its old names as aliases.
- The Coinbase publisher serialises each market-data message once instead of once per subscriber.
  Every subscriber gets its own `sequence_num`, so the payload differed by a single integer — but
  `dump()` sat inside the fan-out loop, walking the whole document and building a fresh string per
  socket. `md_publisher::SequencedMessage` dumps once and splices the number in with `std::to_chars`
  into a reused buffer: ~47x faster on a ten-level `l2_data` update with 50 subscribers. Applies to
  level updates, book snapshots, subscription snapshots and trade prints; the remaining `dump()` calls
  are genuinely per-socket content. Hyperliquid already sent one shared payload and is unchanged.
- `OrderBook::allocateOrder` no longer constructs a `boost::uuids::random_generator` per call, which
  seeded a Mersenne twister from the OS entropy source for every order. It is a `static thread_local`
  now, and the UUID is rendered with `to_chars` straight into the order's own buffer instead of
  through a `boost::lexical_cast<std::string>` temporary.
- `Exchange::clientIdFor` looks the user up by `std::string_view` and materialises a key only when the
  user is new. It ran once per new order and built a `std::string` every time purely to probe the map
  — an allocation for any `user_id` past the small-string buffer, on a path whose whole point is not
  to allocate. `client_ids_` is keyed by `utils::fixed_string<sizeof(AddOrderMessage::user_id)>` so
  the stored key is inline too.
- `canFillCompletely` no longer resolves each resting order to its full `Order` when self-match
  prevention is off — that lookup exists only to compare client ids, and it was a hash lookup per
  order on every fill-or-kill pre-check. Its redundant `available_qty` accumulator and unreachable
  post-loop check are gone; the early return already covers every path that finds enough liquidity.
- `Symbol`'s market-data caches reserve 256 levels and 1024 orders, up from 64 and 256, and
  `TradeSummaryInfo` reserves four legs in `Trades` — a summary covers one price level, so even the
  common two-leg fill reallocated twice growing 1 → 2. Every call site only ever `clear()`s these, so
  the reserved capacity is what they keep for the process's lifetime.
- `WebsocketMarketDataPublisher::publish_processing` drains up to 1000 updates per pass instead of
  100, so a market-data flood costs one `loop_->defer` per 1000 updates rather than per 100. The
  reschedule stays unconditional and is now commented to say why: that defer is the only thing that
  runs the function again, since `md_queue_` is lock-free with no wakeup and the exchange thread never
  touches the loop, so skipping it on an empty queue would stop the publisher permanently the first
  time it caught up.
- **Venue code is separated from the core and each venue builds optionally.** Everything specific to a
  venue — its `Exchange` subclass, market-data feed, order gateways, publisher and wire encoders —
  moved out of the five component directories into a single `src/venues/<venue>/` directory built as
  one target. `SLICK_SIM_ENABLE_COINBASE` and `SLICK_SIM_ENABLE_HYPERLIQUID` (both default `ON`) gate
  that target, its unit tests and the venue's vendor SDK, so a Hyperliquid-only build neither fetches
  nor links the Coinbase SDK. No core target contains venue code or links a venue SDK. Adding a venue
  is a new directory plus one line in `SLICK_SIM_VENUE_LIST`; see `docs/extending.md`.
- **A venue resolves its own dependencies in its own `CMakeLists.txt`** — its vendor SDK and its
  networking stack, the latter declared in the `DEPENDS` of its `slick_sim_add_venue()` call. The
  top-level file names no venue library at all, and `SLICK_SIM_ENABLE_<VENUE>` is tested in exactly
  one place: `src/venues/CMakeLists.txt`, which adds the directory. Those lookups pass `GLOBAL`,
  without which the imported targets would be invisible to `slick-sim` and `slick_sim_tests` in their
  sibling scopes. `slick::net` belongs to Coinbase and Hyperliquid, whose gateways speak HTTP, instead
  of being linked on "any venue is enabled" — which would have forced it onto a CME or ICE adapter
  that speaks a binary session protocol over `slick::socket` and never calls it. It previously arrived
  only as a transitive requirement of the venue SDKs, so a build with both venues off failed to link.
  `main.cpp`'s slick-net log bridge is gated on `SLICK_SIM_HAS_SLICK_NET`, derived from the venues'
  `DEPENDS` so `main.cpp` still names no venue, in place of `SLICK_SIM_HAS_ANY_VENUE`. `jwt-cpp` moved
  to Coinbase with the rest: only its two gateways sign with it.
- **uWebSockets left the core too.** `rest_ws_order_gateway.cpp` and `ws_md_publisher.cpp` are the
  project's only uWebSockets translation units, and only a venue serving HTTP/WebSocket derives from
  `RestWsOrderGateway`/`WebsocketMarketDataPublisher`, so they compile into `slick_sim_rest_ws` — a
  target created on demand by `slick_sim_require_rest_ws()` from the venue that asks for it.
  `market_data_publisher` becomes an INTERFACE target (that source was its only one), and
  `order_gateway` carries just the TCP/FIX/SBE subsystem and its three parsers, becoming INTERFACE
  when the new `SLICK_SIM_ENABLE_TCP_GATEWAY` (default `ON`) is off — which also stops it linking `slick::socket`,
  now resolved behind that option rather than for every build, and drops QuickFIX from the required
  dependencies entirely. A core-only build needs none of uWebSockets, jwt-cpp, QuickFIX, slick-socket
  or slick-net: nothing in the core links a wire protocol.
- Venues resolve through a new `ExchangeRegistry` instead of a hard-coded `if/else` in `main.cpp`,
  which now names no venue. Each adapter self-registers via `SLICK_SIM_REGISTER_VENUE`, and config
  keys are matched case-insensitively. **An enabled `exchanges` key with no matching adapter is now a
  fatal startup error** naming the adapters the binary carries, instead of silently constructing an
  inert `Exchange`; `"enabled": false` is checked *before* the lookup, so a disabled block still needs
  no adapter.
- **`Exchange` subclasses override `poll()` rather than `start()`.** The spin loop moved into the base
  `Exchange::start()`, which calls `poll(); processRequest();` each tick; `poll()` defaults to a
  no-op. Both adapters' near-duplicate `start()` overrides were deleted, and the `md_feeds_` vector
  each declared separately is now a single base member.
- The `Venue` enum, `to_string` and `to_venue` are generated from one `SLICK_SIM_VENUE_LIST` X-macro.
  Enumerator values are unchanged. `to_venue` is genuinely case-insensitive now — it previously
  matched only the exact all-upper or all-lower spelling, so `"Coinbase"` resolved to `UNKNOWN_VENUE`
  despite the docs promising otherwise.

## Removed

- `src/market_data_publisher/market_data_publisher.cpp` — commented out of the build, with a ctor
  signature that no longer matched its header and a stale `switch(venue)` factory the registry replaces.
- `src/exchange/exch_cme.hpp` and `src/md_feed/alpaca_historical_data_feed.hpp` — empty placeholders.

# v0.1.1 - 08-12-2026

## Fixed

- The Ubuntu Release CI job no longer fails intermittently with `SIGILL`. The vcpkg cache is now
  keyed on the runner's CPU feature set, not just the OS. The SlickQuant dependency libraries
  (`slick-net`, `hyperliquid-cpp`, …) build their Release config with `-march=native`, so vcpkg
  produced binaries tuned to whichever runner compiled them; restoring that cache onto a runner with
  a narrower instruction set made the tests die on an AVX-512 opcode (`vmovdqu8`) inside
  `slick::net::Websocket`'s constructor, reached from `HyperliquidRestOrderGateway`. That is why a
  re-run sometimes passed — it depended on the CPU the cache came from.
- Release builds on GCC/Clang no longer pass `-march=native`. It is now behind a new
  `ENABLE_NATIVE_ARCH` option, off by default. Baking the build machine's instruction set into the
  binary broke two things: the Ubuntu Release CI job started failing with `SIGILL` in every test
  that exercises the exchange and order-book paths, and — more seriously — `ci.yml` uploads those
  Release binaries for `release.yml` to attach to GitHub Releases, so published builds would fault
  on any user CPU older than the runner that produced them. The flag is still available for local
  and self-hosted production builds via `-DENABLE_NATIVE_ARCH=ON`.

- `Exchange::start()` no longer dereferences a null `md_publisher_`. Only `CoinbaseExchange` and
  `HyperliquidExchange` construct a publisher, so any other venue key — which falls through to the
  generic `Exchange` — segfaulted the process on startup. Because `nlohmann::json` iterates object
  keys in sorted order, the `cme` block in the committed sample config crashed `slick-sim` before
  either working venue was even constructed.
- `enabled` is now honoured for every venue. It is read once in the `Exchange` base constructor and
  checked by all three `start()` implementations, which return early with a warning when it is
  false. Previously the check lived only in the `coinbase` and `hyperliquid` branches of `main.cpp`,
  so `"enabled": false` on any other venue was silently ignored.

## Changed

- Sample config (`config/slick_sim.json`):
  - The `cme` block is now `"enabled": false`, uses an `mbo_live_feed` placeholder feed instead of a
    copied Hyperliquid one, and no longer collides with Hyperliquid's ports — its order gateway
    moves to 4003 and its market data publisher to 5002 (it previously shared Hyperliquid's 5001).
  - Hyperliquid's order gateway port moves from 4003 to 4002.
  - Dropped `coins` from the Hyperliquid feed entry.

## Added

- Documentation site published to GitHub Pages at
  <https://slickquant.github.io/slick-sim/> — MkDocs Material for the narrative
  documentation at the root, Doxygen for the C++ API reference at `/api`.
- Eleven documentation pages under `docs/`, in two tracks:
  - **Internals** — architecture and threading model, order lifecycle, matching engine, order book,
    market data, and a guide to adding an exchange.
  - **Integration** — full configuration reference, plus Coinbase and Hyperliquid client guides
    covering the REST routes, WebSocket channels and message shapes actually implemented.
  - A **Known gaps** page recording unimplemented and half-wired code paths.
- `documentation.yml` workflow: builds both halves of the site, deploys to `gh-pages` on pushes to
  `main`, uploads a preview artifact for pull requests, and lints Markdown and checks its links.
  It runs Doxygen directly rather than configuring CMake, so it does not need the vcpkg dependency
  chain.
- `Doxyfile.in` and a CMake `docs` target for generating the API reference locally
  (`cmake --build build --target docs`). The target is skipped when Doxygen is not installed.
- `.markdownlint.json` and `.github/markdown-link-check-config.json`.

# v0.1.0 - 08-09-2026

- Initial exchange simulator: Coinbase and Hyperliquid adapters with live market data mirroring, FIFO matching engine, and venue-native order entry/market data gateways
