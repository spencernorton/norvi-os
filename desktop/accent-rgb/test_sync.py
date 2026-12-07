import json
import os
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

from sync import (
    CKB_NEXT,
    DIRECT,
    STATIC,
    AccentLighting,
    Controller,
    accent_hex,
    apply_color,
    apply_targets,
    keyboard_color,
    load_preferences,
    model_key,
    parse_devices,
    scan_controllers,
)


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
            lighting = AccentLighting(config, config / "input")
            lighting.bus = Mock()
            lighting.color = "9141AC"
            self.assertEqual(lighting.desired(), ((("Test DRAM", STATIC),), "9141AC", 100))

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
            self.assertEqual(lighting.desired(), ((("Test DRAM", STATIC),), "9141AC", 50))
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
        self.assertEqual(parse_devices(listing), {
            "Test DRAM": Controller("DRAM", 2, STATIC),
            "Example Graphics Pro": Controller("GPU", 1, DIRECT),
            "Example Pump": Controller("Cooler", 1, STATIC),
        })

    def test_native_driver_wins_even_if_openrgb_uses_a_different_model_label(self):
        listing = """
0: Example illuminated keyboard
  Type:           Keyboard
  Serial:         test-serial
  Modes: Direct
1: Example RGB PRO
  Type:           Keyboard
  Modes: Static
2: Example Graphics
  Type:           GPU
  Modes: Direct Static
"""
        self.assertEqual(
            parse_devices(listing, {model_key("Example RGB PRO Mechanical Gaming Keyboard")}, {"test-serial"}),
            {"Example Graphics": Controller("GPU", 1, STATIC)},
        )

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


class CkbTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.name = "Example RGB Keyboard"
        self.port = self.root / "ckb12"
        self.port.mkdir()
        (self.port / "model").write_text(self.name)
        (self.port / "features").write_text("vendor model rgb bind")
        os.mkfifo(self.port / "cmd")

    def test_discovers_a_keyboard_without_openrgb(self):
        monochrome = self.root / "ckb2"
        monochrome.mkdir()
        (monochrome / "model").write_text("Example monochrome keyboard")
        (monochrome / "features").write_text("vendor model mono")
        os.mkfifo(monochrome / "cmd")
        controller = Controller("Keyboard", 1, CKB_NEXT)
        self.assertEqual(scan_controllers(None, self.root, self.root), ({self.name: controller}, True))
        with patch("sync.shutil.which", return_value=None), patch("sync.discover_devices", side_effect=RuntimeError("unavailable")):
            with self.assertLogs("norvi-accent-rgb", "WARNING"):
                self.assertEqual(scan_controllers("openrgb", self.root, self.root), ({self.name: controller}, False))
            service = AccentLighting(self.root, self.root)
            service.bus = Mock()
            self.assertTrue(service.snapshot().unpack()[3])
            service.configure(0, True, 100, [self.name])
            self.assertEqual(load_preferences(self.root)["routes"], {self.name: CKB_NEXT})

    def test_partial_scan_keeps_saved_openrgb_targets(self):
        controller = Controller("Keyboard", 1, CKB_NEXT)
        service = AccentLighting(self.root, self.root)
        service.bus = Mock()
        service.color = "9141AC"
        service.preferences.update(devices=["Test DRAM"], enabled=True)
        with patch.object(service, "schedule"):
            service.scan_finished(({self.name: controller}, False), None)
        self.assertEqual(service.desired(), ((("Test DRAM", STATIC),), "9141AC", 100))

    def test_routes_static_direct_and_keyboard_in_one_update(self):
        fd = os.open(self.port / "cmd", os.O_RDONLY | os.O_NONBLOCK)
        self.addCleanup(os.close, fd)
        routes = ((self.name, CKB_NEXT), ("Test DRAM", STATIC), ("Test GPU", DIRECT))
        with patch("sync.openrgb_run", return_value=subprocess.CompletedProcess([], 0, "")) as run:
            self.assertEqual(apply_targets("openrgb", self.root, self.root, routes, "9141AC", 100), 3)
        self.assertEqual(os.read(fd, 256), b"active\nrgb AF1EFF\n")
        self.assertEqual(run.call_args.args[0][-12:], [
            "--device", "Test DRAM", "--mode", "Static", "--color", "9141AC",
            "--device", "Test GPU", "--mode", "Direct", "--color", "9141AC",
        ])
        self.assertEqual(keyboard_color("9141AC", 50), "580F80")

    def test_closed_command_pipe_is_reported_without_blocking(self):
        with self.assertRaises(RuntimeError):
            apply_targets(None, self.root, self.root, ((self.name, CKB_NEXT),), "9141AC", 100)


if __name__ == "__main__":
    unittest.main()
