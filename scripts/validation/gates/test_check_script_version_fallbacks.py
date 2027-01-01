"""Tests for check_script_version_fallbacks.py.

#730 removed a stale `1.12.18` fallback from download-sherpa-onnx.sh; the gate
exists to reject the next one. Each case runs the gate against a copy of the
scanned tree with only the script under test mutated, so a failure is caused by
the mutation and every other script stays at its committed content.
"""

import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile


REPO_ROOT = Path(__file__).resolve().parents[3]
GATE = "scripts/validation/gates/check_script_version_fallbacks.py"


def _version(key):
    for raw in (REPO_ROOT / "core/VERSIONS").read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        name, value = line.split("=", 1)
        if name.strip() == key:
            return value.strip()
    raise AssertionError(f"{key} missing from core/VERSIONS")


def _mirror(tmp_path, writable, case="case"):
    sandbox = tmp_path / case
    sandbox.mkdir()
    (sandbox / "core").mkdir()
    shutil.copytree(REPO_ROOT / "core/scripts", sandbox / "core/scripts")
    shutil.copy2(REPO_ROOT / "core/VERSIONS", sandbox / "core/VERSIONS")
    shutil.copytree(REPO_ROOT / "scripts", sandbox / "scripts")
    for relative in writable:
        assert (sandbox / relative).exists(), relative
    return sandbox


def _run(sandbox, timeout=30):
    return subprocess.run(
        [sys.executable, os.fspath(sandbox / GATE)],
        capture_output=True,
        text=True,
        timeout=timeout,
    )


def _append(sandbox, relative, text):
    path = sandbox / relative
    content = path.read_text(encoding="utf-8")
    if not content.endswith("\n"):
        content += "\n"
    first_line = content.count("\n") + 1
    path.write_text(content + text, encoding="utf-8")
    return first_line


def test_unmodified_tree_passes(tmp_path):
    sandbox = _mirror(tmp_path, writable=set())
    result = _run(sandbox)
    assert result.returncode == 0, result.stdout + result.stderr
    assert "[OK] script version fallbacks match core/VERSIONS" in result.stdout


def test_stale_fallback_in_setup_sh_is_rejected(tmp_path):
    relative = "scripts/setup/setup.sh"
    sandbox = _mirror(tmp_path, writable={relative})
    path = sandbox / relative
    text = path.read_text(encoding="utf-8")
    ndk = _version("NDK_VERSION")
    stale, count = re.subn(
        r"\$\{NDK_VERSION:-[^}]*\}", "${NDK_VERSION:-1.12.18}", text, count=1
    )
    assert count == 1
    path.write_text(stale, encoding="utf-8")
    line = next(
        i
        for i, content in enumerate(stale.splitlines(), 1)
        if "${NDK_VERSION:-1.12.18}" in content
    )
    result = _run(sandbox)
    assert result.returncode == 1
    assert f"{relative}:{line}:" in result.stderr
    assert f"NDK_VERSION falls back to '1.12.18' but core/VERSIONS pins '{ndk}'" in (
        result.stderr
    )


def test_stale_fallback_under_core_scripts_is_rejected(tmp_path):
    relative = "core/scripts/linux/download-sherpa-onnx.sh"
    sandbox = _mirror(tmp_path, writable={relative})
    line = _append(
        sandbox,
        relative,
        'SHERPA_ONNX_VERSION_IOS="${SHERPA_ONNX_VERSION_IOS:-1.12.18}"\n',
    )
    result = _run(sandbox)
    assert result.returncode == 1
    assert f"{relative}:{line}:" in result.stderr
    assert "SHERPA_ONNX_VERSION_IOS falls back to '1.12.18'" in result.stderr


def test_fallback_is_compared_to_the_referenced_key(tmp_path):
    relative = "scripts/setup/setup-toolchain.sh"
    sandbox = _mirror(tmp_path, writable={relative})
    path = sandbox / relative
    text = path.read_text(encoding="utf-8")
    swift = _version("SWIFT_PROTOBUF_VERSION")
    stale_version = "1.43.0" if swift != "1.43.0" else "1.43.1"
    stale, count = re.subn(
        r"\$\{SWIFT_PROTOBUF_VERSION:-[^}]*\}",
        f"${{SWIFT_PROTOBUF_VERSION:-{stale_version}}}",
        text,
        count=1,
    )
    assert count == 1
    path.write_text(stale, encoding="utf-8")
    result = _run(sandbox)
    assert result.returncode == 1
    assert (
        f"SWIFT_PROTOBUF_VERSION falls back to '{stale_version}' "
        f"but core/VERSIONS pins '{swift}'"
    ) in result.stderr


