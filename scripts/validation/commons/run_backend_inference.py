#!/usr/bin/env python3
"""Provision pinned public fixtures and require real execution of existing suites."""

import argparse
from dataclasses import dataclass
from enum import Enum
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import time
import urllib.error
import urllib.request
import xml.etree.ElementTree as ET

from check_backend_test_inventory import check_inventory


REPO_ROOT = Path(__file__).resolve().parents[3]
MANIFEST = REPO_ROOT / "core/tests/data/native-inference-fixtures.json"
# Required set. voice_agent_real_inference_tests is the only required
# speech-bearing suite; standalone vad_tests, stt_tests, and tts_tests are
# optional and their skips are not required-inference failures.
SUITES = {"llm_tests", "rag_e2e_tests", "voice_agent_real_inference_tests"}
SUITE_TIMEOUT_SECONDS = 1200
# Three serial suites at the per-suite cap plus unpack/materialization margin;
# keep this below the workflow step timeout (65 minutes).
TOTAL_TIMEOUT_SECONDS = 3840
SKIP_MARKER = re.compile(r"SKIPPED\s*-|SKIP: models not found")


class Format(Enum):
    FILE = "file"
    TAR_BZ2 = "tar.bz2"


@dataclass(frozen=True)
class Artifact:
    name: str
    url: str
    size: int
    sha256: str
    format: Format
    required: list[str]
    environment: dict[str, str]


def safe_path(root: Path, name: str) -> Path:
    relative = PurePosixPath(name)
    if relative.is_absolute() or ".." in relative.parts or "\\" in name or ":" in name:
        raise ValueError(f"Unsafe fixture path: {name}")
    path = root.joinpath(*relative.parts)
    if not path.resolve().is_relative_to(root.resolve()):
        raise ValueError(f"Fixture path escapes cache: {name}")
    return path


def digest(path: Path) -> str:
    result = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            result.update(chunk)
    return result.hexdigest()


def verify(path: Path, artifact: Artifact) -> None:
    if not path.is_file() or path.stat().st_size != artifact.size:
        raise ValueError(f"Missing or incomplete fixture: {path}")
    if digest(path) != artifact.sha256:
        raise ValueError(f"Fixture SHA-256 mismatch: {path}")


def prepare(cache: Path, artifacts: list[Artifact]) -> None:
    cache.mkdir(parents=True, exist_ok=True)
    for artifact in artifacts:
        destination = safe_path(cache, artifact.name)
        if not destination.exists():
            print(f"Downloading {artifact.name} ({artifact.size} bytes)", flush=True)
            partial = destination.with_name(destination.name + ".part")
            try:
                for attempt in range(3):
                    try:
                        with urllib.request.urlopen(artifact.url, timeout=60) as response:
                            with partial.open("wb") as output:
                                shutil.copyfileobj(response, output, 1024 * 1024)
                        break
                    except (OSError, urllib.error.URLError):
                        if attempt == 2:
                            raise
                        time.sleep(2)
                verify(partial, artifact)
                partial.replace(destination)
            finally:
                partial.unlink(missing_ok=True)
        verify(destination, artifact)
        print(f"Verified {artifact.name}: {artifact.sha256}", flush=True)


def unpack(cache: Path, staging: Path, artifacts: list[Artifact]) -> dict[str, str]:
    environment = {}
    for artifact in artifacts:
        print(f"Materializing verified fixture: {artifact.name}", flush=True)
        archive = safe_path(cache, artifact.name)
        verify(archive, artifact)
        if artifact.format == Format.FILE:
            shutil.copyfile(archive, safe_path(staging, artifact.name))
        else:
            # Extract anew from verified bytes on every run. Cached extracted
            # models are never trusted, and links/special files are not needed.
            with tarfile.open(archive, "r:bz2") as bundle:
                for member in bundle:
                    target = safe_path(staging, member.name)
                    if member.isdir():
                        target.mkdir(parents=True, exist_ok=True)
                    elif member.isfile():
                        target.parent.mkdir(parents=True, exist_ok=True)
                        with bundle.extractfile(member) as source, target.open("wb") as output:
                            shutil.copyfileobj(source, output)
                    else:
                        raise ValueError(f"Unsupported fixture archive member: {member.name}")
        for name in artifact.required:
            path = safe_path(staging, name)
            if not path.is_file() or path.stat().st_size == 0:
                raise ValueError(f"Required fixture file is missing or empty: {path}")
            with path.open("rb") as stream:
                stream.read(1)
        for key, name in artifact.environment.items():
            if key in environment:
                raise ValueError(f"Duplicate fixture environment variable: {key}")
            path = safe_path(staging, name)
            if not path.exists():
                raise ValueError(f"Fixture environment path is missing: {path}")
            # Forward slashes also work on Windows and survive JSON config paths.
            environment[key] = path.as_posix()
    return environment


