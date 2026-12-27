// Ranvier Core - drop_stalled_clients() against real sockets
//
// Regression test for BACKLOG section 31: a client that stays connected without
// reading its reply must not block the write for good. A client that reads slowly,
// for several times the limit, must get everything.
//
// Like deadline_io_test this boots the reactor from its own main() and asserts on
// what the run recorded. `--smp 1` keeps the listener and the clients on one shard.
// api_listener_test covers the same through the HTTP server, with and without TLS.

#include "client_stall_timeout.hpp"

#include <gtest/gtest.h>

#include <seastar/core/app-template.hh>
#include <seastar/core/coroutine.hh>
#include <seastar/core/future.hh>
#include <seastar/core/iostream.hh>
#include <seastar/core/seastar.hh>
#include <seastar/core/sleep.hh>
#include <seastar/core/when_all.hh>
#include <seastar/net/api.hh>

#include <sys/socket.h>

#include <cerrno>
#include <chrono>
#include <iostream>
#include <string>
#include <system_error>
#include <utility>

namespace {

using namespace std::chrono_literals;
using Steady = std::chrono::steady_clock;

constexpr auto kLimit = 500ms;
constexpr size_t kLargeReply = 32 * 1024 * 1024;  // more than the kernel buffers for a client that stops reading
constexpr size_t kPiece = 16 * 1024;

struct Observed {
    bool finished = false;

    int stalled_error = 0;
    Steady::duration stalled_for{};
    bool stalled_input_closed = false;

    size_t slow_sent = 0;
    size_t slow_received = 0;
    Steady::duration slow_took{};

    std::string idle_received;
};
Observed g_obs;

seastar::server_socket listen_on_loopback() {
    seastar::listen_options options;
    options.reuse_address = true;
    return seastar::listen(
        seastar::socket_address(seastar::ipv4_addr("127.0.0.1", 0)), options);
}

// Fixed and small, so that a buffer fills up quickly and does not grow.
void set_small_buffer(seastar::connected_socket* socket, int option) {
    int size = 64 * 1024;
    socket->set_sockopt(SOL_SOCKET, option, &size, sizeof(size));
}

struct Connected {
    seastar::connected_socket client;
    seastar::connected_socket server;  // the side Ranvier would write the reply to
};

seastar::future<Connected> connect_pair() {
    auto listener = ranvier::drop_stalled_clients(listen_on_loopback(), kLimit);
    auto accepted = listener.accept();
    auto client = co_await seastar::connect(listener.local_address());
    auto server = co_await std::move(accepted);
    set_small_buffer(&client, SO_RCVBUF);
    set_small_buffer(&server.connection, SO_SNDBUF);
    co_return Connected{std::move(client), std::move(server.connection)};
}

// Writes `size` bytes and flushes each piece, as the proxy does. Returns the error
// code that ended it, or 0.
seastar::future<int> send_reply(seastar::output_stream<char>* out, size_t size) {
    const std::string piece(kPiece, 'x');
    int error = 0;
    try {
        for (size_t sent = 0; sent < size; sent += piece.size()) {
            co_await out->write(piece);
            co_await out->flush();
        }
    } catch (const std::system_error& e) {
        error = e.code().value();
    }
    try {
        co_await out->close();
    } catch (const std::system_error& e) {
        error = error ? error : e.code().value();
    }
    co_return error;
}

seastar::future<> client_that_never_reads() {
    auto pair = co_await connect_pair();
    auto out = pair.server.output();
    const auto start = Steady::now();
    g_obs.stalled_error = co_await send_reply(&out, kLargeReply);
    g_obs.stalled_for = Steady::now() - start;

    // The server also waits for the connection's next request: that must end too.
    auto in = pair.server.input();
    auto next_request = co_await in.read();
    g_obs.stalled_input_closed = next_request.empty();
    co_await in.close();
}

// Reads until the other side closes, with a break after every `bytes_per_break`
// bytes. Returns how much arrived.
seastar::future<size_t> read_all(seastar::connected_socket* socket, size_t bytes_per_break) {
    auto in = socket->input();
    size_t total = 0;
    size_t next_break = bytes_per_break;
    while (true) {
        auto buf = co_await in.read();
        if (buf.empty()) {
            break;
        }
        total += buf.size();
        if (total >= next_break) {
            next_break += bytes_per_break;
            co_await seastar::sleep(50ms);
        }
    }
    co_await in.close();
    co_return total;
}

seastar::future<> client_that_reads_slowly() {
    auto pair = co_await connect_pair();
    auto out = pair.server.output();
    const auto start = Steady::now();
    auto received = read_all(&pair.client, 64 * 1024);
    constexpr size_t reply = 3 * 1024 * 1024;  // 48 breaks, 2.4 s
    const int error = co_await send_reply(&out, reply);
    g_obs.slow_took = Steady::now() - start;
    g_obs.slow_sent = error == 0 ? reply : 0;
    g_obs.slow_received = co_await std::move(received);
}

seastar::future<> idle_client() {
    auto pair = co_await connect_pair();
    auto out = pair.server.output();
    auto in = pair.client.input();
    for (const char* message : {"one", "two"}) {
        co_await out.write(message);
        co_await out.flush();
        auto buf = co_await in.read();
        g_obs.idle_received.append(buf.get(), buf.size());
        co_await seastar::sleep(2 * kLimit);  // nothing is waiting to be sent
    }
    co_await out.close();
    co_await in.close();
}

seastar::future<> run_all() {
    co_await seastar::when_all_succeed(
        client_that_never_reads(), client_that_reads_slowly(), idle_client())
        .discard_result();
    g_obs.finished = true;
}

}  // namespace

