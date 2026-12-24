#include "mosquitto_broker.h"

#include "esphome/core/hal.h"
#include "esphome/core/log.h"
#include "esp_tls.h"
#include "mqtt_client.h"
#include "esp_event.h"
// ESP-IDF's esp_wifi is only in the build when the wifi component is
// configured, so an Ethernet-only build (e.g. OPENETH under QEMU) has no
// esp_wifi.h and simply skips the access point join/leave logging.
#ifdef USE_WIFI
#include "esp_wifi.h"
#endif
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#ifdef USE_MOSQUITTO_BROKER_TLS
#include <lwip/sockets.h>
#include "esphome/components/marsrelay_tls/handshake_alert.h"
#endif

namespace esphome {
namespace mosquitto_broker {

static const char *const TAG = "mosquitto_broker";
/// Client id of the relay's own client on the local broker. Messages it
/// publishes are commands from hm2mqtt, never the battery's own.
static const char *const PUBLISH_CLIENT_ID = "marsrelay-publish";
/// How long to wait before handing the battery its own poll back. A cloud
/// broker's round trip; the battery ignores anything that arrives sooner.
static const uint32_t SELF_POLL_RESEND_DELAY_MS = 1000;
/// Commands waiting for the publish task. They come one or two at a time, so
/// this only fills up while the task waits for the client.
static const UBaseType_t PUBLISH_QUEUE_LENGTH = 16;
/// esp_mqtt_client_publish() encrypts and sends on the calling task.
static const uint32_t PUBLISH_TASK_STACK_BYTES = 6144;
/// How often the publish task looks at its client while there is nothing to send.
static const uint32_t PUBLISH_TASK_POLL_MS = 250;
/// How long to wait for memory when the publish task could not be created.
static const uint32_t PUBLISH_TASK_RETRY_MS = 5000;
static MosquittoBroker *global_broker = nullptr;
/// The task running mosq_broker_run(), for the TLS handshake wrapper below.
static std::atomic<TaskHandle_t> broker_task{nullptr};

// Embedded self-signed certificate and key for TLS
// CN=mosquitto-broker, valid from 2026-01-21, never expires (9999-12-31 23:59:59,
// see RFC 5280, 4.1.2.5)
//
// The battery's WiFi module accepts an untrusted or expired certificate, but
// not one for another host name. Venus control firmware v150 and later has it
// check the name (AT+QSSLCFG="sni",0,1), so the AWS IoT endpoints the batteries
// connect to, <id>-ats.iot.<region>.amazonaws.com, have to be among the subject
// alternative names. A wildcard covers a single label, hence one per region.
static const char server_cert_pem[] =
    "-----BEGIN CERTIFICATE-----\n"
    "MIIFbTCCBFWgAwIBAgIUF0OFiywqrza1+dxiAlYU+jTlwFcwDQYJKoZIhvcNAQEL\n"
    "BQAwGzEZMBcGA1UEAwwQbW9zcXVpdHRvLWJyb2tlcjAgFw0yNjAxMjEwMDAwMDBa\n"
    "GA85OTk5MTIzMTIzNTk1OVowGzEZMBcGA1UEAwwQbW9zcXVpdHRvLWJyb2tlcjCC\n"
    "ASIwDQYJKoZIhvcNAQEBBQADggEPADCCAQoCggEBAJWSXMafyTMq5eQGGQLFIlZ+\n"
    "HG04Fsqw1X/5H0ZLpHJksVVkjR35+o26UkbbIwYta4wG9EPBNnmKSdvwiPl+o4od\n"
    "haD0+8+/lrbzMhbH6Ykc2H8etxZJNNuvZfaJF2e5GJWgvFcsDF++GiHdP80avkmQ\n"
    "zRsIQ/zFSKZsA2j6ObO86t0XbpnqzjPyX49xounjd2xL3B0RWetfnZZLVF8hRRxq\n"
    "A2XhU/tU1qjY8FoBMlAHKsirTXvwIh6kRTRABOFP52tM/iNQiTZG7kmGWBCmpqxK\n"
    "lIaW0PpTEArEDVTmqs6B3ltjr1Nr7fQS8LUHl1zR8ipKzlB8qNbHqfoyLXmg9e0C\n"
    "AwEAAaOCAqUwggKhMIICjAYDVR0RBIICgzCCAn+CEG1vc3F1aXR0by1icm9rZXKC\n"
    "ICouaW90LmV1LWNlbnRyYWwtMS5hbWF6b25hd3MuY29tgh4qLmlvdC5ldS1ub3J0\n"
    "aC0xLmFtYXpvbmF3cy5jb22CHSouaW90LmV1LXdlc3QtMS5hbWF6b25hd3MuY29t\n"
    "gh0qLmlvdC5ldS13ZXN0LTIuYW1hem9uYXdzLmNvbYIdKi5pb3QuZXUtd2VzdC0z\n"
    "LmFtYXpvbmF3cy5jb22CHSouaW90LnVzLWVhc3QtMS5hbWF6b25hd3MuY29tgh0q\n"
    "LmlvdC51cy1lYXN0LTIuYW1hem9uYXdzLmNvbYIdKi5pb3QudXMtd2VzdC0xLmFt\n"
    "YXpvbmF3cy5jb22CHSouaW90LnVzLXdlc3QtMi5hbWF6b25hd3MuY29tgiAqLmlv\n"
    "dC5jYS1jZW50cmFsLTEuYW1hem9uYXdzLmNvbYIdKi5pb3Quc2EtZWFzdC0xLmFt\n"
    "YXpvbmF3cy5jb22CHSouaW90LmFwLWVhc3QtMS5hbWF6b25hd3MuY29tgiIqLmlv\n"
    "dC5hcC1ub3J0aGVhc3QtMS5hbWF6b25hd3MuY29tgiIqLmlvdC5hcC1ub3J0aGVh\n"
    "c3QtMi5hbWF6b25hd3MuY29tgh4qLmlvdC5hcC1zb3V0aC0xLmFtYXpvbmF3cy5j\n"
    "b22CIiouaW90LmFwLXNvdXRoZWFzdC0xLmFtYXpvbmF3cy5jb22CIiouaW90LmFw\n"
    "LXNvdXRoZWFzdC0yLmFtYXpvbmF3cy5jb22CICouaW90Lm1lLWNlbnRyYWwtMS5h\n"
    "bWF6b25hd3MuY29tgh4qLmlvdC5tZS1zb3V0aC0xLmFtYXpvbmF3cy5jb20wDwYD\n"
    "VR0TAQH/BAUwAwEB/zANBgkqhkiG9w0BAQsFAAOCAQEAhYO0r7QnDkyGXGFHIbHp\n"
    "7NIXqg/edkyn+4XwSEgiyvVXcRtYQiK6SNL3Z6YfK1lxqpdTvbJ5g3UNXVgGYMeK\n"
    "9pwsPd0/L/l2WOe38H9GW4QDYqlQyZk8mSdSyd0xMM0aG0Wn7tm0N7eNL5YDdkC+\n"
    "GhCzviRFxR6lkk0pZEJVsN0605YJR+/XZ1IuyDd2w1zjx7aHRmyX7hJpMoHMUwA1\n"
    "oqXwFMKwrEiH/fOiA2t2+PxdZfXqfZHeo7bMTgsebc34MFSm4aQFRIsgCuREwBHb\n"
    "aNj89WO0LMAuwAFe0onGaiRApRdfOSaRhm6PP+dHr+GAlmwSJcQmdo8Nx8F7YPYt\n"
    "lA==\n"
    "-----END CERTIFICATE-----\n";

static const char server_key_pem[] =
    "-----BEGIN PRIVATE KEY-----\n"
    "MIIEvQIBADANBgkqhkiG9w0BAQEFAASCBKcwggSjAgEAAoIBAQCVklzGn8kzKuXk\n"
    "BhkCxSJWfhxtOBbKsNV/+R9GS6RyZLFVZI0d+fqNulJG2yMGLWuMBvRDwTZ5iknb\n"
    "8Ij5fqOKHYWg9PvPv5a28zIWx+mJHNh/HrcWSTTbr2X2iRdnuRiVoLxXLAxfvhoh\n"
    "3T/NGr5JkM0bCEP8xUimbANo+jmzvOrdF26Z6s4z8l+PcaLp43dsS9wdEVnrX52W\n"
    "S1RfIUUcagNl4VP7VNao2PBaATJQByrIq0178CIepEU0QAThT+drTP4jUIk2Ru5J\n"
    "hlgQpqasSpSGltD6UxAKxA1U5qrOgd5bY69Ta+30EvC1B5dc0fIqSs5QfKjWx6n6\n"
    "Mi15oPXtAgMBAAECggEAKN7Zoxy+adDrCKfx5aPgginrspyE/dXcQR/dv+Ojh+6j\n"
    "1mWnee143YlwOhRfOaznmle8H1eIfyWekQ7lHufP4Em43gaTWG1Nzageo8L0uZa8\n"
    "QeAuv1Q5sV34SqmjT6Bwa1KEpH1Q1Eip8171tCH+pTOAGEbl7Qgrle4l8GWPpuEp\n"
    "hDurtVZKhcO8KdT5I4K06j/0xKcpnzoNQxQo09sazcxCbYVhx3/jhIgXsQEHL8lI\n"
    "VliaaUSUM7m/TMjc1YMduh/zSqioS2QrtrNmtV8raFwJoVZEC51EHtIOz6TgC4kE\n"
    "wh8fugooFOuQ4MuLc6LRc+r8iLvkml/Y40MWgbAMMQKBgQDIQFmVTk4mpwjdysRr\n"
    "DhTlHib/Z1XbHaxuRV0TyibuCCeHAGwJuA0gwqHGK5l2KM16LX/eQHejrAREuJSw\n"
    "6AsQ6hrGZnpmtlLOuZaf+RrZnoy+4yK7e2LkMd95EXdADY0hvxeUNZnOyeNqgbyv\n"
    "+JJCQFgcjaLNdyzcNI0VrTSB5wKBgQC/NiRC1lyruU9DBKVmKx6P1TGDYlz/4md4\n"
    "Uf8t4ixkj5zi1uiFJZRKR0HpYR1W7lLKZm9pfMk2c8xGJpTVK02Y9cO5NzRxAkNG\n"
    "WOI0R0P4Z1oyTzojw6aygfJHgIJZMXkqAqc566VgMWU/sNs5voFfa74yFGKdeJYg\n"
    "ICm6Wnt3CwKBgAt97eYsnT2InnCj/0upfjd72H8Vvg6aEFgvsNy+4CcO3r3Xn1ub\n"
    "bV1w7fnCbMckJk6Zp9noVzVUXNZYxWe1mVT6KlkyblnQosXsTqGVmR3eBHO78zVR\n"
    "KmawGgQHpZFOdcf3AHJn9RCx81QcZ+itWi9lI+lXk305FqD4fxQ8YWQHAoGAdLdT\n"
    "wwieYKQo4bvASnEfoqR8KLquEfPdPPCwVw2sE2YmWcDdBgk+T2jXruF8y0eGec21\n"
    "TCrDl91vX5LFXqmkIC5EXpZ4CFNdRV+UFF07/DD6OaNq1dHjuyre/Q5QgqlUUHR2\n"
    "J0DUHbeJGiuWZdUHm3tlCaSv3XdyDAIV9o6stqkCgYEAo+/MCN0Y9bUk2Pv/umNg\n"
    "1lrL8LFdQDDWbghhldtoG2sFYGXtNbHLw5BbwmABz+cQ6gWuaaDxUt41o2pZ6h96\n"
    "0DWHyXac/jFlCx1I94nBMArXFH/Eb58w0+vUvjDdLUHzDzuCnrJ7nyJb2mXxygRa\n"
    "Ekj7LjdQPex0u8iY/hda6sw=\n"
    "-----END PRIVATE KEY-----\n";

#ifdef USE_WIFI
namespace {

std::string mac_str(const uint8_t *mac) {
  char buf[18];
  snprintf(buf, sizeof(buf), "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  return buf;
}

// The 802.11 and ESP-IDF reasons a client can leave with that say something
// about who ended the association, and why.
const char *leave_reason_name(uint16_t reason) {
  switch (reason) {
    case WIFI_REASON_UNSPECIFIED:
      return "unspecified";
    case WIFI_REASON_AUTH_EXPIRE:
      return "auth expired";
    case WIFI_REASON_AUTH_LEAVE:
      return "client left (deauth)";
    case WIFI_REASON_DISASSOC_DUE_TO_INACTIVITY:
      return "inactivity";
    case WIFI_REASON_ASSOC_LEAVE:
      return "client left (disassoc)";
    case WIFI_REASON_CLASS2_FRAME_FROM_NONAUTH_STA:
      return "frame from unauthenticated client";
    case WIFI_REASON_CLASS3_FRAME_FROM_NONASSOC_STA:
      return "frame from unassociated client";
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
      return "4-way handshake timeout";
    case WIFI_REASON_GROUP_KEY_UPDATE_TIMEOUT:
      return "group key update timeout";
    case WIFI_REASON_BEACON_TIMEOUT:
      return "beacon timeout";
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
      return "handshake timeout";
    case WIFI_REASON_SA_QUERY_TIMEOUT:
      return "SA query timeout";
    default:
      return "other";
  }
}

// Runs on the default event loop task. The vendored wifi component only logs
// the MAC, at VERBOSE, and drops the reason.
void log_ap_event(void *arg, esp_event_base_t base, int32_t event_id, void *event_data) {
  (void) arg;
  (void) base;
  if (event_id == WIFI_EVENT_AP_STACONNECTED) {
    const auto *event = static_cast<wifi_event_ap_staconnected_t *>(event_data);
    ESP_LOGD(TAG, "AP client %s joined", mac_str(event->mac).c_str());
  } else if (event_id == WIFI_EVENT_AP_STADISCONNECTED) {
    const auto *event = static_cast<wifi_event_ap_stadisconnected_t *>(event_data);
    ESP_LOGD(TAG, "AP client %s left (reason %u: %s)", mac_str(event->mac).c_str(), event->reason,
             leave_reason_name(event->reason));
  }
}

}  // namespace
#endif  // USE_WIFI

void MosquittoBroker::setup() {
  if (this->tls_enabled_) {
    ESP_LOGI(TAG, "Starting Mosquitto broker with TLS on port %u", this->port_);
  } else {
    ESP_LOGI(TAG, "Starting Mosquitto broker without TLS on port %u", this->port_);
  }
  static char broker_host[] = "0.0.0.0";
  this->broker_config_.host = broker_host;
  this->broker_config_.port = this->port_;
  // Note: max_clients_ is stored for logging/documentation purposes only.
  // The mosq_broker_config struct doesn't support max_clients configuration.
  // Connection limits are enforced by the system socket limit (CONFIG_LWIP_MAX_SOCKETS).
  // ESP32 has limited sockets (~10-16 default), and TLS connections use multiple sockets each.
  // With CONFIG_LWIP_MAX_SOCKETS=16, we can support: 1 listening socket + 1 publish client + ~3-5 external clients + system overhead
  
  // Configure TLS if enabled
  if (this->tls_enabled_) {
    // Configure TLS with embedded self-signed certificate
    // mbedtls expects PEM format: buffer must be null-terminated
    // For PEM strings, length should include null terminator (like binary embedding: end - start)
    this->tls_cfg_.servercert_buf = (const unsigned char *)server_cert_pem;
    this->tls_cfg_.servercert_bytes = strlen(server_cert_pem) + 1;  // Include null terminator
    this->tls_cfg_.serverkey_buf = (const unsigned char *)server_key_pem;
    this->tls_cfg_.serverkey_bytes = strlen(server_key_pem) + 1;  // Include null terminator
    this->broker_config_.tls_cfg = &this->tls_cfg_;
    ESP_LOGI(TAG, "TLS enabled with embedded self-signed certificate (cert: %zu bytes, key: %zu bytes)", 
             this->tls_cfg_.servercert_bytes, this->tls_cfg_.serverkey_bytes);
  } else {
    this->broker_config_.tls_cfg = nullptr;
  }
  
  this->broker_config_.handle_message_cb = &MosquittoBroker::on_broker_message_callback;

#ifdef USE_WIFI
  // Access point joins and leaves, with the reason a client left: a battery
  // that drops off the access point shows up here first.
  for (int32_t event : {WIFI_EVENT_AP_STACONNECTED, WIFI_EVENT_AP_STADISCONNECTED}) {
    if (esp_event_handler_register(WIFI_EVENT, event, &log_ap_event, nullptr) != ESP_OK) {
      ESP_LOGW(TAG, "Could not watch access point clients; join/leave logging is off");
    }
  }
#endif

  global_broker = this;
  this->broker_start_at_ = esphome::millis();
}

void MosquittoBroker::loop() {
  // Refreshed first, so the paths below that return early still report. The
  // first round runs a few seconds after boot rather than a full interval in,
  // so the entities do not stay unknown that long.
  const uint32_t now = esphome::millis();

  // Evaluated every loop rather than on the diagnostics tick: an automation
  // should still fire when `diagnostics_interval` is long, or `never`.
  for (auto *trigger : this->liveness_triggers_) {
    trigger->update(this->has_device_message(), this->last_device_message());
  }

  if (this->diagnostics_interval_ms_ != SCHEDULER_DONT_RUN &&  // `never`
      now - this->last_diagnostics_ >= (this->diagnostics_started_ ? this->diagnostics_interval_ms_ : 5000)) {
    this->last_diagnostics_ = now;
    this->diagnostics_started_ = true;
    this->publish_diagnostics_();
  }

  this->resend_self_poll_();

  if (this->broker_exited_.load()) {
    // mosq_broker_run() returned by itself: the broker is gone, but nothing
    // else notices -- WiFi stays up, the web server answers, and the battery's
    // messages go nowhere. Start it again instead of waiting for a power cycle.
    this->broker_exited_.store(false);
    this->broker_started_ = false;
    this->broker_restarts_++;
    // The publish client is holding a connection to a broker that no longer
    // exists; have it dropped so it is rebuilt against the new one.
    this->publish_client_reset_.store(true);
    this->broker_start_delay_ = std::min<uint32_t>(this->broker_start_delay_ * 2, 60000);
    this->broker_start_at_ = esphome::millis();
    ESP_LOGE(TAG, "Broker task exited on its own; restarting it in %u ms (restart #%u)",
             (unsigned) this->broker_start_delay_, (unsigned) this->broker_restarts_);
    return;
  }

  if (!this->broker_started_ && esphome::millis() - this->broker_start_at_ > this->broker_start_delay_) {
    if (this->broker_task_handle_ == nullptr) {
      // 12 KiB stack: mbedTLS handshakes inside the broker task can use 8 KiB+ on
      // their own, so 4 KiB overflowed as soon as a TLS client connected.
      BaseType_t rc = xTaskCreate(&MosquittoBroker::broker_task_, "mosq_broker", 12288, this, 5,
                                  &this->broker_task_handle_);
      if (rc != pdPASS) {
        ESP_LOGE(TAG, "Failed to create mosq_broker task (rc=%d), will retry", (int) rc);
        this->broker_task_handle_ = nullptr;
        this->broker_start_at_ = esphome::millis();  // back off ~1s before retrying
        return;
      }
    }
    this->broker_started_ = true;
  }

  if (this->broker_started_ && this->publish_task_handle_ == nullptr &&
      (this->publish_task_attempt_ == 0 || now - this->publish_task_attempt_ > PUBLISH_TASK_RETRY_MS)) {
    this->publish_task_attempt_ = now;
    this->start_publish_task_();
  }

  if (this->broker_started_ && this->is_publish_client_connected()) {
    // The broker is up far enough to accept a client, so the next restart --
    // if there ever is one -- starts from the short delay again.
    this->broker_start_delay_ = 1000;
  }
}

void MosquittoBroker::publish_diagnostics_() {
#ifdef USE_BINARY_SENSOR
  if (this->running_binary_sensor_ != nullptr) {
    this->running_binary_sensor_->publish_state(this->is_broker_running());
  }
  if (this->publish_client_connected_binary_sensor_ != nullptr) {
    this->publish_client_connected_binary_sensor_->publish_state(this->is_publish_client_connected());
  }
  if (this->device_active_binary_sensor_ != nullptr) {
    // The battery publishes in bursts, so this is a timeout rather than a
    // per-message state.
    const bool active = this->has_device_message() &&
                        esphome::millis() - this->last_device_message() < this->device_active_timeout_ms_;
    this->device_active_binary_sensor_->publish_state(active);
  }
#endif

#ifdef USE_SENSOR
  if (this->device_messages_sensor_ != nullptr) {
    this->device_messages_sensor_->publish_state((float) this->device_message_count());
  }
  if (this->app_messages_sensor_ != nullptr) {
    this->app_messages_sensor_->publish_state((float) this->app_message_count());
  }
  if (this->publish_errors_sensor_ != nullptr) {
    this->publish_errors_sensor_->publish_state((float) this->publish_error_count());
  }
  if (this->broker_restarts_sensor_ != nullptr) {
    this->broker_restarts_sensor_->publish_state((float) this->broker_restart_count());
  }
  if (this->device_message_age_sensor_ != nullptr) {
    // NAN until the battery has published once: unknown, not zero.
    this->device_message_age_sensor_->publish_state(
        this->has_device_message() ? (esphome::millis() - this->last_device_message()) / 1000.0f : NAN);
  }
#endif
}

void MosquittoBroker::dump_config() {
  ESP_LOGCONFIG(TAG, "Mosquitto Broker:");
  ESP_LOGCONFIG(TAG, "  Port: %u", this->port_);
  ESP_LOGCONFIG(TAG, "  TLS: %s", this->tls_enabled_ ? "Enabled" : "Disabled");
  if (this->tls_enabled_) {
    ESP_LOGCONFIG(TAG, "  Certificate: Embedded self-signed");
    ESP_LOGCONFIG(TAG, "  Skip Verification: %s", this->tls_skip_verification_ ? "Yes" : "No");
  }
  ESP_LOGCONFIG(TAG, "  Max Clients: %u", this->max_clients_);
  ESP_LOGCONFIG(TAG, "  ID Mappings: %u", (unsigned) this->id_mappings_.size());
}

void MosquittoBroker::publish_message(const std::string &topic, const std::string &payload) {
  if (!this->broker_started_) {
    ESP_LOGW(TAG, "Broker not started, skipping publish");
    this->publish_errors_.fetch_add(1);
    return;
  }
  if (!this->is_publish_client_connected()) {
    ESP_LOGW(TAG, "Publish client not connected, skipping publish");
    this->publish_errors_.fetch_add(1);
    return;
  }

  std::string translated = this->translate_external_to_device_(topic);
  if (translated != topic) {
    ESP_LOGV(TAG, "Translated external topic '%s' to device topic '%s'", topic.c_str(), translated.c_str());
  }

  this->enqueue_publish_(translated, payload);
}

void MosquittoBroker::enqueue_publish_(const std::string &topic, const std::string &payload) {
  if (this->publish_task_handle_ != nullptr) {
    auto *item = new PublishItem{topic, payload};
    if (xQueueSend(this->publish_queue_, &item, 0) == pdTRUE) {
      return;
    }
    delete item;
  }
  ESP_LOGW(TAG, "Publish queue full or not running, dropping message for %s", topic.c_str());
  this->publish_errors_.fetch_add(1);
}

void MosquittoBroker::publish_local_(const std::string &topic, const std::string &payload) {
  int msg_id = esp_mqtt_client_publish(this->esp_mqtt_client_, topic.c_str(), payload.c_str(), payload.length(), 0, 0);
  if (msg_id < 0) {
    ESP_LOGW(TAG, "Publish failed for %s (error: %d)", topic.c_str(), msg_id);
    this->publish_errors_.fetch_add(1);
  } else {
    this->app_messages_.fetch_add(1);
  }
}

void MosquittoBroker::resend_self_poll_() {
  std::string topic;
  std::string payload;
  {
    LockGuard guard(this->self_poll_lock_);
    if (!this->self_poll_pending_ || (int32_t) (esphome::millis() - this->self_poll_at_) < 0) {
      return;
    }
    this->self_poll_pending_ = false;
    topic = std::move(this->self_poll_topic_);
    payload = std::move(this->self_poll_payload_);
  }
  if (!this->is_publish_client_connected()) {
    ESP_LOGW(TAG, "Publish client not connected, cannot resend the battery's poll");
    this->publish_errors_.fetch_add(1);
    return;
  }
  // Already a device-side topic: no id translation.
  ESP_LOGD(TAG, "Resending the battery's poll on '%s'", topic.c_str());
  this->enqueue_publish_(topic, payload);
}

namespace {

// Device families whose hm2mqtt integration derives an encrypted topic id from
// the Bluetooth MAC on `marstek_energy` topics. This list must mirror
// hm2mqtt's `encryptedDeviceTypes` exactly. HMB is deliberately absent even
// though it belongs to the B2500 family: hm2mqtt uses the plain MAC for HMB,
// and HMB firmware never uses the `marstek_energy` prefix anyway.
bool is_b2500_type_segment(const std::string &segment) {
  static const char *const B2500_BASE_TYPES[] = {"HMA", "HMF", "HMK", "HMJ"};
  std::string base = segment.substr(0, segment.find('-'));
  for (auto &c : base) {
    c = static_cast<char>(::toupper(static_cast<unsigned char>(c)));
  }
  for (const char *base_type : B2500_BASE_TYPES) {
    if (base == base_type) {
      return true;
    }
  }
  return false;
}

// True when the external side of this topic uses the encrypted MAC variant:
// hm2mqtt only does that on `marstek_energy/<b2500-type>/...` topics.
bool topic_uses_encrypted_external(const std::string &topic) {
  size_t first = topic.find('/');
  if (first == std::string::npos) {
    return false;
  }
  if (topic.compare(0, first, "marstek_energy") != 0) {
    return false;
  }
  size_t second = topic.find('/', first + 1);
  size_t type_end = (second == std::string::npos) ? topic.size() : second;
  return is_b2500_type_segment(topic.substr(first + 1, type_end - first - 1));
}

}  // namespace

std::string MosquittoBroker::translate_external_to_device_(const std::string &topic) const {
  if (this->id_mappings_.empty()) {
    return topic;
  }
  std::string result;
  result.reserve(topic.size());
  size_t pos = 0;
  while (pos <= topic.size()) {
    size_t next = topic.find('/', pos);
    size_t end = (next == std::string::npos) ? topic.size() : next;
    bool replaced = false;
    for (const auto &mapping : this->id_mappings_) {
      // Accept both external forms regardless of prefix, so already-translated
      // or manually configured encrypted ids keep working.
      const bool matches_plain = end - pos == mapping.external.size() &&
                                 topic.compare(pos, mapping.external.size(), mapping.external) == 0;
      const bool matches_encrypted = !mapping.external_encrypted.empty() &&
                                     end - pos == mapping.external_encrypted.size() &&
                                     topic.compare(pos, mapping.external_encrypted.size(),
                                                   mapping.external_encrypted) == 0;
      if (matches_plain || matches_encrypted) {
        result.append(mapping.device);
        replaced = true;
        break;
      }
    }
    if (!replaced) {
      result.append(topic, pos, end - pos);
    }
    if (next == std::string::npos) {
      break;
    }
    result.push_back('/');
    pos = next + 1;
  }
  return result;
}

std::string MosquittoBroker::translate_device_to_external_(const std::string &topic) const {
  if (this->id_mappings_.empty()) {
    return topic;
  }
  const bool use_encrypted = topic_uses_encrypted_external(topic);
  std::string result;
  result.reserve(topic.size());
  size_t pos = 0;
  while (pos <= topic.size()) {
    size_t next = topic.find('/', pos);
    size_t end = (next == std::string::npos) ? topic.size() : next;
    bool replaced = false;
    for (const auto &mapping : this->id_mappings_) {
      const std::string &device = mapping.device;
      if (end - pos == device.size() && topic.compare(pos, device.size(), device) == 0) {
        if (use_encrypted && !mapping.external_encrypted.empty()) {
          result.append(mapping.external_encrypted);
        } else {
          result.append(mapping.external);
        }
        replaced = true;
        break;
      }
    }
    if (!replaced) {
      result.append(topic, pos, end - pos);
    }
    if (next == std::string::npos) {
      break;
    }
    result.push_back('/');
    pos = next + 1;
  }
  return result;
}

void MosquittoBroker::broker_task_(void *param) {
  auto *self = static_cast<MosquittoBroker *>(param);
  if (self == nullptr) {
    vTaskDelete(nullptr);
    return;
  }
  broker_task = xTaskGetCurrentTaskHandle();
  mosq_broker_run(&self->broker_config_);
  broker_task = nullptr;
  // Only reached when the broker gave up. Clear the handle and say so, so
  // loop() can create a new task rather than trusting a dead one.
  self->broker_task_handle_ = nullptr;
  self->broker_exited_.store(true);
  vTaskDelete(nullptr);
}

void MosquittoBroker::on_broker_message_callback(char *client, char *topic, char *data, int len, int qos, int retain) {
  (void) qos;
  (void) retain;
  if (topic == nullptr || data == nullptr) {
    return;
  }
  if (global_broker != nullptr) {
    global_broker->handle_message_(client != nullptr ? client : "", topic, data, len);
  }
}

void MosquittoBroker::handle_message_(const char *client, char *topic, char *data, int len) {
  std::string topic_str(topic);
  std::string payload(data, len);

  // `.../device/...` is what the battery itself publishes; everything else on
  // the local broker is a command on its way in. Counting only the former
  // makes this a liveness signal for the battery rather than for the relay's
  // own traffic.
  if (topic_str.find("/device/") != std::string::npos) {
    this->device_messages_.fetch_add(1);
    this->last_device_message_.store(esphome::millis());
    this->has_device_message_.store(true);
  }

  // Right after connecting, the battery polls itself: it publishes `cd=01` to
  // its own `.../App/<id>/ctrl` and expects the broker to deliver it back, upon
  // which it answers on `.../device/...`. But it only starts reading incoming
  // messages once that publish has completed, and a broker on the same access
  // point echoes it before then -- so the battery drops its own poll and stays
  // silent until something else polls it. Hand the poll back once it listens.
  if (strcmp(client, PUBLISH_CLIENT_ID) != 0 && topic_str.find("/App/") != std::string::npos &&
      (payload == "cd=01" || payload == "cd=1")) {
    ESP_LOGI(TAG, "Battery connected on '%s'; resending its own poll in %u ms", topic_str.c_str(),
             (unsigned) SELF_POLL_RESEND_DELAY_MS);
    LockGuard guard(this->self_poll_lock_);
    this->self_poll_topic_ = topic_str;
    this->self_poll_payload_ = payload;
    this->self_poll_at_ = esphome::millis() + SELF_POLL_RESEND_DELAY_MS;
    this->self_poll_pending_ = true;
  }

  std::string translated = this->translate_device_to_external_(topic_str);
  if (translated != topic_str) {
    ESP_LOGV(TAG, "Translated device topic '%s' to external topic '%s'", topic_str.c_str(), translated.c_str());
  }

  for (auto *trigger : this->message_triggers_) {
    trigger->trigger(translated, payload);
  }
}

static void mqtt_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data) {
  auto *self = static_cast<MosquittoBroker *>(handler_args);
  if (self == nullptr) {
    return;
  }
  
  esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;
  (void)event;
  
  switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED:
      ESP_LOGI(TAG, "Publish client connected");
      self->set_publish_state(mqtt::MQTT_CLIENT_CONNECTED);
      break;
    case MQTT_EVENT_DISCONNECTED:
      ESP_LOGI(TAG, "Publish client disconnected");
      self->set_publish_state(mqtt::MQTT_CLIENT_DISCONNECTED);
      break;
    case MQTT_EVENT_ERROR:
      ESP_LOGW(TAG, "Publish client error");
      self->set_publish_state(mqtt::MQTT_CLIENT_DISCONNECTED);
      break;
    default:
      break;
  }
}

void MosquittoBroker::start_publish_task_() {
  if (this->publish_queue_ == nullptr) {
    this->publish_queue_ = xQueueCreate(PUBLISH_QUEUE_LENGTH, sizeof(PublishItem *));
  }
  if (this->publish_queue_ == nullptr ||
      xTaskCreate(&MosquittoBroker::publish_task_, "mosq_publish", PUBLISH_TASK_STACK_BYTES, this, 5,
                  &this->publish_task_handle_) != pdPASS) {
    this->publish_task_handle_ = nullptr;
    ESP_LOGE(TAG, "Failed to start the publish task, will retry; no commands reach the battery until then");
  }
}

void MosquittoBroker::publish_task_(void *param) { static_cast<MosquittoBroker *>(param)->publish_task_loop_(); }

void MosquittoBroker::publish_task_loop_() {
  while (true) {
    PublishItem *item = nullptr;
    if (xQueueReceive(this->publish_queue_, &item, pdMS_TO_TICKS(PUBLISH_TASK_POLL_MS)) == pdTRUE) {
      this->publish_local_(item->topic, item->payload);
      delete item;
    }
    this->maintain_publish_client_();
  }
}

void MosquittoBroker::maintain_publish_client_() {
  if (this->publish_client_reset_.exchange(false)) {
    this->teardown_publish_client_();
  }
  if (!this->broker_started_) {
    // Give the broker two seconds to come up once it is started.
    this->connect_begin_ = esphome::millis() + 2000;
    return;
  }
  if (this->esp_mqtt_client_ == nullptr) {
    if ((int32_t) (esphome::millis() - this->connect_begin_) >= 0) {
      this->start_publish_client_();
    }
    return;
  }
  if (this->is_publish_client_connected()) {
    // The retry interval below counts from when the connection was last up.
    this->connect_begin_ = esphome::millis();
    return;
  }
  // The client reconnects by itself; rebuild it when that gets nowhere. A
  // longer interval keeps this from exhausting the sockets.
  const uint32_t retry_interval = 30000;
  const uint32_t waited = esphome::millis() - this->connect_begin_;
  if (waited > retry_interval) {
    ESP_LOGW(TAG, "Publish client not connected after %u ms, reconnecting...", (unsigned) waited);
    this->teardown_publish_client_();
    this->connect_begin_ = esphome::millis();
  }
}

void MosquittoBroker::teardown_publish_client_() {
  if (this->esp_mqtt_client_ != nullptr) {
    esp_mqtt_client_stop(this->esp_mqtt_client_);
    esp_mqtt_client_destroy(this->esp_mqtt_client_);
    this->esp_mqtt_client_ = nullptr;
  }
  this->publish_state_ = mqtt::MQTT_CLIENT_DISCONNECTED;
}

void MosquittoBroker::start_publish_client_() {
  // Configure ESP-IDF MQTT client for TLS
  esp_mqtt_client_config_t mqtt_cfg = {};
  mqtt_cfg.broker.address.hostname = "127.0.0.1";
  mqtt_cfg.broker.address.port = this->port_;
  
  if (this->tls_enabled_) {
    mqtt_cfg.broker.address.transport = MQTT_TRANSPORT_OVER_SSL;
    // Always provide a certificate to satisfy ESP-IDF's requirement
    // When tls_skip_verification is true, we skip CN check which allows
    // connection even if the certificate doesn't match perfectly
    mqtt_cfg.broker.verification.use_global_ca_store = false;  // Explicitly disable global CA store
    mqtt_cfg.broker.verification.certificate = server_cert_pem;
    mqtt_cfg.broker.verification.certificate_len = strlen(server_cert_pem) + 1;  // Include null terminator
    mqtt_cfg.broker.verification.skip_cert_common_name_check = true;
    mqtt_cfg.broker.verification.common_name = nullptr;
    
    if (this->tls_skip_verification_) {
      ESP_LOGW(TAG, "TLS client: certificate verification relaxed (CN check disabled, accepts broker cert)");
    } else {
      ESP_LOGI(TAG, "TLS client: using broker certificate with CN check disabled");
    }
  } else {
    mqtt_cfg.broker.address.transport = MQTT_TRANSPORT_OVER_TCP;
  }
  
  mqtt_cfg.credentials.client_id = PUBLISH_CLIENT_ID;
  mqtt_cfg.session.keepalive = 60;
  mqtt_cfg.session.disable_clean_session = false;
  
  this->esp_mqtt_client_ = esp_mqtt_client_init(&mqtt_cfg);
  if (this->esp_mqtt_client_ == nullptr) {
    ESP_LOGE(TAG, "Failed to initialize MQTT client");
    this->connect_begin_ = esphome::millis() + 1000;
    return;
  }
  
  // Before the start, so that it cannot overwrite the client's own CONNECTED.
  this->publish_state_ = mqtt::MQTT_CLIENT_CONNECTING;
  esp_mqtt_client_register_event(this->esp_mqtt_client_, static_cast<esp_mqtt_event_id_t>(ESP_EVENT_ANY_ID), mqtt_event_handler, this);
  esp_err_t err = esp_mqtt_client_start(this->esp_mqtt_client_);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to start MQTT client: %d", err);
    this->publish_state_ = mqtt::MQTT_CLIENT_DISCONNECTED;
    esp_mqtt_client_destroy(this->esp_mqtt_client_);
    this->esp_mqtt_client_ = nullptr;
    this->connect_begin_ = esphome::millis() + 1000;
    return;
  }

