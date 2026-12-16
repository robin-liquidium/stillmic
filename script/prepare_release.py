#!/usr/bin/env python3
"""Validate release metadata and synchronize README and website changelog history."""

import datetime
import json
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CHANGELOG = ROOT / "website" / "src" / "data" / "changelog.json"


def sync_changelog(release: dict, changelog_path: Path = CHANGELOG) -> list[dict]:
    history = json.loads(changelog_path.read_text()) if changelog_path.exists() else []
    if not isinstance(history, list):
        raise ValueError("changelog.json must contain a list of releases")

    entry = {
        "version": release["version"],
        "build": release["build"],
        "date": release["date"],
        "changes": release["changes"],
    }
    if history and history[0].get("version") == release["version"]:
        prev_build = history[0]["build"]
        if release["build"] < prev_build:
            raise ValueError(
                f"release.json build ({release['build']}) cannot be lower than recorded build ({prev_build})"
            )
        older = history[1:]
        if older and release["build"] <= older[0]["build"]:
            raise ValueError(
                f"release.json build ({release['build']}) must exceed previous build ({older[0]['build']})"
            )
        history[0] = entry
    else:
        max_build = max((item["build"] for item in history), default=0)
        if history and release["build"] <= max_build:
            raise ValueError(
                f"release.json build ({release['build']}) must exceed previous build ({max_build})"
            )
        history.insert(0, entry)

    changelog_path.write_text(json.dumps(history, indent=2) + "\n")
    return history


def prepare() -> None:
    release = json.loads((ROOT / "release.json").read_text())
    if not re.fullmatch(r"\d+\.\d+\.\d+", release.get("version", "")):
        raise ValueError("release.json version must use semantic versioning")
    if type(release.get("build")) is not int or release["build"] < 1:
        raise ValueError("release.json build must be a positive integer")
    datetime.date.fromisoformat(release.get("date", ""))
    changes = release.get("changes")
    if not isinstance(changes, list) or not changes or not all(isinstance(change, str) and change.strip() for change in changes):
        raise ValueError("release.json changes must contain user-facing release notes")

    sync_changelog(release)

    readme = ROOT / "README.md"
    text = readme.read_text()
    start = "<!-- release:start -->"
    end = "<!-- release:end -->"
    if text.count(start) != 1 or text.count(end) != 1:
        raise ValueError("README.md must contain exactly one release marker pair")
    replacement = (
        f"{start}\n### Latest release: {release['version']}\n\n"
        + "\n".join(f"- {change}" for change in changes)
        + f"\n{end}"
    )
    readme.write_text(text[: text.index(start)] + replacement + text[text.index(end) + len(end) :])


if __name__ == "__main__":
    prepare()

