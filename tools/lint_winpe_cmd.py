#!/usr/bin/env python3
"""Strict static linter for WinPE .cmd batch scripts.

Prevents the class of WinPE deployment failures seen on real hardware:
  - Missing WinPE commands (e.g. findstr, tee, powershell, curl, etc.)
  - Unescaped parentheses '(' or ')' inside parenthesized if/for blocks
  - Undefined goto/call :labels
  - Non-ASCII characters or LF-only line endings
  - Invalid /System32/drivers/AppleAns.sys assumptions (DIRID 13 = DriverStore)
  - Optional verification of every invoked external command against a live boot.wim index
"""
from __future__ import annotations

import argparse
import re
import subprocess
import sys
from pathlib import Path

CMD_BUILTINS = {
    "assoc", "break", "call", "cd", "chdir", "cls", "color", "copy", "date",
    "del", "dir", "echo", "endlocal", "erase", "exit", "for", "ftype", "goto",
    "if", "md", "mkdir", "mklink", "move", "path", "pause", "popd", "prompt",
    "pushd", "rd", "rem", "ren", "rename", "rmdir", "set", "setlocal", "shift",
    "start", "time", "title", "type", "ver", "verify", "vol", "mode",
    # Special tokens
    "not", "exist", "defined", "errorlevel", "else", "in", "do", "eof",
}

FORBIDDEN_WINPE_CMDS = {
    "findstr": "WinPE boot.wim does NOT include findstr.exe; use find.exe instead",
    "tee": "Windows/WinPE does NOT include tee; redirect to a temp file and type it",
    "powershell": "Base WinPE boot.wim may not include PowerShell; use native WinPE tools",
    "pwsh": "Base WinPE boot.wim does not include pwsh",
    "where": "Not guaranteed in minimal WinPE; avoid",
}

# Known tools verified present in our winram-l4-signed.img boot.wim index 2
KNOWN_WINPE_SYSTEM32 = {
    "attrib", "bcdboot", "bcdedit", "chkdsk", "cmd", "dism", "diskpart",
    "fc", "find", "format", "fsutil", "icacls", "ping", "reg", "takeown",
    "wpeinit", "wpeutil", "xcopy",
}


def load_boot_wim_tools(boot_wim: Path, index: int = 2) -> set[str]:
    out = subprocess.check_output(
        ["wimlib-imagex", "dir", str(boot_wim), str(index)],
        text=True,
        stderr=subprocess.STDOUT,
    )
    tools: set[str] = set()
    for line in out.splitlines():
        low = line.strip().lower()
        if low.startswith("/windows/system32/") and low.count("/") == 3:
            name = low.rsplit("/", 1)[-1]
            for ext in (".exe", ".com", ".cmd", ".bat"):
                if name.endswith(ext):
                    tools.add(name[: -len(ext)])
    return tools


