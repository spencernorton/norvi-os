#!/usr/bin/env bash
# Runs as root only inside run.py's disposable guest.
set -euo pipefail
export DEBIAN_FRONTEND=noninteractive
export https_proxy=http://192.0.2.100:18888 http_proxy=http://192.0.2.100:18888
cd /tmp/accept
mkdir -p evidence
exec > >(tee evidence/acceptance.log) 2>&1
fail() { echo "FAIL: $*" >&2; exit 1; }
test "$(cat /sys/class/dmi/id/product_name)" = 'Norvi Acceptance' || fail 'acceptance requires the disposable QEMU guest'
test -d /run/systemd/system || fail 'systemd is not running'
dpkg-query -W > evidence/packages-before.tsv
for package in build-essential debhelper libmutter-18-dev libgtk-4-dev qt6-base-dev; do
    if dpkg-query -W -f='${db:Status-Status}' "$package" 2>/dev/null | grep -qx installed; then
        fail "developer package $package was preinstalled in the clean guest"
    fi
done
apt-get update -qq
prerequisites=(ca-certificates curl gnupg ubuntu-session gnome-shell
    gnome-control-center gdm3 plymouth-theme-spinner dconf-cli dbus-x11
    libgl1-mesa-dri libegl-mesa0 gvfs at-spi2-core unzip python3 python3-gi
    gir1.2-gtk-4.0 piuparts debootstrap apt-utils epiphany-browser xdg-user-dirs)
# APT does not classify every TLS connection-close error as retryable. Fetch
# prerequisites into its verified cache first, reopening failed connections.
# No product or maintainer script is executed by these download-only retries.
downloaded=false
for attempt in 1 2 3; do
    if apt-get install -y --download-only --no-install-recommends "${prerequisites[@]}"; then
        downloaded=true
        break
    fi
    echo "Prerequisite download attempt $attempt failed"
done
$downloaded || fail 'Ubuntu prerequisite downloads did not complete'
apt-get install -y --no-download --no-install-recommends "${prerequisites[@]}"
if [ -d archive ]; then
    # The same setup.sh and authenticated APT path, served from these exact
    # unpublished bytes. Only this guest trusts their disposable signing key.
    # shellcheck source=tests/vm/archive.sh
    source source/tests/vm/archive.sh archive
fi
curl -fLsS https://apt.norvitech.com/setup.sh -o evidence/setup.sh
sh < evidence/setup.sh
test "$(dpkg-query -S /etc/apt/sources.list.d/norvi.sources)" = 'norvi-archive-keyring: /etc/apt/sources.list.d/norvi.sources'
test "$(dpkg-query -S /usr/share/keyrings/norvi-archive-keyring.gpg)" = 'norvi-archive-keyring: /usr/share/keyrings/norvi-archive-keyring.gpg'
# Qualification also exercises packages waiting in the signed candidate
# channel. This separate source never changes the keyring-owned stable source.
sed 's/^Suites: resolute$/Suites: resolute-candidate/' /etc/apt/sources.list.d/norvi.sources > /etc/apt/sources.list.d/norvi-candidate.sources
apt-get update
if curl -fLsS --max-time 10 https://example.invalid > /dev/null 2>&1; then
    fail 'unknown HTTPS origin was permitted'
fi
if timeout 3 bash -c 'exec 3<>/dev/tcp/192.0.2.2/22'; then
    fail 'guest reached an unforwarded host service'
fi
if [ -s companion.deb ]; then
    # Upgrade the last desktop release with its published package relationships.
    curl -fLsS https://github.com/spencernorton/norvi-os/releases/download/v1.4.1/norvi-os_1.4.1_all.deb -o old-desktop.deb
    echo 'a787897b5c98b70c1340a8487c6a8d2d8fd19788cbbf556713002bdac2b16b39  old-desktop.deb' | sha256sum -c -
    # The documented complete desktop includes components in the candidate suite.
    # Exercise that same package set as the fresh and signed-archive paths.
    apt-get install -y -t resolute-candidate ./old-desktop.deb
    test "$(dpkg-query -W -f='${Version}' norvi-os)" = 1.4.1
    test "$(dpkg-query -W -f='${db:Status-Status}' norvi-window-glass 2>/dev/null || true)" != installed
    bash source/tests/vm/upgrade-glass.sh