TEST(ClientStallTimeout, ClientThatNeverReadsIsDropped) {
    ASSERT_TRUE(g_obs.finished) << "the reactor run did not complete";
    EXPECT_EQ(g_obs.stalled_error, EPIPE) << "must look like a client that disconnected";
    EXPECT_GE(g_obs.stalled_for, kLimit / 2) << "dropped too early";
    EXPECT_TRUE(g_obs.stalled_input_closed);
}

TEST(ClientStallTimeout, SlowClientGetsEverything) {
    ASSERT_TRUE(g_obs.finished) << "the reactor run did not complete";
    ASSERT_GT(g_obs.slow_took, 2 * kLimit) << "not slow enough to prove anything";
    ASSERT_GT(g_obs.slow_sent, 0u) << "a client that was still reading was dropped";
    EXPECT_EQ(g_obs.slow_received, g_obs.slow_sent);
}

TEST(ClientStallTimeout, IdleClientIsKept) {
    ASSERT_TRUE(g_obs.finished) << "the reactor run did not complete";
    EXPECT_EQ(g_obs.idle_received, "onetwo");
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);

    // gtest_discover_tests lists the cases at build time: no reactor for that.
    for (int i = 1; i < argc; ++i) {
        if (argv[i] != nullptr && std::string(argv[i]) == "--gtest_list_tests") {
            return RUN_ALL_TESTS();
        }
    }

    seastar::app_template::seastar_options opts;
    opts.name = "client_stall_timeout_test";
    seastar::app_template app(std::move(opts));

    char arg0[]          = "client_stall_timeout_test";
    char arg_smp_flag[]  = "--smp";
    char arg_smp_val[]   = "1";
    char arg_mem_flag[]  = "--memory";
    char arg_mem_val[]   = "256M";
    char arg_lock_flag[] = "--lock-memory";
    char arg_lock_val[]  = "0";
    char arg_overprov[]  = "--overprovisioned";
    char* app_argv[] = {
        arg0,
        arg_smp_flag,  arg_smp_val,
        arg_mem_flag,  arg_mem_val,
        arg_lock_flag, arg_lock_val,
        arg_overprov,
        nullptr,
    };
    int app_argc = static_cast<int>(sizeof(app_argv) / sizeof(app_argv[0])) - 1;

    int reactor_rc = app.run(app_argc, app_argv, []() -> seastar::future<> {
        return run_all();
    });
    if (reactor_rc != 0) {
        std::cerr << "Seastar reactor exited with rc=" << reactor_rc
                  << "; the gtest assertions will surface the failure mode.\n";
    }
    return RUN_ALL_TESTS();
}
