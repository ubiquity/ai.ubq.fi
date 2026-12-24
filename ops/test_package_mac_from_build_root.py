#!/usr/bin/env python3
"""Check that the warm Mac packager binds metadata to its link inputs."""

import importlib.util
import json
from pathlib import Path
import shutil
import tempfile
import unittest
from unittest.mock import patch


SPEC = importlib.util.spec_from_file_location("warm_mac_packager", Path(__file__).with_name("package-mac-from-build-root.py"))
PACKAGER = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(PACKAGER)


class MacPackageMetadataTest(unittest.TestCase):
    def test_link_inputs_and_licenses_use_current_verified_installation(self):
        with tempfile.TemporaryDirectory() as scratch:
            root = Path(scratch).resolve()
            gateway = Path(__file__).resolve().parents[1] / "cpp/gateway"
            package = PACKAGER.load_packager(gateway)
            fixture_gateway = root / "cpp/gateway"
            (fixture_gateway / "packaging/macos").mkdir(parents=True)
            for name in ("boost", "compiler-rt"):
                (fixture_gateway / "packaging/macos" / f"{name}.LICENSE").write_text(name)
            for name in ("SQLITE", "DENOKV"):
                (fixture_gateway / "packaging" / f"{name}-LICENSE").write_text(name)
            shutil.copyfile(gateway / "packaging/macos/INSTALL.md", fixture_gateway / "packaging/macos/INSTALL.md")

            prefix = root / "Cellar/openssl@3/3.5.9"
            (prefix / "lib").mkdir(parents=True)
            current_license = prefix / "LICENSE"
            current_license.write_text("current OpenSSL license")
            library = prefix / "lib/libcrypto.a"
            library.write_bytes(b"static archive")
            witness = prefix / "lib/libcrypto.dylib"
            witness.write_bytes(b"recorded dylib")
            profile = {"dependency_artifacts": {str(witness): PACKAGER.digest(witness)}}
            previous = root / "previous"
            (previous / "licenses").mkdir(parents=True)
            (previous / "licenses/LICENSE").write_text("obsolete license")
            (previous / "VERSION").write_text('{"static":{"openssl@3":"3.5.10"}}')
            expected = "1" * 40

            def capture(*command, **kwargs):
                if command[:2] == ("brew", "--prefix"):
                    return str(prefix)
                if command[0] == "vtool":
                    return "  minos 15.0\n    sdk 27.2"
                if "--format=%T" in command:
                    return "2" * 40
                if "--format=%ct" in command:
                    return "1700000000"
                return ""

            binary = root / "uos-gateway"
            binary.touch()
            with patch.object(PACKAGER, "capture", capture), patch.object(package, "GATEWAY", fixture_gateway):
                libraries, prefixes = PACKAGER.static_libraries({"openssl@3": ("libcrypto.a",)}, profile)
                self.assertEqual(libraries, [library])
                stage, _ = PACKAGER.stage_release(fixture_gateway, root, root / "build", binary, expected,
                                                   "verified compiler", package, prefixes, ())
                version = json.loads((stage / "VERSION").read_text())
                self.assertEqual(version["static"]["openssl@3"], "3.5.9")
                self.assertEqual(version["sdk"], "27.2")
                self.assertEqual(version["compiler"], "verified compiler")
                self.assertEqual((stage / "licenses/openssl@3/LICENSE").read_text(), current_license.read_text())
                witness.write_bytes(b"changed dylib")
                with self.assertRaisesRegex(SystemExit, "openssl@3 installation differs"):
                    PACKAGER.static_libraries({"openssl@3": ("libcrypto.a",)}, profile)


if __name__ == "__main__":
    unittest.main()
