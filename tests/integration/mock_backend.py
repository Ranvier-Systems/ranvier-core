#!/usr/bin/env python3
"""
Mock vLLM Backend Server for Integration Testing

Simulates a vLLM-compatible chat completion endpoint that:
- Handles POST /v1/chat/completions
- Returns streaming SSE responses (text/event-stream)
- Tracks requests for debugging
- Echoes back a unique response based on the prompt

This allows integration tests to verify:
- Route learning (backend responds successfully)
- Request forwarding (correct backend receives request)
- Streaming response handling

Test-only knobs (all default to off so the happy path is unchanged):

* Latency injection
    - ``MOCK_LATENCY_MS`` env var: default per-chunk delay in milliseconds.
    - ``POST /admin/latency?ms=N``: update the default at runtime.
    - ``X-Mock-Latency-Ms: N`` request header: override for one request.

* Large replies
    - ``POST /admin/reply-bytes?n=N``: add N bytes of content to every reply, in
      16 KB chunks after the canned words (rounded down; 0 = off).

* Failure-mode simulation
    - ``POST /admin/failure-mode?mode=none|status_500|status_503|timeout|reset|no_reply|no_read``
      sets a sticky mode applied to subsequent chat completions.
    - ``X-Mock-Failure-Mode: <mode>`` request header overrides for one request.
    - ``reset`` flushes a partial SSE chunk then closes the TCP socket
      without a clean FIN so streaming-interruption tests can assert on
      truncation.
    - ``timeout`` blocks past a typical client timeout without writing.
    - ``no_reply`` closes the connection without writing.
    - ``no_read`` blocks like ``timeout``, but without reading the request body.

* Request log
    - ``GET /debug/requests`` returns a JSON list of recently received
      ``/v1/chat/completions`` POSTs (bounded ring buffer, cap 200).
    - ``DELETE /debug/requests`` clears the log.

* Prefix echo
    - When ``MOCK_PREFIX_ECHO=1`` (env) or ``X-Mock-Prefix-Echo: 1``
      (header), the first SSE chunk's ``delta.content`` is the first 32
      characters of the last user message instead of the canned text. The
      remaining chunks and the ``[DONE]`` sentinel are unchanged.

* vLLM metrics / KV-cache usage
    - ``GET /metrics`` serves a minimal vLLM-style Prometheus page exposing
      ``vllm:gpu_cache_usage_perc`` so Ranvier's HealthService scrape and
      cache-residency routing have real data to act on.
    - ``MOCK_GPU_CACHE_USAGE`` env var: initial usage fraction (0.0-1.0).
    - ``POST /admin/cache-usage?perc=N``: update the reported usage at runtime
      (residency = 1 - usage; high usage makes this backend look cache-cold).
    - ``POST /admin/metrics-mode?mode=ok|hang``: hang accepts the scrape and
      never answers it.

* Alignment probe target (BACKLOG section 30)
    - ``POST /tokenize`` answers like vLLM's (``{"count", "max_model_len",
      "tokens"}``) with ids no real conversation tokenizes to (all zeros), so
      Ranvier's probe reads it as misaligned; or 404, read as unsupported; or
      it accepts the request and never answers (hang).
    - ``POST /admin/tokenize-mode?mode=ids|404|hang`` switches between them.

* Native KV-event stream (BACKLOG section 30; needs pyzmq)
    - ``MOCK_KV_EVENTS_PORT`` env var: bind a ZMQ PUB socket on that port
      (vLLM's ``--kv-events-config`` publisher shape: frames [topic, seq as 8
      bytes big-endian, msgpack KVEventBatch]). Silent until started.
    - ``POST /admin/kv-events?action=start|clear|stop``: start publishing
      (an AllBlocksCleared batch, then empty keepalive batches every 0.5 s),
      publish one more AllBlocksCleared (an engine restart, as far as the
      subscriber can tell), or stop.
"""

import itertools
import json
import os
import struct
import sys
import threading
import time
from collections import deque
from http.server import HTTPServer, BaseHTTPRequestHandler
from socket import SHUT_RDWR
from socketserver import ThreadingMixIn
from urllib.parse import parse_qs, urlparse

