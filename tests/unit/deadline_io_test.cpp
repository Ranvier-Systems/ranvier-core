// Ranvier Core - read_with_deadline(), write_with_deadline() and
// ConnectionBundle::close() against real sockets
//
// Regression test for BACKLOG section 31: a read or write that outlives its
// deadline must be finished, not abandoned, before the caller destroys the
// connection. A loopback peer accepts and then never answers, or never reads;
// every round times out, closes and destroys the connection straight away. Under
// `make sanitize-test` an operation left pending shows up as a use-after-free, and
// without the shutdown it never resolves at all.
//
// Like cross_shard_exception_propagation_test this boots the reactor from its
// own main() and asserts on what the run recorded. `--smp 1` keeps the listener
// and the client on one shard.

#include "connection_pool.hpp"
#include "deadline_io.hpp"

#include <gtest/gtest.h>

#include <seastar/core/app-template.hh>
#include <seastar/core/coroutine.hh>
#include <seastar/core/future.hh>
#include <seastar/core/iostream.hh>
#include <seastar/core/lowres_clock.hh>
#include <seastar/core/seastar.hh>
#include <seastar/core/sleep.hh>
#include <seastar/core/sstring.hh>
#include <seastar/net/api.hh>

#include <linux/tcp.h>  // not <netinet/tcp.h>: its tcp_info lacks tcpi_notsent_bytes
#include <netinet/in.h>
#include <sys/socket.h>

#include <chrono>
#include <iostream>
#include <string>
#include <utility>

namespace {

using namespace std::chrono_literals;

constexpr int kSilentRounds = 20;
constexpr auto kSilentDeadline = 50ms;

struct Observed {
    bool finished = false;
    int timeouts = 0;
    int early_timeouts = 0;
    std::string label;
    std::string first;
    std::string after_old_deadline;
    bool eof = false;

    int write_timeouts = 0;
    int early_write_timeouts = 0;
    std::string write_label;
    bool closed_after_write_timeout = true;

    bool socket_filled = false;
    size_t written_before_close = 0;
    size_t received_after_close = 0;

