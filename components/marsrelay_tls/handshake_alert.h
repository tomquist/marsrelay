#pragma once

#include <cstdio>
#include <string>

#include <esp_tls.h>
#include <mbedtls/ssl.h>

namespace esphome {
namespace marsrelay_tls {

/// What the alerts a client is likely to refuse our handshake with stand for.
inline const char *alert_name(int alert) {
  switch (alert) {
    case MBEDTLS_SSL_ALERT_MSG_UNEXPECTED_MESSAGE:
      return "unexpected message";
    case MBEDTLS_SSL_ALERT_MSG_BAD_RECORD_MAC:
      return "bad record MAC";
    case MBEDTLS_SSL_ALERT_MSG_HANDSHAKE_FAILURE:
      return "handshake failure";
    case MBEDTLS_SSL_ALERT_MSG_BAD_CERT:
      return "bad certificate";
    case MBEDTLS_SSL_ALERT_MSG_UNSUPPORTED_CERT:
      return "unsupported certificate";
    case MBEDTLS_SSL_ALERT_MSG_CERT_EXPIRED:
      return "certificate expired or not yet valid";
    case MBEDTLS_SSL_ALERT_MSG_CERT_UNKNOWN:
      return "certificate unknown";
    case MBEDTLS_SSL_ALERT_MSG_ILLEGAL_PARAMETER:
      return "illegal parameter";
    case MBEDTLS_SSL_ALERT_MSG_UNKNOWN_CA:
      return "unknown CA";
    case MBEDTLS_SSL_ALERT_MSG_DECODE_ERROR:
      return "decode error";
    case MBEDTLS_SSL_ALERT_MSG_DECRYPT_ERROR:
      return "decrypt error";
    case MBEDTLS_SSL_ALERT_MSG_PROTOCOL_VERSION:
      return "protocol version";
    case MBEDTLS_SSL_ALERT_MSG_INTERNAL_ERROR:
      return "internal error";
    default:
      return "see the TLS alert registry";
  }
}

/// For the log line of a failed handshake: the alert the client ended it with,
/// as " with alert 48 (unknown CA)", or nothing if it did not send one. The
/// error itself, -0x7780, is the same for all of them. Call it before the
/// session is deleted. mbedTLS only tells since 4.1 (ESPHome 2026.12).
inline std::string handshake_alert(esp_tls_t *tls) {
#if MBEDTLS_VERSION_NUMBER >= 0x04010000
  const auto *ssl = static_cast<const mbedtls_ssl_context *>(esp_tls_get_ssl_context(tls));
  const int alert = ssl != nullptr ? mbedtls_ssl_get_fatal_alert(ssl) : -1;
  if (alert >= 0) {
    char text[64];
    snprintf(text, sizeof(text), " with alert %d (%s)", alert, alert_name(alert));
    return text;
  }
#endif
  return "";
}

}  // namespace marsrelay_tls
}  // namespace esphome
