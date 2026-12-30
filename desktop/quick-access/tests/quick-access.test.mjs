// SPDX-License-Identifier: GPL-2.0-or-later
import assert from 'node:assert/strict';
import {existsSync, readFileSync} from 'node:fs';
import {register} from 'node:module';
import test from 'node:test';
import {fileURLToPath, pathToFileURL} from 'node:url';

const LOADER_SRC = `
const VIRTUAL = 'mock-gnome:';
export async function resolve(spec, ctx, next) {
    if (spec.startsWith('gi://') || spec.startsWith('resource:///org/gnome/shell/')) {
        const q = ctx.parentURL?.includes('?') ? ctx.parentURL.slice(ctx.parentURL.indexOf('?')) : '';
        return {url: VIRTUAL + encodeURIComponent(spec) + q, shortCircuit: true};
    }
    return next(spec, ctx);
}
export async function load(url, ctx, next) {
    if (!url.startsWith(VIRTUAL))
        return next(url, ctx);
    const raw = url.slice(VIRTUAL.length);
    const spec = decodeURIComponent(raw.includes('?') ? raw.slice(0, raw.indexOf('?')) : raw);
    const expr = 'globalThis.__QA_TEST_MODULES__[' + JSON.stringify(spec) + ']';
    if (spec === 'resource:///org/gnome/shell/extensions/extension.js')
        return {format: 'module', source: 'const m=' + expr + ';export const Extension=m.Extension;export const gettext=m.gettext;', shortCircuit: true};
    if (spec === 'resource:///org/gnome/shell/ui/boxpointer.js')
        return {format: 'module', source: 'const m=' + expr + ';export const PopupAnimation=m.PopupAnimation;', shortCircuit: true};
    if (spec === 'resource:///org/gnome/shell/ui/main.js')
        return {format: 'module', source: 'const m=' + expr + ';export const panel=m.panel;export const uiGroup=m.uiGroup;export const layoutManager=m.layoutManager;', shortCircuit: true};
    if (spec === 'resource:///org/gnome/shell/ui/status/volume.js')
        return {format: 'module', source: 'const m=' + expr + ';export const getMixerControl=m.getMixerControl;', shortCircuit: true};
    return {format: 'module', source: 'const m=' + expr + ';export default m.default;', shortCircuit: true};
}
`;
register(`data:text/javascript;base64,${Buffer.from(LOADER_SRC).toString('base64')}`);

const EXT_DIR = new URL('../', import.meta.url);
const EXT_URL = new URL('../extension.js', import.meta.url);

