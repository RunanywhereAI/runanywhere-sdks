#!/usr/bin/env python3
"""Fails when a shell script hardcodes a version fallback that core/VERSIONS does
not agree with.

#730 removed a stale `1.12.18` fallback from core/scripts/linux/download-sherpa-onnx.sh
(`NAME="${OTHER:-1.12.18}"`). The fallbacks left in the tree match core/VERSIONS
today, but nothing keeps the next bump from missing one: the script resolves to
an asset that does not exist under the pinned release tag and the build fails
late with a 404 instead of naming the missing key. core/scripts/load-versions.sh
already states the rule ("DO NOT hardcode version fallbacks in scripts"); this
gate enforces it.

What it scans: every `*.sh` under core/scripts/ and scripts/, for
`${KEY:-LITERAL}`, `${KEY:=LITERAL}`, `${KEY-LITERAL}`, and `${KEY=LITERAL}`
where LITERAL is version-shaped (at least one dot, e.g. `1.12.18` or `6.33`).
It fails when KEY is absent from core/VERSIONS or LITERAL differs from its value.
Nested expansions, backslash-newline continuations, here-documents, command
substitutions, arithmetic contexts, ANSI-C quoting, and shell quoting are
handled so the gate sees the value Bash would actually use.

A fallback that is not a dependency pin (a runtime-detected tool version, a
gate-owned dev-tool pin) can opt out with a comment carrying a reason directly
above the statement:

    # not-a-default: <reason>
    VAR="${VAR:-0.0.0}"

Usage:
    scripts/validation/gates/check_script_version_fallbacks.py

Exit codes:
    0  Every version fallback matches core/VERSIONS (or is opted out).
    1  At least one mismatch or undefined key.
    2  Repo layout unexpected (core/VERSIONS or a scan root missing).
"""

from dataclasses import dataclass
import os
import re
import sys
from pathlib import Path

# Do not resolve() __file__: the tests run this gate from a symlink mirror of
# the tree and expect REPO_ROOT to be the sandbox, not the real checkout.
REPO_ROOT = Path(os.path.abspath(__file__)).parents[3]
VERSIONS_FILE = REPO_ROOT / "core/VERSIONS"
SCAN_ROOTS = ("core/scripts", "scripts")

FALLBACK_RE = re.compile(r"\$\{([A-Za-z_][A-Za-z0-9_]*)(:?[-=])([^{}]*)\}")
VERSION_RE = re.compile(r"^v?\d+(?:\.\d+)+(?:[-+._][0-9A-Za-z]+)*$")
OPT_OUT_RE = re.compile(r"not-a-default:\s*\S")


@dataclass
class LogicalLine:
    code: str
    line_numbers: list
    contexts: list
    command_depths: list
    escaped: list
    comment: str


def load_versions():
    versions = {}
    for raw in VERSIONS_FILE.read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        key, value = line.split("=", 1)
        versions[key.strip()] = value.strip()
    return versions


def _inside_repo(path):
    try:
        path.resolve(strict=True).relative_to(REPO_ROOT.resolve())
        return True
    except (OSError, RuntimeError, ValueError):
        return False


def shell_scripts():
    visited_dirs = set()
    seen_files = set()
    for root_name in SCAN_ROOTS:
        root = REPO_ROOT / root_name
        if not root.is_dir():
            continue
        stack = [root]
        while stack:
            directory = stack.pop()
            try:
                resolved_dir = directory.resolve(strict=True)
            except (OSError, RuntimeError):
                continue
            if not _inside_repo(resolved_dir) or resolved_dir in visited_dirs:
                continue
            visited_dirs.add(resolved_dir)
            try:
                entries = sorted(directory.iterdir(), key=lambda entry: entry.name)
            except OSError:
                continue
            for entry in entries:
                if not _inside_repo(entry):
                    continue
                try:
                    target = entry.resolve(strict=True)
                except (OSError, RuntimeError):
                    continue
                if target.is_dir():
                    stack.append(entry)
                elif target.is_file() and entry.name.endswith(".sh"):
                    if target not in seen_files:
                        seen_files.add(target)
                        yield entry


