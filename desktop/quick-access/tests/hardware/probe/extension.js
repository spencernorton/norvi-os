// SPDX-License-Identifier: GPL-2.0-or-later
//
// Runs inside the headless Shell that run.py starts. It carries out one
// command at a time from $PROBE_DIR/command and writes what is on screen to
// $PROBE_DIR/reply. All checks are in run.py.
import Gio from 'gi://Gio';
import GLib from 'gi://GLib';
import Shell from 'gi://Shell';
import {Extension} from 'resource:///org/gnome/shell/extensions/extension.js';
import {BrightnessScale} from 'resource:///org/gnome/shell/misc/brightnessManager.js';
import * as Main from 'resource:///org/gnome/shell/ui/main.js';

const DIR = GLib.getenv('PROBE_DIR');
const QUICK_ACCESS = GLib.getenv('PROBE_TARGET');
const wait = ms => new Promise(resolve => GLib.timeout_add(GLib.PRIORITY_DEFAULT, ms, () => {
    resolve();
    return GLib.SOURCE_REMOVE;
}));

function box(actor) {
    const [x, y] = actor.get_transformed_position();
    const [width, height] = actor.get_transformed_size();
    return [x, y, width, height].map(Math.round);
}

// Every actor on screen below this one: type, style, text and place.
function tree(actor) {
    if (!actor.mapped)
        return [];
    const own = [actor.constructor.name, actor.style_class ?? '', actor.text ?? '',
        actor.icon_name ?? '', box(actor).join()].join('|');
    return [own, ...actor.get_children().flatMap(tree)];
}

function nameOf(item) {
    const qs = Main.panel.statusArea.quickSettings;
    const known = {
        output: qs._volumeOutput.quickSettingsItems[0],
        input: qs._volumeInput.quickSettingsItems[0],
        brightness: qs._brightness.quickSettingsItems[0],
        battery: qs._system.quickSettingsItems[0].powerToggle,
        wifi: qs._network._wirelessToggle,
        wired: qs._network._wiredToggle,
        system: qs._system.quickSettingsItems[0],
        bluetooth: qs._bluetooth?.quickSettingsItems[0],
    };
    return Object.keys(known).find(key => known[key] === item) ?? item.title ?? null;
}

