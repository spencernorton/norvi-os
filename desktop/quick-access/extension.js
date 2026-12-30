// SPDX-License-Identifier: GPL-2.0-or-later
//
// Norvi Quick Access: GNOME Shell's own Quick Settings menu, trimmed, ordered
// and restyled as a NorviOS sheet that opens beside the clock panel. Nothing
// is rebuilt: every native item and service stays alive, so toggles that other
// extensions add through addExternalIndicator() keep working. Items outside
// the Quick Access set are only hidden, and disable() puts everything back.
// Battery, Wi-Fi and brightness are part of the set on computers that have
// them, unless the hidden-controls setting leaves them out.
import Clutter from 'gi://Clutter';
import Gio from 'gi://Gio';
import GLib from 'gi://GLib';
import Gvc from 'gi://Gvc';
import Meta from 'gi://Meta';
import Pango from 'gi://Pango';
import St from 'gi://St';

import {Extension, gettext as _} from 'resource:///org/gnome/shell/extensions/extension.js';
import {PopupAnimation} from 'resource:///org/gnome/shell/ui/boxpointer.js';
import * as Main from 'resource:///org/gnome/shell/ui/main.js';
import {getMixerControl} from 'resource:///org/gnome/shell/ui/status/volume.js';

import {Sheets} from './sheets.js';

// Inset of the column the Norvi clock panel opens in, so the two sheets share
// a place. The width (392 px) is set in the stylesheet: resizing the menu box
// while it opens makes Quick Settings lay out its submenu layer once with an
// invalid (NaN) position.
const INSET = 8;
const SETUP_POLL_MS = 100;
const SETUP_TIMEOUT_MS = 15000;
// Quick Settings indicators that mean "something is being used right now".
// The microphone is read from the recording streams instead (see _micLive).
const PRIVACY_INDICATORS = ['_remoteAccess', '_camera', '_location'];
// GNOME's sound settings record only to draw input level meters.
const LEVEL_METERS = ['org.gnome.VolumeControl', 'org.PulseAudio.pavucontrol'];
// Sound-only settings can be applied in place without tearing down the sheet.
const SOUND_KEYS = new Set([
    'output-devices',
    'input-devices',
    'bluetooth-outputs',
    'hidden-devices',
    'device-names',
]);
const MAX_IGNORED_STREAMS = 512;
const WIFI_CONNECTION = '802-11-wireless';
// Start the level meter's helper once the sheet has stopped moving, so it never
// costs a frame on the way in and moving on to the next sheet starts nothing.
const METER_DELAY_MS = 300;

// Quick Settings item visibility is owned by each item's own logic (brightness,
// for example, rebuilds its menu only while visible), so items outside the
// Quick Access set are never hidden. They are parked in a hidden holder outside
// the grid instead, still updating themselves, and return with their column
// span on disable.

function isRecordingClient(stream) {
    return !!stream.get_name() && !LEVEL_METERS.includes(stream.get_application_id());
}

// Smooth the 12 Hz peak samples with two cascaded low-pass filters. The
// second stage rounds off direction changes. Use the exact solution over
// elapsed milliseconds so a missed frame doesn't slow down the response.
const ATTACK_MS = 28;
const RELEASE_MS = 52;
const SETTLED = 1 / 512; // less than one pixel even on a full track

function advanceLevel(track, elapsed) {
    const {target, envelope, peak} = track;
    if (peak === target && envelope === target)
        return false;

    const t = elapsed / (target > envelope ? ATTACK_MS : RELEASE_MS);
    const decay = Math.exp(-t);
    track.envelope = target + (envelope - target) * decay;
    track.peak = target + (peak - target + (envelope - target) * t) * decay;
    const settled = Math.abs(track.envelope - target) < SETTLED &&
        Math.abs(track.peak - target) < SETTLED;
    if (settled)
        track.envelope = track.peak = target;

    if (settled || Math.abs(track.peak - track.drawn) >= SETTLED) {
        track.drawn = track.peak;
        track.slider.queue_repaint();
    }
    return !settled;
}

// Share one display clock between the tracks. Skip redundant paints on
// fast displays and stop completely once both levels have settled.
function animateLevels(meter) {
    meter.elapsed += meter.clock.get_delta();
    if (meter.elapsed < 12)
        return;
    let moving = false;
    for (const track of meter.tracks) {
        if (advanceLevel(track, meter.elapsed))
            moving = true;
    }
    meter.elapsed = 0;
    if (!moving)
        meter.clock.stop();
}

// Draw into the existing 6px track after Shell paints it. The usable width
// ends at the near edge of the handle, even for amplified volume or RTL.
// Neither the adjustment, hit area nor accessible value is touched.
function paintActivity(slider, peak) {
    if (!peak || !slider.value)
        return;
    const [width, height] = slider.get_surface_size();
    const node = slider.get_theme_node();
    const thickness = node.get_length('-barlevel-height');
    const handle = node.get_length('-slider-handle-radius');
    const length = (width - 2 * handle) * slider.value / slider.maximumValue * peak;
    if (length < 1 || thickness <= 0)
        return;
    const cr = slider.get_context();
    const radius = Math.min(length, thickness) / 2;
    const x = slider.get_text_direction() === Clutter.TextDirection.RTL ? width - length : 0;
    const y = height / 2;
    cr.setSourceRGBA(195 / 255, 173 / 255, 1, 1);
    cr.arc(x + length - radius, y, radius, -Math.PI / 2, Math.PI / 2);
    cr.arc(x + radius, y, radius, Math.PI / 2, 3 * Math.PI / 2);
    cr.fill();
    cr.$dispose();
}

// The label GNOME's sound menus show for a device.
function deviceLabel(device) {
    const {description, origin} = device;
    return origin ? `${description} – ${origin}` : description;
}

// The name to show for a device whose system name is `label`: the best
// match in the saved renames (an exact name wins, then the longest name the
// label contains, the way output-devices and input-devices match), or null.
// `nameKeys` is pre-sorted by descending length (stable sort preserves key
// insertion order on ties), so the first matching substring is optimal.
function customName(names, nameKeys, label) {
    if (!label)
        return null;
    if (names[label])
        return names[label];
    for (const key of nameKeys) {
        if (label.includes(key))
            return names[key];
    }
    return null;
}

// PipeWire's Bluetooth cards carry a *-bluetooth icon and headphone or
// headset output ports.
function isBluetoothOutput(device) {
    return /bluetooth/.test(device.get_icon_name() ?? '') ||
        /^(headphone|headset)-output$/.test(device.get_port() ?? '');
}

function streamGTypeName(stream) {
    return stream?.constructor?.$gtype?.name ?? null;
}

// Clutter shows a hidden actor again when it gets a new parent, so a tile
// for missing hardware would appear. Move it and keep it as it was.
function reparent(actor, add) {
    const {visible} = actor;
    actor.get_parent()?.remove_child(actor);
    add(actor);
    if (actor.visible !== visible)
        actor.visible = visible;
}

