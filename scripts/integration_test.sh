#!/usr/bin/env bash
# Integration tests for 304 revalidation, unsafe-method invalidation, Vary,
# Expect: 100-continue, client keep-alive, and CONNECT tunnelling.
set -euo pipefail
PROXY_BIN="${1:-./build/http_proxy}"
PROXY_PORT="${PROXY_PORT:-18180}"
ORIGIN_PORT="${ORIGIN_PORT:-18181}"
ECHO_PORT="${ECHO_PORT:-18443}"
NOCACHE_PROXY_PORT="${NOCACHE_PROXY_PORT:-18182}"
PROXY="http://127.0.0.1:${PROXY_PORT}"
ORIGIN="http://127.0.0.1:${ORIGIN_PORT}"
WORK_DIR="$(mktemp -d)"
SERVER_PID=""
PROXY_PID=""
NOCACHE_PROXY_PID=""
EXTRA_PIDS=()
cleanup() {
    for pid in "${EXTRA_PIDS[@]}"; do kill "$pid" 2>/dev/null || true; done
    [[ -z "$PROXY_PID" ]] || kill "$PROXY_PID" 2>/dev/null || true
    [[ -z "$NOCACHE_PROXY_PID" ]] || kill "$NOCACHE_PROXY_PID" 2>/dev/null || true
    [[ -z "$SERVER_PID" ]] || kill "$SERVER_PID" 2>/dev/null || true
    wait 2>/dev/null || true
    rm -rf "$WORK_DIR"
}
trap cleanup EXIT
fail() {
    echo "FAIL: $*" >&2
    [[ ! -f "$WORK_DIR/proxy.log" ]] || cat "$WORK_DIR/proxy.log" >&2
    [[ ! -f "$WORK_DIR/origin.log" ]] || cat "$WORK_DIR/origin.log" >&2
    exit 1
}
[[ -x "$PROXY_BIN" ]] || { echo "proxy binary not found: $PROXY_BIN" >&2; exit 2; }
command -v curl >/dev/null
command -v python3 >/dev/null

cat > "$WORK_DIR/server.py" <<'PY'
import http.server
import socketserver
import sys
import threading
import time

origin_port, echo_port = map(int, sys.argv[1:3])
state = {"resource": 1}

class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    def log_message(self, fmt, *args):
        print(fmt % args, flush=True)
    def send_body(self, status, body=b"", headers=()):
        self.send_response(status)
        self.send_header("Date", self.date_time_string())
        for name, value in headers:
            self.send_header(name, value)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if body:
            self.wfile.write(body)
    def do_GET(self):
        if self.path == "/revalidate":
            headers = [("Cache-Control", "no-cache, max-age=0"), ("ETag", '"v1"')]
            if self.headers.get("If-None-Match") == '"v1"':
                self.send_body(304, headers=headers)
            else:
                self.send_body(200, b"cached-revalidation-body", headers)
        elif self.path == "/invalidate":
            self.send_body(200, f"version-{state['resource']}".encode(), [("Cache-Control", "max-age=600")])
        elif self.path == "/vary":
            language = self.headers.get("Accept-Language", "")
            self.send_body(200, language.encode(), [("Cache-Control", "max-age=600"), ("Vary", "Accept-Language")])
        elif self.path == "/slow-drip":
            self.send_response(200)
            self.send_header("Date", self.date_time_string())
            self.send_header("Cache-Control", "no-store")
            self.send_header("Content-Length", "8")
            self.end_headers()
            try:
                for byte in b"12345678":
                    self.wfile.write(bytes([byte]))
                    self.wfile.flush()
                    time.sleep(0.5)
            except (BrokenPipeError, ConnectionResetError):
                pass
        elif self.path == "/slow-headers":
            try:
                self.wfile.write(b"HTTP/1.1 200 OK\r\nX-Slow: ")
                for byte in b"abcdefghij":
                    self.wfile.write(bytes([byte]))
                    self.wfile.flush()
                    time.sleep(0.5)
                self.wfile.write(b"\r\nContent-Length: 0\r\n\r\n")
            except (BrokenPipeError, ConnectionResetError):
                pass
            self.close_connection = True
        elif self.path == "/stall":
            self.send_response(200)
            self.send_header("Cache-Control", "no-store")
            self.send_header("Content-Length", "10")
            self.end_headers()
            try:
                self.wfile.write(b"12345")
                self.wfile.flush()
                time.sleep(5)
                self.wfile.write(b"67890")
            except (BrokenPipeError, ConnectionResetError):
                pass
        elif self.path == "/large-cacheable":
            body = bytes(range(256)) * (7 * 4096)  # 7 MiB, fits --max-object 8
            self.send_body(200, body, [("Cache-Control", "max-age=600")])
        elif self.path.startswith("/big"):
            size = 24 * 1024 * 1024
            block = bytes(range(256)) * 4096
            self.send_response(200)
            self.send_header("Cache-Control", "no-store")
            self.send_header("Content-Length", str(size))
            self.end_headers()
            sent = 0
            while sent < size:
                part = block[: size - sent]
                self.wfile.write(part)
                sent += len(part)
        else:
            self.send_body(404, b"not found")
    def do_POST(self):
        body = self.rfile.read(int(self.headers.get("Content-Length", "0")))
        if self.path == "/invalidate":
            state["resource"] += 1
            self.send_body(204)
        elif self.path == "/echo":
            self.send_body(200, body, [("Cache-Control", "no-store")])
        else:
            self.send_body(404, b"not found")

