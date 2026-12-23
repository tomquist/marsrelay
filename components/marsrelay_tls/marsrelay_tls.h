#pragma once

namespace esphome {
namespace marsrelay_tls {

/// Routes mbedTLS allocations through an allocator that puts its TLS record
/// buffers in PSRAM when there is PSRAM; see __init__.py. Needs
/// CONFIG_MBEDTLS_CUSTOM_MEM_ALLOC, and does nothing without it.
void install_allocator();

}  // namespace marsrelay_tls
}  // namespace esphome
