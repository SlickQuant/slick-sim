# Integrating an Alpaca client

`slick-sim` serves Alpaca's trading API and market-data streams on two local ports:

| Endpoint | Sample port | Purpose |
| --- | --- | --- |
| REST + account stream | 4004 | `/v2/...` trading API, and `/stream` for trade updates |
| Market-data WebSocket | 5002 | `/v2/{feed}` for stocks, `/v1beta3/crypto/{loc}` for crypto |

The venue is self-contained. Clients trade against each other on the configured assets, and there is
no live feed yet: an enabled `md_feeds` entry fails startup. Stocks and crypto share one venue, as on
Alpaca. Start from `config/alpaca_self_contained.json`, and see [Configuration](configuration.md#alpaca)
for the keys.

Point a client's base URL at `http://127.0.0.1:4004`. With alpaca-cpp:

```cpp
alpaca::trading_client client({"alice", "alice-secret"}, "http://127.0.0.1:4004");
alpaca::stock_data_stream stocks({"alice", "alice-secret"}, "ws://127.0.0.1:5002/v2/iex");
```

alpaca-cpp hard-codes the URLs of `trade_update_stream` and `crypto_data_stream`. Subclass
`detail::stream_base` or `detail::data_stream_base` with a URL instead, as
`tests/integration/alpaca/alpaca_environment.hpp` does.

## Authentication

REST takes `APCA-API-KEY-ID` and `APCA-API-SECRET-KEY`. The key id is the user: orders, positions,
cash and trade updates are per key id. With `api_keys` configured the secret must match; without it
any non-empty key id is accepted. A key id longer than 36 characters, or a wrong secret, gets
`401 {"code":40110000,"message":"..."}`. Both streams authenticate with the same pair.

## REST

| Route | Notes |
| --- | --- |
| `POST /v2/orders` | See below |
| `GET /v2/orders` | `status` (`open`, `closed`, `all`), `limit` (50, max 500), `direction`, `symbols`, `side`, `after`, `until` |
| `GET /v2/orders/{id}` | Only the caller's own orders, else 404 |
| `GET /v2/orders:by_client_order_id` | `?client_order_id=` |
| `PATCH /v2/orders/{id}` | `qty` and `limit_price`, under the submit rules. Amended in place: the order keeps its id |
| `DELETE /v2/orders/{id}` | 204. 404 if unknown, 422 if already closed |
| `DELETE /v2/orders` | 207 `[{"id","status"}]`, one entry per open order |
| `GET /v2/positions` and `GET /v2/positions/{symbol}` | 404 `position does not exist` when flat |
| `DELETE /v2/positions/{symbol}` | `?qty=` or `?percentage=`. A market order for the opposite side. 403 for more than is held |
| `DELETE /v2/positions` | `?cancel_orders=true` cancels open orders first. 207 `[{"symbol","status","body"}]` |
| `GET /v2/account` | Cash starts at `account.initial_cash` and moves with fills. Equity marks positions at each symbol's last trade |
| `GET /v2/assets` and `GET /v2/assets/{symbol}` | Every configured asset is active. `asset_class` filters |
| `GET /v2/clock` | `is_open` comes from config. `next_open` and `next_close` are the next weekday's 13:30Z and 20:00Z |
| `GET /v2/calendar` | Every weekday in `start`..`end`, 09:30 to 16:00. No holidays |

Symbols take either form: `BTC/USD` or `BTCUSD`. Alpaca's clients don't encode the slash in a path,
so `/v2/assets/BTC/USD` works. An asset id works anywhere a symbol does.

### `POST /v2/orders`

- `type` is `market` or `limit`. `stop`, `stop_limit`, `trailing_stop`, any `order_class` but
  `simple`, `opg`, `cls` and `notional` get 422.
- `time_in_force` is `day`, `gtc`, `ioc` or `fok`. Crypto takes `gtc` or `ioc` only, and fractional
  equity orders must be `day`.
- `qty` must meet the asset's `min_order_size` and `min_trade_increment`. `limit_price` must sit on
  `price_increment`, or on the equity sub-penny rule (0.01 from $1, else 0.0001) when that is unset.
- `client_order_id` is at most 36 characters and unique per account. One is generated when missing.
- The reply comes after the engine accepts the order, with status `new`. A market order answers
  before its fills, which arrive on `/stream`.
- With `self_match_prevention` set, an order that would trade against the same account's resting
  order gets 403 `potential wash trade detected`. It is kept as `rejected`, with a `rejected` trade
  update.

### Errors

Bodies are `{"code":int,"message":str}`.

| Status | When |
| --- | --- |
| 400 | Body isn't JSON, or is over 64 KiB |
| 401 | Bad key id or secret |
| 403 | Wash trade, or closing more than is held |
| 404 | Unknown order, asset, position or route |
| 408 | The engine didn't answer within `order_gateway.request_timeout_ms` (5000) |
| 422 | Any other rejected request |

Nothing answers 5xx. alpaca-cpp retries 5xx, and a retried submit would place the order twice.

## Account stream

`ws://127.0.0.1:4004/stream`, the same port as REST.

1. Send `{"action":"auth","key":"alice","secret":"alice-secret"}`. The reply is
   `{"stream":"authorization","data":{"status":"authorized","action":"authenticate"}}`, or status
   `unauthorized`.
2. Send `{"action":"listen","data":{"streams":["trade_updates"]}}`. The reply is
   `{"stream":"listening","data":{"streams":["trade_updates"]}}`.

Each update is `{"stream":"trade_updates","data":{...}}` with `event`, `execution_id`, `timestamp` and
the full `order`. Fills add `price`, `qty` and the signed `position_qty`. Events are `pending_new`,
`new`, `partial_fill`, `fill`, `canceled`, `pending_cancel`, `replaced`, `pending_replace`, `rejected`,
`expired`, `order_cancel_rejected` and `order_replace_rejected`. An account receives only its own.

## Market data

`ws://127.0.0.1:5002/v2/{feed}` streams stocks for any feed name (`iex`, `sip`, `test`, ...), and
`ws://127.0.0.1:5002/v1beta3/crypto/{loc}` streams crypto.

- On connect: `[{"T":"success","msg":"connected"}]`. After `{"action":"auth","key","secret"}`:
  `[{"T":"success","msg":"authenticated"}]`, or `[{"T":"error","code":402,"msg":"auth failed"}]`.
- Subscribe with `{"action":"subscribe","trades":[...],"quotes":[...],"orderbooks":[...]}`. `"*"`
  means every configured asset of the stream's class. `orderbooks` on the stock stream gets error 410.
  Other channels (`bars` and so on) are echoed back but never fed.
- Each request is answered with `{"T":"subscription",...}`, the socket's full set.

| Message | Sent |
| --- | --- |
| `q` quote | The current top of book on subscribe, then on each change |
| `t` trade | Each fill after the subscription |
| `o` orderbook | Crypto only. The whole book with `"r":true` on subscribe, then changed levels at their new size. Size 0 removes a level |

```json
{"T":"q","S":"AAPL","bp":100,"bs":5,"ap":100.5,"as":0.25,"bx":"V","ax":"V","c":["R"],"z":"C","t":"2026-12-04T14:30:00.500000000Z"}
{"T":"t","S":"BTC/USD","i":7,"p":100.5,"s":0.25,"tks":"S","t":"2026-12-04T14:30:00.500000000Z"}
{"T":"o","S":"BTC/USD","t":"2026-12-04T14:30:00.500000000Z","b":[{"p":99,"s":4}],"a":[{"p":101,"s":0}]}
```

## End-to-end example

```bash
mkdir -p logs
slick-sim config/alpaca_self_contained.json

# alice offers 10 AAPL at 190
curl -H "APCA-API-KEY-ID: alice" -H "APCA-API-SECRET-KEY: alice-secret" \
     -X POST http://127.0.0.1:4004/v2/orders \
     -d '{"symbol":"AAPL","qty":"10","side":"sell","type":"limit","time_in_force":"gtc","limit_price":"190"}'

# bob lifts 4 of them
curl -H "APCA-API-KEY-ID: bob" -H "APCA-API-SECRET-KEY: bob-secret" \
     -X POST http://127.0.0.1:4004/v2/orders \
     -d '{"symbol":"AAPL","qty":"4","side":"buy","type":"market","time_in_force":"day"}'

# bob holds 4 at 190, and his cash is 760 lower
curl -H "APCA-API-KEY-ID: bob" -H "APCA-API-SECRET-KEY: bob-secret" http://127.0.0.1:4004/v2/positions
curl -H "APCA-API-KEY-ID: bob" -H "APCA-API-SECRET-KEY: bob-secret" http://127.0.0.1:4004/v2/account
```

See [Known gaps](known-gaps.md#alpaca-differs-from-the-real-venue) for what behaves differently from Alpaca.