class Echo(socketserver.BaseRequestHandler):
    def handle(self):
        while True:
            data = self.request.recv(4096)
            if not data:
                return
            self.request.sendall(data)

class ThreadingTCPServer(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True

origin = http.server.ThreadingHTTPServer(("127.0.0.1", origin_port), Handler)
echo = ThreadingTCPServer(("127.0.0.1", echo_port), Echo)
threading.Thread(target=origin.serve_forever, daemon=True).start()
threading.Thread(target=echo.serve_forever, daemon=True).start()
threading.Event().wait()
PY

python3 "$WORK_DIR/server.py" "$ORIGIN_PORT" "$ECHO_PORT" > "$WORK_DIR/origin.log" 2>&1 &
SERVER_PID=$!
"$PROXY_BIN" --listen 127.0.0.1 --port "$PROXY_PORT" --threads 2 --timeout 3 --max-connections 2 \
    --connect-ports "$ECHO_PORT" --log-level debug > "$WORK_DIR/proxy.log" 2>&1 &
PROXY_PID=$!
# Wait for every listener: a fast proxy build is otherwise ready before the
# Python origin, and the first request gets a 502 (connection refused).
wait_for() {
    for _ in $(seq 1 100); do
        "$@" >/dev/null 2>&1 && return 0
        sleep 0.1
    done
    return 1
}
wait_for curl --noproxy '' -sS --max-time 1 -o /dev/null "$ORIGIN/" || fail "origin did not start"
wait_for python3 -c 'import socket, sys; socket.create_connection(("127.0.0.1", int(sys.argv[1])), timeout=1).close()' \
    "$ECHO_PORT" || fail "echo server did not start"
wait_for curl --noproxy '' -sS --max-time 1 "$PROXY/__proxy/stats" || fail "proxy did not start"
pcurl() { curl --noproxy '' -sS --max-time 10 -x "$PROXY" "$@"; }

# Starts another proxy instance: start_proxy PORT LOG_NAME [options...]
start_proxy() {
    local port="$1" log="$2"
    shift 2
    "$PROXY_BIN" --listen 127.0.0.1 --port "$port" --threads 2 --log-level debug "$@" \
        > "$WORK_DIR/$log.log" 2>&1 &
    EXTRA_PIDS+=($!)
    wait_for curl --noproxy '' -sS --max-time 1 "http://127.0.0.1:$port/__proxy/stats" \
        || fail "proxy $log did not start"
}

echo "1. conditional revalidation with 304"
pcurl -D "$WORK_DIR/revalidate1.headers" -o "$WORK_DIR/revalidate1.body" "$ORIGIN/revalidate"
pcurl -D "$WORK_DIR/revalidate2.headers" -o "$WORK_DIR/revalidate2.body" "$ORIGIN/revalidate"
grep -qi '^X-Cache: REVALIDATED' "$WORK_DIR/revalidate2.headers" || fail "expected REVALIDATED"
cmp -s "$WORK_DIR/revalidate1.body" "$WORK_DIR/revalidate2.body" || fail "304 lost cached body"

echo "2. successful POST invalidates cached GET"
pcurl -D "$WORK_DIR/get1.headers" -o "$WORK_DIR/get1.body" "$ORIGIN/invalidate"
grep -q 'version-1' "$WORK_DIR/get1.body" || fail "unexpected initial version"
pcurl -X POST -o /dev/null "$ORIGIN/invalidate" || fail "POST failed"
pcurl -D "$WORK_DIR/get2.headers" -o "$WORK_DIR/get2.body" "$ORIGIN/invalidate"
grep -qi '^X-Cache: MISS' "$WORK_DIR/get2.headers" || fail "expected MISS after invalidation"
grep -q 'version-2' "$WORK_DIR/get2.body" || fail "resource was not invalidated"

echo "3. Vary selection and current single-variant replacement behavior"
pcurl -H 'Accept-Language: en' -o /dev/null "$ORIGIN/vary"
pcurl -D "$WORK_DIR/vary-hit.headers" -H 'Accept-Language: en' -o /dev/null "$ORIGIN/vary"
grep -qi '^X-Cache: HIT' "$WORK_DIR/vary-hit.headers" || fail "expected Vary HIT"
pcurl -D "$WORK_DIR/vary-fr.headers" -H 'Accept-Language: fr' -o "$WORK_DIR/vary-fr.body" "$ORIGIN/vary"
grep -qi '^X-Cache: MISS' "$WORK_DIR/vary-fr.headers" || fail "expected Vary mismatch MISS"
grep -q '^fr$' "$WORK_DIR/vary-fr.body" || fail "wrong Vary response"
pcurl -D "$WORK_DIR/vary-en-again.headers" -H 'Accept-Language: en' -o /dev/null "$ORIGIN/vary"
grep -qi '^X-Cache: MISS' "$WORK_DIR/vary-en-again.headers" || fail "expected previous variant to be replaced"

echo "4. POST body and Expect: 100-continue"
pcurl -H 'Expect: 100-continue' --data-binary 'integration-payload' "$ORIGIN/echo" \
    -o "$WORK_DIR/echo.body" || fail "Expect/POST exchange failed"
grep -q '^integration-payload$' "$WORK_DIR/echo.body" || fail "POST body changed in transit"

echo "5. multiple requests on one client connection"
python3 - "$PROXY_PORT" "$ORIGIN_PORT" <<'PY'
import socket, sys
proxy_port, origin_port = map(int, sys.argv[1:3])
sock = socket.create_connection(("127.0.0.1", proxy_port), timeout=5)
sock.settimeout(5)
def response():
    data = bytearray()
    while b"\r\n\r\n" not in data:
        data.extend(sock.recv(4096))
    head, body = bytes(data).split(b"\r\n\r\n", 1)
    headers = {}
    for line in head.split(b"\r\n")[1:]:
        if b":" in line:
            k, v = line.split(b":", 1)
            headers[k.lower()] = v.strip()
    size = int(headers.get(b"content-length", b"0"))
    while len(body) < size:
        body += sock.recv(4096)
    return head.split(b"\r\n", 1)[0], body[:size]
for mode in ("keep-alive", "close"):
    sock.sendall((f"GET http://127.0.0.1:{origin_port}/vary HTTP/1.1\r\n"
                  f"Host: 127.0.0.1:{origin_port}\r\nAccept-Language: persistent\r\n"
                  f"Connection: {mode}\r\n\r\n").encode())
    status, body = response()
    if b"200" not in status or body != b"persistent":
        raise RuntimeError(f"bad persistent response: {status!r}, {body!r}")
sock.close()
PY

echo "6. allowed CONNECT tunnel is bidirectional"
python3 - "$PROXY_PORT" "$ECHO_PORT" <<'PY'
import socket, sys
proxy_port, echo_port = map(int, sys.argv[1:3])
sock = socket.create_connection(("127.0.0.1", proxy_port), timeout=5)
sock.settimeout(5)
sock.sendall((f"CONNECT 127.0.0.1:{echo_port} HTTP/1.1\r\n"
              f"Host: 127.0.0.1:{echo_port}\r\n\r\n").encode())
head = bytearray()
while b"\r\n\r\n" not in head:
    head.extend(sock.recv(4096))
if not head.startswith(b"HTTP/1.1 200"):
    raise RuntimeError(f"CONNECT refused: {head!r}")
payload = b"connect-tunnel-roundtrip"
sock.sendall(payload)
received = b""
while len(received) < len(payload):
    received += sock.recv(len(payload) - len(received))
if received != payload:
    raise RuntimeError("CONNECT tunnel corrupted payload")
sock.close()
PY

echo "7. only-if-cached never contacts the origin when cache is bypassed"
status="$(pcurl -H 'Cache-Control: only-if-cached' -H 'If-None-Match: "missing"' \
    -o /dev/null -w '%{http_code}' "$ORIGIN/only-if-cached")"
[[ "$status" == "504" ]] || fail "conditional only-if-cached request returned $status instead of 504"
if grep -q 'GET /only-if-cached ' "$WORK_DIR/origin.log"; then
    fail "conditional only-if-cached request reached the origin"
fi

"$PROXY_BIN" --listen 127.0.0.1 --port "$NOCACHE_PROXY_PORT" --threads 2 --timeout 3 \
    --no-cache --log-level debug > "$WORK_DIR/no-cache-proxy.log" 2>&1 &
NOCACHE_PROXY_PID=$!
wait_for curl --noproxy '' -sS --max-time 1 "http://127.0.0.1:$NOCACHE_PROXY_PORT/__proxy/stats" \
    || fail "--no-cache proxy did not start"
status="$(curl --noproxy '' -sS --max-time 5 -x "http://127.0.0.1:$NOCACHE_PROXY_PORT" \
    -H 'Cache-Control: only-if-cached' -o /dev/null -w '%{http_code}' "$ORIGIN/only-if-cached")"