export default class NorviQuickAccess extends Extension {
    enable() {
        this._settings = this.getSettings();
        this._writingKnown = false;
        this._wifiReviewed = false;
        // known-devices is only the list a settings page shows; sound keys
        // update the sliders and labels in place without a full reload.
        this._settings.connectObject('changed', (_settings, key) => {
            if (key === 'available-toggles')
                return;
            if (key === 'known-devices') {
                if (!this._writingKnown && this._setupDone)
                    this._known = this._settings.get_value('known-devices').deepUnpack();
                return;
            }
            // our own note about Wi-Fi, already applied
            if (key === 'hidden-controls' &&
                this._settings.get_strv(key).join() === this._hiddenControls?.join())
                return;
            if (SOUND_KEYS.has(key) && this._setupDone && !this._reloadId) {
                this._queueSync({settings: true, outSlider: true, inSlider: true, devices: true});
                return;
            }
            this._queueReload();
        }, this);
        this._start();
    }

    disable() {
        if (this._reloadId)
            GLib.Source.remove(this._reloadId);
        this._reloadId = 0;
        this._reloadNow = false;
        this._settings?.disconnectObject(this);
        this._settings?.reset('available-toggles');
        this._settings = null;
        this._teardown();
    }

    // A rebuild closes the sheet. One that can wait leaves an open sheet alone;
    // closing it checks the hardware again.
    _queueReload(canWait = false) {
        if (!canWait)
            this._reloadNow = true;
        if (this._reloadId)
            return;
        this._reloadId = GLib.idle_add(GLib.PRIORITY_DEFAULT, () => {
            this._reloadId = 0;
            const wait = !this._reloadNow && this._menu?.isOpen;
            this._reloadNow = false;
            if (wait)
                return GLib.SOURCE_REMOVE;
            this._teardown();
            this._start();
            return GLib.SOURCE_REMOVE;
        });
    }

    _start() {
        const qs = Main.panel.statusArea.quickSettings;
        if (!qs?.menu?._grid || !qs._indicators || !qs.menu._boxPointer) {
            console.warn('[norvi-quick-access] Quick Settings layout not found; leaving it unchanged');
            return;
        }
        this._qs = qs;
        // QuickSettings builds its indicators asynchronously during startup.
        if (this._ready()) {
            this._setup();
            return;
        }
        let waited = 0;
        this._pollId = GLib.timeout_add(GLib.PRIORITY_DEFAULT, SETUP_POLL_MS, () => {
            waited += SETUP_POLL_MS;
            if (this._ready()) {
                this._pollId = 0;
                this._setup();
                return GLib.SOURCE_REMOVE;
            }
            if (waited >= SETUP_TIMEOUT_MS) {
                console.warn('[norvi-quick-access] Quick Settings indicators never appeared');
                this._pollId = 0;
                return GLib.SOURCE_REMOVE;
            }
            return GLib.SOURCE_CONTINUE;
        });
    }

    _ready() {
        const qs = this._qs;
        return !!(qs._backgroundApps && qs._volumeOutput?.quickSettingsItems?.[0] &&
            qs._volumeInput?.quickSettingsItems?.[0]);
    }

    _readSoundSettings() {
        const s = this._settings;
        this._outputs = s.get_strv('output-devices');
        this._inputs = s.get_strv('input-devices');
        this._bluetoothOutputs = s.get_boolean('bluetooth-outputs');
        this._hidden = s.get_strv('hidden-devices');
        this._names = s.get_value('device-names').deepUnpack();
        this._nameKeys = Object.keys(this._names)
            .filter(key => !!this._names[key])
            .sort((a, b) => b.length - a.length);
    }

    _readSettings() {
        const s = this._settings;
        this._readSoundSettings();
        this._known = s.get_value('known-devices').deepUnpack();
        this._extraTitles = [...new Set(s.get_strv('extra-toggles').filter(Boolean))];
        this._layout = s.get_strv('toggle-layout');
        this._titles = s.get_value('toggle-titles').deepUnpack();
        this._trailingKeys = s.get_strv('trailing-items');
        this._hiddenControls = s.get_strv('hidden-controls');
    }