def test_undefined_key_is_rejected(tmp_path):
    relative = "scripts/setup/setup.sh"
    sandbox = _mirror(tmp_path, writable={relative})
    line = _append(sandbox, relative, 'FOO_VERSION="${FOO_VERSION:-1.2.3}"\n')
    result = _run(sandbox)
    assert result.returncode == 1
    assert f"{relative}:{line}:" in result.stderr
    assert "FOO_VERSION is not defined in core/VERSIONS" in result.stderr


def test_all_fallback_operators_are_checked(tmp_path):
    relative = "scripts/setup/setup.sh"
    for index, operator in enumerate((":-", ":=", "-", "=")):
        sandbox = _mirror(tmp_path, writable={relative}, case=f"operator-{index}")
        line = _append(sandbox, relative, f'FOO_VERSION="${{FOO_VERSION{operator}1.2.3}}"\n')
        result = _run(sandbox)
        assert result.returncode == 1, result.stdout + result.stderr
        assert f"{relative}:{line}:" in result.stderr
        assert "FOO_VERSION is not defined in core/VERSIONS" in result.stderr


def test_nested_fallback_is_checked(tmp_path):
    relative = "scripts/setup/setup.sh"
    sandbox = _mirror(tmp_path, writable={relative})
    line = _append(
        sandbox,
        relative,
        'NDK_VERSION="${OVERRIDE:-${NDK_VERSION:-1.12.18}}"\n',
    )
    result = _run(sandbox)
    assert result.returncode == 1
    assert f"{relative}:{line}:" in result.stderr
    assert "NDK_VERSION falls back to '1.12.18'" in result.stderr


def test_backslash_continuation_reports_first_physical_line(tmp_path):
    relative = "scripts/setup/setup.sh"
    sandbox = _mirror(tmp_path, writable={relative})
    line = _append(
        sandbox,
        relative,
        'NDK_VERSION="${NDK_VERSION:-1.12.\\\n18}"\n',
    )
    result = _run(sandbox)
    assert result.returncode == 1
    assert f"{relative}:{line}:" in result.stderr
    assert "NDK_VERSION falls back to '1.12.18'" in result.stderr


def test_trailing_comment_is_ignored(tmp_path):
    relative = "scripts/setup/setup.sh"
    sandbox = _mirror(tmp_path, writable={relative})
    _append(
        sandbox,
        relative,
        'echo ready # formerly NDK_VERSION="${NDK_VERSION:-1.12.18}"\n',
    )
    result = _run(sandbox)
    assert result.returncode == 0, result.stdout + result.stderr


def test_hash_inside_quotes_does_not_hide_fallback(tmp_path):
    relative = "scripts/setup/setup.sh"
    sandbox = _mirror(tmp_path, writable={relative})
    line = _append(sandbox, relative, 'echo "note # ${NDK_VERSION:-1.12.18}"\n')
    result = _run(sandbox)
    assert result.returncode == 1
    assert f"{relative}:{line}:" in result.stderr


def test_double_quoted_fallback_keeps_quotes_and_spaces(tmp_path):
    relative = "scripts/setup/setup.sh"
    ndk = _version("NDK_VERSION")
    for case, fallback in (
        ("single-quotes", f"'{ndk}'"),
        ("leading-space", f" {ndk}"),
    ):
        sandbox = _mirror(tmp_path, writable={relative}, case=case)
        line = _append(
            sandbox,
            relative,
            f'NDK_VERSION="${{NDK_VERSION:-{fallback}}}"\n',
        )
        result = _run(sandbox)
        assert result.returncode == 1, result.stdout + result.stderr
        assert f"{relative}:{line}:" in result.stderr
        assert (
            f"NDK_VERSION falls back to {fallback!r} but core/VERSIONS pins {ndk!r}"
            in result.stderr
        )


