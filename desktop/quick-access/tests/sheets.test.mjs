// SPDX-License-Identifier: GPL-2.0-or-later
import assert from 'node:assert/strict';
import {register} from 'node:module';
import test from 'node:test';

const LOADER_SRC = `
export async function resolve(spec, ctx, next) {
    if (spec.startsWith('gi://') || spec.startsWith('resource:///org/gnome/shell/'))
        return {url: 'mock-gnome:' + encodeURIComponent(spec), shortCircuit: true};
    return next(spec, ctx);
}
export async function load(url, ctx, next) {
    if (!url.startsWith('mock-gnome:'))
        return next(url, ctx);
    const spec = decodeURIComponent(url.slice('mock-gnome:'.length));
    const names = spec.endsWith('/main.js') ? ['uiGroup'] : spec.endsWith('/boxpointer.js') ? ['PopupAnimation'] : ['default'];
    const from = 'globalThis.__SHEETS_TEST_MODULES__[' + JSON.stringify(spec) + ']';
    return {format: 'module', shortCircuit: true,
        source: names.map(n => n === 'default' ? 'export default ' + from + ';' : 'export const ' + n + ' = ' + from + '.' + n + ';').join('')};
}
`;
register(`data:text/javascript;base64,${Buffer.from(LOADER_SRC).toString('base64')}`);

class Emitter {
    handlers = [];
    connect(signal, callback) { this.handlers.push({signal, callback}); }
    connectObject(...args) {
        const owner = args.pop();
        for (let i = 0; i < args.length; i += 2)
            this.handlers.push({signal: args[i], callback: args[i + 1], owner});
    }
    disconnectObject(owner) { this.handlers = this.handlers.filter(h => h.owner !== owner); }
    emit(signal, ...args) {
        for (const h of [...this.handlers].filter(({signal: s}) => s === signal))
            h.callback(this, ...args);
    }
}

const timelines = new Set();
class Timeline extends Emitter {
    static new_for_actor(_actor, duration) { return Object.assign(new Timeline(), {duration, elapsed: 0}); }
    set_repeat_count(count) { this.repeat = count; }
    start() { timelines.add(this); }
    stop() { timelines.delete(this); }
    get_progress() { return Math.min(1, this.elapsed / this.duration); }
    get_elapsed_time() { return Math.min(this.duration, this.elapsed); }
}
// One frame of the display.
function frame(ms = 8) {
    for (const timeline of [...timelines]) {
        if (!timelines.has(timeline))
            continue;
        timeline.elapsed += ms;
        timeline.emit('new-frame');
        if (!timeline.repeat && timeline.elapsed >= timeline.duration && timelines.delete(timeline))
            timeline.emit('completed');
    }
}

class Actor extends Emitter {
    constructor(props = {}) {
        super();
        Object.assign(this, {x: 0, y: 0, width: 0, height: 0, opacity: 255, visible: true}, props);
        this.children = [];
        this.constraints = [];
        this.parent = null;
    }
    get mapped() { return this.visible && (!this.parent || this.parent.mapped); }
    get_parent() { return this.parent; }
    get_previous_sibling() { return this.parent.children[this.parent.children.indexOf(this) - 1] ?? null; }
    has_style_class_name(name) { return this.styles?.includes(name) ?? false; }
    get_children() { return [...this.children]; }
    contains(other) { return this === other || this.children.some(child => child.contains(other)); }
    add_child(child) { child.parent = this; this.children.push(child); }
    set_child_above_sibling(child, sibling) {
        this.children = this.children.filter(c => c !== child);
        this.children.splice(this.children.indexOf(sibling) + 1, 0, child);
    }
    destroy() { this.parent.children = this.parent.children.filter(c => c !== this); }
    get_allocation_box() { return {x1: this.x, y1: this.y, x2: this.x + this.width, y2: this.y + this.height}; }
    add_constraint(constraint) { this.constraints.push(constraint); }
    remove_constraint(constraint) { this.constraints = this.constraints.filter(c => c !== constraint); }
    set_clip(...clip) { this.clip = clip; }
    remove_clip() { this.clip = null; }
    set_offscreen_redirect(redirect) { this.redirect = redirect; }
    show() { this.visible = true; }
    hide() { this.visible = false; }
}

