"""The broker survives clients whose TLS handshake fails or stalls (issue #87)."""
import re
from pathlib import Path

import pytest
from esphome.core import CORE

FIXTURES = Path(__file__).parents[3] / "tests" / "fixtures"
SOURCE = (
    Path(__file__).parents[3] / "components" / "mosquitto_broker" / "mosquitto_broker.cpp"
)

WRAPPED = [
    "esp_tls_server_session_create",
    "net__socket_accept",
    "net__socket_get_address",
]


def _defines() -> set[str]:
    return {define.name for define in CORE.defines}


@pytest.mark.parametrize("function", WRAPPED)
def test_tls_broker_releases_failed_handshakes(function, generate_main):
    # espressif/mosquitto leaks the session, socket and slot of each of them.
    generate_main(str(FIXTURES / "mosquitto_broker_ethernet.yaml"))
    assert "USE_MOSQUITTO_BROKER_TLS" in _defines()
    assert f"-Wl,--wrap={function}" in CORE.build_flags
    assert f"-Wl,--undefined=__wrap_{function}" in CORE.build_flags
    assert f"__wrap_{function}(" in SOURCE.read_text()


def test_plain_broker_is_not_wrapped(generate_main, tmp_path):
    # The wrappers are compiled out then, so the flags must go with them.
    config = (FIXTURES / "mosquitto_broker_ethernet.yaml").read_text()
    config = config.replace(
        "path: ../../components", f"path: {FIXTURES.parents[1] / 'components'}"
    )
    assert "\nmosquitto_broker:\n" in config
    path = tmp_path / "config.yaml"
    path.write_text(
        config.replace("\nmosquitto_broker:\n", "\nmosquitto_broker:\n  tls: false\n")
    )
    generate_main(str(path))
    assert "USE_MOSQUITTO_BROKER_TLS" not in _defines()
    assert not any("--wrap=net__socket" in flag for flag in CORE.build_flags)


def test_silent_client_cannot_hold_up_the_handshake():
    # ESP-TLS only checks its handshake timeout when a read returns, which on
    # the broker's blocking socket takes a receive timeout.
    source = SOURCE.read_text()
    wrapper = source[source.index("int __wrap_esp_tls_server_session_create(") :]
    before, _, _ = wrapper.partition("const int ret = __real_esp_tls_server_session_create(")
    assert "SO_RCVTIMEO" in before


def _body(function: str) -> str:
    source = SOURCE.read_text()
    match = re.search(
        rf"^void MosquittoBroker::{function}\(.*?^}}", source, re.MULTILINE | re.DOTALL
    )
    assert match, function
    return match.group(0)


@pytest.mark.parametrize(
    "function",
    ["setup", "loop", "publish_message", "enqueue_publish_", "resend_self_poll_"],
)
def test_loop_never_waits_for_the_publish_client(function):
    # esp-mqtt's calls wait for a connect in progress, up to 20 s; on the
    # ESPHome loop that trips the 5 s task watchdog.
    body = _body(function)
    assert "esp_mqtt_client_" not in body
    for blocking in ("publish_local_(", "teardown_publish_client_(", "start_publish_client_("):
        assert blocking not in body


def test_publish_task_creation_is_retried():
    # Without the task no command reaches the battery until the next reboot.
    assert "this->start_publish_task_();" in _body("loop")
    assert "start_publish_task_" not in _body("setup")