    _setup() {
        const qs = this._qs;
        this._readSettings();
        this._power = qs._system?.quickSettingsItems?.[0]?.powerToggle ?? null;
        this._wifi = qs._network?._wirelessToggle ?? null;
        this._menu = qs.menu;
        this._grid = qs.menu._grid;
        this._placeholder = this._grid.layout_manager?._overlay ?? null;
        this._parked = new Map();
        this._renamed = new Map();
        this._barHomes = new Map();
        this._bar = null;
        this._startWifiReview();
        this._wifiLeftOut = this._wifiHidden();
        this._overrides = [];
        this._sliderSyncs = {};
        this._pendingSync = {
            settings: false,
            outSlider: false,
            inSlider: false,
            privacy: false,
            devices: false,
            catalog: false,
            hardware: false,
        };
        this._syncLaterId = 0;
        this._ignoredStreamIds = new Set();
        // Each setup gets its own token. A wrapper that another extension has
        // since wrapped again cannot be removed, so every wrapper checks the
        // token and passes straight through once its setup is gone.
        const token = this._token = {};
        this._active = () => this._token === token;
        this._extras = [];
        this._trailingOrigin = new Map();
        this._bell = null;
        this._setupDone = true;

        // The sheets open in the clock panel's column instead of under their
        // buttons.
        this._anchor = new St.Widget({width: 1, height: 1, reactive: false});
        Main.uiGroup.add_child(this._anchor);
        this._sheets = Main.panel.menuManager ? new Sheets(Main.panel.menuManager) : null;
        this._neighbours = new Set();

        this._buildButton();
        this._placeTrailing();
        // A removal can take the clock away from the right end (see _syncBell).
        Main.panel._rightBox.connectObject(
            'child-added', () => this._queuePlaceTrailing(),
            'child-removed', () => this._queuePlaceTrailing(),
            this);

        this._menu.close(PopupAnimation.NONE);
        this._menu.box.add_style_class_name('norvi-qa-plate');
        this._menu._boxPointer.add_style_class_name('norvi-qa-popup');

        this._items = {
            outSlider: qs._volumeOutput.quickSettingsItems[0],
            inSlider: qs._volumeInput.quickSettingsItems[0],
            brightness: this._hiddenControls.includes('brightness')
                ? null : qs._brightness?.quickSettingsItems?.[0] ?? null,
            battery: null, // see _syncBattery
            wifi: this._wifiLeftOut ? null : this._wifi,
            bluetooth: qs._bluetooth?.quickSettingsItems?.[0] ?? null,
            nightLight: qs._nightLight?.quickSettingsItems?.[0] ?? null,
            dnd: qs._doNotDisturb?.quickSettingsItems?.[0] ?? null,
        };
        this._originalOrder = this._grid.get_children();
        this._holder = new St.Widget({visible: false});
        this._menu.box.add_child(this._holder);
        // GNOME inserts other extensions' items before its background-apps
        // item, which may be parked; insert those at the end of the grid then.
        const menu = this._menu;
        const grid = this._grid;
        const active = this._active;
        this._override(menu, 'insertItemBefore', insertItemBefore => function (item, sibling, colSpan = 1) {
            if (active() && sibling && sibling.get_parent() !== grid)
                return this.addItem(item, colSpan);
            return insertItemBefore.call(this, item, sibling, colSpan);
        });

        this._rule = new St.Widget({style_class: 'norvi-qa-rule', x_expand: true});
        this._menu.addItem(this._rule, 2);

        // Sound first, with the device under each slider.
        this._outDevice = this._deviceLabel();
        this._inDevice = this._deviceLabel();
        const outColumn = this._attachDevice(this._items.outSlider, this._outDevice);
        const inColumn = this._attachDevice(this._items.inSlider, this._inDevice);
        if (!outColumn)
            this._outDevice = null;
        if (!inColumn)
            this._inDevice = null;
        this._deviceColumns = [outColumn, inColumn].filter(Boolean);

        // The microphone slider normally shows only while an app records.
        // Quick Access always shows it, so InputStreamSlider's per-stream
        // source-output scan in _maybeShowInput() is unnecessary while active.
        const inSlider = this._items.inSlider;
        if (typeof inSlider._sync === 'function' && typeof inSlider._shouldBeVisible === 'function') {
            this._override(inSlider, '_shouldBeVisible', shouldBeVisible => function () {
                return active() ? this._stream != null : shouldBeVisible.call(this);
            });
            if (typeof inSlider._maybeShowInput === 'function') {
                this._override(inSlider, '_maybeShowInput', maybeShowInput => function () {
                    if (!active())
                        return maybeShowInput.call(this);
                });
            }
        }
        this._filterDevices(this._items.outSlider, 'output');
        this._filterDevices(this._items.inSlider, 'input');

        for (const toggle of [this._items.bluetooth, this._items.nightLight, this._items.dnd])
            this._applyTitle(toggle);
        for (const child of this._grid.get_children())
            this._adopt(child);
        this._parkPending();
        this._order();
        // Items added later are parked and ordered once before the next frame,
        // after the adding code (QuickSettingsMenu sets the column span) finishes.
        this._grid.connectObject('child-added', (_grid, child) => {
            this._adopt(child);
            this._queuePark();
        }, this);
        this._styleSubmenus();
        // Shell destroys both at logout, before the last refresh runs.
        this._power?.connectObject(
            'notify::visible', () => this._queueSync({hardware: true}),
            'destroy', () => {
                this._power = this._items.battery = null;
            }, this);
        this._wifi?.connectObject(
            'notify::visible', () => this._queueSync({hardware: true, catalog: true}),
            'notify::title', () => this._queueSync({hardware: true, catalog: true}),
            'destroy', () => {
                this._renamed.delete(this._wifi);
                this._wifi = this._items.wifi = null;
            }, this);
        this._syncHardware();

        this._control = getMixerControl();
        this._control.connectObject(
            'default-sink-changed', () => this._queueSync({devices: true}),
            'default-source-changed', () => this._queueSync({privacy: true, devices: true}),
            'stream-changed', (_control, id) => this._onStreamChanged(id),
            'state-changed', () => {
                this._ignoredStreamIds.clear();
                this._queueSync({privacy: true, devices: true});
            },
            // an application starts or stops recording
            'stream-added', (_control, id) => this._onStreamAdded(id),
            'stream-removed', (_control, id) => this._onStreamRemoved(id),
            // re-filter the pop-ups and subtitle when the active device changes
            'active-output-update', () => this._queueSync({outSlider: true, devices: true}),
            'active-input-update', () => this._queueSync({inSlider: true, devices: true}),
            this);
        this._syncPrivacy(true);

        this._motion = St.Settings.get();
        this._motion.connectObject('notify::enable-animations', () => this._syncActivity(), this);

        this._menu.connectObject('open-state-changed', (_menu, open) => {
            this._cancelMeterDelay();
            if (open) {
                this._meterDelayId = GLib.timeout_add(GLib.PRIORITY_DEFAULT, METER_DELAY_MS, () => {
                    this._meterDelayId = 0;
                    this._syncActivity();
                    return GLib.SOURCE_REMOVE;
                });
                this._flushPark();
                this._flushSync();
                this._place(this._menu);
            } else {
                this._stopActivity();
                // Nothing announces a computer without Wi-Fi, and a rebuild that
                // came up while the sheet was open has waited for this.
                this._queueSync({hardware: true});
            }
        }, this);
        global.display.connectObject('workareas-changed', () => {
            for (const menu of [this._menu, ...this._neighbours]) {
                if (menu.isOpen)
                    this._place(menu);
            }
        }, this);
    }

    // ---------------------------------------------------------------- button

    _buildButton() {
        const qs = this._qs;
        this._icon = new St.Icon({
            gicon: Gio.icon_new_for_string(`${this.path}/icons/norvi-quick-access-symbolic.svg`),
            style_class: 'system-status-icon',
        });
        const scale = St.ThemeContext.get_for_stage(global.stage).scale_factor;
        this._dot = new St.Widget({
            style_class: 'norvi-qa-privacy-dot',
            x_expand: true,
            y_expand: true,
            x_align: Clutter.ActorAlign.END,
            y_align: Clutter.ActorAlign.START,
            translation_x: 3 * scale,
            translation_y: -3 * scale,
            visible: false,
        });
        this._glyph = new St.Widget({
            style_class: 'norvi-qa-glyph',
            layout_manager: new Clutter.BinLayout(),
            y_align: Clutter.ActorAlign.CENTER,
        });
        this._glyph.add_child(this._icon);
        this._glyph.add_child(this._dot);

        // PanelMenu.ButtonBox lays out only its first child.
        qs.insert_child_at_index(this._glyph, 0);
        qs._indicators.hide();
        qs._indicators.connectObject('notify::visible', () => {
            if (qs._indicators.visible)
                qs._indicators.hide();
        }, this);

        this._accessibleName = qs.accessible_name;
        this._privacy = PRIVACY_INDICATORS.map(key => qs[key]).filter(Boolean);
        for (const indicator of this._privacy)
            indicator.connectObject('notify::visible', () => this._queueSync({privacy: true}), this);
    }

    _onStreamAdded(id) {
        const stream = id !== undefined ? this._control?.lookup_stream_id?.(id) : null;
        const type = streamGTypeName(stream);
        if (type === 'GvcMixerSinkInput' || type === 'GvcMixerEventRole') {
            if (this._ignoredStreamIds.size >= MAX_IGNORED_STREAMS)
                this._ignoredStreamIds.clear();
            this._ignoredStreamIds.add(id);
            return;
        }
        if (id !== undefined)
            this._ignoredStreamIds.delete(id);
        if (type === 'GvcMixerSink' || type === 'GvcMixerSource')
            return;
        this._queueSync({privacy: true});
    }

    _onStreamRemoved(id) {
        if (id !== undefined && this._ignoredStreamIds.delete(id))
            return;
        this._queueSync({privacy: true});
    }

    _onStreamChanged(id) {
        const stream = id !== undefined ? this._control?.lookup_stream_id?.(id) : null;
        const type = streamGTypeName(stream);
        if (type === 'GvcMixerSinkInput' || type === 'GvcMixerEventRole')
            return;
        if (type === 'GvcMixerSink' || type === 'GvcMixerSource') {
            const sink = this._control.get_default_sink();
            const source = this._control.get_default_source();
            if (stream === sink || stream === source ||
                (id !== undefined && (id === sink?.get_id?.() || id === source?.get_id?.())))
                this._queueSync({devices: true});
            return;
        }
        this._queueSync({privacy: true});
    }

