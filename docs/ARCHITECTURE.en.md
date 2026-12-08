# ARCHITECTURE - ᴇɴ

This document describes how the proxy is organized, how a request flows through it and the design decisions behind it.

- [How to run](README.md)
- [Versão em português](ARCHITECTURE.pt-br.md)

## 1. Overview

The proxy is a single C++17 process with fully asynchronous I/O on Boost.Asio. It accepts HTTP/1.1 client connections, forwards requests to origin servers, stores responses in an in-memory cache following RFC 9111, and opens TCP tunnels for `CONNECT` (HTTPS).

```mermaid
flowchart LR
    C[Client<br/>curl / browser] -- HTTP/1.1 --> S

    subgraph Proxy [http_proxy]
        A[Server<br/>acceptor] --> S[Session<br/>one per connection]
        S <--> HC[(HttpCache<br/>LRU + RFC 9111)]
        S --> U[UpstreamExchange]
        S --> T[Tunnel]
    end

    U -- HTTP/1.1 --> O[Origin server]
    T -- TCP bytes --> O2[HTTPS server]
```

## 2. Layers and modules

The code lives in `src/`, split into layers that only depend on the layers below them:

```
main.cpp          CLI, io_context, thread pool, signals
   │
proxy/            networking: accept, sessions, upstream, tunnels, timeouts
   │
cache/            caching policy (RFC 9111) and LRU
   │
http/             messages, parser, URLs, dates (no I/O)
   │
util/             strings, base64, logger
```

| Module | Files | Responsibility |
| --- | --- | --- |
| `util` | `strings.hpp`, `logger.*` | string helpers (trim, case-insensitive compare, integer parsing) and a thread-safe logger with `LOG_*` macros that only evaluate their expression when the level is enabled |
| | `base64.hpp` | strict base64 decoding/encoding for `Basic` credentials |
| `http` | `message.*` | `Headers` (ordered, case-insensitive lookup, duplicates kept), `Request`, `Response`, serialization, hop-by-hop header removal |
| | `parser.*` | incremental HTTP/1.1 parser (RFC 9112) for requests and responses |
| | `url.*` | parsing of absolute `http://` URLs and CONNECT `host:port`, normalization, relative reference resolution |
| | `date.*` | HTTP date parsing/formatting (IMF-fixdate, RFC 850, asctime) |
| `cache` | `lru_cache.hpp` | generic `LruCache<K,V>` bounded by total cost, O(1) |
| | `cache_control.*` | `Cache-Control` directive parsing |
| | `http_cache.*` | `HttpCache`: storability, freshness, age, revalidation, `Vary` |
| `proxy` | `config.*` | `Config` and command-line parsing |
| | `access.*` | `AccessPolicy`: destination host allowlist and non-public address filtering; `ClientPolicy` and `IpNetwork`: client allowlist (CIDR) and per-client connection limit |
| | `auth.*` | `Credentials`: `user:password` file loading and constant-time `Basic` checks |
| | `server.*` | `Server` (acceptor, client admission, `403`/`503` rejections, accept backoff), `ProxyContext` (shared state) and `ConnectionSlot` (one admitted connection) |
| | `session.*` | `Session`: lifecycle of one client connection |
| | `upstream.*` | `UpstreamExchange`: one streamed request/response exchange with the origin |
| | `upstream_pool.*` | `UpstreamPool`: idle keep-alive connections to origins, shared by all sessions |
| | `tunnel.*` | `Tunnel`: bidirectional byte relay for CONNECT |
| | `deadline.hpp` | `Deadline`: inactivity watchdog on a `steady_timer` |

CMake builds everything except `main.cpp` into the static library `proxy_core`; both the `http_proxy` executable and the `proxy_tests` binary link against it.

## 3. Concurrency model

```mermaid
flowchart TB
    subgraph io_context
        direction LR
        T1[thread 1] & T2[thread 2] & TN[thread N] --> Q[(handler queue)]
    end
    Q --> SA[session A strand]
    Q --> SB[session B strand]
    Q --> SC[session C strand]
    SA & SB & SC --> M{{mutex}} --> HC[(HttpCache)]
```