// A sheet that follows its contents until a size is set, and hangs from its
// top right corner.
class Box extends Actor {
    constructor(width, height) {
        super({width, height, natural: [width, height]});
        this.add_child(new Actor({x: 19, y: 19, width: width - 38, height: height - 38}));
    }
    get natural_width_set() { return this.set?.[0] >= 0; }
    get natural_height_set() { return this.set?.[1] >= 0; }
    get natural_width() { return this.set[0]; }
    get natural_height() { return this.set[1]; }
    set_size(width, height) {
        const right = this.x + this.width;
        this.set = [width, height];
        [this.width, this.height] = this.set.map((size, i) => size < 0 ? this.natural[i] : size);
        this.x = right - this.width;
    }
    get_theme_node() { return {get_padding: () => 18, get_border_width: () => 1}; }
}

class Pointer extends Actor {
    _border = new Actor();
    redirect = 'always';
    open() { this.visible = true; this.opacity = 255; this._muteInput = this._muteKeys = false; }
    close(animate, done) {
        if (!this.visible)
            return;
        this.closedWith = animate;
        this.visible = false;
        done();
    }
    ease({opacity}) { this.opacity = opacity; }
    remove_all_transitions() {}
}

const timers = new Map();
const pointer = [0, 0];
const motion = {enable_animations: true};
const uiGroup = new Actor();
let focus = null;
let lastTimer = 0;
globalThis.global = {get_pointer: () => pointer, stage: {get_key_focus: () => focus}};
globalThis.__SHEETS_TEST_MODULES__ = {
    'gi://Clutter': {
        OffscreenRedirect: {ALWAYS: 'always', AUTOMATIC_FOR_OPACITY: 'automatic'},
        Actor, Timeline, Constraint: class {}, AnimationMode: {}, Clone: class extends Actor {},
    },
    'gi://GLib': {
        PRIORITY_DEFAULT: 0, SOURCE_REMOVE: false, SOURCE_CONTINUE: true,
        timeout_add: (_priority, _ms, callback) => { timers.set(++lastTimer, callback); return lastTimer; },
        Source: {remove: id => timers.delete(id)},
    },
    'gi://GObject': {registerClass: (_info, cls) => cls},
    'gi://St': {Side: {TOP: 0, RIGHT: 1, BOTTOM: 2, LEFT: 3}, Settings: {get: () => motion}},
    'resource:///org/gnome/shell/ui/boxpointer.js': {PopupAnimation: {NONE: 0, FADE: 2}},
    'resource:///org/gnome/shell/ui/main.js': {uiGroup},
};
const {Sheets} = await import('../sheets.js');

function poll() {
    for (const [id, callback] of [...timers]) {
        if (!callback())
            timers.delete(id);
    }
}

class Menu extends Emitter {
    isOpen = false;
    constructor(manager, name, buttonX, width, height) {
        super();
        this.name = name;
        this.manager = manager;
        this.sourceActor = new Actor({x: buttonX, width: 30, height: 30});
        this.actor = this._boxPointer = new Pointer({visible: false});
        this.box = new Box(width, height);
        this.box.x = 1000 - width;
        this.box.y = 40;
        this.actor.add_child(this.box);
        uiGroup.add_child(this.actor);
        manager._menus.push(this);
    }
    open(animate) {
        if (this.isOpen || this.empty)
            return;
        this.isOpen = true;
        this._boxPointer.open(animate);
        const {activeMenu} = this.manager;
        this.manager.activeMenu = this;
        activeMenu?.close(2);
    }
    close(animate) {
        this._boxPointer.close(animate, () => this.emit('menu-closed'));
        if (!this.isOpen)
            return;
        this.isOpen = false;
        if (this.manager.activeMenu === this)
            this.manager.activeMenu = null;
    }
}

function setup() {
    uiGroup.children = [];
    timers.clear();
    timelines.clear();
    motion.enable_animations = true;
    focus = null;
    const manager = {
        _menus: [], activeMenu: null,
        _changeMenu(menu) { menu.open(2); },
    };
    const weather = new Menu(manager, 'weather', 900, 743, 417);
    const quick = new Menu(manager, 'quick', 930, 392, 237);
    const clock = new Menu(manager, 'clock', 960, 392, 2112);
    const other = new Menu(manager, 'other', 100, 200, 200);
    const sheets = new Sheets(manager);
    sheets.setMenus([weather, quick, clock]);
    return {manager, weather, quick, clock, other, sheets, menus: [weather, quick, clock]};
}

const echoes = () => uiGroup.children.filter(actor => actor.children.some(child => child.source));
const untouched = menu => {
    assert.deepEqual([menu.box.width, menu.box.height], menu.box.natural, `${menu.name} follows its contents`);
    const [child] = menu.box.children;
    assert.deepEqual([child.opacity, child.constraints.length, child.clip ?? null, child.handlers.length], [255, 0, null, 0], `${menu.name} contents`);
    assert.equal(menu._boxPointer.redirect, 'always');
};
const settle = () => { for (let i = 0; i < 60; i++) frame(); };