    _queueSync(flags) {
        if (!this._setupDone)
            return;
        Object.assign(this._pendingSync, flags);
        if (this._syncLaterId)
            return;
        this._syncLaterId = global.compositor.get_laters().add(Meta.LaterType.BEFORE_REDRAW, () => {
            this._syncLaterId = 0;
            if (this._setupDone)
                this._flushSync();
            return GLib.SOURCE_REMOVE;
        });
    }

    _flushSync() {
        if (this._syncLaterId) {
            global.compositor.get_laters().remove(this._syncLaterId);
            this._syncLaterId = 0;
        }
        const pending = this._pendingSync;
        if (!pending)
            return;
        const {settings, outSlider, inSlider, privacy, devices, catalog, hardware} = pending;
        if (!settings && !outSlider && !inSlider && !privacy && !devices && !catalog && !hardware)
            return;
        pending.settings = false;
        pending.outSlider = false;
        pending.inSlider = false;
        pending.privacy = false;
        pending.devices = false;
        pending.catalog = false;
        pending.hardware = false;

        if (hardware)
            this._syncHardware();
        if (catalog)
            this._publishToggles();
        if (settings)
            this._readSoundSettings();
        if (outSlider && this._sliderSyncs?.output)
            this._sliderSyncs.output();
        if (inSlider && this._sliderSyncs?.input)
            this._sliderSyncs.input();
        if (privacy)
            this._syncPrivacy(devices);
        else if (devices)
            this._syncDevices();
        if (this._menu.isOpen && (privacy || devices))
            this._syncActivity();
    }

    // Whether an application is recording. GNOME counts every capture
    // stream, but sound servers' own filter chains and loopbacks capture all
    // the time and belong to no client, so they would keep the dot lit for
    // good. Only streams with a client (it names the stream) count.
    _micLive() {
        if (!this._control || !this._items?.inSlider?._stream)
            return false;
        return this._control.get_source_outputs().some(isRecordingClient);
    }

    _syncPrivacy(includeDevices = false) {
        if (!this._qs || !this._dot)
            return;
        const micLive = this._micLive();
        const live = micLive || this._privacy.some(indicator => indicator.visible);
        if (this._dot.visible !== live)
            this._dot.visible = live;
        const accessibleName = live
            ? _('Quick Access, a microphone, camera or screen share is in use')
            : _('Quick Access');
        if (this._qs.accessible_name !== accessibleName)
            this._qs.accessible_name = accessibleName;
        if (this._inDevice && this._inDevice._live.visible !== micLive)
            this._inDevice._live.visible = micLive;
        if (includeDevices)
            this._syncDevices();
    }

    // The menu, Gvc and motion preference drive the audio connection.
    // No polling or idle animation. Gvc only supplies running state
    // for sinks. The helper verifies the source and pause state of each client.
    _syncActivity() {
        if (this._meterDelayId)
            return;
        if (!this._menu.isOpen || !this._motion.enable_animations) {
            this._stopActivity();
            return;
        }
        const sink = this._control.get_default_sink();
        const source = this._control.get_default_source();
        const audible = stream => stream && !stream.is_muted && stream.volume > 0;
        const output = audible(sink) && sink.state === Gvc.MixerStreamState.RUNNING
            ? sink.get_name() + '.monitor' : '';
        const clients = audible(source) && this._inDevice?._live.visible
            ? this._control.get_source_outputs().filter(isRecordingClient)
                .map(stream => String(stream.get_index())).sort() : [];
        const input = clients.length ? String(source.get_index()) : '';
        const args = [output, input, ...clients];
        const key = JSON.stringify(args);
        if (key === this._activityKey)
            return;
        if (!output && !input) {
            this._stopActivity();
            return;
        }

        // Defer redraw until the new tracks are connected. DrawingArea
        // can repaint synchronously while the old meter is detached.
        const previous = this._meter?.tracks ?? [];
        this._releaseMeter(false);

        // Don't retry a missing or failed meter on its own mixer events.
        this._activityKey = key;
        try {
            const clock = Clutter.Timeline.new_for_actor(this._menu.box, 1000);
            // Without INHERIT_FDS, GLib copies the whole Shell process to start
            // a helper, which stops the desktop for about 40 ms.
            const process = Gio.Subprocess.new(
                ['/usr/bin/python3', '-I', '-S', this.path + '/peaks.py', ...args],
                Gio.SubprocessFlags.STDOUT_PIPE | Gio.SubprocessFlags.INHERIT_FDS);
            const pipe = new Gio.DataInputStream({base_stream: process.get_stdout_pipe()});
            const meter = {process, pipe, cancel: new Gio.Cancellable(), tracks: [], clock, elapsed: 0};
            this._meter = meter;
            clock.set_repeat_count(-1);
            meter.frameId = clock.connect('new-frame', () => animateLevels(meter));
            // Restarting the helper for one device must not flash the
            // other track off. Ease it to silence if no new peak arrives.
            const sliders = [this._items.outSlider.slider, this._items.inSlider.slider];
            for (const [i, slider] of sliders.entries()) {
                const route = args[i];
                const old = previous[i];
                const drawn = route && route === old?.route ? old.drawn : 0;
                const track = {slider, route, peak: drawn, envelope: drawn, target: 0, drawn};
                track.id = slider.connect_after('repaint', () => paintActivity(slider, track.drawn));
                meter.tracks.push(track);
            }
            if (meter.tracks.some(track => track.drawn)) {
                // Allow one sample interval for the replacement helper.
                meter.elapsed = -1000 / 12;
                clock.start();
            }
            this._readPeaks(meter);
        } catch (error) {
            this._releaseMeter();
            console.warn('Quick Access level meter unavailable', error.message);
        }
        for (const [i, track] of previous.entries()) {
            if (track.drawn && !this._meter?.tracks[i]?.drawn)
                track.slider.queue_repaint();
        }
    }

    _readPeaks(meter) {
        meter.pipe.read_line_async(GLib.PRIORITY_DEFAULT, meter.cancel, (stream, result) => {
            let line;
            try {
                [line] = stream.read_line_finish_utf8(result);
            } catch {
                line = null;
            }
            if (meter !== this._meter)
                return;
            if (!line || !/^\d{1,3} \d{1,3}$/.test(line)) {
                this._releaseMeter();
                return;
            }
            meter.elapsed = Math.max(0, meter.elapsed);
            const values = line.split(' ').map(Number);
            let changed = false;
            for (const [i, track] of meter.tracks.entries()) {
                const target = Math.min(values[i], 255) / 255;
                if (target !== track.target) {
                    track.target = target;
                    changed = true;
                }
            }
            if (changed && !meter.clock.is_playing())
                meter.clock.start();
            this._readPeaks(meter);
        });
    }

    _releaseMeter(repaint = true) {
        const meter = this._meter;
        if (!meter)
            return;
        this._meter = null;
        meter.clock.stop();
        if (meter.frameId)
            meter.clock.disconnect(meter.frameId);
        meter.cancel.cancel();
        meter.process.force_exit();
        for (const {slider, id, drawn} of meter.tracks) {
            slider.disconnect(id);
            if (repaint && drawn)
                slider.queue_repaint();
        }
    }