# Force unbuffered stdout for Docker logs
sys.stdout.reconfigure(line_buffering=True)
sys.stderr.reconfigure(line_buffering=True)

BACKEND_ID = os.environ.get("BACKEND_ID", "unknown")

# -----------------------------------------------------------------------------
# Server-wide state for admin-controlled behaviors.
#
# All fields are mutated under ``_state_lock`` because ThreadingMixIn handles
# each request in its own thread. Reads are also taken under the lock to keep
# the snapshot consistent (e.g. so ``failure-mode`` and ``latency`` move
# together if a test sets them back-to-back).
# -----------------------------------------------------------------------------

_state_lock = threading.Lock()

_keepalive_enabled = os.environ.get("MOCK_KEEPALIVE", "0") == "1"
_keepalive_idle_s = None  # close a kept connection after this long without a request
_latency_ms = max(0, int(os.environ.get("MOCK_LATENCY_MS", "0") or "0"))
_failure_mode = "none"  # one of VALID_FAILURE_MODES
_prefix_echo_enabled = os.environ.get("MOCK_PREFIX_ECHO", "0") == "1"
_reply_bytes = 0  # extra content per reply, sent in pieces of FILLER

FILLER = "x" * (16 * 1024)


def _clamp_unit(value: float) -> float:
    """Clamp a value to the [0.0, 1.0] range used by KV-cache usage."""
    if value < 0.0:
        return 0.0
    if value > 1.0:
        return 1.0
    return value


# KV-cache usage fraction reported on GET /metrics as
# ``vllm:gpu_cache_usage_perc``. Drives Ranvier's cache-residency routing
# (residency = 1 - usage). Default 0.0 (empty cache, full residency); set per
# backend via ``MOCK_GPU_CACHE_USAGE`` or at runtime via
# ``POST /admin/cache-usage?perc=N``.
_gpu_cache_usage = _clamp_unit(
    float(os.environ.get("MOCK_GPU_CACHE_USAGE", "0") or "0")
)

VALID_FAILURE_MODES = frozenset(
    {"none", "status_500", "status_503", "timeout", "reset", "no_reply", "no_read"}
)

# Bounded ring buffer of recent chat-completion POSTs for /debug/requests.
# 200 entries is enough for the integration suites without holding request
# bodies indefinitely under load.
REQUEST_LOG_CAP = 200
_request_log: "deque[dict]" = deque(maxlen=REQUEST_LOG_CAP)
_request_log_lock = threading.Lock()

# How long ``failure-mode=timeout`` blocks before giving up. Long enough to
# trip any reasonable client timeout; daemon_threads=True ensures the worker
# is reaped on server shutdown.
TIMEOUT_FAILURE_SLEEP_S = 60.0


# Alignment probe target (BACKLOG section 30). All-zero ids: no real
# conversation tokenizes to them, so the probe is guaranteed to read the
# backend as misaligned at token 0. "404" makes /tokenize unsupported.
VALID_TOKENIZE_MODES = frozenset({"ids", "404", "hang"})
_tokenize_mode = "ids"
TOKENIZE_IDS = [0] * 256

VALID_METRICS_MODES = frozenset({"ok", "hang"})
_metrics_mode = "ok"

# How long a hung /tokenize or /metrics holds the connection open and silent:
# past Ranvier's 2 s probe and 200 ms scrape deadlines (BACKLOG section 31).
HANG_SLEEP_S = 10.0

KV_EVENTS_PORT = int(os.environ.get("MOCK_KV_EVENTS_PORT", "0") or "0")


def _kv_event_batch(clear: bool) -> bytes:
    """A msgpack KVEventBatch, hand-encoded: [ts: float64, events].

    ``clear`` carries one AllBlocksCleared event (["AllBlocksCleared"]); otherwise
    the events array is empty (a keepalive). See src/kv_event_decoder.hpp.
    """
    ts = b"\xcb" + struct.pack(">d", time.time())
    events = b"\x91\x91\xb0AllBlocksCleared" if clear else b"\x90"
    return b"\x92" + ts + events


