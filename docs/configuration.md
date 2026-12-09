# Configuration

`slick-sim` takes a single JSON configuration file:

```bash
mkdir -p logs                       # required: startup aborts without it
slick-sim config/slick_sim.json
```

!!! warning "Always pass the path explicitly"
    With no argument the binary looks for **`slick-sim.json`** in the current working directory. The
    sample committed to the repository is **`config/slick_sim.json`** — different directory, and an
    underscore rather than a hyphen. The default will not find it.

The supported keys and their defaults are listed below, with source references. Unlisted keys are ignored.

## Top level

| Key | Type | Default | Required |
| --- | --- | --- | --- |
| `log_level` | string | `"info"` | No |
| `exchanges` | object | — | **Yes** |
| `cli` | object | *(none)* | No. The [CLI](cli.md) port, off without it |

`log_level` accepts `trace`, `debug`, `info`, `warn`, `error`, `fatal` (parsed by
`slick::logger::to_log_level`). An unrecognised value falls back to the logger's default rather than
erroring.

`exchanges` maps a venue key to that venue's configuration. A missing `exchanges` object makes the
process print `Missing exchanges config` and exit with `EXIT_FAILURE`.

Recognised venue keys are **`coinbase`**, **`hyperliquid`** and **`alpaca`**, matched case-insensitively. A key is
resolved through the [venue registry](extending.md#6-register-the-venue), so it is recognised only if
that adapter was compiled in — see the `SLICK_SIM_ENABLE_*` options in
[Adding an exchange](extending.md#7-wire-up-the-build).

An **enabled** key with no matching adapter is a fatal startup error naming the adapters the binary
does carry. A block that is `"enabled": false` is skipped before the lookup, so it needs no adapter —
which is why the committed sample's disabled `alpaca` entry works in a build without Alpaca.

## Per-exchange keys

Read by the [`Exchange` base constructor](https://github.com/SlickQuant/slick-sim/blob/main/src/exchange/exchange.cpp#L17-L32)
and `main.cpp`, so they apply to every venue.

| Key | Type | Default | Notes |
| --- | --- | --- | --- |
| `enabled` | bool | `true` | When false the venue is skipped by `main.cpp` before its adapter is even looked up |
| `request_queue_size` | int | `1048576` | Capacity of the gateway → exchange queue |
| `response_queue_size` | int | `1048576` | Capacity of the exchange → gateway queue |
| `md_queue_size` | int | `16777216` | Capacity of the exchange → publisher byte queue. Coinbase also uses this to size its WebSocket stream multiplexer |
| `request_queue_shm_name` | string | *(none)* | Back `request_queue_` with a named shared-memory segment |
| `response_queue_shm_name` | string | *(none)* | Same for `response_queue_` |
| `md_queue_shm_name` | string | *(none)* | Same for `md_queue_` |
| `self_match_prevention` | string | `"none"` | Stops a client trading against its own resting orders. See below |
| `md_feeds` | array | *(none)* | Market-data feeds to subscribe to upstream. **Optional** — omitting it runs the venue as a self-contained simulator; see [Operating modes](architecture.md#operating-modes) |
| `order_gateway` | object | — | **Required** — the constructor throws if absent |
| `md_publisher` | object | — | **Required** — the constructor throws if absent |

### `self_match_prevention`

| Value | Behaviour when an order would cross its owner's own resting order |
| --- | --- |
| `"none"` *(default)* | Allow the match |
| `"cancel_resting"` | Cancel the resting order and carry on matching against the next one |
| `"cancel_newest"` | Reject the incoming order with `OrdRejectReason::SMP`, no trades |

The mode applies to every symbol the venue creates, and to amendments as well as new orders.
"Self" means the same **authenticated `user_id`**, so an order carrying no `user_id` is exempt —
including against another order with no `user_id`. An unrecognised value logs a warning and leaves
SMP disabled rather than aborting startup. See
[Matching engine](matching-engine.md#self-match-prevention).

### `matching_algorithm`

Only CME and ICE read these keys, CME per segment and ICE per silo. Coinbase, Hyperliquid and Alpaca
always match FIFO, and log a warning at startup if the keys are set.

| Key | Type | Default | Notes |
| --- | --- | --- | --- |
| `matching_algorithm` | string | `"fifo"` | `"fifo"` or `"pro_rata"` |
| `pro_rata.lot_size` | number | `1` | Allocations round down to this, in venue quantity units |
| `pro_rata.min_allocation` | number | `0` | A pro-rata share below this rounds to 0. CME's Pro-Rata uses 2 |
| `pro_rata.fifo_percent` | int | `0` | Share of the incoming quantity filled FIFO before the split, 0-100 |

```json
"matching_algorithm": "pro_rata",
"pro_rata": { "lot_size": 1, "min_allocation": 2, "fifo_percent": 0 }
```

Startup throws on any other algorithm, an out-of-range value or a wrong JSON type, since falling back
to FIFO would silently change who gets filled. See [Matching engine](matching-engine.md#pro-rata).

The three `*_shm_name` keys appear in no sample config and are not otherwise exercised. Note that a
shared-memory reader must be built with the same `int_fast64_t` width — see
[Market data](market-data.md#the-internal-market-data-wire-format).

Named segments survive shutdown. Since slick-queue 2.3.0, destroying a queue leaves its segment
linked for other attached processes; slick-sim leaves it linked too. On Linux and macOS the name therefore stays in `/dev/shm`, and a simulator
restarted with the same name attaches to the old segment and whatever is still in it; remove the
segment between runs if that is not what you want. Windows frees a segment with its last handle.

!!! danger "A missing `order_gateway` or `md_publisher` aborts the process"
    The constructor throws `std::runtime_error` and nothing in `main` catches it.

### `md_feeds[]`

| Key | Type | Default | Applies to |
| --- | --- | --- | --- |
| `type` | string | `""` | Both |
| `enabled` | bool | `true` | Both |
| `base_url` | string | `"https://api.hyperliquid.xyz"` | Hyperliquid only |
| `coins` | string array | *(empty)* | Hyperliquid only |

Only two `type` values do anything: `"coinbase_live_ws"` and `"hyperliquid_live_ws"`. Any other value
is silently ignored.

An exchange with no usable feed — `md_feeds` omitted, empty, or containing only unrecognised types —
runs in **self-contained mode**: books start empty and the only liquidity is what clients submit.
This supported mode uses the same order-entry and market-data APIs as live shadowing. See
[Operating modes](architecture.md#operating-modes).

To disable a feed without deleting the block, set `"enabled": false` on it.

An exchange's enabled feeds are all live or all [pcap](pcap-replay.md), across its segments or
silos: startup stops on a mix. The CLI's [`feeds`](cli.md#commands) lists what is enabled.

The venues treat feeds differently:

- **Coinbase** — the entry only sets an internal `use_live_feed_` flag. Feed objects are created
  lazily, one per symbol, when a client first subscribes. There is no symbol list in the config.
- **Hyperliquid** — the feed object is built in the constructor from `coins`, and those coins are
  subscribed upstream at startup. `base_url` is the upstream WebSocket/REST host. Additional coins are
  added on demand when clients subscribe.
- **Alpaca** — no feed yet, and an enabled entry fails startup.

## Coinbase

```json
"coinbase": {
    "enabled": true,
    "order_gateway": {
        "rest": { "port": 4000 },
        "ws":   { "port": 4001 }
    },
    "md_publisher": { "port": 5000 },
    "md_feeds": [ { "type": "coinbase_live_ws" } ]
}
```

### `order_gateway`

`rest` is **required** — `CoinbaseExchange`'s constructor throws
`"COINBASE Exchange order_gateway missing rest config"` without it. `ws` is optional; omitting it
means no order-entry WebSocket, and therefore no fills or execution reports reach the client at all
(the REST route only ever returns the `PENDING_NEW` acknowledgement).

**`order_gateway.rest`**

| Key | Type | Default | Notes |
| --- | --- | --- | --- |
| `port` | int | `3000` | HTTP listen port |
| `initial_products` | string | *(none)* | A raw JSON string served verbatim from the products routes. Use this to avoid an outbound call at startup |
| `base_url` | string | `"https://api.coinbase.com"` | Only used when `initial_products` is absent: the gateway fetches `/api/v3/brokerage/market/products` from here at construction time |
| `response_poll_ms` | int | `1` | How often the gateway's event loop checks for reports to complete in-flight HTTP requests. `1` is a uWS timer's granularity; raise it to trade latency for fewer wakeups |

Without `initial_products`, **`slick-sim` makes a live HTTP call to Coinbase during construction**.
If it fails, a warning is logged and the product list stays empty — which then causes every order to
fail validation with `INVALID_PRODUCT_ID`.

**`order_gateway.ws`**

| Key | Type | Default | Notes |
| --- | --- | --- | --- |
| `port` | int | `3001` | WebSocket listen port |
| `ping_interval` | int (seconds) | `30` | Heartbeat timer period; multiplied by 1000 internally |
| `pong_timeout` | int (seconds) | `60` | Disconnect a client that has not ponged within this window |
| `fee_rate` | number | *(none)* | Taker fee rate used for the display-only `total_fees` field. Set it to skip the startup call to Coinbase entirely |
| `base_url` | string | `"https://api.coinbase.com"` | Where the fee rate is read from when `fee_rate` is absent |

Without `fee_rate`, the order-entry gateway calls `CoinbaseRestClient::get_taker_fee_rate()` at
startup. The client also fetches the product list, and signing requires
`COINBASE_API_KEY`/`COINBASE_API_SECRET`. If the secret is unset, the gateway logs a warning, skips
the call and uses the default `0.0012`. A simulator without a live feed can therefore start without
credentials or network access, including in an air-gapped environment.

### `md_publisher`

| Key | Type | Default |
| --- | --- | --- |
| `port` | int | `5000` |

`WebsocketMarketDataPublisher` fixes the ping interval at 15 s and the pong timeout at 60 s.
Neither has a configuration key.

## Hyperliquid

```json
"hyperliquid": {
    "enabled": true,
    "order_gateway": {
        "port": 4002,
        "base_url": "https://api.hyperliquid.xyz",
        "default_wallet": "0x0000000000000000000000000000000000000001"
    },
    "md_publisher": {
        "port": 5001,
        "upstream_base_url": "https://api.hyperliquid.xyz"
    },
    "md_feeds": [
        { "type": "hyperliquid_live_ws",
          "base_url": "https://api.hyperliquid.xyz",
          "coins": ["ETH", "BTC"] }
    ]
}
```

### `order_gateway`

A single object — no `rest`/`ws` split.

| Key | Type | Default | Notes |
| --- | --- | --- | --- |
| `port` | int | `4003` | HTTP listen port serving `/exchange` and `/info`. The committed sample overrides it to **4002** |
| `base_url` | string | `"https://api.hyperliquid.xyz"` | Upstream host that `POST /info` requests are proxied to |
| `default_wallet` | string | `"0x00…01"` | Wallet address used as the user identity when a request carries none |

### `md_publisher`

| Key | Type | Default | Notes |
| --- | --- | --- | --- |
| `port` | int | `5001` | WebSocket listen port; also serves `POST /info` |
| `upstream_base_url` | string | `"https://api.hyperliquid.xyz"` | Upstream host for the `/info` proxy |

!!! note "`upstream_base_url`, not `base_url`"
    The publisher uses a different key name from the order gateway for the same concept. Setting
    `base_url` under `md_publisher` has no effect.

## Alpaca

Self-contained only: clients trade against each other, and an enabled `md_feeds` entry fails
startup. `config/alpaca_self_contained.json` is the full sample. See
[Integrating an Alpaca client](integration-alpaca.md).

```json
"alpaca": {
    "enabled": true,
    "self_match_prevention": "cancel_newest",
    "api_keys": { "alice": "alice-secret", "bob": "bob-secret" },
    "account": { "initial_cash": 100000 },
    "clock": { "is_open": true },
    "assets": [
        { "symbol": "AAPL", "name": "Apple Inc. Common Stock" },
        { "symbol": "BTC/USD", "min_order_size": "0.0001", "min_trade_increment": "0.00000001", "price_increment": "1" }
    ],
    "order_gateway": { "port": 4004 },
    "md_publisher": { "port": 5002 }
}
```

| Key | Type | Default | Notes |
| --- | --- | --- | --- |
| `api_keys` | object | *(none)* | Key id to secret. Without it any non-empty key id is accepted |
| `account.initial_cash` | number | `100000` | Each account's starting cash |
| `clock.is_open` | bool | `true` | What `GET /v2/clock` reports. Orders are accepted either way |
| `assets` | array | `[]` | The tradable assets, each listed from startup |
| `order_gateway.port` | int | `4004` | REST and the `/stream` account stream |
| `order_gateway.request_timeout_ms` | int | `5000` | How long REST waits for the engine before 408 |
| `md_publisher.port` | int | `5002` | Market-data WebSocket |

Each `assets` entry:

| Key | Default | Notes |
| --- | --- | --- |
| `symbol` | **required** | `AAPL`, `BTC/USD`. Also found without the slash |
| `class` | `crypto` with a `/`, else `us_equity` | |
| `id` | derived from the symbol | Stable across runs |
| `name` | the symbol | |
| `exchange` | `CRYPTO` or `NASDAQ` | |
| `tradable` | `true` | |
| `fractionable` | `true` | |
| `marginable`, `shortable`, `easy_to_borrow` | `true` for equities | Reported only |
| `min_order_size` | none | Decimal string |
| `min_trade_increment` | none | Decimal string, the qty step |
| `price_increment` | the sub-penny rule | Decimal string. The rule is 0.01 from $1, else 0.0001 |

A bad entry fails startup. So does an asset that a second `alpaca` instance also lists, because
symbols are process-wide.

## Complete annotated sample

The committed sample with every optional key spelled out. It also carries a disabled `alpaca` block,
omitted here: see [Alpaca](#alpaca). A disabled block is skipped before its adapter is looked up, so
it works in a build without that venue.

```json
{
    "log_level": "debug",

    "exchanges": {
        "coinbase": {
            "enabled": true,

            "request_queue_size":  16777216,
            "response_queue_size": 16777216,
            "md_queue_size":       16777216,

            "md_feeds": [
                { "type": "coinbase_live_ws" }
            ],

            "order_gateway": {
                "rest": {
                    "port": 4000,
                    "base_url": "https://api.coinbase.com"
                },
                "ws": {
                    "port": 4001,
                    "ping_interval": 30,
                    "pong_timeout": 60
                }
            },

            "md_publisher": { "port": 5000 }
        },

        "hyperliquid": {
            "enabled": true,

            "md_feeds": [
                {
                    "type": "hyperliquid_live_ws",
                    "base_url": "https://api.hyperliquid.xyz",
                    "coins": ["ETH", "BTC"]
                }
            ],

            "order_gateway": {
                "port": 4002,
                "base_url": "https://api.hyperliquid.xyz",
                "default_wallet": "0x0000000000000000000000000000000000000001"
            },

            "md_publisher": {
                "port": 5001,
                "upstream_base_url": "https://api.hyperliquid.xyz"
            }
        }
    }
}
```

## Ports at a glance

Defaults from the code differ from the sample; the sample's values are what you get if you use it
unchanged.

| Endpoint | Code default | Sample |
| --- | --- | --- |
| Coinbase REST order entry | 3000 | 4000 |
| Coinbase WebSocket order entry | 3001 | 4001 |
| Coinbase market data | 5000 | 5000 |
| Hyperliquid REST order entry (`/exchange`, `/info`) | 4003 | **4002** |
| Hyperliquid market data (+ `/info`) | 5001 | 5001 |
| Alpaca REST + account stream | 4004 | 4004 |
| Alpaca market data | 5002 | 5002 |
| [CLI](cli.md) | 17400 | *(off)* |

The out-of-tree CME venue's own sample puts its gateway on 4003. Its config layout is documented in
its repository.

## Outbound network calls

`slick-sim` makes the following outbound calls:

1. **Coinbase market data** — WebSocket, whenever a `coinbase_live_ws` feed is configured and a client
   subscribes.
2. **Coinbase product list** — one HTTPS GET at startup, unless `initial_products` is set.
3. **Coinbase taker fee rate** — the WebSocket order gateway calls
   `CoinbaseRestClient::get_taker_fee_rate()` in its constructor, an authenticated call to the real
   Coinbase API. Used only to compute the display-only `total_fees` field in execution reports.
4. **Coinbase transaction summary** — `GET /api/v3/brokerage/transaction_summary` is proxied straight
   through to `https://api.coinbase.com` (hard-coded, not configurable) with a freshly generated JWT.
5. **Hyperliquid `/info`** — every client `/info` request is relayed to `base_url` /
   `upstream_base_url`, so `hyperliquid-cpp` clients get real production metadata. Additionally, the
   Hyperliquid order gateway calls `info_.load_meta()` in its constructor to build the asset map.

Hyperliquid market data likewise runs over a live WebSocket to `base_url`.

## Logging

Not configurable beyond `log_level`. Destinations are fixed in `main.cpp`:

| Destination | When |
| --- | --- |
| `logs/slick-sim.log` | Always — and the `logs/` directory must already exist, or startup aborts |
| Console | Debug builds only (`#ifdef DEBUG`) |
| `logs/coinbase_data/` | Whenever a Coinbase feed is active — a raw capture of the upstream WebSocket stream |

The logger is initialised with a 65,535-entry queue and a 16 MiB buffer.
