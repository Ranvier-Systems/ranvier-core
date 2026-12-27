#!/usr/bin/env python3
"""Streaming response integration tests for Ranvier Core.

Covers two BACKLOG items:
- §6.2 "Create streaming response test suite"
- §6.7 "Test large payload handling"

Uses the ``ClusterTestCase`` harness from ``conftest.py``.  Depends on the
enhanced mock backend (§6.1) for latency injection, failure-mode
simulation, and the ``/debug/requests`` log.
"""

from __future__ import annotations

import json
import os
import resource
import socket
import sys
import threading
import time
import unittest
import uuid
from urllib.parse import urlparse

try:
    import requests
except ImportError:
    print("Error: 'requests' library is required. Install with: pip install requests")
    sys.exit(1)

from conftest import (
    ClusterTestCase,
    DOCKER_HOST,
    MOCK_BACKEND_PORTS,
    NODES,
    REQUEST_TIMEOUT,
    free_docker_subnet,
    send_chat_request,
    sum_metric_by_substring,
)


def _set_failure_mode(backend_id: int, mode: str) -> None:
    """Set sticky failure mode on one backend via its admin port."""
    port = MOCK_BACKEND_PORTS[backend_id]
    resp = requests.post(
        f"http://{DOCKER_HOST}:{port}/admin/failure-mode",
        params={"mode": mode},
        timeout=5,
    )
    resp.raise_for_status()


def _set_all_failure_modes(mode: str) -> None:
    for bid in MOCK_BACKEND_PORTS:
        _set_failure_mode(bid, mode)


def _set_all_latencies(ms: int) -> None:
    """Make both mocks wait ``ms`` after each token.

    Ranvier does not forward ``X-Mock-Latency-Ms``, so the header has no effect
    on a request that goes through it.
    """
    for port in MOCK_BACKEND_PORTS.values():
        requests.post(
            f"http://{DOCKER_HOST}:{port}/admin/latency", params={"ms": ms}, timeout=5,
        ).raise_for_status()


def _set_all_reply_bytes(n: int) -> None:
    """Make both mocks add ``n`` bytes of content to every reply."""
    for port in MOCK_BACKEND_PORTS.values():
        requests.post(
            f"http://{DOCKER_HOST}:{port}/admin/reply-bytes", params={"n": n}, timeout=5,
        ).raise_for_status()


def _get_debug_requests(backend_id: int):
    port = MOCK_BACKEND_PORTS[backend_id]
    resp = requests.get(
        f"http://{DOCKER_HOST}:{port}/debug/requests", timeout=5,
    )
    resp.raise_for_status()
    return resp.json()


def _clear_debug_requests(backend_id: int):
    port = MOCK_BACKEND_PORTS[backend_id]
    resp = requests.delete(
        f"http://{DOCKER_HOST}:{port}/debug/requests", timeout=5,
    )
    resp.raise_for_status()


def _find_request_by_id(request_id: str):
    """Return ``(backend_id, entry)`` for the first match across both backends."""
    for bid in MOCK_BACKEND_PORTS:
        for entry in _get_debug_requests(bid):
            if entry.get("headers", {}).get("X-Request-ID") == request_id:
                return bid, entry
    return None, None


def _stream_request(
    api_url: str,
    messages,
    *,
    extra_headers=None,
    timeout: int = REQUEST_TIMEOUT,
):
    """Raw ``requests.post`` with ``stream=True``.

    ``send_chat_request`` in conftest fully drains the body before returning,
    which defeats assertions about interleaved chunk arrival and header
    timing.  This helper returns the live ``Response`` so the caller can
    iterate lines or chunks and inspect byte counts incrementally.  Kept
    local to this file because only the streaming tests need it.
    """
    body = {"model": "test-model", "messages": messages, "stream": True}
    headers = {"Content-Type": "application/json"}
    if extra_headers:
        headers.update(extra_headers)
    return requests.post(
        f"{api_url}/v1/chat/completions",
        json=body,
        headers=headers,
        stream=True,
        timeout=timeout,
    )


