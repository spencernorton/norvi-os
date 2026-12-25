// SPDX-License-Identifier: GPL-2.0-or-later
//
// The menus at the right end of the bar (weather, Quick Access and the clock)
// open in one corner, so moving between them should look like one sheet that
// changes its contents and size. GNOME fades one menu out while it fades the
// next one in: both sheets are see-through half way, and the desktop flashes
// through them. Here the outgoing sheet stays up while the next one is laid
// out unseen. Then they trade places in a single frame, at the same size, and
// the new sheet grows or shrinks to its own size while the old contents
// dissolve into its own.
import Clutter from 'gi://Clutter';
import GLib from 'gi://GLib';
import GObject from 'gi://GObject';
import St from 'gi://St';

import {PopupAnimation} from 'resource:///org/gnome/shell/ui/boxpointer.js';
import * as Main from 'resource:///org/gnome/shell/ui/main.js';

const RESIZE_MS = 200;
const REVEAL_MS = 140;
const DISSOLVE_MS = 90;
// A pointer on its way to another button is not asking for the one it crosses.
// Wait until it slows below about 0.2 px/ms, or has stayed this long.
const POINTER_POLL_MS = 16;
const POINTER_SLOW_PX = 3;
const POINTER_STAY_MS = 96;

// Keeps a child of the sheet where it will end up, relative to the sheet's
// fixed top right corner, so resizing the sheet never lays out its contents.
const Hold = GObject.registerClass({
    GTypeName: 'NorviQuickAccessHold',
}, class Hold extends Clutter.Constraint {
    vfunc_update_allocation(_actor, allocation) {
        const {x1, y1, x2, y2} = this.box;
        allocation.x1 = x1 + this.shift;
        allocation.x2 = x2 + this.shift;
        allocation.y1 = y1;
        allocation.y2 = y2;
    }
});

// Where an actor is laid out on the stage, without the scaling that GNOME
// applies while a menu opens.
function frameOf(actor) {
    const {x1, y1, x2, y2} = actor.get_allocation_box();
    let [x, y] = [x1, y1];
    for (let parent = actor.get_parent(); parent; parent = parent.get_parent()) {
        const origin = parent.get_allocation_box();
        x += origin.x1;
        y += origin.y1;
    }
    return {x: Math.round(x), y: Math.round(y), width: Math.round(x2 - x1), height: Math.round(y2 - y1)};
}

// What a sheet shows: its children, where they are and how opaque.
function contentsOf(box) {
    return box.get_children().filter(child => child.mapped)
        .map(child => ({child, box: child.get_allocation_box(), opacity: child.opacity}));
}

// Whether two sheets hang from the same corner. The clock panel can also open
// on another display, where there is nothing to grow out of.
function shareCorner(a, b) {
    return Math.abs(a.x + a.width - b.x - b.width) <= 2 && Math.abs(a.y - b.y) <= 2;
}

// Whether the blur behind a menu can resize with it. Blur my Shell's own, and
// window glass up to 1.5.0, keep the old size until the menu is still.
function canResize({actor}) {
    const glass = actor.get_previous_sibling();
    return !glass?.has_style_class_name?.('bms-popup-blurred-widget') || glass.followsResize === true;
}

// The contents of the sheet that was replaced, dissolving over the new one.
// The old menu has closed by now. It stays mapped but unseen until this is
// done, because a clone of an unmapped actor maps it again for every frame.
class Echo {
    constructor(menu, contents, frame, above, done) {
        this.menu = menu;
        this.frame = frame;
        this._done = done;
        this._actor = new Clutter.Actor({x: frame.x, y: frame.y, width: frame.width, height: frame.height});
        for (const {child, box, opacity} of contents) {
            this._actor.add_child(new Clutter.Clone({
                source: child, opacity,
                x: box.x1, y: box.y1, width: box.x2 - box.x1, height: box.y2 - box.y1,
            }));
        }
        Main.uiGroup.add_child(this._actor);
        Main.uiGroup.set_child_above_sibling(this._actor, above);
    }

    draw(sheet, inset, opacity) {
        this._actor.set_clip(sheet.x + inset.left - this.frame.x, sheet.y + inset.top - this.frame.y,
            Math.max(0, sheet.width - inset.left - inset.right),
            Math.max(0, sheet.height - inset.top - inset.bottom));
        this._actor.opacity = opacity;
    }

    destroy() {
        this._actor.destroy();
        this._done();
    }
}

