# SPDX-License-Identifier: GPL-2.0-or-later
"""Verify the read-only catalog and independent activity sources without installed apps."""

from pathlib import Path
import subprocess
import sys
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
