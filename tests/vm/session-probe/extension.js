import GLib from 'gi://GLib';
import Gio from 'gi://Gio';
import GioUnix from 'gi://GioUnix';
import GObject from 'gi://GObject';
import GdkPixbuf from 'gi://GdkPixbuf';
import Clutter from 'gi://Clutter';
import Meta from 'gi://Meta';
import Shell from 'gi://Shell';
import St from 'gi://St';
import {Extension} from 'resource:///org/gnome/shell/extensions/extension.js';
import * as Main from 'resource:///org/gnome/shell/ui/main.js';
import * as MessageList from 'resource:///org/gnome/shell/ui/messageList.js';
import * as MessageTray from 'resource:///org/gnome/shell/ui/messageTray.js';
import {hasVisibleSurface, until as untilWithin} from './visible-surface.js';

const wait = ms => new Promise(resolve => GLib.timeout_add(GLib.PRIORITY_DEFAULT, ms, () => {
    resolve();
    return GLib.SOURCE_REMOVE;
}));
const check = (condition, message) => { if (!condition) throw new Error(message); };
const until = (condition, describe) =>
    untilWithin(condition, describe, {now: () => GLib.get_monotonic_time(), wait});

const TestPlayer = GObject.registerClass({Signals: {changed: {}}},
class ClockPanelTestPlayer extends GObject.Object {
    playPause() {
        this.status = this.status === 'Playing' ? 'Paused' : 'Playing';
        this.emit('changed');
    }
});

async function checkMedia(media) {
    const player = Object.assign(new TestPlayer(), {
        source: new MessageList.Source({title: 'Cinema'}),
        _playerProxy: {get_cached_property: () => null},
        canPlay: true, canGoPrevious: false, canGoNext: false, status: 'Playing',
        trackTitle: 'Northern Lights — The Vanishing Point',
        trackArtists: ['Season 2, Episode 8'], trackCoverUrl: '',
    });
    const path = GLib.build_filenamev([GLib.get_user_runtime_dir(), 'test-poster.png']);
    media._add(player);
    try {
        const card = media._cards.get(player);
        for (const [width, height] of [[240, 360], [320, 180], [240, 240]]) {
            const art = GdkPixbuf.Pixbuf.new(GdkPixbuf.Colorspace.RGB, false, 8, width, height);
            art.fill(0x326681ff);
            const [, bytes] = art.save_to_bufferv('png', [], []);
            if (width < height) {
                GLib.file_set_contents(path, bytes);
                player.trackCoverUrl = Gio.File.new_for_path(path).get_uri();
            } else {
                player.trackCoverUrl = 'data:image/png;base64,' + GLib.base64_encode(bytes);
            }
            player.emit('changed');
            // Check the painted content, not just the decoded texture. Shell
            // can decode a portrait correctly and still stretch it to a square.
            await until(() => {
                const image = card._icon.get_first_child();
                const box = image?.mapped && image.content && image.has_allocation() && image.get_content_box();
                return box && image.get_paint_opacity() > 0 && box.get_height() > 0 &&
                    Math.abs(box.get_width() / box.get_height() - width / height) < 0.03;
            }, () => `Clock panel did not display ${width}×${height} artwork in proportion`);
        }
        const [, titleY] = card.titleLabel.get_transformed_position();
        const [, controlsY] = card._mediaControls.get_transformed_position();
        check(controlsY >= titleY + card.titleLabel.height, 'Controls crowd the media title');
        card._playPauseButton.emit('clicked', 1);
        check(player.status === 'Paused', 'Clock panel did not pause the player');
    } finally {
        media._remove(player);
        GLib.unlink(path);
    }
}