def _read_vm_rss_kb() -> int:
    """Return the current process's RSS in KB from /proc/self/status.

    Falls back to the peak RSS, ``ru_maxrss`` (KB on Linux, bytes on macOS),
    if /proc isn't available.
    """
    try:
        with open("/proc/self/status", "r") as f:
            for line in f:
                if line.startswith("VmRSS:"):
                    # "VmRSS:\t<N> kB"
                    return int(line.split()[1])
    except OSError:
        pass
    peak = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss
    return peak // 1024 if sys.platform == "darwin" else peak


class StreamingTest(ClusterTestCase):
    """Streaming-response behavior and large-payload handling."""

    PROJECT_NAME = "ranvier-streaming-test"
    AUTO_REGISTER_BACKENDS = True

    # How long the nodes keep a client that accepts no data (the default is 60 s).
    CLIENT_STALL_TIMEOUT_S = 5

    @classmethod
    def setUpClass(cls):
        free_docker_subnet()
        # Compose reads this when it creates the nodes; later suites get the default.
        name = "RANVIER_CLIENT_STALL_TIMEOUT"
        original = os.environ.get(name)
        os.environ[name] = str(cls.CLIENT_STALL_TIMEOUT_S)
        try:
            super().setUpClass()
        finally:
            if original is None:
                del os.environ[name]
            else:
                os.environ[name] = original

    def setUp(self):
        # Every test starts with a clean admin state so one test's failure
        # mode can't bleed into the next.  The happy-path tests depend on
        # mode=none on both backends.
        _set_all_failure_modes("none")

    # ------------------------------------------------------------------
    # test_01: SSE line format
    # ------------------------------------------------------------------

    def test_01_sse_format_valid(self):
        """Every non-blank SSE line is ``data: {json}`` or ``data: [DONE]``."""
        print("\nTest: SSE format is valid")
        api_url = NODES["node1"]["api"]

        resp = _stream_request(
            api_url, [{"role": "user", "content": "sse format check"}],
        )
        self.assertEqual(resp.status_code, 200)

        saw_content = False
        saw_stop = False
        saw_done = False
        chunk_count = 0

        for raw_line in resp.iter_lines():
            if not raw_line:
                continue
            line = raw_line.decode("utf-8")
            self.assertTrue(
                line.startswith("data: "),
                f"Every non-blank line must start with 'data: ', got: {line!r}",
            )
            payload = line[len("data: "):]
            if payload == "[DONE]":
                saw_done = True
                continue

            chunk = json.loads(payload)  # JSON chunks must parse
            chunk_count += 1

            self.assertEqual(chunk.get("object"), "chat.completion.chunk")
            self.assertIn("id", chunk)
            self.assertIsInstance(chunk["id"], str)
            self.assertTrue(chunk["id"], "chunk id should be non-empty")
            self.assertIn("created", chunk)
            self.assertIsInstance(chunk["created"], int)
            self.assertIn("model", chunk)
            self.assertIsInstance(chunk["model"], str)

            choices = chunk.get("choices")
            self.assertIsInstance(choices, list)
            self.assertTrue(len(choices) >= 1)
            delta = choices[0].get("delta")
            self.assertIsInstance(delta, dict)

            if isinstance(delta.get("content"), str) and delta["content"]:
                saw_content = True
            if choices[0].get("finish_reason") == "stop":
                saw_stop = True

        self.assertTrue(chunk_count > 0, "Expected at least one JSON chunk")
        self.assertTrue(saw_content, "Expected at least one chunk with delta.content")
        self.assertTrue(saw_stop, "Expected final chunk with finish_reason='stop'")
        self.assertTrue(saw_done, "Expected [DONE] sentinel")
        print(f"  PASSED ({chunk_count} chunks)")

    # ------------------------------------------------------------------
    # test_02: Transfer-Encoding: chunked, no Content-Length
    # ------------------------------------------------------------------

    def test_02_chunked_transfer_encoding(self):
        """Response uses chunked encoding, in more than one chunk.

        This says nothing about when the chunks arrive; test_05 checks that.
        """
        print("\nTest: Transfer-Encoding: chunked")
        api_url = NODES["node1"]["api"]

        # Ranvier forwards whatever it has read as one chunk. Without a gap, all
        # the mock's tokens can arrive together and go out as a single chunk.
        _set_all_latencies(100)
        self.addCleanup(_set_all_latencies, 0)

        resp = _stream_request(
            api_url, [{"role": "user", "content": "chunked encoding check"}],
        )
        self.assertEqual(resp.status_code, 200)

        te = resp.headers.get("Transfer-Encoding", "")
        self.assertEqual(
            te.lower(), "chunked",
            f"Expected Transfer-Encoding: chunked, got {te!r}",
        )
        self.assertNotIn(
            "Content-Length", resp.headers,
            "A chunked streaming response must not advertise Content-Length",
        )

        reads_with_data = 0
        total_bytes = 0
        for chunk in resp.iter_content(chunk_size=None):
            if chunk:
                reads_with_data += 1
                total_bytes += len(chunk)

        self.assertTrue(total_bytes > 0, "Expected non-empty body")
        self.assertGreater(
            reads_with_data, 1,
            "Expected the response in more than one chunk",
        )
        print(f"  PASSED ({reads_with_data} chunks, {total_bytes} bytes)")

    # ------------------------------------------------------------------
    # test_03: [DONE] is the final non-empty data: line
    # ------------------------------------------------------------------

    def test_03_done_sentinel_always_last(self):
        """On a healthy stream, ``data: [DONE]`` is the last data line."""
        print("\nTest: [DONE] sentinel is last")
        api_url = NODES["node1"]["api"]

        resp = _stream_request(
            api_url, [{"role": "user", "content": "done sentinel check"}],
        )
        self.assertEqual(resp.status_code, 200)

        data_lines = []
        for raw in resp.iter_lines():
            if not raw:
                continue
            decoded = raw.decode("utf-8")
            if decoded.startswith("data: "):
                data_lines.append(decoded)

        self.assertTrue(data_lines, "Expected at least one data: line")
        self.assertEqual(
            data_lines[-1], "data: [DONE]",
            f"Last data: line must be [DONE], got: {data_lines[-1]!r}",
        )
        # And no data: line may appear after it (redundant given [-1] above,
        # but makes the intent explicit).
        done_idx = data_lines.index("data: [DONE]")
        self.assertEqual(
            done_idx, len(data_lines) - 1,
            "Found data: lines after [DONE]",
        )
        print(f"  PASSED ({len(data_lines)} data lines)")

    # ------------------------------------------------------------------
    # test_04: Mid-stream interruption (reset mode)
    # ------------------------------------------------------------------

    def test_04_stream_interruption_mid_response(self):
        """reset mode truncates the stream; next request still works."""
        print("\nTest: Stream interruption mid-response (reset mode)")
        api_url = NODES["node1"]["api"]

        for bid in MOCK_BACKEND_PORTS:
            _clear_debug_requests(bid)

        # Task instructs us to forward ``X-Mock-Failure-Mode: reset`` through
        # the chat request and re-verify via /debug/requests.  Ranvier
        # currently constructs a fresh header set for the backend hop
        # (see test_http_pipeline.py::test_02 notes), so we also set the
        # sticky admin mode as a reliable fallback.  After the call we
        # inspect /debug/requests to see whether the header survived.
        _set_all_failure_modes("reset")
        test_id = f"stream-reset-{uuid.uuid4()}"

        partial_seen = False
        done_seen = False
        raised = None
        try:
            resp = _stream_request(
                api_url,
                [{"role": "user", "content": "interrupt this please"}],
                extra_headers={
                    "X-Mock-Failure-Mode": "reset",
                    "X-Request-ID": test_id,
                },
                timeout=10,
            )
            # Headers may arrive with 200 before the server aborts.
            for raw in resp.iter_lines():
                if not raw:
                    continue
                decoded = raw.decode("utf-8")
                if decoded == "data: [DONE]":
                    done_seen = True
                elif decoded.startswith("data: "):
                    partial_seen = True
        except (
            requests.exceptions.ChunkedEncodingError,
            requests.exceptions.ConnectionError,
        ) as e:
            raised = e
        finally:
            _set_all_failure_modes("none")

        # Confirm whether the header propagated to the backend.  Informative
        # only — the actual assertion is on client-observed behaviour.
        _bid, entry = _find_request_by_id(test_id)
        if entry is not None:
            fwd = entry.get("headers", {}).get("X-Mock-Failure-Mode")
            print(f"  X-Mock-Failure-Mode forwarded to backend: {fwd!r}")

        self.assertFalse(
            done_seen and raised is None,
            "reset mode must not produce a clean [DONE] stream — "
            "either the stream should truncate or the client should raise",
        )
        # Must see evidence of an interruption.  Either:
        #   (a) a chunked-encoding / connection error was raised, OR
        #   (b) we saw some data but never the [DONE] sentinel.
        self.assertTrue(
            raised is not None or (partial_seen and not done_seen),
            f"Expected interruption, got partial_seen={partial_seen}, "
            f"done_seen={done_seen}, raised={raised!r}",
        )

        # Follow-up: a fresh healthy request must still succeed.
        status, text, _ = send_chat_request(
            api_url, [{"role": "user", "content": "post-reset healthy check"}],
        )
        self.assertEqual(
            status, 200,
            f"Ranvier should recover after a reset; got status={status}",
        )
        self.assertTrue(text, "Post-reset response body should be non-empty")
        print("  PASSED")

    # ------------------------------------------------------------------
    # test_05: tokens arrive as the backend sends them
    # ------------------------------------------------------------------

    def test_05_first_token_is_not_held_back(self):
        """Each token should reach the client when the backend sends it.

        The mock sends one token every ``gap_s``. The same request goes to the
        mock directly and through Ranvier, and every event has to arrive less
        than one gap later through Ranvier. If Ranvier holds a short reply back
        until it is complete, the first token arrives with the last one.
        """
        print("\nTest: First token is not held back")
        gap_s = 0.5
        _set_all_latencies(int(gap_s * 1000))
        self.addCleanup(_set_all_latencies, 0)

        direct = self._event_times(f"http://{DOCKER_HOST}:{MOCK_BACKEND_PORTS[1]}")
        routed = self._event_times(NODES["node1"]["api"])
        for name, times in (("mock, direct", direct), ("via Ranvier", routed)):
            print(f"  {name:>12}: " + " ".join(f"{t:.2f}s" for t in times))

        # Without this, a mock or client that buffers would hide the problem.
        self.assertLess(direct[0], gap_s, "The mock itself did not stream")
        self.assertGreater(direct[-1], 3 * gap_s, "The mock did not slow down")

        self.assertEqual(len(routed), len(direct))
        lags = [r - d for r, d in zip(routed, direct)]
        self.assertLess(
            lags[0], gap_s,
            f"Ranvier held the first token back for {lags[0]:.2f}s "
            f"(the whole reply took {routed[-1]:.2f}s)",
        )
        self.assertLess(
            max(lags), gap_s, f"Ranvier held a later token back for {max(lags):.2f}s",
        )
        print(f"  PASSED (first token {lags[0]:.3f}s later, worst {max(lags):.3f}s)")

    def _event_times(self, api_url: str) -> list:
        """Send one request; return the seconds until each SSE event arrived."""
        start = time.monotonic()
        resp = _stream_request(
            api_url, [{"role": "user", "content": "first token timing"}],
        )
        self.assertEqual(resp.status_code, 200)
        return [time.monotonic() - start for line in resp.iter_lines() if line]

    # ------------------------------------------------------------------
    # test_06: >1 MB request body
    # ------------------------------------------------------------------

    def test_06_large_request_body_over_1mb(self):
        """A >1 MB honest request body streams a successful completion."""
        print("\nTest: Large request body (>1 MB)")
        api_url = NODES["node1"]["api"]

        for bid in MOCK_BACKEND_PORTS:
            _clear_debug_requests(bid)

        # Distinct from test_negative_paths.py::test_05b_oversized_request_body
        # which exercises a fraudulent 200 MB Content-Length over a raw
        # socket.  This test targets the honest >1 MB case.
        padding_size = int(1.5 * 1024 * 1024)  # 1.5 MB
        padding = ("lorem ipsum dolor sit amet " * 60_000)[:padding_size]
        self.assertGreater(len(padding), 1024 * 1024)

        test_id = f"stream-large-req-{uuid.uuid4()}"
        messages = [
            {"role": "system", "content": "you are a helpful assistant"},
            {"role": "user", "content": f"Please echo: {padding}"},
        ]
        serialized_len = len(json.dumps({"messages": messages}))
        self.assertGreater(
            serialized_len, 1024 * 1024,
            "Test setup error: serialised messages should exceed 1 MB",
        )

        status, text, resp_headers = send_chat_request(
            api_url,
            messages,
            extra_headers={"X-Request-ID": test_id},
            timeout=60,
        )
        self.assertEqual(
            status, 200,
            f"Expected 200 for a ~{serialized_len // 1024} KB body, got {status}",
        )
        self.assertTrue(text, "Expected non-empty streamed response body")

        bid, entry = _find_request_by_id(test_id)
        self.assertIsNotNone(
            entry,
            f"Forwarded request {test_id} not found in any backend's "
            "/debug/requests",
        )
        forwarded = json.loads(entry["body"])
        forwarded_last = forwarded["messages"][-1]["content"]
        original_last = messages[-1]["content"]

        # Token-forwarding rewriting can shift body size slightly but must
        # not truncate the 1.5 MB payload.  Allow ±10 % slack.
        ratio = len(forwarded_last) / len(original_last)
        self.assertGreater(
            ratio, 0.9,
            f"Forwarded last-message content length {len(forwarded_last)} "
            f"differs too much from original {len(original_last)} (ratio={ratio:.3f})",
        )
        print(
            f"  PASSED (serialised request ~{serialized_len // 1024} KB, "
            f"forwarded content {len(forwarded_last) // 1024} KB, ratio={ratio:.3f})"
        )

    # ------------------------------------------------------------------
    # test_07: >10 MB streamed response, memory stable
    # ------------------------------------------------------------------

    def test_07_large_streaming_response_over_10mb(self):
        """A >10 MB streamed response is consumed without unbounded memory growth."""
        print("\nTest: Large streaming response (>10 MB)")

        extra_bytes = 12 * 1024 * 1024
        _set_all_reply_bytes(extra_bytes)
        self.addCleanup(_set_all_reply_bytes, 0)

        rss_before_kb = _read_vm_rss_kb()
        resp = _stream_request(
            NODES["node1"]["api"],
            [{"role": "user", "content": "stream big please"}],
            timeout=60,
        )
        self.assertEqual(resp.status_code, 200)

        total_bytes = 0
        last_nonempty = b""
        for raw in resp.iter_lines():
            if not raw:
                continue
            total_bytes += len(raw)
            last_nonempty = raw
        rss_delta_mb = (_read_vm_rss_kb() - rss_before_kb) / 1024.0

        self.assertGreater(total_bytes, extra_bytes)
        self.assertEqual(last_nonempty, b"data: [DONE]")
        self.assertLess(
            rss_delta_mb, 50.0,
            f"RSS grew by {rss_delta_mb:.1f} MB while streaming "
            f"{total_bytes / (1024*1024):.1f} MB - memory not bounded",
        )
        print(f"  PASSED ({total_bytes / (1024*1024):.1f} MB)")

    # ------------------------------------------------------------------
    # test_08: a client that stops reading (BACKLOG section 31)
    # ------------------------------------------------------------------

    def test_08_client_that_stops_reading_is_dropped(self):
        """A client that stops reading is dropped; one that reads slowly is not.

        Both ask for a reply that is larger than every buffer on the way, so
        Ranvier has to wait for each of them. The slow one takes several times
        the limit.
        """
        print("\nTest: Client that stops reading is dropped, slow client is not")
        reply_bytes = 80 * 1024 * 1024
        rate = 4 * 1024 * 1024  # bytes per second: 20 s for the slow client
        metrics_url = NODES["node1"]["metrics"]
        _set_all_reply_bytes(reply_bytes)
        self.addCleanup(_set_all_reply_bytes, 0)

        self._wait_for_active_requests(metrics_url, 0, timeout_s=10)
        slow_result = {}
        slow_socket = self._open_raw_stream("slow client")
        slow = threading.Thread(
            target=lambda: slow_result.update(self._read_raw_stream(slow_socket, rate)),
            daemon=True,
        )
        slow.start()
        stalled_socket = self._open_raw_stream("client that stops reading")
        start = time.monotonic()
        self._wait_for_active_requests(metrics_url, 2, timeout_s=4)

        # One of the two requests ends: the stalled one, as the rest shows.
        limit = self.CLIENT_STALL_TIMEOUT_S
        self._wait_for_active_requests(metrics_url, 1, timeout_s=limit + 7)
        elapsed = time.monotonic() - start
        print(f"  A request ended after {elapsed:.1f}s (limit {limit}s)")
        self.assertGreater(elapsed, limit - 1, "Dropped before the limit")
        self.assertTrue(slow.is_alive(), "The slow client ended first")

        # What was already on its way is still delivered, but not the whole reply.
        stalled_result = self._read_raw_stream(stalled_socket)
        print(f"  Stalled client: {stalled_result}")
        self.assertFalse(stalled_result["done"], "The stalled client was not dropped")
        self.assertLess(stalled_result["received"], reply_bytes)

        slow.join(timeout=60)
        self.assertFalse(slow.is_alive(), "The slow client is still waiting")
        print(f"  Slow client: {slow_result}")
        self.assertTrue(slow_result.get("done"), "The slow client was cut off")
        self.assertGreater(slow_result["received"], reply_bytes)
        self.assertGreater(slow_result["seconds"], 2 * limit)

        # Nothing is left behind, and the node keeps serving.
        self._wait_for_active_requests(metrics_url, 0, timeout_s=10)
        _set_all_reply_bytes(0)
        status, text, _ = send_chat_request(
            NODES["node1"]["api"], [{"role": "user", "content": "still serving?"}],
        )
        self.assertEqual(status, 200)
        self.assertTrue(text)
        print("  PASSED")

    def _wait_for_active_requests(self, metrics_url, expected, timeout_s):
        """Wait until node1 is working on exactly ``expected`` requests."""
        deadline = time.monotonic() + timeout_s
        while True:
            active = sum_metric_by_substring(metrics_url, "active_proxy_requests")
            if active == expected:
                return
            if time.monotonic() > deadline:
                self.fail(f"{active:.0f} active requests after {timeout_s}s, "
                          f"expected {expected}")
            time.sleep(0.1)

    def _open_raw_stream(self, content):
        """Send a chat request over a plain socket and return the socket, unread."""
        url = urlparse(NODES["node1"]["api"])
        sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.addCleanup(sock.close)
        # Fixed and small, so that it fills up quickly. Has to precede connect().
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 64 * 1024)
        sock.settimeout(30)
        sock.connect((url.hostname, url.port))
        body = json.dumps({
            "model": "test-model", "stream": True,
            "messages": [{"role": "user", "content": content}],
        })
        sock.sendall((
            "POST /v1/chat/completions HTTP/1.1\r\n"
            f"Host: {url.netloc}\r\n"
            "Content-Type: application/json\r\n"
            f"Content-Length: {len(body)}\r\n"
            "Connection: close\r\n\r\n"
            f"{body}"
        ).encode())
        return sock

    @staticmethod
    def _read_raw_stream(sock, bytes_per_second=None):
        """Read a reply to its end, at a limited speed if one is given."""
        start = time.monotonic()
        received = 0
        tail = b""
        try:
            while b"data: [DONE]" not in tail:
                data = sock.recv(64 * 1024)
                if not data:
                    break
                received += len(data)
                tail = (tail + data)[-64:]
                if bytes_per_second:
                    ahead = received / bytes_per_second - (time.monotonic() - start)
                    if ahead > 0:
                        time.sleep(ahead)
        except ConnectionResetError:
            pass  # also an end
        return {"received": received, "done": b"data: [DONE]" in tail,
                "seconds": round(time.monotonic() - start, 1)}


if __name__ == "__main__":
    unittest.main()
