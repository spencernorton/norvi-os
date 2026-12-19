// SPDX-License-Identifier: GPL-2.0-or-later
//
// Norvi Quick Access: GNOME Shell's own Quick Settings menu, trimmed, ordered
// and restyled as a NorviOS sheet that opens beside the clock panel. Nothing
// is rebuilt: every native item and service stays alive, so toggles that other
// extensions add through addExternalIndicator() keep working. Items outside
// the Quick Access set are only hidden, and disable() puts everything back.
import Clutter from 'gi://Clutter';
import Gio from 'gi://Gio';
import GLib from 'gi://GLib';
import Meta from 'gi://Meta';
import Pango from 'gi://Pango';
import St from 'gi://St';

import {Extension, gettext as _} from 'resource:///org/gnome/shell/extensions/extension.js';
import {PopupAnimation} from 'resource:///org/gnome/shell/ui/boxpointer.js';
import * as Main from 'resource:///org/gnome/shell/ui/main.js';
import {getMixerControl} from 'resource:///org/gnome/shell/ui/status/volume.js';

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

// Quick Settings item visibility is owned by each item's own logic (brightness,
// for example, rebuilds its menu only while visible), so items outside the
// Quick Access set are never hidden. They are parked in a hidden holder outside
// the grid instead, still updating themselves, and return with their column
// span on disable.

// The label GNOME's sound menus show for a device.
function deviceLabel(device) {
    const {description, origin} = device;
    return origin ? `${description} – ${origin}` : description;
}

// The name to show for a device whose system name is `label`: the best
// match in the saved renames (an exact name wins, then the longest name the
// label contains, the way output-devices and input-devices match), or null.
function customName(names, label) {
    if (!label)
        return null;
    if (names[label])
        return names[label];
    let best = null;
    for (const key of Object.keys(names)) {
        if (names[key] && label.includes(key) && (best === null || key.length > best.length))
            best = key;
    }
    return best === null ? null : names[best];
}

// PipeWire's Bluetooth cards carry a *-bluetooth icon and headphone or
// headset output ports.
function isBluetoothOutput(device) {
    return /bluetooth/.test(device.get_icon_name() ?? '') ||
        /^(headphone|headset)-output$/.test(device.get_port() ?? '');
}

export default class NorviQuickAccess extends Extension {
    enable() {
        this._settings = this.getSettings();
        // known-devices is only the list a settings page shows.
        this._settings.connectObject('changed', (_settings, key) => {
            if (key !== 'known-devices')
                this._queueReload();
        }, this);
        this._start();
    }

    disable() {
        if (this._reloadId)
            GLib.Source.remove(this._reloadId);
        this._reloadId = 0;
        this._settings?.disconnectObject(this);
        this._settings = null;
        this._teardown();
    }

