#!/usr/bin/env python3
"""Verify an AlmaLinux 10 x86_64_v2 builder root is internally consistent.

The check replaces the old hard-coded minor-release guard: the build root must
be AlmaLinux 10, glibc must be x86_64_v2, and every enabled repository must be
a fixed ``x86_64_v2`` baseurl for the exact ``VERSION_ID`` recorded by
``configure-repos.py``.  No floating ``mirrorlist`` or ``metalink`` may remain.
"""

from __future__ import annotations

import argparse
import configparser
import json
from pathlib import Path
import re
import subprocess
import sys
import urllib.parse

VERSION_PATTERN = re.compile(r"10\.[0-9]+")
REQUIRED_ENABLED_REPOSITORIES = ("baseos", "appstream")
RECORD_FIELDS = (
    "schema_version",
    "distro",
    "version_id",
    "arch",
    "source",
    "mirror",
    "vault_fallback_allowed",
)


class BaselineError(RuntimeError):
    """The builder root does not match the repository and compilation policy."""


def read_os_release(root: Path) -> dict:
    try:
        text = (root / "etc/os-release").read_text(encoding="utf-8")
    except OSError as exc:
        raise BaselineError(f"cannot read {root / 'etc/os-release'}: {exc}") from exc
    release = {}
    for line in text.splitlines():
        line = line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        key, value = line.split("=", 1)
        release[key.strip()] = value.strip().strip('"').strip("'")
    return release


def glibc_arch(override: str | None) -> str:
    if override:
        return override
    try:
        return subprocess.check_output(
            ["rpm", "-q", "--qf", "%{ARCH}", "glibc"], text=True
        ).strip()
    except (OSError, subprocess.CalledProcessError) as exc:
        raise BaselineError(f"cannot query the glibc architecture: {exc}") from exc


def load_policy(path: Path) -> dict:
    try:
        policy = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        raise BaselineError(f"cannot read repository policy {path}: {exc}") from exc
    if not isinstance(policy, dict) or policy.get("schema_version") != 1:
        raise BaselineError("repository policy must be a version 1 object")
    arch = policy.get("arch")
    if not isinstance(arch, str) or not arch:
        raise BaselineError("repository policy must declare an architecture")
    almalinux = policy.get("almalinux")
    if not isinstance(almalinux, dict):
        raise BaselineError("repository policy must declare an almalinux section")
    repositories = almalinux.get("repositories")
    if not isinstance(repositories, dict) or not repositories:
        raise BaselineError("repository policy must declare managed repositories")
    for required in ("baseos", "appstream"):
        if required not in repositories:
            raise BaselineError(
                f"repository policy must manage {required}"
            )
    return policy


def read_record(path: Path) -> dict:
    try:
        record = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        raise BaselineError(
            f"cannot read repository source record {path}: {exc}"
        ) from exc
    if not isinstance(record, dict) or record.get("schema_version") != 1:
        raise BaselineError("repository source record must be a version 1 object")
    for field in RECORD_FIELDS:
        if field not in record:
            raise BaselineError(f"repository source record is missing {field}")
    if record["distro"] != "almalinux":
        raise BaselineError("repository source record is not for AlmaLinux")
    if record["source"] not in ("active", "vault"):
        raise BaselineError("repository source must be active or vault")
    if not isinstance(record["vault_fallback_allowed"], bool):
        raise BaselineError(
            "repository source record vault_fallback_allowed is not a boolean"
        )
    mirror = record["mirror"]
    if not isinstance(mirror, str):
        raise BaselineError("repository source record mirror is not a URL")
    endpoint = urllib.parse.urlsplit(mirror)
    if (
        endpoint.scheme != "https"
        or not endpoint.netloc
        or endpoint.username
        or endpoint.password
        or endpoint.query
        or endpoint.fragment
    ):
        raise BaselineError(
            "repository source record mirror must use HTTPS without "
            "credentials, query or fragment"
        )
    return record


