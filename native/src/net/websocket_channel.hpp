// What server.cpp needs from the WebSocket side: it makes a channel when a handler answers an
// upgrade request, and hands the connection over on the session's strand. Not installed.
#pragma once

#include "lapilli/http/websocket.hpp"

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/beast/core/tcp_stream.hpp>
#include <boost/beast/http/message.hpp>
#include <boost/beast/http/string_body.hpp>

#include <functional>
#include <memory>

namespace lapilli::http::server_detail {

using UpgradeRequest = boost::beast::http::request<boost::beast::http::string_body>;

/** A channel that waits for its connection. `strand` is the strand of the session that will hand it over. */
std::shared_ptr<WebSocket::Channel> make_channel(boost::asio::any_io_executor strand, std::shared_ptr<boost::asio::io_context> io,
                                                 WebSocketOptions options, WebSocketEvents events);

/**
 * On the strand: the channel takes the connection and answers the handshake.
 * `released` runs when the channel is destroyed (the server's count of open connections).
 */
void open_channel(const std::shared_ptr<WebSocket::Channel>& channel, boost::beast::tcp_stream&& stream, UpgradeRequest&& request,
                  std::function<void()> released);

/** On the strand: the connection never reaches the channel (the server is stopping). on_close runs. */
void drop_channel(const std::shared_ptr<WebSocket::Channel>& channel);

/** Any thread: closes the channel's socket. */
void abort_channel(const std::shared_ptr<WebSocket::Channel>& channel);

} // namespace lapilli::http::server_detail
