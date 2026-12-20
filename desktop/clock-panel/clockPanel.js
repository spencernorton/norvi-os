// SPDX-License-Identifier: GPL-2.0-or-later
import Clutter from 'gi://Clutter';
import GLib from 'gi://GLib';
import GObject from 'gi://GObject';
import GnomeDesktop from 'gi://GnomeDesktop';
import Shell from 'gi://Shell';
import St from 'gi://St';

import {ensureActorVisibleInScrollView} from 'resource:///org/gnome/shell/misc/animationUtils.js';
import {PopupAnimation} from 'resource:///org/gnome/shell/ui/boxpointer.js';
import * as Main from 'resource:///org/gnome/shell/ui/main.js';

import {MediaSection} from './mediaSection.js';

const CORNER_DWELL_MS = 275;
const PANEL_WIDTH = 392;
const INSET = 8;
const vertical = Clutter.Orientation.VERTICAL;
const start = Clutter.ActorAlign.START;
const center = Clutter.ActorAlign.CENTER;

export class ClockPanel {
    constructor() {
        this._dateMenu = Main.panel.statusArea.dateMenu;
        this._menu = this._dateMenu.menu;
        this._list = this._dateMenu._messageList;
        this._moved = [];
        this._corners = [];
        this._pendingMonitor = null;
        this._dwell = 0;
        this._dayKey = null;

        const nativeArea = this._list?.get_parent();
        this._stock = nativeArea?.name === 'calendarArea' ? nativeArea.get_parent() : null;
        if (!this._stock || this._stock.get_parent() !== this._menu.box ||
            !this._dateMenu._calendar || !nativeArea.contains(this._dateMenu._calendar) ||
            !this._dateMenu._displaysSection || !this._dateMenu._date ||
            !this._list._clearButton || !this._list._placeholder) {
            console.warn('[norvi-notifications] Keeping the current clock menu: its expected layout is unavailable');
            return;
        }
        this._menu.close(PopupAnimation.NONE);
        this._stockVisible = this._stock.visible;
        this._actorStyle = this._menu.actor.style;
        this._stock.hide();
        this._menu.actor.add_style_class_name('norvi-clock-popup');
        this._menu.box.add_style_class_name('norvi-clock-plate');
        this._panel = new St.BoxLayout({orientation: vertical, style_class: 'norvi-clock-panel'});
        this._menu.box.add_child(this._panel);

        this._buildCalendar();
        this._media = new MediaSection(this._list._messageView);
        this._panel.add_child(this._media.actor);
        this._media.actor.connectObject('notify::visible', () => {
            if (this._menu.isOpen)
                this._place();
        }, this._panel);
        this._panel.add_child(new St.Widget({y_expand: true}));
        this._buildNotifications();

        // Position the existing menu independently of its source button. The
        // button retains its original Shell menu manager, key bindings and grab.
        this._anchor = new St.Widget({width: 1, height: 1, reactive: false});
        Main.uiGroup.add_child(this._anchor);
        this._menu.connectObject('open-state-changed', (_menu, open) => {
            if (open) {
                this._monitor = this._pendingMonitor ??
                    Main.layoutManager.findIndexForActor(this._dateMenu);
                this._place();
                this._dayKey = null;
                this._panelClock = new GnomeDesktop.WallClock({time_only: true});
                this._panelClock.connectObject('notify::clock', () => this._refreshTime(), this._panel);
                this._refreshTime();
            } else {
                this._panelClock?.disconnectObject(this._panel);
                this._panelClock?.run_dispose();
                this._panelClock = null;
                this._details.checked = false;
            }
            this._pendingMonitor = null;
        }, this._panel);
        global.stage.connectObject('notify::key-focus', () => {
            const focus = global.stage.key_focus;
            if (this._menu.isOpen && focus && this._topScroll.contains(focus))
                ensureActorVisibleInScrollView(this._topScroll, focus);
        }, this._panel);
        Main.layoutManager.connectObject('monitors-changed', () => this._buildCorners(), this._panel);
        global.display.connectObject('workareas-changed', () => {
            if (this._menu.isOpen)
                this._place();
        }, this._panel);
        this._buildCorners();
    }

    // Reverse removal order restores exact sibling positions on disable,
    // including containers whose original children have also moved.
    _move(actor, parent) {
        const previous = actor.get_parent();
        this._moved.push([actor, previous, previous.get_children().indexOf(actor)]);
        previous.remove_child(actor);
        parent.add_child(actor);
    }