async function checkClockPanel() {
    const uuid = 'norvi-notifications@norvi.local';
    const location = `/usr/share/gnome-shell/extensions/${uuid}`;
    if (!GLib.file_test(location, GLib.FileTest.IS_DIR))
        return; // Older archive releases do not provide a clock panel.
    const extension = Main.extensionManager.lookup(uuid);
    await until(() => extension?.state === 1 && extension.path === location,
        () => 'Packaged clock panel failed to load');
    const button = Main.panel.statusArea.dateMenu;
    const panel = extension.stateObj._clockPanel;
    const seat = global.stage.context.get_backend().get_default_seat();
    const pointer = seat.create_virtual_device(Clutter.InputDeviceType.POINTER_DEVICE);
    const move = (x, y) => pointer.notify_absolute_motion(GLib.get_monotonic_time(), x, y);
    const monitor = Main.layoutManager.primaryMonitor;
    seat.warp_pointer(monitor.x + 200, monitor.y + 200);
    move(monitor.x + 204, monitor.y + 204);
    await wait(180);
    Main.overview.hide();
    await until(() => !Main.overview.visible && Main.actionMode === Shell.ActionMode.NORMAL,
        () => `Desktop did not become interactive: mode=${Main.actionMode} overview=${Main.overview.visible}`);
    // Ubuntu's desktop icons are a program of their own. When its window appears, their
    // extension activates a window as soon as the Shell is idle, and that closes the clock.
    await until(() => global.display.list_all_windows().some(window =>
        window.get_window_type() === Meta.WindowType.DESKTOP), () => 'The desktop icons did not appear');
    await new Promise(resolve => GLib.idle_add(GLib.PRIORITY_LOW + 1, () => {
        resolve();
        return GLib.SOURCE_REMOVE;
    }));
    move(monitor.x + monitor.width - 1, monitor.y + 1);
    await wait(750);
    await until(() => button.menu.isOpen && panel._panel.mapped, () => {
        const [px, py] = global.get_pointer();
        const picked = global.stage.get_actor_at_pos(Clutter.PickMode.REACTIVE, px, py);
        return `The upper-right corner did not open: position=${px},${py} target=${picked?.name} mode=${Main.actionMode} overview=${Main.overview.visible} fullscreen=${monitor.inFullscreen} hover=${panel._corners.some(c => c.hover)}`;
    });
    button.menu.close();
    await wait(180);
    const [x, y] = button.get_transformed_position();
    const [w, h] = button.get_transformed_size();
    move(Math.round(x + w / 2), Math.round(y + h / 2));
    await wait(90);
    pointer.notify_button(GLib.get_monotonic_time(), 1, Clutter.ButtonState.PRESSED);
    await wait(50);
    pointer.notify_button(GLib.get_monotonic_time(), 1, Clutter.ButtonState.RELEASED);
    await wait(250);
    await until(() => button.menu.isOpen && button._calendar.mapped && panel._list.mapped,
        () => 'The clock did not open the calendar and notification tray');
    await checkMedia(panel._media);
    button.menu.close();
    move(monitor.x + 200, monitor.y + 200);
    console.log('NORVI-SESSION clock panel loaded from the system package and opened from both entry points');
}

async function checkQuickAccess() {
    const uuid = 'norvi-quick-access@norvi.local';
    const location = `/usr/share/gnome-shell/extensions/${uuid}`;
    if (!GLib.file_test(location, GLib.FileTest.IS_DIR))
        return; // Archives before 1.6.0 do not provide Quick Access.
    const extension = Main.extensionManager.lookup(uuid);
    check(extension?.state === 1 && extension.path === location, 'Packaged Quick Access failed to load');
    const qs = Main.panel.statusArea.quickSettings;
    const clock = Main.panel.statusArea.dateMenu;
    const box = Main.panel._rightBox;
    const order = box.get_children();
    // The clock may sit in the centre box; Quick Access then ends the right box.
    const expected = clock.container.get_parent() === box
        ? [qs.container, clock.container] : [qs.container];
    check(expected.every((actor, i) => order.at(i - expected.length) === actor),
        'Quick Access is not at the right end of the top bar, directly before the clock');
    check(qs.get_first_child()?.has_style_class_name('norvi-qa-glyph') && !qs._indicators.visible,
        'The Quick Access button did not replace the status icons');
    qs.menu.open();
    await wait(500);
    // The menu actor sits at the stage origin; its box pointer carries the sheet.
    const sheet = qs.menu._boxPointer;
    const place = () => [qs.menu.actor.x + sheet.x, qs.menu.actor.y + sheet.y, sheet.width];
    const area = Main.layoutManager.getWorkAreaForMonitor(Main.layoutManager.findIndexForActor(qs));
    const scale = St.ThemeContext.get_for_stage(global.stage).scale_factor;
    const right = area.x + area.width - 8 * scale;
    await until(() => {
        const [x, y, width] = place();
        return Math.abs(x + width - right) <= 2 && Math.abs(y - (area.y + 8 * scale)) <= 2 &&
            Math.abs(width - 392 * scale) <= 2;
    }, () => `Quick Access did not open in the clock panel column: ${place()}`);
    // Items outside Quick Access keep their own visibility but are not on screen.
    check(!qs._system?.quickSettingsItems?.[0]?.mapped, 'The system row is still shown');
    qs.menu.close();
    await wait(180);
    console.log('NORVI-SESSION quick access loaded from the system package and opened beside the clock');
    // Quick Access 2 keeps the right end still while notifications go unseen.
    if (extension.metadata.version >= 2)
        await checkSteadyClock();
}