    _queueReload() {
        if (this._reloadId)
            return;
        this._reloadId = GLib.idle_add(GLib.PRIORITY_DEFAULT, () => {
            this._reloadId = 0;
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

    _readSettings() {
        const s = this._settings;
        this._outputs = s.get_strv('output-devices');
        this._inputs = s.get_strv('input-devices');
        this._bluetoothOutputs = s.get_boolean('bluetooth-outputs');
        this._hidden = s.get_strv('hidden-devices');
        this._names = s.get_value('device-names').deepUnpack();
        this._extraTitles = s.get_strv('extra-toggles');
        this._titles = s.get_value('toggle-titles').deepUnpack();
        this._trailingKeys = s.get_strv('trailing-items');
    }

    _setup() {
        const qs = this._qs;
        this._readSettings();
        this._menu = qs.menu;
        this._grid = qs.menu._grid;
        this._placeholder = this._grid.layout_manager?._overlay ?? null;
        this._parked = new Map();
        this._renamed = new Map();
        this._overrides = [];
        // Each setup gets its own token. A wrapper that another extension has
        // since wrapped again cannot be removed, so every wrapper checks the
        // token and passes straight through once its setup is gone.
        const token = this._token = {};
        this._active = () => this._token === token;
        this._extras = [];
        this._trailingOrigin = new Map();
        this._bell = null;
        this._setupDone = true;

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
        this._filterDevices(this._items.outSlider, 'output');
        this._filterDevices(this._items.inSlider, 'input');

        // The microphone slider normally shows only while an app records.
        // Quick Access always shows it.
        const inSlider = this._items.inSlider;
        if (typeof inSlider._sync === 'function' && typeof inSlider._shouldBeVisible === 'function') {
            this._override(inSlider, '_shouldBeVisible', shouldBeVisible => function () {
                return active() ? this._stream != null : shouldBeVisible.call(this);
            });
            inSlider._sync();
        }

        for (const toggle of [this._items.bluetooth, this._items.nightLight, this._items.dnd])
            this._applyTitle(toggle);
        for (const child of this._grid.get_children())
            this._adopt(child);
        this._parkPending();
        // Items added later are parked just before the next frame, after the
        // adding code (QuickSettingsMenu sets the column span) has finished.
        this._grid.connectObject('child-added', (_grid, child) => {
            this._adopt(child);
            this._order();
            this._queuePark();
        }, this);
        this._order();
        this._styleSubmenus();

        this._control = getMixerControl();
        this._control.connectObject(
            'default-sink-changed', () => this._syncDevices(),
            'default-source-changed', () => this._syncPrivacy(),
            'stream-changed', () => this._syncPrivacy(),
            'state-changed', () => this._syncPrivacy(),
            // an application starts or stops recording
            'stream-added', () => this._syncPrivacy(),
            'stream-removed', () => this._syncPrivacy(),
            // re-filter the pop-ups when the device in use changes
            'active-output-update', () => this._items?.outSlider?._sync?.(),
            'active-input-update', () => this._items?.inSlider?._sync?.(),
            this);
        this._syncPrivacy();

        // Open in the clock panel's column instead of under the button.
        this._anchor = new St.Widget({width: 1, height: 1, reactive: false});
        Main.uiGroup.add_child(this._anchor);
        this._menu.connectObject('open-state-changed', (_menu, open) => {
            if (open)
                this._place();
        }, this);
        global.display.connectObject('workareas-changed', () => {
            if (this._menu.isOpen)
                this._place();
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
            indicator.connectObject('notify::visible', () => this._syncPrivacy(), this);
        this._syncPrivacy();
    }

    // Whether an application is recording. GNOME counts every capture
    // stream, but sound servers' own filter chains and loopbacks capture all
    // the time and belong to no client, so they would keep the dot lit for
    // good. Only streams with a client (it names the stream) count.
    _micLive() {
        if (!this._control || !this._items?.inSlider?._stream)
            return false;
        return this._control.get_source_outputs().some(output =>
            !!output.get_name() && !LEVEL_METERS.includes(output.get_application_id()));
    }

    _syncPrivacy() {
        if (!this._qs || !this._dot)
            return;
        const live = this._micLive() || this._privacy.some(indicator => indicator.visible);
        this._dot.visible = live;
        this._qs.accessible_name = live
            ? _('Quick Access, a microphone, camera or screen share is in use')
            : _('Quick Access');
        this._syncDevices();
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
        const tail = children.slice(children.length - group.length);
        if (group.every((actor, i) => tail[i] === actor))
            return;
        for (const actor of group)
            box.set_child_above_sibling(actor, null);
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

    // ----------------------------------------------------------------- sheet

    _kept(child) {
        return Object.values(this._items).includes(child) || this._extras.includes(child);
    }

    _applyTitle(toggle) {
        if (!toggle || this._renamed.has(toggle) || typeof toggle.title !== 'string')
            return;
        const title = this._titles[toggle.title];
        if (!title)
            return;
        this._renamed.set(toggle, toggle.title);
        toggle.title = title;
    }

    _adopt(child) {
        if (child === this._placeholder || child === this._rule)
            return;
        const title = this._renamed.get(child) ?? child.title;
        if (typeof title === 'string' && this._extraTitles.includes(title) && !this._extras.includes(child)) {
            this._extras.push(child);
            this._applyTitle(child);
            child.menu?.box?.add_style_class_name('norvi-qa-submenu');
            child.connectObject('destroy', () => this._forget(child), this);
        }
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
            this._grid.remove_child(child);
            this._holder.add_child(child);
            this._parked.set(child, span);
            child.connectObject('destroy', () => this._forget(child), this);
        }
    }

    _queuePark() {
        if (this._parkId)
            return;
        this._parkId = global.compositor.get_laters().add(Meta.LaterType.BEFORE_REDRAW, () => {
            this._parkId = 0;
            if (this._setupDone)
                this._parkPending();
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
    }

    _order() {
        const it = this._items;
        const rank = toggle => this._extraTitles.indexOf(this._renamed.get(toggle) ?? toggle.title);
        const extras = [...this._extras].sort((a, b) => rank(a) - rank(b));
        const sequence = [it.outSlider, it.inSlider, this._rule,
            it.bluetooth, ...extras, it.nightLight, it.dnd];
        for (const actor of sequence) {
            if (actor?.get_parent() === this._grid)
                this._grid.set_child_above_sibling(actor, null);
        }
    }

    _styleSubmenus() {
        const it = this._items;
        for (const item of [it.outSlider, it.inSlider, it.bluetooth])
            item?.menu?.box?.add_style_class_name('norvi-qa-submenu');
    }

    _deviceAllowed(kind, device) {
        const label = deviceLabel(device);
        if (this._hidden.includes(label))
            return false;
        const wanted = kind === 'output' ? this._outputs : this._inputs;
        if (wanted.length === 0)
            return true;
        if (kind === 'output' && this._bluetoothOutputs && isBluetoothOutput(device))
            return true;
        return wanted.some(text => label.includes(text));
    }

    // Remember every device the menus have offered, so a settings page can
    // list devices that are not plugged in right now. The value says what
    // the device is: output, input, or bluetooth (an output). A sound card can
    // use one name for an output and an input, which reads "output,input".
    _rememberDevice(kind, device) {
        const label = deviceLabel(device);
        const type = kind === 'output' && isBluetoothOutput(device) ? 'bluetooth' : kind;
        const known = this._settings?.get_value('known-devices').deepUnpack() ?? {};
        const seen = known[label]?.split(',') ?? [];
        if (seen.includes(type))
            return;
        const output = kind === 'output' ? type : seen.find(other => other !== 'input');
        const input = kind === 'input' || seen.includes('input');
        known[label] = [output, input ? 'input' : null].filter(Boolean).join(',');
        this._settings.set_value('known-devices', new GLib.Variant('a{ss}', known));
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
        const allowed = device => this._deviceAllowed(kind, device);
        const name = (item, device) => this._nameItem(item, device, kind);
        const active = this._active;
        this._override(slider, '_sync', sync => function () {
            sync.call(this);
            if (!active())
                return;
            const current = this._stream ? this._control.lookup_device_from_stream(this._stream) : null;
            const currentId = current?.get_id();
            let shown = 0;
            for (const [id, item] of this._deviceItems) {
                const device = this._lookupDevice(id);
                item.visible = id === currentId || (!!device && allowed(device));
                if (device)
                    name(item, device);
                if (item.visible)
                    shown++;
            }
            this.menuEnabled = shown > 1;
        });
        slider._sync();
    }

    // Show the saved name for a device in its menu row, and note the device.
    _nameItem(item, device, kind) {
        const label = deviceLabel(device);
        const name = customName(this._names, label) ?? label;
        if (item.label && item.label.text !== name)
            item.label.text = name;
        this._rememberDevice(kind, device);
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
        if (this._outDevice)
            this._outDevice._name.text = this._streamName(sink);
        if (this._inDevice) {
            this._inDevice._name.text = this._streamName(source);
            this._inDevice._live.visible = this._micLive();
        }
    }

    // What the line under a slider says about its device: the saved name for
    // the menu row's device, else GNOME's own description of the stream.
    _streamName(stream) {
        if (!stream)
            return '';
        const device = this._control.lookup_device_from_stream(stream);
        return customName(this._names, device ? deviceLabel(device) : null) ??
            customName(this._names, stream.get_description()) ?? stream.get_description() ?? '';
    }

    _place() {
        const layout = Main.layoutManager;
        const index = layout.findIndexForActor(this._qs);
        const area = layout.getWorkAreaForMonitor(index >= 0 ? index : layout.primaryIndex);
        if (!area)
            return;
        const scale = St.ThemeContext.get_for_stage(global.stage).scale_factor;
        const inset = Math.round(INSET * scale);
        this._anchor.set_position(area.x + area.width - inset - 1, area.y + inset - 1);
        this._menu._boxPointer.setPosition(this._anchor,
            this._menu._boxPointer.text_direction === Clutter.TextDirection.RTL ? 0 : 1);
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

        const qs = this._qs;
        this._qs = null;
        if (!qs || !this._setupDone)
            return;
        this._setupDone = false;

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

        // Sheet contents: parked items return with their own visibility.
        const layout = this._grid.layout_manager;
        for (const [child, span] of this._parked) {
            child.disconnectObject(this);
            this._holder.remove_child(child);
            this._grid.add_child(child);
            layout.child_set_property(this._grid, child, 'column-span', span);
        }
        this._parked.clear();
        for (const child of this._extras)
            child.disconnectObject(this);
        this._token = null;
        this._restoreOverrides();
        for (const slider of [this._items.outSlider, this._items.inSlider]) {
            for (const [id, item] of slider?._deviceItems ?? []) {
                item.visible = true;
                const device = slider._lookupDevice?.(id);
                if (device && item.label)
                    item.label.text = deviceLabel(device);
            }
            slider?._sync?.();
        }
        for (const record of this._deviceColumns)
            this._detachDevice(record);
        this._deviceColumns = [];
        for (const [toggle, title] of this._renamed)
            toggle.title = title;
        this._renamed.clear();
        const it = this._items;
        for (const item of [it.outSlider, it.inSlider, it.bluetooth, ...this._extras])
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
        this._menu = this._grid = this._placeholder = null;
        this._rule = this._outDevice = this._inDevice = null;
        this._glyph = this._icon = this._dot = this._anchor = null;
    }
}
