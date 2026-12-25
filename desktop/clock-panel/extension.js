// SPDX-License-Identifier: GPL-2.0-or-later
// Norvi Notifications — NorvitechOS notification banner revamp.
//
// Patches GNOME Shell 50.1's MessageTray (symbols verified against upstream
// 50.1 js/ui/messageTray.js):
//   1. Banner position: configurable corner/edge instead of stock top-center,
//      with entry/exit slide animation following the chosen edge.
//   2. Universal auto-dismiss: every urgency (including CRITICAL) honours
//      banner-timeout-ms, except for sources configured to stay visible.
//   3. Action buttons always visible on banners that declare actions (stock
//      hides them until hover-expand).
//
// Tray policy (block / banner-only / sticky / TTL) lives in policy.js.

import Clutter from 'gi://Clutter';

import {Extension} from 'resource:///org/gnome/shell/extensions/extension.js';
import * as Main from 'resource:///org/gnome/shell/ui/main.js';
import * as MessageTray from 'resource:///org/gnome/shell/ui/messageTray.js';

import * as Policy from './policy.js';
import {ClockPanel} from './clockPanel.js';

const POSITION_NAMES = ['top-center', 'top-right', 'bottom-right', 'bottom-left'];
const POSITION_SPECS = {
    'top-center':   {xAlign: Clutter.ActorAlign.CENTER, yAlign: Clutter.ActorAlign.START, fromBottom: false},
    'top-right':    {xAlign: Clutter.ActorAlign.END,     yAlign: Clutter.ActorAlign.START, fromBottom: false},
    'bottom-right': {xAlign: Clutter.ActorAlign.END,     yAlign: Clutter.ActorAlign.END,   fromBottom: true},
    'bottom-left':  {xAlign: Clutter.ActorAlign.START,   yAlign: Clutter.ActorAlign.END,   fromBottom: true},
};
const BANNER_MARGIN = 16;
let activeExtension = null;

export default class NorviNotificationsExtension extends Extension {
    enable() {
        // Two Shell settings can request enablement during the same startup.
        // Only one instance may own the actor tree and MessageTray hooks.
        if (activeExtension === this)
            return;
        activeExtension?.disable();
        activeExtension = this;
        this._settings = this.getSettings();
        Policy.install(this._settings);
        this._patchBanner();
        this._clockPanel = new ClockPanel();
        console.log('[norvi-notifications] enabled');

        this._positionId = this._settings.connect(
            'changed::banner-position', () => this._applyPosition());
        this._applyPosition();
    }

    disable() {
        if (activeExtension !== this)
            return;
        activeExtension = null;
        this._clockPanel?.destroy();
        this._clockPanel = null;
        this._unpatchBanner();
        Policy.uninstall();
        if (this._positionId)
            this._settings.disconnect(this._positionId);
        this._settings = null;
    }

    _positionSpec() {
        const name = POSITION_NAMES[this._settings.get_enum('banner-position')] ?? 'bottom-right';
        return POSITION_SPECS[name];
    }

    _applyPosition() {
        const spec = this._positionSpec();
        const bin = Main.messageTray._bannerBin;

        bin.set_x_align(spec.xAlign);
        bin.set_y_align(spec.yAlign);
        bin.margin_left = BANNER_MARGIN;
        bin.margin_right = BANNER_MARGIN;
        bin.margin_top = BANNER_MARGIN;
        bin.margin_bottom = BANNER_MARGIN;
        this._fromBottom = spec.fromBottom;
    }

    _patchBanner() {
        const tray = Main.messageTray;
        const settings = this._settings;

        this._undoBanner = [];
        // Replace tray[name] until the banner is unpatched. If something has
        // wrapped it by then, that wrapper stays and ours only passes through.
        const override = (name, make) => {
            const inherited = !Object.hasOwn(tray, name);
            const original = tray[name];
            const patched = make(original);
            let active = true;
            const replacement = function (...args) {
                return (active ? patched : original).apply(this, args);
            };
            tray[name] = replacement;
            this._undoBanner.push(() => {
                active = false;
                if (tray[name] !== replacement)
                    return;
                if (inherited)
                    delete tray[name];
                else
                    tray[name] = original;
            });
        };
        const fromBottom = () => this._fromBottom === true;

        // Entry vector: stock _showNotification() sets bannerBin.y to
        // -banner.height, then tweens to 0 inside _updateShowingNotification.
        // Re-anchor the start point below the bottom edge for bottom-aligned
        // positions before that tween begins (only for a fresh banner, never
        // for mid-flight updates of an already-showing notification).
        override('_updateShowingNotification', original => function () {
            if (fromBottom() && this._notificationState === MessageTray.State.HIDDEN && this._banner)
                this._bannerBin.y = this._banner.height;
            original.call(this);
            // Action buttons are stock-hidden until hover-expand; always show
            // them when the notification declares actions.
            if (this._banner && this._notification?.actions.length)
                this._banner.expand(false);
        });

        // Exit vector: same as stock _hideNotification but slides out through
        // the bottom edge when banners live there.
        override('_hideNotification', original => function (animate) {
            if (!fromBottom()) {
                original.call(this, animate);
                return;
            }

            this._notificationFocusGrabber.ungrabFocus();
            this._banner.disconnectObject(this);
            this._resetNotificationLeftTimeout();
            this._bannerBin.remove_all_transitions();

            const duration = animate ? MessageTray.ANIMATION_TIME : 0;
            this._notificationState = MessageTray.State.HIDING;
            this._bannerBin.ease({
                opacity: 0,
                duration,
                mode: Clutter.AnimationMode.EASE_OUT_BACK,
            });
            this._bannerBin.ease({
                y: this._bannerBin.height,
                duration,
                mode: Clutter.AnimationMode.EASE_OUT_BACK,
                onStopped: () => {
                    this._notificationState = MessageTray.State.HIDDEN;
                    this._hideNotificationCompleted();
                    this._updateState();
                },
            });
        });

        // Universal auto-dismiss. Stock only arms the hide timer for
        // non-CRITICAL; we arm it for CRITICAL too unless the source is
        // configured to stay visible.
        override('_showNotificationCompleted', original => function () {
            const n = this._notification;
            const isCritical = n?.urgency === MessageTray.Urgency.CRITICAL;
            const sticky = n ? Policy.isSticky(n.source) : false;

            if (!isCritical || (!sticky && settings.get_boolean('force-critical-timeout'))) {
                this._updateNotificationTimeout(settings.get_uint('banner-timeout-ms'));
            } else {
                original.call(this);
            }
        });
        // Stock _showNotification stays: with the hooks above it already
        // follows the configured edge.
    }

    _unpatchBanner() {
        if (!this._undoBanner)
            return;
        for (const undo of this._undoBanner.reverse())
            undo();
        this._undoBanner = null;

        const bin = Main.messageTray._bannerBin;
        bin.set_x_align(Clutter.ActorAlign.CENTER);
        bin.set_y_align(Clutter.ActorAlign.START);
        bin.margin_left = 0;
        bin.margin_right = 0;
        bin.margin_top = 0;
        bin.margin_bottom = 0;
    }
}