    _buildCalendar() {
        const top = new St.BoxLayout({orientation: vertical, style_class: 'norvi-clock-top'});
        this._topScroll = new St.ScrollView({
            overlay_scrollbars: true, hscrollbar_policy: St.PolicyType.NEVER, child: top,
        });
        this._panel.add_child(this._topScroll);

        const heading = new St.BoxLayout({style_class: 'norvi-clock-heading'});
        this._dateLabel = new St.Label({x_expand: true, y_align: center});
        heading.add_child(this._dateLabel);
        const close = new St.Button({
            style_class: 'norvi-panel-icon', icon_name: 'window-close-symbolic',
            accessible_name: _('Close'), can_focus: true,
        });
        close.connect('clicked', () => this._menu.close(PopupAnimation.FULL));
        heading.add_child(close);
        top.add_child(heading);

        const clockRow = new St.BoxLayout({style_class: 'norvi-clock-row'});
        this._time = new St.Label({style_class: 'norvi-clock-time'});
        this._zone = new St.Label({style_class: 'norvi-clock-zone', y_align: Clutter.ActorAlign.END});
        clockRow.add_child(this._time);
        clockRow.add_child(this._zone);
        top.add_child(clockRow);
        this._calendarGrid = this._dateMenu._calendar.layout_manager;
        this._wasHomogeneous = this._calendarGrid.column_homogeneous;
        this._calendarGrid.column_homogeneous = true;
        this._move(this._dateMenu._calendar, top);

        const actions = new St.BoxLayout({style_class: 'norvi-calendar-actions'});
        this._details = new St.Button({
            style_class: 'norvi-panel-link', can_focus: true, toggle_mode: true,
        });
        const detailLabel = new St.BoxLayout({style_class: 'norvi-details-label'});
        detailLabel.add_child(new St.Label({text: _('Calendar details'), y_align: center}));
        const chevron = new St.Icon({icon_name: 'pan-down-symbolic', y_align: center});
        detailLabel.add_child(chevron);
        this._details.child = detailLabel;
        this._details.accessible_name = _('Calendar details');
        actions.add_child(this._details);
        actions.add_child(new St.Widget({x_expand: true}));
        this._today = new St.Button({
            style_class: 'norvi-panel-link', label: _('Today'), can_focus: true,
        });
        this._today.connect('clicked', () => this._dateMenu._calendar.setDate(new Date()));
        actions.add_child(this._today);
        top.add_child(actions);
        this._dateMenu._date.bind_property('reactive', this._today, 'visible', GObject.BindingFlags.SYNC_CREATE);

        const detailBin = new St.Bin({visible: false});
        top.add_child(detailBin);
        this._move(this._dateMenu._displaysSection, detailBin);
        this._details.connect('notify::checked', () => {
            detailBin.visible = this._details.checked;
            chevron.icon_name = detailBin.visible ? 'pan-up-symbolic' : 'pan-down-symbolic';
        });
    }

    _buildNotifications() {
        const heading = new St.BoxLayout({style_class: 'norvi-tray-heading'});
        heading.add_child(new St.Label({
            text: _('Notifications'), x_expand: true, y_align: center,
            style_class: 'norvi-tray-title',
        }));
        this._panel.add_child(heading);
        this._move(this._list._clearButton, heading);
        this._clearExpanded = this._list._clearButton.x_expand;
        this._list._clearButton.x_expand = false;
        this._list._clearButton.visible = !this._list._placeholder.visible;
        this._move(this._list, this._panel);
        this._listExpanded = this._list.y_expand;
        this._listStyle = this._list.style;
        this._emptyState = {
            orientation: this._list._placeholder.orientation,
            x_align: this._list._placeholder.x_align,
            y_align: this._list._placeholder.y_align,
        };
        this._list.y_expand = false;
        this._list._placeholder.orientation = Clutter.Orientation.HORIZONTAL;
        this._list._placeholder.x_align = start;
        this._list._placeholder.y_align = center;
    }

    _refreshTime() {
        const now = new Date();
        this._time.text = this._panelClock.clock;
        if (this._time.text.length > 7)
            this._time.add_style_class_name('norvi-clock-long-time');
        else
            this._time.remove_style_class_name('norvi-clock-long-time');
        const local = GLib.DateTime.new_now_local();
        const dayKey = local.format('%F %Z');
        if (dayKey === this._dayKey)
            return;
        if (this._dayKey && !this._today.visible)
            this._dateMenu._calendar.setDate(now);
        this._dayKey = dayKey;
        const dayFormat = new Intl.DateTimeFormat(undefined, {
            weekday: 'long', month: 'long', day: 'numeric',
        });
        this._dateLabel.text = dayFormat.format(now);
        this._zone.text = local.format('%Z') ?? '';
    }