// hardware: {battery, wifi, backlight: is it there; connected: null, 'ethernet'
// or 'wifi'; client: whether NetworkManager has answered}
function createEnv(hardware = {}) {
    const counts = {
        getSourceOutputs: 0,
        lookupDevice: 0,
        knownGet: 0,
        knownSet: 0,
        menuBtnFlips: 0,
        labelWrites: 0,
        labelRedundant: 0,
        visibleWrites: 0,
        accessibleWrites: 0,
        restacks: 0,
        actorsCreated: 0,
    };
    const reset = () => {
        for (const k of Object.keys(counts))
            counts[k] = 0;
    };

    const emitters = new Set();
    const extActors = new Set();
    let trackActors = false;
    let sigSeq = 1;

    class Emitter {
        constructor() {
            this._handlers = new Map();
            this._freeze = 0;
            this._frozen = new Set();
            emitters.add(this);
        }
        connect(sig, cb) {
            const id = sigSeq++;
            this._handlers.set(id, {sig, cb, owner: null});
            return id;
        }
        disconnect(id) { this._handlers.delete(id); }
        connectObject(...args) {
            const owner = args[args.length - 1];
            for (let i = 0; i < args.length - 1; i += 2)
                this._handlers.set(sigSeq++, {sig: args[i], cb: args[i + 1], owner});
        }
        disconnectObject(owner) {
            for (const [id, h] of [...this._handlers.entries()]) {
                if (h.owner === owner)
                    this._handlers.delete(id);
            }
        }
        emit(sig, ...args) {
            for (const h of [...this._handlers.values()]) {
                if (h.sig === sig)
                    h.cb(this, ...args);
            }
        }
        freeze_notify() { this._freeze++; }
        thaw_notify() {
            if (this._freeze <= 0) return;
            this._freeze--;
            if (this._freeze === 0 && this._frozen.size > 0) {
                const props = [...this._frozen];
                this._frozen.clear();
                for (const p of props)
                    this.emit(`notify::${p}`);
            }
        }
        notify(prop) {
            if (this._freeze > 0) {
                this._frozen.add(prop);
                return;
            }
            this.emit(`notify::${prop}`);
        }
        bind_property(sp, target, tp, flags = 0) {
            const camel = p => p.replace(/-([a-z])/g, (_, c) => c.toUpperCase());
            const sk = camel(sp), tk = camel(tp);
            const sync = () => { target[tk] = this[sk]; };
            this.connect(`notify::${sp}`, sync);
            if (flags & 1) sync();
        }
    }

    let srcSeq = 1;
    const timeouts = new Map();
    const idles = new Map();
    const latersMap = new Map();
    const GLib = {
        PRIORITY_DEFAULT: 0,
        SOURCE_REMOVE: false,
        SOURCE_CONTINUE: true,
        timeout_add(_p, ms, cb) { const id = srcSeq++; cb.ms = ms; timeouts.set(id, cb); return id; },
        idle_add(_p, cb) { const id = srcSeq++; idles.set(id, cb); return id; },
        Source: {remove(id) { return timeouts.delete(id) || idles.delete(id); }},
        Variant: class Variant {
            constructor(sig, val) { this._sig = sig; this._val = JSON.parse(JSON.stringify(val)); }
            equal(other) { return this._sig === other._sig && JSON.stringify(this._val) === JSON.stringify(other._val); }
            recursiveUnpack() { return this._val; }
            deepUnpack() {
                if (this._key === 'known-devices') counts.knownGet++;
                return JSON.parse(JSON.stringify(this._val));
            }
        },
    };
    const Meta = {LaterType: {BEFORE_REDRAW: 4}};
    const laters = {
        add(_t, cb) { const id = srcSeq++; latersMap.set(id, cb); return id; },
        remove(id) { latersMap.delete(id); },
    };
    const flush = () => {
        for (let g = 0; g < 30 && (idles.size > 0 || latersMap.size > 0); g++) {
            for (const [id, cb] of [...idles.entries()]) {
                if (!idles.delete(id)) continue;
                if (cb() === GLib.SOURCE_CONTINUE) idles.set(id, cb);
            }
            for (const [id, cb] of [...latersMap.entries()]) {
                if (!latersMap.delete(id)) continue;
                if (cb() === GLib.SOURCE_CONTINUE) latersMap.set(id, cb);
            }
        }
    };

    // Let every timer up to this long run out once.
    const elapse = ms => {
        for (const [id, cb] of [...timeouts.entries()]) {
            if (cb.ms <= ms && cb() !== GLib.SOURCE_CONTINUE)
                timeouts.delete(id);
        }
    };

    const Clutter = {
        Constraint: class Constraint {},
        Timeline: class extends Emitter {
            static new_for_actor() { return new this(); }
            set_repeat_count(count) { this.repeat = count; }
            start() { this.playing = true; }
            stop() { this.playing = false; }
            is_playing() { return !!this.playing; }
            get_delta() { return this.delta; }
            tick(delta) {
                if (this.playing) {
                    this.delta = delta;
                    this.emit('new-frame');
                }
            }
        },
        ActorAlign: {FILL: 0, START: 1, CENTER: 2, END: 3},
        Orientation: {HORIZONTAL: 0, VERTICAL: 1},
        TextDirection: {LTR: 1, RTL: 2},
        BinLayout: class BinLayout {},
        BindConstraint: class BindConstraint {
            constructor(p = {}) { this.source = p.source ?? null; }
        },
    };
    const Pango = {EllipsizeMode: {END: 3}};

    class Actor extends Emitter {
        constructor(p = {}) {
            super();
            this._id = p._id ?? null;
            this._parent = null;
            this._children = [];
            this._constraints = p.constraints ? [p.constraints] : [];
            this._classes = new Set();
            this._visible = p.visible !== undefined ? Boolean(p.visible) : true;
            this._showOnParent = this._visible;
            this._accessibleName = p.accessible_name ?? '';
            this._isMenuButton = Boolean(p._isMenuButton);
            this._destroyed = false;
            this.layout_manager = p.layout_manager ?? null;
            this.y_align = p.y_align ?? Clutter.ActorAlign.FILL;
            this.text_direction = Clutter.TextDirection.LTR;
            counts.actorsCreated++;
            if (trackActors && !p._id) extActors.add(this);
        }
        get visible() { return this._visible; }
        set visible(v) {
            const b = Boolean(v);
            counts.visibleWrites++;
            if (this._visible === b) return;
            this._visible = b;
            if (!this._parent) this._showOnParent = b;
            if (this._isMenuButton) counts.menuBtnFlips++;
            this.notify('visible');
        }
        // Clutter shows an actor that gets a parent, unless it was hidden before
        // it had one.
        _parented() {
            if (this._showOnParent && !this._visible) {
                this._visible = true;
                this.notify('visible');
            }
        }
        show() { this.visible = true; }
        hide() { this.visible = false; }
        get accessible_name() { return this._accessibleName; }
        set accessible_name(v) {
            const s = v ?? '';
            counts.accessibleWrites++;
            if (this._accessibleName === s) return;
            this._accessibleName = s;
            this.notify('accessible-name');
        }
        get_parent() { return this._parent; }
        get_children() { return [...this._children]; }
        get_n_children() { return this._children.length; }
        get_constraints() { return [...this._constraints]; }
        add_child(c) {
            if (c._parent) c._parent.remove_child(c);
            c._parent = this;
            this._children.push(c);
            c._parented();
            this.emit('child-added', c);
        }
        remove_child(c) {
            const i = this._children.indexOf(c);
            if (i < 0) return;
            this._children.splice(i, 1);
            c._parent = null;
            this.emit('child-removed', c);
        }
        insert_child_at_index(c, idx) {
            if (c._parent) c._parent.remove_child(c);
            c._parent = this;
            this._children.splice(Math.min(idx, this._children.length), 0, c);
            c._parented();
            this.emit('child-added', c);
        }
        insert_child_below(c, sib) {
            if (c._parent) c._parent.remove_child(c);
            c._parent = this;
            const i = sib ? this._children.indexOf(sib) : 0;
            this._children.splice(i < 0 ? 0 : i, 0, c);
            c._parented();
            this.emit('child-added', c);
        }
        insert_child_above(c, sib) {
            if (c._parent) c._parent.remove_child(c);
            c._parent = this;
            const i = sib ? this._children.indexOf(sib) : this._children.length - 1;
            this._children.splice(i < 0 ? this._children.length : i + 1, 0, c);
            c._parented();
            this.emit('child-added', c);
        }
        set_child_above_sibling(c, sib) {
            counts.restacks++;
            const i = this._children.indexOf(c);
            if (i < 0) return;
            this._children.splice(i, 1);
            if (sib === null) this._children.push(c);
            else this._children.splice(this._children.indexOf(sib) + 1, 0, c);
        }
        set_child_at_index(c, idx) {
            const i = this._children.indexOf(c);
            if (i < 0) return;
            this._children.splice(i, 1);
            this._children.splice(Math.max(0, Math.min(idx, this._children.length)), 0, c);
        }
        add_style_class_name(cls) { this._classes.add(cls); }
        remove_style_class_name(cls) { this._classes.delete(cls); }
        has_style_class_name(cls) { return this._classes.has(cls); }
        set_position(x, y) { this.x = x; this.y = y; }
        destroy() {
            if (this._destroyed) return;
            this._destroyed = true;
            for (const c of [...this._children]) c.destroy();
            if (this._parent) this._parent.remove_child(this);
            this.emit('destroy');
            this._handlers.clear();
            extActors.delete(this);
        }
    }

    class Label extends Actor {
        constructor(p = {}) {
            super(p);
            this._text = p.text ?? '';
            this.clutter_text = {ellipsize: 0};
        }
        get text() { return this._text; }
        set text(v) {
            const s = v ?? '';
            counts.labelWrites++;
            if (this._text === s) { counts.labelRedundant++; return; }
            this._text = s;
        }
    }

    const St = {
        Widget: Actor,
        BoxLayout: class extends Actor {},
        Bin: class extends Actor {},
        Label,
        Icon: class extends Actor {},
        Button: class extends Actor {},
        ThemeContext: {get_for_stage: () => ({scale_factor: 1})},
    };
    const Gio = {
        icon_new_for_string: s => ({uri: s}),
        DBusCallFlags: {NONE: 0},
        Cancellable: class {
            cancel() { this._cancelled = true; }
            is_cancelled() { return !!this._cancelled; }
        },
        // UPower answers when the test says so.
        DBus: {system: {
            call(...args) { calls.push(args.at(-1)); },
            call_finish(result) {
                if (result === null)
                    throw new Error('no such service');
                return new GLib.Variant('(v)', [result]);
            },
        }},
    };
    const calls = [];
    const answerUPower = async result => {
        for (const callback of calls.splice(0))
            callback(Gio.DBus.system, result);
        await new Promise(resolve => setImmediate(resolve));
        flush();
    };

    class Settings extends Emitter {
        constructor() {
            super();
            this._data = {
                'output-devices': ['Analog Output – USB Audio'],
                'input-devices': ['Input 1 Mic – USB Audio'],
                'bluetooth-outputs': true,
                'device-names': {
                    'Analog Output – USB Audio': 'Desk DAC',
                    'Headphones – BT Audio': 'Wireless Headphones',
                },
                'hidden-devices': ['Digital Output (S/PDIF) – USB Audio'],
                'known-devices': {},
                'extra-toggles': ['Game Mode'],
                'hidden-controls': [],
                'toggle-layout': [],
                'available-toggles': {},
                'toggle-titles': {'Game Mode': 'Performance'},
                'trailing-items': ['weatherIndicator', 'quickSettings', 'dateMenu'],
            };
        }
        get_strv(k) { return [...(this._data[k] ?? [])]; }
        get_boolean(k) { return Boolean(this._data[k]); }
        get_value(k) {
            const v = new GLib.Variant('a{ss}', this._data[k] ?? {});
            v._key = k;
            return v;
        }
        set_value(k, v) {
            if (k === 'known-devices') counts.knownSet++;
            this._data[k] = JSON.parse(JSON.stringify(v._val));
            this.emit('changed', k);
        }
        set_strv(k, arr) { this._data[k] = [...arr]; this.emit('changed', k); }
        get_user_value(k) { return Object.hasOwn(this._data, k) ? this.get_value(k) : null; }
        reset(k) { delete this._data[k]; this.emit('changed', k); }
        set_boolean(k, val) { this._data[k] = Boolean(val); this.emit('changed', k); }
    }

    class Stream {
        constructor({id, description, name = '', appId = null, deviceId = null}) {
            this._id = id; this._desc = description; this._name = name;
            this._appId = appId; this._deviceId = deviceId;
        }
        get_id() { return this._id; }
        get_description() { return this._desc; }
        get_name() { return this._name; }
        get_application_id() { return this._appId; }
    }
    class MixerSink extends Stream {}
    MixerSink.$gtype = {name: 'GvcMixerSink'};
    class MixerSource extends Stream {}
    MixerSource.$gtype = {name: 'GvcMixerSource'};
    class MixerSinkInput extends Stream {}
    MixerSinkInput.$gtype = {name: 'GvcMixerSinkInput'};
    class MixerSourceOutput extends Stream {}
    MixerSourceOutput.$gtype = {name: 'GvcMixerSourceOutput'};
    class MixerEventRole extends Stream {}
    MixerEventRole.$gtype = {name: 'GvcMixerEventRole'};
    class UntypedStream extends Stream {}

    class UIDevice {
        constructor({id, description, origin = '', iconName = 'audio-card', port = ''}) {
            this._id = id; this.description = description; this.origin = origin;
            this._icon = iconName; this._port = port;
        }
        get_id() { return this._id; }
        get_icon_name() { return this._icon; }
        get_port() { return this._port; }
    }

    class MixerControl extends Emitter {
        constructor() {
            super();
            this._outputs = new Map();
            this._inputs = new Map();
            this._streams = new Map();
            this._defaultSink = null;
            this._defaultSource = null;
        }
        get_state() { return 1; }
        get_default_sink() { return this._defaultSink; }
        get_default_source() { return this._defaultSource; }
        get_source_outputs() {
            counts.getSourceOutputs++;
            return [...this._streams.values()].filter(s => s instanceof MixerSourceOutput || s instanceof UntypedStream);
        }
        lookup_output_id(id) { return this._outputs.get(id) ?? null; }
        lookup_input_id(id) { return this._inputs.get(id) ?? null; }
        lookup_stream_id(id) { return this._streams.get(id) ?? null; }
        lookup_device_from_stream(s) {
            counts.lookupDevice++;
            if (!s || s._deviceId == null) return null;
            return s instanceof MixerSink ? (this._outputs.get(s._deviceId) ?? null)
                : s instanceof MixerSource ? (this._inputs.get(s._deviceId) ?? null) : null;
        }
        addOutput(d) { this._outputs.set(d.get_id(), d); this.emit('output-added', d.get_id()); }
        removeOutput(id) { if (this._outputs.delete(id)) this.emit('output-removed', id); }
        addInput(d) { this._inputs.set(d.get_id(), d); this.emit('input-added', d.get_id()); }
        removeInput(id) { if (this._inputs.delete(id)) this.emit('input-removed', id); }
        addStream(s, silent = false) { this._streams.set(s.get_id(), s); if (!silent) this.emit('stream-added', s.get_id()); }
        changeStream(s) { this.emit('stream-changed', s.get_id()); }
        removeStream(id) { if (this._streams.delete(id)) this.emit('stream-removed', id); }
        setDefaultSink(s) {
            this._defaultSink = s;
            this.emit('default-sink-changed', s?.get_id() ?? 0);
            if (s?._deviceId != null) this.emit('active-output-update', s._deviceId);
        }
        setDefaultSource(s) {
            this._defaultSource = s;
            this.emit('default-source-changed', s?.get_id() ?? 0);
            if (s?._deviceId != null) this.emit('active-input-update', s._deviceId);
        }
    }

    class Slider extends Actor {
        constructor(ctrl, kind) {
            super({_id: `${kind}Slider`});
            this._control = ctrl;
            this._kind = kind;
            this._stream = null;
            this._menuEnabled = false;
            this._deviceItems = new Map();
            this.menu = {box: new Actor({_id: `${kind}Sub`})};
            const row = new St.BoxLayout({_id: `${kind}Row`});
            this.add_child(row);
            this._iconButton = new St.Button({_id: `${kind}Icon`});
            this.slider = new St.Widget({_id: `${kind}Track`});
            const bin = new St.Bin({_id: `${kind}Bin`});
            bin.add_child(this.slider);
            this._menuButton = new St.Button({_id: `${kind}MenuBtn`, _isMenuButton: true, visible: false});
            row.add_child(this._iconButton);
            row.add_child(bin);
            row.add_child(this._menuButton);
            this.bind_property('menu-enabled', this._menuButton, 'visible', 1);
        }
        get menuEnabled() { return this._menuEnabled; }
        set menuEnabled(v) {
            const b = Boolean(v);
            if (this._menuEnabled === b) return;
            this._menuEnabled = b;
            this.notify('menu-enabled');
        }
        get stream() { return this._stream; }
        set stream(s) { this._stream = s; if (s) this._connectStream(s); this._sync(); }
        _connectStream() {}
        _addDevice(id) {
            if (this._deviceItems.has(id)) return;
            const d = this._lookupDevice(id);
            if (!d) return;
            const name = d.origin ? `${d.description} – ${d.origin}` : d.description;
            const item = new Actor({_id: `item:${id}`});
            item.label = new Label({_id: `itemLabel:${id}`, text: name});
            this._deviceItems.set(id, item);
            this._sync();
        }
        _removeDevice(id) {
            this._deviceItems.get(id)?.destroy();
            if (this._deviceItems.delete(id)) this._sync();
        }
        _shouldBeVisible() { return this._stream != null; }
        _sync() {
            this.visible = this._shouldBeVisible();
            this.menuEnabled = this._deviceItems.size > 1;
        }
    }
    class OutputSlider extends Slider {
        constructor(ctrl) {
            super(ctrl, 'output');
            ctrl.connectObject('output-added', (_c, id) => this._addDevice(id),
                'output-removed', (_c, id) => this._removeDevice(id), this);
        }
        _lookupDevice(id) { return this._control.lookup_output_id(id); }
    }
    class InputSlider extends Slider {
        constructor(ctrl) {
            super(ctrl, 'input');
            this._showInput = false;
            ctrl.connectObject('input-added', (_c, id) => this._addDevice(id),
                'input-removed', (_c, id) => this._removeDevice(id),
                'stream-added', () => this._maybeShowInput(),
                'stream-removed', () => this._maybeShowInput(), this);
        }
        _connectStream() { this._maybeShowInput(); }
        _lookupDevice(id) { return this._control.lookup_input_id(id); }
        _maybeShowInput() {
            const skip = ['org.gnome.VolumeControl', 'org.PulseAudio.pavucontrol'];
            this._showInput = this._stream != null &&
                this._control.get_source_outputs().some(o => !skip.includes(o.get_application_id()));
            this._sync();
        }
        _shouldBeVisible() { return super._shouldBeVisible() && this._showInput; }
    }

    const control = new MixerControl();
    const outSlider = new OutputSlider(control);
    const inSlider = new InputSlider(control);
    control.connect('default-sink-changed', () => { outSlider.stream = control.get_default_sink(); });
    control.connect('default-source-changed', () => { inSlider.stream = control.get_default_source(); });
    control.connect('state-changed', () => {
        outSlider.stream = control.get_default_sink();
        inSlider.stream = control.get_default_source();
    });

    const placeholder = new Actor({_id: 'placeholder'});
    const spans = new Map();
    const grid = new Actor({
        _id: 'grid',
        layout_manager: {
            _overlay: placeholder,
            get_child_meta: (_g, c) => ({columnSpan: spans.get(c) ?? 1}),
            child_set_property: (_g, c, p, v) => { if (p === 'column-span') spans.set(c, v); },
        },
    });
    grid.add_child(placeholder);

    const makeToggle = (title, menu = false) => {
        const t = new Actor({_id: `toggle:${title}`});
        t.title = title;
        if (menu) t.menu = {box: new Actor({_id: `sub:${title}`})};
        return t;
    };
    const bluetooth = makeToggle('Bluetooth', true);
    const nightLight = makeToggle('Night Light');
    const dnd = makeToggle('Do Not Disturb');
    const bgApps = makeToggle('Background Apps', true);
    const wired = makeToggle('Wired', true);
    const wifi = makeToggle(hardware.client === false ? null : 'Wi-Fi', true);
    const brightness = makeToggle(undefined, true);
    const powerToggle = makeToggle('65%');
    const systemRow = new Actor({_id: 'systemRow'});
    const systemItem = new Actor({_id: 'systemItem'});
    const lock = new Actor({_id: 'lock'});
    for (const c of [powerToggle, lock]) systemRow.add_child(c);
    systemItem.add_child(systemRow);
    systemItem.powerToggle = powerToggle;
    const active = {ethernet: '802-3-ethernet', wifi: '802-11-wireless'}[hardware.connected];
    const connection = active ? {get_connection_type: () => active} : null;
    const nmClient = {
        networking_enabled: true,
        get_primary_connection: () => connection,
        get_active_connections: () => connection ? [connection] : [],
    };

    const menuBox = new Actor({_id: 'menuBox'});
    menuBox.add_child(grid);
    const boxPointer = new Actor({_id: 'boxPointer'});
    boxPointer.setPosition = () => {};
    const qsMenu = new Emitter();
    qsMenu._grid = grid;
    qsMenu.box = menuBox;
    qsMenu._boxPointer = boxPointer;
    qsMenu.isOpen = false;
    qsMenu.addItem = (it, span = 1) => { grid.add_child(it); spans.set(it, span); };
    qsMenu.insertItemBefore = (it, sib, span = 1) => { grid.insert_child_below(it, sib); spans.set(it, span); };
    qsMenu.open = () => { if (!qsMenu.isOpen) { qsMenu.isOpen = true; qsMenu.emit('open-state-changed', true); } };
    qsMenu.close = () => { if (qsMenu.isOpen) { qsMenu.isOpen = false; qsMenu.emit('open-state-changed', false); } };

    qsMenu.addItem(systemItem, 2);
    qsMenu.addItem(outSlider, 2);
    qsMenu.addItem(inSlider, 2);
    qsMenu.addItem(brightness, 2);
    qsMenu.addItem(wired, 1);
    qsMenu.addItem(wifi, 1);
    qsMenu.addItem(bluetooth, 1);
    qsMenu.addItem(nightLight, 1);
    qsMenu.addItem(dnd, 1);
    qsMenu.addItem(bgApps, 2);

    wifi._visible = !!hardware.wifi || hardware.client === false;
    brightness._visible = !!hardware.backlight;
    powerToggle._visible = !!hardware.battery;

    const qs = new Actor({_id: 'qs', accessible_name: 'System'});
    qs.container = new Actor({_id: 'qsContainer'});
    qs.menu = qsMenu;
    qs._indicators = new Actor({_id: 'qsIndicators', visible: true});
    qs.add_child(qs._indicators);
    qs._network = new Actor({_id: 'network'});
    qs._network._wirelessToggle = wifi;
    qs._network._client = hardware.client === false ? null : nmClient;
    qs._network.quickSettingsItems = [wired, wifi];
    qs._system = new Actor({_id: 'system'});
    qs._system.quickSettingsItems = [systemItem];
    qs._brightness = new Actor({_id: 'brightness'});
    qs._brightness.quickSettingsItems = [brightness];
    qs._darkMode = new Actor({_id: 'darkMode'});
    for (const c of [qs._brightness, qs._network, qs._darkMode, qs._system]) qs._indicators.add_child(c);
    qs._backgroundApps = {quickSettingsItems: [bgApps]};
    qs._volumeOutput = {quickSettingsItems: [outSlider]};
    qs._volumeInput = {quickSettingsItems: [inSlider]};
    qs._bluetooth = {quickSettingsItems: [bluetooth]};
    qs._nightLight = {quickSettingsItems: [nightLight]};
    qs._doNotDisturb = {quickSettingsItems: [dnd]};
    qs._remoteAccess = new Actor({_id: 'remoteAccess', visible: false});
    qs._camera = new Actor({_id: 'camera', visible: false});
    qs._location = new Actor({_id: 'location', visible: false});

    const clockBox = new Actor({_id: 'clockBox'});
    const bell = new Actor({_id: 'bell'});
    const pad = new Actor({_id: 'pad', constraints: new Clutter.BindConstraint({source: bell})});
    const clockDisplay = new Label({_id: 'clockDisplay', text: '12:00'});
    clockBox.add_child(pad);
    clockBox.add_child(clockDisplay);
    clockBox.add_child(bell);
    const dateMenu = {container: new Actor({_id: 'dateMenuContainer'}), _indicator: bell, _clockDisplay: clockDisplay};
    const weather = {container: new Actor({_id: 'weatherContainer'})};
    const rightBox = new Actor({_id: 'rightBox'});
    rightBox.add_child(dateMenu.container);
    rightBox.add_child(weather.container);
    rightBox.add_child(qs.container);

    const uiGroup = new Actor({_id: 'uiGroup'});
    const display = new Emitter();
    const settings = new Settings();
    const Main = {
        panel: {_rightBox: rightBox, statusArea: {quickSettings: qs, dateMenu, 'weatherIndicator': weather}},
        uiGroup,
        layoutManager: {primaryIndex: 0, findIndexForActor: () => 0, getWorkAreaForMonitor: () => ({x: 0, y: 32, width: 1920, height: 1048})},
    };
    class Extension {
        constructor() { this.path = fileURLToPath(EXT_DIR); }
        getSettings() { return settings; }
    }

    globalThis.global = {stage: {}, display, compositor: {get_laters: () => laters}};
    const motion = new Emitter();
    motion.enable_animations = true;
    St.Settings = {get: () => motion};
    globalThis.__QA_TEST_MODULES__ = {
        'gi://Gvc': {default: {MixerStreamState: {RUNNING: 1}}},
        'gi://Clutter': {default: Clutter},
        'gi://Gio': {default: Gio},
        'gi://GLib': {default: GLib},
        'gi://GObject': {default: {registerClass: (_meta, cls) => cls}},
        'gi://Meta': {default: Meta},
        'gi://Pango': {default: Pango},
        'gi://St': {default: St},
        'resource:///org/gnome/shell/extensions/extension.js': {Extension, gettext: s => s},
        'resource:///org/gnome/shell/ui/boxpointer.js': {PopupAnimation: {NONE: 0}},
        'resource:///org/gnome/shell/ui/main.js': Main,
        'resource:///org/gnome/shell/ui/status/volume.js': {getMixerControl: () => control},
    };

    const seedAudio = () => {
        const dac = new UIDevice({id: 1, description: 'Analog Output', origin: 'USB Audio'});
        const spdif = new UIDevice({id: 2, description: 'Digital Output (S/PDIF)', origin: 'USB Audio'});
        const hdmi = new UIDevice({id: 3, description: 'HDMI 1', origin: 'Display'});
        const dualOut = new UIDevice({id: 4, description: 'Card 1', origin: 'USB Audio'});
        const mic1 = new UIDevice({id: 11, description: 'Input 1 Mic', origin: 'USB Audio'});
        const dualIn = new UIDevice({id: 12, description: 'Card 1', origin: 'USB Audio'});
        const mic2 = new UIDevice({id: 13, description: 'Webcam Mic', origin: 'USB'});
        for (const d of [dac, spdif, hdmi, dualOut]) control.addOutput(d);
        for (const d of [mic1, dualIn, mic2]) control.addInput(d);
        const sinkDac = new MixerSink({id: 100, description: 'Analog Output – USB Audio', deviceId: 1});
        const sinkSpdif = new MixerSink({id: 101, description: 'Digital Output (S/PDIF) – USB Audio', deviceId: 2});
        const sinkHdmi = new MixerSink({id: 102, description: 'HDMI 1 – Display', deviceId: 3});
        const srcMic1 = new MixerSource({id: 200, description: 'Input 1 Mic – USB Audio', deviceId: 11});
        control.addStream(sinkDac, true);
        control.addStream(sinkSpdif, true);
        control.addStream(sinkHdmi, true);
        control.addStream(srcMic1, true);
        control.setDefaultSink(sinkDac);
        control.setDefaultSource(srcMic1);
        return {sinkDac, sinkSpdif, sinkHdmi, srcMic1};
    };

    const leaks = owner => {
        let sigs = 0;
        for (const e of emitters) {
            for (const h of e._handlers.values()) {
                if (h.owner === owner) sigs++;
            }
        }
        return {timeouts: timeouts.size, idles: idles.size, laters: latersMap.size, sigs, actors: extActors.size};
    };

    return {
        wifi, brightness, powerToggle, systemRow, answerUPower, nmClient, calls,
        counts, reset, flush, elapse, leaks, settings, control, qs, qsMenu, grid, rightBox, clockBox, motion, Gio,
        outSlider, inSlider, bluetooth, nightLight, dnd, bgApps, makeToggle, seedAudio,
        setTrack: v => { trackActors = v; },
        GLib, MixerSink, MixerSource, MixerSinkInput, MixerSourceOutput, MixerEventRole, UntypedStream, UIDevice,
    };
}