// Another extension can move the clock to the right end, where GNOME's
// unseen-notification bell and its pad would widen it and push Quick Access
// sideways. Quick Access parks that pair there and gives it back otherwise.
async function checkSteadyClock() {
    const qs = Main.panel.statusArea.quickSettings;
    const clock = Main.panel.statusArea.dateMenu;
    const right = Main.panel._rightBox;
    const home = clock.container.get_parent();
    const homeIndex = home.get_children().indexOf(clock.container);
    const content = clock._clockDisplay.get_parent();
    const parts = content.get_children();
    if (home !== right) {
        home.remove_child(clock.container);
        right.insert_child_below(clock.container, qs.container);
    }
    await wait(300);
    await until(() => right.get_last_child() === clock.container && right.has_allocation(),
        () => 'Quick Access did not keep the clock at the right end');
    const measure = () => [qs.container.get_transformed_position()[0], clock.container.width];
    const before = measure();
    const source = new MessageTray.Source({title: 'Acceptance', iconName: 'dialog-information-symbolic'});
    Main.messageTray.add(source);
    // Low urgency never shows a banner, so the notification stays unseen.
    const notification = new MessageTray.Notification({
        source, title: 'Unseen', body: 'Acceptance', urgency: MessageTray.Urgency.LOW,
    });
    source.addNotification(notification);
    await wait(300);
    await until(() => clock._indicator.visible && right.has_allocation(),
        () => 'The clock did not notice an unseen notification');
    const after = measure();
    check(!clock._indicator.mapped && before.every((value, i) => Math.abs(value - after[i]) < 0.5),
        `An unseen notification moved the right end of the top bar: ${before} -> ${after}`);
    notification.destroy();
    if (home !== right) {
        right.remove_child(clock.container);
        home.insert_child_at_index(clock.container, homeIndex);
        await wait(300);
        await until(() => content.get_children().length === parts.length &&
            parts.every((part, i) => content.get_child_at_index(i) === part),
            () => 'The clock did not get its notification bell back');
    }
    console.log('NORVI-SESSION quick access kept the right end still while a notification was unseen');
}

