# HTTP CACHING PROXY SERVER - ᴇɴ

An HTTP proxy server with a caching system, developed in C++ as a study project, focusing on network programming, TCP socket communication, concurrency, and the handling of HTTP requests.

## Objectives

- Develop an HTTP caching proxy server in C++ capable of processing GET, POST, and CONNECT requests.
- Utilize TCP socket programming based on the Boost library for sending and receiving packets, and handle simultaneous requests from various sources through multithreading.
- Gain an understanding of the fundamentals of the HTTP/1.1 and TCP/IP protocols.

## Stack

- **C++17**
- **Boost.Asio**: asynchronous TCP I/O, with one `io_context` run by a thread pool and one *strand* per connection
- **CMake** (≥ 3.16)
- **Catch2 v3**: unit tests, fetched automatically by CMake

## Features

- **GET / POST / PUT / DELETE / ...**: absolute-form requests (`GET http://host/path HTTP/1.1`) are forwarded to the origin in origin form
- **CONNECT**: bidirectional TCP tunnel (HTTPS) with half-close and an idle timeout; allowed ports are configurable (default 443)
- **Streamed responses with backpressure**: the body is relayed to the client while it arrives, one piece per client write, so responses of any size pass through in bounded memory and the first bytes reach the client immediately; `chunked` and close-delimited bodies are re-chunked for HTTP/1.1 clients
- **Keep-alive pool to origins**: idle upstream connections are reused (`--pool-size`, `--pool-idle-timeout`); only idempotent requests use a pooled connection, and are retried once on a fresh connection if the origin closed it meanwhile
- **Zero-copy cache hits**: cached bodies are written straight from the cache entry with scatter/gather I/O
- **Hand-written incremental HTTP/1.1 parser**: `Content-Length`, chunked encoding, read-until-close bodies, interim 1xx responses, pipelining, strict CRLF/header validation, size limits
- Transfer coding support is intentionally limited to a single `chunked` coding; unsupported or ambiguous `Transfer-Encoding` combinations are rejected
- `Expect` supports only `100-continue`; other expectations receive `417 Expectation Failed`
- HTTP protocol upgrades (`101 Switching Protocols` / `Upgrade`) are not supported and are rejected explicitly
- `205 Reset Content` responses are validated as bodyless and framed with `Content-Length: 0`
- **In-memory cache (RFC 9111)**:
  - Byte-bounded LRU with a per-object size limit
  - `Cache-Control` (`max-age`, `s-maxage`, `no-store`, `no-cache`, `private`, `public`, `must-revalidate`, `max-stale`, `min-fresh`, `only-if-cached`), `Expires`, `Pragma: no-cache`
  - Age calculation and heuristic freshness from `Last-Modified`
  - Revalidation with `If-None-Match` / `If-Modified-Since` and `304 Not Modified` merging
  - `Vary` support; invalidation after successful POST/PUT/DELETE
  - Stale responses are served when the origin is unreachable or answers 5xx (RFC 9111 §4.2.4/§4.3.3), unless `must-revalidate`/`no-cache` forbid it; bounded by `--max-stale-on-error`
  - `HEAD` requests are answered from fresh cached `GET` responses
  - `X-Cache: HIT | MISS | REVALIDATED | STALE` response header
- Client keep-alive, `Expect: 100-continue`, hop-by-hop header removal, `Via`, loop detection
- Bounded simultaneous client connections (including CONNECT tunnels) and per-message body size, with a 128 MiB aggregate in-flight body budget; clients over the limit get `503 Service Unavailable` with `Retry-After`
- Destination access policy: host allowlist (`--allow-hosts`, with `*.example.com` wildcards) and optional refusal of loopback/private/link-local addresses after DNS resolution (`--block-private`), for both forwarding and CONNECT
- Client access control: address/network allowlist (`--allow-clients`, e.g. `10.0.0.0/8,::1`; other clients get `403`) and a per-client connection limit (`--max-connections-per-client`, `503` above it)
- **Proxy authentication**: `Proxy-Authorization: Basic` checked against a `user:password` file (`--auth-file`); missing or wrong credentials get `407 Proxy Authentication Required`, for forwarding and CONNECT alike
- Request header timeout (`--header-timeout`): a client trickling its headers (slowloris) gets `408` and a connection that sends nothing is closed, so idle sockets cannot hold the connection slots
- Large responses (cache hits included) are written in 64 KiB blocks, so a slow client that keeps reading is not cut off by the idle timeout, while one that stops reading is
- A client that disconnects while the origin is still answering cancels the upstream exchange
- Accept errors such as `EMFILE` are retried with exponential backoff instead of spinning
- Separate absolute-duration and inactivity deadlines for upstream exchanges, plus idle-client and tunnel timeouts
- Graceful SIGINT/SIGTERM shutdown: stop accepting new clients, finish in-flight HTTP responses, and close active CONNECT tunnels
- Statistics endpoint: `GET /__proxy/stats` (JSON), public, disabled or password protected (`--stats on|off|auth`; protected by default when `--auth-file` is set)