// Resizes an open sheet from the previous sheet's size to its own, while the
// previous contents dissolve.
class Resize {
    constructor(menu, from, to, echo, done) {
        const box = this._box = menu.box;
        this._done = done;
        this._pointer = menu._boxPointer;
        this._from = from;
        this._to = to;
        this._echo = echo;
        // GNOME paints menus through a buffer of their size, which would have
        // to be replaced in every frame. A solid sheet looks the same without.
        this._pointer.set_offscreen_redirect(Clutter.OffscreenRedirect.AUTOMATIC_FOR_OPACITY);
        const node = box.get_theme_node();
        const inset = side => node.get_padding(side) + node.get_border_width(side);
        this._inset = {
            left: inset(St.Side.LEFT), right: inset(St.Side.RIGHT),
            top: inset(St.Side.TOP), bottom: inset(St.Side.BOTTOM),
        };
        this._fixed = this._size();
        this._held = box.get_children().filter(child => child.visible).map(child => {
            const hold = new Hold();
            hold.box = child.get_allocation_box();
            hold.shift = 0;
            child.add_constraint(hold);
            child.connectObject('destroy', () => {
                this._held = this._held.filter(held => held.child !== child);
            }, this);
            return {child, hold, opacity: child.opacity};
        });
        this._clock = Clutter.Timeline.new_for_actor(box, RESIZE_MS);
        this._clock.progress_mode = Clutter.AnimationMode.EASE_OUT_CUBIC;
        this._clock.connect('new-frame', () => this._draw());
        this._clock.connect('completed', () => this.finish());
        this._draw();
        this._clock.start();
    }

    // Where the sheet will end up, and where it is drawn in this frame.
    get target() {
        return this._to;
    }

    get frame() {
        const [width, height] = this._last;
        return {x: this._to.x + this._to.width - width, y: this._to.y, width, height};
    }

    // What the sheet shows, in its final place, as far as it has appeared.
    get contents() {
        return this._held.filter(({child}) => child.mapped)
            .map(({child, hold}) => ({child, box: hold.box, opacity: child.opacity}));
    }

    // Let go of the previous menu, because it is opening again or gone.
    forget(menu) {
        if (this._echo?.menu === menu)
            this._endEcho();
    }

    _endEcho() {
        const echo = this._echo;
        this._echo = null;
        echo?.destroy();
    }

    // The size set on the box, or -1 where it follows its contents.
    _size() {
        const box = this._box;
        return [box.natural_width_set ? box.natural_width : -1,
            box.natural_height_set ? box.natural_height : -1];
    }

    _draw() {
        const {_box: box, _from: from, _to: to, _inset: inset} = this;
        const size = this._size();
        if (this._last && (size[0] !== this._last[0] || size[1] !== this._last[1])) {
            // The menu set its own size meanwhile, as the clock panel does
            // when its display changes. Keep it, and stop if it is a new one.
            this._fixed = size;
            if (size[0] !== to.width || size[1] !== to.height) {
                this.finish();
                return;
            }
        }
        const progress = this._clock.get_progress();
        const width = Math.round(from.width + (to.width - from.width) * progress);
        const height = Math.round(from.height + (to.height - from.height) * progress);
        const shift = width - to.width;
        const elapsed = this._clock.get_elapsed_time();
        const shown = Math.min(1, elapsed / REVEAL_MS);
        box.set_size(width, height);
        this._last = [width, height];
        for (const {child, hold, opacity} of this._held) {
            hold.shift = shift;
            child.set_clip(inset.left - hold.box.x1 - shift, inset.top - hold.box.y1,
                Math.max(0, width - inset.left - inset.right),
                Math.max(0, height - inset.top - inset.bottom));
            child.opacity = Math.round(opacity * shown);
        }
        const left = 1 - elapsed / DISSOLVE_MS;
        if (left > 0)
            this._echo?.draw(this.frame, inset, Math.round(this._pointer.opacity * left));
        else
            this._endEcho();
    }

    finish() {
        const clock = this._clock;
        if (!clock)
            return;
        this._clock = null;
        clock.stop();
        this._endEcho();
        this._pointer.set_offscreen_redirect(Clutter.OffscreenRedirect.ALWAYS);
        this._box.set_size(...this._fixed);
        for (const {child, hold, opacity} of this._held) {
            child.disconnectObject(this);
            child.remove_constraint(hold);
            child.remove_clip();
            child.opacity = opacity;
        }
        this._held = [];
        this._done();
    }
}

export class Sheets {
    constructor(manager) {
        this._manager = manager;
        this._menus = new Map();
        this._swap = null;
        this._pointer = null;
        this._motion = St.Settings.get();
        this._undo = this._replace(manager, '_changeMenu', changeMenu => menu => this._point(menu, changeMenu));
    }