function checkPackagedLoader(selection) {
    GObject.type_class_ref(Meta.WindowActor.$gtype);
    GObject.type_class_ref(Clutter.Actor.$gtype);
    const bounds = !!GObject.signal_lookup('damaged-with-bounds', Meta.WindowActor.$gtype);
    const effects = !!GObject.signal_lookup('norvi-effects-changed', Clutter.Actor.$gtype);
    const [, bytes] = GLib.file_get_contents('/proc/self/maps');
    const maps = [...new Set(new TextDecoder().decode(bytes).split('\n')
        .map(line => line.match(/\s(\/.*)$/)?.[1]).filter(Boolean))];
    const native = selection === 'native';
    const dir = '/usr/lib/x86_64-linux-gnu/';
    const privateDir = dir + 'norvi-window-glass/';
    for (const [stem, stockSubdir] of [['libmutter', ''], ['libmutter-clutter', 'mutter-']]) {
        const names = new RegExp(`/${stem}-[0-9]+\\.so(?:\\.|$)`);
        const actual = maps.filter(path => names.test(path));
        const matched = native ? actual[0] === privateDir + stem + '-18.so.0' :
            actual[0]?.startsWith(dir + stockSubdir) && !actual[0].includes('/norvi-window-glass/');
        check(actual.length === 1 && matched, `Unexpected ${stem} maps: ${actual}`);
    }
    check(maps.includes(privateDir + 'loader-audit.so') === native, 'Unexpected native loader mapping');
    check(selection === 'stock' || native, 'Unknown test selector');
    check(bounds === native && effects === native, `Native signal mismatch: bounds=${bounds} effects=${effects}`);
    check(!GLib.getenv('LD_AUDIT') && !GLib.getenv('NORVI_WINDOW_GLASS_LAUNCH_PID'),
        'Private loader environment leaked into GNOME Shell');
    console.log(`NORVI-LOADER checked ${selection} bounds=${bounds} effects=${effects}`);
}

let started = false;

