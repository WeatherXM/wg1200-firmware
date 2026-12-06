#!/usr/bin/env python3
"""Update root README.md (and qemu_ui/README.md) with the latest release's
new features & changes from CHANGELOG.md, replacing obsolete version stamps and
older release highlights.

Usage:
    python3 tools/update_readme_release.py [--version v0.9.3] [--check]
"""
from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

START_MARKER = "<!-- RELEASE_SUMMARY_START -->"
END_MARKER = "<!-- RELEASE_SUMMARY_END -->"


def parse_latest_changelog(changelog_path: Path, requested_version: str | None) -> tuple[str, str, str]:
    """Return (version, date, markdown_body) for the matching or newest release."""
    text = changelog_path.read_text(encoding="utf-8")
    sections = list(re.finditer(r"^## \[([^\]]+)\](?:\s*-\s*([^\n]+))?\s*$", text, re.MULTILINE))
    if not sections:
        raise RuntimeError(f"No release headings found in {changelog_path}")

    target_idx = 0
    if requested_version:
        want = requested_version.lstrip("v")
        for idx, m in enumerate(sections):
            if m.group(1).lstrip("v") == want:
                target_idx = idx
                break

    m = sections[target_idx]
    version = m.group(1).lstrip("v")
    date_str = (m.group(2) or "").strip()
    body_start = m.end()
    body_end = sections[target_idx + 1].start() if target_idx + 1 < len(sections) else len(text)
    raw_body = text[body_start:body_end].strip()

    # Keep user-facing sections; drop internal CI-only subsections if present.
    kept_lines: list[str] = []
    skip_section = False
    for line in raw_body.splitlines():
        if line.startswith("### "):
            heading = line[4:].strip().lower()
            skip_section = heading in {"factory verification", "internal ci", "ci"}
            if not skip_section:
                kept_lines.append(f"#### {line[4:].strip()}")
            continue
        if skip_section:
            continue
        kept_lines.append(line)

    body = "\n".join(kept_lines).strip()
    return version, date_str, body


def render_release_block(version: str, date_str: str, body: str) -> str:
    date_part = f" ({date_str})" if date_str else ""
    return (
        f"{START_MARKER}\n"
        f"## What's New in `v{version}`{date_part}\n\n"
        f"> **Latest Release:** [`v{version}`](https://github.com/WeatherXM/wg1200-firmware/releases/tag/v{version}) · "
        f"**Web Flasher (signed builds):** [flasher.weatherxm.com](https://flasher.weatherxm.com) · "
        f"**Full History:** [`CHANGELOG.md`](CHANGELOG.md)\n\n"
        f"{body}\n"
        f"{END_MARKER}"
    )


def update_file(path: Path, new_content: str, check: bool) -> bool:
    old = path.read_text(encoding="utf-8")
    if old == new_content:
        return False
    if not check:
        path.write_text(new_content, encoding="utf-8")
    return True


def main() -> int:
    ap = argparse.ArgumentParser(description="Update README.md with latest release features and remove obsolete refs")
    ap.add_argument("--version", default=None, help="Release version/tag (defaults to latest entry in CHANGELOG.md)")
    ap.add_argument("--check", action="store_true", help="Exit non-zero if README.md is out of date without writing")
    args = ap.parse_args()

    repo_root = Path(__file__).resolve().parent.parent
    changelog_path = repo_root / "CHANGELOG.md"
    readme_path = repo_root / "README.md"
    qemu_readme_path = repo_root / "qemu_ui" / "README.md"

    version, date_str, body = parse_latest_changelog(changelog_path, args.version)
    vtag = f"v{version}"
    block = render_release_block(version, date_str, body)

    readme = readme_path.read_text(encoding="utf-8")

    # 1. Replace or insert the RELEASE_SUMMARY block (automatically removes obsolete release highlights)
    if START_MARKER in readme and END_MARKER in readme:
        readme = re.sub(
            re.escape(START_MARKER) + r".*?" + re.escape(END_MARKER),
            block,
            readme,
            flags=re.DOTALL,
        )
    else:
        # Insert right before "## Local Web Console"
        anchor = "## Local Web Console"
        if anchor not in readme:
            raise RuntimeError(f"Anchor `{anchor}` not found in README.md")
        readme = readme.replace(anchor, block + "\n\n---\n\n" + anchor, 1)

    # 2. Refresh Web Console & QEMU version stamps so obsolete version numbers are removed
    readme = re.sub(r"(`v)\d+\.\d+\.\d+(`\s+Web Console)", rf"\g<1>{version}\2", readme)
    readme = re.sub(r"(local web console \(`v)\d+\.\d+\.\d+(`\))", rf"\g<1>{version}\2", readme)
    readme = re.sub(r"(### Web Console Tabs \(`v)\d+\.\d+\.\d+(`)", rf"\g<1>{version}\2", readme)
    readme = re.sub(r"(Tab \(v)\d+\.\d+\.\d+(\))", rf"\g<1>{version}\2", readme)
    readme = re.sub(r"(Screenshots \(v)\d+\.\d+\.\d+(\))", rf"\g<1>{version}\2", readme)

    changed = False
    if update_file(readme_path, readme, args.check):
        print(f"[update_readme_release] {'Would update' if args.check else 'Updated'} README.md -> {vtag}")
        changed = True

    if qemu_readme_path.exists():
        qtext = qemu_readme_path.read_text(encoding="utf-8")
        qtext_new = re.sub(r"(live `v)\d+\.\d+\.\d+(` HTTP Web Server)", rf"\g<1>{version}\2", qtext)
        if update_file(qemu_readme_path, qtext_new, args.check):
            print(f"[update_readme_release] {'Would update' if args.check else 'Updated'} qemu_ui/README.md -> {vtag}")
            changed = True

    if args.check and changed:
        return 1
    if not changed:
        print(f"[update_readme_release] README.md already up to date for {vtag}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