    _place() {
        const layout = Main.layoutManager;
        if (!layout.monitors[this._monitor]) {
            this._menu.close(PopupAnimation.NONE);
            return;
        }
        const area = layout.getWorkAreaForMonitor(this._monitor);
        const scale = St.ThemeContext.get_for_stage(global.stage).scale_factor;
        const inset = Math.round(INSET * scale);
        const width = Math.min(PANEL_WIDTH * scale, area.width - 2 * inset);
        const height = area.height - 2 * inset;
        this._anchor.set_position(area.x + area.width - inset - 1, area.y + inset - 1);
        this._menu.actor.setPosition(this._anchor,
            this._menu.actor.text_direction === Clutter.TextDirection.RTL ? 0 : 1);
        // PanelMenu sets this cap from the primary display on every open.
        // A corner on a taller secondary display needs its own work area.
        this._menu.actor.set_style('max-height: ' + Math.ceil(area.height / scale) + 'px;');
        this._menu.box.set_size(width, height);
        const hasMedia = this._media.actor.visible;
        const compact = height / scale < 760;
        if (compact || (hasMedia && height / scale < 900))
            this._panel.add_style_class_name('norvi-compact-calendar');
        else
            this._panel.remove_style_class_name('norvi-compact-calendar');
        if (compact)
            this._panel.add_style_class_name('norvi-clock-compact');
        else
            this._panel.remove_style_class_name('norvi-clock-compact');
        const mediaHeight = hasMedia ? this._media.actor.get_preferred_height(width)[1] : 0;
        const available = Math.max(1, (height - mediaHeight) / scale - (hasMedia ? 86 : 65));
        // Keep the collapsed month intact when room allows. Bound the history
        // independently so new alerts and a long agenda both remain scrollable.
        const topMax = hasMedia ? available * (compact ? 0.76 : 0.72) : available * 0.64;
        const naturalTop = this._topScroll.child.get_preferred_height(width)[1] / scale;
        const trayMax = hasMedia
            ? Math.min(available * 0.55, available - Math.min(naturalTop, topMax))
            : available * (compact ? 0.38 : 0.45);
        this._topScroll.set_style('max-height: ' + Math.floor(topMax) + 'px;');
        this._list.set_style('max-height: ' + Math.floor(trayMax) + 'px;');
    }

    _cancelDwell() {
        if (this._dwell)
            GLib.Source.remove(this._dwell);
        this._dwell = 0;
    }

    _buildCorners() {
        this._cancelDwell();
        this._menu.close(PopupAnimation.NONE);
        for (const corner of this._corners)
            corner.destroy();
        this._corners = [];
        const scale = St.ThemeContext.get_for_stage(global.stage).scale_factor;
        const size = Math.max(2, Math.round(4 * scale));
        for (const monitor of Main.layoutManager.monitors) {
            const corner = new St.Widget({
                name: 'norvi-clock-corner', reactive: true, track_hover: true,
                x: monitor.x + monitor.width - size, y: monitor.y, width: size, height: size,
            });
            Main.layoutManager.addTopChrome(corner, {trackFullscreen: true});
            corner.connect('leave-event', () => {
                this._cancelDwell();
                return Clutter.EVENT_PROPAGATE;
            });
            corner.connect('enter-event', (_actor, event) => {
                this._cancelDwell();
                // Shell releases its modal grab on Escape. Its synthetic enter
                // must not open the panel a second time under a parked pointer.
                if ((event.get_flags() & Clutter.EventFlags.FLAG_GRAB_NOTIFY) || this._menu.isOpen)
                    return Clutter.EVENT_PROPAGATE;
                this._dwell = GLib.timeout_add(GLib.PRIORITY_DEFAULT, CORNER_DWELL_MS, () => {
                    this._dwell = 0;
                    const [, , mods] = global.get_pointer();
                    const buttons = Clutter.ModifierType.BUTTON1_MASK |
                        Clutter.ModifierType.BUTTON2_MASK | Clutter.ModifierType.BUTTON3_MASK;
                    if (corner.hover && !(mods & buttons) && Main.actionMode === Shell.ActionMode.NORMAL &&
                        !Main.sessionMode.isLocked && !Main.overview.visible && !monitor.inFullscreen) {
                        this._pendingMonitor = monitor.index;
                        this._menu.open(PopupAnimation.FADE);
                    }
                    return GLib.SOURCE_REMOVE;
                });
                return Clutter.EVENT_PROPAGATE;
            });
            this._corners.push(corner);
        }
    }

    destroy() {
        if (!this._panel)
            return;
        this._cancelDwell();
        this._menu.close(PopupAnimation.NONE);
        for (const corner of this._corners)
            corner.destroy();
        this._menu.actor.setPosition(this._dateMenu, this._menu._arrowAlignment);
        this._anchor.destroy();
        this._menu.box.set_size(-1, -1);
        this._menu.actor.set_style(this._actorStyle);
        this._media.destroy();
        this._list.set_style(this._listStyle);
        this._list._clearButton.x_expand = this._clearExpanded;
        this._calendarGrid.column_homogeneous = this._wasHomogeneous;
        this._list.y_expand = this._listExpanded;
        this._list._placeholder.set(this._emptyState);
        for (const [actor, parent, index] of this._moved.reverse()) {
            actor.get_parent().remove_child(actor);
            parent.insert_child_at_index(actor, index);
        }
        this._panel.destroy();
        this._stock.visible = this._stockVisible;
        this._menu.actor.remove_style_class_name('norvi-clock-popup');
        this._menu.box.remove_style_class_name('norvi-clock-plate');
    }
}