- **One `io_context`, N threads.** `main.cpp` creates a pool (default: one thread per CPU) where every thread calls `io.run()` and picks up whichever handler is ready.
- **One strand per connection.** `Server` accepts each socket already bound to `make_strand(io)`. Every handler of a `Session`, and of its `UpstreamExchange`, `Tunnel` and `Deadline`s, runs serialized on that strand. Session state therefore **needs no locks**, while different sessions run in parallel.
- **Minimal shared state.** What all sessions share lives in `ProxyContext`:
  - `Config` (read-only after startup);
  - `HttpCache`, internally guarded by a `std::mutex`;
  - `UpstreamPool`, idle origin connections, guarded by its own mutex;
  - the per-client connection counts (`--max-connections-per-client`), behind a mutex;
  - `ProxyStats`, `std::atomic` counters.
- **Immutable entries.** The cache stores `std::shared_ptr<const CacheEntry>`. A session holding an entry can keep using it outside the lock even if another thread replaces or evicts it.
- **Lifetime via `shared_from_this`.** `Session`, `UpstreamExchange` and `Tunnel` are kept alive by their pending asynchronous operations, which capture a `shared_ptr`. When the last operation completes, the object is destroyed.

## 4. Admission of a connection

`Server::admit` decides, before any byte is read, whether an accepted socket gets a `Session`:

1. the client address (IPv4-mapped IPv6 normalized to IPv4) must match `--allow-clients`, otherwise `403`;
2. a global slot must be free (`--max-connections`), otherwise `503`;
3. with `--max-connections-per-client`, the client must be below its limit, otherwise `503`.

Rejections are written by a small `Rejection` object that waits for the client to close (or for 1 s) so the answer is not destroyed by a TCP reset; at most 64 are in progress, further connections are closed right away. An admitted connection is represented by a `ConnectionSlot` whose destructor releases the global and per-client counts. The `Session` owns it and, when the connection becomes a CONNECT tunnel, hands it to the `Tunnel`, so a tunnel keeps counting against both limits until it closes.

## 5. Request lifecycle

```mermaid
sequenceDiagram
    participant C as Client
    participant S as Session
    participant H as HttpCache
    participant U as UpstreamExchange
    participant O as Origin

    C->>S: GET http://host/path HTTP/1.1
    S->>S: RequestParser.feed()
    S->>H: lookup(key, req)
    alt Fresh
        H-->>S: entry
        S-->>C: 200 + Age, X-Cache: HIT
    else NeedsValidation (stale or no-cache)
        H-->>S: stale entry
        S->>U: GET /path + If-None-Match / If-Modified-Since
        U->>O: pooled or new connection
        O-->>U: 304 Not Modified
        U-->>S: response
        S->>H: refresh()
        S-->>C: 200, X-Cache: REVALIDATED
    else Miss
        S->>U: GET /path
        U->>O: request
        O-->>U: 200 OK
        U-->>S: headers, then body pieces
        S->>H: store() if storable
        S-->>C: 200, X-Cache: MISS (streamed)
    end
```

Step by step inside `Session`:

1. **Reading** (`do_read` / `on_read`): bytes go into `pending_`, and the parser only consumes what belongs to the current message. The rest is kept for the next request (pipelining) or for the tunnel. A separate `Deadline` (`--header-timeout`) runs from the connection, or from the first byte of each later request, until the header section is complete: partial headers get `408`, a connection that sent nothing is closed.
2. **`Expect: 100-continue`**: once headers arrive with that token, the session answers `100 Continue` itself and strips the header before forwarding.
3. **Dispatch** (`handle_request`):
   - with `--auth-file`, every request except origin-form ones (CONNECT included) must carry valid `Proxy-Authorization: Basic` credentials, otherwise `407` with `Proxy-Authenticate`;
   - `CONNECT` → `handle_connect`;
   - origin-form target (`/...`) → `handle_local` (only `GET /__proxy/stats`, subject to `--stats`: `404` when off, `401` with `WWW-Authenticate` when credentials are required and missing);
   - scheme other than `http` → `400`;
   - `Via` header containing the proxy's token → `508` (loop);
   - non-conditional `GET` with the cache enabled → `HttpCache` lookup.