def test_bare_single_quoted_fallback_matches_pin(tmp_path):
    relative = "scripts/setup/setup.sh"
    ndk = _version("NDK_VERSION")
    sandbox = _mirror(tmp_path, writable={relative})
    _append(sandbox, relative, f"NDK_VERSION=${{NDK_VERSION:-'{ndk}'}}\n")
    result = _run(sandbox)
    assert result.returncode == 0, result.stdout + result.stderr


def test_opt_out_with_reason_passes(tmp_path):
    relative = "scripts/setup/setup.sh"
    sandbox = _mirror(tmp_path, writable={relative})
    _append(
        sandbox,
        relative,
        "# not-a-default: runtime-detected tool version, not a dependency pin\n"
        'FOO_VERSION="${FOO_VERSION:-1.2.3}"\n',
    )
    result = _run(sandbox)
    assert result.returncode == 0, result.stdout + result.stderr


def test_opt_out_trailing_comment_passes(tmp_path):
    relative = "scripts/setup/setup.sh"
    sandbox = _mirror(tmp_path, writable={relative})
    _append(
        sandbox,
        relative,
        'FOO_VERSION="${FOO_VERSION:-1.2.3}" # not-a-default: runtime-detected\n',
    )
    result = _run(sandbox)
    assert result.returncode == 0, result.stdout + result.stderr


def test_opt_out_without_reason_is_rejected(tmp_path):
    relative = "scripts/setup/setup.sh"
    sandbox = _mirror(tmp_path, writable={relative})
    line = _append(
        sandbox,
        relative,
        "# not-a-default:\n"
        'FOO_VERSION="${FOO_VERSION:-1.2.3}"\n',
    )
    result = _run(sandbox)
    assert result.returncode == 1
    assert f"{relative}:{line + 1}:" in result.stderr


def test_opt_out_does_not_cross_an_executable_line(tmp_path):
    relative = "scripts/setup/setup.sh"
    sandbox = _mirror(tmp_path, writable={relative})
    line = _append(
        sandbox,
        relative,
        "# not-a-default: runtime-detected Dart version\n"
        "DART_VERSION=$(dart --version)\n"
        'NDK_VERSION="${NDK_VERSION:-1.12.18}"\n',
    )
    result = _run(sandbox)
    assert result.returncode == 1
    assert f"{relative}:{line + 2}:" in result.stderr


def test_opt_out_marker_in_code_does_not_suppress(tmp_path):
    relative = "scripts/setup/setup.sh"
    sandbox = _mirror(tmp_path, writable={relative})
    line = _append(
        sandbox,
        relative,
        'echo "not-a-default: example"\n'
        'FOO_VERSION="${FOO_VERSION:-1.2.3}"\n',
    )
    result = _run(sandbox)
    assert result.returncode == 1
    assert f"{relative}:{line + 1}:" in result.stderr


def test_opt_out_marker_does_not_carry_across_comment_lines(tmp_path):
    relative = "scripts/setup/setup.sh"
    sandbox = _mirror(tmp_path, writable={relative})
    line = _append(
        sandbox,
        relative,
        "# not-a-default: runtime-detected\n"
        "# explanation continues here\n"
        'FOO_VERSION="${FOO_VERSION:-1.2.3}"\n',
    )
    result = _run(sandbox)
    assert result.returncode == 1
    assert f"{relative}:{line + 2}:" in result.stderr


def test_quoted_heredoc_body_is_ignored(tmp_path):
    relative = "scripts/setup/setup.sh"
    sandbox = _mirror(tmp_path, writable={relative})
    _append(
        sandbox,
        relative,
        "cat <<'EOF'\n"
        'NDK_VERSION="${NDK_VERSION:-1.12.18}"\n'
        "EOF\n",
    )
    result = _run(sandbox)
    assert result.returncode == 0, result.stdout + result.stderr


def test_unquoted_heredoc_body_keeps_expansion_checks(tmp_path):
    relative = "scripts/setup/setup.sh"
    sandbox = _mirror(tmp_path, writable={relative})
    line = _append(
        sandbox,
        relative,
        "cat <<EOF\n"
        "${NDK_VERSION:-1.12.18}\n"
        "EOF\n",
    )
    result = _run(sandbox)
    assert result.returncode == 1
    assert f"{relative}:{line + 1}:" in result.stderr


