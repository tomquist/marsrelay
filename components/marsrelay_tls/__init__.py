"""Lets mbedTLS put its TLS record buffers in PSRAM.

Every TLS connection the Marsrelay serves (the battery's MQTT over TLS, the
Venus telemetry upload over HTTPS) has mbedTLS allocate a ~16.7 KiB receive
buffer and a ~4.4 KiB send buffer for as long as the connection lives, and the
marstack listener holds answered connections open for 25 s on purpose. ESP-IDF
takes all of that from internal RAM, which WiFi and lwIP need as well. Once the
internal heap is too short or too fragmented for the receive buffer, every new
handshake fails in mbedtls_ssl_setup (-0x7F00 on mbedTLS 3, -0x008D on the
mbedTLS 4 of ESP-IDF 6 / ESPHome 2026.12, both "allocation failed").

This switches mbedTLS to a custom allocator (CONFIG_MBEDTLS_CUSTOM_MEM_ALLOC)
that puts allocations of 4 KiB and more, which are those buffers, in PSRAM
when there is PSRAM, and takes the rest from internal RAM, as before. Either
kind falls back to the other heap when its own is full, so a board without
PSRAM behaves as it did. The Marsrelay components that serve TLS auto-load
this one, so configs users already downloaded get it without a change.

A choice of mbedTLS memory allocation in the user's `sdkconfig_options` wins,
and leaves this off.
"""

import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.components import esp32
from esphome.core import CORE

CODEOWNERS = ["@marsrelay"]

CONFIG_SCHEMA = cv.Schema({})

marsrelay_tls_ns = cg.esphome_ns.namespace("marsrelay_tls")

# The members of ESP-IDF's "Memory allocation strategy" choice for mbedTLS.
MEM_ALLOC_OPTIONS = (
    "CONFIG_MBEDTLS_INTERNAL_MEM_ALLOC",
    "CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC",
    "CONFIG_MBEDTLS_DEFAULT_MEM_ALLOC",
    "CONFIG_MBEDTLS_CUSTOM_MEM_ALLOC",
    "CONFIG_MBEDTLS_IRAM_8BIT_MEM_ALLOC",
)


async def to_code(config):
    # Arduino's mbedTLS is prebuilt, so its allocation strategy is fixed.
    if not CORE.is_esp32 or CORE.target_framework != "esp-idf":
        return
    options = CORE.data[esp32.KEY_ESP32][esp32.KEY_SDKCONFIG_OPTIONS]
    if any(option in options for option in MEM_ALLOC_OPTIONS):
        return
    esp32.add_idf_sdkconfig_option("CONFIG_MBEDTLS_CUSTOM_MEM_ALLOC", True)
    esp32.add_idf_sdkconfig_option("CONFIG_MBEDTLS_INTERNAL_MEM_ALLOC", False)
    # Runs from setup() ahead of every component's own setup, so before WiFi
    # or any TLS server starts.
    cg.add(marsrelay_tls_ns.install_allocator())