4. **Forwarding** (`forward`): builds the upstream request in origin-form, removes hop-by-hop headers and `Expect`, rewrites `Host`, adds validators when revalidating, and appends `Via`. `Connection: close` is only sent when the pool is disabled (`--pool-size 0`); otherwise the connection may return to `UpstreamPool` after the exchange.
5. **Upstream response** (`on_upstream`):
   - `304` to a revalidation → `HttpCache::refresh` merges the headers and the updated entry is served;
   - `GET` → `HttpCache::store` (if policy allows; otherwise a stale entry is invalidated);
   - unsafe method (`POST`, `PUT`, `DELETE`, ...) with status `< 400` → invalidates the target URI and same-origin `Location`/`Content-Location` URIs.
6. **Writing**: a streamed origin response is relayed piece by piece (one client write per piece, so a slow client slows the origin down), re-chunked when its length is unknown. Complete responses (cache hits, errors, statistics) go through `send_response`, which removes hop-by-hop headers (except on responses the proxy generated itself, such as `407`), frames them with `Content-Length`, adds `Via`, `X-Cache` and `Connection`, logs the access line and writes the body in 64 KiB blocks; every block extends the idle timeout, so a client that keeps reading gets the whole response and one that stops reading is cut off.
7. **Keep-alive**: if the client wants to keep the connection, `on_write` calls `process()` again, which may already have another request in `pending_`.
8. **Watching the client while busy**: while the origin is answering (or a response is being written), the session keeps one read outstanding on the client socket. Bytes that arrive are only buffered (up to 64 KiB) for the next pipelined request; EOF or an error means the client left, so the upstream exchange is cancelled and counted in `client_aborts`. If a CONNECT follows a pipelined request while that read is still outstanding, `start_tunnel` cancels it and hands the socket to the `Tunnel` only after the read has completed, so no bytes are lost.

### CONNECT

```mermaid
sequenceDiagram
    participant C as Client
    participant S as Session
    participant T as Tunnel
    participant O as Origin

    C->>S: CONNECT host:443
    S->>S: port in --connect-ports?
    S->>O: resolve + connect
    S-->>C: 200 Connection Established
    S->>T: hands over both sockets + pending bytes
    loop until both sides finish or idle timeout
        C->>T: bytes (TLS)
        T->>O: bytes
        O->>T: bytes
        T->>C: bytes
    end
```

After `200 Connection Established`, the `Session` marks itself finished and hands both sockets to a `Tunnel`. The tunnel copies bytes in both directions through 16 KiB buffers. When one side sends EOF, the tunnel calls `shutdown(send)` on the other (half-close) and keeps relaying the remaining direction until it ends too. The traffic is encrypted and never cached.

## 6. HTTP parser

`http::ParserBase` is an incremental state machine shared by `RequestParser` and `ResponseParser`:

```
StartLine → Header → ┬─ (no body) ───────────────────────────→ Done
                     ├─ FixedBody (Content-Length) ──────────→ Done
                     ├─ ChunkSize ⇄ ChunkData → ChunkDataEnd
                     │       └─ (chunk 0) → Trailer ─────────→ Done
                     └─ UntilClose (responses) ─ finish() ───→ Done
```

- `feed(data)` returns how many bytes it consumed; the caller keeps the rest.
- Chunked bodies are decoded, so the final message no longer depends on `Transfer-Encoding`.
- Request smuggling protection: `Transfer-Encoding` overrides `Content-Length`, which is dropped; an invalid or inconsistent `Content-Length` is an error, and so is an unknown transfer coding in a request.
- `ResponseParser` knows the request method: responses to `HEAD`, and `1xx`, `204` and `304` responses, have no body; interim `1xx` responses are discarded.
- Limits (`ParserLimits`): 64 KiB for the start line plus headers, 100 header fields, and request bodies up to `--max-body` (8 MiB by default). Response bodies are parsed in streaming mode, so their size is not limited; only the copy kept for the cache is bounded by `--max-object`.

## 7. Cache

### Structure

`HttpCache` combines an `LruCache<std::string, EntryPtr>` with the RFC 9111 policy. The key is the normalized absolute URL (`http::Url::to_string()`). Each entry's cost is the approximate byte size of its headers plus body. `LruCache` uses a `std::list` (recency order) and a `std::unordered_map` pointing into it, giving O(1) `get`/`put`; when over capacity it evicts the least recently used entries.

### What can be stored (`is_storable`)

A response is stored only if:

