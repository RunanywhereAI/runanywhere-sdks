# Validation Scripts

This folder is the command hub for source and pre-runtime validation, organized
into three subfolders by concern:

- **`gates/`** — CI rule-gates wired into `.github/workflows/pr-build.yml` (TS /
  Flutter / Gradle centralization, the deprecated-surface regression guard, and
  the AGENTS.md ⇄ CLAUDE.md doc-sync guard).
- **`commons/`** — C++ commons checks: RAC_API export drift, PII-logging guard,
  the commons proto/core CMake test runner, and the export-list sync tool.
- **`e2e/`** — the seven-lane runtime-validation harness (invoked by the local
  e2e skills, not CI).

`_validation_lib.sh` (shared logging/step helpers) stays at this folder's root
and is sourced by the `e2e/` and `commons/` run-scripts via `../_validation_lib.sh`.
Use these entry points instead of ad hoc `build-cpp*` / `build-link*` /
`build-proto*` folders. See `docs/BUILD_ORGANIZATION.md` for the build-folder
inventory and cleanup policy.

| Script | Purpose | Default build output |
| --- | --- | --- |
| `gates/check_typescript_centralization.sh` | syncpack: TS/RN/Web `package.json` pins vs `dependencies/versions.json`. | N/A |
| `gates/check_release_version_coherence.sh` | Release/package manifests, public fallbacks, and workspace lockfiles vs `core/VERSION`; in PR CI, also enforces the exact base-version bump selected by the single `release:*` label. | N/A |
| `gates/check_swift_dist_repo_sync.sh` | Once `v<core/VERSION>` is tagged, `RunanywhereAI/runanywhere-swift` (the lightweight SPM distribution repo) must carry the matching bare-semver tag, or `from:` breaks for Swift consumers. Skips while the version is unreleased and when the network is unreachable. Set `RUNANYWHERE_SWIFT_DIST_REPO` to also cross-check a local checkout's `sdkVersion` + binary checksums offline. | N/A |
| `gates/check_wasm_provenance_contract.sh` | Component-specific ORT/Sherpa WASM recipe-schema wiring. | N/A |
| `gates/check_flutter_centralization.sh` | Flutter `pubspec.yaml` pins vs the central registry. | N/A |
| `gates/check_gradle_centralization.sh` | Fails on hardcoded Maven coords outside `gradle/libs.versions.toml`. | N/A |
| `gates/check_deprecated_surfaces.sh` | Regression guard against hand-written DTOs / string enums (allowlist beside it). | N/A |
| `gates/check_agents_claude_sync.sh` | Every first-party `AGENTS.md` must have a committed sibling `CLAUDE.md` symlink → `AGENTS.md` (edit either, the same file changes). `--fix` (re)creates the symlinks and is run by `scripts/setup/setup.sh` + the post-checkout/post-merge hooks; check mode is the pre-commit + CI gate. | N/A |
| `commons/check_rac_api_exports.sh` | RAC_API decls vs `core/exports/*.exports` (pairs with `sync_rac_api_exports.sh`). | N/A |
| `commons/check_no_pii_logging.sh` | Blocks signed-URL / per-user paths in commons INFO logs. | N/A |
| `commons/check_backend_test_inventory.py` | Checks CTest JSON discovery against configured backends (`--build-dir`); does not prove model-backed execution. | Existing configured build |
| `commons/run_backend_inference.py` | Verifies pinned public fixtures and requires real LLM/RAG/voice CTest execution with no skips. | Existing build plus an explicit fixture cache |
| `commons/run_commons_proto_checks.sh` | Configures, builds, and runs the commons proto/core CMake tests. | `build/validation/commons-proto/` |
| `e2e/run_global_source_checks.sh` | Repo source checks: short status, whitespace diff, and IDL drift. | `build/validation/` |
| `e2e/run_seven_lane_validation.sh` | Creates the seven-lane evidence folder, optional preflight, and v2 self-check. | `build/validation/` |
| `e2e/validate_seven_lane_evidence.py` | Validates seven-lane v2 evidence schema, headers, action phases, and lane-relative paths. | N/A |

Useful environment variables:

| Variable | Purpose |
| --- | --- |
| `VALIDATION_BUILD_ROOT` | Override the build root. Defaults to `build/validation`. |
| `VALIDATION_RUN_DIR` | Override the log/evidence output folder. |
| `VALIDATION_JOBS` | Override the CMake build parallelism. |
| `VALIDATION_FAIL_FAST=1` | Stop after the first failing command. |
| `VALIDATION_RUN_IDL_DRIFT=0` | Skip IDL drift in `run_global_source_checks.sh`. |
| `VALIDATION_IDL_DRIFT_BASELINE` | Select IDL drift baseline: `auto` (default), `current-worktree`, or `committed`. `auto` uses `committed` in CI and `current-worktree` locally. |

