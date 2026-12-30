#!/usr/bin/env python3
"""Tests for check_staging_url.py. Run: python3 scripts/validation/gates/test_check_staging_url.py"""
from __future__ import annotations

import io
import tarfile
import tempfile
import unittest
import zipfile
from pathlib import Path

from check_staging_url import CORE_MARKER, main

GOOD = b"\x7fELF\0" + CORE_MARKER + b"\0https://backend.example.test\0"
BAD = b"\x7fELF\0" + CORE_MARKER + b"\0YOUR_STAGING_BASE_URL\0"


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
    def check(self, name: str, data: bytes) -> int:
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / name
            path.write_bytes(data)
            return main([str(path)])

    def test_accepts_a_core_with_a_url(self) -> None:
        self.assertEqual(self.check("RACommons-ios.zip", zipped(libRACommons__a=GOOD)), 0)

    def test_refuses_the_placeholder_in_every_archive_type(self) -> None:
        self.assertEqual(self.check("RACommons-ios.zip", zipped(libRACommons__a=BAD)), 1)
        self.assertEqual(self.check("kit.tar.gz", tarred("lib/librac_commons.a", BAD)), 1)
        self.assertEqual(self.check("librac_commons.so", BAD), 1)

    def test_looks_into_an_archive_inside_an_archive(self) -> None:
        maven = zipped(sdk__aar=zipped(librac_commons__so=BAD))
        self.assertEqual(self.check("runanywhere-kotlin-maven.zip", maven), 1)

    def test_one_bad_slice_is_enough(self) -> None:
        self.assertEqual(self.check("RACommons-ios.zip", zipped(device__a=GOOD, simulator__a=BAD)), 1)

    def test_ignores_text_that_names_the_placeholder(self) -> None:
        files = zipped(README__md=b"YOUR_STAGING_BASE_URL", libRACommons__a=GOOD)
        self.assertEqual(self.check("RACommons-ios.zip", files), 0)

    def test_refuses_to_pass_when_there_is_no_core(self) -> None:
        self.assertEqual(self.check("RABackendONNX-ios.zip", zipped(libonnx__a=b"\0onnx")), 1)


if __name__ == "__main__":
    unittest.main()
