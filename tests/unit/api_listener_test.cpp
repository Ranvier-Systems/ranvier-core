// Ranvier Core - listen_on_every_shard() with real HTTP and HTTPS clients
//
// Covers what the API port needs from its listener (BACKLOG section 31): every shard
// answers, with TLS credentials of its own; a client that stops reading is dropped;
// and a client that goes away is recognised as such, also when TLS wraps the error.
//
// Like cross_shard_exception_propagation_test this boots a 2-shard reactor from its
// own main() and asserts on what the run recorded. The clients run on shard 0.

#include "api_listener.hpp"
#include "proxy_retry_policy.hpp"

#include <gtest/gtest.h>

#include <seastar/core/app-template.hh>
#include <seastar/core/coroutine.hh>
#include <seastar/core/future.hh>
#include <seastar/core/iostream.hh>
#include <seastar/core/seastar.hh>
#include <seastar/core/sleep.hh>
#include <seastar/core/smp.hh>
#include <seastar/http/function_handlers.hh>
#include <seastar/http/httpd.hh>
#include <seastar/net/api.hh>
#include <seastar/net/tls.hh>

#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <exception>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using ClientTls = seastar::shared_ptr<seastar::tls::certificate_credentials>;

constexpr auto kStallLimit = 500ms;
constexpr int kClients = 8;  // open at the same time, so that both shards get some
constexpr size_t kLargeReply = 32 * 1024 * 1024;  // more than the kernel buffers for a client that stops reading
constexpr size_t kPiece = 16 * 1024;

// Made by main(), before the reactor starts.
std::string g_cert_pem;
std::string g_key_pem;

// Only touched on shard 0.
struct Observed {
    bool finished = false;
    std::map<std::string, std::set<std::string>> shards;  // which shards answered, by scheme
    std::map<std::string, std::string> replies;           // how each large reply ended, by name
    std::map<std::string, size_t> received;               // by a client that reads, by scheme
};
Observed g_obs;

// What `write` puts out, as a string.
template <typename Write>
std::string to_pem(Write write) {
    std::unique_ptr<BIO, decltype(&BIO_free)> bio(BIO_new(BIO_s_mem()), BIO_free);
    write(bio.get());
    char* data = nullptr;
    const long size = BIO_get_mem_data(bio.get(), &data);
    return std::string(data, static_cast<size_t>(size));
}

void make_certificate() {
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(EVP_RSA_gen(2048), EVP_PKEY_free);
    std::unique_ptr<X509, decltype(&X509_free)> cert(X509_new(), X509_free);
    X509_set_version(cert.get(), 2);  // version 3
    ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), 1);
    X509_gmtime_adj(X509_getm_notBefore(cert.get()), -3600);
    X509_gmtime_adj(X509_getm_notAfter(cert.get()), 24 * 3600);
    X509_set_pubkey(cert.get(), key.get());
    X509_NAME* name = X509_get_subject_name(cert.get());
    X509_NAME_add_entry_by_txt(
        name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>("localhost"), -1, -1, 0);
    X509_set_issuer_name(cert.get(), name);
    X509_sign(cert.get(), key.get(), EVP_sha256());

    g_cert_pem = to_pem([&](BIO* bio) { PEM_write_bio_X509(bio, cert.get()); });
    g_key_pem = to_pem([&](BIO* bio) {
        PEM_write_bio_PrivateKey(bio, key.get(), nullptr, nullptr, 0, nullptr, nullptr);
    });
}

// ---- server ---------------------------------------------------------------

// Sends a large reply, piece by piece as the proxy does, and records how it ended.
seastar::future<> write_large_body(
    seastar::output_stream<char> out, std::string name, std::chrono::milliseconds pause) {
    const std::string piece(kPiece, 'x');
    std::exception_ptr error;
    try {
        for (size_t sent = 0; sent < kLargeReply; sent += piece.size()) {
            co_await out.write(piece);
            co_await out.flush();
            if (pause.count() > 0) {
                co_await seastar::sleep(pause);
            }
        }
    } catch (...) {
        error = std::current_exception();
    }
    try {
        co_await out.close();
    } catch (...) {
        error = error ? error : std::current_exception();
    }
    std::string how = "complete";
    if (error) {
        how = ranvier::connection_error_to_string(ranvier::classify_connection_error(error));
    }
    co_await seastar::smp::submit_to(0, [&name, &how] { g_obs.replies[name] = how; });
}