def test_heredoc_apostrophe_does_not_poison_quote_state(tmp_path):
    relative = "scripts/setup/setup.sh"
    sandbox = _mirror(tmp_path, writable={relative})
    line = _append(
        sandbox,
        relative,
        "cat <<EOF\n"
        "it's text\n"
        "EOF\n"
        'NDK_VERSION="${NDK_VERSION:-1.12.18}"\n',
    )
    result = _run(sandbox)
    assert result.returncode == 1
    assert f"{relative}:{line + 3}:" in result.stderr


def test_ansi_c_quoting_keeps_following_fallbacks_visible(tmp_path):
    relative = "scripts/setup/setup.sh"
    sandbox = _mirror(tmp_path, writable={relative})
    line = _append(
        sandbox,
        relative,
        "printf '%s\\n' $'can\\'t'\n"
        'NDK_VERSION="${NDK_VERSION:-1.12.18}"\n',
    )
    result = _run(sandbox)
    assert result.returncode == 1
    assert f"{relative}:{line + 1}:" in result.stderr


def test_command_substitution_uses_its_own_quote_context(tmp_path):
    relative = "scripts/setup/setup.sh"
    sandbox = _mirror(tmp_path, writable={relative})
    line = _append(
        sandbox,
        relative,
        "X=\"$(printf \"%s\" \"it's ${NDK_VERSION:-1.12.18}\")\"\n",
    )
    result = _run(sandbox)
    assert result.returncode == 1
    assert f"{relative}:{line}:" in result.stderr


def test_comment_inside_command_substitution_is_ignored(tmp_path):
    relative = "scripts/setup/setup.sh"
    sandbox = _mirror(tmp_path, writable={relative})
    _append(
        sandbox,
        relative,
        'X="$(printf "%s" # NDK_VERSION="${NDK_VERSION:-1.12.18}"\n'
        ')"\n',
    )
    result = _run(sandbox)
    assert result.returncode == 0, result.stdout + result.stderr


def test_escaped_space_before_hash_does_not_start_comment(tmp_path):
    relative = "scripts/setup/setup.sh"
    sandbox = _mirror(tmp_path, writable={relative})
    line = _append(
        sandbox,
        relative,
        "printf %s x\\ # ${NDK_VERSION:-1.12.18}\n",
    )
    result = _run(sandbox)
    assert result.returncode == 1
    assert f"{relative}:{line}:" in result.stderr


def test_unquoted_backslash_escapes_are_normalized(tmp_path):
    relative = "scripts/setup/setup.sh"
    ndk = _version("NDK_VERSION")
    escaped_pin = ndk.replace(".", "\\.")
    sandbox = _mirror(tmp_path, writable={relative}, case="escaped-pin")
    _append(
        sandbox,
        relative,
        f"NDK_VERSION=${{NDK_VERSION:-{escaped_pin}}}\n",
    )
    result = _run(sandbox)
    assert result.returncode == 0, result.stdout + result.stderr

    sandbox = _mirror(tmp_path, writable={relative}, case="escaped-stale")
    _append(sandbox, relative, "FOO_VERSION=${FOO_VERSION:-1\\.2\\.3}\n")
    result = _run(sandbox)
    assert result.returncode == 1
    assert "FOO_VERSION is not defined in core/VERSIONS (fallback '1.2.3')" in (
        result.stderr
    )


def test_unquoted_assignment_preserves_leading_space(tmp_path):
    relative = "scripts/setup/setup.sh"
    ndk = _version("NDK_VERSION")
    sandbox = _mirror(tmp_path, writable={relative}, case="assignment")
    line = _append(
        sandbox,
        relative,
        f"NDK_VERSION=${{NDK_VERSION:- {ndk}}}\n",
    )
    result = _run(sandbox)
    assert result.returncode == 1
    assert f"{relative}:{line}:" in result.stderr
    assert (
        f"NDK_VERSION falls back to ' {ndk}' but core/VERSIONS pins '{ndk}'"
        in result.stderr
    )

    sandbox = _mirror(tmp_path, writable={relative}, case="argument")
    _append(sandbox, relative, f"printf %s ${{NDK_VERSION:- {ndk}}}\n")
    result = _run(sandbox)
    assert result.returncode == 0, result.stdout + result.stderr


