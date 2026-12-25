// SPDX-License-Identifier: GPL-2.0-or-later
import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import test from 'node:test';

// Only the timer, the tray and Source.addNotification of GNOME Shell are needed.
const timers = new Map();
let nextId = 1;
class Source {
    constructor(title) {
        this.title = title;
        this.notifications = [];
    }

    addNotification(notification) {
        this.notifications.push(notification);
    }
}
class Notification {
    constructor() {
        this.isTransient = false;
        this.destroyed = null;
        this.handlers = new Map();
    }

    connect(_signal, callback) {
        this.handlers.set(nextId, callback);
        return nextId++;
    }

    disconnect(id) {
        assert.ok(this.handlers.delete(id), 'disconnects only a live handler');
    }

    destroy(reason) {
        this.destroyed = reason;
        for (const callback of [...this.handlers.values()])
            callback();
    }
}
const tray = {sources: [], getSources: () => tray.sources};
globalThis.__POLICY__ = {
    GLib: {
        PRIORITY_DEFAULT: 0,
        SOURCE_REMOVE: false,
        timeout_add_seconds: (_priority, seconds, callback) => (timers.set(nextId, {seconds, callback}), nextId++),
        source_remove: id => assert.ok(timers.delete(id), 'removes only a live timer'),
    },
    Main: {messageTray: tray},
    MessageTray: {Source, NotificationDestroyedReason: {EXPIRED: 'expired'}},
};
const source = readFileSync(new URL('../policy.js', import.meta.url), 'utf8')
    .replace(/^import .*$/gm, '')
    .replace(/^/, 'const {GLib, Main, MessageTray} = globalThis.__POLICY__;');
const policy = await import(`data:text/javascript;base64,${Buffer.from(source).toString('base64')}`);

const settings = {ttl: 1800, get_uint: () => settings.ttl, get_strv: key => key === 'sticky-apps' ? ['Files'] : []};
const stock = Source.prototype.addNotification;
const fire = () => {
    const [[id, {callback}]] = timers;
    timers.delete(id);
    callback();
};

test('what is in the tray still expires after a lock, counted from the unlock', () => {
    const mail = new Source('Mail'), files = new Source('Files');
    tray.sources = [mail, files];
    policy.install(settings);
    const old = new Notification(), sticky = new Notification();
    mail.addNotification(old);
    files.addNotification(sticky);
    assert.equal(timers.size, 1);

    policy.uninstall();
    assert.equal(timers.size, 0);
    assert.equal(old.handlers.size, 0);
    const whileLocked = new Notification();
    mail.addNotification(whileLocked);

    policy.install(settings);
    assert.deepEqual([...timers.values()].map(t => t.seconds), [1800, 1800]);
    fire();
    fire();
    assert.deepEqual([old, whileLocked, sticky].map(n => n.destroyed), ['expired', 'expired', null]);
    policy.uninstall();
});

test('a notification closed by hand leaves no timer or handler', () => {
    const mail = new Source('Mail');
    tray.sources = [mail];
    policy.install(settings);
    const notification = new Notification();
    mail.addNotification(notification);
    notification.destroy('dismissed');
    assert.equal(timers.size, 0);
    assert.equal(notification.handlers.size, 0);
    policy.uninstall();
});

test('turning off keeps a patch that another extension made later', () => {
    tray.sources = [];
    policy.install(settings);
    const ours = Source.prototype.addNotification;
    let seen = 0;
    const theirs = function (notification) {
        seen++;
        ours.call(this, notification);
    };
    Source.prototype.addNotification = theirs;

    policy.uninstall();
    assert.equal(Source.prototype.addNotification, theirs);
    const mail = new Source('Mail');
    mail.addNotification(new Notification());
    assert.deepEqual([seen, mail.notifications.length, timers.size], [1, 1, 0]);

    // Notifications go through both again after the next unlock.
    policy.install(settings);
    mail.addNotification(new Notification());
    assert.deepEqual([seen, mail.notifications.length, timers.size], [2, 2, 1]);
    policy.uninstall();
    assert.equal(Source.prototype.addNotification, theirs);
    Source.prototype.addNotification = stock;
});

test('the policy works again after another extension replaced the function outright', () => {
    tray.sources = [];
    policy.install(settings);
    const theirs = function (notification) {
        this.notifications.push(notification);
    };
    Source.prototype.addNotification = theirs;
    policy.uninstall();
    policy.install(settings);
    new Source('Mail').addNotification(new Notification());
    assert.equal(timers.size, 1);
    policy.uninstall();
    Source.prototype.addNotification = stock;
});