let loadSeq = 0;
async function loadExtension() {
    const mod = await import(`${EXT_URL.href}?run=${++loadSeq}`);
    return mod.default;
}

test('configuration remains exclusively in Settings (no prefs.js, schema intact)', () => {
    assert.equal(existsSync(fileURLToPath(new URL('prefs.js', EXT_DIR))), false);
    const meta = JSON.parse(readFileSync(new URL('metadata.json', EXT_DIR), 'utf8'));
    assert.equal(typeof meta.uuid, 'string');
    assert.match(meta.uuid, /^norvi-quick-access@/);
    assert.equal(meta['settings-schema'], 'org.gnome.shell.extensions.norvi-quick-access');
    const schema = readFileSync(new URL('schemas/org.gnome.shell.extensions.norvi-quick-access.gschema.xml', EXT_DIR), 'utf8');
    for (const key of ['output-devices', 'input-devices', 'bluetooth-outputs', 'device-names',
        'hidden-devices', 'known-devices', 'extra-toggles', 'toggle-layout', 'available-toggles',
        'toggle-titles', 'trailing-items', 'hidden-controls'])
        assert.match(schema, new RegExp(`name="${key}"`));
});

test('discover optional tiles, preserve original titles and honor slots for late providers', async () => {
    const env = createEnv();
    env.seedAudio();
    const NorviQuickAccess = await loadExtension();
    const ext = new NorviQuickAccess();
    const s = env.settings;
    const catalog = () => s.get_value('available-toggles').deepUnpack();
    const order = () => env.grid.get_children().filter(c => c.visible).map(c => c.title).filter(Boolean);
    let writes = 0;
    s.connect('changed', (_s, key) => { if (key === 'available-toggles') writes++; });
    ext.enable();
    env.flush();
    assert.deepEqual(catalog(), {Wired: ''});
    assert.deepEqual(order(), ['Bluetooth', 'Night Light', 'Do Not Disturb']);
    s.set_strv('extra-toggles', ['Game Mode', 'Wired']);
    s.set_strv('toggle-layout', ['do-not-disturb', 'extra', 'night-light', 'extra', 'bluetooth']);
    env.flush();
    assert.equal(writes, 1);
    assert.deepEqual(order(), ['Do Not Disturb', 'Night Light', 'Wired', 'Bluetooth']);

    const game = env.makeToggle('Game Mode');
    game.icon_name = 'gamepad-symbolic';
    env.qsMenu.addItem(game);
    env.flush();
    assert.deepEqual(catalog(), {Wired: '', 'Game Mode': 'gamepad-symbolic'});
    assert.deepEqual(order(), ['Do Not Disturb', 'Performance', 'Night Light', 'Wired', 'Bluetooth']);
    game.hide();
    env.flush();
    assert.deepEqual(catalog(), {Wired: ''});
    game.show();
    env.flush();
    assert.equal(writes, 4);
    s.set_strv('toggle-layout', ['extra', 'bluetooth', 'extra', 'bluetooth', 'night-light']);
    env.flush();
    assert.deepEqual(order(), ['Bluetooth', 'Performance', 'Wired', 'Night Light', 'Do Not Disturb']);
    assert.equal(writes, 4);
    game.destroy();
    env.flush();
    assert.deepEqual(catalog(), {Wired: ''});
    ext.disable();
    assert.deepEqual(catalog(), {});
    assert.deepEqual(env.leaks(ext), {timeouts: 0, idles: 0, laters: 0, sigs: 0, actors: 0});
});