test('one sheet gives way to the next in a single frame, at the same size', () => {
    const {weather, quick, clock} = setup();
    quick.open(2);
    settle();
    // Twice round: a hand-off must not remember anything from the one before.
    for (const [from, to] of [[quick, clock], [clock, weather], [weather, quick], [quick, clock], [clock, quick]]) {
        to.open(2);
        assert.equal(from.isOpen, false);
        assert.equal(to._boxPointer.opacity, 1, 'laid out unseen');
        assert.equal(to._boxPointer._muteInput, true, 'and out of reach');
        assert.equal(from._boxPointer.visible && from._boxPointer.opacity, 255, 'still on screen');
        while (to._boxPointer.opacity === 1) {
            assert.equal(from._boxPointer.opacity, 255);
            frame();
        }
        assert.deepEqual([to._boxPointer.opacity, from._boxPointer.opacity], [255, 0]);
        assert.equal(to._boxPointer._muteInput, false);
        assert.equal(to._boxPointer.redirect, 'automatic', 'no buffer to replace while it resizes');
        assert.deepEqual([to.box.width, to.box.height], from.box.natural);
        const [echo] = echoes();
        assert.equal(echo.children[0].source, from.box.children[0]);
        assert.equal(echo.opacity, 255);
        assert.equal(to.box.children[0].opacity, 0);
        assert.equal(uiGroup.children.indexOf(echo), uiGroup.children.indexOf(to.actor) + 1);
        frame(100);
        assert.equal(from._boxPointer.visible, false, 'put away once dissolved');
        assert.equal(echoes().length, 0);
        assert.equal(to.box.x + to.box.width, 1000, 'hangs from the same corner');
        settle();
        for (const menu of [from, to])
            untouched(menu);
        assert.equal(timelines.size, 0);
    }
});

test('going back part-way, and leaving part-way, puts everything away', () => {
    for (const frames of [0, 1, 3, 6, 20]) {
        const {quick, clock, weather} = setup();
        quick.open(2);
        settle();
        clock.open(2);
        for (let i = 0; i < frames; i++)
            frame();
        quick.open(2);
        assert.deepEqual([quick.isOpen, clock.isOpen], [true, false]);
        frame();
        weather.open(2);
        settle();
        assert.deepEqual([quick, clock, weather].map(menu => menu._boxPointer.visible), [false, false, true]);
        assert.equal(weather._boxPointer.opacity, 255);
        clock.open(2);
        for (let i = 0; i < frames; i++)
            frame();
        clock.close(2);
        settle();
        for (const menu of [quick, clock, weather]) {
            assert.deepEqual([menu.isOpen, menu._boxPointer.visible], [false, false]);
            assert.equal(Object.hasOwn(menu._boxPointer, 'close'), false);
            untouched(menu);
        }
        assert.equal(echoes().length, 0);
        assert.equal(timelines.size, 0);
    }
});

test('a menu that refuses to open leaves the one before it usable', () => {
    const {quick, clock, weather} = setup();
    quick.open(2);
    settle();
    clock.open(2);
    weather.empty = true;
    weather.open(2);
    settle();
    assert.deepEqual([quick, clock, weather].map(menu => menu._boxPointer.visible), [false, true, false]);
    assert.deepEqual([clock.isOpen, clock._boxPointer.opacity, clock._boxPointer._muteInput], [true, 255, false]);
});

test('contents that go away during the hand-off are let go', () => {
    const {quick, weather} = setup();
    quick.open(2);
    settle();
    weather.open(2);
    for (let i = 0; i < 6; i++)
        frame();
    const [child] = weather.box.children;
    child.set_clip = child.remove_constraint = () => { throw new Error('used after it was destroyed'); };
    child.emit('destroy');
    settle();
    assert.equal(weather._boxPointer.opacity, 255);
    assert.equal(quick._boxPointer.visible, false);
    assert.equal(timelines.size, 0);
});

test('a size the menu sets itself survives the hand-off', () => {
    const {quick, clock} = setup();
    quick.open(2);
    settle();
    clock.box.set_size(392, 2112);
    clock.open(2);
    for (let i = 0; i < 6; i++)
        frame();
    clock.box.set_size(392, 1000);
    frame();
    assert.deepEqual(clock.box.set, [392, 1000]);
    settle();
    assert.deepEqual(clock.box.set, [392, 1000]);
    assert.equal(clock.box.children[0].opacity, 255);
    assert.equal(quick._boxPointer.visible, false);
});