void add_routes(seastar::httpd::routes& routes) {
    using namespace seastar::httpd;
    using Request = std::unique_ptr<seastar::http::request>;
    using Reply = std::unique_ptr<seastar::http::reply>;
    routes.add(operation_type::GET, url("/shard"), new function_handler(
        future_handler_function([](Request, Reply reply) {
            reply->write_body(
                "txt", seastar::sstring("<" + std::to_string(seastar::this_shard_id()) + ">"));
            return seastar::make_ready_future<Reply>(std::move(reply));
        }), "txt"));
    routes.add(operation_type::GET, url("/large"), new function_handler(
        future_handler_function([](Request request, Reply reply) {
            std::string name(request->get_query_param("name"));
            const auto pause = request->get_query_param("slowly").empty() ? 0ms : 10ms;
            reply->write_body("txt", [name, pause](seastar::output_stream<char>&& out) {
                return write_large_body(std::move(out), name, pause);
            });
            return seastar::make_ready_future<Reply>(std::move(reply));
        }), "txt"));
}

// ---- clients --------------------------------------------------------------

struct Client {
    explicit Client(seastar::connected_socket s)
        : socket(std::move(s)), in(socket.input()), out(socket.output()) {}
    seastar::connected_socket socket;
    seastar::input_stream<char> in;
    seastar::output_stream<char> out;
};

seastar::future<std::unique_ptr<Client>> connect_client(
    seastar::socket_address address, ClientTls tls) {
    seastar::connected_socket socket;
    if (tls) {
        seastar::tls::tls_options options;
        options.bye_timeout = 0s;  // just disconnect when done
        socket = co_await seastar::tls::connect(tls, address, std::move(options));
    } else {
        socket = co_await seastar::connect(address);
    }
    co_return std::make_unique<Client>(std::move(socket));
}

