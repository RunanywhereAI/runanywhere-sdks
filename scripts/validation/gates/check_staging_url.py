#!/usr/bin/env python3
"""Refuse release files whose core was built without a backend URL.

core/CMakeLists.txt compiles $STAGING_BASE_URL into rac_commons. A build without
that variable keeps the placeholder, so an app that starts the SDK without an API
key has no backend and its telemetry goes nowhere. Nothing else about such a file
looks wrong. The 0.20.37 iOS and Linux files shipped like that: they were built by
hand and uploaded over the files from CI.

Run it on the exact files that go on a GitHub Release, hand-built ones included:

    check_staging_url.py FILE [FILE ...]

Reads .zip, .aar, .jar, .whl, .tar.gz and .tgz, archives inside archives too.
Anything else is scanned as it is. Fails when no file contains the core at all,
because then nothing was checked.
"""
from __future__ import annotations

import io
import sys
import tarfile
import zipfile
from collections.abc import Iterator
from pathlib import Path

from check_plugin_natives import PLACEHOLDER_STAGING_URL

# An endpoint the core calls: a string in every build of it, WASM included, and in
# nothing that merely links to it.
CORE_MARKER = b"/api/v1/auth/sdk/authenticate"
NATIVE_SUFFIXES = (".a", ".lib", ".so", ".dylib", ".dll", ".wasm", ".node", ".pyd")


def leaves(name: str, data: bytes) -> Iterator[tuple[str, bytes]]:
    """Every file in `data`, with archives unpacked all the way down."""
    if zipfile.is_zipfile(io.BytesIO(data)) and data.startswith(b"PK"):
        with zipfile.ZipFile(io.BytesIO(data)) as archive:
            for member in archive.infolist():
                if not member.is_dir():
                    yield from leaves(f"{name}!{member.filename}", archive.read(member))
    elif data.startswith(b"\x1f\x8b") and name.endswith((".tar.gz", ".tgz")):
        with tarfile.open(fileobj=io.BytesIO(data), mode="r:gz") as archive:
            for member in archive:
                content = archive.extractfile(member) if member.isfile() else None
                if content is not None:
                    yield from leaves(f"{name}!{member.name}", content.read())
    else:
        yield name, data


def is_native(name: str, data: bytes) -> bool:
    """Headers and docs may name the placeholder; only compiled code matters."""
    return name.endswith(NATIVE_SUFFIXES) or b"\0" in data[:4096]


def main(paths: list[str]) -> int:
    if not paths:
        print(__doc__, file=sys.stderr)
        return 2
    cores = 0
    bad: list[str] = []
    for path in map(Path, paths):
        for name, data in leaves(path.name, path.read_bytes()):
            if not is_native(name, data):
                continue
            if PLACEHOLDER_STAGING_URL in data:
                bad.append(name)
            elif CORE_MARKER in data:
                cores += 1
                print(f"  ok    {name}")
    for name in bad:
        print(f"  FAIL  {name}: built without STAGING_BASE_URL")
    if bad:
        print("Rebuild these with STAGING_BASE_URL set when CMake configures.", file=sys.stderr)
        return 1
    if cores == 0:
        print("None of these files contains the core, so nothing was checked.", file=sys.stderr)
        return 1
    print(f"{cores} build(s) of the core, none with the placeholder.")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
