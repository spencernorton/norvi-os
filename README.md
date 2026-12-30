<h1 align="center">NorviOS</h1>

<p align="center">
  <strong>The NorviTech look for Ubuntu 26.04, from the boot splash to the window glass.</strong><br>
  A reversible layer over stock Ubuntu and GNOME 50, applied only through the override points Ubuntu provides, so updates keep working and one command puts the original back.
</p>

<p align="center">
  <a href="https://norvitech.com"><img alt="NorviTech Suite" src="https://img.shields.io/badge/NorviTech-Suite-FD8024.svg"></a>
  <a href="https://github.com/spencernorton/norvi-os/actions/workflows/ci.yml"><img alt="CI" src="https://github.com/spencernorton/norvi-os/actions/workflows/ci.yml/badge.svg"></a>
  <a href="https://github.com/spencernorton/norvi-os/releases/latest"><img alt="Latest release" src="https://img.shields.io/github/v/release/spencernorton/norvi-os?label=release"></a>
  <a href="https://norvitech.com/#install"><img alt="APT repository" src="https://img.shields.io/badge/apt-Ubuntu%2026.04-e95420.svg?logo=ubuntu&logoColor=white"></a>
  <a href="LICENSE"><img alt="Licence" src="https://img.shields.io/badge/licence-GPL--3.0--or--later-blue.svg"></a>
  <a href="https://buy.stripe.com/8x26oH2U44f65TRe574wM04"><img alt="Donate" src="https://img.shields.io/badge/donate-Stripe-635bff.svg?logo=stripe&logoColor=white"></a>
</p>

<p align="center">
  <picture><source media="(prefers-reduced-motion: reduce)" srcset="docs/screenshots/desktop.png"><img src="docs/demos/launcher.gif" alt="Open the NorviOS app launcher, browse its application grid and search for a note app on the demonstration desktop." width="900"></picture>
</p>

Every screenshot here was captured on a fresh Ubuntu 26.04 virtual machine with a demo account, a generated wallpaper and invented notes; nothing personal.

NorviOS is the desktop the NorviTech apps are built on: stock Ubuntu 26.04 LTS
with GNOME 50 on Wayland, rebranded from the first boot frame and restyled so
GTK windows read as frosted glass. It is not a separate distribution. This
repository is a layer you install on an existing Ubuntu desktop, and remove
again, with one command for each half.

[Recordings and still images](docs/demos/README.md).

## What it does

**Brands the boot.** A Plymouth theme — the NorviTech mark on black, above
Ubuntu's own spinner — is registered with `update-alternatives` at a higher
priority than Ubuntu's, and built into the initramfs of every installed
kernel. No Ubuntu file is edited.

**Brands the login screen and Settings → About.** The login screen logo goes
through Debian's greeter-customisation conffile, and the edit is validated
with `dconf compile` before it can reach the live greeter. The About logo, in
a light and a dark variant, replaces Ubuntu's two logo files through local
`dpkg` diversions, with Ubuntu's copies kept beside them.

<p align="center">
  <img alt="The NorviOS boot splash: the orange NorviTech mark centred on black, with Ubuntu's spinner near the bottom." src="docs/screenshots/boot.png" width="445">
  <img alt="The Ubuntu login screen with the white NorviTech mark at the bottom in place of Ubuntu's logo." src="docs/screenshots/login.png" width="445">
</p>

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/screenshots/about-dark.png">
    <img alt="GNOME Settings open at About, showing the NorviTech logo where Ubuntu's would be, in the NorviOS desktop." src="docs/screenshots/about-light.png" width="700">
  </picture>
</p>