test('a pending catalog refresh never touches a disposed grid during Shell shutdown', async () => {
    const env = createEnv();
    env.seedAudio();
    const NorviQuickAccess = await loadExtension();
    const ext = new NorviQuickAccess();
    ext.enable();
    env.flush();
    env.grid.destroy();
    env.grid.get_children = () => { throw new Error('grid was destroyed'); };
    env.qsMenu.box.destroy();
    env.flush();
    assert.deepEqual(env.settings._data['available-toggles'], {});
});

test('startup caches known-devices, preserves output,input ports, and batches writes', async () => {
    const env = createEnv();
    env.seedAudio();
    env.reset();
    env.setTrack(true);
    const NorviQuickAccess = await loadExtension();
    const ext = new NorviQuickAccess();
    ext.enable();
    env.flush();

    assert.equal(env.settings._data['known-devices']['Card 1 – USB Audio'], 'output,input');
    assert.equal(env.settings._data['known-devices']['Analog Output – USB Audio'], 'output');
    assert.equal(env.settings._data['known-devices']['Input 1 Mic – USB Audio'], 'input');
    assert.equal(env.counts.knownGet, 1);
    assert.equal(env.counts.knownSet, 2);
    assert.equal(ext._outDevice._name.text, 'Desk DAC');
    assert.equal(env.outSlider.menuEnabled, false);
    assert.equal(env.inSlider.menuEnabled, false);
    ext.disable();
});

