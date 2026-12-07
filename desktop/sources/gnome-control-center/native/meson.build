# Included by Ubuntu gnome-control-center's panels/meson.build.
panels_list += ['wallpaper', 'icons', 'lock-screen']
panels_libs += static_library(
  'norvi-panels',
  sources: files('norvi-panel-content.c', 'cc-wallpaper-panel.c', 'cc-icons-panel.c',
                 'norvi-lock-screen.c', 'cc-lock-screen-panel.c',
                 'norvi-manager-client.c', 'norvi-manager-image.c', 'norvi-pending-store.c', 'norvi-workflow.c',
                 'norvi-lighting.c', 'norvi-wallpaper-extra.c', 'norvi-source-stage.c', 'norvi-icon-plans.c', 'norvi-icon-info.c', 'norvi-icon-health.c'),
  include_directories: top_inc,
  dependencies: common_deps + [
    dependency('gdk-pixbuf-2.0'),
    dependency('gio-unix-2.0'),
    dependency('libsoup-3.0'),
    dependency('json-glib-1.0'),
    m_dep,
  ],
  c_args: ['-DG_LOG_DOMAIN="cc-norvi-panel"'],
)

foreach panel_id: ['wallpaper', 'icons', 'lock-screen']
  desktop = 'gnome-' + panel_id + '-panel.desktop'
  i18n.merge_file(
    type: 'desktop',
    input: desktop + '.in',
    output: desktop,
    po_dir: po_dir,
    install: true,
    install_dir: control_center_desktopdir,
  )
  install_data(
    'icons/org.gnome.Settings-' + panel_id + '-symbolic.svg',
    install_dir: join_paths(control_center_icondir, 'hicolor', 'scalable', 'apps'),
  )
endforeach

install_data('lighting/sync.py',
  rename: 'norvi-accent-rgb',
  install_dir: get_option('libexecdir'),
)
install_data('lighting/tech.norvi.AccentLighting1.service',
  install_dir: get_option('datadir') / 'dbus-1/services',
)
install_data('lighting/norvi-accent-rgb.service', install_dir: '/usr/lib/systemd/user')
install_data('lighting/norvi-accent-rgb.desktop', install_dir: get_option('datadir') / 'gnome-control-center')
# Uninstalling or downgrading the panel should remove this login entry.
install_symlink('norvi-accent-rgb.desktop',
  pointing_to: '/usr/share/gnome-control-center/norvi-accent-rgb.desktop',
  install_dir: '/etc/xdg/autostart',
)
