# SPDX-License-Identifier: GPL-2.0-or-later
"""Display-only session status contract. Uses no live profiles, clients or approvals."""

from contextlib import closing
import os
from pathlib import Path
import sqlite3
import sys
import tempfile
import time
from types import SimpleNamespace as Data
import unittest
from unittest.mock import patch

from gi.repository import GLib

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "native"))
import ai_access as live  # noqa: E402


def turn(**kwargs):
    values = dict(
        state="working",
        provider="openai",
        started=123.9,
        pid=5,
        question=False,
        tool=False,
        waiting=False,
        native_id="hidden",
        work_id="private",
    )
    return Data(**(values | kwargs))


class Activity(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.home = Path(tmp.name)
        self.proc = self.home / "proc"
        self.proc.mkdir()

    def snapshot(self, views, count, clients=(0, 0)):
        with (
            patch.object(
                live, "helios", return_value=live.summaries(views, count, {5: 12})
            ),
            patch.object(live, "terminals", return_value=clients),
        ):
            report = live.snapshot(self.home)
        return GLib.Variant.parse(
            GLib.VariantType.new("(utubuua(uutt))"), report, None, None
        ).unpack()

    def test_distinct_turns_and_numeric_data_only(self):
        rows = {
            "sensitive": turn(tool=True),
            "title": turn(question=True, tool=True, started=193),
            "id": turn(waiting=True, provider="do not display"),
            "name": turn(provider="google"),
        }
        version, stamp, status, visible, codex, claude, turns = self.snapshot(
            rows, 4, (2, 1)
        )
        self.assertEqual(
            (version, status, visible, codex, claude), (1, live.READY, True, 2, 1)
        )
        self.assertGreater(stamp, 0)
        self.assertEqual(
            turns, [(0, 2, 193, 12), (0, 1, 123, 12), (2, 0, 123, 12), (6, 3, 123, 12)]
        )

    def test_reserved_missing_completed_and_recovery(self):
        rows = {1: turn(), 2: turn(state="reserved"), 3: turn(state="completed")}
        self.assertEqual(
            self.snapshot(rows, 4)[2:], (live.PARTIAL, True, 0, 0, [(0, 0, 123, 12)])
        )
        self.assertEqual(self.snapshot({}, 1)[2:], (live.PARTIAL, True, 0, 0, []))
        self.assertEqual(self.snapshot({}, 0)[2:], (live.READY, True, 0, 0, []))
        self.assertEqual(self.snapshot({}, live.LIMIT)[2], live.PARTIAL)
        with self.assertRaises(ValueError):
            live.summaries({}, live.LIMIT + 1, {})

    def test_source_failures_are_independent(self):
        with (
            patch.object(live, "helios", side_effect=sqlite3.OperationalError()),
            patch.object(live, "terminals", return_value=(1, 2)),
        ):
            self.assertTrue(live.snapshot(self.home).endswith(", 0, true, 1, 2, [])"))
        with (
            patch.object(live, "helios", return_value=(live.READY, [])),
            patch.object(live, "terminals", side_effect=PermissionError()),
        ):
            self.assertTrue(live.snapshot(self.home).endswith(", 1, false, 0, 0, [])"))

    def test_read_only_store(self):
        path = self.home / "work.db"
        reader = live.ActivityReader(
            Data(_SELECT="SELECT a.pid FROM execution_attempts a")
        )
        with self.assertRaises(FileNotFoundError):
            reader.read_rows(path, ())
        self.assertFalse(path.exists())
        with closing(sqlite3.connect(path)) as db:
            db.execute(
                "CREATE TABLE execution_attempts (attempt_id,work_id,pid,status,started_at)"
            )
            db.commit()
        path.chmod(0o600)
        before = path.read_bytes()
        self.assertEqual(reader.read_rows(path, ()), [])
        self.assertEqual(reader.count, 0)
        self.assertEqual(path.read_bytes(), before)
        self.assertFalse(list(self.home.glob("work.db-*")))
        with closing(sqlite3.connect(path)) as db:
            db.execute("PRAGMA journal_mode=WAL")
            db.executemany(
                "INSERT INTO execution_attempts VALUES (?,?,?,?,?)",
                [
                    ("1", "a", 5, "running", 10),
                    ("2", "a", 5, "completed", 15),
                    ("3", "b", 5, "running", 13),
                ],
            )
            db.commit()
            self.assertEqual(reader.read_rows(path, ()), [])
            self.assertEqual(reader.count, 1)
            report = self.home / "activity-5.json"
            report.touch(mode=0o600)
            report.write_text(f"[{time.monotonic() - 10}, {{}}]")
            self.assertEqual(reader.read_rows(path, ()), [])
            report.write_text(f"[{time.monotonic()}, {{}}]")
            self.assertEqual(len(reader.read_rows(path, ())), 1)
            self.assertEqual(reader.count, 1)
            db.close()
            self.assertFalse(list(self.home.glob("work.db-*")))
            self.assertEqual(len(reader.read_rows(path, ())), 1)
        with closing(sqlite3.connect(path)) as db:
            db.execute("UPDATE execution_attempts SET status='completed'")
            db.commit()
            self.assertEqual(reader.read_rows(path, ()), [])
            self.assertEqual(reader.count, 0)

    def test_unusable_timestamp(self):
        report = self.home / "activity-31.json"
        report.touch(mode=0o600)
        for body in ("", "[not a stamp, {}]", "[1e70, {}]", "[NaN, {}]"):
            report.write_text(body)
            self.assertIsNone(live.report_stamp(self.home, 31))

    def test_private_profile_required(self):
        path = self.home / "work"
        path.mkdir(mode=0o700)
        live.private(path, True)
        alias = self.home / "alias"
        alias.symlink_to(path)
        with self.assertRaises(ValueError):
            live.private(alias, True)
        path.chmod(0o755)
        with self.assertRaises(ValueError):
            live.private(path, True)

    def add_process(self, n, path, tty=1, state="S"):
        p = self.proc / str(n)
        p.mkdir()
        (p / "stat").write_text(
            f"{n} (test ) name) {state} 2 3 4 {tty} " + "0 " * 14 + "3256"
        )
        (p / "exe").symlink_to(path)
        return p

    def test_only_supported_tty_clients(self):
        self.add_process(1, self.home / ".local/share/claude/versions/2.1.353")
        self.add_process(
            2,
            self.home
            / ".local/lib/node_modules/@openai/codex/node_modules/@openai/codex-linux-x64/vendor/x86_64-unknown-linux-musl/bin/codex",
        )
        self.add_process(3, "/usr/bin/claude", tty=0)
        self.add_process(4, "/usr/bin/codex", state="Z")
        self.add_process(5, "/somewhere/codex")
        self.add_process(6, "/usr/bin/example")
        self.assertEqual(live.terminals(self.home, self.proc), [1, 1])
        with patch.object(live.os, "getuid", return_value=os.getuid() + 1):
            self.assertEqual(live.terminals(self.home, self.proc), [0, 0])

    def test_process_exit_and_pid_replacement(self):
        p = self.add_process(1, "/usr/bin/claude")
        with patch.object(live, "terminal_identity", side_effect=[(123, 1), (456, 1)]):
            self.assertEqual(live.terminals(self.home, self.proc), [0, 0])
        (p / "exe").unlink()
        self.assertEqual(live.terminals(self.home, self.proc), [0, 0])
