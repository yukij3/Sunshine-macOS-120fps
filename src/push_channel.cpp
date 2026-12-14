/**
 * @file src/push_channel.cpp
 * @brief Definitions shared by the push channels that run on the GameStream HTTPS port.
 */
// lib includes
#include <boost/asio.hpp>
#include <boost/asio/ssl.hpp>
#include <openssl/ssl.h>
#include <openssl/x509.h>

// local includes
#include "crypto.h"
#include "nvhttp.h"
#include "push_channel.h"

using namespace std::literals;

namespace push_channel {
  namespace asio = boost::asio;

  std::string make_frame(std::uint8_t type, std::string_view body) {
    std::string out;
    out.reserve(FRAME_HEADER_SIZE + body.size());
    const auto length = static_cast<std::uint32_t>(body.size() + 1);
    for (int shift = 24; shift >= 0; shift -= 8) {
      out.push_back(static_cast<char>((length >> shift) & 0xFF));
    }
    out.push_back(static_cast<char>(type));
    out += body;
    return out;
  }

  std::optional<frame_header_t> parse_frame_header(std::string_view header, std::size_t max_body) {
    if (header.size() < FRAME_HEADER_SIZE) {
      return std::nullopt;
    }
    std::uint32_t length = 0;
    for (std::size_t i = 0; i < 4; ++i) {
      length = (length << 8) | static_cast<std::uint8_t>(header[i]);
    }
    if (length == 0 || length - 1 > max_body) {
      return std::nullopt;
    }
    return frame_header_t {static_cast<std::uint8_t>(header[4]), static_cast<std::size_t>(length - 1)};
  }

  access_e check_access(const policy_t &policy, bool supported, const std::string &cert_pem, std::string *client_name) {
    if (!supported || !policy.enabled || !policy.enabled()) {
      return access_e::disabled;
    }
    auto name = policy.authorize ? policy.authorize(cert_pem) : std::nullopt;
    if (!name) {
      return access_e::unauthorized;
    }
    if (client_name) {
      *client_name = *name;
    }
    if (!policy.streaming || !policy.streaming(cert_pem)) {
      return access_e::not_streaming;
    }
    return access_e::allowed;
  }

  std::string_view reason_phrase(int code) {
    switch (code) {
      case 400:
        return "Bad Request"sv;
      case 401:
        return "Unauthorized"sv;
      case 403:
        return "Forbidden"sv;
      case 404:
        return "Not Found"sv;
      case 409:
        return "Conflict"sv;
      default:
        return "Service Unavailable"sv;
    }
  }

  void reject(std::unique_ptr<nvhttp::SunshineHTTPS> socket, int code, std::string_view message) {
    auto holder = std::make_shared<std::unique_ptr<nvhttp::SunshineHTTPS>>(std::move(socket));
    auto text = std::make_shared<std::string>();
    *text += "HTTP/1.1 " + std::to_string(code) + " " + std::string {reason_phrase(code)} + "\r\n";
    *text += "Content-Type: text/plain; charset=utf-8\r\n";
    *text += "Content-Length: " + std::to_string(message.size()) + "\r\n";
    *text += "Connection: close\r\n\r\n";
    *text += message;
    asio::async_write(**holder, asio::buffer(*text), [holder, text](const boost::system::error_code &, std::size_t) {
      boost::system::error_code ec;
      (*holder)->lowest_layer().shutdown(asio::ip::tcp::socket::shutdown_both, ec);
      (*holder)->lowest_layer().close(ec);
    });
  }

  std::string switching_protocols(std::string_view protocol) {
    return "HTTP/1.1 101 Switching Protocols\r\nUpgrade: "s + std::string {protocol} + "\r\nConnection: Upgrade\r\n\r\n"s;
  }

  std::string peer_certificate_pem(ssl_st *ssl) {
    crypto::x509_t x509 {
#if OPENSSL_VERSION_MAJOR >= 3
      SSL_get1_peer_certificate(ssl)
#else
      SSL_get_peer_certificate(ssl)
#endif
    };
    if (!x509) {
      return {};
    }
    return crypto::pem(x509);
  }

  std::string remote_address(nvhttp::SunshineHTTPS &socket) {
    boost::system::error_code ec;
    auto endpoint = socket.lowest_layer().remote_endpoint(ec);
    return ec ? "unknown"s : endpoint.address().to_string();
  }
}  // namespace push_channel
