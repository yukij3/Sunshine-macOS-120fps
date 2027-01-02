/**
 * @file tests/push_channel_client.h
 * @brief A client for testing the push channels on a real HTTPS listener.
 */
#pragma once

// standard includes
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

// lib includes
#include <boost/asio.hpp>
#include <boost/asio/ssl.hpp>

// local includes
#include <src/crypto.h>
#include <src/push_channel.h>

/**
 * @brief A TLS client for a push channel, with timeouts.
 */
class push_channel_client_t {
public:
  /**
   * @brief Connect and complete the TLS handshake with a client certificate.
   *
   * @param port Server port on 127.0.0.1.
   * @param creds Client certificate and key.
   * @param path Resource path of the channel.
   * @param protocol Upgrade protocol of the channel.
   * @param max_body Largest frame body to accept.
   */
  push_channel_client_t(unsigned short port, const crypto::creds_t &creds, std::string_view path, std::string_view protocol, std::size_t max_body):
      path {path},
      protocol {protocol},
      max_body {max_body},
      ctx {make_context(creds)} {
    stream.lowest_layer().connect({boost::asio::ip::address_v4::loopback(), port});
    stream.handshake(boost::asio::ssl::stream_base::client);
  }

  /**
   * @brief Send raw bytes.
   *
   * @param data Bytes.
   */
  void write(const std::string &data) {
    boost::asio::write(stream, boost::asio::buffer(data));
  }

  /**
   * @brief Send raw bytes, reporting failure instead of throwing.
   *
   * @param data Bytes.
   * @return False when the connection is gone.
   */
  bool try_write(const std::string &data) {
    boost::system::error_code ec;
    boost::asio::write(stream, boost::asio::buffer(data), ec);
    return !ec;
  }

  /**
   * @brief Send a frame.
   *
   * @param type Frame type.
   * @param body Frame body.
   */
  template<class Type>
  void send(Type type, std::string_view body = {}) {
    write(push_channel::make_frame(static_cast<std::uint8_t>(type), body));
  }

  /**
   * @brief Send a request and read the response head.
   *
   * @param request Full HTTP request.
   * @return Response status line and headers, or an empty string on timeout or error.
   */
  std::string request(const std::string &request) {
    write(request);
    bool done = false;
    boost::system::error_code error;
    boost::asio::async_read_until(stream, buffer, "\r\n\r\n", [&](const boost::system::error_code &ec, std::size_t) {
      error = ec;
      done = true;
    });
    run(std::chrono::seconds {3});
    if (!done || error) {
      return {};
    }
    auto data = buffer.data();
    std::string text(boost::asio::buffers_begin(data), boost::asio::buffers_end(data));
    auto end = text.find("\r\n\r\n") + 4;
    buffer.consume(end);
    return text.substr(0, end);
  }

  /**
   * @brief Ask for the channel this client was created for.
   *
   * @return Response head.
   */
  std::string upgrade() {
    return upgrade(path, protocol);
  }

  /**
   * @brief Ask for a channel.
   *
   * @param path Resource path.
   * @param protocol Upgrade protocol.
   * @return Response head.
   */
  std::string upgrade(std::string_view path, std::string_view protocol) {
    return request(std::string {"GET "} + std::string {path} + " HTTP/1.1\r\nHost: test\r\nConnection: Upgrade\r\nUpgrade: " + std::string {protocol} + "\r\n\r\n");
  }

  /**
   * @brief Read one frame.
   *
   * @param timeout How long to wait.
   * @return Frame type and body, or nothing on timeout, error or EOF.
   */
  std::optional<std::pair<std::uint8_t, std::string>> read_frame(std::chrono::milliseconds timeout = std::chrono::seconds {3}) {
    auto head = read_exactly(push_channel::FRAME_HEADER_SIZE, timeout);
    if (!head) {
      return std::nullopt;
    }
    auto header = push_channel::parse_frame_header(*head, max_body);
    if (!header) {
      return std::nullopt;
    }
    auto body = read_exactly(header->body_size, timeout);
    if (!body) {
      return std::nullopt;
    }
    return std::make_pair(header->type, *body);
  }

  /**
   * @brief Read frames until one of a type arrives, answering nothing.
   *
   * @param type Wanted type.
   * @param timeout How long to wait for each frame.
   * @return Its body, or nothing when the connection ends or times out first.
   */
  template<class Type>
  std::optional<std::string> expect(Type type, std::chrono::milliseconds timeout = std::chrono::seconds {3}) {
    while (auto frame = read_frame(timeout)) {
      if (frame->first == static_cast<std::uint8_t>(type)) {
        return frame->second;
      }
    }
    return std::nullopt;
  }

  /**
   * @brief Read the response body that follows an error head.
   *
   * @return Remaining bytes until the server closes the connection.
   */
  std::string read_rest() {
    bool done = false;
    boost::asio::async_read(stream, buffer, boost::asio::transfer_all(), [&](const boost::system::error_code &, std::size_t) {
      done = true;
    });
    run(std::chrono::seconds {3});
    auto data = buffer.data();
    return {boost::asio::buffers_begin(data), boost::asio::buffers_end(data)};
  }

private:
  /**
   * @brief Read exactly some bytes.
   *
   * @param size Byte count.
   * @param timeout How long to wait.
   * @return The bytes, or nothing on timeout, error or EOF.
   */
  std::optional<std::string> read_exactly(std::size_t size, std::chrono::milliseconds timeout) {
    if (buffer.size() < size) {
      bool done = false;
      boost::system::error_code error;
      boost::asio::async_read(stream, buffer, boost::asio::transfer_at_least(size - buffer.size()), [&](const boost::system::error_code &ec, std::size_t) {
        error = ec;
        done = true;
      });
      run(timeout);
      if (!done || (error && buffer.size() < size)) {
        return std::nullopt;
      }
    }
    auto data = buffer.data();
    std::string out(boost::asio::buffers_begin(data), boost::asio::buffers_begin(data) + static_cast<std::ptrdiff_t>(size));
    buffer.consume(size);
    return out;
  }

  /**
   * @brief Build the client TLS settings.
   *
   * @param creds Client certificate and key.
   * @return TLS context.
   */
  static boost::asio::ssl::context make_context(const crypto::creds_t &creds) {
    boost::asio::ssl::context ctx {boost::asio::ssl::context::tls_client};
    ctx.use_certificate(boost::asio::buffer(creds.x509), boost::asio::ssl::context::pem);
    ctx.use_private_key(boost::asio::buffer(creds.pkey), boost::asio::ssl::context::pem);
    ctx.set_verify_mode(boost::asio::ssl::verify_none);
    return ctx;
  }

  /**
   * @brief Run the client's I/O for a while; cancel what is still pending.
   *
   * @param timeout How long to run.
   */
  void run(std::chrono::milliseconds timeout) {
    io.restart();
    io.run_for(timeout);
    if (!io.stopped()) {
      stream.lowest_layer().cancel();
      io.restart();
      io.run_for(std::chrono::seconds {1});
    }
  }

  std::string path;  ///< Resource path of the channel.
  std::string protocol;  ///< Upgrade protocol of the channel.
  std::size_t max_body;  ///< Largest frame body to accept.
  boost::asio::io_context io;  ///< Client I/O.
  boost::asio::ssl::context ctx;  ///< Client TLS settings.
  boost::asio::ssl::stream<boost::asio::ip::tcp::socket> stream {io, ctx};  ///< Connection.
  boost::asio::streambuf buffer;  ///< Received, unconsumed bytes.
};