    // Share one sheet between these menus, and no others.
    setMenus(menus) {
        for (const menu of [...this._menus.keys()].filter(known => !menus.includes(known)))
            this._drop(menu);
        for (const menu of menus.filter(known => !this._menus.has(known)))
            this._add(menu);
    }

    destroy() {
        this._forgetPointer();
        this.setMenus([]);
        this._undo();
    }

    _replace(object, name, make) {
        const had = Object.hasOwn(object, name);
        const previous = object[name];
        let active = true;
        const replacement = (...args) => active ? make(previous.bind(object))(...args) : previous.apply(object, args);
        object[name] = replacement;
        return () => {
            active = false;
            // Something else has wrapped this one since; it now passes through.
            if (object[name] !== replacement)
                return;
            if (had)
                object[name] = previous;
            else
                delete object[name];
        };
    }

    _add(menu) {
        const undo = [
            this._replace(menu, 'open', open => animate => this._open(menu, open, animate)),
            this._replace(menu, 'close', close => animate => this._close(menu, close, animate)),
        ];
        this._menus.set(menu, {undo, resize: null, prepared: false});
        // The canvas for a menu's arrow is drawn and uploaded again whenever
        // the size changes. These sheets have no arrow, so it is empty.
        menu._boxPointer._border.hide();
        menu.connectObject(
            // A sheet that closes part way through keeps its size until it is gone.
            'menu-closed', () => this._settle(menu),
            'destroy', () => this._drop(menu, true), this);
    }

    _drop(menu, destroyed = false) {
        const entry = this._menus.get(menu);
        if (!entry)
            return;
        if (this._pointer?.menu === menu)
            this._forgetPointer();
        const swap = this._swap;
        if (swap && (swap.next === menu || swap.shown?.menu === menu)) {
            this._cancelSwap();
            if (swap.shown && !(destroyed && swap.shown.menu === menu))
                this._release(swap.shown, PopupAnimation.NONE);
            if (!(destroyed && swap.next === menu))
                this._show(swap.next);
        }
        this._forget(menu);
        if (!destroyed) {
            this._settle(menu);
            menu.disconnectObject(this);
            menu._boxPointer._border.show();
            for (const undo of entry.undo)
                undo();
        }
        this._menus.delete(menu);
    }

    _settle(menu) {
        this._menus.get(menu)?.resize?.finish();
    }

    // A menu that is still dissolving into its successor has to be put away
    // before it can be used again.
    _forget(menu) {
        for (const {resize} of this._menus.values())
            resize?.forget(menu);
    }

    // ---------------------------------------------------------- the pointer

    // The panel asks for another menu, because the pointer or the keyboard
    // reached its button while one is open.
    _point(menu, changeMenu) {
        this._forgetPointer();
        const from = this._manager.activeMenu;
        const focus = global.stage.get_key_focus();
        if (!this._menus.has(menu) || !this._menus.has(from) ||
            (focus && menu.sourceActor.contains(focus))) {
            changeMenu(menu);
            return;
        }
        let [lastX, lastY] = global.get_pointer();
        let waited = 0;
        const id = GLib.timeout_add(GLib.PRIORITY_DEFAULT, POINTER_POLL_MS, () => {
            const [x, y] = global.get_pointer();
            const moved = Math.hypot(x - lastX, y - lastY);
            [lastX, lastY] = [x, y];
            waited += POINTER_POLL_MS;
            if (moved >= POINTER_SLOW_PX && waited < POINTER_STAY_MS)
                return GLib.SOURCE_CONTINUE;
            this._pointer = null;
            // Open it unless the pointer has gone on to another button. It may
            // be below this one by now, on its way into the sheet.
            const under = this._manager._menus.find(other => this._covers(other.sourceActor, x, y));
            if (this._manager.activeMenu === from && (!under || under === menu))
                changeMenu(menu);
            return GLib.SOURCE_REMOVE;
        });
        this._pointer = {id, menu};
    }

    _covers(actor, x, y) {
        if (!actor?.mapped)
            return false;
        const frame = frameOf(actor);
        return x >= frame.x && x < frame.x + frame.width && y >= frame.y && y < frame.y + frame.height;
    }

    _forgetPointer() {
        if (this._pointer)
            GLib.Source.remove(this._pointer.id);
        this._pointer = null;
    }

    // --------------------------------------------------------- the exchange