    _cancelMeterDelay() {
        if (this._meterDelayId)
            GLib.Source.remove(this._meterDelayId);
        this._meterDelayId = 0;
    }

    _stopActivity() {
        this._activityKey = null;
        this._releaseMeter();
    }

    // Keep the trailing-items, in order, as the last children of the right
    // box. Application tray icons insert near the start of the box, and an
    // indicator that re-takes a fixed index whenever the box changes could
    // otherwise leave a new tray icon inside this group.
    _placeTrailing() {
        const box = Main.panel._rightBox;
        const group = this._trailingKeys
            .map(key => Main.panel.statusArea[key]?.container)
            .filter(actor => actor?.get_parent() === box);
        const children = box.get_children();
        for (const actor of group) {
            if (!this._trailingOrigin.has(actor)) {
                this._trailingOrigin.set(actor, children.indexOf(actor));
                actor.connectObject('destroy', () => this._trailingOrigin?.delete(actor), this);
            }
        }
        this._syncBell(group);
        this._syncSheets();
        const tail = children.slice(children.length - group.length);
        if (group.every((actor, i) => tail[i] === actor))
            return;
        for (const actor of group)
            box.set_child_above_sibling(actor, null);
    }

    // Everything in the group opens in one corner and hands over to its
    // neighbours as one sheet. An indicator can replace its menu at any time.
    _syncSheets() {
        const {dateMenu} = Main.panel.statusArea;
        const buttons = this._trailingKeys.map(key => Main.panel.statusArea[key])
            .filter(button => button?.menu?._boxPointer && button.container?.get_parent() === Main.panel._rightBox);
        const menus = buttons.includes(this._qs) ? buttons.map(button => button.menu) : [];
        this._sheets?.setMenus(menus);
        // The clock panel places itself.
        const neighbours = menus.filter(menu => menu !== this._qs.menu && menu !== dateMenu?.menu);
        for (const menu of [...this._neighbours].filter(known => !neighbours.includes(known)))
            this._dropNeighbour(menu);
        for (const menu of neighbours.filter(known => !this._neighbours.has(known))) {
            this._neighbours.add(menu);
            menu._boxPointer.add_style_class_name('norvi-qa-neighbour');
            menu.connectObject(
                'open-state-changed', (_menu, open) => {
                    if (open)
                        this._place(menu);
                },
                'destroy', () => this._neighbours?.delete(menu), this);
        }
    }

    // GNOME puts a menu back under its button each time it opens.
    _dropNeighbour(menu) {
        this._neighbours.delete(menu);
        menu.disconnectObject(this);
        menu._boxPointer.remove_style_class_name('norvi-qa-neighbour');
    }

    // GNOME draws an unseen-notification bell inside the clock, with an
    // equally wide empty pad on its other side that keeps a centred clock
    // centred. At the right end of the bar the pair only makes the clock
    // wider while a notification is unseen, which shoves everything to its
    // left sideways each time one arrives or is read. The clock panel lists
    // those notifications anyway, so the pair is parked, still updating
    // itself, while the clock is a trailing item, and returns otherwise.
    _syncBell(group) {
        const clock = Main.panel.statusArea.dateMenu;
        const park = !!clock?.container && group.includes(clock.container);
        if (park && !this._bell)
            this._parkBell(clock);
        else if (!park && this._bell)
            this._restoreBell();
    }

    _parkBell(clock) {
        const indicator = clock._indicator;
        const label = clock._clockDisplay;
        const box = label?.get_parent();
        if (!indicator || !box || indicator.get_parent() !== box)
            return;
        const pad = box.get_children().find(child => child !== indicator &&
            child.get_constraints().some(constraint =>
                constraint instanceof Clutter.BindConstraint && constraint.source === indicator)) ?? null;
        const holder = new St.Widget({visible: false});
        box.add_child(holder);
        for (const actor of [pad, indicator].filter(Boolean)) {
            box.remove_child(actor);
            holder.add_child(actor);
        }
        this._bell = {box, label, holder, pad, indicator};
    }

    _restoreBell() {
        const bell = this._bell;
        this._bell = null;
        if (!bell)
            return;
        const {box, label, holder, pad, indicator} = bell;
        for (const actor of [pad, indicator].filter(Boolean))
            holder.remove_child(actor);
        holder.destroy();
        if (pad)
            box.insert_child_below(pad, label);
        box.insert_child_above(indicator, label);
    }

    // Run after every other child-added handler but before the next frame,
    // so a new tray icon never paints in the wrong place.
    _queuePlaceTrailing() {
        if (this._placeId)
            return;
        const laters = global.compositor.get_laters();
        this._placeId = laters.add(Meta.LaterType.BEFORE_REDRAW, () => {
            this._placeId = 0;
            if (this._qs)
                this._placeTrailing();
            return GLib.SOURCE_REMOVE;
        });
    }

    // -------------------------------------------------------------- hardware

    // GNOME's own items already know whether their hardware is there: the
    // power button shows only with a battery or UPS, the Wi-Fi tile only with
    // an adapter and the brightness slider only with a backlight. Follow them,
    // so a control is missing only without its hardware or when
    // hidden-controls names it.
    _syncHardware() {
        // The tile's title, which an entry in extra-toggles must match, arrives
        // with the network service.
        if (this._wifi && this._wifiHidden() !== this._wifiLeftOut) {
            this._queueReload(true);
            return;
        }
        this._applyTitle(this._items.wifi);
        this._syncBattery();
        this._order();
        this._syncBar();
        this._reviewWifi().catch(error => console.warn('[norvi-quick-access]', error.message));
    }

    _titleOf(toggle) {
        return this._renamed.get(toggle) ?? toggle?.title;
    }

    // An entry in extra-toggles asks for the tile, so it wins.
    _wifiHidden() {
        return (this._wifiPending || this._hiddenControls.includes('wifi')) &&
            !this._extraTitles.includes(this._titleOf(this._wifi));
    }

    // Before hidden-controls existed, Wi-Fi was offered as an optional toggle.
    // Someone who arranged the sheet by hand without it, on a computer with no
    // battery that is connected some other way, chose to leave it out. Record
    // that once, so an update does not change their desktop. Everybody
    // else gets the empty list, and later edits never bring this up again.
    _startWifiReview() {
        const unset = this._settings.get_user_value('hidden-controls') === null;
        const arranged = this._layout.length > 0 || this._extraTitles.length > 0;
        this._wifiPending = unset && arranged && !!this._wifi && !this._wifiReviewed;
        if (unset && !arranged)
            this._settings.set_strv('hidden-controls', []);
    }

    async _reviewWifi() {
        const client = this._qs._network?._client;
        if (!this._wifiPending || !this._wifi || !client || this._reviewCancel)
            return;
        if (!this._wifi.visible) {
            if (client.networking_enabled) // no adapter, so nothing was left out
                this._finishWifiReview([]);
            return;
        }
        const cancel = this._reviewCancel = new Gio.Cancellable();
        const battery = await this._hasBattery(cancel);
        if (cancel.is_cancelled())
            return;
        this._reviewCancel = null;
        const connected = !!client.get_primary_connection();
        const wifiInUse = client.get_active_connections()
            .some(connection => connection.get_connection_type() === WIFI_CONNECTION);
        const wanted = this._extraTitles.includes(this._titleOf(this._wifi));
        if (battery === false && connected && !wifiInUse && !wanted)
            this._finishWifiReview(['wifi']);
        else
            // Offline, show Wi-Fi for now and decide at the next start.
            this._finishWifiReview(connected || battery ? [] : null);
    }

