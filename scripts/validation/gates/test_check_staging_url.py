#!/usr/bin/env python3
"""Tests for check_staging_url.py. Run: python3 scripts/validation/gates/test_check_staging_url.py"""
from __future__ import annotations

import contextlib
import io
import os
import re
import struct
import tarfile
import tempfile
import unittest
import zipfile
from pathlib import Path
from unittest import mock

from check_staging_url import CORE_TEXT, MAX_URL, PLACEHOLDERS, URL_LABEL, architectures, main

URL = "https://backend.example.dev"
LONG_PART = "a" * 63
CORE_SOURCES = Path(__file__).resolve().parents[3] / "core/src"


def core(baked: str) -> bytes:
    return b"\x7fELF\0" + CORE_TEXT + b"\0" + URL_LABEL + baked.encode() + b"\0"


def universal(*builds: bytes) -> bytes:
    """A universal Mach-O file: a header that points to one build per architecture."""
    offset = 8 + 20 * len(builds)
    header = b"\xca\xfe\xba\xbe" + struct.pack(">I", len(builds))
    for build in builds:
        header += struct.pack(">5I", 0, 0, offset, len(build), 0)
        offset += len(build)
    return header + b"".join(builds)


GOOD = core(URL)
BAD = core("YOUR_STAGING_BASE_URL")
BEFORE_THE_LABEL = b"\x7fELF\0" + CORE_TEXT + b"\0" + URL.encode() + b"\0"


def zipped(**files: bytes) -> bytes:
    buffer = io.BytesIO()
    with zipfile.ZipFile(buffer, "w", zipfile.ZIP_DEFLATED) as archive:
        for name, data in files.items():
            archive.writestr(name.replace("__", "."), data)
    return buffer.getvalue()


def tarred(name: str, data: bytes) -> bytes:
    buffer = io.BytesIO()
    with tarfile.open(fileobj=buffer, mode="w:gz") as archive:
        info = tarfile.TarInfo(name)
        info.size = len(data)
        archive.addfile(info, io.BytesIO(data))
    return buffer.getvalue()