def _parse_heredoc(line, start):
    i = start + 2
    strip_tabs = False
    if i < len(line) and line[i] == "-":
        strip_tabs = True
        i += 1
    while i < len(line) and line[i] in " \t":
        i += 1
    if i >= len(line):
        return None
    delimiter = []
    quoted = False
    while i < len(line):
        ch = line[i]
        if ch in " \t;|&()<>":
            break
        if ch == "'":
            quoted = True
            i += 1
            while i < len(line) and line[i] != "'":
                delimiter.append(line[i])
                i += 1
            if i < len(line):
                i += 1
            continue
        if ch == '"':
            quoted = True
            i += 1
            while i < len(line) and line[i] != '"':
                if (
                    line[i] == "\\"
                    and i + 1 < len(line)
                    and line[i + 1] in '"\\$`'
                ):
                    delimiter.append(line[i + 1])
                    i += 2
                    continue
                delimiter.append(line[i])
                i += 1
            if i < len(line):
                i += 1
            continue
        if ch == "\\":
            quoted = True
            if i + 1 < len(line):
                delimiter.append(line[i + 1])
                i += 2
            else:
                i += 1
            continue
        delimiter.append(ch)
        i += 1
    if not delimiter:
        return None
    return "".join(delimiter), quoted, strip_tabs, i