    size_t reading_peer_received = 0;
    bool empty_bundle_closed = false;
};
Observed g_obs;

seastar::server_socket listen_on_loopback() {
    seastar::listen_options options;
    options.reuse_address = true;
    return seastar::listen(
        seastar::socket_address(seastar::ipv4_addr("127.0.0.1", 0)), options);
}

seastar::future<> silent_peer() {
    auto listener = listen_on_loopback();
    for (int i = 0; i < kSilentRounds; ++i) {
        auto accepted = listener.accept();
        auto conn = co_await seastar::connect(listener.local_address());
        auto peer = co_await std::move(accepted);  // open and silent
        auto in = conn.input();

        const auto start = std::chrono::steady_clock::now();
        try {
            (void)co_await ranvier::read_with_deadline(
                &conn, &in, seastar::lowres_clock::now() + kSilentDeadline, "silent peer");
        } catch (const ranvier::request_timeout_error& e) {
            ++g_obs.timeouts;
            g_obs.label = e.label();
        }
        // lowres_clock ticks every 10 ms, so allow one tick of slack.
        if (std::chrono::steady_clock::now() - start < kSilentDeadline - 10ms) {
            ++g_obs.early_timeouts;
        }
        co_await in.close();
    }
    // Let the kernel deliver anything a dropped connection left behind.
    co_await seastar::sleep(100ms);
}

seastar::future<> answering_peer() {
    auto listener = listen_on_loopback();
    auto accepted = listener.accept();
    auto conn = co_await seastar::connect(listener.local_address());
    auto peer = co_await std::move(accepted);
    auto in = conn.input();
    auto peer_out = peer.connection.output();

    auto first = ranvier::read_with_deadline(
        &conn, &in, seastar::lowres_clock::now() + 200ms, "first");
    co_await peer_out.write("one");
    co_await peer_out.flush();
    auto buf = co_await std::move(first);
    g_obs.first = std::string(buf.get(), buf.size());

    // Past the first read's deadline: its timer must not fire on this socket.
    co_await seastar::sleep(300ms);
    auto second = ranvier::read_with_deadline(
        &conn, &in, seastar::lowres_clock::now() + 2s, "second");
    co_await peer_out.write("two");
    co_await peer_out.flush();
    buf = co_await std::move(second);
    g_obs.after_old_deadline = std::string(buf.get(), buf.size());

    co_await peer_out.close();
    peer.connection.shutdown_output();
    buf = co_await ranvier::read_with_deadline(
        &conn, &in, seastar::lowres_clock::now() + 2s, "eof");
    g_obs.eof = buf.empty();
    co_await in.close();
}

constexpr int kStalledRounds = 5;
constexpr auto kStalledDeadline = 100ms;
constexpr size_t kLargeWrite = 8 * 1024 * 1024;  // more than the kernel buffers for a peer that never reads

struct Connected {
    ranvier::ConnectionBundle bundle;
    seastar::connected_socket peer;
};

seastar::future<Connected> connect_pair() {
    auto listener = listen_on_loopback();
    auto accepted = listener.accept();
    auto conn = co_await seastar::connect(listener.local_address());
    auto peer = co_await std::move(accepted);
    conn.set_nodelay(true);
    int send_buffer = 64 * 1024;  // fixed, so that it fills up quickly and does not grow
    conn.set_sockopt(SOL_SOCKET, SO_SNDBUF, &send_buffer, sizeof(send_buffer));
    auto in = conn.input();
    auto out = conn.output();
    ranvier::ConnectionBundle bundle(
        std::move(conn), std::move(in), std::move(out), listener.local_address());
    co_return Connected{std::move(bundle), std::move(peer.connection)};
}

// Reads until the other side closes, and returns how much arrived.
seastar::future<size_t> drain(seastar::connected_socket* socket) {
    auto in = socket->input();
    size_t total = 0;
    while (true) {
        auto buf = co_await in.read();
        if (buf.empty()) {
            break;
        }
        total += buf.size();
    }
    co_await in.close();
    co_return total;
}

seastar::future<> peer_that_stops_reading() {
    const std::string body(kLargeWrite, 'x');
    for (int i = 0; i < kStalledRounds; ++i) {
        auto pair = co_await connect_pair();
        const auto start = std::chrono::steady_clock::now();
        try {
            co_await ranvier::write_with_deadline(
                &pair.bundle.fd, &pair.bundle.out, body,
                seastar::lowres_clock::now() + kStalledDeadline, "stalled peer");
        } catch (const ranvier::request_timeout_error& e) {
            ++g_obs.write_timeouts;
            g_obs.write_label = e.label();
        }
        // Loose, because lowres_clock lags behind when the reactor was busy.
        if (std::chrono::steady_clock::now() - start < kStalledDeadline / 2) {
            ++g_obs.early_write_timeouts;
        }
        // As the proxy does: mark it unusable, then close it.
        pair.bundle.is_valid = false;
        co_await pair.bundle.close();
        g_obs.closed_after_write_timeout &= pair.bundle.is_closed;
    }
    co_await seastar::sleep(100ms);
}

// The bytes the kernel holds because the peer's receive window is full.
unsigned unsent_bytes(seastar::connected_socket* socket) {
    tcp_info info{};
    socket->get_sockopt(IPPROTO_TCP, TCP_INFO, &info, sizeof(info));
    return info.tcpi_notsent_bytes;
}

seastar::future<> close_with_a_flush_pending() {
    auto pair = co_await connect_pair();
    const std::string piece(4096, 'x');
    // Send until the kernel takes no more, seen twice in a row. The last flush is
    // then stuck, which flush() does not report: it always returns at once. The
    // stream has room for these two pieces; a third would block the write.
    unsigned before = 0;
    int unchanged = 0;
    for (int i = 0; i < 5000 && unchanged < 2; ++i) {
        co_await pair.bundle.out.write(piece);
        co_await pair.bundle.out.flush();
        g_obs.written_before_close += piece.size();
        co_await seastar::sleep(1ms);
        const unsigned now = unsent_bytes(&pair.bundle.fd);
        unchanged = (now > 0 && now == before) ? unchanged + 1 : 0;
        before = now;
    }
    g_obs.socket_filled = unchanged == 2;
    pair.bundle.is_valid = false;
    co_await pair.bundle.close();  // must not wait for the peer
    co_await pair.bundle.close();  // and must be safe to repeat
    {
        auto dropped = std::move(pair.bundle);
    }
    g_obs.received_after_close = co_await drain(&pair.peer);
}

seastar::future<> peer_that_reads() {
    auto pair = co_await connect_pair();
    auto received = drain(&pair.peer);
    const std::string body(kLargeWrite, 'x');
    co_await ranvier::write_with_deadline(
        &pair.bundle.fd, &pair.bundle.out, body,
        seastar::lowres_clock::now() + 1s, "first");
    // Past that deadline: its timer must not fire on this socket.
    co_await seastar::sleep(1200ms);
    co_await ranvier::write_with_deadline(
        &pair.bundle.fd, &pair.bundle.out, body,
        seastar::lowres_clock::now() + 5s, "second");
    // Closing must not lose what a completed write handed to the kernel.
    co_await pair.bundle.close();
    g_obs.reading_peer_received = co_await std::move(received);

    ranvier::ConnectionBundle never_connected;
    co_await never_connected.close();
    g_obs.empty_bundle_closed = true;
}

seastar::future<> run_all() {
    co_await silent_peer();
    co_await answering_peer();
    co_await peer_that_stops_reading();
    co_await close_with_a_flush_pending();
    co_await peer_that_reads();
    g_obs.finished = true;
}

}  // namespace

