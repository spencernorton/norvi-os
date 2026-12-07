import subprocess
import unittest
from pathlib import Path
from unittest.mock import patch

from gi.repository import GLib

from sync import APPEARANCE, ACCENT, AccentSync, accent_hex, apply_color


class AccentTests(unittest.TestCase):
    def test_portal_rgb(self):
        self.assertEqual(accent_hex((145 / 255, 65 / 255, 172 / 255)), "9141AC")
        self.assertEqual(accent_hex((0.0, 0.5, 1.0)), "0080FF")
        for invalid in ((-1.0, 0.0, 0.0), (0.0, float("nan"), 0.0), "purple"):
            self.assertIsNone(accent_hex(invalid))

    @patch("sync.apply_color", return_value=True)
    @patch("sync.GLib.timeout_add", side_effect=[1, 2, 3])
    @patch("sync.GLib.source_remove")
    def test_coalesces_changes_and_reapplies_on_resume(self, remove, timeout, apply):
        sync = AccentSync("openrgb", Path("config"), ("Test DRAM",))
        green = GLib.Variant(
            "(ssv)", (APPEARANCE, ACCENT, GLib.Variant("(ddd)", (0.0, 1.0, 0.0)))
        )
        blue = GLib.Variant(
            "(ssv)", (APPEARANCE, ACCENT, GLib.Variant("(ddd)", (0.0, 0.0, 1.0)))
        )
        scheme = GLib.Variant("(ssv)", (APPEARANCE, "color-scheme", GLib.Variant("u", 1)))
        for event in (green, blue, blue, scheme):
            sync.setting_changed(None, None, None, None, None, event)
        remove.assert_called_once_with(1)
        self.assertEqual(timeout.call_count, 2)
        self.assertFalse(sync.apply())
        apply.assert_called_once_with("openrgb", Path("config"), ("Test DRAM",), "0000FF")
        sync.sleep_changed(None, None, None, None, None, GLib.Variant("(b)", (False,)))
        timeout.assert_called_with(1000, sync.apply)


class OpenRGBTests(unittest.TestCase):
    @patch("sync.subprocess.run")
    def test_missing_controller_keeps_other_targets(self, run):
        run.side_effect = [
            subprocess.CompletedProcess([], 255, 'Error: Cannot find device "Test GPU"\n'),
            subprocess.CompletedProcess([], 0, ""),
        ]
        with self.assertLogs("norvi-accent-rgb", level="WARNING") as log:
            self.assertTrue(
                apply_color("openrgb", Path("config"), ("Test DRAM", "Test GPU"), "123456")
            )
        self.assertIn("Test GPU", log.output[0])
        first, second = (call.args[0] for call in run.call_args_list)
        self.assertEqual(first.count("--device"), 2)
        self.assertIn("--noautoconnect", second)
        self.assertEqual(second[-6:], ["--device", "Test DRAM", "--mode", "Static", "--color", "123456"])
        self.assertEqual(run.call_args.kwargs["env"]["QT_QPA_PLATFORM"], "offscreen")

    @patch("sync.subprocess.run")
    def test_cli_error_is_detected_even_with_success_exit(self, run):
        run.return_value = subprocess.CompletedProcess([], 0, "Error: Mode unavailable")
        with self.assertRaisesRegex(RuntimeError, "Mode unavailable"):
            apply_color("openrgb", Path("config"), ("Test DRAM",), "123456")


if __name__ == "__main__":
    unittest.main()
