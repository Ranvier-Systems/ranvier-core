// Ranvier Core - Drop clients that have stopped reading (see the header)
//
// Seastar's HTTP server does not give a handler the client's socket, and a blocked
// write can only be ended by shutting that socket down. So the check sits below the
// server, and below TLS: the listener hands out sockets whose sink watches its own
// writes.
//
// The kernel's TCP_USER_TIMEOUT looks like the same rule, but it also drops clients
// that are still reading: its clock is only reset once the client's window has room
// for everything at the head of the send queue, not by smaller progress.

#include "client_stall_timeout.hpp"

#include "logging.hpp"

#include <seastar/core/iostream.hh>
#include <seastar/core/lowres_clock.hh>
#include <seastar/core/seastar.hh>
#include <seastar/core/sharded.hh>
#include <seastar/core/temporary_buffer.hh>
#include <seastar/core/timer.hh>
#include <seastar/net/stack.hh>
#include <seastar/net/tls.hh>

#include <linux/tcp.h>  // not <netinet/tcp.h>: its tcp_info lacks tcpi_bytes_acked
#include <netinet/in.h>

#include <cstdint>
#include <memory>
#include <span>
#include <system_error>
#include <utility>

namespace ranvier {

namespace {

// A blocked write is checked this many times per limit, and the client is dropped
// when that many checks in a row see no progress: 1 to 1.1 times the limit after the
// last progress. Counting checks and not elapsed time means that a pause of this
// process, or of the whole machine, is not held against the client.
constexpr int kChecksPerLimit = 10;

// Watches one blocked write.
class StallWatch {
public:
    StallWatch(seastar::connected_socket* socket, std::chrono::milliseconds limit)
        : _socket(socket), _limit(limit), _acked(bytes_acked()) {
        // Rule #5: no gate needed. The write's continuation owns this object, and the
        // socket outlives the write.
        _timer.set_callback([this] { check(); });
        _timer.arm_periodic(limit / kChecksPerLimit);
    }

private:
    void check() {
        const uint64_t acked = bytes_acked();
        if (acked != _acked) {
            _acked = acked;
            _checks_without_progress = 0;
            return;
        }
        if (++_checks_without_progress < kChecksPerLimit) {
            return;
        }
        _timer.cancel();
        log_proxy.warn("Client {} has accepted no data for {:.1f}s, closing its connection",
                       _socket->remote_address(),
                       std::chrono::duration<double>(_limit).count());
        _socket->shutdown_output();  // fails the blocked write
        _socket->shutdown_input();   // the server is also waiting for the next request
    }

    // Payload bytes the client's system has acknowledged so far.
    uint64_t bytes_acked() const noexcept {
        tcp_info info{};
        try {
            _socket->get_sockopt(IPPROTO_TCP, TCP_INFO, &info, sizeof(info));
        } catch (const std::system_error& e) {
            // No progress then, so the write gets one limit in total.
            log_proxy.warn("Could not read a client connection's progress: {}", e.what());
        }
        return info.tcpi_bytes_acked;
    }

    seastar::connected_socket* _socket;
    std::chrono::milliseconds _limit;
    uint64_t _acked;
    int _checks_without_progress = 0;
    seastar::timer<seastar::lowres_clock> _timer;
};

class StallCheckingSink final : public seastar::data_sink_impl {
public:
    StallCheckingSink(seastar::connected_socket* socket, std::chrono::milliseconds limit)
        : _socket(socket), _limit(limit), _sink(socket->output().detach()) {}

    seastar::temporary_buffer<char> allocate_buffer(size_t size) override {
        return _sink.allocate_buffer(size);
    }

    seastar::future<> put(std::span<seastar::temporary_buffer<char>> data) override {
        auto sent = _sink.put(data);
        if (sent.available()) {
            return sent;  // the kernel took it all: no timer, no allocation
        }
        return sent.finally([watch = std::make_unique<StallWatch>(_socket, _limit)] {});
    }