def logical_lines(text):
    """Split shell text into logical lines, dropping comments and continuations."""
    result = []
    chars = []
    line_numbers = []
    contexts = []
    command_depths = []
    escaped = []
    comment = ""
    pending_heredocs = []
    active_heredoc = None
    heredoc_continued = False

    def make_frame(quote=None, backtick=False):
        return {
            "quote": quote,
            "paren_depth": 0,
            "arith_parens": 0,
            "case_states": [],
            "param_depth": 0,
            "param_quote": None,
            "backtick": backtick,
        }

    frames = [make_frame()]

    def append(ch, line_no, context, is_escaped=False):
        chars.append(ch)
        line_numbers.append(line_no)
        contexts.append(context)
        command_depths.append(len(frames) - 1)
        escaped.append(is_escaped)

    def flush():
        nonlocal chars, line_numbers, contexts, command_depths, escaped, comment
        result.append(
            LogicalLine(
                code="".join(chars),
                line_numbers=list(line_numbers),
                contexts=list(contexts),
                command_depths=list(command_depths),
                escaped=list(escaped),
                comment=comment,
            )
        )
        chars = []
        line_numbers = []
        contexts = []
        command_depths = []
        escaped = []
        comment = ""

    def at_word_start():
        return not chars or (
            not escaped[-1] and chars[-1] in " \t;|&()<>"
        )

    def at_command_position():
        j = len(chars)
        while j > 0 and chars[j - 1] in " \t":
            j -= 1
        if j == 0 or chars[j - 1] in ";|&(){}":
            return True
        k = j
        while k > 0 and chars[k - 1] not in " \t;|&()<>":
            k -= 1
        return "".join(chars[k:j]) in {
            "then",
            "do",
            "else",
            "elif",
            "if",
            "while",
            "until",
            "!",
            "time",
        }

    def keyword_at(line, pos, word):
        end = pos + len(word)
        return line.startswith(word, pos) and (
            end == len(line) or line[end] in " \t;|&()<>"
        )

    def scan_substitution(line, pos, line_no, terminator):
        quote = None
        depth = 1 if terminator == ")" else 0
        prev = None
        while pos < len(line):
            ch = line[pos]
            if quote == "'":
                append(ch, line_no, "'")
                if ch == "'":
                    quote = None
                prev = ch
                pos += 1
                continue
            if quote == '"':
                if ch == "\\" and pos + 1 < len(line):
                    append(ch, line_no, '"')
                    append(line[pos + 1], line_no, '"', True)
                    prev = line[pos + 1]
                    pos += 2
                    continue
                append(ch, line_no, '"')
                if ch == '"':
                    quote = None
                prev = ch
                pos += 1
                continue
            if ch == "\\" and pos + 1 < len(line):
                append(ch, line_no, None)
                append(line[pos + 1], line_no, None, True)
                prev = line[pos + 1]
                pos += 2
                continue
            if ch == "#" and (prev is None or prev in " \t;|&()<>"):
                return len(line)
            prev = ch
            if ch == "'":
                quote = "'"
                append(ch, line_no, "'")
                pos += 1
                continue
            if ch == '"':
                quote = '"'
                append(ch, line_no, '"')
                pos += 1
                continue
            if terminator == ")":
                if ch == "(":
                    depth += 1
                elif ch == ")":
                    depth -= 1
                    if depth == 0:
                        append(ch, line_no, '"')
                        return pos + 1
            elif ch == terminator:
                append(ch, line_no, '"')
                return pos + 1
            prev = ch
            append(ch, line_no, None)
            pos += 1
        return pos

    for line_no, line in enumerate(text.splitlines(), 1):
        if active_heredoc is not None:
            delimiter, quoted_delim, strip_tabs = active_heredoc
            if not heredoc_continued:
                candidate = line.lstrip("\t") if strip_tabs else line
                if candidate == delimiter:
                    active_heredoc = (
                        pending_heredocs.pop(0) if pending_heredocs else None
                    )
                    continue
            if not quoted_delim:
                j = 0
                line_continued = False
                while j < len(line):
                    ch = line[j]
                    if ch == "\\":
                        if j + 1 < len(line):
                            append(ch, line_no, '"')
                            append(line[j + 1], line_no, '"', True)
                            j += 2
                            continue
                        line_continued = True
                        break
                    if (
                        ch == "$"
                        and j + 1 < len(line)
                        and line[j + 1] == "("
                        and not line.startswith("$((", j)
                    ):
                        append(ch, line_no, '"')
                        append("(", line_no, '"')
                        j = scan_substitution(line, j + 2, line_no, ")")
                        continue
                    if ch == "`":
                        append(ch, line_no, '"')
                        j = scan_substitution(line, j + 1, line_no, "`")
                        continue
                    append(ch, line_no, '"')
                    j += 1
                heredoc_continued = line_continued
                if not heredoc_continued and chars:
                    flush()
            continue

        i = 0
        continued = False
        while i < len(line):
            ch = line[i]
            frame = frames[-1]
            if frame.get("backtick") and frame["quote"] is None and ch == "`":
                append(ch, line_no, None)
                frames.pop()
                i += 1
                continue
            if frame["arith_parens"] > 0:
                if (
                    ch == "$"
                    and i + 1 < len(line)
                    and line[i + 1] == "("
                    and not line.startswith("$((", i)
                ):
                    append(ch, line_no, frame["quote"])
                    append("(", line_no, frame["quote"])
                    frames.append(make_frame())
                    i += 2
                    continue
                if ch == "(":
                    frame["arith_parens"] += 1
                elif ch == ")":
                    frame["arith_parens"] -= 1
                append(ch, line_no, frame["quote"])
                i += 1
                continue
            quote = frame["quote"]
            if quote == "'":
                append(ch, line_no, "'")
                if ch == "'":
                    frames[-1]["quote"] = None
                i += 1
                continue
            if quote == "ansi":
                if ch == "\\" and i + 1 < len(line):
                    append(ch, line_no, "'")
                    append(line[i + 1], line_no, "'", True)
                    i += 2
                    continue
                append(ch, line_no, "'")
                if ch == "'":
                    frames[-1]["quote"] = None
                i += 1
                continue
            if quote == '"':
                if (
                    frame.get("param_depth", 0) == 0
                    and ch == "$"
                    and i + 1 < len(line)
                    and line[i + 1] == "{"
                ):
                    append(ch, line_no, '"')
                    append("{", line_no, '"')
                    frames[-1]["param_depth"] = 1
                    frames[-1]["param_quote"] = None
                    i += 2
                    continue
                if frame.get("param_depth", 0) > 0:
                    if ch == "\\" and i == len(line) - 1:
                        continued = True
                        break
                    if frame["param_quote"] == "'":
                        append(ch, line_no, "'")
                        if ch == "'":
                            frame["param_quote"] = None
                        i += 1
                        continue
                    if frame["param_quote"] == '"':
                        if ch == "\\" and i + 1 < len(line):
                            append(ch, line_no, '"')
                            append(line[i + 1], line_no, '"', True)
                            i += 2
                            continue
                        append(ch, line_no, '"')
                        if ch == '"':
                            frame["param_quote"] = None
                        i += 1
                        continue
                    if ch == "\\" and i + 1 < len(line):
                        append(ch, line_no, '"')
                        append(line[i + 1], line_no, '"', True)
                        i += 2
                        continue
                    if ch == "'":
                        frame["param_quote"] = "'"
                        append(ch, line_no, "'")
                        i += 1
                        continue
                    if ch == '"':
                        frame["param_quote"] = '"'
                        append(ch, line_no, '"')
                        i += 1
                        continue
                    if ch == "{":
                        frame["param_depth"] += 1
                        append(ch, line_no, '"')
                        i += 1
                        continue
                    if ch == "}":
                        frame["param_depth"] -= 1
                        append(ch, line_no, '"')
                        i += 1
                        continue
                    if ch == "`":
                        append(ch, line_no, '"')
                        frames.append(make_frame(backtick=True))
                        i += 1
                        continue
                    append(ch, line_no, '"')
                    i += 1
                    continue
                if ch == "`":
                    append(ch, line_no, '"')
                    frames.append(make_frame(backtick=True))
                    i += 1
                    continue
                if ch == "\\":
                    if i == len(line) - 1:
                        continued = True
                        break
                    append(ch, line_no, '"')
                    append(line[i + 1], line_no, '"', True)
                    i += 2
                    continue
                if ch == '"':
                    frames[-1]["quote"] = None
                    append(ch, line_no, '"')
                    i += 1
                    continue
                if line.startswith("$((", i):
                    for offset in range(3):
                        append(line[i + offset], line_no, '"')
                    frames[-1]["arith_parens"] += 2
                    i += 3
                    continue
                if (
                    ch == "$"
                    and i + 1 < len(line)
                    and line[i + 1] == "("
                ):
                    append(ch, line_no, '"')
                    append("(", line_no, '"')
                    frames.append(make_frame())
                    i += 2
                    continue
                append(ch, line_no, '"')
                i += 1
                continue

            if ch == "`":
                append(ch, line_no, None)
                frames.append(make_frame(backtick=True))
                i += 1
                continue
            if ch == "$" and i + 1 < len(line) and line[i + 1] == "'":
                append(ch, line_no, None)
                append("'", line_no, None)
                frames[-1]["quote"] = "ansi"
                i += 2
                continue
            if line.startswith("$((", i):
                for offset in range(3):
                    append(line[i + offset], line_no, None)
                frames[-1]["arith_parens"] += 2
                i += 3
                continue
            if line.startswith("((", i):
                append("(", line_no, None)
                append("(", line_no, None)
                frames[-1]["arith_parens"] += 2
                i += 2
                continue
            if (
                ch == "$"
                and i + 1 < len(line)
                and line[i + 1] == "("
            ):
                append(ch, line_no, None)
                append("(", line_no, None)
                frames.append(
                    {
                        "quote": None,
                        "paren_depth": 0,
                        "arith_parens": 0,
                        "case_states": [],
                    }
                )
                i += 2
                continue
            if ch == "\\":
                if i == len(line) - 1:
                    continued = True
                    break
                append(ch, line_no, None)
                append(line[i + 1], line_no, None, True)
                i += 2
                continue
            if ch == "'":
                frames[-1]["quote"] = "'"
                append(ch, line_no, None)
                i += 1
                continue
            if ch == '"':
                frames[-1]["quote"] = '"'
                append(ch, line_no, None)
                i += 1
                continue
            if frames[-1]["case_states"]:
                matched_token = None
                for token in (";;&", ";;", ";&"):
                    if line.startswith(token, i):
                        matched_token = token
                        break
                if matched_token is not None:
                    for offset in range(len(matched_token)):
                        append(line[i + offset], line_no, None)
                    frames[-1]["case_states"][-1] = "pattern"
                    i += len(matched_token)
                    continue
            if at_word_start() and ch.isalpha():
                states = frames[-1]["case_states"]
                handled = False
                if keyword_at(line, i, "case") and at_command_position():
                    for offset in range(4):
                        append(line[i + offset], line_no, None)
                    states.append("header")
                    i += 4
                    handled = True
                elif (
                    keyword_at(line, i, "esac")
                    and states
                    and (states[-1] == "pattern" or at_command_position())
                ):
                    for offset in range(4):
                        append(line[i + offset], line_no, None)
                    states.pop()
                    i += 4
                    handled = True
                elif (
                    keyword_at(line, i, "in")
                    and states
                    and states[-1] == "header"
                ):
                    for offset in range(2):
                        append(line[i + offset], line_no, None)
                    states[-1] = "pattern"
                    i += 2
                    handled = True
                if handled:
                    continue
            if ch == "<" and i + 1 < len(line) and line[i + 1] == "<":
                if i + 2 < len(line) and line[i + 2] == "<":
                    for offset in range(3):
                        append(line[i + offset], line_no, None)
                    i += 3
                    continue
                parsed = _parse_heredoc(line, i)
                if parsed is not None:
                    delimiter, quoted_delim, strip_tabs, end = parsed
                    pending_heredocs.append((delimiter, quoted_delim, strip_tabs))
                    for offset in range(i, end):
                        append(line[offset], line_no, None)
                    i = end
                    continue
            if ch == "(":
                frames[-1]["paren_depth"] += 1
                append(ch, line_no, None)
                i += 1
                continue
            if ch == ")":
                states = frames[-1]["case_states"]
                if states and states[-1] == "pattern":
                    states[-1] = "commands"
                elif frames[-1]["paren_depth"] > 0:
                    frames[-1]["paren_depth"] -= 1
                elif len(frames) > 1:
                    frames.pop()
                append(ch, line_no, None)
                i += 1
                continue
            if ch == "#":
                if not chars or (
                    not escaped[-1] and chars[-1] in " \t;|&()<>"
                ):
                    comment = line[i:]
                    break
            append(ch, line_no, None)
            i += 1
        if continued:
            continue
        if any(f.get("param_depth", 0) > 0 for f in frames):
            frame = frames[-1]
            append("\n", line_no, frame["quote"] if frame["quote"] != "'" else "'")
            continue
        flush()
        if pending_heredocs:
            active_heredoc = pending_heredocs.pop(0)

    if chars or comment:
        flush()
    return result


