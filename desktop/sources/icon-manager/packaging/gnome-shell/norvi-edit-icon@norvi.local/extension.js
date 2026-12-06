// SPDX-License-Identifier: GPL-2.0-or-later
import Gio from 'gi://Gio';
import GioUnix from 'gi://GioUnix';
import {AppMenu} from 'resource:///org/gnome/shell/ui/appMenu.js';
import {Extension, InjectionManager} from 'resource:///org/gnome/shell/extensions/extension.js';
import * as Main from 'resource:///org/gnome/shell/ui/main.js';

export default class EditIconExtension extends Extension {
    enable() {
        this._injections = new InjectionManager();
        this._items = new Set();
        const items = this._items;
        if (!GioUnix.DesktopAppInfo.new('gnome-icons-panel.desktop'))
            return;

        this._injections.overrideMethod(AppMenu.prototype, 'setApp', original => function (app) {
            const result = original.call(this, app);
            const id = app?.get_id();
            const eligible = Boolean(id?.endsWith('.desktop') && !id.startsWith('-'));
            // Existing installations may already supply this action.
            if (eligible && !this._norviEditIconItem) {
                const item = this.addAction('Edit Icon', () => {
                    const selected = this._app?.get_id();
                    if (selected?.endsWith('.desktop') && !selected.startsWith('-')) {
                        Gio.Subprocess.new(['icon-manager', 'open', selected], Gio.SubprocessFlags.NONE);
                        Main.overview.hide();
                    }
                });
                this._norviEditIconItem = item;
                items.add(item);
                item.connect('destroy', () => {
                    items.delete(item);
                    if (this._norviEditIconItem === item)
                        this._norviEditIconItem = null;
                });
            }
            if (items.has(this._norviEditIconItem))
                this._norviEditIconItem.visible = eligible;
            return result;
        });
    }

    disable() {
        this._injections.clear();
        for (const item of this._items)
            item.destroy();
        this._items.clear();
        this._injections = null;
        this._items = null;
    }
}
