#!/bin/bash
# Prepare a standard Debian source package from the pinned Ubuntu source.
set -euo pipefail
if [ "$#" -ne 2 ]; then echo "usage: $0 OUTPUT_DIR DOWNLOAD_CACHE" >&2; exit 2; fi
root=$(cd "$(dirname "$0")" && pwd)
out=$(realpath -m "$1")
cache=$(realpath -m "$2")
mkdir -p "$out"
work="$out/gnome-control-center-50.3"
test ! -e "$work"
python3 "$root/scripts/prepare-source.py" --cache "$cache" --output "$work"
python3 "$root/scripts/integrate-source.py" "$work"
(cd "$work" && patch --batch --fuzz=0 -p1 < "$root/packaging.patch")
{ cat "$root/changelog.entry"; echo; cat "$work/debian/changelog"; } > "$out/changelog"
mv "$out/changelog" "$work/debian/changelog"
cat >> "$work/debian/copyright" <<'EOF'

Files: panels/norvi/*
Copyright: 2026 Spencer Norton
License: GPL-2+
 On Debian systems the GNU General Public License version 2 is available
 in /usr/share/common-licenses/GPL-2.
EOF
cp "$cache/gnome-control-center_50.3.orig.tar.xz" "$out/"
cd "$out"
dpkg-source --auto-commit -b "$work"
