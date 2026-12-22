# Native glass support for Ubuntu GNOME Shell

This component adds optional damage bounds and effect-list notifications for the Ubuntu 26.04 amd64 desktop. A compatible GNOME Shell can tell when a background change reaches a glass pane. The extension can use Ubuntu's normal repaint notifications on other builds.

## Build

Restore the exact upstream inputs before building. A release includes both `source.tar.gz` and `upstream-source.tar.gz`. From the extracted source root, restore the supplement with `python3 -I desktop/window-glass/source-inputs.py unpack /path/to/upstream-source.tar.gz`. A fresh Git checkout can instead run `python3 -I desktop/window-glass/source-inputs.py fetch`. The digest checks use `desktop/window-glass/source-inputs.lock.json`.

Install the top-level package build tools and the build dependencies in an amd64 Ubuntu 26.04 builder. Run the following commands from the repository root.

```sh
apt-get update
apt-get -y --no-install-recommends --build-profiles=nocheck build-dep \
    ./desktop/window-glass/native/upstream/mutter_50.1-0ubuntu2.6.dsc \
    ./desktop/window-glass/native/upstream/gnome-shell_50.1-0ubuntu1.5.dsc \
    ./desktop/window-glass/native/upstream/gjs_1.88.0-1.dsc
desktop/window-glass/native/build "$DESTDIR"
```

The build checks the hashes in `sources.sha256`, unpacks Ubuntu's sources, applies the patches beside this file, and runs Ubuntu's binary build of Mutter offline. From GNOME Shell and GJS it builds only the library that is patched, with Ubuntu's own configuration. Only the five private libraries, startup selector, generator, loader and license information enter the package staging directory. The top-level build should run `python3 -I desktop/window-glass/native/install-overlay.py "$DESTDIR"` after Debian's final stripping step. This records hashes of the exact installed payload.

The verified source supplement contains the original tarball, Debian packaging tarball and source descriptor of the three Ubuntu packages, and the original Blur my Shell v76 commit archive. The release's project-source archive contains these patches, loader, build scripts and the readable input lock. Taken together they supply the complete corresponding source for the package. Keep both archives available alongside the binaries. Ubuntu's licensing notices are installed under `/usr/share/doc/norvi-window-glass/` as `mutter-copyright.gz`, `gnome-shell-copyright` and `gjs-copyright`.

## Activation

The systemd user generator recognizes Ubuntu's verified GNOME Shell unit and emits a drop-in for `org.gnome.Shell@ubuntu.service`. At each start a compatibility check reads the OS identity, installed Mutter, GNOME Shell and GJS package versions, the hashes of the installed binary interfaces and the hashes of the five private libraries and the loader. It also honors a user's existing loader or `GLIBC_TUNABLES` settings or a `~/.config/norvi-window-glass/disable-native` file. The unit runs Ubuntu's ordinary `/usr/bin/gnome-shell` in every case. Removing the opt-out file restores automatic selection at the next eligible Shell start.

An eligible launch uses glibc's object-search audit hook for the three known Mutter SONAMEs, GNOME Shell's style library, GJS and their Ubuntu paths. GNOME's dynamic linker and GObject Introspection then reach the same library objects. The hook checks the Shell executable and a one-use PID marker, clears the variables the unit set for it, and pins the files with close-on-exec descriptors. Child applications load system libraries. The hook subscribes only to library searches. No polling or per-frame callback runs in the loader. [Linux dynamic-linker auditing](https://man7.org/linux/man-pages/man7/rtld-audit.7.html)

A newer Ubuntu package, an unrecognized OS, a changed system library, an incomplete payload or an unavailable compatibility helper gives the next Shell Ubuntu's stock libraries. A changed vendor unit keeps its vendor command. The GNOME Shell already running continues to use its mapped objects until it exits. A package install or removal can reload user unit declarations without restarting the desktop. [systemd generators](https://www.freedesktop.org/software/systemd/man/latest/systemd.generator.html)

## Memory

