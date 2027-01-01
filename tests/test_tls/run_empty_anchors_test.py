#!/usr/bin/env python3
"""an empty SecTrust anchor array is not the system's root list.

  1. the runtime's extracted SecTrust anchor state decision (empty_anchors_test.cpp, clang++);
  2. the Android-free trust-anchor selection used by HostNet.kt (TrustAnchors.kt) on this machine's JVM, with
     certificates made here for the test. No real system root, no network, no Android class is used.

    python3 tests/test_tls/run_empty_anchors_test.py
Outputs go to work/empty_anchors_test/ (ignored by git).
"""

from __future__ import annotations

import datetime
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TEST_DIR = Path(__file__).resolve().parent
WORK = ROOT / "work" / "empty_anchors_test"
KT = ROOT / "android-app" / "src" / "main" / "kotlin" / "com" / "K1rAQu" / "Machlator"

sys.path.insert(0, str(ROOT / "tools"))
import host_load  # noqa: E402
import toolchain  # noqa: E402


def compiler() -> list[str]:
    clang = shutil.which("clang++")
    if clang:
        return [clang]
    zig = shutil.which("zig")
    if zig:
        return [zig, "c++"]
    raise SystemExit("neither clang++ nor zig found")


def run(cmd: list, check: bool = True, **kw) -> subprocess.CompletedProcess:
    str_cmd = [str(c) for c in cmd]
    print(">>", " ".join(str_cmd), flush=True)
    return subprocess.run(str_cmd, check=check, **kw)


def make_certs(out: Path) -> None:
    from cryptography import x509
    from cryptography.hazmat.primitives import hashes, serialization
    from cryptography.hazmat.primitives.asymmetric import rsa
    from cryptography.x509.oid import NameOID

    now = datetime.datetime.now(datetime.timezone.utc).replace(microsecond=0)
    day = datetime.timedelta(days=1)

    def name(cn: str):
        return x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, cn)])

    def certificate(subject: str, key, issuer: str, issuer_key, ca: bool):
        return (x509.CertificateBuilder().subject_name(name(subject)).issuer_name(name(issuer)).public_key(key.public_key())
                .serial_number(x509.random_serial_number()).not_valid_before(now - day).not_valid_after(now + day)
                .add_extension(x509.BasicConstraints(ca=ca, path_length=None), critical=True)
                .sign(issuer_key, hashes.SHA256()))

    cas = {}
    for stem in ("ca", "ca2"):
        key = rsa.generate_private_key(public_exponent=65537, key_size=2048)
        cas[stem] = (key, certificate(f"{stem}", key, f"{stem}", key, True))
        (out / f"{stem}.der").write_bytes(cas[stem][1].public_bytes(serialization.Encoding.DER))
    for stem, ca in (("leaf", "ca"), ("otherleaf", "ca2")):
        key = rsa.generate_private_key(public_exponent=65537, key_size=2048)
        ca_key, _ = cas[ca]
        leaf = certificate(f"{stem}", key, f"{ca}", ca_key, False)
        (out / f"{stem}.der").write_bytes(leaf.public_bytes(serialization.Encoding.DER))


def cpp_test() -> int:
    exe = WORK / ("empty_anchors_test.exe" if sys.platform == "win32" else "empty_anchors_test")
    cmd = [*compiler(), "-std=c++20", "-O1", "-Wall", "-Wextra", "-I", ROOT / "runtime",
           TEST_DIR / "empty_anchors_test.cpp", ROOT / "runtime" / "frameworks" / "host_net_util.cpp", "-o", exe]
    run(cmd)
    return run([exe], check=False).returncode


def kotlin_test() -> int:
    tc = toolchain.find(java=True, kotlin=True)
    jar = WORK / "empty_anchors_test.jar"
    javatmp = WORK / "javatmp"
    javatmp.mkdir(exist_ok=True)
    # HostNet.kt itself is compiled too (not the app): these small stubs stand in for the Android classes it names.
    stubs = WORK / "stubs"
    stubs.mkdir()
    (stubs / "AndroidStubs.kt").write_text(
        "package android.os\n"
        "object SystemClock { @JvmStatic fun elapsedRealtime(): Long = System.nanoTime() / 1000000 }\n")
    (stubs / "AndroidLogStub.kt").write_text(
        "package android.util\n"
        "object Log { @JvmStatic fun w(tag: String, msg: String): Int = 0 }\n")
    (stubs / "AndroidX509Stub.kt").write_text(
        "package android.net.http\n"
        "import java.security.cert.X509Certificate\n"
        "import javax.net.ssl.X509TrustManager\n"
        "class X509TrustManagerExtensions(private val tm: X509TrustManager) {\n"
        "    fun checkServerTrusted(chain: Array<X509Certificate>, authType: String, host: String): List<X509Certificate> {\n"
        "        tm.checkServerTrusted(chain, authType)\n"
        "        return chain.toList()\n"
        "    }\n"
        "}\n")
    (stubs / "MachlatorJniStub.kt").write_text(
        "package com.K1rAQu.Machlator\n"
        "object MachlatorJni { @JvmStatic fun nativeHttpProgress(progress: Long, have: Long, expected: Long) {} }\n")
    cmd = [tc.kotlinc, f"-Djava.io.tmpdir={javatmp}", "-jvm-target", "17", "-nowarn", "-d", jar,
           KT / "HostNet.kt", KT / "TrustAnchors.kt", KT / "Https.kt", KT / "HttpRedirect.kt", KT / "TlsNames.kt",
           *(stubs / name for name in ("AndroidStubs.kt", "AndroidLogStub.kt", "AndroidX509Stub.kt", "MachlatorJniStub.kt")),
           TEST_DIR / "EmptyAnchorsTest.kt"]
    run(cmd, env=tc.env())
    java = tc.java_home / "bin" / ("java.exe" if sys.platform == "win32" else "java")
    cp = f"{jar}{';' if sys.platform == 'win32' else ':'}{tc.kotlin_stdlib}"
    return run([java, "-cp", cp, "EmptyAnchorsTestKt", WORK / "certs"], check=False).returncode


def main() -> int:
    host_load.be_gentle()
    if WORK.exists():
        shutil.rmtree(WORK)
    WORK.mkdir(parents=True)
    certs = WORK / "certs"
    certs.mkdir()
    make_certs(certs)
    first = cpp_test()
    second = kotlin_test()
    print("empty anchors:", "PASS" if not first and not second else "FAIL")
    return first or second


if __name__ == "__main__":
    raise SystemExit(main())
