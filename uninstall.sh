#!/usr/bin/env bash
# norvi-os — remove NorviTech branding, restore stock Ubuntu boot/login/About.
# Idempotent; safe on a box where install.sh never ran.
set -euo pipefail

[ "$(id -u)" -eq 0 ] || { echo "run as root: sudo ./uninstall.sh" >&2; exit 1; }

THEME_DIR=/usr/share/plymouth/themes/norvitech
GREETER=/etc/gdm3/greeter.dconf-defaults
SHARE=/usr/local/share/norvitech
DIVERT_SUFFIX=.stock-norvi

echo "== plymouth"
update-alternatives --remove default.plymouth "$THEME_DIR/norvitech.plymouth" 2>/dev/null || true
# Bring back a hand-picked theme, unless another one was picked since.
if [ -f "$SHARE/plymouth.before" ] &&
   update-alternatives --query default.plymouth 2>/dev/null | grep '^Status: auto' >/dev/null; then
  update-alternatives --set default.plymouth "$(cat "$SHARE/plymouth.before")" || true
fi
rm -rf "$THEME_DIR"
update-initramfs -u -k all

echo "== About-panel pixmaps (undo diversions)"
undivert_logo() {
  local stock="$1" backup="${1}${DIVERT_SUFFIX}"
  if dpkg-divert --list "$stock" | grep -qF "$DIVERT_SUFFIX"; then
    [ -e "$backup" ] && mv -f "$backup" "$stock"       # restore stock from our backup
    dpkg-divert --remove --no-rename "$stock" >/dev/null
  fi
}
undivert_logo /usr/share/pixmaps/ubuntu-logo-text.svg
undivert_logo /usr/share/pixmaps/ubuntu-logo-text-dark.svg

echo "== GDM greeter logo"
if [ -f "$GREETER" ]; then
  tmp="$(mktemp "$GREETER.XXXXXX")"
  if cmp -s "$GREETER" "$SHARE/greeter.after"; then
    cp "$SHARE/greeter.before" "$tmp"
  else
    # Edited since, or installed by a version that kept no copy: change only our
    # own lines, each back to the logo line it replaced. Without a copy the logo
    # goes back to Ubuntu's.
    before="$SHARE/greeter.before"
    [ -f "$before" ] || before=/dev/null
    awk '
      FILENAME == ARGV[1] { if ($0 ~ /^#? ?logo=/) saved[++count] = $0; next }
      index($0, "logo=\047/usr/local/share/norvitech/") == 1 {
        print (++ours in saved) ? saved[ours] : "#logo=\047/usr/share/images/vendor-logos/logo-text-version-64.png\047"
        next
      }
      $0 != "# norvi-os branding"' "$before" "$GREETER" > "$tmp"
  fi
  chmod 644 "$tmp"
  mv -f "$tmp" "$GREETER"   # same directory: never a half-written login screen file
  /usr/share/gdm/generate-config || true
fi

rm -rf "$SHARE"
echo "DONE. The previous branding is back (visible from next boot)."
