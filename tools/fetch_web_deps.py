#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Fetch the pinned npm packages of the web page and its tests.

Every archive is checked against its npm integrity value before it is opened.
xterm.js goes to components/app_web/web/vendor and is versioned; ws goes to
tests/web/node_modules and is not.
"""

import argparse
import base64
import hashlib
import io
import tarfile
import urllib.request
from pathlib import Path, PurePosixPath

PROJECT = Path(__file__).resolve().parent.parent
VENDOR = PROJECT / "components/app_web/web/vendor"
NODE_MODULES = PROJECT / "tests/web/node_modules"
REGISTRY = "https://registry.npmjs.org"
TIMEOUT_S = 60

XTERM = (
    f"{REGISTRY}/@xterm/xterm/-/xterm-6.0.0.tgz",
    "sha512-TQwDdQGtwwDt+2cgKDLn0IRaSxYu1tSUjgKarSDkUM0ZNiSRXFpjxEsvc/Zgc5kq5omJ+V0a8/kIM2WD3sMOYg==",  # pragma: allowlist secret
)
ADDON_FIT = (
    f"{REGISTRY}/@xterm/addon-fit/-/addon-fit-0.11.0.tgz",
    "sha512-jYcgT6xtVYhnhgxh3QgYDnnNMYTcf8ElbxxFzX0IZo+vabQqSPAjC3c1wJrKB5E19VwQei89QCiZZP86DCPF7g==",  # pragma: allowlist secret
)
WS = (
    f"{REGISTRY}/ws/-/ws-8.23.4.tgz",
    "sha512-fCvBW950sCPQdxt9hnxMvBNfEuoVX+yoX47AfFV1lrNkH2UVa51ek9M44MbNYqJ8yL6akB3JNdzSYGjeDv3DMw==",  # pragma: allowlist secret
)

# Unchanged copies of the ES modules; .js so that they are served with the right type.
XTERM_FILES = {
    "lib/xterm.mjs": "xterm.js",
    "css/xterm.css": "xterm.css",
    "LICENSE": "xterm.LICENSE",
}
ADDON_FIT_FILES = {
    "lib/addon-fit.mjs": "addon-fit.js",
    "LICENSE": "addon-fit.LICENSE",
}


def download(package: tuple) -> dict:
    """Return the verified package's files by path, without the 'package/' prefix."""
    url, integrity = package
    with urllib.request.urlopen(url, timeout=TIMEOUT_S) as response:
        archive = response.read()
    actual = "sha512-" + base64.b64encode(hashlib.sha512(archive).digest()).decode()
    if actual != integrity:
        raise SystemExit(f"{url}: integrity mismatch\n  expected {integrity}\n  actual   {actual}")
    files = {}
    with tarfile.open(fileobj=io.BytesIO(archive), mode="r:gz") as tar:
        for member in tar:
            path = PurePosixPath(member.name)
            if not member.isfile():
                continue
            if path.is_absolute() or ".." in path.parts or len(path.parts) < 2:
                raise SystemExit(f"{url}: unexpected path {member.name}")
            files[PurePosixPath(*path.parts[1:]).as_posix()] = tar.extractfile(member).read()
    return files


def write(path: Path, data: bytes) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)
    print(f"{path.relative_to(PROJECT)}: {len(data)} bytes")


def main() -> None:
    argparse.ArgumentParser(description=__doc__).parse_args()
    for package, names in ((XTERM, XTERM_FILES), (ADDON_FIT, ADDON_FIT_FILES)):
        files = download(package)
        for source, target in names.items():
            write(VENDOR / target, files[source])
    for name, data in download(WS).items():
        write(NODE_MODULES / "ws" / name, data)


if __name__ == "__main__":
    main()
