# NorviOS deployment and operations

NorviOS is a reversible branding and glass-style layer for Ubuntu, rather
than a separate distribution. The screenshots show a wider desktop suite;
the `norvi-os` package installs most of the extensions pictured (the README's
table says which are published), and this repository's installers add the
branding and per-user GTK styling. The desktop package supplies the window-glass engine.

## Supported environment

The supported baseline is Ubuntu 26.04 LTS, GNOME 50 and a Wayland desktop.
Have a working backup, a normal user account, sudo access and enough free
space in `/boot` for initramfs regeneration. Test organizational desktop
policies in a virtual machine before rolling them out to workstations.

```bash
cat /etc/os-release
gnome-shell --version
df -h /boot
```

## Install and configure

The desktop components and apps install from the NorviTech APT repository,
through APT:

```bash
curl -fsSL https://apt.norvitech.com/setup.sh | sudo sh   # checks the key fingerprint, installs norvi-archive-keyring
sudo apt install norvi-os                                  # the metapackage: components and apps as Recommends

```

The stable archive includes the metapackage and most of its components.
For XDock, Wallpaper Suite and Timecrate, follow the [full desktop
install instructions](../README.md#install) to use the signed candidate channel.

`norvi-os` pins no versions: each component updates on its own through apt
and unattended-upgrades, and any one of them can be removed without removing
the metapackage. Desktop releases from 1.5.0 include the v76 extension in `norvi-window-glass`. Sign out and back in, then enable the extension as described in the README. A recognized per-user v76 installation follows packaged updates. Custom extensions and disabled settings retain their existing behavior.

The branding and the window glass install from this repository:

```bash
git clone https://github.com/spencernorton/norvi-os.git
cd norvi-os
# For reproducibility, check out a reviewed version tag before installation.
sudo ./install.sh
./desktop/install-desktop.sh
```

The first command installs Plymouth, the greeter logo and About-panel logos.
It updates boot files and needs sudo. The desktop command changes only your
user's GTK styles and blur settings; run it without sudo.

Enable Blur my Shell first. Without it the desktop installer refuses to make
windows translucent. `--stylesheet-only` is an explicit alternative when you
manage blur separately.

![NorviOS with a demo account and synthetic notes](screenshots/desktop.png)

## Verify each surface

1. Read the installers' final checks and keep the output privately.
2. Reopen Settings → About and inspect both light and dark appearance.
3. Open Files and a text editor; confirm labels are legible over your wallpaper.
4. On the next planned reboot, check the splash and login logo.
5. Verify launcher, workspace and weather extensions separately if you installed
   them. Those components have their own compatibility and configuration.

![The launcher and search workflow](screenshots/launcher.png)

## Configuration and ownership

| Surface | Configuration owner |
|---|---|
| Boot splash | Plymouth alternative and generated initramfs |
| Greeter logo | Debian's greeter customization conffile |
| About logos | Local package diversions, preserving original files |
| GTK glass | Per-user GTK3 and GTK4 stylesheets |
| Background blur | The user's Blur my Shell settings |
| Reversal record | `~/.local/state/norvi-os/` |

Keep the reversal record and the saved pre-install stylesheets. They tell the
uninstaller what was yours before installation. Do not delete them as cache.
The installers themselves do not access the network.

## Hardware accent lighting

In a NorviOS build with the native Appearance panel, open **Settings →
Appearance → Hardware Lighting**. Expand **Device settings** and choose
**Find devices**. Select the devices you want, set **Brightness**, and turn on
**Match accent color**. The selection belongs to this account on this machine.
Identical devices with the same controller name can share a switch.

The service applies the desktop's color at sign-in, when the accent changes,
and after wake. Turning off **Match accent color** stops future updates. OpenRGB
runs only for a scan or an update. **Find devices** combines compatible OpenRGB
controllers with RGB keyboards and mice exposed by ckb-next. OpenRGB uses
Static mode where available and Direct mode on devices that offer it. A
cooler wired to a motherboard uses that board's lighting controller.
Discovery respects the drivers and permissions on the machine. Use one
lighting controller per physical device.

### Standalone setup

The user service also works independently of the NorviOS Settings panel on
Linux sessions that publish an accent through the XDG Settings portal.

Use `python3-gi` and the drivers for your devices with the account's existing
device permissions. OpenRGB is optional when ckb-next controls all your devices.
Prepare an OpenRGB configuration in the directory below with the detectors
and zone sizes for your lighting. Run
`openrgb --noautoconnect --config "$rgb_config/openrgb" --list-devices` to see
controller names. Use `--list-detailed` when available to see zones and check
for Static or Direct mode. A cooler wired to the motherboard uses the matching
controller. Select complete device names. A name can match several identical
DIMMs. Each selected controller's configured LEDs follow the accent.

```sh
rgb_config="${XDG_CONFIG_HOME:-$HOME/.config}/norvi-accent-rgb"
install -d -m 700 "$rgb_config/openrgb"
# Put the lighting configuration in "$rgb_config/openrgb".
# Replace the example device name with the name reported by OpenRGB.
cat > "$rgb_config/targets.json" <<'EOF'
{"devices": ["Example RGB memory"], "enabled": true, "brightness": 100}
EOF
install -Dm644 desktop/accent-rgb/sync.py "$HOME/.local/libexec/norvi-accent-rgb"
install -Dm644 desktop/accent-rgb/norvi-accent-rgb.service \
  "${XDG_CONFIG_HOME:-$HOME/.config}/systemd/user/norvi-accent-rgb.service"
systemctl --user daemon-reload
systemctl --user enable --now norvi-accent-rgb.service
```

Add an `openrgb` field to `targets.json` to select a specific executable.
For ckb-next, use the exact model reported by the driver as the device name.
The service uses the running ckb-next daemon for those models.
Use `journalctl --user -u norvi-accent-rgb.service` to see which controllers
received updates. The controllers retain their current lighting after syncing
stops. To remove the service while keeping your lighting configuration,
run these commands.

```sh
systemctl --user disable --now norvi-accent-rgb.service
rm -- "$HOME/.local/libexec/norvi-accent-rgb" \
  "${XDG_CONFIG_HOME:-$HOME/.config}/systemd/user/norvi-accent-rgb.service"
systemctl --user daemon-reload
```

## Rollback and upgrades

```bash
sudo ./uninstall.sh
./desktop/install-desktop.sh --uninstall
```

These restore the original branding and the user's recorded desktop settings.
`sudo apt remove norvi-os` removes the metapackage; `sudo apt autoremove` then
removes the components it pulled in.
Check About, GTK styles and the next boot again after rollback. Before a major
Ubuntu or GNOME upgrade, verify compatibility in a fresh VM. Do not assume an
extension for one Shell major version works on another.

## Troubleshooting

| Symptom | Check and next action |
|---|---|
| Installer refuses the desktop | Check Ubuntu/GNOME versions, that Blur my Shell is installed and enabled (`gnome-extensions info blur-my-shell@aunetx` shows `State: ACTIVE`), and that you ran it from inside the desktop session. |
| Background is translucent but sharp | Confirm blur is enabled; inspect extension compatibility. |
| Boot branding looks unchanged | Check installer output and reboot into the regenerated kernel image. |
| User stylesheet already existed | Preserve the pre-install copy; use the uninstall path to restore it. |
| Empty folder looks opaque | Some GTK status pages remain opaque; this is a known styling boundary. |

Use a demo account for public reports. Remove usernames, wallpaper metadata,
window titles and real notes from screenshots. See [how it works](how-it-works.md)
for the exact override points and contrast checks.

## Window glass upgrades

On an existing amd64 desktop, use `sudo apt update` followed by `sudo apt upgrade` once the new release appears in its configured channel. This allows APT to add the new glass recommendation while upgrading the desktop.

The extension reuses cached application backdrops on a matching Ubuntu 26.04 Wayland compositor. Custom effects and fractional blur radii use their original v76 pipelines. The native component checks the installed Ubuntu packages and library hashes at login. A newer Ubuntu update starts the standard compositor until a corresponding glass build is available.

To return to the standard compositor while keeping window glass, create `~/.config/norvi-window-glass/disable-native` and sign in again. Remove the file and start a new session to select the compatible native component again. To remove the packaged extension, use `sudo apt remove norvi-window-glass`. An existing supported per-user v76 installation resumes its upstream entry points. To restore those entry points immediately before removal, run `/usr/libexec/norvi-window-glass/prepare-extension --restore` in the desktop user account.
