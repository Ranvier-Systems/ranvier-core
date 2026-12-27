// Ranvier Core - Drop clients that have stopped reading
//
// A reply is written as fast as the client takes it. A client that stays
// connected without reading blocks that write for good, and the request keeps its
// concurrency slot and its backend connection (BACKLOG section 31).
//
// These close such a connection once the client's system has acknowledged no new
// data for the whole limit, while Ranvier had data waiting for it. The blocked
// write then fails like it does for a client that disconnected. A slow client is
// kept: any progress starts the limit again. So is an idle one, because nothing is
// waiting to be sent.
//
// Limit of what a server can see: a client's system reports progress only after
// the client has read a part of its receive buffer (about 1/16 on Linux). A client
// that lets tens of megabytes pile up and then reads very slowly looks stalled.

#pragma once

#include <seastar/core/future.hh>
#include <seastar/http/httpd.hh>
#include <seastar/net/api.hh>

#include <chrono>

namespace ranvier {

// Returns `listener` with that rule applied to every connection it accepts.
seastar::server_socket drop_stalled_clients(
    seastar::server_socket listener, std::chrono::milliseconds limit);

// Same as server.listen(addr, credentials), with that rule. Null credentials mean
// plain HTTP.
seastar::future<> listen_and_drop_stalled_clients(
    seastar::httpd::http_server_control& server,
    seastar::socket_address addr,
    seastar::httpd::http_server::server_credentials_ptr credentials,
    std::chrono::milliseconds limit);

}  // namespace ranvier
