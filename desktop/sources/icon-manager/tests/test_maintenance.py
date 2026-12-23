import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from PIL import Image

from icon_manager.entries import ApplicationDirectory, scan_all
from icon_manager.maintain import build_maintenance_report
from icon_manager.overrides import OverrideManager


class ArtworkUpdate(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        root = Path(folder.name)
        apps, user = root / "system", root / "user"
        apps.mkdir()
        user.mkdir()
        self.art = root / "upstream.png"
        custom = root / "custom.png"
        Image.new("RGB", (64, 64), "black").save(self.art)
        Image.new("RGB", (64, 64), "green").save(custom)
        (apps / "demo.desktop").write_text(
            "[Desktop Entry]\nName=Demo\nType=Application\n"
            f"Exec=/usr/bin/true\nIcon={self.art}\n"
        )
        dirs = [ApplicationDirectory(user, "user", True), ApplicationDirectory(apps, "system")]
        self.manager = OverrideManager(
            data_dir=root / "state", user_applications=user, application_dirs=dirs
        )
        self.record = self.manager.apply_override(scan_all(directories=dirs)[0], custom)
        self.target = Path(self.record.target_path)
        self.assertFalse(self.check()[1])
        Image.new("RGB", (64, 64), "white").save(self.art)

    def check(self):
        with patch("icon_manager.maintain.active_icon_theme", return_value="test"):
            return build_maintenance_report(manager=self.manager)

    def test_unchanged_launcher_can_follow_the_new_artwork(self):
        report, attention = self.check()
        self.assertFalse(attention, report)
        self.assertEqual(len(report["icons_followed"]), 1)
        self.assertFalse(self.target.exists())

    def test_edit_between_check_and_reset_keeps_the_custom_icon(self):
        reset = self.manager.reset_override
        edited = self.target.read_bytes() + b"Comment=Changed during update\n"

        def save_then_reset(*args, **kwargs):
            self.target.write_bytes(edited)
            return reset(*args, **kwargs)

        with patch.object(self.manager, "reset_override", save_then_reset):
            report, attention = self.check()
        self.assertTrue(attention, report)
        self.assertFalse(report["failed"])
        self.assertEqual(report["needs_review"][0]["code"], "icon_upstream_changed")
        self.assertEqual(self.target.read_bytes(), edited)
        self.assertEqual(self.manager.store.load().records[self.record.desktop_id], self.record)
