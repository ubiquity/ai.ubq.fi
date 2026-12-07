#!/usr/bin/env python3
"""Select native test shards and fuzz campaigns from a CI Git comparison."""

import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import sys

GATEWAY = Path(__file__).resolve().parents[1]
ROOT = GATEWAY.parents[1]
GATEWAY_PREFIX = "cpp/gateway/"
sys.dont_write_bytecode = True
sys.path.insert(0, str(GATEWAY))
import links
from fuzz import ci as fuzz_ci

FULL_SUITE = {"config": ["release", "asan"], "shard": [1, 2, 3, 4]}
MEMORY_SUITE = {"include": [{"config": "release", "shard": 1}]}
INDEPENDENT_PATHS = {
    ".github/workflows/cpp-gateway-release.yml", ".githooks/pre-commit", ".gitignore", ".gitleaksignore",
    "AGENTS.md", "DECISIONS.md", "ci-optimization-report.md", "ops/gpg-dsh.sh", "ops/test_gpg_dsh.py",
    "cpp/gateway/PORTING.md", "cpp/gateway/README.md", "cpp/gateway/ops/release.py", "cpp/gateway/ops/release_test.py",
    "cpp/gateway/ops/uos-gateway-health.service.in", "cpp/gateway/ops/uos-gateway-health.timer",
}
PUBLIC_ASSETS = {"README.md", "favicon.png", "favicon-32.png"}
MEMORY_FILES = {
    "entrypoints/gateway.cpp", "runtime/startup.cpp", "runtime/startup.hpp", "runtime/launch-schema.json",
    "docs/RUNTIME.md", "ops/README.md", "ops/launch-native.sh", "ops/uos-gateway-native.service",
    "packaging/DENOKV-LICENSE", "packaging/SQLITE-LICENSE", "tools/package.py", "tools/runtime-manifest.py",
}
MEMORY_DIRS = ("bench/codex_real/", "bench/request_path/", "docs/licenses/")
SUITE_DIRS = ("bench/", "docs/", "entrypoints/", "ops/", "packaging/", "runtime/", "tests/")


def git(*args):
    return subprocess.check_output(["git", *args], cwd=ROOT, stderr=subprocess.DEVNULL)


def changed_paths(event, base, head):
    if event == "workflow_dispatch":
        return None
    if not all(re.fullmatch(r"[0-9a-f]{40}", sha) and int(sha, 16) for sha in (base, head)):
        raise ValueError("missing event commit")
    if event == "pull_request":
        bases = git("merge-base", "--all", base, head).decode("ascii").splitlines()
        if len(bases) != 1:
            raise ValueError("ambiguous merge base")
        base = bases[0]
    # Treat a rename as a deletion plus an addition. NUL delimiters preserve unusual path names.
    diff = git("diff", "--name-only", "-z", "--no-renames", base + "^{commit}", head + "^{commit}", "--")
    return [os.fsdecode(path) for path in diff.split(b"\0") if path]


def link_tests(test, registry):
    """Tests whose declarations are read by the fuzz target's link resolver."""
    seen = set()
    while test:
        if test in seen:
            raise links.LinkError("circular fuzz link declaration")
        seen.add(test)
        entry = registry.get(test)
        if entry is not None and entry.sources is not None:
            break
        declaration = links.parse_declaration(links.read_head(test))
        test = links.normalize_test(declaration.inherit) if declaration and declaration.inherit else None
    return seen


def contains_source(sources, changed):
    # Existing quoted include resolution covers implementations included by another source or header.
    seen = set()
    while sources:
        source = sources.pop()
        if source in changed:
            return True
        if source not in seen:
            seen.add(source)
            sources.extend(links.includes_of(source))
    return False


def affected_fuzz(policy, changed_sources, changed_tests):
    registered = policy["targets"]
    affected = set()
    if changed_tests:
        registry = links.read_registry()
        for name, test in fuzz_ci.LINK_LIST_TEST.items():
            if name in registered and changed_tests.intersection(link_tests(test, registry)):
                affected.add(name)
    if changed_sources:
        for name, target in registered.items():
            sources = fuzz_ci.target_sources(policy, name)
            if "included_implementation" in target:
                sources.append(target["included_implementation"])
            if contains_source(sources, changed_sources):
                affected.add(name)
    return affected


def select(paths, policy, event):
    registered = policy["targets"]
    if paths is None:
        return FULL_SUITE, sorted(registered)
    suite = memory = all_fuzz = False
    sources, tests, targets = set(), set(), set()
    for path in paths:
        if path in INDEPENDENT_PATHS:
            continue
        if path in PUBLIC_ASSETS or path.startswith("static/"):
            suite = True
            continue
        if not path.startswith(GATEWAY_PREFIX):
            return FULL_SUITE, sorted(registered)
        relative = path.removeprefix(GATEWAY_PREFIX)
        if relative in MEMORY_FILES or relative.startswith(MEMORY_DIRS):
            memory = True
            continue
        if relative.startswith("docs/") and relative.endswith(".md"):
            continue
        if relative.startswith("fuzz/corpus/"):
            owner = relative.split("/", 3)[2]
            if owner in registered:
                targets.add(owner)
            else:
                all_fuzz = True
            continue
        if relative.startswith(("src/", "fuzz/")) and relative.endswith(".cpp"):
            # The native driver validates vendor consumer paths, including fuzz harnesses.
            if not (GATEWAY / relative).is_file():
                suite = all_fuzz = True
            else:
                suite |= relative.startswith("src/")
                sources.add(relative)
            continue
        if relative.startswith("fuzz/"):
            all_fuzz = True
            continue
        suite = True
        if relative.startswith("tests/") and relative.endswith(".cpp"):
            if (GATEWAY / relative).is_file():
                tests.add(relative)
            else:
                all_fuzz = True
        elif relative == "tests/LINKS.txt" or not relative.startswith(SUITE_DIRS):
            all_fuzz = True

    if not all_fuzz:
        try:
            targets.update(affected_fuzz(policy, sources, tests))
        except (OSError, links.LinkError, subprocess.CalledProcessError):
            print("Fuzz link inputs could not be resolved. Selecting every campaign.", file=sys.stderr)
            all_fuzz = True
    if all_fuzz or (event == "push" and targets):
        targets = registered
    if suite or (memory and event == "push"):
        suite_matrix = FULL_SUITE
    else:
        suite_matrix = MEMORY_SUITE if memory else {}
    return suite_matrix, sorted(targets)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--event", choices=("pull_request", "push", "workflow_dispatch"), required=True)
    parser.add_argument("--base", default="")
    parser.add_argument("--head", default="")
    parser.add_argument("--matrix-file", type=Path)
    args = parser.parse_args()
    policy = json.loads((GATEWAY / "fuzz/targets.json").read_text())
    if not isinstance(policy.get("targets"), dict) or not policy["targets"]:
        parser.error("The robustness registry must contain at least one target.")
    try:
        paths = changed_paths(args.event, args.base, args.head)
    except (OSError, ValueError, subprocess.CalledProcessError):
        print("Git change comparison is unavailable. Selecting full verification.", file=sys.stderr)
        paths = None
    suite, targets = select(paths, policy, args.event)
    matrix = json.dumps(targets, separators=(",", ":"))
    if args.matrix_file:
        args.matrix_file.write_text(matrix + "\n")
    print("suite=" + json.dumps(bool(suite)))
    print("suite_matrix=" + json.dumps(suite, separators=(",", ":")))
    print("fuzz=" + json.dumps(bool(targets)))
    print("matrix=" + matrix)


if __name__ == "__main__":
    main()