def test_arithmetic_shifts_are_not_heredocs(tmp_path):
    relative = "scripts/setup/setup.sh"
    for case, prefix in (
        ("command", '(( n = 1 << "2" ))\n'),
        ("expansion", "X=$((1 << 2))\n"),
    ):
        sandbox = _mirror(tmp_path, writable={relative}, case=f"arith-{case}")
        line = _append(
            sandbox,
            relative,
            prefix + 'NDK_VERSION="${NDK_VERSION:-1.12.18}"\n',
        )
        result = _run(sandbox)
        assert result.returncode == 1, result.stdout + result.stderr
        assert f"{relative}:{line + 1}:" in result.stderr


def test_case_pattern_in_command_substitution_keeps_quote_context(tmp_path):
    relative = "scripts/setup/setup.sh"
    sandbox = _mirror(tmp_path, writable={relative})
    line = _append(
        sandbox,
        relative,
        "X=\"$(case a in a) echo \"it's ${NDK_VERSION:-1.12.18}\";; esac)\"\n",
    )
    result = _run(sandbox)
    assert result.returncode == 1
    assert f"{relative}:{line}:" in result.stderr


def test_ansi_c_fallback_value_is_decoded(tmp_path):
    relative = "scripts/setup/setup.sh"
    sandbox = _mirror(tmp_path, writable={relative}, case="stale")
    line = _append(sandbox, relative, "FOO_VERSION=${FOO_VERSION:-$'1.2.3'}\n")
    result = _run(sandbox)
    assert result.returncode == 1
    assert f"{relative}:{line}:" in result.stderr
    assert "FOO_VERSION is not defined in core/VERSIONS (fallback '1.2.3')" in (
        result.stderr
    )

    ndk = _version("NDK_VERSION")
    sandbox = _mirror(tmp_path, writable={relative}, case="matching")
    _append(sandbox, relative, f"NDK_VERSION=${{NDK_VERSION:-$'{ndk}'}}\n")
    result = _run(sandbox)
    assert result.returncode == 0, result.stdout + result.stderr


def test_quoted_fallback_whitespace_is_preserved(tmp_path):
    relative = "scripts/setup/setup.sh"
    ndk = _version("NDK_VERSION")
    for case, text in (
        ("assignment", f'NDK_VERSION=${{NDK_VERSION:-" {ndk}"}}\n'),
        ("argument", f'printf %s ${{NDK_VERSION:-" {ndk}"}}\n'),
    ):
        sandbox = _mirror(tmp_path, writable={relative}, case=f"quoted-space-{case}")
        line = _append(sandbox, relative, text)
        result = _run(sandbox)
        assert result.returncode == 1, result.stdout + result.stderr
        assert f"{relative}:{line}:" in result.stderr
        assert (
            f"NDK_VERSION falls back to ' {ndk}' but core/VERSIONS pins '{ndk}'"
            in result.stderr
        )


def test_heredoc_backslash_newline_is_joined(tmp_path):
    relative = "scripts/setup/setup.sh"
    sandbox = _mirror(tmp_path, writable={relative})
    line = _append(
        sandbox,
        relative,
        "cat <<EOF\n"
        "${NDK_VERSION:-1.12.\\\n"
        "18}\n"
        "EOF\n",
    )
    result = _run(sandbox)
    assert result.returncode == 1
    assert f"{relative}:{line + 1}:" in result.stderr
    assert "NDK_VERSION falls back to '1.12.18'" in result.stderr


def test_double_quoted_backslash_before_non_special_is_not_version(tmp_path):
    relative = "scripts/setup/setup.sh"
    sandbox = _mirror(tmp_path, writable={relative})
    _append(sandbox, relative, 'NDK_VERSION="${NDK_VERSION:-1\\.2\\.3}"\n')
    result = _run(sandbox)
    assert result.returncode == 0, result.stdout + result.stderr


