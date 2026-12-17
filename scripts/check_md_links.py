#!/usr/bin/env python3
"""scripts/check_md_links.py -- every relative link in the repo's Markdown must resolve.

Offline, no build needed. For each Markdown file git tracks in this repository (submodules
are their own repositories and are not scanned), every link that is not a URL --
`[text](path)`, `[text](path#anchor)`, `[text](#anchor)`, `![alt](path)` and
`<a href="...">` / `<img src="...">` -- must point to a file or directory that exists,
and an `#anchor` into a Markdown file must match one of its headings or an explicit
`<a name="...">` / `<a id="...">`.

Anchors are computed the way GitHub renders them: lower-cased, every character that is not
a letter, digit, `_`, `-` or space removed, spaces turned into `-`, and a repeated heading
suffixed `-1`, `-2`, .... Links inside fenced code blocks and inline code spans are ignored.

Usage: check_md_links.py [FILE ...]   (default: every tracked *.md file)
Exit: 0 clean, 1 on a broken link.
"""
import os
import re
import subprocess
import sys

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
REPO_ROOT = os.path.dirname(SCRIPT_DIR)

LINK_RE = re.compile(r"!?\[(?:[^\]\[]|\[[^\]]*\])*\]\(\s*<?([^)\s>]+)>?(?:\s+\"[^\"]*\")?\s*\)"
                     r"|<(?:a|img)\b[^>]*?\b(?:href|src)=\"([^\"]+)\"", re.IGNORECASE)
HEADING_RE = re.compile(r"^ {0,3}(#{1,6})\s+(.*?)\s*#*\s*$")
HTML_ANCHOR_RE = re.compile(r"<a\b[^>]*?\b(?:name|id)=\"([^\"]+)\"", re.IGNORECASE)
CODE_SPAN_RE = re.compile(r"(`+)(?:(?!\1).)+?\1")
FENCE_RE = re.compile(r"^ {0,3}(```|~~~)")
SCHEME_RE = re.compile(r"^[A-Za-z][A-Za-z0-9+.-]*:")


def tracked_markdown():
    """git's tracked *.md files. Without git (a container that does not trust the checkout), every
    *.md under the root except the build tree, hidden directories other than .github, and the
    submodules listed in .gitmodules."""
    try:
        out = subprocess.run(["git", "-c", "safe.directory=*", "ls-files", "-z", "--", "*.md"], cwd=REPO_ROOT,
                             capture_output=True, text=True, check=True).stdout
        return sorted(p for p in out.split("\0") if p)
    except (OSError, subprocess.CalledProcessError):
        pass
    skip = {"build", ".git"}
    gitmodules = os.path.join(REPO_ROOT, ".gitmodules")
    if os.path.exists(gitmodules):
        with open(gitmodules, encoding="utf-8") as f:
            skip |= {m.group(1).strip() for m in re.finditer(r"^\s*path\s*=\s*(.+)$", f.read(), re.MULTILINE)}
    files = []
    for base, dirs, names in os.walk(REPO_ROOT):
        relbase = os.path.relpath(base, REPO_ROOT).replace(os.sep, "/")
        dirs[:] = sorted(d for d in dirs if (d if relbase == "." else f"{relbase}/{d}") not in skip
                         and (d == ".github" or not d.startswith(".")))
        files += [os.path.normpath(os.path.join(relbase, n)).replace(os.sep, "/") for n in names if n.endswith(".md")]
    return sorted(files)


def prose_lines(text):
    """(1-based line number, line) outside fenced code blocks, inline code removed."""
    fence = None
    for n, line in enumerate(text.splitlines(), 1):
        m = FENCE_RE.match(line)
        if m:
            if fence is None:
                fence = m.group(1)
            elif m.group(1) == fence:
                fence = None
            continue
        if fence is None:
            yield n, CODE_SPAN_RE.sub("", line)


def slug(heading):
    # Markdown inline syntax does not reach the rendered text: keep a link's text, drop emphasis marks.
    text = re.sub(r"\[([^\]]*)\]\([^)]*\)", r"\1", heading)
    text = re.sub(r"<[^>]+>", "", text).strip().lower()
    text = re.sub(r"[^\w\- ]", "", text)
    return text.replace(" ", "-")


def heading_anchors(path):
    """Anchors with duplicate numbering, computed on the raw heading text."""
    seen, out = {}, set()
    with open(path, encoding="utf-8", errors="replace") as f:
        text = f.read()
    fence = None
    for raw in text.splitlines():
        m = FENCE_RE.match(raw)
        if m:
            if fence is None:
                fence = m.group(1)
            elif m.group(1) == fence:
                fence = None
            continue
        if fence is not None:
            continue
        h = HEADING_RE.match(raw)
        if h:
            base = slug(h.group(2))
            n = seen.get(base, 0)
            seen[base] = n + 1
            out.add(base if n == 0 else f"{base}-{n}")
        out.update(a.lower() for a in HTML_ANCHOR_RE.findall(CODE_SPAN_RE.sub("", raw)))
    return out


def check(path):
    problems = []
    with open(os.path.join(REPO_ROOT, path), encoding="utf-8", errors="replace") as f:
        text = f.read()
    for n, line in prose_lines(text):
        for m in LINK_RE.finditer(line):
            target = m.group(1) or m.group(2)
            if not target or SCHEME_RE.match(target) or target.startswith("//"):
                continue
            file_part, _, frag = target.partition("#")
            if file_part.startswith("/"):
                resolved = os.path.join(REPO_ROOT, file_part.lstrip("/"))
            elif file_part:
                resolved = os.path.normpath(os.path.join(REPO_ROOT, os.path.dirname(path), file_part))
            else:
                resolved = os.path.join(REPO_ROOT, path)
            if file_part and not os.path.exists(resolved):
                problems.append((path, n, f"missing file: {target}"))
                continue
            if frag and resolved.endswith(".md") and os.path.isfile(resolved):
                if frag.lower() not in heading_anchors(resolved):
                    problems.append((path, n, f"missing anchor: {target}"))
    return problems


def main():
    files = sys.argv[1:] or tracked_markdown()
    problems = []
    for path in files:
        problems += check(path)
    for path, n, msg in problems:
        print(f"{path}:{n}: {msg}")
    print(f"check_md_links: {len(files)} files, {len(problems)} broken link(s)")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