    seastar::future<> flush() override { return _sink.flush(); }
    seastar::future<> close() override { return _sink.close(); }
    bool can_batch_flushes() const noexcept override { return _sink.can_batch_flushes(); }
    void on_batch_flush_error() noexcept override { _sink.on_batch_flush_error(); }

private:
    seastar::connected_socket* _socket;  // owned by the StallCheckingSocket, which outlives us
    std::chrono::milliseconds _limit;
    seastar::data_sink _sink;
};

class StallCheckingSocket final : public seastar::net::connected_socket_impl {
public:
    StallCheckingSocket(seastar::connected_socket socket, std::chrono::milliseconds limit)
        : _socket(std::move(socket)), _limit(limit) {}

    seastar::data_sink sink() override {
        return seastar::data_sink(std::make_unique<StallCheckingSink>(&_socket, _limit));
    }

    // Everything else is passed on.
    seastar::data_source source() override { return _socket.input().detach(); }
    seastar::data_source source(seastar::connected_socket_input_stream_config config) override {
        return _socket.input(config).detach();
    }
    void shutdown_input() override { _socket.shutdown_input(); }
    void shutdown_output() override { _socket.shutdown_output(); }
    void set_nodelay(bool nodelay) override { _socket.set_nodelay(nodelay); }
    bool get_nodelay() const override { return _socket.get_nodelay(); }
    void set_keepalive(bool keepalive) override { _socket.set_keepalive(keepalive); }
    bool get_keepalive() const override { return _socket.get_keepalive(); }
    void set_keepalive_parameters(const seastar::net::keepalive_params& params) override {
        _socket.set_keepalive_parameters(params);
    }
    seastar::net::keepalive_params get_keepalive_parameters() const override {
        return _socket.get_keepalive_parameters();
    }
    void set_sockopt(int level, int optname, const void* data, size_t len) override {
        _socket.set_sockopt(level, optname, data, len);
    }
    int get_sockopt(int level, int optname, void* data, size_t len) const override {
        return _socket.get_sockopt(level, optname, data, len);
    }
    seastar::socket_address local_address() const noexcept override {
        return _socket.local_address();
    }
    seastar::socket_address remote_address() const noexcept override {
        return _socket.remote_address();
    }
    seastar::future<> wait_input_shutdown() override { return _socket.wait_input_shutdown(); }

private:
    seastar::connected_socket _socket;
    std::chrono::milliseconds _limit;
};

class StallCheckingListener final : public seastar::net::server_socket_impl {
public:
    StallCheckingListener(seastar::server_socket listener, std::chrono::milliseconds limit)
        : _listener(std::move(listener)), _limit(limit) {}

    seastar::future<seastar::accept_result> accept() override {
        return _listener.accept().then([limit = _limit](seastar::accept_result accepted) {
            accepted.connection = seastar::connected_socket(
                std::make_unique<StallCheckingSocket>(std::move(accepted.connection), limit));
            return accepted;
        });
    }
    void abort_accept() override { _listener.abort_accept(); }
    seastar::socket_address local_address() const override { return _listener.local_address(); }

private:
    seastar::server_socket _listener;
    std::chrono::milliseconds _limit;
};

}  // namespace

seastar::server_socket drop_stalled_clients(
    seastar::server_socket listener, std::chrono::milliseconds limit) {
    return seastar::server_socket(
        std::make_unique<StallCheckingListener>(std::move(listener), limit));
}

seastar::future<> listen_and_drop_stalled_clients(
    seastar::httpd::http_server_control& server,
    seastar::socket_address addr,
    seastar::httpd::http_server::server_credentials_ptr credentials,
    std::chrono::milliseconds limit) {
    // What http_server::listen() does, with our listener in between. The server takes
    // a ready-made listener only through the accessor its own tests use.
    return server.server().invoke_on_all(
        [addr, credentials, limit](seastar::httpd::http_server& shard_server) {
            seastar::listen_options options;
            options.reuse_address = true;
            auto listener = drop_stalled_clients(seastar::listen(addr, options), limit);
            if (credentials) {
                listener = seastar::tls::listen(credentials, std::move(listener));
            }
            auto& listeners = seastar::httpd::http_server_tester::listeners(shard_server);
            listeners.push_back(std::move(listener));
            return shard_server.do_accepts(
                static_cast<int>(listeners.size()) - 1, credentials != nullptr);
        });
}

}  // namespace ranvier
