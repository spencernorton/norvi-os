#!/usr/bin/python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check Quick Access in a headless GNOME Shell on computers with different hardware.

Usage: run.py [--baseline EXTENSION_DIR] [--screenshots DIR] [SCENARIO...]

UPower and NetworkManager are python-dbusmock stand-ins on a private bus. The
Shell, its power button, its Wi-Fi tile and libnm are the real ones. Needs
gnome-shell, dbus-daemon, python3-dbusmock and glib-compile-schemas. It uses
its own home, runtime directory and buses, and never the caller's session.

--baseline runs the desktop scenarios with an older copy of the extension too
and requires the same actors in the same places and the same pixels.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time

import dbus
import dbusmock
import gi

gi.require_version('GdkPixbuf', '2.0')
from gi.repository import GdkPixbuf  # noqa: E402

HERE = Path(__file__).resolve().parent
SOURCE = HERE.parents[1]
UUID = json.loads((SOURCE / 'metadata.json').read_text())['uuid']
PROBE = 'quick-access-probe'
SCHEMA = 'org.gnome.shell.extensions.norvi-quick-access'
NM = 'org.freedesktop.NetworkManager'
NM_PATH = '/org/freedesktop/NetworkManager'
UPOWER = 'org.freedesktop.UPower'
DISPLAY_DEVICE = '/org/freedesktop/UPower/devices/DisplayDevice'
UNMANAGED, DISCONNECTED = 10, 30
# A sheet someone arranged by hand, with Dark Style added and Wi-Fi left out.
ARRANGED = {'extra-toggles': "['Dark Style']",
            'toggle-layout': "['bluetooth', 'extra', 'night-light', 'do-not-disturb']"}
STOCK_TILES = {'Do Not Disturb'}  # Night Light needs a real display


