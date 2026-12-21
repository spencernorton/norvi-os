# SPDX-License-Identifier: GPL-2.0-or-later
"""Verify the read-only catalog and independent activity sources without installed apps."""

import os
from pathlib import Path
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

from gi.repository import GLib

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "native"))
import ai_access as view  # noqa: E402


def query(option, *args):
    if option == "-W":
        return SimpleNamespace(returncode=0, stdout="installed ok 1.2~rc3")
    assert option == "-S"
    for name, (source, _) in view.CATALOG.items():
        if args[0] == str(source.path):
            return SimpleNamespace(returncode=0, stdout=f"{name}: {source.path}\n")
    raise AssertionError("unexpected package query")


def catalog():
    version, apps = GLib.Variant.parse(
        GLib.VariantType.new("(ua(ssas))"), view.inventory(), None, None
    ).unpack()
    assert version == 1
    return {name: (release, tools) for name, release, tools in apps}


class Catalog(unittest.TestCase):
    def test_supported(self):
        with (
            patch.object(view, "matches", return_value=True),
            patch.object(view, "query", query),
        ):
            result = catalog()
        self.assertEqual(set(result), {"helios", "norvi-office"})
        self.assertEqual(len(result["helios"][1]), 6)
        self.assertEqual(len(result["norvi-office"][1]), 26)
        for version, tools in result.values():
            self.assertEqual(version, "1.2~rc3")
            self.assertEqual(tools, sorted(set(tools)))
            for tool in tools:
                self.assertRegex(tool, r"^[a-z][a-z0-9_]{1,47}$")

    def test_one_app_changed(self):
        def known(source):
            return source == view.CATALOG["helios"][0]

        with patch.object(view, "matches", known), patch.object(view, "query", query):
            result = catalog()
        self.assertIn("desktop_screenshot", result["helios"][1])
        self.assertEqual(result["norvi-office"][1], [])

    def test_absent(self):
        with patch.object(
            view, "query", return_value=SimpleNamespace(returncode=1, stdout="")
        ):
            self.assertEqual(catalog(), {})

    def test_timeout_and_package_change(self):
        with patch.object(
            view, "query", side_effect=subprocess.TimeoutExpired("query", 1)
        ):
            self.assertEqual(catalog(), {"helios": ("", []), "norvi-office": ("", [])})
        with patch.object(
            view,
            "query",
            return_value=SimpleNamespace(returncode=0, stdout="unpacked ok 3"),
        ):
            self.assertFalse(any(tools for _, tools in catalog().values()))

    def test_owner_mismatch(self):
        def changed(option, *args):
            if option == "-S":
                return SimpleNamespace(returncode=0, stdout="another-package: file")
            return query(option, *args)

        with (
            patch.object(view, "query", changed),
            patch.object(view, "matches", return_value=True),
        ):
            self.assertFalse(any(tools for _, tools in catalog().values()))

    def test_observer_incompatible(self):
        with (
            patch.object(view, "matches", return_value=False),
            patch.object(view, "terminals", return_value=[1, 2]),
        ):
            report = view.snapshot(Path("/unused"))
        self.assertTrue(report.endswith(", 0, true, 1, 2, [])"))

    def test_only_read_commands(self):
        for arguments in (
            [],
            ["2", "sessions"],
            ["1", "run"],
            ["1", "catalog", "extra"],
        ):
            result = subprocess.run(
                [sys.executable, "-IB", view.__file__, *arguments],
                capture_output=True,
                timeout=3,
            )
            self.assertEqual(result.returncode, 1)
            self.assertEqual(result.stdout, b"")

class ActivityCompatibility(unittest.TestCase):
    def test_package_version_is_metadata(self):
        contents = (
            '"""Helios — native Ubuntu GUI for Claude Code (and OpenAI Codex)."""\n\n'
            '__version__ = "0.130.1"\n'
            'APP_ID = "dev.norvi.Helios"\nAPP_NAME = "Helios"\n'
        ).encode()
        self.assertTrue(view.content_matches(view.PACKAGE, contents))
        for version in (b"0.131.0", b"0.130.1+git1"):
            changed = contents.replace(b"0.130.1", version)
            self.assertTrue(view.content_matches(view.PACKAGE, changed))
        for changed in (
            contents.replace(b"0.130.1", b""),
            contents.replace(b"0.130.1", b"0.131.0 extra"),
            contents + b'__version__ = "1.0"\n',
            contents + b'EXTRA = True\n',
            contents.replace(b"APP_NAME", b"LABEL"),
        ):
            self.assertFalse(view.content_matches(view.PACKAGE, changed))

    @unittest.skipUnless(
        os.getenv("NORVI_OBSERVER_TEST_DIR"), "needs a private system directory in CI"
    )
    def test_installed_initializer(self):
        # Exercise the same file, ownership and digest checks as a real package.
        # A version-only bump must work without accepting other source changes.
        with tempfile.TemporaryDirectory(dir=os.environ["NORVI_OBSERVER_TEST_DIR"]) as root:
            path = Path(root) / "__init__.py"
            source = view.Source(path, view.PACKAGE.digest)
            contents = (
                '"""Helios — native Ubuntu GUI for Claude Code (and OpenAI Codex)."""\n\n'
                '__version__ = "0.130.1+git1"\n'
                'APP_ID = "dev.norvi.Helios"\nAPP_NAME = "Helios"\n'
            ).encode()
            path.write_bytes(contents)
            with patch.object(view, "PACKAGE", source):
                self.assertTrue(view.matches(source))
                path.write_bytes(contents + b"EXTRA = True\n")
                self.assertFalse(view.matches(source))

    def test_only_installed_compatible_observer(self):
        files = "".join(f" {item.path}\n" for item in view.OBSERVER)
        result = SimpleNamespace(returncode=0, stdout="installed ok\n" + files)
        with (
            patch.object(view, "query", return_value=result),
            patch.object(view, "matches", return_value=True) as matches,
        ):
            self.assertTrue(view.supported_observer())
            for item in view.OBSERVER:
                with self.subTest(file=item.path):
                    matches.side_effect = lambda source: source != item
                    self.assertFalse(view.supported_observer())
                    matches.side_effect = None
                    result.stdout = "installed ok\n" + files.replace(str(item.path), "")
                    self.assertFalse(view.supported_observer())
                    result.stdout = "installed ok\n" + files
            result.returncode = 1
            self.assertFalse(view.supported_observer())
            result.returncode = 0
            result.stdout = "unpacked ok\n" + files
            self.assertFalse(view.supported_observer())

    def test_package_query_timeout_keeps_terminal_counts(self):
        with (
            patch.object(view, "matches", return_value=True),
            patch.object(view, "query", side_effect=subprocess.TimeoutExpired("query", 1)),
            patch.object(view, "terminals", return_value=[2, 0]),
        ):
            report = view.snapshot(Path("/unused"))
        self.assertTrue(report.endswith(", 0, true, 2, 0, [])"))
