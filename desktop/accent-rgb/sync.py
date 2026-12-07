#!/usr/bin/env python3
"""Follow the desktop accent and send it to selected OpenRGB controllers."""

import json
import logging
import os
import shutil
import subprocess
import sys
from pathlib import Path

import gi

gi.require_version("Gio", "2.0")
from gi.repository import Gio, GLib  # noqa: E402

PORTAL = "org.freedesktop.portal.Desktop"
PORTAL_PATH = "/org/freedesktop/portal/desktop"
SETTINGS = "org.freedesktop.portal.Settings"
APPEARANCE = "org.freedesktop.appearance"
ACCENT = "accent-color"
LOGIN = "org.freedesktop.login1"
LOG = logging.getLogger("norvi-accent-rgb")


def accent_hex(rgb):
    if (
        isinstance(rgb, tuple)
        and len(rgb) == 3
        and all(isinstance(channel, float) and 0.0 <= channel <= 1.0 for channel in rgb)
    ):
        return "".join(f"{round(channel * 255):02X}" for channel in rgb)
    return None


def load_targets(config):
    settings = json.loads((config / "targets.json").read_text(encoding="utf-8"))
    devices = settings["devices"]
    # OpenRGB interprets a leading number as a changing device index.
    if not isinstance(devices, list) or not devices or any(
        not isinstance(name, str)
        or len(name) < 3
        or name != name.strip()
        or name[0] in "+-0123456789"
        or not name.isprintable()
        for name in devices
    ):
        raise ValueError("devices must contain OpenRGB display names")
    if not (config / "openrgb/OpenRGB.json").is_file():
        raise ValueError("an OpenRGB configuration is required in the openrgb subdirectory")
    executable = shutil.which(settings.get("openrgb", "openrgb"))
    if not executable:
        raise ValueError("OpenRGB executable unavailable")
    return executable, tuple(dict.fromkeys(devices))


def apply_color(executable, config, devices, color):
    command = [executable, "--noautoconnect", "--config", str(config), "--loglevel", "error"]
    pending = list(devices)
    while pending:
        args = command.copy()
        for name in pending:
            args.extend(["--device", name, "--mode", "Static", "--color", color])
        result = subprocess.run(
            args,
            env={**os.environ, "QT_QPA_PLATFORM": "offscreen", "LC_ALL": "C"},
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            encoding="utf-8",
            errors="replace",
            timeout=12,
            check=False,
        )
        lines = result.stdout.splitlines()
        missing = next(
            (name for name in pending if f'Error: Cannot find device "{name}"' in lines),
            None,
        )
        if missing:
            # OpenRGB rejects a missing selector before applying any colors.
            LOG.warning("OpenRGB device unavailable: %s", missing)
            pending.remove(missing)
            continue
        if result.returncode or any(line.startswith("Error:") for line in lines):
            raise RuntimeError(result.stdout.strip() or f"OpenRGB exited {result.returncode}")
        LOG.info("Sent #%s to %s", color, ", ".join(pending))
        return True
    return False


class AccentSync:
    def __init__(self, executable, config, devices):
        self.executable = executable
        self.config = config
        self.devices = devices
        self.desired = None
        self.applied = None
        self.timer = 0

    def read_accent(self, bus, _name, _owner):
        try:
            result = bus.call_sync(
                PORTAL,
                PORTAL_PATH,
                SETTINGS,
                "ReadOne",
                GLib.Variant("(ss)", (APPEARANCE, ACCENT)),
                GLib.VariantType.new("(v)"),
                Gio.DBusCallFlags.NONE,
                3000,
                None,
            )
        except GLib.Error as error:
            LOG.warning("Could not read desktop accent: %s", error.message)
            return
        self.set_accent(result.unpack()[0])

    def setting_changed(self, _bus, _sender, _path, _interface, _signal, parameters):
        namespace, key, value = parameters.unpack()
        if namespace == APPEARANCE and key == ACCENT:
            self.set_accent(value)

    def set_accent(self, value):
        color = accent_hex(value)
        if color != self.desired:
            self.desired = color
            self.schedule(180)

    def sleep_changed(self, _bus, _sender, _path, _interface, _signal, parameters):
        if parameters.unpack() == (False,):
            self.applied = None
            self.schedule(1000)

    def schedule(self, delay_ms):
        if self.timer:
            GLib.source_remove(self.timer)
            self.timer = 0
        if self.desired is not None and self.desired != self.applied:
            self.timer = GLib.timeout_add(delay_ms, self.apply)

    def apply(self, retry=True):
        self.timer = 0
        try:
            if apply_color(self.executable, self.config, self.devices, self.desired):
                self.applied = self.desired
        except (OSError, subprocess.TimeoutExpired, RuntimeError) as error:
            self.applied = None
            LOG.warning("Could not sync desktop accent: %s", error)
            if retry:
                self.timer = GLib.timeout_add(2000, self.apply, False)
        return GLib.SOURCE_REMOVE

    def run(self):
        session = Gio.bus_get_sync(Gio.BusType.SESSION, None)
        session.signal_subscribe(
            PORTAL, SETTINGS, "SettingChanged", PORTAL_PATH, APPEARANCE,
            Gio.DBusSignalFlags.NONE, self.setting_changed,
        )
        Gio.bus_watch_name_on_connection(
            session, PORTAL, Gio.BusNameWatcherFlags.AUTO_START, self.read_accent, None,
        )
        system = Gio.bus_get_sync(Gio.BusType.SYSTEM, None)
        system.signal_subscribe(
            LOGIN, LOGIN + ".Manager", "PrepareForSleep", "/org/freedesktop/login1", None,
            Gio.DBusSignalFlags.NONE, self.sleep_changed,
        )
        GLib.MainLoop().run()


def main():
    logging.basicConfig(level=logging.INFO, format="%(levelname)s: %(message)s")
    config = Path(os.environ.get("XDG_CONFIG_HOME") or Path.home() / ".config") / "norvi-accent-rgb"
    try:
        executable, devices = load_targets(config)
        AccentSync(executable, config / "openrgb", devices).run()
    except (OSError, KeyError, TypeError, ValueError, GLib.Error) as error:
        LOG.error("%s", error)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
