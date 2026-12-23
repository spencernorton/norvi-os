#!/bin/bash
set -euo pipefail
src=$(realpath "$1")
bin=$(realpath "$2")
out=$(realpath -m "$3")
panel=$(cd "$(dirname "$0")" && pwd)
version=$(dpkg-parsechangelog -l "$panel/debian/changelog" -S Version)
stamp=$(dpkg-parsechangelog -l "$panel/debian/changelog" -S Timestamp)
[[ $version =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]]
base=icon-manager_$version
package=${base}_all.deb
test "$(dpkg-deb -f "$bin/$package" Package)" = icon-manager
test "$(dpkg-deb -f "$bin/$package" Architecture)" = all
test "$(dpkg-deb -f "$bin/$package" Version)" = "$version"
stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT
dpkg-deb -x "$bin/$package" "$stage"
diff -r "$panel/icon_manager" "$stage/usr/lib/icon-manager/icon_manager"
test -x "$stage/usr/bin/icon-manager"
test -s "$stage/usr/share/dbus-1/services/tech.norvi.IconManager1.service"
test -s "$stage/usr/lib/systemd/user/icon-manager-maintain.timer"
mkdir "$out"
cp "$bin/$package" "$out/"
tar -C "$src" --format=gnu --mtime="@$stamp" --owner=0 --group=0 --numeric-owner \
    -cf - "$base.dsc" "$base.tar.xz" | gzip -n > "$out/source.tar.gz"
(cd "$out" && sha256sum "$package" source.tar.gz > SHA256SUMS.txt)
