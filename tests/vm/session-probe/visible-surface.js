export function hasVisibleSurface(app) {
    return app.get_windows().some(window => {
        const actor = window.get_compositor_private();
        // Mapping can precede the first nonempty compositor allocation.
        return actor?.mapped && actor.width > 0 && actor.height > 0;
    });
}

// A busy host can stop the guest for seconds, so a fixed wait proves nothing.
// A condition that never comes true still fails, with its own message.
export async function until(condition, describe, {now, wait}) {
    const deadline = now() + 60000000;
    while (!condition()) {
        if (now() >= deadline)
            throw new Error(describe());
        await wait(50);
    }
}
