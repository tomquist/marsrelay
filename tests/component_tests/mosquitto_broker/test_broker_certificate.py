"""The certificate embedded in the broker, as the batteries check it."""

from datetime import datetime
from pathlib import Path
import re

from cryptography import x509
from cryptography.hazmat.primitives import serialization
import pytest

SOURCE = Path(__file__).parents[3] / "components/mosquitto_broker/mosquitto_broker.cpp"


def embedded_pem(name: str) -> bytes:
    literal = re.search(rf"{name}\[\] =\n(.*?);\n", SOURCE.read_text(), re.S).group(1)
    return "".join(f"{line}\n" for line in re.findall(r'"(.*?)\\n"', literal)).encode()


@pytest.fixture(name="certificate")
def certificate_fixture() -> x509.Certificate:
    return x509.load_pem_x509_certificate(embedded_pem("server_cert_pem"))


@pytest.mark.parametrize("region", ["eu-central-1", "eu-west-3", "us-east-1"])
def test_covers_the_endpoints_the_batteries_connect_to(certificate, region):
    """Venus control firmware v150+ refuses a certificate for another name (#87)."""
    names = certificate.extensions.get_extension_for_class(x509.SubjectAlternativeName)
    # mbedTLS lets a wildcard stand for exactly the first label.
    assert f"*.iot.{region}.amazonaws.com" in names.value.get_values_for_type(x509.DNSName)


def test_never_expires(certificate):
    """RFC 5280, 4.1.2.5: this date stands for no expiration date."""
    no_expiry = datetime(9999, 12, 31, 23, 59, 59)
    assert certificate.not_valid_after_utc.replace(tzinfo=None) == no_expiry


def test_key_belongs_to_the_certificate(certificate):
    key = serialization.load_pem_private_key(embedded_pem("server_key_pem"), None)
    assert key.public_key() == certificate.public_key()


def test_publish_client_can_verify_it(certificate):
    """The publish client trusts this certificate as its own CA."""
    certificate.verify_directly_issued_by(certificate)
    assert certificate.extensions.get_extension_for_class(x509.BasicConstraints).value.ca
