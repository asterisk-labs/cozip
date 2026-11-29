"""Fail unless every vendored Asterisk dependency is its latest release.

Set GITHUB_TOKEN or GH_TOKEN to avoid the anonymous API rate limit.
"""

from __future__ import annotations

import json
import os
import sys
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEPENDENCIES = {
    "karu": ROOT / "core/karu/VERSION",
}


def latest_release(repository: str) -> str:
    request = urllib.request.Request(
        f"https://api.github.com/repos/asterisk-labs/{repository}/releases/latest",
        headers={
            "Accept": "application/vnd.github+json",
            "User-Agent": "asterisk-dependency-check",
        },
    )
    token = os.environ.get("GITHUB_TOKEN") or os.environ.get("GH_TOKEN")
    if token:
        request.add_header("Authorization", f"Bearer {token}")
    with urllib.request.urlopen(request, timeout=30) as response:
        return str(json.load(response)["tag_name"]).removeprefix("v")


def main() -> int:
    stale = []
    for repository, path in DEPENDENCIES.items():
        pinned = path.read_text().strip()
        try:
            latest = latest_release(repository)
        except OSError as error:
            print(
                f"could not read the latest {repository} release: {error}",
                file=sys.stderr,
            )
            return 2
        print(
            f"{repository}: {pinned} in {path.relative_to(ROOT).parent}, latest release {latest}"
        )
        if pinned != latest:
            stale.append(f"{repository} {pinned} is not the latest release {latest}")
    if stale:
        for message in stale:
            print(f"error: {message}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