[[ "$status" == "504" ]] || fail "only-if-cached with --no-cache returned $status instead of 504"
if grep -q 'GET /only-if-cached ' "$WORK_DIR/origin.log"; then
    fail "only-if-cached request with --no-cache reached the origin"
fi
kill "$NOCACHE_PROXY_PID" 2>/dev/null || true
wait "$NOCACHE_PROXY_PID" 2>/dev/null || true
NOCACHE_PROXY_PID=""

echo "8. connections beyond the cap are answered with 503"
python3 - "$PROXY_PORT" <<'PY'
import socket, sys, time
port = int(sys.argv[1])
clients = []
for _ in range(2):
    client = socket.create_connection(("127.0.0.1", port), timeout=2)
    client.settimeout(2)
    clients.append(client)
    time.sleep(0.1)
rejected = socket.create_connection(("127.0.0.1", port), timeout=2)
rejected.settimeout(2)
rejected.sendall(b"GET /__proxy/stats HTTP/1.1\r\nHost: proxy\r\n\r\n")
response = b""
while True:
    chunk = rejected.recv(4096)
    if not chunk:
        break
    response += chunk
if not response.startswith(b"HTTP/1.1 503 ") or b"Retry-After: 1" not in response:
    raise RuntimeError(f"connection beyond --max-connections was not rejected with 503: {response!r}")