test('playback stream churn does zero source-output scans, known-devices unpacks, or button bounces', async () => {
    const env = createEnv();
    const {sinkHdmi} = env.seedAudio();
    const NorviQuickAccess = await loadExtension();
    const ext = new NorviQuickAccess();
    ext.enable();
    env.flush();
    env.reset();

    for (let i = 0; i < 30; i++) {
        const s = new env.MixerSinkInput({id: 500 + i, description: `Player ${i}`, name: `P${i}`});
        env.control.addStream(s);
        env.control.changeStream(s);
        env.control.changeStream(s);
        env.control.removeStream(s.get_id());
        env.flush();
    }
    const ev = new env.MixerEventRole({id: 900, description: 'Bell', name: 'bell'});
    env.control.addStream(ev);
    env.control.changeStream(ev);
    env.control.changeStream(sinkHdmi);
    env.control.removeStream(ev.get_id());
    env.flush();

    assert.equal(ext._dot.visible, false);
    assert.equal(env.qs.accessible_name, 'Quick Access');
    assert.equal(env.counts.getSourceOutputs, 0);
    assert.equal(env.counts.knownGet, 0);
    assert.equal(env.counts.menuBtnFlips, 0);
    assert.equal(env.counts.labelWrites, 0);
    assert.equal(env.counts.visibleWrites, 0);
    ext.disable();
});

test('microphone privacy ignores loopbacks and level meters, tracks real and pre-existing recorders', async () => {
    const env = createEnv();
    env.seedAudio();
    // Client-less loopback and pre-existing recorder before enable()
    const loopback = new env.MixerSourceOutput({id: 300, description: 'Loopback', name: ''});
    const preRec = new env.MixerSourceOutput({id: 301, description: 'Pre', name: 'PreApp', appId: 'app.pre'});
    env.control.addStream(loopback, true);
    env.control.addStream(preRec, true);

    const NorviQuickAccess = await loadExtension();
    const ext = new NorviQuickAccess();
    ext.enable();
    env.flush();
    assert.equal(ext._dot.visible, true);
    assert.equal(ext._inDevice._live.visible, true);

    env.control.removeStream(preRec.get_id());
    env.flush();
    assert.equal(ext._dot.visible, false);
    assert.equal(ext._inDevice._live.visible, false);

    // Level meter stays off
    const meter = new env.MixerSourceOutput({id: 302, description: 'Meter', name: 'Meter', appId: 'org.gnome.VolumeControl'});
    env.control.addStream(meter);
    env.flush();
    assert.equal(ext._dot.visible, false);

    // Unnamed recording stream acquires name on stream-changed -> lights dot
    const rec = new env.MixerSourceOutput({id: 303, description: 'Rec', name: '', appId: 'app.rec'});
    env.control.addStream(rec);
    env.flush();
    assert.equal(ext._dot.visible, false);
    rec._name = 'Recorder';
    env.control.changeStream(rec);
    env.flush();
    assert.equal(ext._dot.visible, true);
    assert.equal(ext._inDevice._live.visible, true);
    assert.match(env.qs.accessible_name, /microphone/);

    // Camera indicator lights dot while mic is off without lighting In use
    env.control.removeStream(rec.get_id());
    env.flush();
    assert.equal(ext._dot.visible, false);
    env.qs._camera.show();
    env.flush();
    assert.equal(ext._dot.visible, true);
    assert.equal(ext._inDevice._live.visible, false);
    env.qs._camera.hide();
    env.flush();
    assert.equal(ext._dot.visible, false);

    // Untyped stream falls through fail-safe
    const untyped = new env.UntypedStream({id: 304, description: 'Raw', name: 'RawApp', appId: 'app.raw'});
    env.control.addStream(untyped);
    env.flush();
    assert.equal(ext._dot.visible, true);
    env.control.removeStream(untyped.get_id());
    env.flush();
    assert.equal(ext._dot.visible, false);

    ext.disable();
});

