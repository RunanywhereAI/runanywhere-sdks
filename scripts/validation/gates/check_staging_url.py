#!/usr/bin/env python3
"""Refuse release files whose core was built without a backend URL.

core/CMakeLists.txt compiles $STAGING_BASE_URL into rac_commons. A build without
that variable keeps the placeholder, so an app that starts the SDK without an API
key has no backend and its telemetry goes nowhere. Nothing else about such a file
looks wrong. The 0.20.37 iOS and Linux files shipped like that.

Run it on the exact files that go on a GitHub Release, hand-built ones included:

    STAGING_BASE_URL=... check_staging_url.py FILE [FILE ...]

Every build of the core must contain that URL. It is never printed.

Reads .zip, .aar, .jar, .whl, .tar.gz and .tgz, archives inside archives too.
Anything else is scanned as it is. A file without the core is only named, because the
engine archives have none. Fails when no file contains the core at all, because then
nothing was checked.
"""
from __future__ import annotations

import io
import os
import re
import struct
import sys
import tarfile
import zipfile
from collections.abc import Iterator
from pathlib import Path

# development_config.cpp.template puts this in front of the URL. It is in every build of
# the core, WASM included, and not in a library that only links to it, like the JNI bridge.
URL_LABEL = b"rac-staging-base-url="
# A log text in rac_core.cpp. It also finds a core that is older than the label, which
# cannot show its URL and so must not be released.
CORE_TEXT = b"RunAnywhere Commons shutting down"
# A host name. No part of it begins or ends with a hyphen or is longer than 63 characters, and the
# letter after the last dot keeps out addresses like 127.0.0.1.
PART_END = r"([A-Za-z0-9-]{0,61}[A-Za-z0-9])?"
USABLE_URL = re.compile(
    rf"https://(?P<host>([A-Za-z0-9]{PART_END}\.)+[A-Za-z]{PART_END})(:(?P<port>\d+))?(/[^\s?#]*)?"
)
MAX_HOST = 253  # of DNS; the core refuses more than 255
MAX_URL = 511  # bytes; the core cuts off the rest (g_base_url in environment.cpp)
# The runtime treats a URL with one of these as not set (rac_dev_config_usability.cpp).
PLACEHOLDERS = ("your_", "<your", "replace_me", "placeholder")
# Names that are never a backend (RFC 2606), or only one in the same local network (RFC 6762), like
# the default in idl/sdk_defaults.proto.
RESERVED_ENDS = (
    ".example",
    ".example.com",
    ".example.net",
    ".example.org",
    ".invalid",
    ".local",
    ".localhost",
    ".test",
)
UNIVERSAL_MAGIC = b"\xca\xfe\xba\xbe"
NATIVE_SUFFIXES = (".a", ".lib", ".so", ".dylib", ".dll", ".wasm", ".node", ".pyd")


def is_usable(url: str) -> bool:
    """Whether an app that has this URL compiled in can reach a backend."""
    is_placeholder = any(text in url.lower() for text in PLACEHOLDERS)
    match = USABLE_URL.fullmatch(url)
    if match is None or is_placeholder or len(url.encode()) > MAX_URL:
        return False
    host = match["host"].lower()
    is_host = len(host) <= MAX_HOST and not f".{host}".endswith(RESERVED_ENDS)
    return is_host and int(match["port"] or 443) in range(1, 65536)


def architectures(data: bytes) -> list[bytes]:
    """The builds inside a universal Mach-O file; any other file as it is."""
    count = int.from_bytes(data[4:8], "big")
    # A Java class file starts with the same four bytes, then its version: 45 or more.
    if not data.startswith(UNIVERSAL_MAGIC) or count >= 45:
        return [data]
    headers = struct.iter_unpack(">5I", data[8 : 8 + 20 * count])
    return [data[offset : offset + size] for _cpu, _subtype, offset, size, _align in headers]


def leaves(name: str, data: bytes) -> Iterator[tuple[str, bytes]]:
    """Every file in `data`, with archives and universal binaries unpacked all the way down."""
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
        for build in architectures(data):
            yield name, build


def is_native(name: str, data: bytes) -> bool:
    """Sources may contain the label; only compiled code matters."""
    return name.endswith(NATIVE_SUFFIXES) or b"\0" in data[:4096]


def main(paths: list[str]) -> int:
    if not paths:
        print(__doc__, file=sys.stderr)
        return 2
    url = os.environ.get("STAGING_BASE_URL", "")
    if not is_usable(url):
        print("STAGING_BASE_URL is not set to a usable https URL, so nothing can be checked.", file=sys.stderr)
        return 2
    # The URL has to end there: a longer one is a different one.
    expected = re.compile(re.escape(URL_LABEL + url.encode()) + rb"(?![!-~\x80-\xff])")
    cores = 0
    bad: list[str] = []
    for path in map(Path, paths):
        found = cores + len(bad)
        for name, data in leaves(path.name, path.read_bytes()):
            labels = data.count(URL_LABEL)
            is_core = labels > 0 or CORE_TEXT in data
            if not is_core or not is_native(name, data):
                continue
            if labels > 0 and len(expected.findall(data)) == labels:
                cores += 1
                print(f"  ok    {name}")
            else:
                bad.append(name)
        if cores + len(bad) == found:
            print(f"  none  {path.name}: no core in it")
    for name in bad:
        print(f"  FAIL  {name}: does not contain the backend URL")
    if bad:
        print("Rebuild these with STAGING_BASE_URL set when CMake configures.", file=sys.stderr)
        return 1
    if cores == 0:
        print("None of these files contains the core, so nothing was checked.", file=sys.stderr)
        return 1
    print(f"{cores} build(s) of the core, all with the backend URL.")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