## Build

Dependencies (Ubuntu/Debian):

```bash
sudo apt install build-essential cmake libboost-dev
```

Build and run the tests:

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
scripts/smoke_test.sh build/http_proxy         # end-to-end test
scripts/integration_test.sh build/http_proxy   # revalidation, Vary, CONNECT, timeouts, auth...
```

AddressSanitizer/UBSan build (recommended while developing):

```bash
cmake -S . -B build-asan -DPROXY_ENABLE_SANITIZERS=ON
cmake --build build-asan -j
```

## Usage

```bash
./build/http_proxy --port 8080 --threads 4 --cache-size 128
```

```bash
# first request: X-Cache: MISS; second: X-Cache: HIT
curl -x http://127.0.0.1:8080 -i http://example.com/

# HTTPS goes through a CONNECT tunnel (not cached)
curl -x http://127.0.0.1:8080 https://example.com/

# statistics
curl http://127.0.0.1:8080/__proxy/stats
```

With authentication and client restrictions:

```bash
printf 'alice:s3cret\n' > users.txt
./build/http_proxy --listen 0.0.0.0 --auth-file users.txt \
  --allow-clients 192.168.0.0/16,127.0.0.1 --max-connections-per-client 4 --block-private

curl -x http://127.0.0.1:8080 -U alice:s3cret http://example.com/   # proxy credentials
curl -u alice:s3cret http://127.0.0.1:8080/__proxy/stats            # protected statistics
```

Run `./build/http_proxy --help` for all options. The proxy listens on `127.0.0.1` by default. Be careful with `--listen 0.0.0.0`: anyone on the network could use an open proxy. When exposing it, require credentials (`--auth-file`), restrict clients (`--allow-clients`) and destinations (`--allow-hosts`, `--block-private`), and add firewall rules. Basic credentials travel unencrypted between client and proxy, so use them only on trusted networks.

## Architecture

```
src/
├── main.cpp              # CLI, io_context + thread pool, signals
├── util/                 # strings, base64, thread-safe logger
├── http/                 # messages, incremental parser, URLs, HTTP dates
├── cache/                # LruCache<K,V>, Cache-Control, RFC 9111 policy (HttpCache)
└── proxy/
    ├── config            # command-line options
    ├── access            # destination and client policies (hosts, private addresses, networks)
    ├── auth              # Basic credentials (--auth-file)
    ├── server            # acceptor, connection limits; each connection gets its own strand
    ├── session           # lifecycle of one client connection
    ├── upstream          # one request/response exchange with the origin
    ├── upstream_pool     # idle keep-alive connections to origins
    ├── tunnel            # CONNECT byte relay
    └── deadline.hpp      # steady_timer based timeout watchdog
tests/                    # Catch2 unit tests and in-process proxy integration tests
```

Request flow: `Session` reads and parses → looks up `HttpCache` → *hit*: answer directly; *stale*: send a conditional request; *miss*: `UpstreamExchange` takes a pooled connection or connects to the origin → the headers and the first body bytes are sent to the client right away and the rest is relayed piece by piece (a copy is kept for the cache while it fits `--max-object`) → the response is stored if policy allows.

`HttpCache` is shared across threads behind a mutex. All other state belongs to a single session, whose handlers run serialized on its strand.

## Documentation

- [How to build, run and test](docs/README.md): prerequisites, CMake and CLI options, usage examples, error codes and troubleshooting
- [Architecture](docs/ARCHITECTURE.en.md): layers, concurrency model, request lifecycle, parser, caching policy and timeouts
- [Contributing](CONTRIBUTING.md): code standards, tests, commits and pull requests

[CI](.github/workflows/ci.yml) builds with GCC and Clang (Release, and Debug with ASan/UBSan), checks the formatting of changed lines with `clang-format`, then runs the unit tests, the smoke test and the integration test on every push to `main` and every pull request.

by caiothedev<br />
#http #server #c++ #proxy #cache