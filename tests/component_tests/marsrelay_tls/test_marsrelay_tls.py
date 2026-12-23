"""The TLS servers let mbedTLS put their record buffers in PSRAM.

Every TLS connection holds a ~16.7 KiB receive and ~4.4 KiB send buffer, and
from internal RAM alone a few held connections were enough to make every new
handshake fail in mbedtls_ssl_setup (issue #87).
"""
import subprocess
from pathlib import Path

import pytest
from esphome.components import esp32
from esphome.core import CORE

REPO_ROOT = Path(__file__).parents[3]
FIXTURES = REPO_ROOT / "tests" / "fixtures"
SOURCE = REPO_ROOT / "components" / "marsrelay_tls" / "marsrelay_tls.cpp"

INSTALL = "marsrelay_tls::install_allocator();"


def _options() -> dict:
    return CORE.data[esp32.KEY_ESP32][esp32.KEY_SDKCONFIG_OPTIONS]


def _enabled(name: str) -> bool:
    raw = _options().get(name)
    return raw is not None and str(getattr(raw, "value", raw)).strip('"') in ("True", "y")


@pytest.mark.parametrize(
    "fixture", ["marstack_https.yaml", "mosquitto_broker_id_mappings.yaml"]
)
def test_tls_servers_install_the_allocator(fixture, generate_main):
    main_cpp = generate_main(str(FIXTURES / fixture))
    assert INSTALL in main_cpp
    assert _enabled("CONFIG_MBEDTLS_CUSTOM_MEM_ALLOC")
    assert not _enabled("CONFIG_MBEDTLS_INTERNAL_MEM_ALLOC")


def test_user_allocation_choice_wins(generate_main, tmp_path):
    config = (FIXTURES / "marstack_https.yaml").read_text()
    config = config.replace("path: ../../components", f"path: {REPO_ROOT / 'components'}")
    old = "    type: esp-idf\n"
    assert old in config
    config = config.replace(
        old,
        old + "    sdkconfig_options:\n      CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC: y\n",
    )
    path = tmp_path / "config.yaml"
    path.write_text(config)

    main_cpp = generate_main(str(path))
    assert INSTALL not in main_cpp
    assert "CONFIG_MBEDTLS_CUSTOM_MEM_ALLOC" not in _options()


def test_record_buffers_prefer_psram_and_fall_back():
    source = SOURCE.read_text()
    # Large blocks try PSRAM first, small ones internal RAM first, and both
    # fall back to the other heap, so a board without PSRAM still gets memory.
    assert "heap_caps_calloc_prefer(n, size, 2, PSRAM_CAPS, INTERNAL_CAPS)" in source
    assert "heap_caps_calloc_prefer(n, size, 2, INTERNAL_CAPS, PSRAM_CAPS)" in source
    assert "constexpr size_t PSRAM_MIN_BYTES = 4096;" in source


HOST_STUBS = {
    "sdkconfig.h": "",
    "esphome/core/defines.h": "",
    "esp_heap_caps.h": """
#pragma once
#include <cstddef>
#include <cstdlib>
#define MALLOC_CAP_INTERNAL 1
#define MALLOC_CAP_8BIT 2
#define MALLOC_CAP_SPIRAM 4
extern bool psram_first;
template<typename... Caps>
void *heap_caps_calloc_prefer(size_t, size_t, size_t, int first, Caps...) {
  psram_first = (first & MALLOC_CAP_SPIRAM) != 0;
  return nullptr;
}
inline void heap_caps_free(void *ptr) { free(ptr); }
""",
    "mbedtls/platform.h": """
#pragma once
#include <cstddef>
extern void *(*installed_calloc)(size_t, size_t);
inline void mbedtls_platform_set_calloc_free(void *(*c)(size_t, size_t), void (*)(void *)) {
  installed_calloc = c;
}
""",
    "main.cpp": """
#include <cstdint>
#include <cstdio>
#include "marsrelay_tls.h"
bool psram_first;
void *(*installed_calloc)(size_t, size_t);
int main() {
  esphome::marsrelay_tls::install_allocator();
  const size_t cases[][2] = {{1, 2048}, {1, 2049}, {1, 4095}, {1, 4096}, {4095, 1}, {4096, 1},
                             {2, 2047}, {2, 2048}, {16, 0},   {0, 16},   {SIZE_MAX, 2}};
  for (auto &c : cases) {
    installed_calloc(c[0], c[1]);
    putchar(psram_first ? 'P' : 'i');
  }
}
""",
}


def test_psram_threshold_is_exact(tmp_path):
    for name, content in HOST_STUBS.items():
        path = tmp_path / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content)
    binary = tmp_path / "allocator"
    subprocess.run(
        ["g++", "-std=c++17", "-DUSE_ESP_IDF", "-DCONFIG_MBEDTLS_CUSTOM_MEM_ALLOC"]
        + [f"-I{tmp_path}", f"-I{SOURCE.parent}"]
        + [str(tmp_path / "main.cpp"), str(SOURCE), "-o", str(binary)],
        check=True,
    )
    output = subprocess.run([binary], check=True, capture_output=True, text=True).stdout
    # Total bytes: 2048 2049 4095 4096 4095 4096 4094 4096 0 0 overflow
    assert output == "iiiPiPiPiiP"
