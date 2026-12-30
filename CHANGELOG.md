# Changelog

All notable changes to NorviOS are documented here.

## Unreleased

- Show battery, Wi-Fi and brightness in Quick Access on computers that have them, and the battery and network status in the top bar. They were missing on every laptop. A new `hidden-controls` setting leaves one out. Computers without that hardware look the same as before, and so do computers without a battery whose sheet was arranged by hand without Wi-Fi while they are connected by cable.

- Turning Quick Access off no longer leaves tiles for missing hardware, such as a mobile modem, in GNOME's menu, and Settings no longer offers them.

## 1.8.0 — 2026-12-25

- Add **Fast Blur** to Settings → Appearance. It turns on the modified compositor libraries that come with window glass, from the next login. They are now off unless you turn them on, also after an update from 1.5.0. Glass looks the same without them and takes more processor time.

- Keep Fast Blur working across the coming GNOME Shell update: the libraries match Ubuntu's Mutter 50.1-0ubuntu2.6 with GNOME Shell 50.1-0ubuntu1.5 and 50.1-0ubuntu1.6. A release now fails if Ubuntu has moved on to versions they do not support.

- Leave the lock screen to Lock Screen Suite. Blur my Shell changed the same background, and which of the two won depended on the order they started in. Its own lock-screen blur is now off by default. A personal copy of Blur my Shell keeps its own default.

- Include window glass in every desktop release again.

- Notifications still leave the list after their time when the screen was locked in between. Locking stopped their timers for good. The time now starts again at the unlock, so nothing disappears before you have seen it.

- Turning off Norvi Notifications no longer undoes a change that another extension made to GNOME's notifications in the meantime.

- Uninstalling the branding brings back the login logo and boot splash you had chosen yourself. It used to restore Ubuntu's.

- Bring back Online Accounts and Sharing in the native Settings package. Version 0.20 left both out. The build now stops if it would drop any of Ubuntu's panels.

- Build Icon Manager 2.0.0 for the native Icons panel in Settings. When an application ships new artwork during a launcher edit, the custom icon stays in place for review.

- Size popup blur in the frame it moves. It trailed a resizing popup by one frame, which left a strip of clear background at its edge.

- Keep the blur textures of a popup while it resizes. They were replaced several times on the way, and the desktop later stopped for up to a quarter of a second while the graphics driver freed them.

- Blur a popup in the first frame that shows it. One that opened again got its blur a frame later.

- Tell Quick Access that popup blur follows a resize, so its sheets grow and shrink into each other.

- Fewer short freezes on NVIDIA graphics while other programs start, stop or use the GPU: for each frame it draws, the desktop no longer makes two driver calls that can wait for those programs. Fullscreen games and videos that are shown directly on the monitor work as before. This needs Fast Blur.

- Shorter pauses when the desktop locks, unlocks, opens a menu or changes a style: GNOME Shell now looks up its style rules by class and id instead of trying every rule on every widget. This needs Fast Blur.

- Lock and unlock with a shorter pause: Blur my Shell no longer restyles the whole desktop when another extension's stylesheet loads and its own light or dark style stays the same.

- Cut GNOME Shell's memory use on NVIDIA graphics with Fast Blur. NVIDIA's driver no longer keeps a second copy of large textures in RAM, and big temporary buffers go back to the system once freed.

- Go back to Ubuntu's own libraries until the next restart if GNOME Shell crashes with the native window-glass ones, so a crash at sign-in cannot repeat at every attempt.

- Sign in about 30 ms faster: the window-glass start-up hook no longer starts Python when there is no personal copy of Blur my Shell to prepare.

- Package the matching Settings program, data and sources together for testing. AI Access checks the installed Helios observer and its initialization files before reading live activity.

- Add AI Access to the native Settings source package. It shows local session status, supported terminal clients and a searchable list of tools without changing app permissions.

- Sync dynamic popup blur surfaces before paint on allocation and size changes and skip descendant transition scans on full-geometry popups, so resizing popups keeps the blur locked to the menu frame by frame.

- Prepare native Settings 0.20 for Ubuntu 26.04. Install the program and data together. AI Access can show live turns with Helios 0.131.0. Apps continue to handle permission requests.

## 1.7.0 — 2026-12-25

