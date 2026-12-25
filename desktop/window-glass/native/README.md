# Native glass support for Ubuntu GNOME Shell

This component adds optional damage bounds and effect-list notifications for the Ubuntu 26.04 amd64 desktop. A compatible GNOME Shell can tell when a background change reaches a glass pane. The extension can use Ubuntu's normal repaint notifications on other builds.

## Build

Restore the exact upstream inputs before building. A release includes both `source.tar.gz` and `upstream-source.tar.gz`. From the extracted source root, restore the supplement with `python3 -I desktop/window-glass/source-inputs.py unpack /path/to/upstream-source.tar.gz`. A fresh Git checkout can instead run `python3 -I desktop/window-glass/source-inputs.py fetch`. The digest checks use `desktop/window-glass/source-inputs.lock.json`.

Install the top-level package build tools and the build dependencies in an amd64 Ubuntu 26.04 builder. Run the following commands from the repository root.

```sh
apt-get update
apt-get -y --no-install-recommends --build-profiles=nocheck build-dep \
    ./desktop/window-glass/native/upstream/mutter_50.1-0ubuntu2.6.dsc \
    ./desktop/window-glass/native/upstream/gnome-shell_50.1-0ubuntu1.5.dsc
desktop/window-glass/native/build "$DESTDIR"
```

The build checks the hashes in `sources.sha256`, unpacks Ubuntu's sources, applies the patches beside this file, and runs Ubuntu's binary build of Mutter offline. From GNOME Shell it builds only the style library, with Ubuntu's own configuration. Only the four private libraries, startup selector, generator, loader and license information enter the package staging directory. The top-level build should run `python3 -I desktop/window-glass/native/install-overlay.py "$DESTDIR"` after Debian's final stripping step. This records hashes of the exact installed payload.

The verified source supplement contains the original tarball, Debian packaging tarball and source descriptor of both Ubuntu packages, and the original Blur my Shell v76 commit archive. The release's project-source archive contains these patches, loader, build scripts and the readable input lock. Taken together they supply the complete corresponding source for the package. Keep both archives available alongside the binaries. Ubuntu's licensing notices are installed under `/usr/share/doc/norvi-window-glass/` as `mutter-copyright.gz` and `gnome-shell-copyright`.

## Activation

The systemd user generator recognizes Ubuntu's verified GNOME Shell unit and emits a drop-in for `org.gnome.Shell@ubuntu.service`. At each start a compatibility check reads the OS identity, installed Mutter and GNOME Shell package versions, the hashes of the installed binary interfaces and the hashes of the four private libraries and the loader. It selects the private libraries only if the user has turned them on, which creates `~/.config/norvi-window-glass/enable-native`, and leaves a user's existing loader or `GLIBC_TUNABLES` settings alone. The unit runs Ubuntu's ordinary `/usr/bin/gnome-shell` in every case.

One build serves each GNOME Shell version that has an `ubuntu-VERSION.sha256` file here. Add a version only if Ubuntu's update leaves GNOME Shell's C sources unchanged. Otherwise rebuild from the new source.

An eligible launch uses glibc's object-search audit hook for the three known Mutter SONAMEs, GNOME Shell's style library and their Ubuntu paths. GNOME's dynamic linker and GObject Introspection then reach the same library objects. The hook checks the Shell executable and a one-use PID marker, clears the variables the unit set for it, and pins the files with close-on-exec descriptors. Child applications load system libraries. The hook subscribes only to library searches. No polling or per-frame callback runs in the loader. [Linux dynamic-linker auditing](https://man7.org/linux/man-pages/man7/rtld-audit.7.html)

A newer Ubuntu package, an unrecognized OS, a changed system library, an incomplete payload or an unavailable compatibility helper gives the next Shell Ubuntu's stock libraries. A changed vendor unit keeps its vendor command. The GNOME Shell already running continues to use its mapped objects until it exits. A package install or removal can reload user unit declarations without restarting the desktop. [systemd generators](https://www.freedesktop.org/software/systemd/man/latest/systemd.generator.html)

## Memory

NVIDIA's OpenGL driver keeps an ordinary memory copy of every texture. The copy only occupies RAM once something touches it, and GNOME Shell's usual way of uploading an image and building its mipmaps does. `nvidia-texture-copies.patch` uploads through a pixel buffer and declares every mipmap level first, so the copies stay empty. It acts only when the OpenGL vendor is NVIDIA and the kernel module saves all video memory while the computer sleeps. Ubuntu's NVIDIA packages ask for that; `/proc/driver/nvidia/params` shows `PreserveVideoMemoryAllocations: 1` when the module took it. Without it, the driver restores textures from those copies. A masked `sleep.target` also qualifies. The Shell checks this once, so sign out and in after unmasking it.

An eligible launch also fixes two glibc malloc thresholds at 1 MiB. By default glibc raises them after it frees a large buffer. The next ones then come from the heap and leave gaps that are never returned to the system. The loader clears `GLIBC_TUNABLES` once glibc has read it, so applications started from the Shell keep the defaults.

## Style rules

GNOME Shell styles its widgets with CSS. For each widget it tries every selector of every stylesheet, and one changed class styles everything below that widget again. Ubuntu's theme has about 3,600 selectors, and extensions add their own. `st-rule-index.patch` keeps the selectors that need a certain class or id in a table, so a widget only tries the ones that can match. The rules that apply, and their order, stay the same.

## Frames

Mutter registers a kernel framebuffer for every frame it draws and closes it again when the next frame is on screen. Both calls run on the Shell's main thread. In NVIDIA's driver they wait for a lock that all GPU programs on the computer share, so starting a game or closing a video could stop the desktop for a tenth of a second. A monitor's frames rotate through about three buffers. `swapchain-framebuffers.patch` registers each buffer once and closes its framebuffer when the buffer is freed. It acts only on NVIDIA's driver. Reuse has not been tried on a real AMD or Intel monitor, and the wait has not been seen there. Fullscreen windows that Mutter shows directly, without drawing them itself, still register their own buffers.

The tests below run headless and never register a framebuffer. After changing or refreshing this patch, also check a session with a display: a running animation, a mode change, and the screen off and on again. A virtual machine with virtio-gpu covers the path of the other drivers. NVIDIA needs a real monitor.

## Test a staged package

On an amd64 Ubuntu host with matching GNOME Shell, bubblewrap, dbus-daemon and Mesa software rendering, extract the package to a temporary directory and supply the two original Ubuntu packages to the fixture.

```sh
dpkg-deb -x "$GLASS_DEB" "$STAGE"
python3 -I desktop/window-glass/native/tests/run-linux.py "$STAGE" \
    "$UBUNTU_MUTTER_DEB" "$UBUNTU_GIR_DEB"
```

Each case starts GNOME Shell with a virtual monitor, a private Wayland session and a new home. An extension queries both GObject signals, compares the style of two widgets with fixed values and launches a child that opens Mutter. The fixture checks the shell executable, mapped objects and child environment. The fallback cases cover a simulated newer Ubuntu revision, a user who has not turned the libraries on, an earlier crash, a modified stock library, missing files, an empty manifest, another OS release, a changed Ubuntu unit and a new vendor-provided Ubuntu instance service.