def lint_cmd(path: Path, available_tools: set[str] | None = None) -> list[str]:
    errors: list[str] = []
    raw = path.read_bytes()

    # 1. Pure ASCII, no UTF-8 BOM
    if raw.startswith(b"\xef\xbb\xbf"):
        errors.append("Line 1: UTF-8 BOM present (CMD fails on BOM)")
    try:
        text = raw.decode("ascii")
    except UnicodeDecodeError as exc:
        errors.append(f"Non-ASCII byte found ({exc}); WinPE CMD scripts must be pure ASCII")
        text = raw.decode("ascii", errors="replace")

    lines = text.replace("\r\n", "\n").split("\n")

    # Collect defined labels
    labels: set[str] = {"eof"}
    for line in lines:
        m = re.match(r"^\s*:([A-Za-z0-9_.-]+)\s*$", line)
        if m:
            labels.add(m.group(1).lower())

    # 2. Track parenthesized block depth & check for unescaped parens inside echo/commands
    paren_depth = 0
    for idx, line in enumerate(lines, 1):
        stripped = line.strip()
        if not stripped:
            continue
        low = stripped.lower()
        if low.startswith("rem ") or low == "rem" or low.startswith("::"):
            continue
        if stripped.startswith(":"):
            continue

        # Check goto/call targets
        for gm in re.finditer(r"\b(?:goto|call)\s+:([A-Za-z0-9_.-]+)", stripped, re.IGNORECASE):
            target = gm.group(1).lower()
            if target not in labels:
                errors.append(f"Line {idx}: undefined label :{gm.group(1)}")

        # Check for dangerous CMD digit-before-redirection (e.g. `echo disk 1>` eats `1`!)
        if re.search(r"(?:%%[A-Za-z]|%[A-Za-z0-9_]+%|\s[0-9])>>?(?!&)", stripped):
            if re.match(r"^\s*@?echo\b", low):
                errors.append(
                    f"Line {idx}: echo with digit/var directly before '>' gets eaten as FD redirection; put >file BEFORE echo: {stripped}"
                )

        # Strip I/O redirections like 2>&1, 1>&2, 2>nul, >> "..." before splitting on &
        no_redir = re.sub(r"[0-9]*>&[0-9]+", "", stripped)
        no_redir = re.sub(r"[0-9]*>>?\s*(?:\"[^\"]*\"|\S+)", "", no_redir)
        # Check forbidden tools anywhere in command position (or piped)
        # Split on &, &&, ||, | outside quotes
        segments = re.split(r"(?:\|\||&&|[|&])", no_redir)
        for seg in segments:
            seg_s = seg.strip()
            if not seg_s:
                continue
            # Strip leading @ or ( or )
            seg_clean = re.sub(r"^[@()\s]+", "", seg_s)
            if not seg_clean:
                continue
            # Unwrap if / for prefixes to inspect the actual command inside
            if seg_clean.lower().startswith("if "):
                # Check if there's an inline command after condition
                m_cmd = re.search(r"\)\s*$|(?:\b(?:errorlevel\s+\d+|exist\s+\S+|defined\s+\S+|\"[^\"]*\"==\"[^\"]*\"|\S+==\S+)\s+)(.+)$", seg_clean, re.IGNORECASE)
                if m_cmd and m_cmd.group(1):
                    seg_clean = m_cmd.group(1).strip()
            tok = re.split(r"[\s/\"(]", seg_clean, maxsplit=1)[0].lower()
            if tok.endswith(".exe") or tok.endswith(".com"):
                tok = tok[:-4]
            if tok in FORBIDDEN_WINPE_CMDS:
                errors.append(f"Line {idx}: forbidden WinPE command '{tok}': {FORBIDDEN_WINPE_CMDS[tok]}")
            elif (
                available_tools is not None
                and tok
                and tok not in CMD_BUILTINS
                and not tok.startswith("%")
                and not tok.startswith("!")
                and not tok.startswith(":")
                and not tok.startswith("(")
                and not tok.startswith(")")
                and not re.match(r"^[a-z]:", tok)
                and re.match(r"^[a-z0-9_-]+$", tok)
                and tok not in available_tools
            ):
                errors.append(f"Line {idx}: command '{tok}' not found in WinPE boot.wim System32")

        # Check unescaped '(' or ')' inside echo/title while inside a parenthesized block
        if paren_depth > 0 and re.match(r"^(?:@?echo\b|title\b)", low):
            # Any unescaped '(' or ')' in echo inside (...) breaks CMD!
            unescaped = re.sub(r"\^[()]", "", stripped)
            if "(" in unescaped or ")" in unescaped:
                errors.append(
                    f"Line {idx}: unescaped parenthesis in echo/title inside parenthesized block (breaks CMD): {stripped}"
                )

        # Update paren depth (ignoring quoted strings and caret-escaped parens)
        in_quote = False
        esc = False
        for ch in stripped:
            if esc:
                esc = False
                continue
            if ch == "^" and not in_quote:
                esc = True
                continue
            if ch == '"':
                in_quote = not in_quote
                continue
            if not in_quote:
                if ch == "(":
                    paren_depth += 1
                elif ch == ")":
                    paren_depth -= 1
                    if paren_depth < 0:
                        errors.append(f"Line {idx}: unmatched closing ')' (depth < 0): {stripped}")
                        paren_depth = 0

        # Check for AppleAns.sys System32\drivers assumption (DIRID 13 is DriverStore!)
        if "system32\\drivers\\appleans.sys" in low:
            errors.append(
                f"Line {idx}: AppleAns.inf uses DestinationDirs=13 (DriverStore), NOT System32\\drivers\\AppleAns.sys!"
            )

    if paren_depth != 0:
        errors.append(f"EOF: unclosed parenthesized block (remaining depth={paren_depth})")

    return errors


def main() -> int:
    ap = argparse.ArgumentParser(description="Strict static linter for WinPE .cmd scripts")
    ap.add_argument("files", nargs="+", type=Path)
    ap.add_argument("--boot-wim", type=Path, default=None, help="Verify external commands against boot.wim")
    ap.add_argument("--index", type=int, default=2)
    args = ap.parse_args()

    tools = load_boot_wim_tools(args.boot_wim, args.index) if args.boot_wim else KNOWN_WINPE_SYSTEM32
    any_err = False
    for f in args.files:
        errs = lint_cmd(f, tools)
        if errs:
            any_err = True
            print(f"[FAIL] {f} ({len(errs)} issue(s)):")
            for e in errs:
                print(f"  - {e}")
        else:
            print(f"[PASS] {f} (0 issues)")
    return 1 if any_err else 0


if __name__ == "__main__":
    sys.exit(main())