seastar::future<> send_request(Client* client, std::string path) {
    co_await client->out.write(
        "GET " + path + " HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    co_await client->out.flush();
}

seastar::future<> disconnect(std::unique_ptr<Client> client) {
    try {
        co_await client->out.close();
    } catch (const std::exception&) {
        // the server may have closed the connection first
    }
    try {
        co_await client->in.close();
    } catch (const std::exception&) {
        // likewise
    }
}

// Which shards answer when several clients are connected at the same time.
seastar::future<> ask_every_shard(
    std::string scheme, seastar::socket_address address, ClientTls tls) {
    std::vector<std::unique_ptr<Client>> clients;
    for (int i = 0; i < kClients; ++i) {
        clients.push_back(co_await connect_client(address, tls));
    }
    for (auto& client : clients) {
        co_await send_request(client.get(), "/shard");
        std::string reply;
        while (reply.find('>') == std::string::npos) {
            auto buf = co_await client->in.read();
            if (buf.empty()) {
                break;
            }
            reply.append(buf.get(), buf.size());
        }
        const auto start = reply.find('<');
        g_obs.shards[scheme].insert(
            start == std::string::npos ? "no answer" : reply.substr(start + 1, 1));
    }
    for (auto& client : clients) {
        co_await disconnect(std::move(client));
    }
}

seastar::future<> wait_for_reply_to_end(std::string name) {
    for (int i = 0; i < 500 && !g_obs.replies.contains(name); ++i) {
        co_await seastar::sleep(20ms);
    }
}

seastar::future<> client_that_never_reads(
    std::string scheme, seastar::socket_address address, ClientTls tls) {
    auto client = co_await connect_client(address, tls);
    int size = 64 * 1024;  // fixed and small, so that it fills up quickly
    client->socket.set_sockopt(SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
    co_await send_request(client.get(), "/large?name=" + scheme + "-stalled");
    co_await wait_for_reply_to_end(scheme + "-stalled");
    co_await disconnect(std::move(client));
}

seastar::future<> client_that_disconnects(
    std::string scheme, seastar::socket_address address, ClientTls tls) {
    auto client = co_await connect_client(address, tls);
    // Slowly, so that the server is not blocked in a write when the client goes away.
    // TLS then reports the socket's error wrapped in its own.
    co_await send_request(client.get(), "/large?slowly=1&name=" + scheme + "-gone");
    (void)co_await client->in.read();
    co_await disconnect(std::move(client));
    co_await wait_for_reply_to_end(scheme + "-gone");
}

seastar::future<> client_that_reads(
    std::string scheme, seastar::socket_address address, ClientTls tls) {
    auto client = co_await connect_client(address, tls);
    co_await send_request(client.get(), "/large?name=" + scheme + "-read");
    size_t total = 0;
    while (true) {
        auto buf = co_await client->in.read();
        if (buf.empty()) {
            break;
        }
        total += buf.size();
    }
    g_obs.received[scheme] = total;
    co_await wait_for_reply_to_end(scheme + "-read");
    co_await disconnect(std::move(client));
}

// A port that was free a moment ago. Not port 0 for the server: Seastar tells the
// listeners of the other shards apart by the address they were given.
uint16_t free_port() {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t size = sizeof(address);
    ::bind(fd, reinterpret_cast<sockaddr*>(&address), size);
    ::getsockname(fd, reinterpret_cast<sockaddr*>(&address), &size);
    ::close(fd);
    return ntohs(address.sin_port);
}

seastar::future<> run_clients(
    seastar::httpd::http_server_control* server, std::string scheme,
    const seastar::tls::credentials_builder* server_tls, ClientTls client_tls) {
    co_await server->set_routes(add_routes);
    const seastar::socket_address address(seastar::ipv4_addr("127.0.0.1", free_port()));
    co_await ranvier::listen_on_every_shard(*server, address, server_tls, kStallLimit);

    co_await ask_every_shard(scheme, address, client_tls);
    co_await client_that_never_reads(scheme, address, client_tls);
    co_await client_that_disconnects(scheme, address, client_tls);
    co_await client_that_reads(scheme, address, client_tls);
}

seastar::future<> run_scheme(
    std::string scheme, const seastar::tls::credentials_builder* server_tls, ClientTls client_tls) {
    seastar::httpd::http_server_control server;
    co_await server.start(scheme + "_listener_test");
    std::exception_ptr error;
    try {
        co_await run_clients(&server, scheme, server_tls, client_tls);
    } catch (...) {
        error = std::current_exception();
    }
    co_await server.stop();  // also after a failure: Seastar aborts if it still runs
    if (error) {
        std::rethrow_exception(error);
    }
}

seastar::future<> run_all() {
    seastar::tls::credentials_builder server_tls;
    server_tls.set_x509_key(g_cert_pem, g_key_pem, seastar::tls::x509_crt_format::PEM);
    auto client_tls = seastar::make_shared<seastar::tls::certificate_credentials>();
    client_tls->set_x509_trust(g_cert_pem, seastar::tls::x509_crt_format::PEM);

    co_await run_scheme("http", nullptr, nullptr);
    co_await run_scheme("https", &server_tls, client_tls);
    g_obs.finished = true;
}

}  // namespace

TEST(ApiListener, EveryShardAnswers) {
    ASSERT_TRUE(g_obs.finished) << "the reactor run did not complete";
    const std::set<std::string> both{"0", "1"};
    EXPECT_EQ(g_obs.shards["http"], both);
    EXPECT_EQ(g_obs.shards["https"], both);
}

TEST(ApiListener, ClientThatNeverReadsIsDropped) {
    ASSERT_TRUE(g_obs.finished) << "the reactor run did not complete";
    EXPECT_EQ(g_obs.replies["http-stalled"], "broken pipe (EPIPE)");
    EXPECT_EQ(g_obs.replies["https-stalled"], "broken pipe (EPIPE)");
}

TEST(ApiListener, ClientThatDisconnectsIsRecognised) {
    ASSERT_TRUE(g_obs.finished) << "the reactor run did not complete";
    const std::set<std::string> expected{"broken pipe (EPIPE)", "connection reset (ECONNRESET)"};
    EXPECT_TRUE(expected.contains(g_obs.replies["http-gone"])) << g_obs.replies["http-gone"];
    EXPECT_TRUE(expected.contains(g_obs.replies["https-gone"])) << g_obs.replies["https-gone"];
}

TEST(ApiListener, ClientThatReadsGetsEverything) {
    ASSERT_TRUE(g_obs.finished) << "the reactor run did not complete";
    EXPECT_EQ(g_obs.replies["http-read"], "complete");
    EXPECT_EQ(g_obs.replies["https-read"], "complete");
    EXPECT_GE(g_obs.received["http"], kLargeReply);
    EXPECT_GE(g_obs.received["https"], kLargeReply);
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);

    // gtest_discover_tests lists the cases at build time: no reactor for that.
    // InitGoogleTest() has already taken the flag out of argv.
    if (GTEST_FLAG_GET(list_tests)) {
        return RUN_ALL_TESTS();
    }

    make_certificate();

    seastar::app_template::seastar_options opts;
    opts.name = "api_listener_test";
    seastar::app_template app(std::move(opts));

    char arg0[]          = "api_listener_test";
    char arg_smp_flag[]  = "--smp";
    char arg_smp_val[]   = "2";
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