- Move between weather, Quick Access and the clock at the right end of the bar as one sheet. The open sheet stays up while the next one is laid out, then takes its size and contents, so the desktop no longer flashes through on the way. A pointer that only crosses a button no longer opens its menu. The neighbouring sheets open in the clock panel's column too, and the audio level helper starts once the sheet is still. With animations turned off, or beside a menu blur that cannot follow a resize, the sheets swap at once.
- Open Quick Access without a 40 ms pause while audio plays: starting its level meter no longer copies the whole Shell process.
- Show playback and microphone activity inside the filled volume tracks while Quick Access is open. Both highlights rise smoothly and fade more gradually between readings. The microphone indicator stays on during silence. Reduced motion keeps both tracks still.
- Let Settings discover optional Quick Access toggles and place them alongside the three built-in toggles in any order. Existing layouts keep their order until edited.
- Keep publishing the 1.5.0 window-glass component unchanged.

## 1.6.6 — 2026-12-20

- Keep movie posters, album covers and widescreen artwork in proportion in the clock panel. Playback controls now sit below the title and artist, with room for a second title line on taller screens.
- Show a music icon when a player sends a broken cover so the previous track’s artwork disappears.
- Keep publishing the 1.5.0 window-glass component unchanged.

## 1.6.5 — 2026-12-19

- Reduce Quick Access main-thread work during steady audio playback, device changes, Quick Settings tile bursts and sound-setting edits: cache `known-devices` in memory and batch writes, coalesce mixer and slider updates before redraw without bouncing the device-menu button, ignore non-recording playback streams for the microphone privacy dot, skip redundant grid restacking when kept tiles are already ordered, and apply sound-only setting changes in place without tearing down the sheet.
- Keep publishing the 1.5.0 window-glass component unchanged.

## 1.6.4 — 2026-12-19

- Remove the Quick Access preferences window, so the Extensions app no longer offers one. Every option is still a GSettings key with the same name and effect, so a settings panel can edit them all, and the README lists commands for the common ones.

- Remember a sound card port that is both an output and an input under one name as both. Each kind used to overwrite the other in the list of known devices whenever the sound menus refreshed.

- Keep publishing the 1.5.0 window-glass component unchanged.

## 1.6.3 — 2026-12-18

- Fix the Quick Access preferences window, which failed to open with "gettext can only be called from extensions". Its text is now looked up after the window starts instead of while the file loads.

- Keep publishing the 1.5.0 window-glass component unchanged.

## 1.6.2 — 2026-12-18

- Rename sound devices and leave some out of Quick Access. A new Sound page in Quick Access preferences lists every output and input it has seen, with a name field and a "show" switch for each. A name replaces the device's own in the sound menus and under the volume slider, so a DAC labelled "ADI-2 DAC (12345678) Analog Stereo" can read "ADI-2" and Bluetooth headphones "Sony 1000XM6". A device switched off is never offered, though the device in use is always listed.

- Keep glass on empty locations in Files. Its "Folder is Empty" page painted an opaque slab under the see-through header; it now shows the same material as a folder with files.

- Keep publishing the 1.5.0 window-glass component unchanged.

## 1.6.1 — 2026-12-15

- Keep the right end of the top bar still. When the clock sits beside Quick Access, GNOME's unseen-notification bell and the equally wide gap it adds on the clock's other side made the clock wider whenever a notification went unseen, pushing Quick Access, the weather and tray icons sideways until it was read. Quick Access now sets that bell aside while the clock is at the right end; the clock panel still lists every notification.

- Light the Quick Access dot only when an application records. Sound servers' own filter chains and loopbacks capture all the time without a client, so a microphone effects chain kept the dot lit permanently.

- Clean-VM acceptance checks Quick Access when the tested archive provides it, so the same harness qualifies archives before and after 1.6.0.

- Keep publishing the 1.5.0 window-glass component unchanged.

## 1.6.0 — 2026-12-14

- Add Quick Access as a removable desktop component. A single button to the left of the clock replaces the status icons and opens GNOME's Quick Settings in the clock panel's column: output and microphone volume with their devices first, then Bluetooth, Night Light and Do Not Disturb. A dot on the button shows when a microphone, camera or screen share is in use. Settings can limit the sound menus to chosen devices and keep toggles that other extensions add.

- Keep the weather, Quick Access and the clock together at the right end of the top bar, so application tray icons always appear to their left, and give every item there the same spacing.

- Recommend Quick Access instead of the power-only system menu. Existing installations keep the power-only menu until it is removed.

- Publish the rebuildable native Settings, desktop icon menu and icon service sources.

- Keep publishing the 1.5.0 window-glass component unchanged.

## 1.5.1 — 2026-12-10

- Add the clock panel as a removable desktop component. Open it from the clock or the upper-right corner to see the calendar, control playback and read grouped notifications.