The global source check uses a validation wrapper for IDL drift. In local
test-workflow runs, the wrapper seeds a temporary isolated Git index from the
current worktree before running codegen, then fails only if codegen changes
files relative to that dirty baseline. CI stays strict by using the committed
Git index.

**GLOBAL-04 status**: The dirty-worktree IDL drift gate is satisfied by
`run_idl_drift_check.sh`. In `current-worktree` mode (the local default) it
creates an isolated `GIT_INDEX_FILE` in a temp directory, snapshots all tracked
and untracked files, runs `generate_all.sh`, then diffs the worktree against
that baseline. Temp files are cleaned up via `trap cleanup EXIT` even on
failure. The real Git index is never modified. Tested on a branch with 1194
staged files and confirmed correct behavior.

Examples:

```bash
scripts/validation/e2e/run_global_source_checks.sh
scripts/validation/commons/run_commons_proto_checks.sh
scripts/validation/e2e/run_seven_lane_validation.sh --with-preflight
scripts/validation/e2e/run_seven_lane_validation.sh --dry-run
scripts/validation/e2e/run_seven_lane_validation.sh --check-only test_workflows/logs/<run-dir>
```

## Required native inference

The macOS and Linux debug jobs provision real Sherpa runtimes before configuring
CMake. Their ordinary CTest pass excludes exactly the required suites
`llm_tests`, `rag_e2e_tests`, and `voice_agent_real_inference_tests`; a separate
required step runs those three serially with verified model fixtures. ASan
retains discovery/no-model coverage.

Required set = `llm_tests`, `rag_e2e_tests`, `voice_agent_real_inference_tests`.
`voice_agent_real_inference_tests` is the only required speech-bearing suite;
the standalone `vad_tests`, `stt_tests`, and `tts_tests` suites remain optional
in the ordinary CTest step, may SKIP without their audio model environment
variables, and their skips are not required-inference failures.

The fixture manifest is `core/tests/data/native-inference-fixtures.json`. A cold
cache downloads about 873 MiB: Qwen3 0.6B Q8, MiniLM and its vocabulary, Whisper
Tiny EN, and Piper LJSpeech, with model cards/notices. Weights are never committed.
Every download/cache hit is checked against its size and SHA-256. Each run
extracts a fresh temporary model tree from verified archives and checks required
sidecars; cached extracted models are never trusted. A corrupt cache fails;
remove the affected download explicitly before preparing it again.

```bash
python3 scripts/validation/commons/run_backend_inference.py prepare \
  --cache-dir build/validation/native-fixtures
python3 scripts/validation/commons/run_backend_inference.py run \
  --build-dir build/linux-debug --cache-dir build/validation/native-fixtures
```

Use a build with LlamaCPP, ONNX, protobuf, and real Sherpa enabled. The runner
requires all three required CTest entries exactly once, sets both fixture
environment families with `RAC_TEST_REQUIRE_MODELS=1`, and rejects failures,
skipped entries, and internal missing-fixture skip markers. It allows 1200
seconds per suite (with a 64-minute overall runner timeout, inside the 65-minute
workflow step cap) and writes `fixtures.json`, `ctest.log`, `ctest.xml`, and a
successful `result.json` under `<build>/backend-inference/` (`--output-dir`
overrides this). Debug CI uploads that evidence even on failure.

Discovery and an optional no-model CTest pass establish no model-backed coverage.
Required RAG execution fails on missing fixtures; optional invocation still runs
its model-free UTF-8 check before reporting a model skip. Existing integration
cases exercise generation defaults: the LLM case uses canonical defaults, and
the RAG baseline omits all token-budget, sampling and reasoning options so it
exercises the real defaults, including default reasoning on a thinking-capable
fixture. The RAG rerank and multi-query variants use bounded non-reasoning
generation. Dedup is ingest-only, and threshold/scoping inspect retrieved chunks
through `rac_rag_search_proto`, which exercises the same retrieval backend and
options without an unrelated LLM generation. Search responses must pass the C
return code, protobuf decode and embedded SDK-error checks before any chunk
assertion, so a failed search cannot satisfy an expected-zero check.
The manifest declares whether the pinned LLM supports thinking; the runner passes
that capability to RAG's model registry via `RAG_TEST_LLM_SUPPORTS_THINKING`.
Optional RAG invocations using a reasoning model can set the same flag to `1`.
No other model suites are activated by this runner.