def run(build: Path, cache: Path, output: Path, artifacts: list[Artifact],
        supports_thinking: bool) -> None:
    output.mkdir(parents=True, exist_ok=True)
    for name in ("result.json", "ctest.xml", "ctest.log"):
        (output / name).unlink(missing_ok=True)
    shutil.copyfile(MANIFEST, output / "fixtures.json")
    check_inventory(build, SUITES)
    cache.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="models-", dir=cache) as temporary:
        paths = unpack(cache, Path(temporary), artifacts)
        environment = {
            key: value for key, value in os.environ.items()
            if not key.startswith(("RAC_TEST_", "RAG_TEST_"))
        }
        environment.update(paths)
        environment["RAC_TEST_REQUIRE_MODELS"] = "1"
        environment["RAG_TEST_LLM_SUPPORTS_THINKING"] = "1" if supports_thinking else "0"
        environment["RAG_TEST_SAMPLE_DOC"] = (
            REPO_ROOT / "core/tests/data/rag_sample.md"
        ).as_posix()
        command = [
            "ctest", "--test-dir", str(build), "--parallel", "1", "--no-tests=error",
            "--timeout", str(SUITE_TIMEOUT_SECONDS), "--verbose", "--output-on-failure",
            "--output-junit", str(output / "ctest.xml"),
            "-R", "^(" + "|".join(sorted(SUITES)) + ")$",
        ]
        print(
            "Running required suites serially (llm_tests, rag_e2e_tests, "
            "voice_agent_real_inference_tests); standalone VAD/STT/TTS suites are optional",
            flush=True,
        )
        with (output / "ctest.log").open("w", encoding="utf-8") as log:
            result = subprocess.run(
                command, env=environment, stdout=log, stderr=subprocess.STDOUT,
                timeout=TOTAL_TIMEOUT_SECONDS,
            )
        transcript = (output / "ctest.log").read_text(encoding="utf-8", errors="replace")
        print(transcript, end="", flush=True)
        if result.returncode:
            raise ValueError(f"Required inference failed (CTest exit {result.returncode})")
        cases = list(ET.parse(output / "ctest.xml").getroot().iter("testcase"))
        if sorted(case.get("name") for case in cases) != sorted(SUITES):
            raise ValueError(
                "CTest did not execute exactly llm_tests, rag_e2e_tests, "
                "voice_agent_real_inference_tests"
            )
        if SKIP_MARKER.search(transcript) or any(
            case.find("skipped") is not None or case.find("failure") is not None
            or case.get("status") != "run" for case in cases
        ):
            raise ValueError("Required inference reported a skip or failure")
        (output / "result.json").write_text(
            json.dumps({"suites": sorted(SUITES), "manifest_sha256": digest(MANIFEST),
                        "skips": 0, "failures": 0}, indent=2) + "\n", encoding="utf-8",
        )
        print(
            "Verified: llm_tests, rag_e2e_tests, and voice_agent_real_inference_tests "
            "executed with real fixtures and no skips"
        )


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=("prepare", "run"))
    parser.add_argument("--cache-dir", required=True, type=Path)
    parser.add_argument("--build-dir", type=Path)
    parser.add_argument("--output-dir", type=Path)
    args = parser.parse_args()
    if args.command == "run" and not args.build_dir:
        parser.error("run requires --build-dir")
    try:
        data = json.loads(MANIFEST.read_text(encoding="utf-8"))
        artifacts = [Artifact(**{**item, "format": Format(item["format"])})
                     for item in data["artifacts"]]
        cache = args.cache_dir.resolve()
        if args.command == "prepare":
            prepare(cache, artifacts)
        else:
            build = args.build_dir.resolve()
            output = (args.output_dir or build / "backend-inference").resolve()
            supports_thinking = data["llm_supports_thinking"]
            if not isinstance(supports_thinking, bool):
                raise ValueError("llm_supports_thinking must be a boolean")
            run(build, cache, output, artifacts, supports_thinking)
    except (OSError, ValueError, KeyError, subprocess.SubprocessError, tarfile.TarError,
            ET.ParseError) as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
