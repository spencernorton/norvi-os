#!/bin/bash
# Assemble one tested Ubuntu Settings pair and its corresponding Debian source.
set -euo pipefail
if [ "$#" -ne 3 ]; then
  echo "usage: $0 SOURCE_DIR BINARY_DIR NEW_OUTPUT_DIR" >&2
  exit 2
fi
panel=$(cd "$(dirname "$0")" && pwd)
src=$(realpath "$1")
bin=$(realpath "$2")
out=$(realpath -m "$3")
stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT

version=$(dpkg-parsechangelog -l "$panel/changelog.entry" -S Version)
stamp=$(dpkg-parsechangelog -l "$panel/changelog.entry" -S Timestamp)
release=${version#*:}
program="$bin/gnome-control-center_${release}_amd64.deb"
data="$bin/gnome-control-center-data_${release}_all.deb"
dsc="gnome-control-center_${release}.dsc"
test "$(dpkg-deb -f "$program" Package)" = gnome-control-center
test "$(dpkg-deb -f "$data" Package)" = gnome-control-center-data
test "$(dpkg-deb -f "$program" Architecture)" = amd64
test "$(dpkg-deb -f "$data" Architecture)" = all
for package in "$program" "$data"; do
  test "$(dpkg-deb -f "$package" Version)" = "$version"
done
dpkg-deb -f "$program" Depends | tr ',' '\n' | sed 's/^ *//' |
  grep -Fx "gnome-control-center-data (= $version)"
dpkg-deb -x "$program" "$stage/app"
dpkg-deb -x "$data" "$stage/art"
cmp "$panel/native/ai_access.py" "$stage/app/usr/libexec/norvi-ai-access"
desktop-file-validate "$stage/app/usr/share/applications/gnome-ai-access-panel.desktop"
test -s "$stage/art/usr/share/icons/hicolor/scalable/apps/org.gnome.Settings-ai-access-symbolic.svg"

# Use only the three source inputs. Verify that the archive alone can restore
# the patched sources, including the exact reader installed above.
mkdir "$stage/source"
cp "$src/$dsc" "$src/gnome-control-center_${release}.debian.tar.xz" \
   "$src/gnome-control-center_${release%-*}.orig.tar.xz" "$stage/source/"
tar --sort=name --mtime="@$stamp" --owner=0 --group=0 --numeric-owner \
  -C "$stage" -cf - source | gzip -n > "$stage/source.tar.gz"
mkdir "$stage/check"
tar -xzf "$stage/source.tar.gz" -C "$stage/check"
dpkg-source -x "$stage/check/source/$dsc" "$stage/check/rebuilt"
test "$(dpkg-parsechangelog -l "$stage/check/rebuilt/debian/changelog" -S Version)" = "$version"
cmp "$stage/check/rebuilt/panels/norvi/ai_access.py" "$stage/app/usr/libexec/norvi-ai-access"
mkdir "$out"
cp "$program" "$data" "$stage/source.tar.gz" "$out/"
(cd "$out" && sha256sum -- *.deb source.tar.gz > SHA256SUMS.txt && sha256sum --check SHA256SUMS.txt)
