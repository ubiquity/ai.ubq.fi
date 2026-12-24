#!/usr/bin/env python3
"""Package a serviceable macOS gateway by reusing a completed production build root.

The normal packaging path in cpp/gateway/packaging/macos/build.py performs a
full clean compile. This helper instead verifies the exact input hashes of an
existing macos-build.sh run, links only the small Mac service wrapper against
its verified libuos_gateway.a, and stages the same runtime assets and VERSION
metadata. It is intentionally local and owner-only.
"""

import argparse
import fcntl
import hashlib
import importlib.util
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from datetime import datetime, timezone
from pathlib import Path


def fail(message):
    raise SystemExit("package from build root failed: " + message)


def digest(path):
    hasher = hashlib.sha256()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1024 * 1024), b""):
            hasher.update(chunk)
    return hasher.hexdigest()


def capture(*command, cwd=None):
    return subprocess.check_output(command, cwd=cwd, text=True).strip()


def run(command, cwd=None):
    subprocess.run(command, cwd=cwd, check=True)


def find_provenance(build_root):
    candidates = sorted((build_root / "runs").glob("*/provenance.json"), key=lambda path: path.stat().st_mtime)
    if not candidates:
        fail(f"no build receipt under {build_root}/runs")
    return candidates[-1]


def verify_source(source, identity):
    if not re.fullmatch(r"[0-9a-f]{40}", identity):
        fail("expected a full lowercase source commit")
    head, tree = capture("git", "rev-parse", "HEAD", "HEAD^{tree}", cwd=source).splitlines()
    if head != identity or capture("git", "status", "--porcelain", "--untracked-files=all", "--ignored", cwd=source):
        fail("packaging source is not a clean checkout of the captured commit")
    return tree


def verify_inputs(profile, gateway):
    sys.path.insert(0, str(gateway / "tools"))
    import vendor_sources

    known = capture("git", "ls-files", "-z", "--", "entrypoints", "include", "runtime", "src", "tests", "tools", cwd=gateway)
    registered = {relative for relative in known.split("\0") if relative}
    registered.add(str(vendor_sources.REGISTRY))
    registered.update(str(relative) for library in vendor_sources.selected(gateway) for relative in library.inputs)
    if profile["inputs"].keys() != registered:
        fail("build receipt input inventory does not match the captured checkout")
    mismatched = []
    for relative, expected in profile["inputs"].items():
        path = gateway / relative
        if not path.is_file() or not path.resolve().is_relative_to(gateway) or digest(path) != expected:
            mismatched.append(relative)
    if mismatched:
        fail("build root is stale; mismatched=" + repr(mismatched[:5]))


def verify_release_identity(profile, identity, tree):
    source = profile.get("source_identity", {})
    if (source.get("commit"), source.get("tree")) != (identity, tree):
        fail("build receipt source commit or tree differs from the captured checkout")
    release_commit = profile.get("arguments", {}).get("release_commit")
    if release_commit != identity:
        fail(f"build root release identity is {release_commit!r}, expected {identity!r}; rebuild it with --release-commit")
    if not (source.get("worktree_clean") and profile.get("identity_unchanged") and profile.get("inputs_unchanged")):
        fail("build receipt does not prove unchanged inputs through completion")


def static_libraries(libraries, profile):
    paths = []
    prefixes = {}
    build_dependencies = profile["dependency_artifacts"]
    for formula, names in libraries.items():
        prefix = Path(capture("brew", "--prefix", formula)).resolve(strict=True)
        witnesses = [(Path(path), expected) for path, expected in build_dependencies.items()
                     if Path(path).parent == prefix / "lib"]
        if not witnesses or any(not path.is_file() or digest(path) != expected for path, expected in witnesses):
            fail(f"{formula} installation differs from the build receipt")
        prefixes[formula] = prefix
        for name in names:
            path = prefix / "lib" / name
            if not path.is_file():
                fail(f"missing static library {path}")
            paths.append(path)
    return paths, prefixes


