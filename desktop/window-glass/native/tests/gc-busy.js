// A collection that has started must finish while drawing keeps the main loop busy.
// If its slices wait for 1.5 seconds, the engine does the whole rest in one go.
import GLib from 'gi://GLib';
import GObject from 'gi://GObject';

const Emitter = GObject.registerClass({Signals: {sig: {}}}, class Emitter extends GObject.Object {});
const loop = GLib.MainLoop.new(null, false);
const heap = Array.from({length: 1e6}, (_, i) => ({i}));  // Work for many slices.

function collecting() {
    for (let id = 1; id < 100; id++) {
        const source = GLib.MainContext.default().find_source_by_id(id);
        if (source?.get_name()?.includes('Big Hammer slice'))
            return true;
    }
    return false;
}

new Emitter().connect('sig', () => {});  // Dropping this one arms a collection, ten seconds from now.
let started = false;
GLib.timeout_add(GLib.PRIORITY_DEFAULT, 5, () => {
    started = collecting();
    if (!started)
        return GLib.SOURCE_CONTINUE;
    GLib.idle_add(GLib.PRIORITY_DEFAULT_IDLE, () => {
        GLib.usleep(1000);
        return GLib.SOURCE_CONTINUE;
    });
    GLib.timeout_add_seconds(GLib.PRIORITY_DEFAULT, 3, () => loop.quit());
    return GLib.SOURCE_REMOVE;
});
GLib.timeout_add_seconds(GLib.PRIORITY_DEFAULT, 20, () => loop.quit());
loop.run();

if (!started || collecting())
    throw new Error(`the collection of ${heap.length} objects ${started ? 'waited behind drawing' : 'never ran in slices'}`);