  this->connect_begin_ = esphome::millis();
  ESP_LOGI(TAG, "Connecting publish client to broker on port %u", this->port_);
}

}  // namespace mosquitto_broker
}  // namespace esphome

#ifdef USE_MOSQUITTO_BROKER_TLS
// When a client's TLS handshake fails, espressif/mosquitto's
// net__socket_accept() just returns: it keeps the TLS session (~21 KiB of
// buffers), the open socket and the slot it had assigned, forever. A few
// failures use up the heap, and the client is left waiting on a connection
// nobody serves.
//
// The slot table is private to that file, but closing an accepted connection
// releases all three. So report the failed handshake as a success, which has
// net__socket_accept() set up a client for it, and close that client before
// the broker gets to see it.
//
// It leaks the same way when the client has reset the connection by then, after
// a failed handshake or a good one: without a peer address there is no client
// to set up. Make one up, and the broker finds the connection dead as usual.
//
// Remove this once a release of espressif/mosquitto cleans up by itself, except
// for the receive timeout, which it needs either way.
struct mosquitto;
struct mosquitto__listener_sock;
/// Only touched by the broker task.
static bool handshake_failed = false;

/// The broker shakes hands with one client at a time, on a blocking socket, so
/// a client that goes silent halfway holds up all the others. ESP-TLS gives up
/// after 10 s, but only looks at the clock when a read returns: make it return.
/// No effect afterwards, as the broker then makes the socket non-blocking.
static const int HANDSHAKE_RECEIVE_TIMEOUT_S = 1;