## 1.5.0 — 2026-11-26

- Package selective application blur for Ubuntu Wayland and preserve the installed v76 desktop preferences. Other materials use their existing renderers.

- Recommend Workspace Bar 1.0.4 and XDock 2.4.0 or newer. Both extensions handle overlapping settings changes when GNOME reloads them.

- Stop Blur my Shell blurring behind browser web-app windows and Steam. The installer already excluded Chrome and Brave, but an installed web app or an `--app` window has a window class of its own, so those windows, Steam and its games all kept a dynamic blur, redrawn on every change around the window, behind content that is fully opaque. The new entries are `crx_*`, `brave-*`, `chrome-*`, `steam` and `steam_app_*`.

- Make `--uninstall` safe for wildcard blacklist entries. Removing an entry split the list without disabling pathname expansion, so a file in the working directory that matched a wildcard entry replaced it in the list.

- Document stable APT installation and the candidate channel for the full desktop.

- Resolve the candidate package's own dependencies and desktop recommendations, then install its exact bytes after a purge.

- Wait for packaged application windows to receive a nonempty compositor surface during clean VM acceptance, within the existing startup deadline.

- Cancel superseded pull-request CI runs and bound the final status check.

- Fail VM acceptance on unexpected compositor exit, including shutdown crashes.
- Qualify new producer bytes when their version is already in candidate, while
  rejecting older versions and checking the installed file manifest.
- `desktop/glass-tokens.json` now owns the glass numbers (window alpha,
  menu plate, blur strength, corners). A new gate,
  `desktop/check_glass_tokens.py`, runs in CI and in the desktop installer
  and refuses stylesheets that drift from the tokens.

## 1.4.1 — 2026-10-29

- The desktop installer finds Blur my Shell under `XDG_DATA_HOME`.
- CI installs its exact package in a clean Ubuntu VM, loads and exercises the
  packaged desktop, verifies both installers and rollback, and runs piuparts.
- Document the signed candidate channel currently carrying NorviOS.
- Pin the verified upstream Blur my Shell v76 release, which fixes repeated
  application-blur cleanup after settings changes.

## 1.4.0 — 2026-10-04

- New `norvi-os` Debian package, a metapackage in the NorviTech APT
  repository. It depends on `norvi-archive-keyring` and recommends the
  desktop components and apps: gnome-rounded-blur, Lock Screen Suite, Power
  Only Quick Settings, Transparent Top Bar (Auto), Workspace Bar, XDock,
  Wallpaper Suite, XNote, XNote Placement, SnipSnap and the Timecrate app. It
  suggests Helios. No version is pinned, so each component updates on its own
  and any one of them can be removed without removing the rest.
- The install is three steps: run the repository's `setup.sh`,
  `sudo apt install norvi-os`, and install Blur my Shell v73 from its upstream
  release, checked against the release's SHA-256. The branding and the window
  glass still install from source with `install.sh` and
  `desktop/install-desktop.sh`.
- Each release now carries the `.deb` beside the source archive and the
  checksums. CI builds the package twice and compares the bytes.

## 1.3.7 — 2026-09-30

Fixes from a clean-machine run of 1.3.6 on a fresh Ubuntu 26.04 desktop:

- `install-desktop.sh --uninstall` no longer stops with exit status 1 before
  finishing when there is no Blur my Shell record to restore: a second
  uninstall, or one after a `--stylesheet-only` install.
- The desktop installer now refuses when Blur my Shell is installed but not
  running, as the README says. It used to go ahead and leave translucent
  windows over a sharp wallpaper.
- GTK3 right-click menus, the desktop's included, keep their rounded corners.
  The window-glass rule also matched a menu's own toplevel window and painted a
  square glass plate behind it.
- A window's sidebar turns to glass again when the window loses focus.
  libadwaita 1.9 paints the sidebar on a node the stylesheet did not cover,
  so it stayed solid.
- The desktop installer leaves the permissions of an existing
  `~/.config/gtk-3.0` alone, and its marker file is no longer executable.
- `install.sh` checks the initramfs with dracut's `lsinitrd` when
  `lsinitramfs` is not installed. It used to print a false "watermark not
  found" warning.

Checks:

- CI parses both stylesheets with the real GTK 3 and GTK 4 parsers. A broken
  rule does not stop an app; GTK skips it silently. The check proves it fails
  on a broken rule in either file, and CI now runs on the supported Ubuntu
  26.04.
- The contrast check covers the right-click menus too. They are one dark
  plate in light and dark style with no blur behind it, so its alpha alone
  keeps the labels readable over a white wallpaper.

