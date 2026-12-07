import json
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

from sync import AccentLighting, accent_hex, apply_color, load_preferences, parse_devices


class AccentTests(unittest.TestCase):
    def test_portal_rgb(self):
        self.assertEqual(accent_hex((145 / 255, 65 / 255, 172 / 255)), "9141AC")
        self.assertEqual(accent_hex((0.0, 0.5, 1.0)), "0080FF")
        for invalid in ((-1.0, 0.0, 0.0), (0.0, float("nan"), 0.0), "purple"):
            self.assertIsNone(accent_hex(invalid))

    def test_legacy_preferences_toggle_and_brightness(self):
        with tempfile.TemporaryDirectory() as directory, patch("sync.shutil.which", return_value="openrgb"):
            config = Path(directory)
            (config / "targets.json").write_text(json.dumps({"devices": ["Test DRAM"]}))
            lighting = AccentLighting(config)
            lighting.bus = Mock()
            lighting.color = "9141AC"
            self.assertEqual(lighting.desired(), (("Test DRAM",), "9141AC"))

            lighting.configure(0, False, 50, ["Test DRAM"])
            self.assertIsNone(lighting.desired())
            self.assertEqual(load_preferences(config)["brightness"], 50)
            self.assertFalse(load_preferences(config)["enabled"])
            with self.assertRaisesRegex(ValueError, "changed"):
                lighting.configure(0, True, 50, ["Test DRAM"])
            with self.assertRaisesRegex(ValueError, "Select"):
                lighting.configure(1, True, 50, ["Undiscovered device"])
            with patch.object(lighting, "schedule"):
                lighting.configure(1, True, 50, ["Test DRAM"])
            self.assertEqual(lighting.desired(), (("Test DRAM",), "482056"))
            self.assertEqual(lighting.snapshot().unpack()[:5], (2, True, 50, True, False))

    def test_new_system_defaults_to_off(self):
        with tempfile.TemporaryDirectory() as directory:
            self.assertEqual(
                load_preferences(Path(directory)), {"enabled": False, "brightness": 100, "devices": []}
            )


class OpenRGBTests(unittest.TestCase):
    def test_discovery_groups_identical_dimms_and_excludes_ambiguous_targets(self):
        listing = """
0: Test DRAM
  Type:           DRAM
  Modes: Direct Off [Static] Breathing
1: Test DRAM
  Type:           DRAM
  Modes: [Direct] Static
2: Example Graphics
  Type:           GPU
  Modes: Static
3: Example Graphics Pro
  Type:           GPU
  Modes: Direct
4: Example Pump
  Type:           Cooler
  Modes: Static Direct
5: Indicator
  Modes: Off Indicator
"""
        self.assertEqual(parse_devices(listing), {"Test DRAM": ("DRAM", 2), "Example Pump": ("Cooler", 1)})

    @patch("sync.subprocess.run")
    def test_missing_controller_keeps_other_targets(self, run):
        run.side_effect = [
            subprocess.CompletedProcess([], 255, 'Error: Cannot find device "Test GPU"\n'),
            subprocess.CompletedProcess([], 0, ""),
        ]
        with tempfile.TemporaryDirectory() as config, self.assertLogs("norvi-accent-rgb", level="WARNING"):
            self.assertEqual(apply_color("openrgb", Path(config), ("Test DRAM", "Test GPU"), "123456"), 1)
        first, second = (call.args[0] for call in run.call_args_list)
        self.assertEqual(first.count("--device"), 2)
        self.assertIn("--noautoconnect", second)
        self.assertEqual(second[-6:], ["--device", "Test DRAM", "--mode", "Static", "--color", "123456"])
        self.assertEqual(run.call_args.kwargs["env"]["QT_QPA_PLATFORM"], "offscreen")

    @patch("sync.subprocess.run")
    def test_cli_error_is_detected_even_with_success_exit(self, run):
        run.return_value = subprocess.CompletedProcess([], 0, "Error: Mode unavailable")
        with tempfile.TemporaryDirectory() as config, self.assertRaisesRegex(RuntimeError, "Mode unavailable"):
            apply_color("openrgb", Path(config), ("Test DRAM",), "123456")


if __name__ == "__main__":
    unittest.main()