export default class Acceptance extends Extension {
    enable() {
        if (started)
            return;
        const run = () => {
            if (this._startupId)
                Main.layoutManager.disconnect(this._startupId);
            this._startupId = 0;
            started = true;
            this.run().catch(error => console.error(`NORVI-SESSION fail: ${error}\n${error.stack}`));
        };
        if (Main.layoutManager._startingUp)
            this._startupId = Main.layoutManager.connect('startup-complete', run);
        else
            run();
    }
    disable() {
        if (this._startupId)
            Main.layoutManager.disconnect(this._startupId);
        this._startupId = 0;
    }
    async run() {
        const selection = GLib.getenv('NORVI_GLASS_VM_SELECTION');
        if (selection)
            checkPackagedLoader(selection);
        const uuids = [
            'xdock@spencercnorton.github.io', 'workspace-bar@spencercnorton.github.io',
            'transparent-top-bar@spencercnorton.github.io',
            'lock-screen-suite@spencercnorton.github.io', 'wallpaper-suite@spencercnorton.github.io',
            'xnote-placement@spencercnorton.github.io',
        ];
        const expected = [...uuids, 'blur-my-shell@aunetx'];
        await until(() => expected.every(uuid => Main.extensionManager.lookup(uuid)?.state === 1),
            () => `Extensions did not become active: ${expected.map(uuid => `${uuid}=${Main.extensionManager.lookup(uuid)?.state}`).join(', ')}`);
        for (const uuid of uuids) {
            const extension = Main.extensionManager.lookup(uuid);
            check(extension?.state === 1, `${uuid} failed to load: ${extension?.state} ${extension?.error}`);
            check(extension.path === `/usr/share/gnome-shell/extensions/${uuid}`, `${uuid} is shadowed by a user copy`);
            console.log(`NORVI-SESSION loaded: ${uuid}`);
        }
        const bms = Main.extensionManager.lookup('blur-my-shell@aunetx');
        check(bms?.state === 1, `Blur my Shell failed: ${bms?.state} ${bms?.error}`);
        const profile = GLib.getenv('NORVI_GLASS_TEST_PROFILE');
        if (['upgrade', 'fresh', 'optout'].includes(profile)) {
            const packaged = '/usr/share/gnome-shell/extensions/blur-my-shell@aunetx';
            const uri = Gio.File.new_for_path(packaged + '/components/applications/index.js').get_uri();
            const {ApplicationsBlur} = await import(uri);
            const renderer = Gio.File.new_for_path(packaged + '/components/applications/native_glass.js');
            const {available} = await import(renderer.get_uri());
            check(available === (selection === 'native'),
                `Packaged renderer availability disagrees with the running Shell: ${available}`);
            check(global.blur_my_shell?._applications_blur instanceof ApplicationsBlur,
                'The running Shell did not instantiate the packaged application blur component');
            check(profile === 'upgrade' ? bms.path.startsWith(GLib.get_user_data_dir() + '/') : bms.path === packaged,
                'Unexpected extension path for this install scenario');
            console.log(`NORVI-SESSION glass: ${profile} loaded the packaged application component`);
        }
        Main.overview.hide();
        await wait(500);
        await checkClockPanel();
        await checkQuickAccess();
        Main.panel.statusArea.quickSettings.menu.open();
        await wait(500);
        check(Main.panel.statusArea.quickSettings.menu.isOpen, 'Quick Settings did not open');
        Main.panel.statusArea.quickSettings.menu.close();
        const dock = Main.extensionManager.lookup(uuids[0]);
        const {DockManager} = await import(`file://${dock.path}/docking.js`);
        const manager = DockManager.getDefault();
        check(manager.mainDock?.mapped, 'Packaged dock is not mapped');
        manager._appLauncher.open(manager.mainDock.dash.showAppsButton);
        await wait(500);
        check(manager._appLauncher._menu?.isOpen, 'Packaged application launcher did not open');
        manager._appLauncher.close({animate: false});
        // Launch the installed entry points in this guest's synthetic profile.
        // No source-tree launcher or development dependency can stand in for
        // the packaged GTK/Qt applications and their runtime dependencies.
        for (const [id, action] of [
            ['xnote.desktop', null],
            ['tech.norvi.snipsnap.desktop', 'Configure'],
            ['dev.norvi.Timecrate.desktop', null],
        ]) {
            const path = `/usr/share/applications/${id}`;
            const entry = GioUnix.DesktopAppInfo.new_from_filename(path);
            check(entry?.get_filename() === path, `Installed desktop entry missing: ${id}`);
            const context = global.create_app_launch_context(0, -1);
            if (action)
                entry.launch_action(action, context);
            else
                check(entry.launch([], context), `Could not launch ${id}`);
            let marker;
            if (id === 'xnote.desktop') {
                // An empty XNote profile without a tray intentionally exits
                // when there is no note. Exercise its actual document command.
                marker = `NorviOS acceptance ${GLib.uuid_string_random()}`;
                const file = `${GLib.get_home_dir()}/acceptance-note.txt`;
                GLib.file_set_contents(file, `${marker}\n`);
                await wait(500);
                const launcher = new Gio.SubprocessLauncher({flags: Gio.SubprocessFlags.NONE});
                launcher.set_environ(context.get_environment());
                launcher.spawnv(['/usr/bin/xnote', '--new-from-file', file]);
            }
            const app = Shell.AppSystem.get_default().lookup_app(id);
            check(app, `Installed application is not registered: ${id}`);
            await until(() => hasVisibleSurface(app), () => {
                const observed = global.get_window_actors().map(actor => ({
                    title: actor.meta_window.get_title(),
                    app: Shell.WindowTracker.get_default().get_window_app(actor.meta_window)?.get_id(),
                }));
                return `No visible packaged application window: ${id}; observed ${JSON.stringify(observed)}`;
            });
            await wait(250);
            check(hasVisibleSurface(app), `Packaged application has no visible surface: ${id}`);
            if (marker) {
                const notes = Gio.File.new_for_path(`${GLib.get_user_config_dir()}/xnote`);
                const persisted = () => {
                    if (!notes.query_exists(null))
                        return false;
                    const files = notes.enumerate_children('standard::name', Gio.FileQueryInfoFlags.NONE, null);
                    try {
                        for (let file; (file = files.next_file(null));) {
                            if (!file.get_name().startsWith('content-'))
                                continue;
                            const [, bytes] = GLib.file_get_contents(notes.get_child(file.get_name()).get_path());
                            if (new TextDecoder().decode(bytes).includes(marker))
                                return true;
                        }
                        return false;
                    } finally {
                        files.close(null);
                    }
                };
                await until(persisted, () => 'XNote did not persist the synthetic document');
                console.log('NORVI-SESSION XNote document persisted');
            }
            console.log(`NORVI-SESSION application: ${id}`);
            app.request_quit();
            await wait(500);
        }
        console.log('NORVI-SESSION ready');
    }
}
