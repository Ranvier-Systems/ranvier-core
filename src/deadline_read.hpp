// Ranvier Core - Socket read with a deadline
//
// Use this, never with_timeout(deadline, in.read()), to bound a read on a
// connected_socket. with_timeout() does not cancel what it wraps: when it fires
// the read is still pending, and a caller that then drops the connection frees
// the stream and the socket state under it. On Seastar's linux-aio and io_uring
// backends the kernel completes that read later, into freed memory
// (BACKLOG section 31).
//
// read_with_deadline() cancels instead of abandoning: at the deadline it shuts
// down the socket's input, which makes the pending read complete, and only then
// resolves. When the returned future is ready, no read is outstanding and the
// caller may close and destroy the connection.

#pragma once

#include "request_timeout.hpp"

#include <seastar/core/future.hh>
#include <seastar/core/iostream.hh>
#include <seastar/core/lowres_clock.hh>
#include <seastar/core/temporary_buffer.hh>
#include <seastar/core/timer.hh>
#include <seastar/net/api.hh>

#include <memory>
#include <utility>

namespace ranvier {

// Reads the next buffer from `in`, the input stream of `socket`. Resolves like
// in->read() (an empty buffer is EOF), or fails with
// request_timeout_error(label) once `deadline` passes. After a timeout the
// socket accepts no more input, so the connection must be closed, not reused.
//
// `socket` and `in` must outlive the returned future: await it before touching
// either. `label` must be a static string.
//
// Continuations rather than a coroutine: this is inline in a header, and
// header-inline coroutines hit a GCC COMDAT bug (see k8s_discovery_service.cpp).
inline seastar::future<seastar::temporary_buffer<char>> read_with_deadline(
    seastar::connected_socket* socket,
    seastar::input_stream<char>* in,
    seastar::lowres_clock::time_point deadline,
    const char* label) {
    using Buffer = seastar::temporary_buffer<char>;

    auto read = in->read();
    if (read.available()) {
        return read;  // data already buffered: no timer, no allocation
    }

    struct Watchdog {
        bool timed_out = false;
        seastar::timer<seastar::lowres_clock> timer;
    };
    auto watchdog = std::make_unique<Watchdog>();
    // Rule #5: no gate needed. The continuation below owns the timer and
    // cancels it before `socket` may be destroyed.
    watchdog->timer.set_callback([w = watchdog.get(), socket] {
        w->timed_out = true;
        socket->shutdown_input();
    });
    watchdog->timer.arm(deadline);

    return read.then_wrapped(
        [watchdog = std::move(watchdog), label](seastar::future<Buffer> result) {
            watchdog->timer.cancel();
            if (watchdog->timed_out) {
                // EOF or an abort caused by our own shutdown: report the timeout.
                result.ignore_ready_future();
                return seastar::make_exception_future<Buffer>(request_timeout_error(label));
            }
            return result;
        });
}

}  // namespace ranvier