_ANSI_SIMPLE_ESCAPES = {
    "a": "\a",
    "b": "\b",
    "e": "\x1b",
    "E": "\x1b",
    "f": "\f",
    "n": "\n",
    "r": "\r",
    "t": "\t",
    "v": "\v",
    "\\": "\\",
    "'": "'",
    '"': '"',
    "?": "?",
}


def _read_ansi_c(raw, start):
    out = []
    i = start + 2
    while i < len(raw):
        ch = raw[i]
        if ch == "'":
            return out, i + 1
        if ch == "\\" and i + 1 < len(raw):
            esc = raw[i + 1]
            i += 2
            if esc in _ANSI_SIMPLE_ESCAPES:
                out.append(_ANSI_SIMPLE_ESCAPES[esc])
                continue
            if esc in "01234567":
                digits = esc
                while (
                    i < len(raw)
                    and len(digits) < 3
                    and raw[i] in "01234567"
                ):
                    digits += raw[i]
                    i += 1
                out.append(chr(int(digits, 8)))
                continue
            if esc == "x":
                digits = ""
                while (
                    i < len(raw)
                    and len(digits) < 2
                    and raw[i] in "0123456789abcdefABCDEF"
                ):
                    digits += raw[i]
                    i += 1
                out.append(chr(int(digits, 16)) if digits else "\\x")
                continue
            if esc in "uU":
                limit = 4 if esc == "u" else 8
                digits = ""
                while (
                    i < len(raw)
                    and len(digits) < limit
                    and raw[i] in "0123456789abcdefABCDEF"
                ):
                    digits += raw[i]
                    i += 1
                if digits:
                    out.append(chr(int(digits, 16)))
                else:
                    out.append("\\" + esc)
                continue
            if esc == "c" and i < len(raw):
                out.append(chr(ord(raw[i]) & 0x1F))
                i += 1
                continue
            out.append("\\")
            out.append(esc)
            continue
        out.append(ch)
        i += 1
    return out, i


