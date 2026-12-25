// SPDX-License-Identifier: GPL-2.0-or-later
// Per-app notification policy engine for NorvitechOS (GNOME Shell 50/51).
//
// Hooks MessageTray.Source.addNotification and applies a rule matched by the
// owning app's desktop id (canonicalized the same way GNOME's own
// notification application settings do):
//
//   blocked-apps    notification is dropped immediately; the sender still
//                   receives NotificationClosed(EXPIRED)
//   transient-apps  banner shows, but the notification is never stored in
//                   the date-menu tray (forced is-transient)
//   sticky-apps     exempt from tray TTL pruning and from the CRITICAL
//                   force-expire (for example, interactive file offers)
//   everything else tray entries expire after tray-ttl-seconds (0 = keep)

import GLib from 'gi://GLib';

import * as Main from 'resource:///org/gnome/shell/ui/main.js';
import * as MessageTray from 'resource:///org/gnome/shell/ui/messageTray.js';

let _undo = null;
let _settings = null;
const _ttlTimers = new Map();

export function canonicalId(id) {
    return id
        .toLowerCase()
        .replace(/\.desktop$/, '')
        .replace(/[^a-z0-9-]/g, '-')
        .replace(/-+/g, '-');
}

function sourceIds(source) {
    const ids = [];
    if (source.app?.get_id)
        ids.push(source.app.get_id());
    if (source._appId)
        ids.push(source._appId);
    if (source.title)
        ids.push(source.title);
    return ids.filter(Boolean).map(canonicalId);
}

function matches(source, key) {
    const ids = sourceIds(source);
    return _settings.get_strv(key).map(canonicalId).some(id => ids.includes(id));
}

export function isSticky(source) {
    return matches(source, 'sticky-apps');
}

function unscheduleTtl(notification) {
    const timer = _ttlTimers.get(notification);
    if (!timer)
        return;
    _ttlTimers.delete(notification);
    GLib.source_remove(timer.id);
    notification.disconnect(timer.destroyId);
}

function scheduleTtl(notification, seconds) {
    if (_ttlTimers.has(notification))
        return;
    const destroyId = notification.connect('destroy', () => unscheduleTtl(notification));
    const id = GLib.timeout_add_seconds(GLib.PRIORITY_DEFAULT, seconds, () => {
        _ttlTimers.delete(notification);
        notification.disconnect(destroyId);
        const tray = Main.messageTray;
        // Don't rip a notification off the screen while its banner is up;
        // give it a short grace period and re-check.
        if (tray._notification === notification && !notification.acknowledged) {
            scheduleTtl(notification, 60);
            return GLib.SOURCE_REMOVE;
        }
        notification.destroy(MessageTray.NotificationDestroyedReason.EXPIRED);
        return GLib.SOURCE_REMOVE;
    });
    _ttlTimers.set(notification, {id, destroyId});
}

function expireLater(source, notification) {
    const ttl = _settings.get_uint('tray-ttl-seconds');
    if (ttl === 0 || notification.isTransient || matches(source, 'sticky-apps'))
        return;
    scheduleTtl(notification, ttl);
}

function addWithPolicy(source, notification, original) {
    if (matches(source, 'blocked-apps')) {
        notification.destroy(MessageTray.NotificationDestroyedReason.EXPIRED);
        return;
    }

    if (matches(source, 'transient-apps'))
        notification.isTransient = true;

    original.call(source, notification);

    expireLater(source, notification);
}

export function install(settings) {
    if (_undo)
        return;
    _settings = settings;
    const prototype = MessageTray.Source.prototype;
    const original = prototype.addNotification;
    let active = true;
    const replacement = function (notification) {
        // Another extension may still call this after we were turned off.
        if (active)
            addWithPolicy(this, notification, original);
        else
            original.call(this, notification);
    };
    prototype.addNotification = replacement;
    _undo = () => {
        active = false;
        if (prototype.addNotification === replacement)
            prototype.addNotification = original;
    };
    // Locking the screen turns this extension off and on again, which stops the
    // timers. Start them afresh, so nothing expires before it can be seen.
    for (const source of Main.messageTray.getSources()) {
        for (const notification of [...source.notifications])
            expireLater(source, notification);
    }
}

export function uninstall() {
    if (!_undo)
        return;
    _undo();
    _undo = null;
    _settings = null;
    for (const notification of [..._ttlTimers.keys()])
        unscheduleTtl(notification);
}