rejected.close()
for client in clients:
    client.close()
PY

echo "9. origin headers slower than --timeout give 504"
status="$(curl --noproxy '' -sS --max-time 10 -x "$PROXY" -o /dev/null -w '%{http_code}' \
    "$ORIGIN/slow-headers" || true)"
[[ "$status" == "504" ]] || fail "slow-headers origin response returned $status instead of 504"

echo "10. a streamed body that keeps making progress may outlast --timeout"
status="$(curl --noproxy '' -sS --max-time 10 -x "$PROXY" -o "$WORK_DIR/slow-drip.body" \
    -w '%{http_code}' "$ORIGIN/slow-drip" || true)"
[[ "$status" == "200" ]] || fail "slow-drip response returned $status instead of 200"
[[ "$(cat "$WORK_DIR/slow-drip.body")" == "12345678" ]] || fail "slow-drip body was not relayed completely"

echo "11. a body that stalls longer than --timeout is cut off"
if curl --noproxy '' -sS --max-time 10 -x "$PROXY" -o "$WORK_DIR/stall.body" "$ORIGIN/stall" 2>/dev/null; then
    fail "stalled body was reported as complete"
fi
[[ "$(cat "$WORK_DIR/stall.body")" == "12345" ]] || fail "unexpected bytes before the stall"

