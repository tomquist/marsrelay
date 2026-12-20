"""The TLS servers let mbedTLS put their record buffers in PSRAM.

Every TLS connection holds a ~16.7 KiB receive and ~4.4 KiB send buffer, and
from internal RAM alone a few held connections were enough to make every new
handshake fail in mbedtls_ssl_setup (issue #87).
"""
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