NVIDIA's OpenGL driver keeps an ordinary memory copy of every texture. The copy only occupies RAM once something touches it, and GNOME Shell's usual way of uploading an image and building its mipmaps does. `nvidia-texture-copies.patch` uploads through a pixel buffer and declares every mipmap level first, so the copies stay empty. It acts only when the OpenGL vendor is NVIDIA and the kernel module saves all video memory while the computer sleeps. Ubuntu's NVIDIA packages ask for that; `/proc/driver/nvidia/params` shows `PreserveVideoMemoryAllocations: 1` when the module took it. Without it, the driver restores textures from those copies. A masked `sleep.target` also qualifies. The Shell checks this once, so sign out and in after unmasking it.

An eligible launch also fixes two glibc malloc thresholds at 1 MiB. By default glibc raises them after it frees a large buffer. The next ones then come from the heap and leave gaps that are never returned to the system. The loader clears `GLIBC_TUNABLES` once glibc has read it, so applications started from the Shell keep the defaults.

## Style rules

GNOME Shell styles its widgets with CSS. For each widget it tries every selector of every stylesheet, and one changed class styles everything below that widget again. Ubuntu's theme has about 3,600 selectors, and extensions add their own. `st-rule-index.patch` keeps the selectors that need a certain class or id in a table, so a widget only tries the ones that can match. The rules that apply, and their order, stay the same.

## Garbage collection

GNOME Shell runs its JavaScript in GJS. Whenever something outside JavaScript lets go of an object, GJS arms a full garbage collection for ten seconds later. The clock, device updates and extensions do that all the time, so the Shell collects every ten seconds and nothing moves for 20 to 50 ms. `gjs-gc-slices.patch` runs the same collection in slices of about 2 ms and leaves time to draw between them. It uses the incremental collector of the JavaScript engine, which GJS already turns on. Other GJS programs keep Ubuntu's library.

A collection starts only when the main loop is idle. Its slices then run at normal priority. If they had to wait behind drawing for 1.5 seconds, the engine would do the whole rest in one go. `tests/gc-busy.js` checks this.

The Shell's main loop now runs between the step that finds the dead objects and the steps that free them, and signals can still call the handlers of a disposed object in that time. The patch therefore disconnects such handlers in the first step. `tests/gc-closures.js` checks this.

## Frames

Mutter registers a kernel framebuffer for every frame it draws and closes it again when the next frame is on screen. Both calls run on the Shell's main thread. In NVIDIA's driver they wait for a lock that all GPU programs on the computer share, so starting a game or closing a video could stop the desktop for a tenth of a second. A monitor's frames rotate through about three buffers. `swapchain-framebuffers.patch` registers each buffer once and closes its framebuffer when the buffer is freed. It acts on every graphics driver. Fullscreen windows that Mutter shows directly, without drawing them itself, still register their own buffers.

The tests below run headless and never register a framebuffer. After changing or refreshing this patch, also check a session with a display: a running animation, a mode change, and the screen off and on again. A virtual machine with virtio-gpu is enough.

## Test a staged package

On an amd64 Ubuntu host with matching GNOME Shell, bubblewrap, dbus-daemon and Mesa software rendering, extract the package to a temporary directory and supply the two original Ubuntu packages to the fixture.

```sh
dpkg-deb -x "$GLASS_DEB" "$STAGE"
python3 -I desktop/window-glass/native/tests/run-linux.py "$STAGE" \
    "$UBUNTU_MUTTER_DEB" "$UBUNTU_GIR_DEB"
export LD_LIBRARY_PATH="$STAGE/usr/lib/x86_64-linux-gnu/norvi-window-glass"
gjs -m desktop/window-glass/native/tests/gc-closures.js
gjs -m desktop/window-glass/native/tests/gc-busy.js
```

Each case starts GNOME Shell with a virtual monitor, a private Wayland session and a new home. An extension queries both GObject signals, compares the style of two widgets with fixed values, drops an open file that the collector has to close, and launches a child that opens Mutter. The fixture checks the shell executable, mapped objects and child environment. The fallback cases cover a simulated newer Ubuntu revision, user opt-out, an earlier crash, a modified stock library, missing files, an empty manifest, another OS release, a changed Ubuntu unit and a new vendor-provided Ubuntu instance service.