**Turns GTK windows to glass.** A per-user GTK3 and GTK4 stylesheet stops
each window painting its background at full opacity, and
[Blur my Shell](https://extensions.gnome.org/extension/3193/blur-my-shell/)
blurs the desktop behind it. Header bars and page backgrounds go glass, a
window's sidebar turns solid while the window has focus, and text, lists and
canvases stay opaque. The installer refuses any transparency that would take
primary text below WCAG AA contrast.

**Undoes exactly what it did.** `uninstall.sh` restores Ubuntu's boot splash,
login screen and logo files. The desktop installer records what it changes
before changing it — a stylesheet you already had, your Blur my Shell
settings, the blacklist entries it adds — and `--uninstall` puts back exactly
that, and nothing that was yours.

### The desktop around it

The screenshots show the whole NorviOS desktop, not just what this repository
installs. The rest is a set of GNOME Shell extensions, most of them
NorviTech's own and several of them forks. The ones marked *published* have
their own repositories and releases. The others are **not published yet**:
each needs its own licence and code review first. Until then this is what
they are, so nothing on this page is a mystery.

| On screen | Extension | Origin |
|---|---|---|
| The dock, centred at the bottom, blurred, and the app launcher that opens from it, with drawers you create from a right-click | [XDock](https://github.com/spencernorton/xdock) | NorviTech fork of [Dash to Dock](https://github.com/micheleg/dash-to-dock), *published* |
| The blur behind menus and windows, with rounded corners | [Blur my Shell](https://github.com/aunetx/blur-my-shell) and [gnome-rounded-blur](https://github.com/spencernorton/gnome-rounded-blur) | The removable `norvi-window-glass` package integrates Blur my Shell v76 with the [rounded blur renderer](https://github.com/kancko/gnome-rounded-blur) |
| Named workspaces on the left of the top bar | [Workspace Bar](https://github.com/spencernorton/workspace-bar) | NorviTech, *published* |
| The top bar that turns transparent over the desktop, at an opacity measured from the wallpaper | [Transparent Top Bar (Auto)](https://github.com/spencernorton/transparent-top-bar) | NorviTech fork of [Transparent Top Bar](https://github.com/lamarios/gnome-shell-extension-transparent-top-bar), *published* |
| Calendar, playback and notification history along the right edge | Norvi Clock Panel | Included in the NorviOS desktop packages |
| The clock on the right of the top bar | Move Clock | [Third-party](https://extensions.gnome.org/extension/2/move-clock/), unchanged |
| Sound, Bluetooth, Night Light and Do Not Disturb in a sheet opened from beside the clock | Norvi Quick Access | Included in the NorviOS desktop packages; replaces [Power Only Quick Settings](https://github.com/spencernorton/power-only-quicksettings) |
| The large clock and weather on the lock screen, and the login screen that looks like it | [Lock Screen Suite](https://github.com/spencernorton/lock-screen-suite) | NorviTech, *published* |
| Per-monitor wallpapers and rotation | [Wallpaper Suite](https://github.com/spencernorton/wallpaper-suite) | NorviTech, *published* |
| Sticky notes that come back where you left them | [XNote](https://github.com/spencernorton/xnote) and [XNote Placement](https://github.com/spencernorton/xnote-placement) | NorviTech, *published* |

<p align="center">
  <picture><source media="(prefers-reduced-motion: reduce)" srcset="docs/demos/drawers-still.png"><img src="docs/demos/drawers.gif" alt="Making a drawer in the launcher: right-clicking All Apps offers New Drawer, the name Writing is typed into the sidebar, Text Editor and XNote are dragged onto the new Writing drawer, and opening it shows just those two apps." width="600"></picture>
</p>

<p align="center">
  <picture><source media="(prefers-reduced-motion: reduce)" srcset="docs/demos/workspaces-still.png"><img src="docs/demos/workspaces.gif" alt="Clicking through the named workspaces in the top bar: Home with the Files window and notes, Code with a text editor, Media with an empty music folder, then back to Home. Occupied workspaces are bright, empty ones dim." width="900"></picture>
</p>

<p align="center">
  <img alt="The system menu open from the power button: volume, network, power mode, dark style and do not disturb, on the same blurred rounded material." src="docs/screenshots/quick-settings.png" width="445">
</p>

<p align="center">
  <img alt="The NorviOS lock screen: a large clock with seconds, the date, and the current weather over a softened wallpaper." src="docs/screenshots/lock-screen.png" width="700">
</p>

**Sits under the NorviTech desktop apps**, each of which is its own
repository:

| App | What it is |
|---|---|
| [Helios](https://github.com/spencernorton/helios) | A desktop workspace for coding agents |
| [XNote](https://github.com/spencernorton/xnote) | Sticky notes that stay on your desktop |
| [XNote Placement](https://github.com/spencernorton/xnote-placement) | A GNOME Shell extension that puts each XNote note back where you left it |
| [SnipSnap](https://github.com/spencernorton/snipsnap) | Screenshot any region of any monitor on GNOME Wayland |


The [native Settings sources](desktop/sources/README.md#ai-access) also include a read-only AI Access panel for local sessions and installed tools. A separate [Settings candidate](docs/RELEASING.md#native-settings-candidate) is available for testing. The desktop installers leave your existing Settings package in place.

## Install

### Ubuntu 26.04 — the desktop, in three steps

1. Add the NorviTech APT repository. The script checks the archive's signing
   key against its published fingerprint and installs `norvi-archive-keyring`,
   which keeps the repository source and key current from then on:

   ```bash
   curl -fsSL https://apt.norvitech.com/setup.sh | sudo sh
   ```

2. Install Ubuntu's waiting updates, then the metapackage from the stable
   archive. APT can leave out a recommended component without saying so when
   that component needs one of those updates.

   ```bash
   sudo apt update
   sudo apt upgrade
   sudo apt install norvi-os
   ```

   Stable has the dock, the workspace bar, the top bar, the lock screen, the
   wallpapers and the apps. Window glass, Quick Access, the clock panel and the
   login screen are still being tested in the signed candidate channel. For the
   full desktop, add that channel alongside stable first:

   ```bash
   sudo sed 's/^Suites: resolute$/Suites: resolute-candidate/' \
     /etc/apt/sources.list.d/norvi.sources | sudo tee /etc/apt/sources.list.d/norvi-candidate.sources > /dev/null
   sudo apt update
   sudo apt install -t resolute-candidate norvi-os
   ```

   `norvi-os` is a metapackage. It recommends the desktop components and apps —
   XDock, gnome-rounded-blur, Workspace Bar, Transparent Top Bar (Auto), Norvi
   Quick Access, Lock Screen Suite with its login screen, Wallpaper Suite,
   XNote with XNote Placement, SnipSnap, Timecrate and the window-glass engine —
   and suggests Helios. Each component updates independently and can be removed
   individually.

3. When your channel offers desktop release 1.5.0, update an existing amd64
   desktop with `sudo apt update` and `sudo apt upgrade`. With recommendations
   enabled, the upgrade brings in `norvi-window-glass` and rounded blur 2.0.
   For a manual installation, select both packages in that channel with
   `sudo apt install norvi-window-glass gnome-rounded-blur`.
   The package includes Blur my Shell v76 under its original extension ID. It
   preserves existing settings. A customized per-user extension keeps precedence.

Sign out and back in once, so that GNOME finds the new extensions. They stay
off until you turn them on, and an existing profile keeps its own choice. The
following commands turn on the desktop that stable provides. XDock takes the
place of Ubuntu's dock.

```bash
gnome-extensions disable "$(gnome-extensions list | grep ubuntu-dock)"
gnome-extensions enable xdock@spencercnorton.github.io
gnome-extensions enable workspace-bar@spencercnorton.github.io
gnome-extensions enable transparent-top-bar@spencercnorton.github.io
gnome-extensions enable lock-screen-suite@spencercnorton.github.io
gnome-extensions enable wallpaper-suite@spencercnorton.github.io
gnome-extensions enable xnote-placement@spencercnorton.github.io
```

The login screen needs no command. With one account on the computer, it shows
that account's lock screen from the next start. With several, choose one:

```bash
sudo lock-screen-suite-login-account alice
```

The clock, the weather and the wallpaper of that account are then visible to
everybody before signing in. `sudo apt remove lock-screen-suite-login` brings
Ubuntu's login screen back.

Enable **Norvi Notifications** to open the panel from the top-bar clock or by resting the pointer in the upper-right corner. Supported music and video players appear between the calendar and notification history. Posters and covers keep their original proportions. Playback controls sit below the title. When several players are active, select the app name beside the controls to switch players. To install or enable the panel separately, use the following commands.

```bash
sudo apt install gnome-shell-extension-norvi-notifications
gnome-extensions enable norvi-notifications@norvi.local
```

Enable **Norvi Quick Access** for a single button to the left of the clock in
place of the status icons. It opens GNOME's Quick Settings in the clock
panel's column: output and microphone volume with their devices, then
Bluetooth, Night Light and Do Not Disturb. A dot on the button shows when a
microphone, camera or screen share is in use. It replaces Power Only Quick
Settings, so turn that off.

With animations enabled, a lighter purple fill inside each volume track
shows playback or microphone activity while the sheet is open. The fill
rises quickly and eases back as the sound fades. The handle
still shows the volume setting. The amber microphone label stays visible
while an app is using the microphone, including during silence.

```bash
sudo apt install gnome-shell-extension-norvi-quick-access
gnome-extensions disable power-only-quicksettings@spencercnorton.github.io
gnome-extensions enable norvi-quick-access@norvi.local
```

To offer only some sound devices, list text from their names as the sound
menu shows them. Connected Bluetooth headphones are still offered, and the
device in use is always listed. With a compatible Quick Access editor in
Settings, drag available toggles into the preview and move any tile to
rearrange the sheet. The three built-in toggles always stay in the sheet.
The command line also accepts the original titles of optional toggles.

```bash
gsettings set org.gnome.shell.extensions.norvi-quick-access output-devices "['Analog Output – USB Audio']"
gsettings set org.gnome.shell.extensions.norvi-quick-access input-devices "['Input 1 Mic – USB Audio']"
gsettings set org.gnome.shell.extensions.norvi-quick-access extra-toggles "['Game Mode']"
```

To rename a device, map its name in the sound menu, or part of it, to the name
to show. To keep a device out of the menu, list its full name.

```bash
gsettings set org.gnome.shell.extensions.norvi-quick-access device-names "{'Analog Output – USB Audio': 'Speakers'}"
gsettings set org.gnome.shell.extensions.norvi-quick-access hidden-devices "['Digital Output (S/PDIF) – USB Audio']"
```

To keep another top-bar item in the group at the right
end, put its status area name, usually its extension UUID, ahead of
`quickSettings` in `trailing-items`.
Its menu then opens in the clock panel's column, and moving the pointer along
the group turns one sheet into the next. The size changes smoothly unless the
menu blur cannot follow it, as with window glass up to 1.5.0; the sheets then
swap at once. A pointer that only passes over a
button does not open it.

Application tray icons use the same spacing as the rest of the clock group
when AppIndicator's compact mode is off.

```bash
gsettings set org.gnome.shell.extensions.appindicator compact-mode-enabled false
```

To enable window glass from a terminal, run the following command.

```bash
gnome-extensions enable blur-my-shell@aunetx
```

To draw it with less work, turn on [Fast Blur](docs/OPERATIONS.md#fast-blur) in Settings.

### Apply the boot, login and per-user GTK styling

The packaged engine renders window backdrops. To apply the NorviOS GTK glass
style and boot and login artwork, run the installers from this repository.

```bash
git clone https://github.com/spencernorton/norvi-os.git
cd norvi-os
sudo ./install.sh              # boot splash, login screen and About logo, from the next boot
./desktop/install-desktop.sh   # window glass for your user; no sudo
```

`install.sh` takes about a minute, most of it rebuilding the initramfs.
Nothing restarts; the boot splash and the login screen change from the next
boot, and Settings shows the new logo the next time it opens.

The glass needs the window glass extension enabled in the desktop session.
Without it the desktop installer stops and says so, rather than leaving
translucent windows over a sharp wallpaper. Run it from a terminal inside your
desktop session: it asks GNOME Shell whether Blur my Shell is running.
`./desktop/install-desktop.sh --stylesheet-only` installs the stylesheet on
its own if that is what you want.

To remove everything:

```bash
sudo ./uninstall.sh
./desktop/install-desktop.sh --uninstall
sudo apt remove norvi-os       # then sudo apt autoremove takes the components it pulled in
```

NorviOS has only been tested on Ubuntu 26.04 LTS with GNOME 50 on Wayland. The
packages are for 64-bit PCs (amd64); there are none for ARM.

## Documentation

- [Deployment and operations guide](docs/OPERATIONS.md) — setup, configuration, verification, upgrades, recovery and troubleshooting.
- [Releasing](docs/RELEASING.md) — public builds, release checks and private deployment boundaries.

- [How it works](docs/how-it-works.md) — the override point behind each
  surface, why each one survives an Ubuntu update, and the measurements behind
  the glass
- [NOTICE](NOTICE) — what the GPL covers, and the separate terms for the
  NorviTech artwork
- [CHANGELOG.md](CHANGELOG.md) — one entry per release

## Where your data lives

| Path | Purpose |
|---|---|
| `/usr/share/plymouth/themes/norvitech/` | The boot splash theme, registered with `update-alternatives` |
| `/etc/gdm3/greeter.dconf-defaults` | One `logo=` line pointing the login screen at the NorviTech mark |
| `/usr/share/pixmaps/ubuntu-logo-text.svg` and `ubuntu-logo-text-dark.svg` | Replaced through local `dpkg` diversions; Ubuntu's files are kept beside them as `*.stock-norvi` |
| `/usr/local/share/norvitech/` | The logo files and an install timestamp |
| `/boot/initrd.img-*` | Rebuilt so that the splash is inside the initramfs |
| `~/.config/gtk-3.0/gtk.css` and `~/.config/gtk-4.0/gtk.css` | The glass stylesheet; one you already had is kept as `gtk.css.pre-norvi` and restored on uninstall |
| Blur my Shell's settings | Application blur on at full window opacity, for every window except the desktop icons and two Chromium browsers |
| `~/.local/state/norvi-os/` | What the desktop installer changed, so that `--uninstall` undoes exactly that |

Nothing leaves the machine: neither installer uses the network.

## Contributing and support

- Bugs and feature requests: [open an issue](https://github.com/spencernorton/norvi-os/issues/new/choose). Questions: [Discussions](https://github.com/spencernorton/norvi-os/discussions).
- Security reports: [private vulnerability reporting](https://github.com/spencernorton/norvi-os/security/advisories/new) — see [SECURITY.md](SECURITY.md). There is no e-mail address; that is deliberate.
- Pull requests are welcome; read [CONTRIBUTING.md](CONTRIBUTING.md) first — changes are reviewed and merged on GitHub, then shipped in tagged releases.
- If NorviOS saves you time, you can [support its development](https://buy.stripe.com/8x26oH2U44f65TRe574wM04).

## Development

```bash
python3 desktop/check_contrast.py              # what CI runs: the glass keeps text above WCAG AA
python3 desktop/check_gtk_css.py               # both stylesheets parse with the real GTK 3 and GTK 4
bash desktop/test-gtk-css-check.sh
bash desktop/test-blacklist-merge.sh
bash desktop/test-uninstall-restore.sh
bash desktop/test-install-desktop.sh           # the real installer, end to end, in a scratch HOME
shellcheck -S warning install.sh uninstall.sh desktop/*.sh scripts/build.sh
sudo apt-get --no-install-recommends build-dep ./
python3 -I desktop/window-glass/source-inputs.py fetch
scripts/build.sh                               # the desktop packages in dist/
```

[CI](https://github.com/spencernorton/norvi-os/actions/workflows/ci.yml) also
installs the Debian package in a clean Ubuntu 26.04 virtual machine and
checks the desktop, both installers and rollback. The workflow uploads
the VM evidence with each run.

## Licence

Desktop package sources have their own copyright and license notices. See [NOTICE](NOTICE) and [the package sources](desktop/sources/README.md).

[GPL-3.0-or-later](LICENSE) © Spencer Norton

The NorviTech artwork — the logo files under `assets/` and `gdm/`, and
`plymouth/watermark.png` — is not under the GPL. [NOTICE](NOTICE) sets its
terms, which do not allow modifying it or using it to brand another product.

---

<p align="center">
  <a href="https://norvitech.com"><img alt="Part of the NorviTech Suite — open-source apps for the Linux desktop and the self-hosted stack" src="https://norvitech.com/assets/banner.svg" width="640"></a>
</p>

<p align="center">
  <a href="https://github.com/spencernorton/helios">Helios</a> ·
  <a href="https://github.com/spencernorton/apsis-messenger">Apsis Messenger</a> ·
  <a href="https://github.com/spencernorton/mailbox">Mailbox</a> ·
  <a href="https://github.com/spencernorton/DH-Waypoint">DH-Waypoint</a> ·
  <a href="https://github.com/spencernorton/armiger">Armiger</a> ·
  <a href="https://github.com/spencernorton/arrmes">Arrmes</a> ·
  <a href="https://github.com/spencernorton/endexis">Endexis</a> ·
  <a href="https://github.com/spencernorton/xnote">XNote</a> ·
  <a href="https://github.com/spencernorton/xnote-placement">XNote Placement</a> ·
  <a href="https://github.com/spencernorton/snipsnap">SnipSnap</a> ·
  <a href="https://github.com/spencernorton/conductor">Conductor</a> ·
  <a href="https://github.com/spencernorton/norvi-os">NorviOS</a> ·
  <a href="https://github.com/spencernorton/indigo">Indigo</a> ·
  <a href="https://github.com/spencernorton/roadtrack">Road Track</a> ·
  <a href="https://github.com/spencernorton/nighthawk-omada-shim">Nighthawk Omada Shim</a> ·
  <a href="https://github.com/spencernorton/netgear-rs700s-firmware">Netgear RS700S Firmware</a> ·
  <a href="https://norvitech.com">norvitech.com</a>
</p>
