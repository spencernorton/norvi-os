# Icon Manager

Icon Manager supplies application icons, artwork history and launcher maintenance for the Icons panel in GNOME Settings. The session service activates on demand. The packaged GNOME Shell action runs the same command as a terminal.

    icon-manager open org.gnome.Calculator.desktop

Run dpkg-buildpackage -us -uc -b from this directory on Ubuntu 26.04 after installing the Build-Depends in debian/control. The package includes the migration utility for previous per-user installations. The Python implementation uses the MIT license. The GNOME Shell extension uses GPL-2.0-or-later.