- the request is a `GET` without `Cache-Control: no-store`;
- the status is not `1xx`, `206` or `304`;
- the response has neither `no-store` nor `private`;
- requests with `Authorization` only when the response has `public`, `s-maxage` or `must-revalidate`;
- `Vary: *` is never stored;
- responses with `Set-Cookie` only with `public`;
- there is explicit freshness information (`max-age`, `s-maxage`, `Expires`) **or** the status is cacheable by default and validators exist (`ETag`/`Last-Modified`);
- the size does not exceed `--max-object`.

### Freshness and age

- **Freshness lifetime** (`freshness_lifetime`): `s-maxage` > `max-age` > `Expires − Date` > heuristic of 10% of `Date − Last-Modified`, capped at 24 h.
- **Age** (`current_age`): follows RFC 9111 §4.2.3, combining the received `Age` header, the difference between `Date` and the response time, and how long the entry has been cached.
- **Request directives**: `no-cache` and `Pragma: no-cache` force revalidation; `max-age` and `min-fresh` narrow freshness; `max-stale` allows serving stale content unless the response has `must-revalidate`, `proxy-revalidate` or `s-maxage`; `only-if-cached` returns `504` on a miss.

### Revalidation

When `lookup` returns `NeedsValidation`, the session sends `If-None-Match` (from `ETag`) and/or `If-Modified-Since` (from `Last-Modified`). A `304` is merged into the stored entry by `refresh` (RFC 9111 §4.3.4), which updates the headers and recomputes age and freshness. Any other status replaces or invalidates the entry. Requests that are already conditional from the client are simply forwarded.

### `Vary`

The entry stores the request header values named by `Vary`. A lookup only matches when the new request has the same values; otherwise it counts as a miss.

## 8. Timeouts

Every timeout uses `Deadline`, a watchdog with a single `steady_timer` per owner. Instead of cancelling and re-arming the timer on every I/O completion, the owner only calls `extend()` to push the deadline forward; when the timer fires it compares the clock with the current deadline and either expires or waits again. The timer state lives in a shared block captured by the handler, so the owner can be destroyed while a cancelled wait is still queued.

| Where | Timeout | Default | On expiry |
| --- | --- | --- | --- |
| `Session` | `--idle-timeout` | 60 s | closes the idle client connection; suspended while the origin is answering, extended by every block written |
| `Session` | `--header-timeout` | 15 s | `408` for a partial header section; closes a connection that sent nothing |
| `UpstreamExchange` | `--timeout` | 30 s | absolute limit until the response headers, plus inactivity limit while waiting for origin data; the client gets `504` (or the response is cut if it already started) |
| `UpstreamPool` | `--pool-idle-timeout` | 15 s | closes an idle pooled origin connection |
| `Session` (shutdown) | `--timeout` | 30 s | after SIGINT/SIGTERM, cuts a response still being streamed or written |
| `Session` (CONNECT) | `--timeout` | 30 s | bounds tunnel resolve + connect |
| `Tunnel` | `--tunnel-timeout` | 300 s | closes both sides of an idle tunnel |

## 9. Design decisions and limitations

- **Memory-only cache.** Contents are lost on restart.
- **Optional, simple access control.** Authentication (`--auth-file`) uses HTTP Basic over the unencrypted client connection, with a single static credentials file read at startup; client restrictions are by IP address. All of it is off by default, which is why the proxy listens on `127.0.0.1` by default.
- **End-of-input from the client while a request is in progress is treated as an abort**, like Squid's default `half_closed_clients off`. Clients that half-close after sending a request do not get the response.
- **No TLS interception.** HTTPS is only tunnelled, never cached.
- **HTTP/1.x only.** No HTTP/2 or HTTP/3.

Possible next steps: on-disk cache, `stale-while-revalidate`, hashed passwords and reloading the credentials file, TLS on the client side, and Prometheus-style metrics.

## Upstream deadlines

Each upstream exchange is protected by two independent deadlines configured by `--timeout`: an absolute deadline that starts before DNS resolution, is never extended and stops once the response headers arrive, and an inactivity deadline that is refreshed only when a phase completes or response bytes arrive. An origin that trickles its headers cannot keep an exchange alive beyond the absolute deadline; a body that keeps making progress may take longer, but a body that stalls for `--timeout` is cut off.

by caiothedev<br />
#architecture