// Ranvier Core - Socket reads and writes with a deadline
//
// Use these, never with_timeout(deadline, in.read()), to bound a read or a write
// on a connected_socket. with_timeout() does not cancel what it wraps: when it
// fires the operation is still pending, and a caller that then drops the
// connection frees the stream and the socket state under it. On Seastar's
// linux-aio and io_uring backends the kernel completes that operation later, into
// freed memory (BACKLOG section 31).
//
// These cancel instead of abandoning: at the deadline they shut down that side of
// the socket, which makes the pending operation complete, and only then resolve.
// When the returned future is ready, the operation is no longer outstanding.

#pragma once

#include "request_timeout.hpp"

#include <seastar/core/future.hh>
#include <seastar/core/iostream.hh>
#include <seastar/core/lowres_clock.hh>
#include <seastar/core/temporary_buffer.hh>
#include <seastar/core/timer.hh>
#include <seastar/net/api.hh>

#include <memory>
#include <string_view>
#include <utility>

namespace ranvier {

namespace detail {

// Resolves like `op`, or fails with request_timeout_error(label) once `deadline`
// passes. `cancel` is called at the deadline and must make `op` complete.
//
// Continuations rather than a coroutine: this is inline in a header, and
// header-inline coroutines hit a GCC COMDAT bug (see k8s_discovery_service.cpp).
template <typename T, typename Cancel>
inline seastar::future<T> cancel_at_deadline(
    seastar::future<T> op,
    seastar::lowres_clock::time_point deadline,
    const char* label,
    Cancel cancel) {
    if (op.available()) {
        return op;  // nothing to wait for: no timer, no allocation
    }

    struct Watchdog {
        bool timed_out = false;
        seastar::timer<seastar::lowres_clock> timer;
    };
    auto watchdog = std::make_unique<Watchdog>();
    // Rule #5: no gate needed. The continuation below owns the timer and cancels
    // it before the caller may destroy the socket.
    watchdog->timer.set_callback([w = watchdog.get(), cancel = std::move(cancel)]() mutable {
        w->timed_out = true;
        cancel();
    });
    watchdog->timer.arm(deadline);

    return op.then_wrapped(
        [watchdog = std::move(watchdog), label](seastar::future<T> result) {
            watchdog->timer.cancel();
            if (watchdog->timed_out) {
                // The result of our own shutdown: report the timeout.
                result.ignore_ready_future();
                return seastar::make_exception_future<T>(request_timeout_error(label));
            }
            return result;
        });
}

}  // namespace detail

// For both functions: the socket and the stream must outlive the returned future,
// so await it before touching either. `label` must be a static string. After a
// timeout the connection must be closed, not reused.

// Reads the next buffer from `in`, the input stream of `socket`. Resolves like
// in->read() (an empty buffer is EOF), or fails with request_timeout_error(label)
// once `deadline` passes.
inline seastar::future<seastar::temporary_buffer<char>> read_with_deadline(
    seastar::connected_socket* socket,
    seastar::input_stream<char>* in,
    seastar::lowres_clock::time_point deadline,
    const char* label) {
    return detail::cancel_at_deadline(
        in->read(), deadline, label, [socket] { socket->shutdown_input(); });
}

// Writes `data`, which is copied, to `out`, the output stream of `socket`.
// Resolves like out->write(), or fails with request_timeout_error(label) once
// `deadline` passes. A peer that has stopped reading would otherwise block a write
// larger than the socket buffers for good.
//
// The end of the data can stay buffered until the caller flushes. That flush needs
// no deadline: on a socket it returns at once and sends in the background.
inline seastar::future<> write_with_deadline(
    seastar::connected_socket* socket,
    seastar::output_stream<char>* out,
    std::string_view data,
    seastar::lowres_clock::time_point deadline,
    const char* label) {
    return detail::cancel_at_deadline(
        out->write(data.data(), data.size()), deadline, label,
        [socket] { socket->shutdown_output(); });
}

}  // namespace ranvier
