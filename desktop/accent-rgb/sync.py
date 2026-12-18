#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Follow the desktop accent and control selected hardware lighting."""

import json
import logging
import os
import re
import shlex
import shutil
import stat
import subprocess
import sys
import tempfile
import threading
from dataclasses import dataclass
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
CKB_ROOT = Path("/dev/input")
CKB_NEXT = "ckb-next"
STATIC = "Static"
DIRECT = "Direct"


@dataclass(frozen=True)
class Controller:
    kind: str
    count: int
    route: str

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
        raise ValueError("Lighting devices must use controller names")
    routes = preferences.get("routes", {})
    if not isinstance(routes, dict) or any(
        not valid_name(name) or route not in (STATIC, DIRECT, CKB_NEXT)
        for name, route in routes.items()
    ):
        raise ValueError("Invalid lighting device routes")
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


def model_key(name):
    name = re.sub(r"\b(mechanical|gaming|keyboard|mouse)\b", "", name.casefold())
    return "".join(character for character in name if character.isalnum())


def ckb_devices(root):
    devices = {}
    for node in root.glob("ckb*"):
        if not re.fullmatch(r"ckb[1-9][0-9]*", node.name):
            continue
        try:
            name = (node / "model").read_text(encoding="utf-8").strip()
            capabilities = (node / "features").read_text(encoding="utf-8").split()
            command = node / "cmd"
            if (
                valid_name(name)
                and "rgb" in capabilities[2:]
                and stat.S_ISFIFO(command.lstat().st_mode)
                and os.access(command, os.W_OK)
            ):
                devices.setdefault(name, []).append(node)
        except (OSError, UnicodeError):
            continue
    return devices


def ckb_controllers(devices):
    controllers = {}
    for name, nodes in devices.items():
        kind = next((kind for kind in ("Keyboard", "Mouse") if kind.casefold() in name.casefold()), "Peripheral")
        controllers[name] = Controller(kind, len(nodes), CKB_NEXT)
    return controllers


def ckb_serials(devices):
    serials = set()
    for nodes in devices.values():
        for node in nodes:
            try:
                serial = (node / "serial").read_text(encoding="utf-8").strip().casefold()
            except (OSError, UnicodeError):
                continue
            if serial and serial.strip("0"):
                serials.add(serial)
    return serials


def parse_devices(output, native_models=(), native_serials=()):
    devices = {}
    for block in re.split(r"(?m)^[0-9]+: ", output)[1:]:
        name, _, details = block.partition("\n")
        if not valid_name(name):
            continue
        kind = re.search(r"(?m)^  Type:[ \t]+([^\n]+)", details)
        modes = re.search(r"(?m)^  Modes:[ \t]*(.*)", details)
        serial = re.search(r"(?m)^  Serial:[ \t]+([^\n]+)", details)
        try:
            offered = {mode.strip("[]").title() for mode in shlex.split(modes[1])} if modes else set()
        except ValueError:
            offered = set()
        claimed = model_key(name) in native_models or bool(
            serial and serial[1].strip().casefold() in native_serials
        )
        routes = set() if claimed else offered & {STATIC, DIRECT}
        devices.setdefault(name.casefold(), []).append((name, kind[1].strip() if kind else "", routes))
    # OpenRGB matches a selector as a substring. Offer only unambiguous
    # sources, while grouping identical controllers such as paired DIMMs.
    selected = {}
    for key, matches in devices.items():
        if any(key != other and key in other for other in devices):
            continue
        common = set.intersection(*(match[2] for match in matches))
        if common:
            name, kind, _ = matches[0]
            selected[name] = Controller(kind, len(matches), STATIC if STATIC in common else DIRECT)
    return selected


def discover_devices(executable, config, keyboards=None):
    config.mkdir(mode=0o700, parents=True, exist_ok=True)
    help_output = openrgb_run([executable, "--help"])
    openrgb_check(help_output)
    option = "--list-detailed" if "--list-detailed" in help_output.stdout else "--list-devices"
    result = openrgb_run(
        [executable, "--noautoconnect", "--config", str(config), "--loglevel", "error", option],
        timeout=20,
    )
    openrgb_check(result)
    keyboards = keyboards or {}
    return parse_devices(result.stdout, {model_key(name) for name in keyboards}, ckb_serials(keyboards))


def scan_controllers(executable, config, ckb_root):
    keyboards = ckb_devices(ckb_root)
    controllers = ckb_controllers(keyboards)
    if executable:
        try:
            remote = discover_devices(executable, config, keyboards)
        except (OSError, subprocess.TimeoutExpired, RuntimeError) as error:
            if not controllers:
                raise
            LOG.warning("OpenRGB scan: %s", error)
            return controllers, False
        else:
            controllers = {**remote, **controllers}
    return controllers, True


def apply_color(executable, config, devices, color, modes=None):
    config.mkdir(mode=0o700, parents=True, exist_ok=True)
    command = [executable, "--noautoconnect", "--config", str(config), "--loglevel", "error"]
    pending = list(devices)
    while pending:
        args = command.copy()
        for name in pending:
            args.extend(["--device", name, "--mode", (modes or {}).get(name, STATIC), "--color", color])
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


def scaled_color(color, brightness):
    channels = bytes.fromhex(color)
    return bytes(round(channel * brightness / 100) for channel in channels).hex().upper()