def test_declare_options_keep_assignment_context(tmp_path):
    relative = "scripts/setup/setup.sh"
    ndk = _version("NDK_VERSION")
    sandbox = _mirror(tmp_path, writable={relative})
    line = _append(
        sandbox,
        relative,
        f"declare -x NDK_VERSION=${{NDK_VERSION:- {ndk}}}\n",
    )
    result = _run(sandbox)
    assert result.returncode == 1
    assert f"{relative}:{line}:" in result.stderr
    assert (
        f"NDK_VERSION falls back to ' {ndk}' but core/VERSIONS pins '{ndk}'"
        in result.stderr
    )


def test_ansi_c_fallback_inside_double_quotes_is_decoded(tmp_path):
    relative = "scripts/setup/setup.sh"
    sandbox = _mirror(tmp_path, writable={relative})
    line = _append(
        sandbox,
        relative,
        "NDK_VERSION=\"${NDK_VERSION:-$'1.12.18'}\"\n",
    )
    result = _run(sandbox)
    assert result.returncode == 1
    assert f"{relative}:{line}:" in result.stderr
    assert "NDK_VERSION falls back to '1.12.18'" in result.stderr


def test_arithmetic_command_substitution_tracks_quotes(tmp_path):
    relative = "scripts/setup/setup.sh"
    sandbox = _mirror(tmp_path, writable={relative}, case="quoted-fallback")
    _append(
        sandbox,
        relative,
        "X=$(( $(printf 1; : '${NDK_VERSION:-1.12.18}') ))\n",
    )
    result = _run(sandbox)
    assert result.returncode == 0, result.stdout + result.stderr

    sandbox = _mirror(tmp_path, writable={relative}, case="active-fallback")
    line = _append(
        sandbox,
        relative,
        "X=\"$(( $(printf 1; : ')))'; : \"it's ${NDK_VERSION:-1.12.18}\") + 0 ))\"\n",
    )
    result = _run(sandbox)
    assert result.returncode == 1
    assert f"{relative}:{line}:" in result.stderr


def test_esac_argument_does_not_close_case(tmp_path):
    relative = "scripts/setup/setup.sh"
    sandbox = _mirror(tmp_path, writable={relative}, case="argument")
    line = _append(
        sandbox,
        relative,
        "X=\"$(case b in a) echo esac;; b) echo \"it's ${NDK_VERSION:-1.12.18}\";; esac)\"\n",
    )
    result = _run(sandbox)
    assert result.returncode == 1
    assert f"{relative}:{line}:" in result.stderr

    sandbox = _mirror(tmp_path, writable={relative}, case="empty-case")
    _append(
        sandbox,
        relative,
        'X="$(case x in esac)"\n'
        "printf '%s\\n' '${NDK_VERSION:-1.12.18}'\n",
    )
    result = _run(sandbox)
    assert result.returncode == 0, result.stdout + result.stderr


def test_reserved_word_before_assignment(tmp_path):
    relative = "scripts/setup/setup.sh"
    ndk = _version("NDK_VERSION")
    sandbox = _mirror(tmp_path, writable={relative}, case="then-assignment")
    line = _append(
        sandbox,
        relative,
        f"if true; then NDK_VERSION=${{NDK_VERSION:- {ndk}}}; fi\n",
    )
    result = _run(sandbox)
    assert result.returncode == 1
    assert f"{relative}:{line}:" in result.stderr
    assert (
        f"NDK_VERSION falls back to ' {ndk}' but core/VERSIONS pins '{ndk}'"
        in result.stderr
    )

    sandbox = _mirror(tmp_path, writable={relative}, case="then-argument")
    _append(
        sandbox,
        relative,
        f"printf then NDK_VERSION=${{NDK_VERSION:- {ndk}}}\n",
    )
    result = _run(sandbox)
    assert result.returncode == 0, result.stdout + result.stderr


def test_argument_assignment_prefix_is_not_assignment(tmp_path):
    relative = "scripts/setup/setup.sh"
    ndk = _version("NDK_VERSION")
    sandbox = _mirror(tmp_path, writable={relative})
    _append(
        sandbox,
        relative,
        f"printf x=1 NDK_VERSION=${{NDK_VERSION:- {ndk}}}\n",
    )
    result = _run(sandbox)
    assert result.returncode == 0, result.stdout + result.stderr