    _finishWifiReview(hidden) {
        this._wifiPending = false;
        this._wifiReviewed = true;
        if (hidden) {
            this._hiddenControls = hidden;
            this._settings.set_strv('hidden-controls', hidden);
        }
        this._queueSync({hardware: true});
    }

    // Ask UPower itself: the power button cannot tell "no battery" from "not
    // known yet". Null means there is no answer.
    _hasBattery(cancel) {
        return new Promise(resolve => {
            Gio.DBus.system.call('org.freedesktop.UPower',
                '/org/freedesktop/UPower/devices/DisplayDevice',
                'org.freedesktop.DBus.Properties', 'Get',
                new GLib.Variant('(ss)', ['org.freedesktop.UPower.Device', 'IsPresent']),
                null, Gio.DBusCallFlags.NONE, -1, cancel, (bus, result) => {
                    try {
                        resolve(bus.call_finish(result).recursiveUnpack()[0]);
                    } catch {
                        resolve(null);
                    }
                });
        });
    }

    // The battery button lives in GNOME's row of system buttons, which Quick
    // Access leaves out. It becomes a tile while there is a battery.
    _syncBattery() {
        const shown = !!this._power?.visible && !this._hiddenControls.includes('battery');
        if (shown === !!this._items.battery)
            return;
        if (!shown) {
            this._returnBattery();
            return;
        }
        this._items.battery = this._power;
        this._powerHome = this._power.get_parent();
        reparent(this._power, power => this._grid.add_child(power));
    }

    _returnBattery() {
        if (!this._items.battery)
            return;
        this._items.battery = null;
        reparent(this._power, power => this._powerHome.insert_child_at_index(power, 0));
        this._powerHome = null;
    }

    // Put GNOME's own network and battery status before the button. Without
    // that hardware the button stays exactly as it is.
    _syncBar() {
        const qs = this._qs;
        // The tile counts as visible until NetworkManager has answered.
        const wanted = [
            this._items.wifi?.visible && qs._network._client ? qs._network : null,
            this._items.battery ? qs._system : null,
        ].filter(Boolean);
        const shown = [...this._barHomes.keys()];
        if (wanted.length === shown.length && wanted.every(indicator => shown.includes(indicator)))
            return;
        for (const indicator of shown.filter(actor => !wanted.includes(actor)))
            this._returnIndicator(indicator);
        if (!wanted.length) {
            this._removeBar();
            return;
        }
        if (!this._bar) {
            this._bar = new St.BoxLayout({style_class: 'norvi-qa-bar'});
            qs.remove_child(this._glyph);
            this._bar.add_child(this._glyph);
            // PanelMenu.ButtonBox lays out only its first child.
            qs.insert_child_at_index(this._bar, 0);
        }
        for (const [i, indicator] of wanted.entries()) {
            if (this._barHomes.has(indicator))
                continue;
            const siblings = qs._indicators.get_children();
            this._barHomes.set(indicator, siblings[siblings.indexOf(indicator) + 1] ?? null);
            reparent(indicator, () => this._bar.insert_child_at_index(indicator, i));
        }
    }

    _returnIndicator(indicator) {
        const box = this._qs._indicators;
        const next = this._barHomes.get(indicator);
        this._barHomes.delete(indicator);
        reparent(indicator, () => {
            if (next?.get_parent() === box)
                box.insert_child_below(indicator, next);
            else
                box.add_child(indicator);
        });
    }

    _removeBar() {
        if (!this._bar)
            return;
        this._bar.remove_child(this._glyph);
        this._bar.destroy();
        this._bar = null;
        this._qs.insert_child_at_index(this._glyph, 0);
    }

    // ----------------------------------------------------------------- sheet

    _kept(child) {
        return Object.values(this._items).includes(child) || this._extras.includes(child);
    }

    _applyTitle(toggle) {
        if (!toggle || typeof toggle.title !== 'string')
            return;
        // GNOME writes Wi-Fi's own title again whenever its network changes.
        if (this._renamed.has(toggle) && this._renamed.get(toggle) !== toggle.title)
            return;
        const title = Object.hasOwn(this._titles, toggle.title) && this._titles[toggle.title];
        if (!title)
            return;
        this._renamed.set(toggle, toggle.title);
        toggle.title = title;
    }

    _adopt(child) {
        if (child === this._placeholder || child === this._rule || this._kept(child))
            return;
        child.connectObject('destroy', () => this._forget(child), this);
        if (typeof child.title !== 'string')
            return;
        if (this._extraTitles.includes(child.title)) {
            this._extras.push(child);
            this._applyTitle(child);
            child.menu?.box?.add_style_class_name('norvi-qa-submenu');
        }
        child.connectObject('notify::visible', () => this._queueSync({catalog: true}),
            'notify::title', () => this._queueSync({catalog: true}), this);
    }

    // Read the actual tiles, never extension names, subtitles or menu contents.
    // Keep the catalog stable across reordering, renames and structural reloads.
    _publishToggles() {
        const icons = new Map();
        for (const child of [...this._parked.keys(), ...this._extras, this._items.wifi]) {
            if (!child?.visible || this._parked.get(child) > 1)
                continue;
            const title = this._titleOf(child);
            if (typeof title !== 'string' || !title.trim())
                continue;
            const icon = child.icon_name;
            icons.set(title, typeof icon === 'string' && !icon.includes('/') ? icon : '');
        }
        const entries = [...icons.entries()].sort(([a], [b]) => a.localeCompare(b));
        const catalog = new GLib.Variant('a{ss}', Object.fromEntries(entries));
        if (!catalog.equal(this._settings.get_value('available-toggles')))
            this._settings.set_value('available-toggles', catalog);
    }

    // Grid children outside the Quick Access set.
    _strays() {
        return this._grid.get_children().filter(child =>
            child !== this._placeholder && child !== this._rule && !this._kept(child));
    }

    _parkPending() {
        const layout = this._grid.layout_manager;
        for (const child of this._strays()) {
            const span = layout.get_child_meta(this._grid, child)?.columnSpan ?? 1;
            reparent(child, () => this._holder.add_child(child));
            this._parked.set(child, span);
        }
        this._publishToggles();
    }

    _flushPark() {
        if (!this._parkId)
            return;
        global.compositor.get_laters().remove(this._parkId);
        this._parkId = 0;
        if (this._setupDone) {
            this._parkPending();
            this._order();
        }
    }

    _queuePark() {
        if (this._parkId)
            return;
        this._parkId = global.compositor.get_laters().add(Meta.LaterType.BEFORE_REDRAW, () => {
            this._parkId = 0;
            if (this._setupDone) {
                this._parkPending();
                this._order();
            }
            return GLib.SOURCE_REMOVE;
        });
    }