def keyboard_color(color, brightness):
    # ckb-next takes linear PWM values. Preserve the accent's proportions
    # while using the brightest channel to set the selected brightness.
    linear = tuple((channel / 255) ** 2.2 for channel in bytes.fromhex(color))
    peak = max(linear)
    if peak == 0:
        return "000000"
    return bytes(round(channel / peak * 255 * brightness / 100) for channel in linear).hex().upper()


def write_keyboard(node, color):
    fd = os.open(node / "cmd", os.O_WRONLY | os.O_NONBLOCK | os.O_NOFOLLOW)
    try:
        if not stat.S_ISFIFO(os.fstat(fd).st_mode):
            raise OSError("Expected a ckb-next command pipe")
        packet = f"active\nrgb {color}\n".encode("ascii")
        if os.write(fd, packet) != len(packet):
            raise OSError("Incomplete ckb-next command")
    finally:
        os.close(fd)


def apply_targets(executable, config, ckb_root, routes, color, brightness):
    keyboards = {name for name, route in routes if route == CKB_NEXT}
    modes = {name: route for name, route in routes if route != CKB_NEXT}
    failures = []
    applied = 0
    if keyboards:
        inventory = ckb_devices(ckb_root)
        pwm = keyboard_color(color, brightness)
        for name in sorted(keyboards):
            nodes = inventory.get(name, ())
            try:
                for node in nodes:
                    write_keyboard(node, pwm)
            except OSError as error:
                failures.append(error)
            else:
                if nodes:
                    applied += 1
                    LOG.info("Sent #%s to %s via ckb-next", pwm, name)
    if executable and modes:
        try:
            applied += apply_color(executable, config, tuple(modes), scaled_color(color, brightness), modes)
        except (OSError, subprocess.TimeoutExpired, RuntimeError) as error:
            failures.append(error)
    if failures:
        if applied == 0:
            raise RuntimeError(str(failures[0]))
        for error in failures:
            LOG.warning("Could not update a lighting controller: %s", error)
    return applied


class AccentLighting:
    def __init__(self, config, ckb_root=CKB_ROOT):
        self.config = config
        self.openrgb_config = config / "openrgb"
        self.preferences = load_preferences(config)
        self.ckb_root = ckb_root
        self.startup_controllers = ckb_controllers(ckb_devices(ckb_root))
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

    @property
    def inventory(self):
        return self.startup_controllers if self.discovered is None else self.discovered

    @property
    def available(self):
        return bool(self.executable or self.inventory or (self.ckb_root / "ckb0").is_dir())

    def route_for(self, name):
        device = self.inventory.get(name)
        return device.route if device else self.preferences.get("routes", {}).get(name, STATIC)

    def snapshot(self):
        selected = set(self.preferences["devices"])
        devices = []
        for name in sorted(selected | self.inventory.keys(), key=str.casefold):
            controller = self.inventory.get(name, Controller("", 0, STATIC))
            devices.append((name, controller.kind, controller.count, name in selected))
        return GLib.Variant(STATE, (
            self.revision, self.preferences["enabled"], self.preferences["brightness"],
            self.available, self.scanning, devices, self.status,
        ))

    def changed(self):
        self.bus.emit_signal(None, PATH, SERVICE, "Changed", self.snapshot())

    def configure(self, revision, enabled, brightness, devices):
        if revision != self.revision:
            raise ValueError("Lighting settings changed. Try again.")
        if not 10 <= brightness <= 100 or len(devices) > 128:
            raise ValueError("Invalid brightness or device count")
        devices = sorted(set(devices), key=str.casefold)
        known = set(self.preferences["devices"]) | self.inventory.keys()
        if not set(devices) <= known or (enabled and (not devices or not self.available)):
            raise ValueError("Select an available lighting device first")
        routes = {name: self.route_for(name) for name in devices}
        next_prefs = dict(self.preferences, enabled=enabled, brightness=brightness, devices=devices, routes=routes)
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
                if not self.available:
                    raise ValueError("No lighting driver is available")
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
        if not (self.preferences["enabled"] and self.color and self.available):
            return None
        devices = self.preferences["devices"]
        if self.discovered is not None:
            devices = [name for name in devices if name in self.inventory]
        if not devices:
            return None
        routes = tuple((name, self.route_for(name)) for name in devices)
        return routes, self.color, self.preferences["brightness"]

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
                LOG.warning("Lighting operation failed: %s", error)
            finish(result, error)
            return GLib.SOURCE_REMOVE

        threading.Thread(target=worker, daemon=True).start()

    def start_scan(self):
        executable = self.executable
        self.run_job(
            lambda: scan_controllers(executable, self.openrgb_config, self.ckb_root),
            self.scan_finished,
        )

    def scan_finished(self, result, error):
        self.scanning = False
        if error:
            self.status = "scan-failed"
        else:
            devices, complete = result
            if complete:
                self.discovered = devices
                self.status = "" if devices else "no-devices"
            else:
                self.startup_controllers = devices
                if self.discovered is not None:
                    self.discovered = {
                        name: device for name, device in self.discovered.items()
                        if device.route != CKB_NEXT
                    } | devices
                self.status = "scan-failed"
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
            lambda: apply_targets(executable, self.openrgb_config, self.ckb_root, *attempt),
            lambda count, error: self.apply_finished(attempt, count, error),
        )
        return GLib.SOURCE_REMOVE

    def apply_finished(self, attempt, count, error):
        delay = 180
        if self.desired() == attempt:
            missing = count is not None and count < len(self.preferences["devices"])
            self.status = "apply-failed" if error else "device-unavailable" if missing else ""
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