test('rapid device bursts coalesce, preserve hidden-active fallback, and flush on mid-burst menu open', async () => {
    const env = createEnv();
    const {sinkDac, sinkSpdif} = env.seedAudio();
    const NorviQuickAccess = await loadExtension();
    const ext = new NorviQuickAccess();
    ext.enable();
    env.flush();
    env.reset();

    const bt = new env.UIDevice({id: 5, description: 'Headphones', origin: 'BT Audio', iconName: 'audio-headphones-bluetooth', port: 'headphone-output'});
    const extra1 = new env.UIDevice({id: 6, description: 'Dock Out', origin: 'USB'});
    const extra2 = new env.UIDevice({id: 7, description: 'HDMI 2', origin: 'Display'});
    const sinkBt = new env.MixerSink({id: 105, description: 'Headphones – BT Audio', deviceId: 5});

    env.control.addOutput(bt);
    env.control.addOutput(extra1);
    env.control.addOutput(extra2);
    env.control.addStream(sinkBt);
    env.control.setDefaultSink(sinkBt);

    // Mid-burst open BEFORE flush must flush immediately
    env.qsMenu.open();
    assert.equal(ext._outDevice._name.text, 'Wireless Headphones');
    assert.equal(env.outSlider.menuEnabled, true);
    assert.equal(env.outSlider._deviceItems.get(5).label.text, 'Wireless Headphones');
    assert.equal(env.outSlider._deviceItems.get(2).visible, false);
    env.qsMenu.close();
    env.flush();

    assert.equal(env.counts.knownGet, 0);
    assert.equal(env.counts.knownSet, 1);
    assert.equal(env.counts.menuBtnFlips, 1);

    // Hidden S/PDIF stays listed while active, then vanishes when switching back
    env.control.setDefaultSink(sinkSpdif);
    env.flush();
    assert.equal(env.outSlider._deviceItems.get(2).visible, true);
    env.control.setDefaultSink(sinkDac);
    env.flush();
    assert.equal(env.outSlider._deviceItems.get(2).visible, false);
    assert.equal(ext._outDevice._name.text, 'Desk DAC');

    // Same-sink port change via active-output-update updates subtitle
    sinkDac._deviceId = 5;
    env.control.emit('active-output-update', 5);
    env.flush();
    assert.equal(ext._outDevice._name.text, 'Wireless Headphones');
    sinkDac._deviceId = 1;
    env.control.emit('active-output-update', 1);
    env.flush();
    assert.equal(ext._outDevice._name.text, 'Desk DAC');

    ext.disable();
});

test('late stray tiles and extra toggles park and order once without redundant restacking', async () => {
    const env = createEnv();
    env.seedAudio();
    const NorviQuickAccess = await loadExtension();
    const ext = new NorviQuickAccess();
    ext.enable();
    env.flush();
    env.reset();

    for (let i = 0; i < 8; i++)
        env.qsMenu.insertItemBefore(env.makeToggle(`Stray ${i}`), env.bgApps, 1);
    const extra = env.makeToggle('Game Mode', true);
    env.qsMenu.insertItemBefore(extra, env.bgApps, 1);
    env.flush();

    assert.equal(extra.title, 'Performance');
    assert.equal(extra.menu.box.has_style_class_name('norvi-qa-submenu'), true);
    assert.equal(env.counts.restacks <= 10, true, `expected <=10 restacks, got ${env.counts.restacks}`);

    // Adding more strays once already ordered should produce zero restacks
    env.reset();
    for (let i = 0; i < 4; i++)
        env.qsMenu.insertItemBefore(env.makeToggle(`More Stray ${i}`), env.bgApps, 1);
    env.flush();
    assert.equal(env.counts.restacks, 0);

    extra.destroy();
    ext.disable();
});

test('sound-key edits update in place without UI rebuilds; external known-devices reset refreshes cache', async () => {
    const env = createEnv();
    env.seedAudio();
    const NorviQuickAccess = await loadExtension();
    const ext = new NorviQuickAccess();
    env.setTrack(true);
    ext.enable();
    env.flush();
    env.reset();

    env.settings.set_value('device-names', new env.GLib.Variant('a{ss}', {'Analog Output – USB Audio': 'Studio DAC'}));
    env.flush();
    assert.equal(ext._outDevice._name.text, 'Studio DAC');
    assert.equal(env.outSlider._deviceItems.get(1).label.text, 'Studio DAC');

    env.settings.set_value('device-names', new env.GLib.Variant('a{ss}', {}));
    env.flush();
    assert.equal(ext._outDevice._name.text, 'Analog Output – USB Audio');

    env.settings.set_boolean('bluetooth-outputs', false);
    env.flush();
    assert.equal(env.counts.actorsCreated, 0);
    assert.equal(env.counts.restacks, 0);

    // External known-devices reset refreshes cache and repopulates on next sync
    env.settings.set_value('known-devices', new env.GLib.Variant('a{ss}', {}));
    env.control.emit('active-output-update', 1);
    env.control.emit('active-input-update', 11);
    env.flush();
    assert.equal(env.settings._data['known-devices']['Card 1 – USB Audio'], 'output,input');

    // Structural toggle-titles change reloads cleanly
    env.settings.set_value('toggle-titles', new env.GLib.Variant('a{ss}', {'Night Light': 'Warmth'}));
    env.flush();
    assert.equal(env.nightLight.title, 'Warmth');
    ext.disable();
    assert.equal(env.nightLight.title, 'Night Light');
});

test('disable/re-enable, mid-burst disable, active recording across disable, and startup-poll abort leave zero leaks', async () => {
    const env = createEnv();
    const {sinkDac} = env.seedAudio();
    env.setTrack(true);
    const NorviQuickAccess = await loadExtension();
    const ext = new NorviQuickAccess();

    // Active recording started while enabled keeps stock inSlider visible across disable
    ext.enable();
    env.flush();
    const rec = new env.MixerSourceOutput({id: 700, description: 'Call', name: 'Call', appId: 'app.call'});
    env.control.addStream(rec);
    env.flush();
    assert.equal(ext._dot.visible, true);
    // Queue pending laters right before disable
    env.control.changeStream(sinkDac);
    env.control.emit('active-output-update', 1);
    ext.disable();
    assert.deepEqual(env.leaks(ext), {timeouts: 0, idles: 0, laters: 0, sigs: 0, actors: 0});
    assert.equal(env.inSlider.visible, true);
    assert.equal(Object.hasOwn(env.outSlider, '_sync'), false);
    assert.equal(Object.hasOwn(env.inSlider, '_sync'), false);
    assert.equal(Object.hasOwn(env.inSlider, '_maybeShowInput'), false);

    env.control.removeStream(rec.get_id());
    assert.equal(env.inSlider.visible, false);

    // Startup-poll abort when _ready() is false
    const savedBg = env.qs._backgroundApps;
    env.qs._backgroundApps = null;
    ext.enable();
    assert.equal(env.leaks(ext).timeouts, 1);
    ext.disable();
    env.qs._backgroundApps = savedBg;
    assert.deepEqual(env.leaks(ext), {timeouts: 0, idles: 0, laters: 0, sigs: 0, actors: 0});
});