class CheckStagingUrlTest(unittest.TestCase):
    def check(self, name: str, data: bytes, url: str = URL) -> int:
        self.output = io.StringIO()
        with (
            tempfile.TemporaryDirectory() as folder,
            mock.patch.dict(os.environ, {"STAGING_BASE_URL": url}),
            contextlib.redirect_stdout(self.output),
            contextlib.redirect_stderr(self.output),
        ):
            path = Path(folder) / name
            path.write_bytes(data)
            return main([str(path)])

    def test_accepts_a_core_with_a_url(self) -> None:
        self.assertEqual(self.check("RACommons-ios.zip", zipped(libRACommons__a=GOOD)), 0)

    def test_accepts_the_url_it_is_given(self) -> None:
        for other in (
            "https://other.example.dev/base",
            "https://a.b-2.example.dev:8443",
            f"https://{LONG_PART}.org",
            f"{URL}/".ljust(MAX_URL, "a"),
        ):
            with self.subTest(url=other):
                self.assertEqual(self.check("librac_commons.so", core(other), url=other), 0)

    def test_refuses_the_placeholder_in_every_archive_type(self) -> None:
        self.assertEqual(self.check("RACommons-ios.zip", zipped(libRACommons__a=BAD)), 1)
        self.assertEqual(self.check("kit.tar.gz", tarred("lib/librac_commons.a", BAD)), 1)
        self.assertEqual(self.check("librac_commons.so", BAD), 1)

    def test_refuses_an_empty_a_malformed_and_another_url(self) -> None:
        for baked in ("", "backend.example.dev", "https://", "https://other.example.dev", f"{URL}.other.org", f"{URL}é"):
            with self.subTest(baked=baked):
                self.assertEqual(self.check("librac_commons.so", core(baked)), 1)

    def test_needs_a_usable_url_to_compare_with(self) -> None:
        for url in (
            "",
            "YOUR_STAGING_BASE_URL",
            "http://backend.example.dev",
            "https://",
            "https://a b.org",
            "https://127.0.0.1",
            "https://10.0.0.1:8443/base",
            "https://-backend.example.dev",
            "https://backend-.example.dev",
            "https://backend.example.dev-",
            f"https://a{LONG_PART}.example.dev",
            f"https://{'.'.join([LONG_PART] * 4)}",
            f"{URL}/".ljust(MAX_URL + 1, "a"),
            f"{URL}/".ljust(MAX_URL, "é"),
            "https://backend.example.dev:0",
            "https://backend.example.dev:65536",
            "https://backend.example.dev/base?key=1",
            "https://backend.example.dev/base#part",
            "https://placeholder.example.dev",
            "https://backend.test",
            "https://backend.invalid",
            "https://backend.EXAMPLE",
            "https://api.localhost:8443",
            "https://backend.example.dev/REPLACE_ME",
            "https://dev.runanywhere.local",
            "https://example.com",
            "https://backend.example.net",
            "https://backend.example.org",
        ):
            with self.subTest(url=url):
                self.assertEqual(self.check("librac_commons.so", core(url), url=url), 2)

    def test_never_prints_the_url(self) -> None:
        self.check("librac_commons.so", GOOD)
        self.assertIn("ok", self.output.getvalue())
        self.assertNotIn(URL, self.output.getvalue())

    def test_looks_into_an_archive_inside_an_archive(self) -> None:
        maven = zipped(sdk__aar=zipped(librac_commons__so=BAD))
        self.assertEqual(self.check("runanywhere-kotlin-maven.zip", maven), 1)

    def test_one_bad_slice_is_enough(self) -> None:
        self.assertEqual(self.check("RACommons-ios.zip", zipped(device__a=GOOD, simulator__a=BAD)), 1)

    def test_refuses_a_core_from_before_the_label(self) -> None:
        self.assertEqual(self.check("librac_commons.so", BEFORE_THE_LABEL), 1)
        mixed = zipped(new__a=GOOD, old__a=BEFORE_THE_LABEL)
        self.assertEqual(self.check("RACommons-ios.zip", mixed), 1)
        self.assertIn("old.a: does not contain", self.output.getvalue())

    def test_knows_the_core_by_texts_that_are_in_its_source(self) -> None:
        self.assertIn(CORE_TEXT, (CORE_SOURCES / "core/rac_core.cpp").read_bytes())
        templates = [path.read_bytes() for path in CORE_SOURCES.rglob("development_config.cpp.template")]
        self.assertTrue(any(URL_LABEL in template for template in templates))

    def test_knows_every_placeholder_of_the_runtime(self) -> None:
        source = (CORE_SOURCES / "infrastructure/network/rac_dev_config_usability.cpp").read_text()
        refused = re.findall(r'normalized\.find\("([^"]+)"\)', source)
        self.assertEqual(sorted(refused), sorted(PLACEHOLDERS))

    def test_knows_how_long_a_url_the_core_keeps(self) -> None:
        source = (CORE_SOURCES / "infrastructure/network/environment.cpp").read_text()
        self.assertIn(f"static char g_base_url[{MAX_URL + 1}]", source)

    def test_ignores_source_code_with_the_label(self) -> None:
        files = zipped(
            config__cpp=URL_LABEL + b"YOUR_STAGING_BASE_URL",
            rac_core__cpp=CORE_TEXT,
            libRACommons__a=GOOD,
        )
        self.assertEqual(self.check("RACommons-ios.zip", files), 0)

    def test_ignores_a_library_that_only_links_to_the_core(self) -> None:
        # Android ships both. The bridge names the endpoints but has no URL of its own.
        bridge = b"\x7fELF\0/api/v1/auth/sdk/authenticate\0YOUR_STAGING_BASE_URL\0"
        files = zipped(librac_commons__so=GOOD, librunanywhere_jni__so=bridge)
        self.assertEqual(self.check("RACommons-android-arm64-v8a.zip", files), 0)

    def test_checks_every_architecture_of_a_universal_binary(self) -> None:
        self.assertEqual(self.check("librac_commons.dylib", universal(GOOD, GOOD)), 0)
        for bad in (BAD, core("https://other.example.dev"), core("")):
            with self.subTest(bad=bad):
                self.assertEqual(self.check("librac_commons.dylib", universal(GOOD, bad)), 1)
                self.assertEqual(self.check("librac_commons.dylib", universal(bad, GOOD)), 1)

    def test_a_java_class_is_not_a_universal_binary(self) -> None:
        java_class = b"\xca\xfe\xba\xbe\0\0\0\x41 constants and code"
        self.assertEqual(architectures(java_class), [java_class])

    def test_a_placeholder_next_to_the_url_fails(self) -> None:
        self.assertEqual(self.check("librac_commons.a", GOOD + BAD), 1)

    def test_refuses_to_pass_when_there_is_no_core(self) -> None:
        self.assertEqual(self.check("RABackendONNX-ios.zip", zipped(libonnx__a=b"\0onnx")), 1)
        self.assertIn("RABackendONNX-ios.zip: no core in it", self.output.getvalue())


if __name__ == "__main__":
    unittest.main()
