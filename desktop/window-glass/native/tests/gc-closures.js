// Signals can still call the handlers of a disposed object while garbage is collected in slices.
// The handlers must therefore go all at once, before their memory does. Ubuntu's GJS fails this
// too: the JavaScript engine starts sliced collections of its own, and the handlers go one by one.
import GLib from 'gi://GLib';
import GObject from 'gi://GObject';

const Emitter = GObject.registerClass({Signals: {sig: {}}}, class Emitter extends GObject.Object {});
const HANDLERS = 100;
const emitters = Array.from({length: 600}, () => new Emitter());
const loop = GLib.MainLoop.new(null, false);
const start = GLib.get_monotonic_time();
const seen = new Set();
let called, next = 0, reuse = [];

for (let i = 0; i < emitters.length * HANDLERS; i++) {
    const owner = new Emitter(), data = {i};
    emitters[i % emitters.length].connect_object('sig', () => {
        called += data.i === i ? 1 : NaN;
    }, owner, 0);
    owner.run_dispose();
}
new Emitter().connect('sig', () => {});  // Dropping this one arms the collection, ten seconds from now.

GLib.timeout_add(GLib.PRIORITY_DEFAULT, 5, () => {
    const seconds = (GLib.get_monotonic_time() - start) / 1e6;
    if (seconds > 9) {
        // Take over the memory of handlers that are already gone.
        reuse.push(Array.from({length: 3000}, (_, i) => ({i: -i, f: () => (called = NaN)})));
        reuse = reuse.slice(-60);
        called = 0;
        emitters[next++ % emitters.length].emit('sig');
        seen.add(called);
    }
    if (seconds > 14)
        loop.quit();
    return seconds <= 14;
});
loop.run();

// All handlers before the collection, none after it, and nothing else in between.
if ([...seen].join() !== `${HANDLERS},0`)
    throw new Error(`handlers called per signal: ${[...seen].join()}`);