def _unescape_double(raw):
    out = []
    i = 0
    while i < len(raw):
        ch = raw[i]
        if ch == "$" and i + 1 < len(raw) and raw[i + 1] == "'":
            decoded, i = _read_ansi_c(raw, i)
            out.extend(decoded)
            continue
        if ch == "\\" and i + 1 < len(raw):
            nxt = raw[i + 1]
            if nxt in '$`"\\':
                out.append(nxt)
            else:
                out.append(ch)
                out.append(nxt)
            i += 2
            continue
        if ch == '"':
            i += 1
            continue
        out.append(ch)
        i += 1
    return "".join(out)


def _unquote_bare(raw):
    tokens = []
    i = 0
    while i < len(raw):
        ch = raw[i]
        if ch == "$" and i + 1 < len(raw) and raw[i + 1] == "'":
            decoded, i = _read_ansi_c(raw, i)
            for c in decoded:
                tokens.append((c, True))
            continue
        if ch == "$" and i + 1 < len(raw) and raw[i + 1] == '"':
            i += 1
            continue
        if ch == "\\" and i + 1 < len(raw):
            tokens.append((raw[i + 1], True))
            i += 2
            continue
        if ch == "'":
            i += 1
            while i < len(raw) and raw[i] != "'":
                tokens.append((raw[i], True))
                i += 1
            if i < len(raw):
                i += 1
            continue
        if ch == '"':
            i += 1
            while i < len(raw) and raw[i] != '"':
                if raw[i] == "\\" and i + 1 < len(raw):
                    nxt = raw[i + 1]
                    if nxt in '$`"\\':
                        tokens.append((nxt, True))
                        i += 2
                    else:
                        tokens.append((raw[i], True))
                        tokens.append((nxt, True))
                        i += 2
                    continue
                tokens.append((raw[i], True))
                i += 1
            if i < len(raw):
                i += 1
            continue
        tokens.append((ch, False))
        i += 1
    return tokens


