// Ranvier Core - read_with_deadline() against a real socket
//
// Regression test for BACKLOG section 31: a read that outlives its deadline must
// be finished, not abandoned, before the caller destroys the connection. A
// loopback peer accepts and never answers; every round times out, closes and
// destroys the connection straight away. Under `make sanitize-test` a read left
// pending shows up as a use-after-free, and without the shutdown the read never
// resolves at all.
//
// Like cross_shard_exception_propagation_test this boots the reactor from its
// own main() and asserts on what the run recorded. `--smp 1` keeps the listener
// and the client on one shard.

#include "deadline_read.hpp"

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

seastar::future<> run_all() {
    co_await silent_peer();
    co_await answering_peer();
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

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);

    // gtest_discover_tests lists the cases at build time: no reactor for that.
    for (int i = 1; i < argc; ++i) {
        if (argv[i] != nullptr && std::string(argv[i]) == "--gtest_list_tests") {
            return RUN_ALL_TESTS();
        }
    }

    seastar::app_template::seastar_options opts;
    opts.name = "deadline_read_test";
    seastar::app_template app(std::move(opts));

    char arg0[]          = "deadline_read_test";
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
