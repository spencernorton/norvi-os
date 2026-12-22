// SPDX-License-Identifier: GPL-3.0-or-later
import Clutter from 'gi://Clutter';
import Gio from 'gi://Gio';
import GLib from 'gi://GLib';
import GObject from 'gi://GObject';
import Meta from 'gi://Meta';
import St from 'gi://St';
import * as Main from 'resource:///org/gnome/shell/ui/main.js';
import {Extension} from 'resource:///org/gnome/shell/extensions/extension.js';

// What GNOME's style rules give two widgets, with and without the test's own stylesheets.
function styles() {
    const write = (name, css) => {
        const file = Gio.File.new_for_path(GLib.build_filenamev([GLib.get_user_state_dir(), name]));
        file.replace_contents(css, null, false, Gio.FileCreateFlags.NONE, null);
        return file;
    };
    write('imported.css', '.a { -import: 1; -order: 0; }');
    const first = write('first.css', `@import url("imported.css");
        * { -any: 1; -weight: 1; }
        StLabel { -type: 2; -weight: 2; }
        #n { -weight: 5; -id: 3; }
        .a { -weight: 3; -order: 1; }
        StLabel.a { -weight: 4; }
        .a, .b, .none { -order: 3; -list: 4; }
        .b { -order: 2; }
        .outer .a { -inside: 5; }
        .outer > .a { -child: 6; }
        .other .a { -inside: 9; }
        .a:hover { -state: 7; }
        .A, .aa, #m { -order: 9; }`);
    const second = write('second.css', '.b { -order: 8; } .a.b { -both: 9; }');
    const outer = new St.BoxLayout({style_class: 'outer'});
    const label = new St.Label({name: 'n', style_class: 'a b a', text: 'x'});
    const plain = new St.Label({text: 'x'});
    outer.add_child(label);
    outer.add_child(plain);
    Main.uiGroup.add_child(outer);
    const names = ['any', 'type', 'id', 'weight', 'order', 'import', 'list', 'inside', 'child', 'state', 'both'];
    const read = () => [label, plain].map(widget => names.map(name => {
        const [found, value] = widget.get_theme_node().lookup_double(`-${name}`, false);
        return found ? value : null;
    }));
    const theme = St.ThemeContext.get_for_stage(global.stage).get_theme();
    const seen = [read()];
    theme.load_stylesheet(first);
    seen.push(read());
    theme.load_stylesheet(second);
    label.add_style_pseudo_class('hover');
    seen.push(read());
    theme.unload_stylesheet(first);
    seen.push(read());
    theme.unload_stylesheet(second);
    seen.push(read());
    outer.destroy();
    return seen;
}

export default class LoaderProbe extends Extension {
    enable() {
        // Initialize classes before asking whether the native libraries export the signals.
        GObject.type_class_ref(Clutter.Actor.$gtype);
        GObject.type_class_ref(Meta.WindowActor.$gtype);
        const flags = Gio.SubprocessFlags.STDOUT_PIPE | Gio.SubprocessFlags.STDERR_PIPE;
        const child = Gio.Subprocess.new(['/usr/bin/python3', '-I', '/opt/test/child.py'], flags);
        const [, output, error] = child.communicate_utf8(null, null);
        if (!child.get_successful()) throw Error(error);
        const result = {
            bounds: !!GObject.signal_lookup('damaged-with-bounds', Meta.WindowActor.$gtype),
            effects: !!GObject.signal_lookup('norvi-effects-changed', Clutter.Actor.$gtype),
            preload: GLib.getenv('LD_PRELOAD'), audit: GLib.getenv('LD_AUDIT'),
            marker: GLib.getenv('NORVI_WINDOW_GLASS_LAUNCH_PID'),
            tunables: GLib.getenv('GLIBC_TUNABLES'),
            styles: styles(),
            child: JSON.parse(output),
        };
        // Nothing keeps this. It stays open until the garbage collector finds it.
        Gio.File.new_for_path('/opt/test/run-linux.py').read(null);
        GLib.file_set_contents(GLib.build_filenamev([GLib.get_user_state_dir(), 'result.json']),
                               JSON.stringify(result));
    }
    disable() {}
}