def repository_sections(root: Path):
    directory = root / "etc/yum.repos.d"
    if not directory.is_dir():
        raise BaselineError(f"repository directory not found: {directory}")
    for path in sorted(directory.glob("*.repo")):
        config = configparser.ConfigParser(interpolation=None, strict=False)
        try:
            config.read(path, encoding="utf-8")
        except configparser.Error as exc:
            raise BaselineError(f"cannot parse {path}: {exc}") from exc
        for section in config.sections():
            yield path.name, section, config[section]


def section_enabled(values) -> bool:
    # DNF accepts 1/true/yes (case-insensitive) for a boolean enable flag.
    return values.get("enabled", "1").strip().lower() in ("1", "true", "yes")


def verify_repositories(root: Path, record: dict, arch: str, repositories: dict) -> None:
    version = record["version_id"]
    mirror = record["mirror"]
    expected_by_key = {
        key: f"{mirror}/{version}/{directory}/{arch}/os/"
        for key, directory in repositories.items()
    }
    expected = set(expected_by_key.values())
    seen = set()
    for name, section, values in repository_sections(root):
        managed = section in expected_by_key
        enabled = section_enabled(values)
        if managed:
            if section in REQUIRED_ENABLED_REPOSITORIES and not enabled:
                raise BaselineError(f"{name} {section} must be enabled")
            # Managed repositories are checked even when disabled: crb stays
            # enabled=0, but the Containerfile later runs dnf --enablerepo=crb,
            # so its fixed baseurl must already be correct.
            if values.get("mirrorlist") or values.get("metalink"):
                raise BaselineError(
                    f"{name} keeps a floating mirrorlist/metalink in {section}"
                )
            baseurl = values.get("baseurl", "").strip()
            if baseurl != expected_by_key[section]:
                raise BaselineError(
                    f"{name} {section} baseurl {baseurl} does not match "
                    f"{expected_by_key[section]}"
                )
            seen.add(section)
            continue
        if not enabled:
            continue
        if values.get("mirrorlist") or values.get("metalink"):
            raise BaselineError(f"{name} keeps a floating mirrorlist/metalink")
        baseurl = values.get("baseurl", "").strip()
        if not baseurl:
            raise BaselineError(f"{name} has an enabled section without baseurl")
        if baseurl not in expected:
            raise BaselineError(
                f"{name} baseurl {baseurl} does not match {version} {arch}"
            )
    missing = set(repositories) - seen
    if missing:
        raise BaselineError(
            "managed repositories are missing: " + ", ".join(sorted(missing))
        )


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=Path("/"))
    parser.add_argument(
        "--config",
        type=Path,
        default=Path(__file__).resolve().parent / "repos.lock.json",
    )
    parser.add_argument(
        "--record",
        type=Path,
        default=Path("/usr/lib/opensight/repo-source.json"),
    )
    parser.add_argument(
        "--glibc-arch",
        default=None,
        help="override the queried glibc architecture (offline tests only)",
    )
    args = parser.parse_args(argv)
    try:
        release = read_os_release(args.root)
        if release.get("ID") != "almalinux":
            raise BaselineError("repository setup requires an AlmaLinux build root")
        version = release.get("VERSION_ID", "")
        if not VERSION_PATTERN.fullmatch(version):
            raise BaselineError("repository setup requires AlmaLinux 10")
        arch = glibc_arch(args.glibc_arch)
        policy = load_policy(args.config)
        if arch != policy["arch"]:
            raise BaselineError(
                f"glibc arch is {arch}, but the repository policy requires "
                f"{policy['arch']}"
            )
        record = read_record(args.record)
        if record["version_id"] != version:
            raise BaselineError(
                f"repository record version {record['version_id']} must strictly "
                f"match the build root VERSION_ID {version}"
            )
        if record["arch"] != arch:
            raise BaselineError(
                f"repository record arch {record['arch']} does not match "
                f"the build root {arch}"
            )
        verify_repositories(
            args.root, record, arch, policy["almalinux"]["repositories"]
        )
    except BaselineError as exc:
        print(f"baseline check failed: {exc}", file=sys.stderr)
        return 1
    print(
        f"verified AlmaLinux {version} {arch} repositories from "
        f"{record['source']} mirror {record['mirror']}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
