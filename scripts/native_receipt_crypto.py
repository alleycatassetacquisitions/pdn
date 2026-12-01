"""Build the same pinned ESP-IDF Mbed TLS source for native PDN binaries."""
import os
from pathlib import Path
import shutil
import subprocess

Import("env")  # noqa: F821

packages = Path(env.subst("$PROJECT_PACKAGES_DIR"))
source = packages / "framework-espidf/components/mbedtls/mbedtls"
if not (source / "library/ecdsa.c").is_file():
    raise RuntimeError("Install the pinned ESP-IDF package with an ESP32-S3 PDN build first")
cmake = shutil.which("cmake") or str(packages / "tool-cmake/bin/cmake")
build = Path(env.subst("$PROJECT_BUILD_DIR")) / "receipt-crypto"
archive = build / "library/libmbedcrypto.a"
if not archive.is_file() and not env.IsIntegrationDump():
    subprocess.run([cmake, "-S", str(source), "-B", str(build), "-DENABLE_PROGRAMS=OFF",
                    "-DENABLE_TESTING=OFF", "-DCMAKE_BUILD_TYPE=Release"], check=True)
    subprocess.run([cmake, "--build", str(build), "--target", "mbedcrypto", "-j",
                    str(min(8, os.cpu_count() or 1))], check=True)
env.Append(CPPPATH=[str(source / "include")], LIBS=[env.File(str(archive))])