    _open(menu, open, animate) {
        if (menu.isOpen)
            return;
        this._forgetPointer();
        this._forget(menu);
        const from = this._manager.activeMenu;
        if (!from?.isOpen || from === menu || !this._menus.has(from)) {
            this._settle(menu);
            open(animate);
            return;
        }

        // A sheet that was still being prepared never reached the screen, so
        // the one before it stays up until this one is ready.
        const shown = this._swap?.shown ?? null;
        this._cancelSwap();
        const swap = this._swap = {next: menu, leaving: from, shown, clock: null};
        const returning = shown?.menu === menu;
        if (!returning)
            this._settle(menu);
        // Opening makes the panel's menu manager close the other menu, which
        // _close() turns into keeping it on screen.
        open(PopupAnimation.NONE);
        if (this._swap !== swap)
            return;
        if (!menu.isOpen) {
            // An empty menu does not open, so the one before it stays. It may
            // not have been seen yet.
            this._cancelSwap();
            if (swap.shown) {
                this._show(from);
                this._release(swap.shown, PopupAnimation.NONE);
            }
            return;
        }
        if (returning) {
            this._cancelSwap();
            return;
        }

        const pointer = menu._boxPointer;
        // Not 0: neither Shell nor the glass behind a sheet prepares anything
        // that is fully transparent. Nobody can mean to press it yet, though.
        pointer.opacity = 1;
        pointer._muteInput = true;
        // The frame that is about to be drawn lays it out, the next can show it.
        // Window glass 1.5.0 needs one more for a menu that was never open.
        const entry = this._menus.get(menu);
        let frames = entry.prepared ? 2 : 3;
        entry.prepared = true;
        swap.clock = Clutter.Timeline.new_for_actor(pointer, 1000);
        swap.clock.set_repeat_count(-1);
        swap.clock.connect('new-frame', () => {
            if (--frames <= 0)
                this._exchange();
        });
        swap.clock.start();
    }

    _close(menu, close, animate) {
        const swap = this._swap;
        if (swap?.leaving === menu) {
            swap.leaving = null;
            if (swap.shown) {
                close(PopupAnimation.NONE);
            } else {
                swap.shown = this._keep(menu, close, animate);
            }
            return;
        }
        if (swap?.next === menu) {
            // Dismissed before it was seen: what is on screen is the old sheet.
            this._cancelSwap();
            close(PopupAnimation.NONE);
            if (swap.shown)
                this._release(swap.shown, animate);
            return;
        }
        this._forget(menu);
        close(animate);
    }

    // Close a menu in every way but on screen.
    _keep(menu, close, animate) {
        const pointer = menu._boxPointer;
        const kept = {menu, closed: null};
        const undo = this._replace(pointer, 'close', () => (_animate, onComplete) => {
            kept.closed = onComplete;
        });
        try {
            close(animate);
        } finally {
            undo();
        }
        pointer._muteInput = true;
        pointer._muteKeys = true;
        return kept;
    }

    _release({menu, closed}, animate) {
        menu._boxPointer.close(animate, () => closed?.());
    }

    // Bring a sheet that was laid out unseen to the screen.
    _show({_boxPointer: pointer}, opacity = 255) {
        pointer.opacity = opacity;
        pointer._muteInput = false;
    }

    _cancelSwap() {
        this._swap?.clock?.stop();
        this._swap = null;
    }

    _exchange() {
        const {next, shown} = this._swap;
        this._cancelSwap();
        const pointer = next._boxPointer;
        const old = shown?.menu;
        const opacity = old?._boxPointer.opacity ?? 255;
        this._show(next, opacity);
        if (opacity < 255) {
            // Take over a sheet that was still fading in where it had got to.
            pointer.ease({
                opacity: 255,
                duration: REVEAL_MS,
                mode: Clutter.AnimationMode.EASE_OUT_QUAD,
            });
        }
        if (!old)
            return;
        const resizing = this._menus.get(old).resize;
        const place = resizing?.target ?? frameOf(old.box);
        const to = frameOf(next.box);
        if (!this._motion.enable_animations || !shareCorner(place, to) || !canResize(next)) {
            this._release(shown, PopupAnimation.NONE);
            return;
        }
        const from = resizing?.frame ?? place;
        const contents = resizing?.contents ?? contentsOf(old.box);
        this._settle(old);
        old._boxPointer.remove_all_transitions();
        old._boxPointer.opacity = 0;
        const entry = this._menus.get(next);
        const echo = new Echo(old, contents, place, next.actor, () => this._release(shown, PopupAnimation.NONE));
        entry.resize = new Resize(next, from, to, echo, () => {
            entry.resize = null;
        });
    }
}
