#!/usr/bin/env python3
"""Check configured backend suites; discovery does not prove model execution."""

import argparse
from collections import Counter
import json
from pathlib import Path
import subprocess
import sys


INFERENCE_TESTS = {
    "llm_tests", "rag_e2e_tests", "vad_tests", "stt_tests", "tts_tests",
    "voice_agent_real_inference_tests",
}
BACKEND_TESTS = INFERENCE_TESTS | {"sherpa_model_inspector_tests"}
EXPORTED_SUITES = "backend-inference-suites.txt"


def check_inventory(build_dir: Path, required: set[str]) -> None:
    cache = {}
    for line in (build_dir / "CMakeCache.txt").read_text(encoding="utf-8").splitlines():
        if line and not line.startswith(("//", "#")) and "=" in line:
            key, value = line.split("=", 1)
            cache[key.split(":", 1)[0]] = value

    def enabled(key: str) -> bool:
        value = cache.get(key, "").upper()
        return (
            value not in {"", "0", "OFF", "NO", "FALSE", "N", "IGNORE", "NOTFOUND"}
            and not value.endswith("-NOTFOUND")
        )

    if "RAC_BUILD_TESTS" not in cache:
        raise ValueError(f"{build_dir} has no RunAnywhere test configuration")

    expected = set(required)
    if enabled("RAC_BUILD_TESTS"):
        exported_file = build_dir / EXPORTED_SUITES
        if not exported_file.is_file():
            raise ValueError(
                f"{build_dir} has no {EXPORTED_SUITES}; configure it with current CMake"
            )
        registered = [line.strip() for line in
                      exported_file.read_text(encoding="utf-8").splitlines() if line.strip()]
        duplicates = sorted(name for name, count in Counter(registered).items() if count > 1)
        if duplicates:
            raise ValueError(f"Duplicate exported backend suites: {duplicates}")
        unknown = sorted(set(registered) - BACKEND_TESTS)
        if unknown:
            raise ValueError(f"Unknown exported backend suites: {unknown}")
        expected.update(registered)

    result = subprocess.run(
        ["ctest", "--test-dir", str(build_dir), "--show-only=json-v1"],
        check=True, capture_output=True, text=True, timeout=120,
    )
    tests = json.loads(result.stdout)["tests"]
    if enabled("RAC_BUILD_TESTS") and not tests:
        raise ValueError(f"Tests are enabled but CTest discovered no tests in {build_dir}")

    counts = Counter(test["name"] for test in tests)
    duplicates = sorted(
        name for name, count in counts.items() if name in BACKEND_TESTS and count > 1
    )
    actual = set(counts) & BACKEND_TESTS
    if duplicates or actual != expected:
        raise ValueError(
            f"Backend inventory mismatch in {build_dir}: "
            f"missing={sorted(expected - actual)}, unexpected={sorted(actual - expected)}, "
            f"duplicate names={duplicates}"
        )
    for test in tests:
        if test["name"] in expected & INFERENCE_TESTS:
            labels = next(
                (p["value"] for p in test.get("properties", []) if p["name"] == "LABELS"), []
            )
            if "inference" not in labels:
                raise ValueError(f"{test['name']} is missing its inference label")
    summary = ", ".join(sorted(expected)) or "none enabled"
    print(f"Backend inventory verified in {build_dir}: {summary}")
    print("Discovery only: model-backed execution requires provisioned fixtures.")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", required=True, type=Path)
    parser.add_argument("--require", action="append", choices=sorted(BACKEND_TESTS), default=[])
    args = parser.parse_args()
    try:
        check_inventory(args.build_dir.resolve(), set(args.require))
    except (OSError, ValueError, KeyError, subprocess.SubprocessError) as error:
        print(f"ERROR: {error}", file=sys.stderr)
        if isinstance(error, subprocess.CalledProcessError) and error.stderr:
            print(error.stderr, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
