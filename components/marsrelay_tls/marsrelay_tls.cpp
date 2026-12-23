#include "marsrelay_tls.h"

#include "esphome/core/defines.h"

#ifdef USE_ESP_IDF
#include <sdkconfig.h>
#endif

#if defined(USE_ESP_IDF) && defined(CONFIG_MBEDTLS_CUSTOM_MEM_ALLOC)

#include <cstddef>
#include <cstdint>

#include <esp_heap_caps.h>
#include <mbedtls/platform.h>

namespace esphome {
namespace marsrelay_tls {

namespace {

// mbedTLS's record buffers (CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN and
// CONFIG_MBEDTLS_SSL_OUT_CONTENT_LEN plus record overhead) are the only
// allocations it makes that are this large, and they live as long as the
// connection does. Everything smaller is short-lived handshake and crypto
// state, which stays in faster internal RAM.
constexpr size_t PSRAM_MIN_BYTES = 4096;

constexpr uint32_t INTERNAL_CAPS = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
constexpr uint32_t PSRAM_CAPS = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;

// Either heap falls back to the other, so a board without PSRAM gets internal
// RAM as before, and a full internal heap can still borrow from PSRAM.
void *tls_calloc(size_t n, size_t size) {
  // n * size >= PSRAM_MIN_BYTES, without the overflow.
  if (size != 0 && n > (PSRAM_MIN_BYTES - 1) / size) {
    return heap_caps_calloc_prefer(n, size, 2, PSRAM_CAPS, INTERNAL_CAPS);
  }
  return heap_caps_calloc_prefer(n, size, 2, INTERNAL_CAPS, PSRAM_CAPS);
}

// Also frees what mbedTLS allocated with plain calloc() before install_allocator().
void tls_free(void *ptr) { heap_caps_free(ptr); }

}  // namespace

void install_allocator() { mbedtls_platform_set_calloc_free(tls_calloc, tls_free); }

}  // namespace marsrelay_tls
}  // namespace esphome

#else

namespace esphome {
namespace marsrelay_tls {

void install_allocator() {}

}  // namespace marsrelay_tls
}  // namespace esphome

#endif