else
    apt-get install -y -t resolute-candidate norvi-os
fi
dpkg-query -W > evidence/packages-installed.tsv
apt-cache policy norvi-os > evidence/package-policy.txt
if [ ! -f candidate.deb ] && [ -d archive ]; then
    apt-get download "norvi-os=$(dpkg-query -W -f='${Version}' norvi-os)"
    mv norvi-os_*_all.deb candidate.deb
fi
test -s candidate.deb || fail 'the producer candidate artifact is required'
sha256sum candidate.deb > evidence/candidate.sha256
bash source/tests/vm/install-candidate.sh ./candidate.deb
test "$(dpkg-query -W -f='${Version}' norvi-os)" = "$(dpkg-deb -f candidate.deb Version)"
dpkg --audit > evidence/dpkg-audit.txt
test ! -s evidence/dpkg-audit.txt
recommends=$(dpkg-query -W -f='${Recommends}' norvi-os | tr ',' '\n' | awk '{print $1}')
# Debian validates these package-name fields; splitting the list is intentional.
# shellcheck disable=SC2086
dpkg --verify norvi-os $recommends > evidence/dpkg-verify.txt
if grep -Fxq 'gnome-shell-extension-norvi-notifications' <<< "$recommends"; then
    test "$(dpkg-query -W -f='${db:Status-Status}' gnome-shell-extension-norvi-notifications)" = installed
    test -f /usr/share/gnome-shell/extensions/norvi-notifications@norvi.local/clockPanel.js
    gsettings list-keys org.gnome.shell.extensions.norvi-notifications | grep -Fxq banner-position
fi
if grep -Fxq 'gnome-shell-extension-norvi-quick-access' <<< "$recommends"; then
    test "$(dpkg-query -W -f='${db:Status-Status}' gnome-shell-extension-norvi-quick-access)" = installed
    test -f /usr/share/gnome-shell/extensions/norvi-quick-access@norvi.local/icons/norvi-quick-access-symbolic.svg
    gsettings list-keys org.gnome.shell.extensions.norvi-quick-access | grep -Fxq output-devices
fi
test ! -s evidence/dpkg-verify.txt
if grep -Fxq 'lock-screen-suite-login' <<< "$recommends"; then
    # The guest has one account, so there is nothing to choose.
    test "$(lock-screen-suite-login-account)" = demo
fi
systemctl start gdm3
systemctl is-active --quiet gdm3
for _ in $(seq 30); do
    pgrep -f 'gnome-shell --mode=gdm' > /dev/null && break
    sleep 1
done
pgrep -f 'gnome-shell --mode=gdm' > evidence/greeter-pids.txt || fail 'GDM did not launch its GNOME greeter'
systemctl status gdm3 --no-pager > evidence/gdm-status.txt
if grep -Fxq 'lock-screen-suite-login' <<< "$recommends"; then
    grep -aFq lock-screen-suite-login@spencercnorton.github.io /var/lib/gdm3/greeter-dconf-defaults
    sleep 5
    journalctl -b --no-pager > evidence/greeter-journal.txt
    if grep -F '[lock-screen-suite-login]' evidence/greeter-journal.txt; then
        fail 'the login screen reported an error'
    fi
fi
curl -fLsS 'https://github.com/aunetx/blur-my-shell/releases/download/v76/blur-my-shell%40aunetx.shell-extension.zip' -o blur-my-shell.zip
printf '%s\n' 'fff4deaf74d384171241e2242c4034b4c2acbc9c516264d29ddbd34f7737da0e  blur-my-shell.zip' | sha256sum -c -
chown demo:demo evidence
multiarch=$(python3 -c 'import sysconfig; print(sysconfig.get_config_var("MULTIARCH"))')
GI_TYPELIB_PATH="/usr/lib/$multiarch/mutter-18"
export GI_TYPELIB_PATH
if dpkg-query -W -f='${db:Status-Status}' norvi-window-glass 2>/dev/null | grep -qx installed; then
    for profile in fresh upgrade optin; do
        runuser -u demo -- env NORVI_GLASS_TEST_PROFILE="$profile" bash source/tests/vm/session.sh
        cp evidence/shell.log "evidence/shell-glass-$profile.log"
    done
    grep -q 'NORVI-LOADER checked stock' evidence/shell-glass-fresh.log
    # Otherwise a harness that lags behind the package would pass without ever loading its libraries.
    if sha256sum --check --quiet "source/desktop/window-glass/native/ubuntu-$(dpkg-query -W -f='${Version}' gnome-shell).sha256"; then
        grep -q 'NORVI-LOADER checked native' evidence/shell-glass-optin.log
    fi
