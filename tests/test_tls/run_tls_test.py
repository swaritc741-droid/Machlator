#!/usr/bin/env python3
"""Secure Transport (runtime/frameworks/secure_transport.cpp) on this PC, no phone:

  1. its records, states and codes over a made-up TLS (secure_transport_test.cpp, GoogleTest);
  2. the whole way with real TLS: a client that uses it as libcurl does, the bridge host_tls_jni.inl and HostTls.kt on this
     machine's JVM, against servers of Python's ssl module (OpenSSL) with certificates made for the test, and one public
     server (left out when there is no network, or with --offline).

The TLS engine here is the JDK's, not Android's (Conscrypt), and the check of the certificates is the test's own
(HostNet.kt needs Android).

    python tests/test_tls/run_tls_test.py [--offline]
Outputs go to work/tls_test/ (ignored by git).
"""

from __future__ import annotations

import datetime
import ipaddress
import shutil
import socket
import ssl
import subprocess
import sys
import threading
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TEST_DIR = Path(__file__).resolve().parent
WORK = ROOT / "work" / "tls_test"
CPP = ROOT / "android-app" / "src" / "main" / "cpp"
KT = ROOT / "android-app" / "src" / "main" / "kotlin" / "com" / "K1rAQu" / "Machlator"
PUBLIC = "example.com"

sys.path.insert(0, str(ROOT / "tools"))
import host_load  # noqa: E402
import toolchain  # noqa: E402


def run(cmd: list, check: bool = True, **kw) -> subprocess.CompletedProcess:
    str_cmd = [str(c) for c in cmd]
    print(">>", Path(str_cmd[0]).name, " ".join(str_cmd[1:]), flush=True)
    return subprocess.run(str_cmd, check=check, **kw)


def core_test(zig: str, tc) -> int:
    gtest = tc.ndk / "sources" / "third_party" / "googletest"
    exe = WORK / ("secure_transport_test.exe" if sys.platform == "win32" else "secure_transport_test")
    run([zig, "c++", "-std=c++20", "-O1", "-Wall", "-Wextra", "-I", ROOT / "runtime", "-isystem", gtest / "include", "-isystem", gtest,
         TEST_DIR / "secure_transport_test.cpp", ROOT / "runtime" / "frameworks" / "secure_transport.cpp",
         gtest / "src" / "gtest-all.cc", gtest / "src" / "gtest_main.cc", "-o", exe])
    return run([exe, "--gtest_color=no", "--gtest_brief=1"], check=False).returncode


def make_certs(out: Path) -> None:
    from cryptography import x509
    from cryptography.hazmat.primitives import hashes, serialization
    from cryptography.hazmat.primitives.asymmetric import ec, rsa
    from cryptography.x509.oid import NameOID

    now = datetime.datetime.now(datetime.timezone.utc).replace(microsecond=0)
    day = datetime.timedelta(days=1)

    def name(cn: str):
        return x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, cn)])

    def cert(subject: str, key, issuer: str, issuer_key, ca: bool, begin, end, names=()):
        b = (x509.CertificateBuilder().subject_name(name(subject)).issuer_name(name(issuer)).public_key(key.public_key())
             .serial_number(x509.random_serial_number()).not_valid_before(begin).not_valid_after(end)
             .add_extension(x509.BasicConstraints(ca=ca, path_length=None), critical=True))
        if names:
            b = b.add_extension(x509.SubjectAlternativeName([
                x509.IPAddress(ipaddress.ip_address(n)) if n[0].isdigit() else x509.DNSName(n) for n in names]), critical=False)
        return b.sign(issuer_key, hashes.SHA256())

    def save(stem: str, key, *chain) -> None:
        pem = b"".join(c.public_bytes(serialization.Encoding.PEM) for c in chain)
        (out / f"{stem}.pem").write_bytes(pem + key.private_bytes(
            serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8, serialization.NoEncryption()))
        (out / f"{stem}.der").write_bytes(chain[0].public_bytes(serialization.Encoding.DER))

    cas = {}
    for stem in ("ca", "ca2"):
        key = rsa.generate_private_key(public_exponent=65537, key_size=2048)
        cas[stem] = (key, cert(f"machlator test {stem}", key, f"machlator test {stem}", key, True, now - 10 * day, now + 10 * day))
        save(stem, *cas[stem])
    names = ("good.test", "127.0.0.1")
    for stem, ca, key, begin, end in (
            ("good", "ca", rsa.generate_private_key(public_exponent=65537, key_size=2048), now - day, now + day),
            ("expired", "ca", ec.generate_private_key(ec.SECP256R1()), now - 3 * day, now - day),
            ("unknown", "ca2", ec.generate_private_key(ec.SECP256R1()), now - day, now + day)):
        ca_key, ca_cert = cas[ca]
        save(stem, key, cert("good.test", key, f"machlator test {ca}", ca_key, False, begin, end, names), ca_cert)
    key = ec.generate_private_key(ec.SECP256R1())
    save("self", key, cert("good.test", key, "good.test", key, False, now - day, now + day, names))