Documentation:

- The README links each desktop extension that now has its own public
  repository and release: XDock, gnome-rounded-blur, Workspace Bar,
  Transparent Top Bar (Auto), Power Only Quick Settings, Lock Screen Suite and
  Wallpaper Suite. Blur my Shell is the upstream release, and Workspace Bar
  replaces Space Bar.

## 1.3.6 — 2026-09-27

- Establish GitHub pull requests as the development workflow, with privacy checks.
- Add deployment, configuration, security, upgrade and recovery documentation.

## 1.3.5 — 2026-09-23

- The suite links at the foot of the README point to Indigo, the new name of
  Swiss UI.

## 1.3.4 — 2026-09-23

- The README shows how to make a drawer in the launcher: right-click, New
  Drawer, name it, drag apps onto it.

## 1.3.3 — 2026-09-23

- The README shows XDock's app launcher — opening it from the dock, All Apps,
  and search — which the earlier screenshots left out.

## 1.3.2 — 2026-09-23

- The workspace-switching animation shows the same glass Files window on
  every workspace. Its Media workspace had opened an empty folder, and GNOME's
  "Folder is Empty" page paints its own opaque background, so it looked like a
  different theme.

## 1.3.1 — 2026-09-22

- The screenshots now show the whole NorviOS desktop — XDock, the Space Bar
  workspaces, Transparent Top Bar, GEweather, the lock screen and the
  power-only system menu — instead of a stock Ubuntu desktop with this
  repository's branding on it. All were captured on a fresh Ubuntu 26.04
  virtual machine with nothing personal in them.
- The README names every extension on screen, says which are forks and of
  what, and says plainly that they are not published yet.
- No installer or stylesheet changed.

## 1.3.0 — 2026-09-22

- First public release, on GitHub, under the name NorviOS.
- The window glass now works on a fresh machine. Blur my Shell ships with
  application blur off, so the desktop installer turns it on, and sets the
  window opacity to 255 so that the stylesheet alone decides what is
  translucent and text stays fully opaque. Both values are recorded first and
  restored on `--uninstall`. Earlier releases relied on blur already being on.
- Upgrading keeps `--uninstall` exact: a record written by an earlier release
  gains the two new keys at the values they hold before this release changes
  them, and the record is rewritten in one rename.
- The desktop installer also finds a Blur my Shell installed system-wide, not
  only one under your home directory.
- The list of running GTK3 processes printed after an install now says that
  background services in it have no window and can be ignored.
- Verified end to end on a clean Ubuntu 26.04 virtual machine: boot splash,
  login screen, About logo, glass, and both uninstallers.
- Licence and provenance: GPL-3.0-or-later for the code, with the NorviTech
  artwork under its own terms in `NOTICE`.
- Community files, issue forms, a GitHub CI workflow (contrast check,
  installer tests, shellcheck), and the design notes moved from the README to
  `docs/how-it-works.md`.

## 1.2.1 — 2026-08-23

- Scope the window-glass rule to `window.background.csd`, so Chromium-based
  browsers stop sampling the translucent colour for their menus and dialogs.

## 1.2.0 — 2026-08-22

`1.1.0` and `1.2.0` name the same tree.

- Window glass: per-user GTK3 and GTK4 stylesheets at alpha 0.72, with Blur
  my Shell's application blur behind them, and a WCAG contrast check that
  refuses an alpha that would make text unreadable.
- A window's sidebar is solid while it has focus and glass when it does not;
  there is no opaque bar across the top.
- Nemo's navigation column is sized for reading, its split title bar paints as
  one column, and stray borders are cleared.
- Blur my Shell's blacklist is added to, never overwritten, and the desktop
  icons window is kept out of the blur so the wallpaper stays sharp.
- `--uninstall` restores the Blur my Shell settings it changed, never deletes
  a stylesheet it did not install, and `--stylesheet-only` leaves Blur my
  Shell untouched.

## 1.0.3 — 2026-07-21

- Boot splash: centre the logo and move the spinner to the bottom, ending an
  overlap on low-resolution framebuffers.

## 1.0.2 — 2026-07-20

- A 256 px boot watermark, legible on 4K panels.

## 1.0.1 — 2026-07-20

- Divert the About panel's logo files with `dpkg-divert --no-rename`, because
  the package that owns them is Essential.

## 1.0.0 — 2026-07-20

- Branding for Ubuntu 26.04: the boot splash (Plymouth), the login screen
  (GDM) and the logo in Settings → About.