def test_locale_quoted_fallback_is_checked(tmp_path):
    relative = "scripts/setup/setup.sh"
    sandbox = _mirror(tmp_path, writable={relative})
    line = _append(
        sandbox,
        relative,
        'NDK_VERSION=${NDK_VERSION:-$"1.12.18"}\n',
    )
    result = _run(sandbox)
    assert result.returncode == 1
    assert f"{relative}:{line}:" in result.stderr
    assert "NDK_VERSION falls back to '1.12.18'" in result.stderr


def test_assignment_prefix_before_declaration_keeps_assignment_context(tmp_path):
    relative = "scripts/setup/setup.sh"
    ndk = _version("NDK_VERSION")
    sandbox = _mirror(tmp_path, writable={relative})
    line = _append(
        sandbox,
        relative,
        f"A=1 export NDK_VERSION=${{NDK_VERSION:- {ndk}}}\n",
    )
    result = _run(sandbox)
    assert result.returncode == 1
    assert f"{relative}:{line}:" in result.stderr
    assert (
        f"NDK_VERSION falls back to ' {ndk}' but core/VERSIONS pins '{ndk}'"
        in result.stderr
    )


def test_opt_out_applies_only_to_documented_statement(tmp_path):
    relative = "scripts/setup/setup.sh"
    sandbox = _mirror(tmp_path, writable={relative})
    line = _append(
        sandbox,
        relative,
        "# not-a-default: runtime-detected Dart version\n"
        'DART_VERSION="${DART_VERSION:-0.0.0}"; '
        'NDK_VERSION="${NDK_VERSION:-1.12.18}"\n',
    )
    result = _run(sandbox)
    assert result.returncode == 1
    assert f"{relative}:{line + 1}:" in result.stderr
    assert "NDK_VERSION falls back to '1.12.18'" in result.stderr


def test_parameter_assignment_checks_stored_value(tmp_path):
    relative = "scripts/setup/setup.sh"
    ndk = _version("NDK_VERSION")
    for operator, case in ((":=", "colon"), ("=", "plain")):
        sandbox = _mirror(tmp_path, writable={relative}, case=case)
        line = _append(
            sandbox,
            relative,
            f"printf '%s\\n' ${{NDK_VERSION{operator} {ndk}}}\n",
        )
        result = _run(sandbox)
        assert result.returncode == 1, result.stdout + result.stderr
        assert f"{relative}:{line}:" in result.stderr
        assert (
            f"NDK_VERSION falls back to ' {ndk}' but core/VERSIONS pins '{ndk}'"
            in result.stderr
        )


def test_opt_out_covers_nested_command_substitution_statements(tmp_path):
    relative = "scripts/setup/setup.sh"
    sandbox = _mirror(tmp_path, writable={relative})
    _append(
        sandbox,
        relative,
        "# not-a-default: runtime-detected value\n"
        'X=$(printf a | cat; echo "${NDK_VERSION:-1.12.18}")\n',
    )
    result = _run(sandbox)
    assert result.returncode == 0, result.stdout + result.stderr


def test_standalone_background_operator_splits_statements(tmp_path):
    relative = "scripts/setup/setup.sh"
    sandbox = _mirror(tmp_path, writable={relative})
    line = _append(
        sandbox,
        relative,
        'NDK_VERSION="${NDK_VERSION:-1.12.18}" & echo ok # not-a-default: runtime-detected\n',
    )
    result = _run(sandbox)
    assert result.returncode == 1
    assert f"{relative}:{line}:" in result.stderr
    assert "NDK_VERSION falls back to '1.12.18'" in result.stderr


def test_redirection_ampersand_is_not_a_statement_boundary(tmp_path):
    relative = "scripts/setup/setup.sh"
    for suffix, case in (("&> /dev/null", "and-redirect"), (">&2", "redirect-and")):
        sandbox = _mirror(tmp_path, writable={relative}, case=case)
        _append(
            sandbox,
            relative,
            f'NDK_VERSION="${{NDK_VERSION:-1.12.18}}" {suffix} '
            "# not-a-default: runtime-detected\n",
        )
        result = _run(sandbox)
        assert result.returncode == 0, result.stdout + result.stderr