test('levels follow the open menu, motion setting, routes and mute without changing volume', async () => {
    const env = createEnv();
    const {sinkDac: sink, srcMic1: mic} = env.seedAudio();
    const {Gio, control, qsMenu, motion} = env;
    const Extension = await loadExtension();
    const ext = new Extension();
    const jobs = [];
    Gio.SubprocessFlags = {STDOUT_PIPE: 1, INHERIT_FDS: 128};
    Gio.Subprocess = {
        new(argv, flags) {
            assert.equal(flags & 128, 128, 'a helper start must not copy the Shell process');
            const job = {argv, get_stdout_pipe: () => job, force_exit() { this.exited = true; }};
            jobs.push(job);
            return job;
        },
    };
    Gio.Cancellable = class { cancel() { this.cancelled = true; } };
    Gio.DataInputStream = class {
        constructor({base_stream: job}) { this.job = job; }
        read_line_async(_priority, cancel, callback) {
            this.job.cancel = cancel;
            this.job.send = line => callback(this, line);
        }
        read_line_finish_utf8(line) { return [line]; }
    };
    let draws = 0;
    const arcs = [];
    for (const slider of [env.outSlider.slider, env.inSlider.slider]) {
        Object.assign(slider, {
            value: 0.6, maximumValue: 1.5,
            connect_after: slider.connect,
            get_surface_size: () => [216, 20],
            get_theme_node: () => ({get_length: name => name === '-barlevel-height' ? 6 : 8}),
            get_text_direction: () => 0,
            get_context: () => ({
                setSourceRGBA() {}, arc: (...args) => arcs.push(args), fill() {}, $dispose() {},
            }),
            queue_repaint() { draws++; this.emit('repaint'); },
        });
    }
    Object.assign(sink, {state: 1, volume: 100, get_name: () => 'test'});
    Object.assign(mic, {volume: 100, get_index: () => 42});
    ext.enable();
    env.flush();
    assert.equal(jobs.length, 0);
    // The helper waits until the sheet has settled, so passing over the button
    // or handing on to the next sheet never starts it.
    qsMenu.open();
    control.emit('stream-changed', sink.get_id());
    env.flush();
    env.elapse(100);
    assert.equal(jobs.length, 0);
    qsMenu.close();
    env.elapse(1000);
    assert.equal(jobs.length, 0);
    qsMenu.open();
    env.elapse(300);
    assert.deepEqual(jobs[0].argv.slice(-2), ['test.monitor', '']);
    const {clock, tracks: [out, input]} = ext._meter;
    jobs[0].send('0 0');
    assert.equal(clock.is_playing(), false);
    jobs[0].send('255 0');
    jobs[0].send('255 0');
    assert.equal(draws, 0);
    clock.tick(8);
    assert.equal(draws, 0);
    clock.tick(8);
    assert.equal(draws, 1);
    assert.ok(out.drawn > 0 && out.drawn < 0.2);
    for (let i = 0; i < 4; i++) {
        const prev = out.drawn;
        clock.tick(16);
        assert.ok(out.drawn > prev && out.drawn < 1);
    }
    const risen = out.drawn;
    assert.ok(risen > 0.7 && risen < 0.85);
    assert.equal(input.drawn, 0);
    for (let i = 0; i < 20; i++)
        clock.tick(16);
    assert.equal(out.drawn, 1);
    assert.equal(clock.is_playing(), false);
    const settledDraws = draws;
    jobs[0].send('255 0');
    assert.equal(clock.is_playing(), false);
    clock.tick(16);
    assert.equal(draws, settledDraws);
    assert.equal(Math.max(...arcs.map(([x, , r]) => x + r)), 80);
    assert.equal(env.outSlider.slider.value, 0.6);
    // Release more gently, settle at exact silence, and keep the same
    // response over 80 ms even if several frames were dropped.
    jobs[0].send('0 0');
    clock.tick(80);
    assert.ok(out.drawn < 1 && out.drawn > 1 - risen);
    clock.tick(500);
    assert.equal(out.drawn, 0);
    assert.equal(clock.is_playing(), false);
    jobs[0].send('255 0');
    clock.tick(80);
    assert.ok(Math.abs(out.drawn - risen) < 1e-6);
    jobs[0].send('0 0');
    clock.tick(16);
    assert.ok(out.drawn > 0 && out.drawn < 1);
    const level = new env.MixerSourceOutput({id: 210, name: 'Meter', appId: 'org.gnome.VolumeControl'});
    control.addStream(level);
    env.flush();
    assert.equal(jobs.length, 1);
    const recording = new env.MixerSourceOutput({id: 211, name: 'Voice'});
    recording.get_index = () => 99;
    const beforeInput = draws;
    control.addStream(recording);
    env.flush();
    assert.ok(jobs[0].cancel.cancelled && jobs[0].exited);
    assert.deepEqual(jobs[1].argv.slice(-3), ['test.monitor', '42', '99']);
    ext._meter.clock.tick(80);
    assert.equal(ext._meter.tracks[0].drawn, out.drawn);
    assert.equal(draws, beforeInput);
    jobs[0].send('255 255');
    clock.tick(16);
    assert.equal(clock.is_playing(), false);
    assert.equal(draws, beforeInput);
    jobs[1].send('0 0');
    ext._meter.clock.tick(500);
    assert.equal(ext._meter.tracks[0].drawn, 0);
    assert.equal(ext._meter.clock.is_playing(), false);
    assert.equal(ext._inDevice._live.visible, true);
    jobs[1].send('0 128');
    const micClock = ext._meter.clock;
    micClock.tick(16);
    assert.equal(draws, beforeInput + 2);
    assert.ok(ext._meter.tracks[1].drawn > 0 && ext._meter.tracks[1].drawn < 0.5);
    assert.equal(env.inSlider.slider.value, 0.6);
    mic.is_muted = true;
    control.emit('stream-changed', mic.get_id());
    env.flush();
    assert.deepEqual(jobs[2].argv.slice(-2), ['test.monitor', '']);
    assert.ok(jobs[1].exited);
    assert.equal(micClock.is_playing(), false);
    assert.equal(ext._meter.tracks[1].drawn, 0);
    assert.equal(ext._inDevice._live.visible, true);
    jobs[2].send('100 0');
    const reducedClock = ext._meter.clock;
    motion.enable_animations = false;
    motion.emit('notify::enable-animations');
    assert.ok(jobs[2].exited);
    assert.equal(reducedClock.is_playing(), false);
    motion.enable_animations = true;
    motion.emit('notify::enable-animations');
    jobs[3].send('100 0');
    const menuClock = ext._meter.clock;
    qsMenu.close();
    assert.ok(jobs[3].exited);
    assert.equal(menuClock.is_playing(), false);
    sink.state = 2;
    qsMenu.open();
    env.elapse(300);
    assert.equal(jobs.length, 4);
    sink.state = 1;
    control.emit('stream-changed', sink.get_id());
    env.flush();
    jobs[4].send(null);
    assert.ok(jobs[4].exited);
    control.emit('stream-changed', sink.get_id());
    env.flush();
    assert.equal(jobs.length, 5);
    qsMenu.close();
    qsMenu.open();
    env.elapse(300);
    ext.disable();
    assert.ok(jobs[5].exited);
    assert.equal(env.leaks(ext).sigs, 0);
});

// ------------------------------------------------------------------ hardware

const LAPTOP = {battery: true, wifi: true, backlight: true, connected: 'wifi'};
const idsOf = actor => actor.get_children().map(child => `${child._id}${child._visible ? '' : ' (hidden)'}`);

async function startWith(hardware, settings = {}) {
    const env = createEnv(hardware);
    env.seedAudio();
    // The other tests start from a sheet with one optional toggle.
    delete env.settings._data['hidden-controls'];
    Object.assign(env.settings._data, {'extra-toggles': []}, settings);
    const NorviQuickAccess = await loadExtension();
    const ext = new NorviQuickAccess();
    const before = {grid: idsOf(env.grid), indicators: idsOf(env.qs._indicators), row: idsOf(env.systemRow)};
    env.setTrack(true);
    ext.enable();
    env.flush();
    const shown = () => {
        const names = new Map([[env.outSlider, 'output'], [env.inSlider, 'input'], [env.brightness, 'brightness'],
            [env.powerToggle, 'battery'], [env.wifi, 'wifi'], [env.bluetooth, 'bluetooth'],
            [env.nightLight, 'night-light'], [env.dnd, 'do-not-disturb']]);
        return env.grid.get_children().filter(child => child.visible)
            .map(child => names.get(child) ?? child.title).filter(Boolean);
    };
    const bar = () => {
        const [first] = env.qs.get_children();
        return first.has_style_class_name?.('norvi-qa-glyph') || first === ext._glyph
            ? [] : first.get_children().slice(0, -1).map(child => child._id);
    };
    const hidden = () => env.settings._data['hidden-controls'];
    const stop = ({sameHardware = true} = {}) => {
        ext.disable();
        if (sameHardware)
            assert.deepEqual({grid: idsOf(env.grid), indicators: idsOf(env.qs._indicators), row: idsOf(env.systemRow)}, before);
        assert.equal(env.qs._indicators.visible, true);
        assert.deepEqual(env.leaks(ext), {timeouts: 0, idles: 0, laters: 0, sigs: 0, actors: 0});
    };
    return {env, ext, shown, bar, hidden, stop};
}

const SOUND = ['output', 'input'];
const BUILT_IN = ['bluetooth', 'night-light', 'do-not-disturb'];
const ARRANGED = {'extra-toggles': ['Wired'], 'toggle-layout': ['bluetooth', 'extra', 'night-light', 'do-not-disturb']};
const ARRANGED_TILES = ['bluetooth', 'Wired', 'night-light', 'do-not-disturb'];

test('each control follows its own hardware, in the sheet and in the bar', async () => {
    for (const battery of [true, false]) {
        for (const wifi of [true, false]) {
            for (const backlight of [true, false]) {
                const {env, shown, bar, hidden, stop} =
                    await startWith({battery, wifi, backlight, connected: 'ethernet'});
                assert.deepEqual(shown(), [...SOUND, ...backlight ? ['brightness'] : [],
                    ...battery ? ['battery'] : [], ...wifi ? ['wifi'] : [], ...BUILT_IN]);
                assert.deepEqual(bar(), [...wifi ? ['network'] : [], ...battery ? ['system'] : []]);
                assert.equal(env.qs._indicators.visible, false);
                assert.deepEqual(hidden(), []);
                stop();
            }
        }
    }
});

