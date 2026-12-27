// Ranvier Core - Listen for API clients on every shard (see the header)

#include "api_listener.hpp"

#include "client_stall_timeout.hpp"

#include <seastar/core/seastar.hh>
#include <seastar/core/sharded.hh>

#include <utility>

namespace ranvier {

seastar::future<> listen_on_every_shard(
    seastar::httpd::http_server_control& server,
    seastar::socket_address addr,
    const seastar::tls::credentials_builder* tls,
    std::chrono::milliseconds client_stall_limit) {
    // What http_server::listen() does, with our listener in between. The server takes
    // a ready-made listener only through the accessor its own tests use.
    return server.server().invoke_on_all(
        [addr, tls, client_stall_limit](seastar::httpd::http_server& shard_server) {
            seastar::listen_options options;
            options.reuse_address = true;
            auto listener = seastar::listen(addr, options);
            if (client_stall_limit.count() > 0) {
                listener = drop_stalled_clients(std::move(listener), client_stall_limit);
            }
            if (tls != nullptr) {
                // Only reads the builder, so the shards can do this at the same time.
                listener = seastar::tls::listen(
                    tls->build_server_credentials(), std::move(listener));
            }
            auto& listeners = seastar::httpd::http_server_tester::listeners(shard_server);
            listeners.push_back(std::move(listener));
            return shard_server.do_accepts(
                static_cast<int>(listeners.size()) - 1, tls != nullptr);
        });
}

}  // namespace ranvier