def compile_wrapper(profile, gateway, work, identity, source):
    flags = list(profile["flags"])
    includes = [index + 1 for index, flag in enumerate(flags) if flag == "-I"]
    if len(includes) != 2:
        fail("build receipt does not identify the two gateway include roots")
    flags[includes[0]] = str(gateway / "include")
    flags[includes[1]] = str(gateway)
    if profile.get("sdk"):
        flags.extend(["-isysroot", profile["sdk"]])
    flags.extend([f"-ffile-prefix-map={source}=.", f"-fdebug-prefix-map={source}=."])
    gateway_object = work / "gateway.o"
    version_object = work / "gateway-version.o"
    service_object = work / "mac-service.o"
    startup_object = work / "startup.o"
    handoff_object = work / "mac-handoff.o"
    run([*flags, "-Dmain=uosGatewayMain", "-c", str(gateway / "entrypoints/gateway.cpp"), "-o", str(gateway_object)])
    run([*flags, f'-DUOS_PACKAGE_GIT_COMMIT="{identity}"', "-c", str(gateway / "packaging/macos/gateway-version.cpp"), "-o", str(version_object)])
    run([*flags, "-c", str(gateway / "packaging/macos/mac-service.cpp"), "-o", str(service_object)])
    run([*flags, "-c", str(gateway / "runtime/startup.cpp"), "-o", str(startup_object)])
    run([*flags, "-c", str(gateway / "packaging/macos/mac-handoff.cpp"), "-o", str(handoff_object)])
    return gateway_object, version_object, service_object, startup_object, handoff_object


def link_binary(profile, work, build_root, objects, sqlite_object, libraries):
    archive = build_root / "libuos_gateway.a"
    if not archive.is_file():
        fail(f"missing production archive {archive}")
    expected = profile.get("archive_sha256")
    if not expected or digest(archive) != expected:
        fail("production archive checksum does not match its build receipt")
    vendor_archives = []
    for name, expected_vendor in profile["vendor_archives"].items():
        path = build_root / name
        if not path.is_file():
            fail(f"missing vendor archive {path}")
        if digest(path) != expected_vendor:
            fail(f"vendor archive checksum mismatch {path}")
        vendor_archives.append(path)
    binary = work / "uos-gateway"
    flags = list(profile["flags"])
    if profile.get("sdk"):
        flags.extend(["-isysroot", profile["sdk"]])
    command = [
        *flags,
        *map(str, objects),
        "-Xlinker", "-force_load", "-Xlinker", str(archive),
        *map(str, vendor_archives),
        *map(str, libraries),
        str(sqlite_object),
        "-Wl,-reproducible", "-Wl,-adhoc_codesign",
        "-o", str(binary),
    ]
    run(command)
    return binary


def verify_binary(binary, identity):
    reported = capture(str(binary), "--version")
    if reported != f"uos-gateway {identity}":
        fail(f"binary reports {reported!r}, expected uos-gateway {identity}")
    probe = subprocess.run([str(binary), "--mac-service", "/nonexistent", "/nonexistent"],
                           text=True, capture_output=True)
    if "Native macOS service refused" not in (probe.stdout + probe.stderr):
        fail("binary does not reach the --mac-service entrypoint: " + (probe.stdout + probe.stderr).strip())
    linked = capture("otool", "-L", str(binary)).splitlines()[1:]
    for line in linked:
        library = line.split()[0]
        if not (library.startswith("/usr/lib/") or library.startswith("/System/Library/")):
            fail(f"binary links a non-system dylib: {library}")
    run(["codesign", "--verify", "--strict", str(binary)])