test('controls appear and leave while the desktop runs', async () => {
    const {env, ext, shown, bar, stop} = await startWith({connected: 'ethernet'});
    assert.equal(env.qs.get_children()[0], ext._glyph);
    for (let i = 0; i < 2; i++) {
        env.powerToggle.visible = env.wifi.visible = env.brightness.visible = true;
        env.flush();
        assert.deepEqual(shown(), [...SOUND, 'brightness', 'battery', 'wifi', ...BUILT_IN]);
        assert.deepEqual(bar(), ['network', 'system']);
        env.wifi.visible = false;
        env.flush();
        assert.deepEqual(bar(), ['system']);
        env.powerToggle.visible = env.brightness.visible = false;
        env.flush();
        assert.deepEqual(shown(), [...SOUND, ...BUILT_IN]);
        assert.deepEqual(bar(), []);
        assert.equal(env.qs.get_children()[0], ext._glyph);
        assert.deepEqual(idsOf(env.systemRow), ['toggle:65% (hidden)', 'lock']);
    }
    stop();
});

test('hidden-controls leaves out exactly what it names', async () => {
    const {env, shown, bar, stop} = await startWith(LAPTOP);
    const all = ['brightness', 'battery', 'wifi'];
    const icons = {wifi: 'network', battery: 'system'};
    for (const control of all) {
        env.settings.set_strv('hidden-controls', [control]);
        env.flush();
        assert.deepEqual(shown(), [...SOUND, ...all.filter(name => name !== control), ...BUILT_IN]);
        assert.deepEqual(bar(), ['network', 'system'].filter(icon => icon !== icons[control]));
    }
    env.settings.set_strv('hidden-controls', all);
    env.flush();
    assert.deepEqual(shown(), [...SOUND, ...BUILT_IN]);
    assert.deepEqual(bar(), []);
    // Asking for the tile brings it back, in the place it was given.
    env.settings.set_strv('toggle-layout', ['bluetooth', 'night-light', 'extra', 'do-not-disturb']);
    env.settings.set_strv('extra-toggles', ['Wi-Fi']);
    env.flush();
    assert.deepEqual(shown(), [...SOUND, 'bluetooth', 'night-light', 'wifi', 'do-not-disturb']);
    assert.deepEqual(bar(), ['network']);
    assert.ok('Wi-Fi' in env.settings._data['available-toggles']);
    stop();
});

test('an arranged sheet on a wired desktop keeps its look, once and for all', async () => {
    const {env, ext, shown, bar, hidden, stop} =
        await startWith({wifi: true, connected: 'ethernet'}, ARRANGED);
    const plain = () => {
        assert.deepEqual(shown(), [...SOUND, ...ARRANGED_TILES]);
        assert.deepEqual(bar(), []);
        assert.equal(env.qs.get_children()[0], ext._glyph);
    };
    plain(); // also before UPower has answered
    assert.equal(hidden(), undefined);
    const glyph = ext._glyph;
    await env.answerUPower(false);
    plain();
    assert.deepEqual(hidden(), ['wifi']);
    assert.equal(ext._glyph, glyph, 'nothing was rebuilt');
    // The user can bring it back, and it is never hidden again.
    env.settings.set_strv('hidden-controls', []);
    env.flush();
    assert.ok(shown().includes('wifi'));
    ext.disable();
    ext.enable();
    env.flush();
    assert.equal(env.calls.length, 0);
    assert.ok(shown().includes('wifi'));
    stop();
});

test('an arranged sheet gains Wi-Fi when leaving it out was not clearly a choice', async () => {
    for (const [hardware, answer, noted] of [
        [{wifi: true, connected: 'ethernet'}, true, []], // docked laptop
        [{wifi: true, connected: 'wifi'}, false, []], // online through Wi-Fi
        [{wifi: true, connected: 'ethernet'}, null, []], // UPower gave no answer
        [{wifi: true, connected: null}, false, undefined], // offline: decide next time
    ]) {
        const {env, shown, bar, hidden, stop} = await startWith(hardware, ARRANGED);
        await env.answerUPower(answer);
        assert.deepEqual(shown(), [...SOUND, 'wifi', ...ARRANGED_TILES]);
        assert.deepEqual(bar(), ['network']);
        assert.deepEqual(hidden(), noted);
        assert.equal(env.calls.length, 0);
        stop();
    }
});

test('an adapter or a layout that comes later is not mistaken for a choice', async () => {
    // Arranged on a computer without Wi-Fi; the adapter is plugged in later.
    let run = await startWith({connected: 'ethernet'}, ARRANGED);
    assert.deepEqual(run.hidden(), []);
    run.env.wifi.visible = true;
    run.env.flush();
    assert.ok(run.shown().includes('wifi'));
    run.stop({sameHardware: false});
    // Arranged after Wi-Fi was already in the sheet.
    run = await startWith({wifi: true, connected: 'ethernet'});
    for (const [key, value] of Object.entries(ARRANGED))
        run.env.settings.set_strv(key, value);
    run.env.flush();
    assert.deepEqual(run.shown(), [...SOUND, 'wifi', ...ARRANGED_TILES]);
    assert.equal(run.env.calls.length, 0);
    run.stop();
});

test('a renamed Wi-Fi tile keeps its name when GNOME writes the title again', async () => {
    const {env, stop} = await startWith(LAPTOP, {'toggle-titles': {'Wi-Fi': 'Wireless'}});
    assert.equal(env.wifi.title, 'Wireless');
    env.wifi.title = 'Wi-Fi';
    env.wifi.notify('title');
    env.flush();
    assert.equal(env.wifi.title, 'Wireless');
    stop();
    assert.equal(env.wifi.title, 'Wi-Fi');
});

test('settling a computer without Wi-Fi never closes an open sheet', async () => {
    const {env, hidden, stop} = await startWith({client: false}, ARRANGED);
    env.qsMenu.open();
    env.qs._network._client = env.nmClient;
    env.wifi.visible = false;
    env.flush();
    assert.equal(env.qsMenu.isOpen, true);
    assert.deepEqual(hidden(), []);
    env.qsMenu.close();
    env.flush();
    assert.deepEqual(hidden(), []);
    stop({sameHardware: false});
});

test('no network icon before NetworkManager has answered', async () => {
    const {env, bar, stop} = await startWith({client: false});
    assert.deepEqual(bar(), []);
    env.qs._network._client = env.nmClient;
    env.wifi.visible = false;
    env.flush();
    assert.deepEqual(bar(), []);
    stop({sameHardware: false});
});

test('a sheet that opens just before a rebuild for Wi-Fi stays open', async () => {
    const {env, ext, shown, stop} = await startWith({wifi: true, connected: 'ethernet'}, ARRANGED);
    env.calls.splice(0)[0](null, null); // no answer from UPower, so Wi-Fi stays
    await new Promise(resolve => setImmediate(resolve));
    ext._flushSync(); // the rebuild is queued now
    env.qsMenu.open();
    env.flush();
    assert.equal(env.qsMenu.isOpen, true);
    assert.ok(!shown().includes('wifi'));
    env.qsMenu.close();
    env.flush();
    assert.ok(shown().includes('wifi'));
    // A changed setting still applies at once.
    env.qsMenu.open();
    env.settings.set_strv('hidden-controls', ['wifi']);
    env.flush();
    assert.ok(!shown().includes('wifi'));
    stop();
});

test('NetworkManager answering late still gives Wi-Fi its place', async () => {
    const {env, shown, bar, stop} = await startWith({wifi: true, client: false, connected: 'wifi'},
        {'extra-toggles': ['Wi-Fi'], 'toggle-layout': ['bluetooth', 'night-light', 'extra', 'do-not-disturb'],
            'hidden-controls': ['wifi']});
    assert.deepEqual(shown(), [...SOUND, ...BUILT_IN]);
    env.qs._network._client = env.nmClient;
    env.wifi.title = 'Wi-Fi';
    env.wifi.notify('title');
    env.flush();
    assert.deepEqual(shown(), [...SOUND, 'bluetooth', 'night-light', 'wifi', 'do-not-disturb']);
    assert.deepEqual(bar(), ['network']);
    stop({sameHardware: false});
});

test('turning Quick Access off while UPower is asked changes nothing afterwards', async () => {
    const {env, hidden, stop} = await startWith({wifi: true, connected: 'ethernet'}, ARRANGED);
    assert.equal(env.calls.length, 1);
    stop();
    await env.answerUPower(false);
    assert.equal(hidden(), undefined);
});
