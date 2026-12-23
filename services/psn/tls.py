"""The service's own certificate authority. VSH trusts it because the host shows it in place of one of the console's
root certificates (PS3_VSH_PSN_CA, see src/vsh_fs.cpp)."""

from __future__ import annotations

import datetime
import hashlib
import ssl
from pathlib import Path

from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import rsa
from cryptography.x509.oid import NameOID

START = datetime.datetime(2006, 1, 1)
END = datetime.datetime(2037, 12, 31)
# VSH's profile and message clients compare the name of the root with one of 17 characters. The host replaces that name
# with this one, so that the certificate does not have to carry somebody else's.
ROOT = "ps3-decomp Root 1"
DOMAINS = ("playstation.net", "playstation.org", "playstation.com", "ndmdhs.com")


def name(common: str) -> x509.Name:
    return x509.Name([x509.NameAttribute(NameOID.ORGANIZATION_NAME, "ps3-decomp local service"),
                      x509.NameAttribute(NameOID.COMMON_NAME, common)])


def pem(key: rsa.RSAPrivateKey) -> bytes:
    return key.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.TraditionalOpenSSL,
                             serialization.NoEncryption())


class Authority:
    """Issues a certificate for each host name when a client asks for it (SNI), or for the name in `default`."""

    def __init__(self, state: Path):
        self.state = state
        state.mkdir(parents=True, exist_ok=True)
        self.contexts: dict[str, ssl.SSLContext] = {}
        ca, key = state / "ca.pem", state / "ca.key"
        if not ca.exists() or not key.exists() or not self.current(ca):
            private = rsa.generate_private_key(65537, 2048)
            subject = name(ROOT)
            certificate = (x509.CertificateBuilder().subject_name(subject).issuer_name(subject)
                           .public_key(private.public_key()).serial_number(x509.random_serial_number())
                           .not_valid_before(START).not_valid_after(END)
                           .add_extension(x509.BasicConstraints(True, None), critical=True)
                           .sign(private, hashes.SHA256()))
            key.write_bytes(pem(private))
            ca.write_bytes(certificate.public_bytes(serialization.Encoding.PEM))
        self.key = serialization.load_pem_private_key(key.read_bytes(), None)
        self.certificate = x509.load_pem_x509_certificate(ca.read_bytes())
        # VSH keeps the SHA-1 of each root certificate's file, and finds an issuer by a hash of its name.
        subject = hashlib.md5(self.certificate.subject.public_bytes()).digest()[3::-1]
        # Some documents carry a signature instead: an HMAC with a key that VSH has. This is the service's own key for it.
        self.document_key = hashlib.sha1(b"documents" + key.read_bytes()).digest()
        (state / "ca.pin").write_text(f"{hashlib.sha1(ca.read_bytes()).hexdigest()} {subject.hex()}\n{ROOT}\n"
                                      f"{self.document_key.hex()}\n")
        self.hosts = state / "hosts" / self.certificate.fingerprint(hashes.SHA256()).hex()[:12]

    @staticmethod
    def current(ca: Path) -> bool:
        subject = x509.load_pem_x509_certificate(ca.read_bytes()).subject
        return subject.get_attributes_for_oid(NameOID.COMMON_NAME)[0].value == ROOT

    def issue(self, host: str) -> Path:
        path = self.hosts / f"{host.replace('*', '_')}.pem"
        if not path.exists():
            path.parent.mkdir(parents=True, exist_ok=True)
            private = rsa.generate_private_key(65537, 2048)
            names = [host, *(f"*.{domain}" for domain in DOMAINS)]
            certificate = (x509.CertificateBuilder().subject_name(name(host)).issuer_name(self.certificate.subject)
                           .public_key(private.public_key()).serial_number(x509.random_serial_number())
                           .not_valid_before(START).not_valid_after(END)
                           .add_extension(x509.SubjectAlternativeName([x509.DNSName(n) for n in dict.fromkeys(names)]), False)
                           .sign(self.key, hashes.SHA256()))
            path.write_bytes(pem(private) + certificate.public_bytes(serialization.Encoding.PEM)
                             + self.certificate.public_bytes(serialization.Encoding.PEM))
        return path

    def context(self, host: str) -> ssl.SSLContext:
        if host not in self.contexts:
            context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            # The console's library is from the time of TLS 1.0. Only VSH on this machine connects.
            context.minimum_version = ssl.TLSVersion.TLSv1
            context.set_ciphers("ALL:@SECLEVEL=0")
            context.load_cert_chain(self.issue(host))
            self.contexts[host] = context
        return self.contexts[host]

    def server(self, default: str) -> ssl.SSLContext:
        context = self.context(default)

        def choose(connection, host, _):
            if host:
                connection.context = self.context(host)

        context.sni_callback = choose
        return context