def test_symlinks_outside_repo_are_ignored(tmp_path):
    sandbox = _mirror(tmp_path, writable=set())
    outside = tmp_path / "outside"
    outside.mkdir()
    (outside / "outside.sh").write_text(
        'FOO_VERSION="${FOO_VERSION:-1.2.3}"\n', encoding="utf-8"
    )
    try:
        (sandbox / "scripts" / "external").symlink_to(outside, target_is_directory=True)
        (sandbox / "scripts" / "external.sh").symlink_to(outside / "outside.sh")
    except (OSError, NotImplementedError):
        return
    result = _run(sandbox)
    assert result.returncode == 0, result.stdout + result.stderr


def test_symlinked_directory_cycle_does_not_hang(tmp_path):
    sandbox = _mirror(tmp_path, writable=set())
    try:
        (sandbox / "scripts" / "loop").symlink_to(
            sandbox / "scripts", target_is_directory=True
        )
    except (OSError, NotImplementedError):
        return
    result = _run(sandbox, timeout=15)
    assert result.returncode == 0, result.stdout + result.stderr



def test_heredoc_command_substitution_single_quotes_are_literal(tmp_path):
    relative = "scripts/setup/setup.sh"
    sandbox = _mirror(tmp_path, writable={relative})
    _append(
        sandbox,
        relative,
        "cat <<EOF\n"
        "$(printf %s '${NDK_VERSION:-1.12.18}')\n"
        "EOF\n",
    )
    result = _run(sandbox)
    assert result.returncode == 0, result.stdout + result.stderr


def test_parameter_expansion_keeps_enclosing_quote_context(tmp_path):
    relative = "scripts/setup/setup.sh"
    for case, text in (
        ("apostrophe", 'X="${OTHER:-"it\'s ready"}"\n'),
        ("plain", 'X="${OTHER:-"its ready"}"\n'),
    ):
        sandbox = _mirror(tmp_path, writable={relative}, case=case)
        line = _append(
            sandbox,
            relative,
            text + 'NDK_VERSION="${NDK_VERSION:-1.12.18}"\n',
        )
        result = _run(sandbox)
        assert result.returncode == 1, result.stdout + result.stderr
        assert f"{relative}:{line + 1}:" in result.stderr


def test_backtick_substitution_uses_its_own_quote_context(tmp_path):
    relative = "scripts/setup/setup.sh"
    sandbox = _mirror(tmp_path, writable={relative})
    line = _append(
        sandbox,
        relative,
        'X="`echo "it\'s"`"; echo "${NDK_VERSION:-1.12.18}"\n',
    )
    result = _run(sandbox)
    assert result.returncode == 1, result.stdout + result.stderr
    assert f"{relative}:{line}:" in result.stderr


def test_multiline_fallback_is_checked_and_reports_first_line(tmp_path):
    relative = "scripts/setup/setup.sh"
    sandbox = _mirror(tmp_path, writable={relative})
    line = _append(
        sandbox,
        relative,
        'NDK_VERSION="${NDK_VERSION:-\n1.12.18}"\n',
    )
    result = _run(sandbox)
    assert result.returncode == 1, result.stdout + result.stderr
    assert f"{relative}:{line}:" in result.stderr
    assert "1.12.18" in result.stderr

def test_heredoc_substitution_comment_is_not_a_fallback(tmp_path):
    relative = "scripts/setup/setup.sh"
    sandbox = _mirror(tmp_path, writable={relative})
    _append(
        sandbox,
        relative,
        "cat <<EOF\n"
        "$(echo ok # ${NDK_VERSION:-1.12.18})\n"
        "EOF\n",
    )
    result = _run(sandbox)
    assert result.returncode == 0, result.stdout + result.stderr


def test_nested_parameter_expansion_in_single_quotes_is_literal(tmp_path):
    relative = "scripts/setup/setup.sh"
    sandbox = _mirror(tmp_path, writable={relative})
    _append(
        sandbox,
        relative,
        "X=\"${OTHER:-'${NDK_VERSION:-1.12.18}'}\"\n",
    )
    result = _run(sandbox)
    assert result.returncode == 0, result.stdout + result.stderr


if __name__ == "__main__":
    tests = sorted(
        (name, value)
        for name, value in globals().items()
        if name.startswith("test_") and callable(value)
    )
    for name, test in tests:
        with tempfile.TemporaryDirectory(prefix=f"{name}-") as temporary:
            test(Path(temporary))
    print(f"{len(tests)} script version fallback gate tests passed", file=sys.stderr)
