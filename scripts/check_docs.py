#!/usr/bin/env python3
"""Check README size/line-width budgets and local Markdown links.

Exit status is non-zero if any budget or link check fails.
"""

from __future__ import annotations

import os
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

# Strict decimal KB: README.md <= 12,000 B, README.zh-CN.md <= 12,100 B.
BUDGETS = {
    "README.md": {"lines": 150, "bytes": 12_000, "max_line_chars": 160},
    "README.zh-CN.md": {"lines": 152, "bytes": 12_100, "max_line_chars": 160},
}

LINK_FILES = [
    "README.md",
    "README.zh-CN.md",
    "CHANGELOG.md",
    *sorted(str(p.relative_to(ROOT)) for p in (ROOT / "docs").glob("*.md")),
]

INLINE_LINK_RE = re.compile(r"!?\[[^\]]*\]\(([^)]*)\)")
REF_LINK_RE = re.compile(r"^\s{0,3}\[[^\]]+\]:\s*(\S+)")
SCHEME_RE = re.compile(r"^[A-Za-z][A-Za-z0-9+.-]*:")
FENCE_RE = re.compile(r"```.*?```", re.S)
INLINE_CODE_RE = re.compile(r"`[^`\n]*`")


def fail(errors: list[str], msg: str) -> None:
    errors.append(msg)


def check_budget(errors: list[str], name: str) -> str:
    path = ROOT / name
    if not path.is_file():
        fail(errors, f"{name}: missing")
        return ""
    raw = path.read_bytes()
    try:
        text = raw.decode("utf-8")
    except UnicodeDecodeError as exc:
        fail(errors, f"{name}: not valid UTF-8 ({exc})")
        return ""
    lines = text.splitlines()
    budget = BUDGETS[name]
    if len(lines) > budget["lines"]:
        fail(errors, f"{name}: {len(lines)} lines exceeds {budget['lines']}")
    if len(raw) > budget["bytes"]:
        fail(
            errors,
            f"{name}: {len(raw)} bytes exceeds {budget['bytes']}",
        )
    for idx, line in enumerate(lines, 1):
        if len(line) > budget["max_line_chars"]:
            fail(
                errors,
                f"{name}:{idx}: {len(line)} characters exceeds "
                f"{budget['max_line_chars']}",
            )
    return (
        f"{name}: {len(lines)} lines, {len(raw)} B, "
        f"max line {max((len(line) for line in lines), default=0)} chars"
    )


def check_links(errors: list[str]) -> tuple[int, list[str]]:
    checked = 0
    summaries: list[str] = []
    for rel in LINK_FILES:
        path = ROOT / rel
        if not path.is_file():
            fail(errors, f"{rel}: missing link-check target file")
            continue
        text = path.read_text(encoding="utf-8")
        text = FENCE_RE.sub("", text)
        text = INLINE_CODE_RE.sub("", text)
        targets: list[tuple[int, str]] = []
        for lineno, line in enumerate(text.splitlines(), 1):
            for match in INLINE_LINK_RE.finditer(line):
                targets.append((lineno, match.group(1).strip()))
            ref = REF_LINK_RE.match(line)
            if ref:
                targets.append((lineno, ref.group(1).strip()))
        local = 0
        for lineno, target in targets:
            if target.startswith("<") and ">" in target:
                target = target[1 : target.index(">")]
            else:
                target = target.split()[0] if target.split() else ""
            if not target or target.startswith("#"):
                continue
            if SCHEME_RE.match(target):
                continue
            target_path = target.split("#", 1)[0]
            if not target_path:
                continue
            if target_path.startswith("/"):
                resolved = (ROOT / target_path.lstrip("/")).resolve()
            else:
                resolved = (path.parent / target_path).resolve()
            checked += 1
            local += 1
            if not resolved.exists():
                fail(
                    errors,
                    f"{rel}:{lineno}: broken local link '{target}'",
                )
        summaries.append(f"{rel}: {local} local links")
    return checked, summaries


def main() -> int:
    errors: list[str] = []
    budget_summaries = [check_budget(errors, name) for name in BUDGETS]
    checked, link_summaries = check_links(errors)
    if errors:
        for msg in errors:
            print(f"check-docs: ERROR: {msg}", file=sys.stderr)
        return 1
    print("check-docs: OK")
    for line in budget_summaries + link_summaries:
        print(f"  {line}")
    print(f"  total local links checked: {checked}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