class KvEventPublisher:
    """Minimal vLLM KV-event publisher: enough for a stream to be live."""

    INTERVAL_S = 0.5

    def __init__(self, port: int):
        import zmq  # optional dependency, only when MOCK_KV_EVENTS_PORT is set
        self._socket = zmq.Context.instance().socket(zmq.PUB)
        self._socket.bind(f"tcp://*:{port}")
        self._lock = threading.Lock()
        self._publishing = False
        self._pending_clear = False
        self._seq = 0
        threading.Thread(target=self._run, daemon=True).start()

    def command(self, action: str) -> dict:
        with self._lock:
            if action == "start":
                self._publishing = True
                self._pending_clear = True
            elif action == "clear":
                self._pending_clear = True
            elif action == "stop":
                self._publishing = False
            return {"publishing": self._publishing, "seq": self._seq}

    def _run(self):
        while True:
            with self._lock:
                frame = None
                if self._publishing:
                    frame = [b"", self._seq.to_bytes(8, "big"),
                             _kv_event_batch(self._pending_clear)]
                    self._pending_clear = False
                    self._seq += 1
            if frame is not None:
                try:
                    self._socket.send_multipart(frame)
                except Exception as e:  # keep publishing on a transient error
                    print(f"[Backend {BACKEND_ID}] kv-event publish failed: {e}", flush=True)
            time.sleep(self.INTERVAL_S)


_kv_publisher = None
if KV_EVENTS_PORT > 0:
    try:
        _kv_publisher = KvEventPublisher(KV_EVENTS_PORT)
        print(f"[Backend {BACKEND_ID}] KV-event publisher bound on port {KV_EVENTS_PORT}",
              flush=True)
    except Exception as e:  # pyzmq missing or bind failure: endpoint reports 503
        print(f"[Backend {BACKEND_ID}] KV-event publisher unavailable: {e}", flush=True)


def _snapshot_state():
    """Return a consistent snapshot of admin-controlled state."""
    with _state_lock:
        return {
            "keepalive": _keepalive_enabled,
            "latency_ms": _latency_ms,
            "failure_mode": _failure_mode,
            "prefix_echo": _prefix_echo_enabled,
            "gpu_cache_usage": _gpu_cache_usage,
        }