else
    runuser -u demo -- bash source/tests/vm/session.sh
fi

# Save the real distribution state before branding. Nothing in this comparison
# assumes what Ubuntu's conffiles, alternatives or diversion list look like.
mkdir -p evidence/before evidence/after
snapshot() {
    local dest=$1
    cp /etc/gdm3/greeter.dconf-defaults "$dest/greeter"
    sha256sum /usr/share/pixmaps/ubuntu-logo-text{,-dark}.svg > "$dest/logos.sha256"
    dpkg-divert --list | LC_ALL=C sort > "$dest/diversions"
    update-alternatives --query default.plymouth > "$dest/plymouth"
}
snapshot evidence/before
for pass in 1 2; do
    echo "Branding install cycle $pass"
    bash source/install.sh
    grep -q "logo='/usr/local/share/norvitech/norvitech-gdm-logo.svg'" /etc/gdm3/greeter.dconf-defaults
    test "$(readlink -f /usr/share/plymouth/themes/default.plymouth)" = /usr/share/plymouth/themes/norvitech/norvitech.plymouth
    cmp source/assets/norvitech-logo-dark.svg /usr/share/pixmaps/ubuntu-logo-text.svg
    cmp source/assets/norvitech-logo-light.svg /usr/share/pixmaps/ubuntu-logo-text-dark.svg
    strings /var/lib/gdm3/greeter-dconf-defaults | grep -q norvitech-gdm-logo
    newest=$(find /boot -name 'initrd.img-*' | sort -V | tail -1)
    if command -v lsinitramfs >/dev/null; then
        lsinitramfs "$newest" | grep -F norvitech/watermark.png > /dev/null
    else
        lsinitrd "$newest" | grep -F norvitech/watermark.png > /dev/null
    fi
done
bash source/uninstall.sh
bash source/uninstall.sh
snapshot evidence/after
diff -ru evidence/before evidence/after
echo 'PASS: branding installs twice and restores the original system state twice'

# A login logo and a boot splash that somebody chose come back as well.
sed -i -E "s|^#? ?logo=.*|logo='/opt/example/logo \& name.svg'|" /etc/gdm3/greeter.dconf-defaults
update-alternatives --set default.plymouth "$(readlink -f /usr/share/plymouth/themes/default.plymouth)"
rm -rf evidence/before evidence/after
mkdir -p evidence/before evidence/after
snapshot evidence/before
grep -q '^Status: manual' evidence/before/plymouth
bash source/install.sh
test "$(readlink -f /usr/share/plymouth/themes/default.plymouth)" = /usr/share/plymouth/themes/norvitech/norvitech.plymouth
# Somebody edits the login screen's file while the branding is installed.
echo '# edited since' >> /etc/gdm3/greeter.dconf-defaults
bash source/uninstall.sh
grep -qx '# edited since' /etc/gdm3/greeter.dconf-defaults
sed -i '/^# edited since$/d' /etc/gdm3/greeter.dconf-defaults
snapshot evidence/after
diff -ru evidence/before evidence/after
echo 'PASS: branding restores a chosen login logo and boot splash'

# A metapackage must remain independently removable; its recommended components
# stay installed while the metapackage passes each package-manager transition.
bash source/tests/vm/install-candidate.sh ./candidate.deb
apt-get remove -y norvi-os
test "$(dpkg-query -W -f='${db:Status-Status}' gnome-shell-extension-xdock)" = installed
apt-get purge -y norvi-os
bash source/tests/vm/install-candidate.sh ./candidate.deb
dpkg --audit > evidence/dpkg-audit-final.txt
test ! -s evidence/dpkg-audit-final.txt
dpkg-query -W > evidence/packages-final.tsv
echo 'PASS: candidate install, upgrade, remove, purge and reinstall'
bash source/tests/vm/piuparts.sh