TEST(DeadlineRead, SilentPeerTimesOutAndConnectionCanBeDestroyed) {
    ASSERT_TRUE(g_obs.finished) << "the reactor run did not complete";
    EXPECT_EQ(g_obs.timeouts, kSilentRounds);
    EXPECT_EQ(g_obs.early_timeouts, 0);
    EXPECT_EQ(g_obs.label, "silent peer");
}

TEST(DeadlineRead, AnsweredReadsAreUnaffected) {
    ASSERT_TRUE(g_obs.finished) << "the reactor run did not complete";
    EXPECT_EQ(g_obs.first, "one");
    EXPECT_EQ(g_obs.after_old_deadline, "two");
    EXPECT_TRUE(g_obs.eof) << "a peer's close is EOF, not a timeout";
}

TEST(DeadlineWrite, StalledPeerTimesOutAndConnectionCanBeDestroyed) {
    ASSERT_TRUE(g_obs.finished) << "the reactor run did not complete";
    EXPECT_EQ(g_obs.write_timeouts, kStalledRounds);
    EXPECT_EQ(g_obs.early_write_timeouts, 0);
    EXPECT_EQ(g_obs.write_label, "stalled peer");
    EXPECT_TRUE(g_obs.closed_after_write_timeout) << "an invalid connection must still be closed";
}

TEST(DeadlineWrite, CompletedWritesAreUnaffected) {
    ASSERT_TRUE(g_obs.finished) << "the reactor run did not complete";
    EXPECT_EQ(g_obs.reading_peer_received, 2 * kLargeWrite);
}

TEST(ConnectionBundleClose, DoesNotWaitForAStalledPeer) {
    ASSERT_TRUE(g_obs.finished) << "the reactor run did not complete";
    ASSERT_TRUE(g_obs.socket_filled) << "the test did not manage to fill the socket";
    EXPECT_LT(g_obs.received_after_close, g_obs.written_before_close)
        << "no flush was pending, so this run proves nothing";
    EXPECT_TRUE(g_obs.empty_bundle_closed);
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
    opts.name = "deadline_io_test";
    seastar::app_template app(std::move(opts));

    char arg0[]          = "deadline_io_test";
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
