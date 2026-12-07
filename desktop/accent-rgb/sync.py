#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Follow the desktop accent and control selected OpenRGB lighting."""

import json
import logging
import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading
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
SERVICE = "tech.norvi.AccentLighting1"
PATH = "/tech/norvi/AccentLighting1"
STATE = "(ububba(ssub)s)"
LOG = logging.getLogger("norvi-accent-rgb")

STATE_ARGS = ("u", "b", "u", "b", "b", "a(ssub)", "s")
OUT = "".join(f'<arg type="{kind}" direction="out"/>' for kind in STATE_ARGS)
SIGNAL = "".join(f'<arg type="{kind}"/>' for kind in STATE_ARGS)
INTROSPECTION = f"""
<node><interface name="{SERVICE}">
  <method name="GetState">{OUT}</method>
  <method name="Configure">
    <arg name="revision" type="u" direction="in"/>
    <arg name="enabled" type="b" direction="in"/>
    <arg name="brightness" type="u" direction="in"/>
    <arg name="devices" type="as" direction="in"/>
    {OUT}
  </method>
  <method name="Scan">{OUT}</method>
  <signal name="Changed">{SIGNAL}</signal>
</interface></node>
"""


def accent_hex(rgb):
    if (
        isinstance(rgb, tuple)
        and len(rgb) == 3
        and all(isinstance(channel, float) and 0.0 <= channel <= 1.0 for channel in rgb)
    ):
        return "".join(f"{round(channel * 255):02X}" for channel in rgb)
    return None


def valid_name(name):
    # A numeric prefix selects a changing device index in OpenRGB.
    return (
        isinstance(name, str)
        and 3 <= len(name) <= 256
        and name == name.strip()
        and name[0] not in "+-0123456789"
        and name.isprintable()
    )


def load_preferences(config):
    path = config / "targets.json"
    try:
        preferences = json.loads(path.read_text(encoding="utf-8"))
    except FileNotFoundError:
        preferences = {}
    if not isinstance(preferences, dict):
        raise ValueError("Lighting preferences must be a JSON object")
    devices = preferences.setdefault("devices", [])
    if not isinstance(devices, list) or not all(map(valid_name, devices)):
        raise ValueError("Lighting devices must use OpenRGB controller names")
    # Prior versions only ran after an explicit setup with a device list.
    enabled = preferences.setdefault("enabled", bool(devices))
    brightness = preferences.setdefault("brightness", 100)
    if type(enabled) is not bool or type(brightness) is not int or not 10 <= brightness <= 100:
        raise ValueError("Invalid lighting switch or brightness")
    if not isinstance(preferences.get("openrgb", "openrgb"), str):
        raise ValueError("OpenRGB executable must be a path or command name")
    return preferences