class Server(threading.Thread):
    """Reads a length (4 bytes) and so many bytes, and sends the bytes back."""

    def __init__(self, kind: str, certs: Path):
        super().__init__(daemon=True)
        self.kind = kind
        self.names: list[str | None] = []
        self.listener = socket.create_server(("127.0.0.1", 0))
        self.port = self.listener.getsockname()[1]
        self.ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        self.ctx.load_cert_chain(certs / f"{kind if (certs / f'{kind}.pem').exists() else 'good'}.pem")
        self.ctx.set_alpn_protocols(["http/1.1"])
        self.ctx.sni_callback = lambda _sock, name, _ctx: self.names.append(name)
        if kind == "tls13":
            self.ctx.minimum_version = ssl.TLSVersion.TLSv1_3
        self.start()

    def run(self) -> None:
        while True:
            raw, _ = self.listener.accept()
            threading.Thread(target=self.serve, args=(raw,), daemon=True).start()

    def serve(self, raw: socket.socket) -> None:
        raw.settimeout(30)
        try:
            if self.kind == "hangup":
                raw.recv(10)
                return
            if self.kind == "plain":
                raw.recv(4096)
                raw.sendall(b"HTTP/1.1 400 Bad Request\r\nConnection: close\r\n\r\n")
                return
            with self.ctx.wrap_socket(raw, server_side=True, suppress_ragged_eofs=False) as s:
                def exactly(n: int) -> bytes:
                    parts = bytearray()
                    while len(parts) < n:
                        part = s.recv(min(65536, n - len(parts)))
                        if not part:
                            raise OSError("cut")
                        parts += part
                    return bytes(parts)

                s.sendall(exactly(int.from_bytes(exactly(4), "big")))
                if self.kind != "abrupt":
                    s.unwrap()
        except (OSError, ssl.SSLError):
            pass  # the client refused the certificate: what the test is about
        finally:
            raw.close()


def online() -> bool:
    try:
        socket.create_connection((PUBLIC, 443), timeout=5).close()
        return True
    except OSError:
        return False


def jvm_test(zig: str, tc, with_public: bool) -> int:
    java_home = Path(tc.env()["JAVA_HOME"])
    dll = WORK / ("tls_jni_test.dll" if sys.platform == "win32" else "libtls_jni_test.so")
    run([zig, "c++", "-shared", "-std=c++20", "-O1", "-Wall", "-I", ROOT / "runtime", "-I", CPP, "-I", java_home / "include",
         "-I", java_home / "include" / ("win32" if sys.platform == "win32" else "linux"), TEST_DIR / "tls_jni_test.cpp",
         ROOT / "runtime" / "frameworks" / "secure_transport.cpp", "-o", dll,
         *(["-lws2_32"] if sys.platform == "win32" else ["-fPIC"])])
    jar = WORK / "tls_jni_test.jar"
    run([tc.kotlinc, "-jvm-target", "17", "-nowarn", "-d", jar, KT / "HostTls.kt", KT / "TlsNames.kt",
         TEST_DIR / "TlsJniTest.kt"], env=tc.env())
    certs = WORK / "certs"
    if certs.exists():
        shutil.rmtree(certs)
    certs.mkdir(parents=True)
    make_certs(certs)
    servers = {k: Server(k, certs) for k in ("good", "expired", "unknown", "self", "abrupt", "tls13", "plain", "hangup")}
    java = java_home / "bin" / ("java.exe" if sys.platform == "win32" else "java")
    sep = ";" if sys.platform == "win32" else ":"
    rc = run([java, "-cp", f"{jar}{sep}{tc.kotlin_stdlib}", "com.K1rAQu.Machlator.TlsJniTestKt", dll, certs,
              *(f"{k}={s.port}" for k, s in servers.items()), *([f"public={PUBLIC}"] if with_public else [])],
             check=False, timeout=280).returncode
    names = set(servers["good"].names)
    fine = {"good.test", "other.test", None} == names
    print("ok   the server is told the name, never an address" if fine else f"FAIL names the server was told: {names}")
    if not with_public:
        print("---- no public server was asked (--offline or no network)")
    return rc or (0 if fine else 1)


def main() -> int:
    host_load.be_gentle()
    zig = shutil.which("zig")
    if not zig:
        raise SystemExit("zig not found")
    tc = toolchain.find()
    WORK.mkdir(parents=True, exist_ok=True)
    with ThreadPoolExecutor() as pool:
        core = pool.submit(core_test, zig, tc)
        second = jvm_test(zig, tc, "--offline" not in sys.argv[1:] and online())
        first = core.result()
    print("TLS tests:", "PASS" if not first and not second else "FAIL")
    return first or second


if __name__ == "__main__":
    raise SystemExit(main())