echo "12. a response larger than --max-body streams through"
pcurl -o "$WORK_DIR/big.body" "$ORIGIN/big" || fail "large response failed"
[[ "$(stat -c %s "$WORK_DIR/big.body")" == "$((24 * 1024 * 1024))" ]] || fail "large response was truncated"
python3 - "$WORK_DIR/big.body" <<'PY2'
import sys
data = open(sys.argv[1], "rb").read()
block = bytes(range(256)) * 4096
if any(data[i:i + len(block)] != block[: len(data) - i] for i in range(0, len(data), len(block))):
    raise SystemExit("large response content changed in transit")
PY2

echo "13. clients trickling their headers (slowloris) cannot hold the connection slots"
SLOWLORIS_PORT="${SLOWLORIS_PORT:-18183}"
start_proxy "$SLOWLORIS_PORT" slowloris --max-connections 2 --header-timeout 2 --idle-timeout 60
python3 - "$SLOWLORIS_PORT" "$ORIGIN_PORT" <<'PY'
import socket, sys, threading, time
proxy_port, origin_port = map(int, sys.argv[1:3])

def request():
    sock = socket.create_connection(("127.0.0.1", proxy_port), timeout=5)
    sock.sendall((f"GET http://127.0.0.1:{origin_port}/vary HTTP/1.1\r\n"
                  f"Host: 127.0.0.1:{origin_port}\r\nConnection: close\r\n\r\n").encode())
    data = b""
    while True:
        chunk = sock.recv(4096)
        if not chunk:
            break
        data += chunk
    sock.close()
    return data.split(b"\r\n", 1)[0]

# Two attackers take every slot and send one header byte every 0.5 s, which
# the idle timeout (60 s) alone would allow forever.
answers = []
def attacker():
    sock = socket.create_connection(("127.0.0.1", proxy_port), timeout=10)
    sock.sendall(b"GET http://127.0.0.1:1/ HTTP/1.1\r\nX-Slow: ")
    sock.setblocking(False)
    deadline = time.time() + 8
    data = b""
    while time.time() < deadline:
        try:
            chunk = sock.recv(4096)
            if not chunk:
                break
            data += chunk
        except BlockingIOError:
            try:
                sock.send(b"x")
            except OSError:
                break
            time.sleep(0.5)
        except OSError:
            break
    answers.append(data.split(b"\r\n", 1)[0])
    sock.close()

threads = [threading.Thread(target=attacker) for _ in range(2)]
for t in threads:
    t.start()