def stage_release(gateway, source, work, binary, identity, compiler, package, prefixes, vendors):
    stage = work / "stage"
    (stage / "bin").mkdir(parents=True)
    shutil.copy2(binary, stage / "bin/uos-gateway")
    files = capture("git", "-C", str(source), "ls-files", "-z", "--", "static/", "favicon.png", "favicon-32.png")
    for relative in files.split("\0"):
        if not relative:
            continue
        source_path = source / relative
        if source_path.is_symlink() or not source_path.is_file():
            fail(f"invalid static asset {source_path}")
        target = stage / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source_path, target)
    shutil.copy2(gateway / "packaging/macos/INSTALL.md", stage / "INSTALL.md")
    versions = package.stage_licenses(stage / "licenses", prefixes, vendors)
    tree = capture("git", "-C", str(source), "show", "-s", "--format=%T", identity)
    epoch = int(capture("git", "-C", str(source), "show", "-s", "--format=%ct", identity))
    build = {fields[0]: fields[1] for line in capture("vtool", "-show-build", str(binary)).splitlines()
             if len(fields := line.split()) == 2 and fields[0] in ("minos", "sdk")}
    if build.keys() != {"minos", "sdk"}:
        fail("could not read the binary minimum macOS and SDK versions")
    version = {
        "gitCommit": identity,
        "gitTree": tree,
        "target": "arm64-apple-darwin",
        "minimumMacOS": {"uos-gateway": build["minos"]},
        "buildDate": datetime.fromtimestamp(epoch, timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "compiler": compiler,
        "sdk": build["sdk"],
        "static": versions,
    }
    (stage / "VERSION").write_text(json.dumps(version, sort_keys=True, indent=2) + "\n")
    return stage, epoch


def load_packager(gateway):
    sys.path.insert(0, str(gateway / "tools"))
    spec = importlib.util.spec_from_file_location("macos_package_build", gateway / "packaging/macos/build.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, required=True, help="Repository root")
    parser.add_argument("--identity", required=True, help="Exact 40-character source commit")
    parser.add_argument("--build-root", type=Path, required=True, help="Completed macos-build.sh output tree")
    parser.add_argument("--output", type=Path, required=True, help="New package archive path")
    parser.add_argument("--work-dir", type=Path, required=True, help="New staging directory outside the checkout")
    parser.add_argument("--sqlite-object", type=Path, required=True, help="SQLite 3.54.0 static object")
    parser.add_argument("--previous-release", type=Path, help=argparse.SUPPRESS)
    args = parser.parse_args()
    source = args.source.resolve()
    gateway = source / "cpp/gateway"
    build_root = args.build_root.resolve()
    work = args.work_dir.resolve()
    output = args.output.resolve()
    sqlite_object = args.sqlite_object.resolve()
    if work.exists() and any(work.iterdir()):
        fail(f"work directory is not empty: {work}")
    work.mkdir(parents=True, exist_ok=True)
    if output.exists():
        fail(f"output already exists: {output}")
    if not sqlite_object.is_file():
        fail(f"missing SQLite object: {sqlite_object}")
    tree = verify_source(source, args.identity)
    package = load_packager(gateway)
    vendors = tuple(package.vendor_sources.selected(gateway))
    with (build_root / ".build.lock").open("a") as build_lock:
        fcntl.flock(build_lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        profile = json.loads(find_provenance(build_root).read_text())
        verify_release_identity(profile, args.identity, tree)
        verify_inputs(profile, gateway)
        if capture(profile["flags"][0], "--version") != profile["compiler"]:
            fail("wrapper compiler differs from the production build receipt")
        if profile["vendor_archives"].keys() != {vendor.archive for vendor in vendors}:
            fail("build receipt does not cover all packaged vendor archives")
        libraries, prefixes = static_libraries(package.LIBRARIES, profile)
        before = [digest(path) for path in [*libraries, sqlite_object]]
        objects = compile_wrapper(profile, gateway, work, args.identity, source)
        binary = link_binary(profile, work, build_root, objects, sqlite_object, libraries)
        if before != [digest(path) for path in [*libraries, sqlite_object]]:
            fail("static link inputs changed during packaging")
    verify_binary(binary, args.identity)
    stage, epoch = stage_release(gateway, source, work, binary, args.identity, profile["compiler"], package, prefixes, vendors)
    with tempfile.TemporaryDirectory(prefix=".uos-gateway.", dir=output.parent) as scratch:
        staged_archive = Path(scratch) / output.name
        package.archive_tree(stage, staged_archive, epoch)
        verify_source(source, args.identity)
        os.link(staged_archive, output)
    print(json.dumps({
        "identity": args.identity,
        "archive": str(output),
        "archive_sha256": digest(output),
        "binary_sha256": digest(stage / "bin/uos-gateway"),
        "build_root": str(build_root),
    }, indent=2))


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        sys.exit(f"package from build root failed: {error}")
