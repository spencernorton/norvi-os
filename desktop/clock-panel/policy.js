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

let _origAddNotification = null;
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
    const id = _ttlTimers.get(notification);
    if (id) {
        GLib.source_remove(id);
        _ttlTimers.delete(notification);
    }
}

function scheduleTtl(notification, seconds) {
    if (_ttlTimers.has(notification))
        return;
    const id = GLib.timeout_add_seconds(GLib.PRIORITY_DEFAULT, seconds, () => {
        _ttlTimers.delete(notification);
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
    _ttlTimers.set(notification, id);
}

function patchedAddNotification(notification) {
    if (matches(this, 'blocked-apps')) {
        notification.destroy(MessageTray.NotificationDestroyedReason.EXPIRED);
        return;
    }

    if (matches(this, 'transient-apps'))
        notification.isTransient = true;

    _origAddNotification.call(this, notification);

    const ttl = _settings.get_uint('tray-ttl-seconds');
    if (ttl > 0 && !matches(this, 'sticky-apps') && !notification.isTransient) {
        notification.connect('destroy', () => unscheduleTtl(notification));
        scheduleTtl(notification, ttl);
    }
}

export function install(settings) {
    if (_origAddNotification)
        return;
    _settings = settings;
    _origAddNotification = MessageTray.Source.prototype.addNotification;
    MessageTray.Source.prototype.addNotification = patchedAddNotification;
}

export function uninstall() {
    if (!_origAddNotification)
        return;
    MessageTray.Source.prototype.addNotification = _origAddNotification;
    _origAddNotification = null;
    _settings = null;
    for (const [, id] of _ttlTimers)
        GLib.source_remove(id);
    _ttlTimers.clear();
}
