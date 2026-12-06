# Native Settings package sources

These sources build the native Appearance and Icons panels, the Icon Manager service and Ubuntu's desktop-launcher Edit Icon action on Ubuntu 26.04. Wallpaper Suite and its Settings service come from the [Wallpaper Suite repository](https://github.com/spencernorton/wallpaper-suite). The dock action comes from [XDock](https://github.com/spencernorton/xdock).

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
