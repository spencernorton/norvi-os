# Native Settings package sources

These sources build the native Appearance, Icons and AI Access panels, the Icon Manager service and Ubuntu's desktop-launcher Edit Icon action on Ubuntu 26.04. Wallpaper Suite and its Settings service come from the [Wallpaper Suite repository](https://github.com/spencernorton/wallpaper-suite). The dock action comes from [XDock](https://github.com/spencernorton/xdock).

Enable Ubuntu source repositories and install the build dependencies in a disposable Ubuntu 26.04 environment. From this directory, run:

    sudo apt-get update
    sudo apt-get install build-essential dpkg-dev debhelper dh-python curl ca-certificates
    sudo apt-get build-dep gnome-control-center gnome-shell-ubuntu-extensions
    ./gnome-control-center/source.sh /tmp/settings-src /tmp/ubuntu-sources
    ./desktop-icons/source.sh /tmp/desktop-icons-src /tmp/ubuntu-sources
    (cd /tmp/settings-src/gnome-control-center-50.3 && dpkg-buildpackage -us -uc -b)
    (cd /tmp/desktop-icons-src/gnome-shell-ubuntu-extensions-50.26.04.8ubuntu && dpkg-buildpackage -us -uc -b)
    (cd icon-manager && dpkg-buildpackage -us -uc -b)

Each source script verifies the SHA-256 digests of the Ubuntu input files and produces a Debian .dsc and its accompanying archives. Use a new output directory for each build. Retaining the download cache allows the builds to run offline. The original Ubuntu package names, changelogs, distribution patches and copyright files stay with the generated source.

The Settings build publishes a separate `native-icon-manager-candidate` artifact for the Icons service. It includes the package, the Debian source descriptor and native source archive together in `source.tar.gz`, and a checksum manifest. Extract the source bundle and use `dpkg-source -x icon-manager_2.0.0.dsc` to rebuild it. Installing the package makes its session service available on demand and enables background maintenance for customized icons. Maintenance can repair launchers and restore an application's icon when it ships new artwork.

## Fast Blur

**Settings → Appearance → Fast Blur** creates or removes `~/.config/norvi-window-glass/enable-native`. The [window-glass package](../window-glass/native/README.md) reads it at the next login. The switch is hidden unless a window-glass package that knows the file is installed.

## AI Access

In a desktop built with this Settings pair, open **Settings → AI Access** below Apps or run `gnome-control-center ai-access`. It works without an account, a hosted model, a background agent or a separate test environment.

- **Helios** shows the provider, current status and start time for confirmed turns in the default local profile. Idle chats stay hidden. A partial view includes only current reports. An unavailable status means that Settings could not check. Helios 0.131.0 includes the activity observer. Helios 0.130.1 provides tool declarations only.
- **Terminal Clients** counts open Codex CLI and Claude Code executables attached to a terminal for the current account. They can be idle. Background processes, wrappers and custom installations can be missed. Keep these counts separate from active Helios turns.
- **Apps & Tools** lists supported declarations from installed packages. Search by name or effect. Select the refresh button after installing or updating an app. A changed or unrecognized declaration file is marked unavailable.
- **Permissions** explains where to respond to requests and stop a task. Settings cannot grant, revoke or stop access. Other applications may already have separate screen, input or workspace permissions.

This source preview uses a prerelease package version. The Ubuntu update makes it newer than the previous public Settings source. Compare the complete Debian version before replacing any newer build.

The panel samples local activity about every three seconds while visible. Each report expires independently after six seconds. The reader sends numeric status, counts and times to Settings. It omits titles, prompts, identifiers and command lines. It keeps no history. The catalog is a separate snapshot and has no invocation interface.

### Compatibility checks

The catalog checks package ownership and file content against the [Office declarations](https://github.com/spencernorton/norvi-office/blob/v1.7.2/norvi-office/experiments/agent-bridge/extension/pythonpath/norvi_agent/schemas.py) and [Helios desktop tools](https://github.com/spencernorton/helios/blob/v0.130.1/src/helios/backend/os_navigator.py). It does not parse or run provider code to discover tools. For live status the reader checks all six Helios source files in the observer import path, including the three package initializers and the path helper. The installed Helios package must list all six files and be fully configured. The check allows only the literal version string in the top-level initializer to vary. The reader then imports the system package and its activity module, which runs normal package initialization. Settings starts isolated Python without site customization and adds only the distribution package directory. It uses the default profile’s local work database in read-only mode, worker registrations and recent activity reports. Activity support is specific to the [Helios observer](https://github.com/spencernorton/helios/blob/87e154d64419c1e82f2c21d615eb7ea1c9bda6a7/src/helios/backend/execution_activity.py) and its child registry. If any check fails, live status stays unavailable while terminal counts and the catalog work independently.

When updating a compatibility entry, compare the declarations and status fields with the corresponding release, verify the installed paths and digests and run `python3 -IB -m unittest discover -s gnome-control-center/tests` with PyGObject installed. On a disposable desktop, check an empty installation, changed app data, an expired report and a return to the previous Settings pair. Replace the program and matching data package together. There is no per-user migration.