const commands = {
    async state() {
        const qs = Main.panel.statusArea.quickSettings;
        const {menu} = qs;
        // Quick Access has to start and finish its one-time check of Wi-Fi, and
        // the bar has to stop moving.
        const quickAccess = Main.extensionManager.lookup(QUICK_ACCESS).stateObj;
        const busy = () => !quickAccess._setupDone || quickAccess._reloadId ||
            quickAccess._wifiPending && quickAccess._wifi?.visible;
        for (let i = 0, last = null; i < 60; i++) {
            const now = JSON.stringify(tree(Main.panel));
            if (!busy() && now === last && !now.includes('NaN'))
                break;
            last = now;
            await wait(150);
        }
        const bar = {
            glyphFirst: !!qs.get_first_child()?.has_style_class_name?.('norvi-qa-glyph'),
            network: qs._network.mapped,
            networkIcon: qs._network._primaryIndicator.icon_name,
            battery: qs._system.mapped,
            batteryIcon: qs._system._indicator.gicon?.to_string() ?? null,
            percentage: qs._system._percentageLabel.mapped ? qs._system._percentageLabel.text : null,
            order: ['_network', '_system'].filter(key => qs[key].mapped).map(key => box(qs[key])[0]),
            indicators: qs._indicators.visible,
        };
        const barTree = tree(Main.panel);
        menu.open();
        await wait(700);
        const sheet = menu._grid.get_children().filter(child => child.mapped).map(nameOf).filter(Boolean);
        const titles = menu._grid.get_children().filter(child => child.mapped)
            .map(child => child.title).filter(Boolean);
        const sheetTree = tree(menu.box);
        const [content] = await this.capture();
        menu.close();
        await wait(500);
        const settings = Main.extensionManager.lookup(QUICK_ACCESS).stateObj.getSettings();
        const settled = settings.settings_schema.has_key('hidden-controls');
        return {
            bar, sheet, titles, barTree, sheetTree, image: content,
            hidden: settled ? settings.get_user_value('hidden-controls')?.deepUnpack() ?? null : null,
            catalog: Object.keys(settings.get_value('available-toggles').deepUnpack()),
        };
    },
    async capture() {
        const path = `${DIR}/screen.png`;
        const stream = Gio.File.new_for_path(path).replace(null, false, Gio.FileCreateFlags.NONE, null);
        const shooter = new Shell.Screenshot();
        await new Promise((resolve, reject) => shooter.screenshot(false, stream, (source, result) => {
            try {
                resolve(source.screenshot_finish(result));
            } catch (error) {
                reject(error);
            }
        }));
        stream.close(null);
        return [path];
    },
    // Mutter reads backlights from the kernel, which a virtual monitor does not
    // have, so the stand-in is at GNOME Shell's own brightness manager.
    async backlight(present) {
        const manager = Main.brightnessManager;
        manager._globalScale = present ? new BrightnessScale('Brightness', 0.6) : null;
        manager.emit('changed');
        await wait(300);
        return {};
    },
    async set(key, values) {
        Main.extensionManager.lookup(QUICK_ACCESS).stateObj.getSettings().set_strv(key, values);
        await wait(500);
        return {};
    },
    async percentage(show) {
        new Gio.Settings({schema_id: 'org.gnome.desktop.interface'}).set_boolean('show-battery-percentage', show);
        await wait(200);
        return {};
    },
    // GNOME's own order of indicators and tiles, to compare before and after.
    async layout() {
        await wait(1000); // UPower's answer
        const qs = Main.panel.statusArea.quickSettings;
        const named = (actor, name) => `${name ?? actor.constructor.name}${actor.visible ? '' : ' (hidden)'}`;
        const name = actor => named(actor, Object.keys(qs).find(key => qs[key] === actor));
        return {
            indicators: qs._indicators.get_children().map(name),
            shown: qs._indicators.visible,
            system: qs._system.quickSettingsItems[0].child.get_children().map(actor => named(actor)),
            grid: qs.menu._grid.get_children().map(actor => named(actor, nameOf(actor))),
            children: qs.get_children().map(name),
        };
    },
    async quickAccess(on) {
        if (on)
            Main.extensionManager.enableExtension(QUICK_ACCESS);
        else
            Main.extensionManager.disableExtension(QUICK_ACCESS);
        await wait(1500);
        return {state: Main.extensionManager.lookup(QUICK_ACCESS)?.state,
            error: Main.extensionManager.lookup(QUICK_ACCESS)?.error ?? ''};
    },
};

export default class Probe extends Extension {
    enable() {
        // The Shell says that this session cannot lock; keep that off the pictures.
        Main.messageTray.bannerBlocked = true;
        this._timer = GLib.timeout_add(GLib.PRIORITY_DEFAULT, 50, () => {
            this._poll();
            return GLib.SOURCE_CONTINUE;
        });
    }

    disable() {
        GLib.Source.remove(this._timer);
    }

    _poll() {
        const file = `${DIR}/command`;
        // Quick Settings loads in steps, and then asks NetworkManager. On a slow
        // machine that takes longer than the start of the Shell.
        const qs = Main.panel.statusArea.quickSettings;
        if (!qs?._backgroundApps || !qs._network._client)
            return;
        if (this._busy || Main.layoutManager._startingUp || !GLib.file_test(file, GLib.FileTest.EXISTS))
            return;
        const [, bytes] = GLib.file_get_contents(file);
        GLib.unlink(file);
        const [name, ...args] = JSON.parse(new TextDecoder().decode(bytes));
        this._busy = true;
        Main.overview.hide();
        commands[name](...args).catch(error => ({failed: `${error}\n${error.stack}`})).then(reply => {
            // Written aside first, so run.py never reads half a reply.
            GLib.file_set_contents(`${DIR}/reply.new`, JSON.stringify(reply));
            GLib.rename(`${DIR}/reply.new`, `${DIR}/reply`);
            this._busy = false;
        });
    }
}