def save_preferences(config, preferences):
    config.mkdir(mode=0o700, parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(mode="w", encoding="utf-8", dir=config, delete=False) as out:
        temporary = Path(out.name)
        try:
            json.dump(preferences, out, indent=2)
            out.write("\n")
            out.close()
            temporary.replace(config / "targets.json")
        finally:
            temporary.unlink(missing_ok=True)


def openrgb_run(args, timeout=12):
    return subprocess.run(
        args,
        env={**os.environ, "QT_QPA_PLATFORM": "offscreen", "LC_ALL": "C"},
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        encoding="utf-8",
        errors="replace",
        timeout=timeout,
        check=False,
    )


def openrgb_check(result):
    if result.returncode or any(line.startswith("Error:") for line in result.stdout.splitlines()):
        raise RuntimeError(result.stdout.strip() or f"OpenRGB exited {result.returncode}")


def parse_devices(output):
    devices = {}
    for block in re.split(r"(?m)^[0-9]+: ", output)[1:]:
        name, _, details = block.partition("\n")
        if not valid_name(name):
            continue
        kind = re.search(r"(?m)^  Type:[ \t]+([^\n]+)", details)
        modes = re.search(r"(?m)^  Modes:[ \t]*(.*)", details)
        has_static = bool(modes and re.search(r"(?i)(?:^|[\s\[])static(?:$|[\s\]])", modes[1]))
        devices.setdefault(name.casefold(), []).append((name, kind[1].strip() if kind else "", has_static))
    # OpenRGB matches a selector as a substring. Offer only unambiguous
    # sources, while grouping identical controllers such as paired DIMMs.
    return {
        matches[0][0]: (matches[0][1], len(matches))
        for key, matches in devices.items()
        if all(match[2] for match in matches)
        and not any(key != other and key in other for other in devices)
    }


def discover_devices(executable, config):
    config.mkdir(mode=0o700, parents=True, exist_ok=True)
    help_output = openrgb_run([executable, "--help"])
    openrgb_check(help_output)
    option = "--list-detailed" if "--list-detailed" in help_output.stdout else "--list-devices"
    result = openrgb_run(
        [executable, "--noautoconnect", "--config", str(config), "--loglevel", "error", option],
        timeout=20,
    )
    openrgb_check(result)
    return parse_devices(result.stdout)


def apply_color(executable, config, devices, color):
    config.mkdir(mode=0o700, parents=True, exist_ok=True)
    command = [executable, "--noautoconnect", "--config", str(config), "--loglevel", "error"]
    pending = list(devices)
    while pending:
        args = command.copy()
        for name in pending:
            args.extend(["--device", name, "--mode", "Static", "--color", color])
        result = openrgb_run(args)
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
        openrgb_check(result)
        LOG.info("Sent #%s to %s", color, ", ".join(pending))
        return len(pending)
    return 0


class AccentLighting:
    def __init__(self, config):
        self.config = config
        self.openrgb_config = config / "openrgb"
        self.preferences = load_preferences(config)
        self.revision = 0
        self.discovered = None
        self.scanning = False
        self.busy = False
        self.status = ""
        self.color = None
        self.last_attempt = None
        self.retry = None
        self.timer = 0
        self.bus = None
        self.loop = GLib.MainLoop()

    @property
    def executable(self):
        return shutil.which(self.preferences.get("openrgb", "openrgb"))

    def snapshot(self):
        selected = set(self.preferences["devices"])
        inventory = self.discovered or {}
        devices = [
            (name, *inventory.get(name, ("", 0)), name in selected)
            for name in sorted(selected | inventory.keys(), key=str.casefold)
        ]
        return GLib.Variant(STATE, (
            self.revision, self.preferences["enabled"], self.preferences["brightness"],
            self.executable is not None, self.scanning, devices, self.status,
        ))

    def changed(self):
        self.bus.emit_signal(None, PATH, SERVICE, "Changed", self.snapshot())

    def configure(self, revision, enabled, brightness, devices):
        if revision != self.revision:
            raise ValueError("Lighting settings changed. Try again.")
        if not 10 <= brightness <= 100 or len(devices) > 128:
            raise ValueError("Invalid brightness or device count")
        devices = sorted(set(devices), key=str.casefold)
        known = set(self.preferences["devices"]) | (self.discovered or {}).keys()
        if not set(devices) <= known or (enabled and (not devices or not self.executable)):
            raise ValueError("Select an available lighting device first")
        next_prefs = dict(self.preferences, enabled=enabled, brightness=brightness, devices=devices)
        if next_prefs != self.preferences:
            save_preferences(self.config, next_prefs)
            self.preferences = next_prefs
            self.revision += 1
            self.last_attempt = self.retry = None
            self.status = ""
            self.schedule()
            self.changed()

    def method_call(self, _bus, _sender, _path, _interface, method, arguments, invocation):
        try:
            if method == "Configure":
                self.configure(*arguments.unpack())
            elif method == "Scan" and not self.scanning:
                if not self.executable:
                    raise ValueError("OpenRGB is unavailable")
                self.scanning = True
                self.status = ""
                if not self.busy:
                    self.start_scan()
                self.changed()
            invocation.return_value(self.snapshot())
        except (OSError, ValueError) as error:
            invocation.return_dbus_error(SERVICE + ".Failed", str(error))

    def read_accent(self, bus, _name, _owner, method="ReadOne"):
        bus.call(
            PORTAL, PORTAL_PATH, SETTINGS, method, GLib.Variant("(ss)", (APPEARANCE, ACCENT)),
            GLib.VariantType.new("(v)"), Gio.DBusCallFlags.NONE, 3000, None, self.accent_read, method,
        )

    def accent_read(self, bus, task, method):
        try:
            self.set_accent(bus.call_finish(task).unpack()[0])
        except GLib.Error as error:
            if method == "ReadOne" and error.matches(Gio.dbus_error_quark(), Gio.DBusError.UNKNOWN_METHOD):
                self.read_accent(bus, None, None, method="Read")
                return
            LOG.warning("Could not read desktop accent: %s", error.message)

    def setting_changed(self, _bus, _sender, _path, _interface, _signal, parameters):
        namespace, key, value = parameters.unpack()
        if namespace == APPEARANCE and key == ACCENT:
            self.set_accent(value)

    def set_accent(self, value):
        color = accent_hex(value)
        if color != self.color:
            self.color = color
            self.schedule()

    def sleep_changed(self, _bus, _sender, _path, _interface, _signal, parameters):
        if parameters.unpack() == (False,):
            self.last_attempt = self.retry = None
            self.schedule(1000)

    def desired(self):
        if not (self.preferences["enabled"] and self.color and self.executable):
            return None
        devices = self.preferences["devices"]
        if self.discovered is not None:
            devices = [name for name in devices if name in self.discovered]
        if not devices:
            return None
        brightness = self.preferences["brightness"]
        color = "".join(
            f"{round(int(self.color[index:index + 2], 16) * brightness / 100):02X}"
            for index in range(0, 6, 2)
        )
        return tuple(devices), color

    def schedule(self, delay=180):
        if self.timer:
            GLib.source_remove(self.timer)
            self.timer = 0
        desired = self.desired()
        if not (self.busy or self.scanning) and desired and desired != self.last_attempt:
            self.timer = GLib.timeout_add(delay, self.apply)

    def run_job(self, call, finish):
        self.busy = True

        def worker():
            try:
                result, error = call(), None
            except (OSError, subprocess.TimeoutExpired, RuntimeError) as exc:
                result, error = None, exc
            GLib.idle_add(complete, result, error)

        def complete(result, error):
            self.busy = False
            if error:
                LOG.warning("OpenRGB: %s", error)
            finish(result, error)
            return GLib.SOURCE_REMOVE

        threading.Thread(target=worker, daemon=True).start()

    def start_scan(self):
        executable = self.executable
        self.run_job(lambda: discover_devices(executable, self.openrgb_config), self.scan_finished)

    def scan_finished(self, devices, error):
        self.scanning = False
        if error:
            self.status = "scan-failed"
        else:
            self.discovered = devices
            self.status = "" if devices else "no-devices"
            self.last_attempt = self.retry = None
        self.changed()
        self.schedule()

    def apply(self):
        self.timer = 0
        attempt = self.desired()
        if self.busy or self.scanning or attempt is None:
            return GLib.SOURCE_REMOVE
        executable = self.executable
        self.last_attempt = attempt
        self.run_job(
            lambda: apply_color(executable, self.openrgb_config, *attempt),
            lambda count, error: self.apply_finished(attempt, count, error),
        )
        return GLib.SOURCE_REMOVE

    def apply_finished(self, attempt, count, error):
        delay = 180
        if self.desired() == attempt:
            self.status = "apply-failed" if error else "device-unavailable" if count < len(attempt[0]) else ""
            if error and self.retry != attempt:
                self.retry = attempt
                self.last_attempt = None
                delay = 2000
        self.changed()
        if self.scanning:
            self.start_scan()
        else:
            self.schedule(delay)

    def run(self):
        self.bus = Gio.bus_get_sync(Gio.BusType.SESSION, None)
        interface = Gio.DBusNodeInfo.new_for_xml(INTROSPECTION)
        self.bus.register_object(PATH, interface.interfaces[0], self.method_call, None, None)
        Gio.bus_own_name_on_connection(
            self.bus, SERVICE, Gio.BusNameOwnerFlags.DO_NOT_QUEUE,
            None, lambda *_args: self.loop.quit(),
        )
        self.bus.signal_subscribe(
            PORTAL, SETTINGS, "SettingChanged", PORTAL_PATH, APPEARANCE,
            Gio.DBusSignalFlags.NONE, self.setting_changed,
        )
        Gio.bus_watch_name_on_connection(
            self.bus, PORTAL, Gio.BusNameWatcherFlags.AUTO_START, self.read_accent, None,
        )
        system = Gio.bus_get_sync(Gio.BusType.SYSTEM, None)
        system.signal_subscribe(
            LOGIN, LOGIN + ".Manager", "PrepareForSleep", "/org/freedesktop/login1", None,
            Gio.DBusSignalFlags.NONE, self.sleep_changed,
        )
        self.loop.run()


def main():
    logging.basicConfig(level=logging.INFO, format="%(levelname)s: %(message)s")
    config = Path(os.environ.get("XDG_CONFIG_HOME") or Path.home() / ".config") / "norvi-accent-rgb"
    try:
        if sys.argv[1:] == ["--session-start"]:
            prefs = load_preferences(config)
            if prefs["enabled"] and prefs["devices"]:
                bus = Gio.bus_get_sync(Gio.BusType.SESSION, None)
                bus.call_sync(SERVICE, PATH, SERVICE, "GetState", None, None, Gio.DBusCallFlags.NONE, 5000, None)
        else:
            AccentLighting(config).run()
    except (OSError, KeyError, TypeError, ValueError, GLib.Error) as error:
        LOG.error("%s", error)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
