// Ranvier Core - Listen for API clients on every shard

#pragma once

#include <seastar/core/future.hh>
#include <seastar/http/httpd.hh>
#include <seastar/net/api.hh>
#include <seastar/net/tls.hh>

#include <chrono>

namespace ranvier {

// Makes every shard of `server` accept clients on `addr`, like server.listen(addr,
// credentials), with two differences:
//
// - Each shard builds its own TLS credentials (null `tls` = plain HTTP).
//   server.listen() gives every shard the same object. Its reference counts are not
//   atomic and change with every connection, so with two or more shards it could be
//   freed while in use (BACKLOG section 31).
// - A client that accepts no data for `client_stall_limit` is dropped (0 = never).
//   See client_stall_timeout.hpp.
//
// `tls` must stay valid and unchanged until the future resolves.
seastar::future<> listen_on_every_shard(
    seastar::httpd::http_server_control& server,
    seastar::socket_address addr,
    const seastar::tls::credentials_builder* tls,
    std::chrono::milliseconds client_stall_limit);

}  // namespace ranvier
