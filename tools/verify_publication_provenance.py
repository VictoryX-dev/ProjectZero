#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify that a public Project Zero commit is a permitted transformation of an engineering commit.

Publication applies a fixed set of transformations to an engineering baseline before it is
committed to the public repository (docs/verification/release-provenance.md, section 2):

  T1  line endings are normalized (CRLF <-> LF);
  T2  an SPDX licence comment is inserted at the top of a file (after a shebang or `#pragma once`
      neighbour is irrelevant: the comment line is simply removed for comparison);
  T3  presentation files owned by the publication role are added;
  T4  private development files are removed;
  T5  documentation and `.gitignore` are edited to remove references to private tooling.

T1 and T2 cannot change what a compiler, assembler, shader compiler or CMake sees, apart from
comments and line terminators. T3 and T4 add or remove files that no build target reads. T5 is
restricted to paths that are not build inputs. This script checks exactly that, for one pair of
commits, using nothing but `git cat-file` on a repository that contains both commits.

Usage:
  verify_publication_provenance.py --repo <git dir> --engineering <rev> --public <rev> [--json out]
  verify_publication_provenance.py --repo <git dir> --digest <rev>

Exit status 0 means every difference is a permitted transformation.

`--digest` prints the build-input digest of a single commit: SHA-256 over the sorted list of
(path, SHA-256 of normalized content) for every build-input file. Two commits with the same digest
have identical build inputs after T1 and T2 are undone, so the value published in the provenance
manifest can be recomputed by anyone from the public commit alone.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import re
import subprocess
import sys

# Paths whose content is a build input. Everything here must be identical after T1/T2 are undone.
BUILD_INPUT_PREFIXES = ("src/", "include/", "shaders/", "tests/", "benchmarks/", "cmake/")
BUILD_INPUT_FILES = ("CMakeLists.txt", "CMakePresets.json")

# T3: files the publication role adds. Never read by a build target.
PRESENTATION_PREFIXES = (".github/",)
PRESENTATION_FILES = (
    "README.md",
    "CHANGELOG.md",
    "CONTRIBUTING.md",
    "SECURITY.md",
    "SUPPORT.md",
    "CODE_OF_CONDUCT.md",
    "LICENSE",
)
# Screenshots are publication artefacts when they exist only on the public side.
PRESENTATION_OPTIONAL_PREFIXES = ("docs/screenshots/",)

# T4: private development files that must never be public.
PRIVATE_FILES = ("AGENTS.md", "CLAUDE.md", "GEMINI.md", "HANDOVER.md")
PRIVATE_SUFFIXES = (".local.md",)
PRIVATE_PREFIXES = (".claude/", ".swarm/", ".antigravity/", ".gemini/", ".agent/", ".agents/")

# T5: paths where sanitizing edits are permitted.
SANITIZABLE_PREFIXES = ("docs/",)
SANITIZABLE_FILES = (".gitignore",)

SPDX_LINE = re.compile(rb"^[ \t]*(//|#|;|/\*|<!--|rem|::)?[ \t]*SPDX-License-Identifier:[^\n]*\n", re.I)
COPYRIGHT_LINE = re.compile(
    rb"^[ \t]*(//|#|;|/\*|<!--|rem|::)?[ \t]*(SPDX-FileCopyrightText:|Copyright \(C\))[^\n]*\n", re.I
)


def git(repo: str, *args: str, data: bytes | None = None) -> bytes:
    res = subprocess.run(["git", "--git-dir", repo, *args], input=data, capture_output=True, check=False)
    if res.returncode != 0:
        raise SystemExit(f"git {' '.join(args)} failed: {res.stderr.decode(errors='replace').strip()}")
    return res.stdout


def tree(repo: str, rev: str) -> dict[str, str]:
    out = git(repo, "ls-tree", "-r", "-z", rev)
    files: dict[str, str] = {}
    for entry in out.split(b"\0"):
        if not entry:
            continue
        meta, path = entry.split(b"\t", 1)
        _mode, kind, oid = meta.decode().split(" ")
        if kind == "blob":
            files[path.decode("utf-8")] = oid
    return files


def blob(repo: str, oid: str) -> bytes:
    return git(repo, "cat-file", "blob", oid)


def is_binary(data: bytes) -> bool:
    return b"\0" in data[:8192]


def undo_eol(data: bytes) -> bytes:
    return data.replace(b"\r\n", b"\n")


def undo_spdx(data: bytes) -> bytes:
    """Removes a leading licence comment block (SPDX and copyright lines plus one blank line).

    Only the first lines of the file are considered, and only whole comment lines are removed, so
    no token a compiler sees can change. A UTF-8 byte order mark is preserved.
    """
    bom = b""
    if data.startswith(b"\xef\xbb\xbf"):
        bom, data = data[:3], data[3:]
    keep_first = b""
    # A shebang must stay on line 1, so the header may follow it.
    if data.startswith(b"#!"):
        nl = data.find(b"\n")
        if nl >= 0:
            keep_first, data = data[: nl + 1], data[nl + 1 :]
    removed = False
    while True:
        m = SPDX_LINE.match(data) or COPYRIGHT_LINE.match(data)
        if not m:
            break
        data = data[m.end() :]
        removed = True
    if removed and data.startswith(b"\n"):
        data = data[1:]
    return bom + keep_first + data


def normalize(data: bytes) -> bytes:
    if is_binary(data):
        return data
    return undo_spdx(undo_eol(data))