    // Drop every reference to an item its owner destroyed.
    _forget(child) {
        this._parked?.delete(child);
        this._renamed?.delete(child);
        if (this._extras)
            this._extras = this._extras.filter(item => item !== child);
        if (this._originalOrder)
            this._originalOrder = this._originalOrder.filter(item => item !== child);
        // Shell may already have disposed of the grid at shutdown. Only
        // refresh the catalog of surviving actors, never restack the grid.
        this._queueSync({catalog: true});
    }

    _order() {
        const it = this._items;
        // Keep the old title list as the single source of optional membership
        // and order. An absent provider consumes its slot until it returns.
        const builtins = new Map([
            ['bluetooth', it.bluetooth],
            ['night-light', it.nightLight],
            ['do-not-disturb', it.dnd],
        ]);
        const titles = this._extraTitles;
        let layout = this._layout;
        if (layout.length !== titles.length + builtins.size ||
            ![...builtins.keys()].every(key => layout.includes(key)) ||
            layout.filter(key => key === 'extra').length !== titles.length)
            layout = ['bluetooth', ...titles.map(() => 'extra'), 'night-light', 'do-not-disturb'];
        let index = 0;
        const toggles = layout.flatMap(slot => {
            if (slot !== 'extra')
                return builtins.get(slot);
            const title = titles[index++];
            return [...this._extras, it.wifi].filter(actor => actor && this._titleOf(actor) === title);
        });
        // Wi-Fi comes first unless extra-toggles gives it a place.
        const wifi = toggles.includes(it.wifi) ? null : it.wifi;
        const sequence = [it.outSlider, it.inSlider, it.brightness, this._rule, it.battery, wifi, ...toggles]
            .filter(actor => actor?.get_parent() === this._grid);
        const children = this._grid.get_children();
        const tail = children.slice(children.length - sequence.length);
        if (sequence.every((actor, i) => tail[i] === actor))
            return;
        for (const actor of sequence)
            this._grid.set_child_above_sibling(actor, null);
    }

    _styleSubmenus() {
        const it = this._items;
        for (const item of [it.outSlider, it.inSlider, it.brightness, it.wifi, it.bluetooth])
            item?.menu?.box?.add_style_class_name('norvi-qa-submenu');
    }

    _deviceAllowed(kind, label, isBt) {
        if (this._hidden.includes(label))
            return false;
        const wanted = kind === 'output' ? this._outputs : this._inputs;
        if (wanted.length === 0)
            return true;
        if (kind === 'output' && this._bluetoothOutputs && isBt)
            return true;
        return wanted.some(text => label.includes(text));
    }

    // Remember every device the menus have offered, so a settings page can
    // list devices that are not plugged in right now. The value says what
    // the device is: output, input, or bluetooth (an output). A sound card can
    // use one name for an output and an input, which reads "output,input".
    _rememberDevice(kind, label, isBt) {
        const type = kind === 'output' && isBt ? 'bluetooth' : kind;
        const seen = this._known[label]?.split(',') ?? [];
        if (seen.includes(type))
            return false;
        const output = kind === 'output' ? type : seen.find(other => other !== 'input');
        const input = kind === 'input' || seen.includes('input');
        this._known[label] = [output, input ? 'input' : null].filter(Boolean).join(',');
        return true;
    }

    _flushKnownDevices() {
        if (!this._settings || !this._known)
            return;
        this._writingKnown = true;
        try {
            this._settings.set_value('known-devices', new GLib.Variant('a{ss}', this._known));
        } finally {
            this._writingKnown = false;
        }
    }

    // Trim a slider's device pop-up to the configured devices. StreamSlider
    // calls _sync() after every device it adds or removes and whenever its
    // stream changes, so filtering there also covers headphones that connect
    // later. The device in use always stays listed (with its check mark), so
    // if the system lands on another device the pop-up still offers the way
    // back. The arrow shows only when there is a choice.
    _filterDevices(slider, kind) {
        if (typeof slider?._sync !== 'function' || !(slider._deviceItems instanceof Map))
            return;
        const active = this._active;
        const flagKey = kind === 'output' ? 'outSlider' : 'inSlider';
        const queueSlider = () => this._queueSync({[flagKey]: true});
        this._override(slider, '_sync', sync => {
            const apply = () => this._runSliderSync(slider, kind, sync);
            this._sliderSyncs[kind] = apply;
            return function () {
                if (!active())
                    return sync.call(this);
                if (typeof this._shouldBeVisible === 'function') {
                    const vis = Boolean(this._shouldBeVisible());
                    if (this.visible !== vis)
                        this.visible = vis;
                }
                queueSlider();
            };
        });
        this._sliderSyncs[kind]();
    }

    _runSliderSync(slider, kind, origSync) {
        slider.freeze_notify?.();
        try {
            origSync.call(slider);
            if (!this._active?.())
                return;
            const current = slider._stream ? slider._control.lookup_device_from_stream(slider._stream) : null;
            const currentId = current?.get_id();
            let shown = 0;
            let knownDirty = false;
            for (const [id, item] of slider._deviceItems) {
                const device = slider._lookupDevice(id);
                const label = device ? deviceLabel(device) : null;
                const isBt = device && kind === 'output' ? isBluetoothOutput(device) : false;
                const visible = id === currentId || (!!device && this._deviceAllowed(kind, label, isBt));
                if (item.visible !== visible)
                    item.visible = visible;
                if (device) {
                    const name = customName(this._names, this._nameKeys, label) ?? label;
                    if (item.label && item.label.text !== name)
                        item.label.text = name;
                    if (this._rememberDevice(kind, label, isBt))
                        knownDirty = true;
                }
                if (visible)
                    shown++;
            }
            const menuEnabled = shown > 1;
            if (slider.menuEnabled !== menuEnabled)
                slider.menuEnabled = menuEnabled;
            if (knownDirty)
                this._flushKnownDevices();
        } finally {
            slider.thaw_notify?.();
        }
    }

    // Replace object[name] with make(previous) and record how to undo it.
    _override(object, name, make) {
        const had = Object.hasOwn(object, name);
        const previous = object[name];
        const replacement = make(previous);
        object[name] = replacement;
        this._overrides.push({object, name, had, previous, replacement});
    }

    // Put back what each override replaced, unless something has since
    // wrapped it again; that wrapper keeps working because ours now passes
    // straight through.
    _restoreOverrides() {
        for (const {object, name, had, previous, replacement} of this._overrides.reverse()) {
            if (object[name] !== replacement)
                continue;
            if (had)
                object[name] = previous;
            else
                delete object[name];
        }
        this._overrides = [];
    }

    // One line under a slider: an optional "In use:" prefix, then the device.
    _deviceLabel() {
        const row = new St.BoxLayout({style_class: 'norvi-qa-device', x_expand: true});
        row._live = new St.Label({text: `${_('In use')}:`, style_class: 'norvi-qa-device-live', visible: false});
        row._name = new St.Label({x_expand: true});
        row._name.clutter_text.ellipsize = Pango.EllipsizeMode.END;
        row.add_child(row._live);
        row.add_child(row._name);
        return row;
    }