class Computer:
    """One headless session with the given hardware."""

    def __init__(self, extension=SOURCE, *, battery=None, wifi=None, wired=False, settings=None,
                 upower=True, enabled=True):
        self.processes = []
        self.temp = tempfile.TemporaryDirectory(prefix='quick-access-')
        self.root = Path(self.temp.name)
        try:
            self._start(extension, battery, wifi, wired, settings or {}, upower, enabled)
        except BaseException:
            self.close()
            raise

    def _start(self, extension, battery, wifi, wired, settings, upower, enabled):
        home, runtime = self.root / 'home', self.root / 'run'
        extensions = home / '.local/share/gnome-shell/extensions'
        extensions.mkdir(parents=True)
        runtime.mkdir(mode=0o700)
        shutil.copytree(extension, extensions / UUID, ignore=shutil.ignore_patterns('tests'))
        shutil.copytree(HERE / 'probe', extensions / PROBE)
        schemas = extensions / UUID / 'schemas'
        subprocess.run(['glib-compile-schemas', '--strict', schemas], check=True)

        system = self._bus('system')
        session = self._bus('session')
        self.env = {
            'HOME': str(home), 'PATH': '/usr/bin:/bin', 'LANG': 'C.UTF-8', 'USER': 'test',
            'XDG_RUNTIME_DIR': str(runtime), 'XDG_CONFIG_HOME': str(home / '.config'),
            'XDG_DATA_HOME': str(home / '.local/share'), 'XDG_CACHE_HOME': str(home / '.cache'),
            'XDG_STATE_HOME': str(home / '.local/state'), 'XDG_SESSION_TYPE': 'wayland',
            'XDG_SESSION_ID': 'quick-access-test', 'XDG_CURRENT_DESKTOP': 'GNOME',
            'DBUS_SYSTEM_BUS_ADDRESS': system, 'DBUS_SESSION_BUS_ADDRESS': session,
            'LIBGL_ALWAYS_SOFTWARE': '1', 'NO_AT_BRIDGE': '1', 'PROBE_DIR': str(self.root), 'PROBE_TARGET': UUID,
        }
        self.bus = dbus.bus.BusConnection(system)
        self.upower = self.network = None
        if upower:
            self.upower = self._mock('upower', UPOWER, '/org/freedesktop/UPower')
            self.set_battery(battery)
        self.network = self._mock('networkmanager', NM, NM_PATH)
        manager = dbus.Interface(self.network, dbusmock.MOCK_IFACE)
        manager.AddProperty(NM, 'PrimaryConnection', dbus.ObjectPath('/'))
        if wired:
            device = manager.AddEthernetDevice('eth0', 'eth0', DISCONNECTED)
            self._connect(device, '802-3-ethernet', 'Wired')
        self.wifi_device = None
        if wifi:
            self.add_wifi(connected=wifi == 'connected')

        gsettings = {('org.gnome.shell', 'enabled-extensions'): f"['{UUID}', '{PROBE}']" if enabled else f"['{PROBE}']",
                     ('org.gnome.shell', 'welcome-dialog-last-shown-version'): "'999'",
                     ('org.gnome.desktop.interface', 'enable-animations'): 'false',
                     **{(SCHEMA, key): value for key, value in settings.items()}}
        for (schema, key), value in gsettings.items():
            where = ['--schemadir', schemas] if schema == SCHEMA else []
            subprocess.run(['gsettings', *where, 'set', schema, key, value], env=self.env, check=True)
        self.log = (self.root / 'shell.log').open('w+')
        self._spawn(['gnome-shell', '--headless', '--no-x11', '--virtual-monitor', '1280x800',
                     '--wayland-display', 'quick-access-test'], stdout=self.log, stderr=subprocess.STDOUT)
        time.sleep(1)

    def _spawn(self, command, **kwargs):
        process = subprocess.Popen(command, env=self.env, start_new_session=True, **kwargs)
        self.processes.append(process)
        return process

    def _bus(self, name):
        config = self.root / f'{name}.conf'
        services = '<standard_session_servicedirs/>' if name == 'session' else ''
        config.write_text(f'<busconfig><type>session</type><apparmor mode="disabled"/>'
                          f'<listen>unix:path={self.root}/{name}</listen>{services}'
                          '<policy context="default"><allow send_destination="*" eavesdrop="true"/>'
                          '<allow eavesdrop="true"/><allow own="*"/></policy></busconfig>')
        if name == 'system':
            self.env = {'PATH': '/usr/bin:/bin'}
        else:  # services that the session bus starts need the test's home
            home = self.root / 'home'
            self.env = {'PATH': '/usr/bin:/bin', 'HOME': str(home), 'XDG_RUNTIME_DIR': str(self.root / 'run'),
                        'XDG_CONFIG_HOME': str(home / '.config'), 'XDG_DATA_HOME': str(home / '.local/share'),
                        'XDG_CACHE_HOME': str(home / '.cache'),
                        'DBUS_SYSTEM_BUS_ADDRESS': f'unix:path={self.root}/system'}
        self._spawn(['dbus-daemon', f'--config-file={config}', '--nofork'], stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL)
        wait_for(lambda: (self.root / name).exists(), f'the {name} bus')
        return f'unix:path={self.root}/{name}'

    def _mock(self, template, name, path):
        env = {**os.environ, 'DBUS_SYSTEM_BUS_ADDRESS': f'unix:path={self.root}/system'}
        server = subprocess.Popen([sys.executable, '-m', 'dbusmock', '--system', '--template', template],
                                  env=env, start_new_session=True, stdout=subprocess.DEVNULL)
        self.processes.append(server)
        wait_for(lambda: self.bus.name_has_owner(name), name)
        return self.bus.get_object(name, path)

    # ------------------------------------------------------------- hardware

    def set_battery(self, percentage, charging=False):
        kind, state = (2, 1 if charging else 2) if percentage else (0, 0)
        dbus.Interface(self.upower, dbusmock.MOCK_IFACE).SetupDisplayDevice(
            dbus.UInt32(kind), dbus.UInt32(state), float(percentage or 0), 0.0, 0.0, 0.0,
            dbus.Int64(0), dbus.Int64(0), bool(percentage), 'battery-good-symbolic' if percentage else '',
            dbus.UInt32(1))

    def _connect(self, device, kind, name):
        manager = dbus.Interface(self.network, dbusmock.MOCK_IFACE)
        settings = self.bus.get_object(NM, NM_PATH + '/Settings')
        path = settings.AddConnection(
            {'connection': dbus.Dictionary({'type': kind, 'id': name}, signature='sv'),
             kind: dbus.Dictionary({'ssid': dbus.ByteArray(name.encode())} if 'wireless' in kind else {},
                                   signature='sv')},
            dbus_interface=NM + '.Settings')
        active = manager.AddActiveConnection(dbus.Array([device], signature='s'), path, '/', name, dbus.UInt32(2))
        manager.SetProperty(NM_PATH, NM, 'PrimaryConnection', dbus.ObjectPath(active))

    def add_wifi(self, connected):
        manager = dbus.Interface(self.network, dbusmock.MOCK_IFACE)
        self.wifi_device = manager.AddWiFiDevice('wlan0', 'wlan0', DISCONNECTED)
        point = manager.AddAccessPoint(self.wifi_device, 'ap0', 'Example', ':'.join(['02'] * 6), dbus.UInt32(2),
                               dbus.UInt32(2425), dbus.UInt32(5400), dbus.Byte(82), dbus.UInt32(0))
        dbus.Interface(self.bus.get_object(NM, self.wifi_device), dbusmock.MOCK_IFACE).AddProperty(
            NM + '.Device.Wireless', 'ActiveAccessPoint', dbus.ObjectPath(point if connected else '/'))
        if connected:
            self._connect(self.wifi_device, '802-11-wireless', 'Example')

    def set_wifi_present(self, present):
        """Pull the adapter out, or put it back: NetworkManager stops managing it."""
        state = dbus.UInt32(DISCONNECTED if present else UNMANAGED)
        manager = dbus.Interface(self.network, dbusmock.MOCK_IFACE)
        manager.SetProperty(self.wifi_device, NM + '.Device', 'State', state)
        manager.SetProperty(self.wifi_device, NM + '.Device', 'StateReason',
                            dbus.Struct((state, dbus.UInt32(0)), signature='uu'))

    # ---------------------------------------------------------------- probe

    def ask(self, *command):
        reply = self.root / 'reply'
        aside = self.root / 'command.new'
        aside.write_text(json.dumps(command))
        aside.rename(self.root / 'command')
        wait_for(reply.exists, f'an answer to {command}', 45)
        answer = json.loads(reply.read_text())
        reply.unlink()
        if 'failed' in answer:
            raise AssertionError(answer['failed'])
        return answer

    def state(self, picture=None):
        time.sleep(0.5)
        answer = self.ask('state')
        if picture and ARGS.screenshots:
            ARGS.screenshots.mkdir(parents=True, exist_ok=True)
            shutil.copy(answer['image'], ARGS.screenshots / f'{picture}.png')
        answer['pixels'] = GdkPixbuf.Pixbuf.new_from_file(answer['image'])
        return answer

    def errors(self):
        """Warnings from the extension and errors with it in the stack."""
        text = (self.root / 'shell.log').read_text()
        return re.findall(rf'.*(?:\[norvi-quick-access\]|{re.escape(UUID)}/\w+\.js:\d).*', text)

    def log_out(self):
        self.processes[-1].send_signal(signal.SIGTERM)
        check(self.processes[-1].wait(20) == 0, 'GNOME Shell did not end cleanly')

    def close(self):
        for process in reversed(self.processes):
            try:
                os.killpg(process.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            process.wait()
        self.temp.cleanup()

    def __enter__(self):
        return self

    def __exit__(self, kind, *_rest):
        if kind:
            print((self.root / 'shell.log').read_text()[-5000:])
        self.close()


def wait_for(condition, what, seconds=20):
    deadline = time.monotonic() + seconds
    while not condition():
        if time.monotonic() > deadline:
            raise AssertionError(f'timed out waiting for {what}')
        time.sleep(0.05)


def check(condition, message, state=None):
    if not condition:
        shown = {key: value for key, value in (state or {}).items() if key in ('bar', 'sheet', 'hidden', 'catalog')}
        raise AssertionError(f'{message}: {json.dumps(shown)}')


def check_plain(state):
    """The top bar has the button and nothing else, as it always had."""
    check(state['bar']['glyphFirst'] and not state['bar']['indicators'], 'the button changed', state)
    check(not state['bar']['network'] and not state['bar']['battery'], 'a status icon appeared', state)
    check(not {'battery', 'wifi', 'brightness', 'system'} & set(state['sheet']), 'a control appeared', state)
    check(STOCK_TILES <= set(state['sheet']), 'a built-in tile is missing', state)


def laptop():
    with Computer(battery=65, wifi='connected') as computer:
        computer.ask('backlight', True)
        computer.ask('percentage', True)
        state = computer.state('laptop')
        check(state['bar']['network'] and 'wireless' in state['bar']['networkIcon'], 'no Wi-Fi in the bar', state)
        check(state['bar']['battery'] and 'battery-level-60' in state['bar']['batteryIcon'], 'no battery in the bar', state)
        check('65' in (state['bar']['percentage'] or ''), 'GNOME\'s percentage setting is not followed', state)
        check(state['bar']['order'] == sorted(state['bar']['order']), 'network does not come before battery', state)
        check(state['sheet'][:3] == ['brightness', 'battery', 'wifi'], 'the sheet lacks a control', state)
        check(STOCK_TILES <= set(state['sheet']) and 'system' not in state['sheet'], 'other tiles changed', state)
        check(state['hidden'] == [], 'a new sheet was not marked as settled', state)
        computer.set_battery(8, charging=True)
        state = computer.state()
        check('battery-level-0-charging' in state['bar']['batteryIcon'], 'the battery icon stands still', state)
        # Each control goes and comes back with its hardware.
        computer.set_battery(None)
        computer.set_wifi_present(False)
        computer.ask('backlight', False)
        check_plain(computer.state())
        computer.set_battery(50)
        computer.set_wifi_present(True)
        computer.ask('backlight', True)
        state = computer.state()
        check(state['sheet'][:3] == ['brightness', 'battery', 'wifi'], 'a control did not come back', state)
        # The user leaves out one at a time.
        for control, icon in (('battery', 'battery'), ('wifi', 'network'), ('brightness', None)):
            computer.ask('set', 'hidden-controls', [control])
            state = computer.state()
            left = [name for name in ('brightness', 'battery', 'wifi') if name != control]
            check(state['sheet'][:2] == left and control not in state['sheet'], f'{control} was not left out', state)
            check(not icon or not state['bar'][icon], f'{control} is still in the bar', state)
        computer.ask('set', 'hidden-controls', ['battery', 'wifi', 'brightness'])
        check_plain(computer.state())
        # Asking for the tile by name wins and gives it that place.
        computer.ask('set', 'toggle-layout', ['bluetooth', 'night-light', 'extra', 'do-not-disturb'])
        name = next(title for title in state['catalog'] if re.fullmatch('Wi.Fi', title))
        computer.ask('set', 'extra-toggles', [name])
        state = computer.state()
        tiles = [tile for tile in state['sheet'] if tile != 'bluetooth']
        check(tiles[:2] == ['wifi', 'Do Not Disturb'], 'extra-toggles did not place Wi-Fi', state)
        check(state['bar']['network'], 'Wi-Fi came back without its icon', state)
        computer.ask('set', 'hidden-controls', [])
        check('battery' in computer.state()['sheet'], 'the battery is missing')
        computer.log_out()
        check(not computer.errors(), str(computer.errors()))


def restore():
    """Turning Quick Access off gives GNOME's own menu and icons back."""
    for hardware in (dict(battery=65, wifi='connected'), dict(wired=True)):
        with Computer(**hardware, enabled=False) as computer:
            before = computer.ask('layout')
            for _ in range(2):
                check(computer.ask('quickAccess', True)['state'] == 1, 'Quick Access did not start')
                check(('battery' in computer.state()['sheet']) == ('battery' in hardware), 'wrong battery')
                computer.ask('quickAccess', False)
                after = computer.ask('layout')
                check(after == before, f'not restored:\n{before}\n{after}')
            check(not computer.errors(), str(computer.errors()))


def later_adapter():
    """An adapter plugged into an arranged, wired desktop was never left out."""
    with Computer(wired=True, settings=ARRANGED, enabled=False) as computer:
        computer.ask('quickAccess', True)  # NetworkManager has answered by now
        computer.state()
        state = computer.state()
        check_plain(state)
        check(state['hidden'] == [], 'Wi-Fi was marked as left out', state)
        computer.add_wifi(connected=False)
        state = computer.state()
        check('wifi' in state['sheet'], 'the new adapter is missing', state)
        check(not computer.errors(), str(computer.errors()))


def arranged_laptop():
    """A docked laptop keeps Wi-Fi, although its owner arranged the sheet without it."""
    with Computer(battery=65, wifi='available', wired=True, settings=ARRANGED) as computer:
        state = computer.state()
        check({'battery', 'wifi', 'Dark Style'} <= set(state['sheet']), 'a control is missing', state)
        check(state['hidden'] == [], 'Wi-Fi was marked as left out', state)


def arranged_wifi_desktop():
    """So does a desktop computer that is online through Wi-Fi."""
    with Computer(wifi='connected', settings=ARRANGED) as computer:
        state = computer.state()
        check('wifi' in state['sheet'] and state['bar']['network'], 'Wi-Fi is missing', state)
        check(not state['bar']['battery'] and 'battery' not in state['sheet'], 'there is no battery', state)
        check(state['hidden'] == [], 'Wi-Fi was marked as left out', state)


def no_upower():
    """Without an answer about the battery nothing is hidden."""
    with Computer(wifi='available', wired=True, settings=ARRANGED, upower=False) as computer:
        state = computer.state()
        check('wifi' in state['sheet'] and state['hidden'] == [], 'Wi-Fi is missing', state)


def offline():
    """An offline computer shows Wi-Fi for now, and nothing is written down."""
    with Computer(wifi='available', settings=ARRANGED) as computer:
        state = computer.state()
        check('wifi' in state['sheet'] and state['hidden'] is None, 'Wi-Fi is missing', state)


def plain_desktop():
    """No battery, Wi-Fi or backlight: nothing new."""
    unchanged('plain-desktop', dict(wired=True), [])


def arranged_desktop():
    """An unused Wi-Fi adapter in a wired desktop whose sheet was arranged without it."""
    unchanged('arranged-desktop', dict(wifi='available', wired=True, settings=ARRANGED), ['wifi'])


def unchanged(name, hardware, hidden):
    with Computer(**hardware) as computer:
        state = computer.state(name)
        check_plain(state)
        check(state['hidden'] == hidden, 'unexpected hidden-controls', state)
        # It stays that way after the next start.
        computer.ask('quickAccess', False)
        computer.ask('quickAccess', True)
        check_plain(computer.state())
        computer.log_out()
        check(not computer.errors(), str(computer.errors()))
    if not ARGS.baseline:
        return
    with Computer(ARGS.baseline, **hardware) as computer:
        before = computer.state(f'{name}-before')
    for part in ('barTree', 'sheetTree'):
        old, new = ([re.sub(r'\d{1,2}[:\u2236]\d\d( [AP]M)?(?=\|)', 'TIME', line) for line in side[part]] for side in (before, state))
        check(old == new, f'{part} differs:\n' + '\n'.join(sorted(set(old) ^ set(new))))
    # Older versions also offered toggles for hardware that is not there.
    check(set(state['catalog']) <= set(before['catalog']), 'the optional toggles differ')
    changed = differing_pixels(before['pixels'], state['pixels'])
    check(changed == 0, f'{changed} pixels differ')
    print(f'  identical to the baseline: {len(state["barTree"])} bar and {len(state["sheetTree"])} sheet actors, '
          'every pixel outside the clock')


def differing_pixels(one, two):
    """Leave out the clock in the middle of the bar, which can move on a minute."""
    check((one.get_width(), one.get_height()) == (two.get_width(), two.get_height()), 'screen sizes differ')
    first, second = one.get_pixels(), two.get_pixels()
    stride, channels = one.get_rowstride(), one.get_n_channels()
    changed = 0
    for y in range(one.get_height()):
        row = slice(y * stride, y * stride + one.get_width() * channels)
        if first[row] == second[row]:
            continue
        for x in range(one.get_width()):
            if y < 40 and 480 <= x < 800:
                continue
            at = slice(row.start + x * channels, row.start + (x + 1) * channels)
            changed += first[at] != second[at]
    return changed


SCENARIOS = [laptop, restore, later_adapter, arranged_laptop, arranged_wifi_desktop, no_upower, offline, plain_desktop, arranged_desktop]
parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
parser.add_argument('--baseline', type=Path)
parser.add_argument('--screenshots', type=Path)
parser.add_argument('scenario', nargs='*', choices=[[], *(scenario.__name__ for scenario in SCENARIOS)])
parser.add_argument('--jobs', type=int, default=4, help='sessions to run at the same time (default 4)')
ARGS = parser.parse_args()
WANTED = ARGS.scenario or [scenario.__name__ for scenario in SCENARIOS]


def run_alone(name):
    options = [f'--{key}={value}' for key in ('baseline', 'screenshots') if (value := getattr(ARGS, key))]
    return subprocess.run([sys.executable, '-I', __file__, *options, name], stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, text=True)


if len(WANTED) == 1:
    globals()[WANTED[0]]()
    print(f'ok {WANTED[0]}')
else:
    with ThreadPoolExecutor(ARGS.jobs) as pool:
        results = list(pool.map(run_alone, WANTED))
    for result in results:
        print(result.stdout, end='')
    sys.exit(any(result.returncode for result in results))