// NOLINTBEGIN(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,readability-identifier-naming)
extern "C" {
void context__cleanup(struct mosquitto *context, bool force_free);

int __real_esp_tls_server_session_create(esp_tls_cfg_server_t *cfg, int sockfd, esp_tls_t *tls);
int __wrap_esp_tls_server_session_create(esp_tls_cfg_server_t *cfg, int sockfd, esp_tls_t *tls) {
  // Every other TLS server (marstack's) handles these things itself.
  if (xTaskGetCurrentTaskHandle() != esphome::mosquitto_broker::broker_task.load()) {
    return __real_esp_tls_server_session_create(cfg, sockfd, tls);
  }
  struct timeval timeout = {};
  timeout.tv_sec = HANDSHAKE_RECEIVE_TIMEOUT_S;
  if (setsockopt(sockfd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0) {
    ESP_LOGW(esphome::mosquitto_broker::TAG, "Failed to set the TLS handshake timeout: errno %d", errno);
  }
  const int ret = __real_esp_tls_server_session_create(cfg, sockfd, tls);
  if (ret == 0) {
    return 0;
  }
  if (ret == ESP_ERR_ESP_TLS_SERVER_HANDSHAKE_TIMEOUT) {
    ESP_LOGW(esphome::mosquitto_broker::TAG, "TLS handshake timed out, closing the connection");
  } else {
    ESP_LOGW(esphome::mosquitto_broker::TAG, "TLS handshake failed (-0x%04X)%s, closing the connection",
             ret < 0 ? -ret : ret, esphome::marsrelay_tls::handshake_alert(tls).c_str());
  }
  handshake_failed = true;
  return 0;
}

struct mosquitto *__real_net__socket_accept(struct mosquitto__listener_sock *listensock);
struct mosquitto *__wrap_net__socket_accept(struct mosquitto__listener_sock *listensock) {
  handshake_failed = false;
  struct mosquitto *context = __real_net__socket_accept(listensock);
  if (handshake_failed && context != nullptr) {
    context__cleanup(context, true);
    return nullptr;
  }
  return context;
}

int __real_net__socket_get_address(int sock, char *buf, size_t len, uint16_t *remote_port);
int __wrap_net__socket_get_address(int sock, char *buf, size_t len, uint16_t *remote_port) {
  if (__real_net__socket_get_address(sock, buf, len, remote_port) != 0) {
    snprintf(buf, len, "unknown");
  }
  return 0;
}
}
// NOLINTEND(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,readability-identifier-naming)
#endif