    // Put the device name under the slider track inside the slider row.
    _attachDevice(slider, label) {
        const sliderBin = slider?.slider?.get_parent();
        const row = sliderBin?.get_parent();
        if (!sliderBin || !row) {
            label.destroy();
            return null;
        }
        const index = row.get_children().indexOf(sliderBin);
        const column = new St.BoxLayout({
            orientation: Clutter.Orientation.VERTICAL,
            style_class: 'norvi-qa-slider-column',
            x_expand: true,
        });
        row.remove_child(sliderBin);
        column.add_child(sliderBin);
        column.add_child(label);
        row.insert_child_at_index(column, index);

        const aligned = [slider._iconButton, slider._menuButton].filter(Boolean)
            .map(button => [button, button.y_align]);
        for (const [button] of aligned)
            button.y_align = Clutter.ActorAlign.START;
        return {row, column, sliderBin, index, aligned};
    }

    _detachDevice({row, column, sliderBin, index, aligned}) {
        column.remove_child(sliderBin);
        row.remove_child(column);
        row.insert_child_at_index(sliderBin, index);
        column.destroy();
        for (const [button, align] of aligned)
            button.y_align = align;
    }

    _syncDevices() {
        if (!this._control)
            return;
        const sink = this._control.get_default_sink();
        const source = this._control.get_default_source();
        if (this._outDevice) {
            const outName = this._streamName(sink);
            if (this._outDevice._name.text !== outName)
                this._outDevice._name.text = outName;
        }
        if (this._inDevice) {
            const inName = this._streamName(source);
            if (this._inDevice._name.text !== inName)
                this._inDevice._name.text = inName;
        }
    }

    // What the line under a slider says about its device: the saved name for
    // the menu row's device, else GNOME's own description of the stream.
    _streamName(stream) {
        if (!stream)
            return '';
        const device = this._control.lookup_device_from_stream(stream);
        return customName(this._names, this._nameKeys, device ? deviceLabel(device) : null) ??
            customName(this._names, this._nameKeys, stream.get_description()) ?? stream.get_description() ?? '';
    }

    _place(menu) {
        const layout = Main.layoutManager;
        const index = layout.findIndexForActor(this._qs);
        const area = layout.getWorkAreaForMonitor(index >= 0 ? index : layout.primaryIndex);
        if (!area)
            return;
        const scale = St.ThemeContext.get_for_stage(global.stage).scale_factor;
        const inset = Math.round(INSET * scale);
        this._anchor.set_position(area.x + area.width - inset - 1, area.y + inset - 1);
        menu._boxPointer.setPosition(this._anchor,
            menu._boxPointer.text_direction === Clutter.TextDirection.RTL ? 0 : 1);
    }

    // -------------------------------------------------------------- teardown

    _teardown() {
        if (this._pollId)
            GLib.Source.remove(this._pollId);
        this._pollId = 0;
        if (this._placeId)
            global.compositor.get_laters().remove(this._placeId);
        this._placeId = 0;
        if (this._parkId)
            global.compositor.get_laters().remove(this._parkId);
        this._parkId = 0;
        if (this._syncLaterId)
            global.compositor.get_laters().remove(this._syncLaterId);
        this._syncLaterId = 0;

        const qs = this._qs;
        this._qs = null;
        if (!qs || !this._setupDone)
            return;
        this._setupDone = false;

        this._cancelMeterDelay();
        this._stopActivity();
        this._motion?.disconnectObject(this);
        this._motion = null;
        this._sheets?.destroy();
        this._sheets = null;
        for (const menu of [...this._neighbours]) {
            menu.close(PopupAnimation.NONE);
            this._dropNeighbour(menu);
        }
        this._menu.close(PopupAnimation.NONE);
        Main.panel._rightBox.disconnectObject(this);
        global.display.disconnectObject(this);
        this._menu.disconnectObject(this);
        this._grid.disconnectObject(this);
        this._control?.disconnectObject(this);
        this._control = null;
        for (const indicator of this._privacy)
            indicator.disconnectObject(this);
        qs._indicators.disconnectObject(this);
        this._reviewCancel?.cancel();
        this._reviewCancel = null;
        this._power?.disconnectObject(this);
        this._wifi?.disconnectObject(this);

        this._returnBattery();
        this._qs = qs;
        for (const indicator of [...this._barHomes.keys()])
            this._returnIndicator(indicator);
        this._removeBar();
        this._qs = null;

        // Sheet contents: parked items return with their own visibility.
        const layout = this._grid.layout_manager;
        for (const [child, span] of this._parked) {
            child.disconnectObject(this);
            reparent(child, () => this._grid.add_child(child));
            layout.child_set_property(this._grid, child, 'column-span', span);
        }
        this._parked.clear();
        for (const child of this._extras)
            child.disconnectObject(this);
        this._token = null;
        this._active = null;
        this._restoreOverrides();
        for (const slider of [this._items.outSlider, this._items.inSlider]) {
            for (const [id, item] of slider?._deviceItems ?? []) {
                if (!item.visible)
                    item.visible = true;
                const device = slider._lookupDevice?.(id);
                if (device && item.label) {
                    const label = deviceLabel(device);
                    if (item.label.text !== label)
                        item.label.text = label;
                }
            }
            if (typeof slider?._maybeShowInput === 'function')
                slider._maybeShowInput();
            else
                slider?._sync?.();
        }
        for (const record of this._deviceColumns)
            this._detachDevice(record);
        this._deviceColumns = [];
        for (const [toggle, title] of this._renamed)
            toggle.title = title;
        this._renamed.clear();
        const it = this._items;
        for (const item of [it.outSlider, it.inSlider, it.brightness, it.wifi, it.bluetooth, ...this._extras])
            item?.menu?.box?.remove_style_class_name('norvi-qa-submenu');
        this._rule.destroy();
        this._holder.destroy();
        const original = this._originalOrder.filter(child => child.get_parent() === this._grid);
        const later = this._grid.get_children().filter(child => !original.includes(child));
        for (const child of [...original, ...later])
            this._grid.set_child_above_sibling(child, null);

        this._menu.box.remove_style_class_name('norvi-qa-plate');
        this._menu._boxPointer.remove_style_class_name('norvi-qa-popup');
        this._anchor.destroy();

        // Panel button and top bar order.
        this._restoreBell();
        this._glyph.destroy();
        qs._indicators.show();
        qs.accessible_name = this._accessibleName;
        const box = Main.panel._rightBox;
        const origins = [...this._trailingOrigin].sort((a, b) => a[1] - b[1]);
        for (const [actor] of origins)
            actor.disconnectObject(this);
        for (const [actor, index] of origins) {
            if (index >= 0 && actor.get_parent() === box)
                box.set_child_at_index(actor, Math.min(index, box.get_n_children() - 1));
        }

        this._items = null;
        this._parked = null;
        this._holder = null;
        this._renamed = null;
        this._extras = null;
        this._trailingOrigin = null;
        this._originalOrder = null;
        this._privacy = null;
        this._sliderSyncs = null;
        this._pendingSync = null;
        this._ignoredStreamIds = null;
        this._neighbours = null;
        this._known = null;
        this._nameKeys = null;
        this._menu = this._grid = this._placeholder = null;
        this._rule = this._outDevice = this._inDevice = null;
        this._glyph = this._icon = this._dot = this._anchor = null;
    }
}