def _join_bare(tokens, strip_unprotected):
    start = 0
    end = len(tokens)
    if strip_unprotected:
        while start < end and tokens[start][0] in " \t" and not tokens[start][1]:
            start += 1
        while end > start and tokens[end - 1][0] in " \t" and not tokens[end - 1][1]:
            end -= 1
    return "".join(ch for ch, _ in tokens[start:end])


_CONTROL_WORDS = {
    "then",
    "else",
    "do",
    "elif",
    "if",
    "while",
    "until",
    "!",
    "time",
}
_DECLARATION_WORDS = {
    "export",
    "local",
    "readonly",
    "declare",
    "typeset",
    "env",
}


def _at_command_position_code(code, contexts, pos):
    j = pos
    while j > 0 and code[j - 1] in " \t":
        j -= 1
    if j == 0:
        return True
    if contexts[j - 1] is None and code[j - 1] in ";|&(){}":
        return True
    k = j
    while k > 0 and code[k - 1] not in " \t;|&()<>":
        k -= 1
    previous = code[k:j]
    if previous in _CONTROL_WORDS or re.match(
        r"^[A-Za-z_][A-Za-z0-9_]*=", previous
    ):
        return _at_command_position_code(code, contexts, k)
    return False


def _is_assignment_context(code, contexts, start):
    word_start = start
    while word_start > 0:
        idx = word_start - 1
        if contexts[idx] is None and code[idx] in " \t;|&()<>":
            break
        word_start -= 1
    prefix = code[word_start:start]
    if not re.match(r"^[A-Za-z_][A-Za-z0-9_]*=", prefix):
        return False
    j = word_start
    while True:
        while j > 0 and code[j - 1] in " \t":
            j -= 1
        if j == 0 or (contexts[j - 1] is None and code[j - 1] in ";|&()"):
            return True
        k = j
        while k > 0 and code[k - 1] not in " \t;|&()<>":
            k -= 1
        previous = code[k:j]
        if previous in _DECLARATION_WORDS or previous in _CONTROL_WORDS:
            return _at_command_position_code(code, contexts, k)
        if previous == "--" or re.match(r"^-[A-Za-z]+$", previous):
            j = k
            continue
        if re.match(r"^[A-Za-z_][A-Za-z0-9_]*=", previous):
            j = k
            continue
        return False