class MockBackendHandler(BaseHTTPRequestHandler):
    """Handler for mock vLLM endpoints."""

    # Use HTTP/1.1 for chunked transfer encoding support
    protocol_version = "HTTP/1.1"

    def log_message(self, format, *args):
        """Override to add backend ID to logs."""
        print(f"[Backend {BACKEND_ID}] {args[0]}", flush=True)

    def log_request(self, code='-', size='-'):
        """Override to log all requests with details."""
        print(f"[Backend {BACKEND_ID}] {self.requestline} -> {code}", flush=True)

    # ---- chunked-transfer helpers --------------------------------------------

    def send_chunk(self, data):
        """Send a single chunk in HTTP chunked transfer encoding format."""
        if isinstance(data, str):
            data = data.encode('utf-8')
        # Chunked format: <hex size>\r\n<data>\r\n
        chunk = f"{len(data):x}\r\n".encode() + data + b"\r\n"
        self.wfile.write(chunk)
        self.wfile.flush()

    def end_chunked(self):
        """Send the final empty chunk to end chunked transfer."""
        self.wfile.write(b"0\r\n\r\n")
        self.wfile.flush()

    def _send_json(self, status, payload):
        """Send a small JSON response (used by admin and debug endpoints)."""
        body = json.dumps(payload).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)
        self.wfile.flush()

    # ---- HTTP method dispatch -----------------------------------------------

    def do_GET(self):
        """Handle GET requests for health checks and debug introspection."""
        parsed = urlparse(self.path)

        if parsed.path == "/health" or parsed.path == "/":
            state = _snapshot_state()
            body = json.dumps({
                "status": "ok",
                "backend_id": BACKEND_ID,
                "keepalive": state["keepalive"],
                "latency_ms": state["latency_ms"],
                "failure_mode": state["failure_mode"],
                "prefix_echo": state["prefix_echo"],
            }).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            self.wfile.flush()
        elif parsed.path == "/debug/requests":
            self._handle_debug_requests_get()
        elif parsed.path == "/metrics":
            self._handle_metrics()
        else:
            self.send_response(404)
            self.send_header("Content-Length", "0")
            self.end_headers()

    def do_DELETE(self):
        """Handle DELETE requests for clearing the debug log."""
        parsed = urlparse(self.path)
        if parsed.path == "/debug/requests":
            self._handle_debug_requests_delete()
        else:
            self.send_response(404)
            self.send_header("Content-Length", "0")
            self.end_headers()

    def do_POST(self):
        """Handle POST requests for chat completions and admin endpoints."""
        print(f"[Backend {BACKEND_ID}] POST received: {self.path}", flush=True)
        parsed = urlparse(self.path)

        if parsed.path == "/v1/chat/completions":
            self._handle_chat_completion()
        elif parsed.path == "/admin/keepalive":
            self._handle_admin_keepalive()
        elif parsed.path == "/admin/latency":
            self._handle_admin_latency()
        elif parsed.path == "/admin/reply-bytes":
            self._handle_admin_reply_bytes()
        elif parsed.path == "/admin/failure-mode":
            self._handle_admin_failure_mode()
        elif parsed.path == "/admin/prefix-echo":
            self._handle_admin_prefix_echo()
        elif parsed.path == "/admin/cache-usage":
            self._handle_admin_cache_usage()
        elif parsed.path == "/tokenize":
            self._handle_tokenize()
        elif parsed.path == "/admin/tokenize-mode":
            self._handle_admin_tokenize_mode()
        elif parsed.path == "/admin/metrics-mode":
            self._handle_admin_metrics_mode()
        elif parsed.path == "/admin/kv-events":
            self._handle_admin_kv_events()
        else:
            print(f"[Backend {BACKEND_ID}] Unknown path: {parsed.path}", flush=True)
            self.send_response(404)
            self.send_header("Content-Length", "0")
            self.end_headers()

    # ---- alignment probe target (BACKLOG section 30) --------------------------

    def _handle_tokenize(self):
        """POST /tokenize: vLLM-shaped ids that cannot match, 404, or no answer."""
        length = int(self.headers.get("Content-Length", "0") or "0")
        if length > 0:
            self.rfile.read(min(length, 1 << 20))  # drain the probe body
        with _state_lock:
            mode = _tokenize_mode
        if mode == "hang":
            self._hang()
            return
        if mode == "404":
            self._send_json(404, {"detail": "Not Found"})
            return
        self._send_json(200, {"count": len(TOKENIZE_IDS), "max_model_len": 8192,
                              "tokens": TOKENIZE_IDS, "token_strs": None})

    def _handle_admin_tokenize_mode(self):
        """POST /admin/tokenize-mode?mode=ids|404|hang"""
        global _tokenize_mode
        mode = parse_qs(urlparse(self.path).query).get("mode", ["ids"])[0]
        if mode not in VALID_TOKENIZE_MODES:
            self._send_json(400, {"error": f"invalid mode: {mode!r}",
                                  "valid": sorted(VALID_TOKENIZE_MODES)})
            return
        with _state_lock:
            _tokenize_mode = mode
        print(f"[Backend {BACKEND_ID}] Tokenize mode set to: {mode}", flush=True)
        self._send_json(200, {"tokenize_mode": mode})

    def _hang(self):
        """Hold the connection open without answering, then drop it."""
        time.sleep(HANG_SLEEP_S)
        self.close_connection = True

    def _handle_admin_metrics_mode(self):
        """POST /admin/metrics-mode?mode=ok|hang"""
        global _metrics_mode
        mode = parse_qs(urlparse(self.path).query).get("mode", ["ok"])[0]
        if mode not in VALID_METRICS_MODES:
            self._send_json(400, {"error": f"invalid mode: {mode!r}",
                                  "valid": sorted(VALID_METRICS_MODES)})
            return
        with _state_lock:
            _metrics_mode = mode
        print(f"[Backend {BACKEND_ID}] Metrics mode set to: {mode}", flush=True)
        self._send_json(200, {"metrics_mode": mode})

    def _handle_admin_kv_events(self):
        """POST /admin/kv-events?action=start|clear|stop"""
        action = parse_qs(urlparse(self.path).query).get("action", [""])[0]
        if _kv_publisher is None:
            self._send_json(503, {"error": "no KV-event publisher (MOCK_KV_EVENTS_PORT unset "
                                           "or pyzmq missing)"})
            return
        if action not in ("start", "clear", "stop"):
            self._send_json(400, {"error": f"invalid action: {action!r}"})
            return
        state = _kv_publisher.command(action)
        print(f"[Backend {BACKEND_ID}] KV events {action}: {state}", flush=True)
        self._send_json(200, state)

    # ---- admin endpoints -----------------------------------------------------

    def _handle_admin_keepalive(self):
        """Toggle keep-alive mode. POST /admin/keepalive?enabled=1|0[&idle_ms=N]"""
        global _keepalive_enabled, _keepalive_idle_s
        params = parse_qs(urlparse(self.path).query)
        enabled = params.get("enabled", ["1"])[0] == "1"
        raw = params.get("idle_ms", ["0"])[0]
        try:
            idle_ms = max(0, int(raw))
        except ValueError:
            self._send_json(400, {"error": f"invalid idle_ms: {raw!r}"})
            return
        with _state_lock:
            _keepalive_enabled = enabled
            _keepalive_idle_s = idle_ms / 1000.0 if idle_ms else None
        print(f"[Backend {BACKEND_ID}] Keep-alive set to: {enabled}, idle_ms={idle_ms}", flush=True)
        self._send_json(200, {"keepalive": enabled, "idle_ms": idle_ms})

    def _handle_admin_latency(self):
        """Set per-chunk latency in ms. POST /admin/latency?ms=N"""
        global _latency_ms
        params = parse_qs(urlparse(self.path).query)
        raw = params.get("ms", ["0"])[0]
        try:
            ms = max(0, int(raw))
        except ValueError:
            self._send_json(400, {"error": f"invalid ms: {raw!r}"})
            return
        with _state_lock:
            _latency_ms = ms
        print(f"[Backend {BACKEND_ID}] Latency set to: {ms}ms", flush=True)
        self._send_json(200, {"latency_ms": ms})

    def _handle_admin_reply_bytes(self):
        """Set the extra content per reply. POST /admin/reply-bytes?n=N"""
        global _reply_bytes
        raw = parse_qs(urlparse(self.path).query).get("n", ["0"])[0]
        try:
            n = max(0, int(raw))
        except ValueError:
            self._send_json(400, {"error": f"invalid n: {raw!r}"})
            return
        with _state_lock:
            _reply_bytes = n
        print(f"[Backend {BACKEND_ID}] Extra reply content set to: {n} bytes", flush=True)
        self._send_json(200, {"reply_bytes": n})

    def _handle_admin_failure_mode(self):
        """Set sticky failure mode. POST /admin/failure-mode?mode=<mode>"""
        global _failure_mode
        params = parse_qs(urlparse(self.path).query)
        mode = params.get("mode", ["none"])[0]
        if mode not in VALID_FAILURE_MODES:
            self._send_json(400, {
                "error": f"invalid mode: {mode!r}",
                "valid": sorted(VALID_FAILURE_MODES),
            })
            return
        with _state_lock:
            _failure_mode = mode
        print(f"[Backend {BACKEND_ID}] Failure mode set to: {mode}", flush=True)
        self._send_json(200, {"failure_mode": mode})

    def _handle_admin_prefix_echo(self):
        """Toggle prefix-echo mode. POST /admin/prefix-echo?enabled=1|0

        Runtime equivalent of the ``MOCK_PREFIX_ECHO`` env var and the
        ``X-Mock-Prefix-Echo`` header, for tests that go through the
        Ranvier proxy (which does not forward arbitrary request headers
        to the backend).
        """
        global _prefix_echo_enabled
        params = parse_qs(urlparse(self.path).query)
        enabled = params.get("enabled", ["1"])[0] == "1"
        with _state_lock:
            _prefix_echo_enabled = enabled
        print(f"[Backend {BACKEND_ID}] Prefix echo set to: {enabled}", flush=True)
        self._send_json(200, {"prefix_echo": enabled})

    def _handle_admin_cache_usage(self):
        """Set reported KV-cache usage. POST /admin/cache-usage?perc=N (0.0-1.0)

        Drives Ranvier's cache-residency routing: residency = 1 - usage, so a
        high value makes this backend look cache-cold and its learned prefix
        routes get downgraded to load-based selection.
        """
        global _gpu_cache_usage
        params = parse_qs(urlparse(self.path).query)
        raw = params.get("perc", ["0"])[0]
        try:
            perc = _clamp_unit(float(raw))
        except ValueError:
            self._send_json(400, {"error": f"invalid perc: {raw!r}"})
            return
        with _state_lock:
            _gpu_cache_usage = perc
        print(f"[Backend {BACKEND_ID}] GPU cache usage set to: {perc}", flush=True)
        self._send_json(200, {"gpu_cache_usage": perc})

    # ---- /metrics (vLLM-style Prometheus exposition) -------------------------

    def _handle_metrics(self):
        """Serve a minimal vLLM-style Prometheus metrics page.

        Ranvier's HealthService scrapes GET /metrics and parses
        ``vllm:gpu_cache_usage_perc`` (plus request-load gauges). Only the
        fields Ranvier reads are emitted; the value is the admin-controlled
        ``_gpu_cache_usage``.
        """
        with _state_lock:
            usage = _gpu_cache_usage
            mode = _metrics_mode
        if mode == "hang":
            self._hang()
            return
        body = (
            "# HELP vllm:gpu_cache_usage_perc GPU KV-cache usage fraction\n"
            "# TYPE vllm:gpu_cache_usage_perc gauge\n"
            f"vllm:gpu_cache_usage_perc {usage:.4f}\n"
            "# HELP vllm:num_requests_running Running requests\n"
            "# TYPE vllm:num_requests_running gauge\n"
            "vllm:num_requests_running 0\n"
            "# HELP vllm:num_requests_waiting Waiting requests\n"
            "# TYPE vllm:num_requests_waiting gauge\n"
            "vllm:num_requests_waiting 0\n"
        ).encode()
        self.send_response(200)
        self.send_header("Content-Type", "text/plain; version=0.0.4")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)
        self.wfile.flush()

    # ---- /debug/requests -----------------------------------------------------

    def _handle_debug_requests_get(self):
        """Return the bounded request log as a JSON list."""
        with _request_log_lock:
            entries = list(_request_log)
        body = json.dumps(entries).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)
        self.wfile.flush()

    def _handle_debug_requests_delete(self):
        """Clear the request log."""
        with _request_log_lock:
            cleared = len(_request_log)
            _request_log.clear()
        print(f"[Backend {BACKEND_ID}] Cleared request log ({cleared} entries)",
              flush=True)
        self._send_json(200, {"cleared": cleared})

    def _record_request(self, path, body_text):
        """Append a POST to the bounded debug log."""
        # Copy headers into a plain dict so they're JSON-serialisable.
        headers = {k: v for k, v in self.headers.items()}
        entry = {
            "ts": time.time(),
            "path": path,
            "headers": headers,
            "body": body_text,
        }
        with _request_log_lock:
            _request_log.append(entry)

    # ---- chat completions ----------------------------------------------------

    def _resolve_failure_mode(self):
        """Return the failure mode that applies to this request.

        Per-request header wins over the sticky admin-configured mode. An
        unrecognised header value is ignored (treated as ``none``) so a
        malformed header can't take a backend offline.
        """
        header_mode = self.headers.get("X-Mock-Failure-Mode")
        if header_mode and header_mode in VALID_FAILURE_MODES:
            return header_mode
        with _state_lock:
            return _failure_mode

    def _resolve_latency_ms(self):
        """Return the per-chunk latency that applies to this request."""
        header_val = self.headers.get("X-Mock-Latency-Ms")
        if header_val is not None:
            try:
                return max(0, int(header_val))
            except ValueError:
                pass
        with _state_lock:
            return _latency_ms

    def _resolve_prefix_echo(self):
        """Return whether prefix echo is on for this request."""
        header_val = self.headers.get("X-Mock-Prefix-Echo")
        if header_val is not None:
            return header_val == "1"
        with _state_lock:
            return _prefix_echo_enabled

    def _abort_connection(self):
        """Close the TCP socket without a clean FIN.

        Used by ``failure-mode=reset`` to interrupt a stream mid-flight.
        ``shutdown(SHUT_RDWR)`` ensures the kernel stops buffering writes; the
        subsequent ``close()`` releases the descriptor. Any errors from a
        socket the server has already torn down are swallowed.
        """
        try:
            self.connection.shutdown(SHUT_RDWR)
        except OSError:
            pass
        try:
            self.connection.close()
        except OSError:
            pass

    def _handle_chat_completion(self):
        """Simulate a streaming chat completion response."""
        if self._resolve_failure_mode() == "no_read":
            print(f"[Backend {BACKEND_ID}] failure-mode=no_read, sleeping "
                  f"{TIMEOUT_FAILURE_SLEEP_S}s", flush=True)
            self.close_connection = True  # the unread body is not a next request
            time.sleep(TIMEOUT_FAILURE_SLEEP_S)
            return

        # Read request body
        content_length = int(self.headers.get("Content-Length", 0))
        body = self.rfile.read(content_length).decode("utf-8") if content_length else ""

        # Extract request ID for tracing
        request_id = self.headers.get("X-Request-ID", "unknown")

        # Always log the request so /debug/requests can replay it later.
        # Recording happens before any failure-mode short-circuit so tests can
        # assert on what the router *sent*, even when the backend returns 5xx
        # or aborts the connection.
        self._record_request(self.path, body)

        try:
            request_data = json.loads(body) if body else {}
        except json.JSONDecodeError:
            err = b'{"error": "Invalid JSON"}'
            self.send_response(400)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(err)))
            self.end_headers()
            self.wfile.write(err)
            self.wfile.flush()
            return

        # Resolve test-only knobs once at the top of the handler so a header
        # change mid-stream can't desynchronise behaviour from logging.
        failure_mode = self._resolve_failure_mode()
        latency_ms = self._resolve_latency_ms()
        prefix_echo = self._resolve_prefix_echo()

        # ---- failure modes that short-circuit before streaming --------------

        if failure_mode == "status_500":
            err = b'{"error": "mock backend forced 500"}'
            self.send_response(500)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(err)))
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(err)
            self.wfile.flush()
            return

        if failure_mode == "status_503":
            err = b'{"error": "mock backend forced 503"}'
            self.send_response(503)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(err)))
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(err)
            self.wfile.flush()
            return

        if failure_mode == "no_reply":
            self._abort_connection()
            return

        if failure_mode == "timeout":
            # Do not write anything; just block until the client gives up.
            # Long sleep matches what a hung backend looks like in production.
            print(f"[Backend {BACKEND_ID}] failure-mode=timeout, sleeping "
                  f"{TIMEOUT_FAILURE_SLEEP_S}s", flush=True)
            try:
                time.sleep(TIMEOUT_FAILURE_SLEEP_S)
            except Exception:
                pass
            return

        # Extract prompt from the last user message. Used both for log line
        # and for the prefix-echo first chunk.
        prompt = ""
        messages = request_data.get("messages", [])
        if messages:
            last_message = messages[-1]
            content = last_message.get("content", "")
            if isinstance(content, str):
                prompt = content

        print(
            f"[Backend {BACKEND_ID}] Request {request_id}: "
            f"prompt='{prompt[:50]}...' "
            f"failure_mode={failure_mode} latency_ms={latency_ms} "
            f"prefix_echo={prefix_echo}",
            flush=True,
        )

        # Determine whether to keep the connection open. A reset always closes.
        with _state_lock:
            keepalive = _keepalive_enabled
            idle_s = _keepalive_idle_s
            reply_bytes = _reply_bytes

        # Send streaming response with chunked transfer encoding
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Cache-Control", "no-cache")
        self.send_header("Transfer-Encoding", "chunked")
        if not keepalive or failure_mode == "reset":
            self.send_header("Connection", "close")
        self.send_header("X-Request-ID", request_id)
        self.send_header("X-Backend-ID", BACKEND_ID)
        self.end_headers()

        # Build the per-chunk word list. In prefix-echo mode the *first* chunk
        # carries the first 32 chars of the last user message; the remaining
        # chunks fall back to the canned text so existing assertions on
        # subsequent tokens still pass.
        canned_text = f"Response from backend {BACKEND_ID}"
        canned_words = canned_text.split()
        if prefix_echo and prompt:
            chunks_content = [prompt[:32]] + [w + " " for w in canned_words]
        else:
            chunks_content = [w + " " for w in canned_words]
        filler = itertools.repeat(FILLER, reply_bytes // len(FILLER))

        # 0 means no artificial delay. The old 10 ms-per-chunk floor put a hard
        # 40 ms under every request, which hid Ranvier's own share from the CI
        # regression gate and from the inline-vs-sidecar A/B.
        latency_s = latency_ms / 1000.0

        try:
            for i, content in enumerate(itertools.chain(chunks_content, filler)):
                chunk_data = {
                    "id": f"chatcmpl-{request_id}",
                    "object": "chat.completion.chunk",
                    "created": int(time.time()),
                    "model": f"mock-model-backend-{BACKEND_ID}",
                    "choices": [
                        {
                            "index": 0,
                            "delta": {"content": content},
                            "finish_reason": None,
                        }
                    ],
                }
                sse_line = f"data: {json.dumps(chunk_data)}\n\n"
                self.send_chunk(sse_line)

                # In reset mode, abort right after the first partial chunk so
                # the client sees a truncated stream.
                if failure_mode == "reset" and i == 0:
                    print(f"[Backend {BACKEND_ID}] failure-mode=reset, "
                          f"aborting after partial chunk", flush=True)
                    self._abort_connection()
                    return

                if latency_s > 0:
                    time.sleep(latency_s)

            # Send final chunk with finish_reason
            final_chunk = {
                "id": f"chatcmpl-{request_id}",
                "object": "chat.completion.chunk",
                "created": int(time.time()),
                "model": f"mock-model-backend-{BACKEND_ID}",
                "choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}],
            }
            self.send_chunk(f"data: {json.dumps(final_chunk)}\n\n")
            self.send_chunk("data: [DONE]\n\n")

            # End chunked transfer
            self.end_chunked()
            if keepalive:
                # Waiting longer than this for the next request closes the connection
                self.connection.settimeout(idle_s)
        except (BrokenPipeError, ConnectionResetError) as e:
            # Client (or our own reset) tore the connection down mid-stream;
            # nothing left to do but log and exit the handler.
            print(f"[Backend {BACKEND_ID}] connection dropped mid-stream: {e}",
                  flush=True)


class ThreadedHTTPServer(ThreadingMixIn, HTTPServer):
    """Threaded HTTP server that handles each request in a new thread."""
    daemon_threads = True  # Don't wait for threads on shutdown


class LoggingHTTPServer(ThreadedHTTPServer):
    """Threaded HTTP server with connection logging."""

    def get_request(self):
        """Override to log incoming connections."""
        conn, addr = super().get_request()
        print(f"[Backend {BACKEND_ID}] Connection from {addr}", flush=True)
        return conn, addr


def main():
    """Start the mock backend server."""
    port = int(os.environ.get("PORT", 8000))
    print(f"[Backend {BACKEND_ID}] Starting mock backend server on port {port}...", flush=True)
    state = _snapshot_state()
    print(f"[Backend {BACKEND_ID}] Initial state: {state}", flush=True)
    server = LoggingHTTPServer(("0.0.0.0", port), MockBackendHandler)
    print(f"[Backend {BACKEND_ID}] Server started, listening on 0.0.0.0:{port}", flush=True)
    server.serve_forever()


if __name__ == "__main__":
    main()