def is_build_input(path: str) -> bool:
    return path in BUILD_INPUT_FILES or path.startswith(BUILD_INPUT_PREFIXES)


def is_presentation(path: str) -> bool:
    return (
        path in PRESENTATION_FILES
        or path.startswith(PRESENTATION_PREFIXES)
        or path.startswith(PRESENTATION_OPTIONAL_PREFIXES)
    )


def is_private(path: str) -> bool:
    name = path.rsplit("/", 1)[-1]
    return name in PRIVATE_FILES or name.endswith(PRIVATE_SUFFIXES) or path.startswith(PRIVATE_PREFIXES)


def is_sanitizable(path: str) -> bool:
    return path in SANITIZABLE_FILES or path.startswith(SANITIZABLE_PREFIXES)


def build_input_digest(repo: str, rev: str) -> tuple[str, int]:
    files = tree(repo, rev)
    h = hashlib.sha256()
    count = 0
    for path in sorted(p for p in files if is_build_input(p)):
        content = hashlib.sha256(normalize(blob(repo, files[path]))).hexdigest()
        h.update(path.encode("utf-8") + b"\0" + content.encode("ascii") + b"\n")
        count += 1
    return h.hexdigest(), count


def compare(repo: str, eng_rev: str, pub_rev: str) -> dict:
    eng_commit = git(repo, "rev-parse", f"{eng_rev}^{{commit}}").decode().strip()
    pub_commit = git(repo, "rev-parse", f"{pub_rev}^{{commit}}").decode().strip()
    eng, pub = tree(repo, eng_commit), tree(repo, pub_commit)

    report: dict = {
        "engineering_commit": eng_commit,
        "public_commit": pub_commit,
        "engineering_files": len(eng),
        "public_files": len(pub),
        "identical": 0,
        "eol_only": 0,
        "spdx_header": 0,
        "sanitized": [],
        "removed_private": [],
        "added_presentation": [],
        "violations": [],
    }

    for path in sorted(set(eng) - set(pub)):
        if is_private(path):
            report["removed_private"].append(path)
        else:
            report["violations"].append({"path": path, "reason": "present only in the engineering commit"})

    for path in sorted(set(pub) - set(eng)):
        if is_private(path):
            report["violations"].append({"path": path, "reason": "private development file is public"})
        elif is_presentation(path):
            report["added_presentation"].append(path)
        else:
            report["violations"].append({"path": path, "reason": "present only in the public commit"})

    for path in sorted(set(eng) & set(pub)):
        if is_private(path):
            report["violations"].append({"path": path, "reason": "private development file is public"})
            continue
        if eng[path] == pub[path]:
            report["identical"] += 1
            continue
        a, b = blob(repo, eng[path]), blob(repo, pub[path])
        if is_binary(a) or is_binary(b):
            report["violations"].append({"path": path, "reason": "binary content differs"})
            continue
        if undo_eol(a) == undo_eol(b):
            report["eol_only"] += 1
        elif normalize(a) == normalize(b):
            report["spdx_header"] += 1
        elif is_sanitizable(path) and not is_build_input(path):
            report["sanitized"].append(path)
        else:
            report["violations"].append({"path": path, "reason": "content differs beyond EOL and licence header"})

    report["engineering_build_input_digest"], report["build_input_files"] = build_input_digest(repo, eng_commit)
    report["public_build_input_digest"], pub_count = build_input_digest(repo, pub_commit)
    if report["engineering_build_input_digest"] != report["public_build_input_digest"]:
        report["violations"].append({"path": "*", "reason": "build-input digests differ"})
    if report["build_input_files"] != pub_count:
        report["violations"].append({"path": "*", "reason": "build-input file counts differ"})
    report["ok"] = not report["violations"]
    return report


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--repo", required=True, help="git directory containing the commits")
    ap.add_argument("--engineering", help="engineering (private) revision")
    ap.add_argument("--public", help="public revision")
    ap.add_argument("--digest", help="print the build-input digest of one revision and exit")
    ap.add_argument("--json", help="write the full report to this file")
    args = ap.parse_args()

    if args.digest:
        digest, count = build_input_digest(args.repo, args.digest)
        print(f"{digest}  {count} build-input files  {args.digest}")
        return 0
    if not (args.engineering and args.public):
        ap.error("--engineering and --public are required unless --digest is given")

    rep = compare(args.repo, args.engineering, args.public)
    if args.json:
        with open(args.json, "w", encoding="utf-8", newline="\n") as fh:
            json.dump(rep, fh, indent=2)
            fh.write("\n")
    print(f"engineering {rep['engineering_commit']}  ({rep['engineering_files']} files)")
    print(f"public      {rep['public_commit']}  ({rep['public_files']} files)")
    print(
        f"identical={rep['identical']} eol_only={rep['eol_only']} spdx_header={rep['spdx_header']} "
        f"sanitized={len(rep['sanitized'])} removed_private={len(rep['removed_private'])} "
        f"added_presentation={len(rep['added_presentation'])} violations={len(rep['violations'])}"
    )
    print(f"build-input digest {rep['public_build_input_digest']} over {rep['build_input_files']} files")
    for v in rep["violations"]:
        print(f"VIOLATION {v['path']}: {v['reason']}")
    print("RESULT: " + ("PASS" if rep["ok"] else "FAIL"))
    return 0 if rep["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