time.sleep(0.5)
status = request()
if not status.startswith(b"HTTP/1.1 503"):
    raise RuntimeError(f"expected 503 while the slots are held, got {status!r}")
for t in threads:
    t.join()
if answers != [b"HTTP/1.1 408 Request Timeout"] * 2:
    raise RuntimeError(f"trickling clients were not cut off with 408: {answers!r}")
status = request()
if not status.startswith(b"HTTP/1.1 200"):
    raise RuntimeError(f"slots were not released after the header timeout: {status!r}")
PY

echo "14. a slow client receives a large cache hit completely"
SLOWCLIENT_PORT="${SLOWCLIENT_PORT:-18184}"
start_proxy "$SLOWCLIENT_PORT" slow-client --idle-timeout 2
curl --noproxy '' -sS --max-time 10 -x "http://127.0.0.1:$SLOWCLIENT_PORT" -o /dev/null "$ORIGIN/large-cacheable" \
    || fail "priming the large cached object failed"
# About 3.5 s at 2 MB/s, longer than --idle-timeout 2: the timeout must measure
# the client's progress, not the duration of the whole response.
curl --noproxy '' -sS --max-time 20 --limit-rate 2M -x "http://127.0.0.1:$SLOWCLIENT_PORT" \
    -D "$WORK_DIR/slow-client.headers" -o "$WORK_DIR/slow-client.body" "$ORIGIN/large-cacheable" \
    || fail "slow client did not receive the whole cache hit"
grep -qi '^X-Cache: HIT' "$WORK_DIR/slow-client.headers" || fail "large object was not served from the cache"
[[ "$(stat -c %s "$WORK_DIR/slow-client.body")" == "$((7 * 1024 * 1024))" ]] || fail "slow client got a truncated body"

echo "15. Proxy-Authorization: Basic with --auth-file, and the protected statistics"
AUTH_PORT="${AUTH_PORT:-18185}"
AUTH_PROXY="http://127.0.0.1:$AUTH_PORT"
printf '# test users\nalice:s3cret:with-colon\n' > "$WORK_DIR/credentials"
"$PROXY_BIN" --listen 127.0.0.1 --port "$AUTH_PORT" --threads 2 --log-level debug \
    --auth-file "$WORK_DIR/credentials" --connect-ports "$ORIGIN_PORT" > "$WORK_DIR/auth.log" 2>&1 &
EXTRA_PIDS+=($!)
wait_for curl --noproxy '' -sS --max-time 1 -o /dev/null "$AUTH_PROXY/__proxy/stats" || fail "auth proxy did not start"
acurl() { curl --noproxy '' -sS --max-time 10 -o /dev/null -w '%{http_code}' "$@"; }
[[ "$(acurl -x "$AUTH_PROXY" "$ORIGIN/vary")" == "407" ]] || fail "request without credentials was not refused"
[[ "$(acurl -x "$AUTH_PROXY" -U alice:wrong "$ORIGIN/vary")" == "407" ]] || fail "wrong password was accepted"
[[ "$(acurl -x "$AUTH_PROXY" -U 'alice:s3cret:with-colon' "$ORIGIN/vary")" == "200" ]] \
    || fail "valid credentials were refused"
# --proxytunnel sends CONNECT with the credentials, then the request inside the tunnel.
[[ "$(acurl -x "$AUTH_PROXY" -p -U 'alice:s3cret:with-colon' "$ORIGIN/vary")" == "200" ]] \
    || fail "authenticated CONNECT failed"
[[ "$(acurl -x "$AUTH_PROXY" -p "$ORIGIN/vary" 2>/dev/null)" != "200" ]] || fail "CONNECT without credentials was allowed"
[[ "$(acurl "$AUTH_PROXY/__proxy/stats")" == "401" ]] || fail "statistics were readable without credentials"
[[ "$(acurl -u 'alice:s3cret:with-colon' "$AUTH_PROXY/__proxy/stats")" == "200" ]] \
    || fail "statistics refused valid credentials"

echo "integration test passed"