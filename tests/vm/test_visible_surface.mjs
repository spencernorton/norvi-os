// Runs with Node locally and with the guest's real GJS before VM acceptance.
import {hasVisibleSurface, until} from './session-probe/visible-surface.js';

function check(condition, message) {
    if (!condition)
        throw new Error(message);
}

let clock = 0;
const actor = {mapped: true, width: 0, height: 0};
const app = {get_windows: () => [{get_compositor_private: () => actor}]};
await until(() => hasVisibleSurface(app), () => 'refused', {
    now: () => clock,
    wait: async milliseconds => {
        clock += milliseconds * 1000;
        if (clock === 50000000) {
            actor.width = 640;
            actor.height = 480;
        }
    },
});
check(clock === 50000000, 'A mapped empty actor must wait for a late allocation');
check(hasVisibleSurface(app), 'The allocated surface must be accepted');
actor.mapped = false;
check(!hasVisibleSurface(app), 'A disappearing window must still fail the later stability check');

for (const windows of [[], [null], [{mapped: false, width: 640, height: 480}],
                       [{mapped: true, width: 0, height: 480}], [{mapped: true, width: 640, height: 0}]]) {
    clock = 0;
    let refused = false;
    try {
        await until(() => hasVisibleSurface({get_windows: () => windows.map(value => ({
            get_compositor_private: () => value,
        }))}), () => 'refused', {
            now: () => clock,
            wait: async milliseconds => { clock += milliseconds * 1000; },
        });
    } catch (error) {
        refused = error.message === 'refused';
    }
    check(refused && clock === 60000000, 'Absent, unmapped and empty surfaces must time out');
}
console.log('PASS: delayed allocation, visibility, stability and bounded refusal');
