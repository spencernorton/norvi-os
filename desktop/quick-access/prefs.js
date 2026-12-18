// SPDX-License-Identifier: GPL-2.0-or-later
//
// Norvi Quick Access preferences: one row per sound device, to rename it and
// to choose whether the Quick Access sheet offers it.
import Adw from 'gi://Adw';
import GLib from 'gi://GLib';
import Gtk from 'gi://Gtk';

import {ExtensionPreferences, gettext as _} from 'resource:///org/gnome/Shell/Extensions/js/extensions/prefs.js';

// Built when the window opens: GNOME's gettext works only while an extension's
// preferences are running, not while this module loads.
const kinds = () => [
    {
        kind: 'output',
        title: _('Sound outputs'),
        key: 'output-devices',
        empty: _('Outputs appear here once Quick Access has seen them.'),
    },
    {
        kind: 'input',
        title: _('Sound inputs'),
        key: 'input-devices',
        empty: _('Inputs appear here once Quick Access has seen them.'),
    },
];

export default class NorviQuickAccessPreferences extends ExtensionPreferences {
    fillPreferencesWindow(window) {
        const settings = this.getSettings();
        const page = new Adw.PreferencesPage({
            title: _('Sound'),
            icon_name: 'audio-speakers-symbolic',
        });
        window.add(page);
        window._groups = [];

        const build = () => {
            for (const group of window._groups)
                page.remove(group);
            window._groups = [];

            const known = settings.get_value('known-devices').deepUnpack();
            const names = settings.get_value('device-names').deepUnpack();
            const hidden = settings.get_strv('hidden-devices');
            // Devices that were renamed or hidden stay listed even when they
            // are not plugged in.
            const labels = new Map(Object.entries(known));
            for (const label of [...Object.keys(names), ...hidden]) {
                if (!labels.has(label))
                    labels.set(label, null);
            }

            for (const {kind, title, key, empty} of kinds()) {
                const group = new Adw.PreferencesGroup({title});
                if (kind === 'output') {
                    group.description = _('Rename a device, or switch it off to keep it out of the Quick Access sound menu. The device in use is always listed.');
                }
                const rows = [...labels].filter(([label, type]) => type === null
                    ? (kind === 'output') === !/\binput\b/i.test(label)
                    : (type === 'input') === (kind === 'input'));
                rows.sort(([a], [b]) => a.localeCompare(b));
                if (rows.length === 0) {
                    group.add(new Adw.ActionRow({title: empty, sensitive: false}));
                }
                for (const [label, type] of rows)
                    group.add(this._row(settings, label, type, key));
                page.add(group);
                window._groups.push(group);
            }
        };

        build();
        settings.connect('changed::known-devices', () => build());
        window.connect('close-request', () => {
            settings.run_dispose();
            return false;
        });
    }

    // The name text of a device, a switch for whether the sheet offers it.
    _row(settings, label, type, listKey) {
        const names = () => settings.get_value('device-names').deepUnpack();
        const row = new Adw.EntryRow({
            title: label,
            text: names()[label] ?? '',
            show_apply_button: true,
            tooltip_text: _('Name to show in Quick Access. Leave empty to show the device’s own name.'),
        });
        row.connect('apply', () => {
            const next = names();
            const text = row.text.trim();
            if (text)
                next[label] = text;
            else
                delete next[label];
            settings.set_value('device-names', new GLib.Variant('a{ss}', next));
        });

        const shown = new Gtk.Switch({
            valign: Gtk.Align.CENTER,
            tooltip_text: _('Show in Quick Access'),
            active: this._offered(settings, label, type, listKey),
        });
        shown.update_property([Gtk.AccessibleProperty.LABEL], [_('Show in Quick Access')]);
        shown.connect('notify::active', () => {
            const hidden = settings.get_strv('hidden-devices').filter(item => item !== label);
            if (shown.active) {
                // With a list of chosen devices, a device outside it must be
                // added for the switch to mean anything.
                const wanted = settings.get_strv(listKey);
                if (wanted.length > 0 && !wanted.some(text => label.includes(text)) && type !== 'bluetooth')
                    settings.set_strv(listKey, [...wanted, label]);
            } else {
                hidden.push(label);
            }
            settings.set_strv('hidden-devices', hidden);
        });
        row.add_suffix(shown);
        return row;
    }

    // Mirrors the extension: hidden wins, then the chosen list, with
    // Bluetooth outputs offered whenever the list is used.
    _offered(settings, label, type, listKey) {
        if (settings.get_strv('hidden-devices').includes(label))
            return false;
        const wanted = settings.get_strv(listKey);
        if (wanted.length === 0)
            return true;
        if (type === 'bluetooth' && settings.get_boolean('bluetooth-outputs'))
            return true;
        return wanted.some(text => label.includes(text));
    }
}
