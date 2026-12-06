#!/bin/bash
# Prepare the distribution's Desktop Icons package with the native shortcut.
set -euo pipefail
if [ "$#" -ne 2 ]; then echo "usage: $0 OUTPUT_DIR DOWNLOAD_CACHE" >&2; exit 2; fi
root=$(cd "$(dirname "$0")" && pwd)
out=$(realpath -m "$1")
cache=$(realpath -m "$2")
mkdir -p "$out" "$cache"
version=50.26.04.8ubuntu
src=gnome-shell-ubuntu-extensions
work="$out/$src-$version"
test ! -e "$work"
cd "$cache"
while read -r sha name; do
    if [ ! -f "$name" ]; then
        curl --fail --show-error --location --proto '=https' --output "$name.tmp" \
            "https://archive.ubuntu.com/ubuntu/pool/main/g/$src/$name"
        mv "$name.tmp" "$name"
    fi
    printf '%s  %s\n' "$sha" "$name" | sha256sum --check -
done < "$root/SHA256SUMS"
dpkg-source -x "$src"_$version.dsc "$work"
cd "$work"
patch --batch --fuzz=0 -p1 < "$root/edit-icon.patch"
{ cat "$root/changelog.entry"; echo; cat debian/changelog; } > debian/changelog.new
mv debian/changelog.new debian/changelog
cd "$out"
dpkg-source -b "$work"
