/**
 * @file src/push_channel.h
 * @brief Declarations shared by the push channels that run on the GameStream HTTPS port.
 *
 * A push channel is a connection that a paired client upgrades with `GET <path>` and an `Upgrade` header. The
 * TLS layer of nvhttp has already verified the client certificate. After `101 Switching Protocols` both sides
 * exchange frames `u32be length | u8 type | body`, where `length` counts the type byte and the body. The clipboard
 * (docs/clipboard.md), microphone (docs/microphone.md) and trackpad (docs/trackpad.md) channels use this framing and
 * access policy.
 */
#pragma once

// standard includes
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

struct ssl_st;  // OpenSSL's SSL

namespace nvhttp {
  class SunshineHTTPS;
}  // namespace nvhttp

namespace push_channel {
  constexpr std::size_t FRAME_HEADER_SIZE = 5;  ///< Bytes in a frame header: u32be length of type and body, then u8 type.

  /**
   * @brief Decoded frame header.
   */
  struct frame_header_t {
    std::uint8_t type;  ///< Raw frame type; unknown types are skipped by receivers.
    std::size_t body_size;  ///< Bytes of body that follow the header.
  };

  /**
   * @brief Build a complete frame.
   *
   * @param type Frame type.
   * @param body Frame body.
   * @return Header followed by the body.
   */
  std::string make_frame(std::uint8_t type, std::string_view body);

  /**
   * @brief Parse a frame header and check it against a size limit.
   *
   * @param header The FRAME_HEADER_SIZE header bytes.
   * @param max_body Largest acceptable body.
   * @return The header, or nothing when the length field is zero or exceeds the limit.
   */
  std::optional<frame_header_t> parse_frame_header(std::string_view header, std::size_t max_body);

  /**
   * @brief Access decision for a client certificate.
   */
  enum class access_e {
    allowed,  ///< Paired, enabled and streaming.
    disabled,  ///< The feature is off, or the platform does not support it.
    unauthorized,  ///< Not a paired and enabled client.
    not_streaming,  ///< Paired, but without an active stream.
  };

  /**
   * @brief Decides which clients may use a channel.
   */
  struct policy_t {
    std::function<bool()> enabled;  ///< Whether the feature is turned on.
    std::function<std::optional<std::string>(const std::string &cert_pem)> authorize;  ///< Name of a paired, enabled client, or nothing.
    std::function<bool(const std::string &cert_pem)> streaming;  ///< Whether this client has an active stream.
  };

  /**
   * @brief Decide whether a client may use a channel.
   *
   * @param policy Access policy.
   * @param supported Whether the platform implements the feature.
   * @param cert_pem Client certificate in PEM form.
   * @param client_name Receives the paired client's name when it is authorized.
   * @return Access decision.
   */
  access_e check_access(const policy_t &policy, bool supported, const std::string &cert_pem, std::string *client_name = nullptr);

  /**
   * @brief Reason phrase for the HTTP status codes the channels send.
   *
   * @param code HTTP status code.
   * @return Reason phrase.
   */
  std::string_view reason_phrase(int code);

  /**
   * @brief Write an HTTP error response on a connection that was not upgraded, then close it.
   *
   * @param socket Connection; ownership is taken.
   * @param code HTTP status code.
   * @param message Plain-text body.
   */
  void reject(std::unique_ptr<nvhttp::SunshineHTTPS> socket, int code, std::string_view message);

  /**
   * @brief Build the `101 Switching Protocols` response that opens a channel.
   *
   * @param protocol Value of the Upgrade header.
   * @return Response head.
   */
  std::string switching_protocols(std::string_view protocol);

  /**
   * @brief Get the PEM of the certificate the TLS peer presented.
   *
   * @param ssl TLS connection.
   * @return PEM text, or an empty string when the peer sent none.
   */
  std::string peer_certificate_pem(ssl_st *ssl);

  /**
   * @brief Remote address of a connection, for logs.
   *
   * @param socket Connection.
   * @return IP address, or "unknown".
   */
  std::string remote_address(nvhttp::SunshineHTTPS &socket);
}  // namespace push_channel
