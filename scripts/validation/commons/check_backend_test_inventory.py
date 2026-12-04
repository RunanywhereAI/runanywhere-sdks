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
        llm = enabled("RAC_BACKEND_LLAMACPP")
        onnx = enabled("RAC_BACKEND_ONNX")
        protobuf = enabled("RAC_PROTOBUF_RUNTIME_ENABLED")
        speech = (
            onnx and enabled("RAC_BACKEND_SHERPA") and enabled("RAC_SHERPA_ONNX_AVAILABLE")
        )
        if llm:
            expected.add("llm_tests")
        if enabled("RAC_BACKEND_SHERPA"):
            expected.add("sherpa_model_inspector_tests")
        if llm and onnx and protobuf and enabled("RAC_BACKEND_RAG"):
            expected.add("rag_e2e_tests")
        if speech:
            expected.update({"vad_tests", "stt_tests", "tts_tests"})
            if llm and protobuf:
                expected.add("voice_agent_real_inference_tests")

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