def interpret_fallback(raw, context, assignment=False):
    if context == '"':
        value = _unescape_double(raw)
        candidate = value.strip().strip("'\"")
    else:
        tokens = _unquote_bare(raw)
        value = _join_bare(tokens, strip_unprotected=not assignment)
        candidate = value.strip().strip("'\"")
    return value, candidate


def _statement_ranges(code, contexts, command_depths):
    ranges = []
    start = 0
    i = 0
    while i < len(code):
        if contexts[i] is None and command_depths[i] == 0:
            if code[i] == ";":
                ranges.append((start, i))
                i += 1
                start = i
                continue
            if code[i] == "|":
                ranges.append((start, i))
                i += 2 if i + 1 < len(code) and code[i + 1] in "|&" else 1
                start = i
                continue
            if code[i] == "&":
                if i + 1 < len(code) and code[i + 1] == "&":
                    ranges.append((start, i))
                    i += 2
                    start = i
                    continue
                if (i + 1 < len(code) and code[i + 1] == ">") or (
                    i > 0 and code[i - 1] == ">"
                ):
                    i += 1
                    continue
                ranges.append((start, i))
                i += 1
                start = i
                continue
        i += 1
    ranges.append((start, len(code)))
    return ranges


def _statement_index(ranges, pos):
    for index, (start, end) in enumerate(ranges):
        if start <= pos < end:
            return index
    return len(ranges) - 1


def find_violations(versions):
    violations = []
    for path in sorted(shell_scripts()):
        text = path.read_text(encoding="utf-8", errors="replace")
        relative = path.relative_to(REPO_ROOT).as_posix()
        pending_opt_out = False
        for logical in logical_lines(text):
            if not logical.code.strip():
                pending_opt_out = bool(
                    logical.comment and OPT_OUT_RE.search(logical.comment)
                )
                continue
            ranges = _statement_ranges(
                logical.code, logical.contexts, logical.command_depths
            )
            first_opted_out = pending_opt_out
            inline_opted_out = (
                len(ranges) - 1
                if logical.comment and OPT_OUT_RE.search(logical.comment)
                else None
            )
            pending_opt_out = False
            for match in FALLBACK_RE.finditer(logical.code):
                if logical.escaped[match.start()]:
                    continue
                context = logical.contexts[match.start()]
                if context == "'":
                    continue
                key = match.group(1)
                operator = match.group(2)
                statement = _statement_index(ranges, match.start())
                if statement == 0 and first_opted_out:
                    continue
                if statement == inline_opted_out:
                    continue
                assignment = _is_assignment_context(
                    logical.code, logical.contexts, match.start()
                )
                if operator in (":=", "="):
                    assignment = True
                literal, candidate = interpret_fallback(
                    match.group(3), context, assignment
                )
                if not VERSION_RE.match(candidate):
                    continue
                expected = versions.get(key)
                if expected is None:
                    detail = f"{key} is not defined in core/VERSIONS (fallback {literal!r})"
                elif literal != expected:
                    detail = (
                        f"{key} falls back to {literal!r} but core/VERSIONS pins {expected!r}"
                    )
                else:
                    continue
                line = logical.line_numbers[match.start()]
                violations.append((relative, line, detail, logical.code.strip()))
    return violations


def main():
    if not VERSIONS_FILE.is_file():
        print(f"::error::Missing {VERSIONS_FILE.relative_to(REPO_ROOT)}", file=sys.stderr)
        return 2
    for root_name in SCAN_ROOTS:
        if not (REPO_ROOT / root_name).is_dir():
            print(f"::error::Missing scan root {root_name}", file=sys.stderr)
            return 2

    versions = load_versions()
    violations = find_violations(versions)
    for relative, line, detail, text in violations:
        print(f"::error file={relative},line={line}::{detail}", file=sys.stderr)
        print(f"  {relative}:{line}: {detail}", file=sys.stderr)
        print(f"    {text}", file=sys.stderr)

    if violations:
        print(
            "\nVersion fallbacks in scripts must match core/VERSIONS. Read the key from\n"
            "core/VERSIONS instead of hardcoding a literal. If the value is not a\n"
            "dependency pin, add `# not-a-default: <reason>` above the line.",
            file=sys.stderr,
        )
        return 1

    print("[OK] script version fallbacks match core/VERSIONS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