test('without animations, or from another corner, the sheets just swap', () => {
    const {quick, clock} = setup();
    quick.open(2);
    motion.enable_animations = false;
    clock.open(2);
    settle();
    assert.equal(quick._boxPointer.visible, false);
    untouched(clock);
    motion.enable_animations = true;
    quick.box.x -= 3840;
    quick.open(2);
    for (let i = 0; i < 4; i++)
        frame();
    assert.equal(clock._boxPointer.visible, false);
    assert.equal(echoes().length, 0);
    untouched(quick);
});

test('the sheets just swap over a blur that cannot resize with them', () => {
    for (const followsResize of [undefined, true]) {
        const {quick, clock} = setup();
        const glass = new Actor({styles: ['bms-popup-blurred-widget'], followsResize});
        uiGroup.add_child(glass);
        uiGroup.set_child_above_sibling(glass, quick.actor);
        assert.equal(clock.actor.get_previous_sibling(), glass);
        quick.open(2);
        settle();
        clock.open(2);
        while (clock._boxPointer.opacity === 1)
            frame();
        assert.deepEqual([clock.box.width, clock.box.height], (followsResize ? quick : clock).box.natural);
        assert.equal(echoes().length, followsResize ? 1 : 0);
        assert.equal(quick._boxPointer.visible, Boolean(followsResize));
        settle();
        untouched(clock);
    }
});

test('crossing a button does not open its menu, stopping on it does', () => {
    const {manager, weather, quick, clock, other} = setup();
    clock.open(2);
    settle();
    const move = x => { pointer[0] = x; pointer[1] = 15; };
    move(945);
    manager._changeMenu(quick);
    for (const x of [935, 925])  {
        move(x);
        poll();
    }
    manager._changeMenu(weather);
    move(915);
    poll();
    assert.equal(manager.activeMenu, clock);
    poll();
    assert.equal(manager.activeMenu, weather);
    settle();
    // Back on the open menu's button before it slowed down.
    move(935);
    manager._changeMenu(quick);
    move(915);
    poll();
    poll();
    assert.equal(manager.activeMenu, weather);
    // The keyboard and menus outside the group do not wait.
    focus = quick.sourceActor;
    manager._changeMenu(quick);
    assert.equal(manager.activeMenu, quick);
    focus = null;
    manager._changeMenu(other);
    assert.equal(manager.activeMenu, other);
    // A menu opened in between does not give way to the button passed before it.
    weather.open(2);
    settle();
    move(935);
    manager._changeMenu(quick);
    other.open(2);
    poll();
    poll();
    assert.equal(manager.activeMenu, other);
    assert.equal(timers.size, 0);
});

test('a sheet that was never seen goes without a trace', () => {
    const {manager, weather, quick, other} = setup();
    weather.open(2);
    settle();
    quick.open(2);
    manager._changeMenu(other);
    // Quick Access had not been drawn yet: the sheet on screen is the one that
    // fades, as GNOME does it.
    assert.deepEqual([weather, quick].map(menu => menu._boxPointer.closedWith), [2, 0]);
    assert.deepEqual([weather, quick].map(menu => menu._boxPointer.visible), [false, false]);
    assert.equal(timers.size, 0);
});

test('a close() of another extension stays in place', () => {
    const {quick, clock} = setup();
    let closed = 0;
    const {close} = quick._boxPointer;
    const theirs = quick._boxPointer.close = function (...args) {
        closed++;
        close.apply(this, args);
    };
    quick.open(2);
    settle();
    clock.open(2);
    settle();
    assert.equal(quick._boxPointer.close, theirs);
    assert.equal(closed, 1);
});

test('letting go of the menus part-way restores them', () => {
    for (const frames of [0, 6]) {
        const {manager, quick, clock, menus, sheets} = setup();
        quick.open(2);
        settle();
        clock.open(2);
        for (let i = 0; i < frames; i++)
            frame();
        sheets.destroy();
        assert.equal(quick._boxPointer.visible, false);
        assert.equal(clock._boxPointer.opacity, 255);
        for (const menu of menus) {
            assert.equal(Object.hasOwn(menu, 'open') || Object.hasOwn(menu, 'close'), false);
            assert.equal(menu.handlers.length, 0);
            assert.equal(menu._boxPointer._border.visible, true);
            untouched(menu);
        }
        assert.equal(echoes().length, 0);
        assert.equal(timelines.size + timers.size, 0);
        manager._changeMenu(quick);
        assert.equal(manager.activeMenu, quick);
    }
});
