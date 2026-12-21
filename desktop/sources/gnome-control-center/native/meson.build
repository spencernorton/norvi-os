# Included by Ubuntu gnome-control-center's panels/meson.build.
panels_list += ['wallpaper', 'icons', 'lock-screen', 'ai-access']
panels_libs += static_library(
  'norvi-panels',
  sources: files('norvi-panel-content.c', 'cc-wallpaper-panel.c', 'cc-icons-panel.c',
                 'norvi-lock-screen.c', 'cc-lock-screen-panel.c',
                 'cc-ai-access-panel.c', 'norvi-session-watch.c',
                 'norvi-manager-client.c', 'norvi-manager-image.c', 'norvi-pending-store.c', 'norvi-workflow.c',
                 'norvi-wallpaper-extra.c', 'norvi-source-stage.c', 'norvi-icon-plans.c', 'norvi-icon-info.c', 'norvi-icon-health.c'),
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

foreach panel_id: ['wallpaper', 'icons', 'lock-screen', 'ai-access']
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

install_data('ai_access.py', rename: 'norvi-ai-access', install_dir: get_option('libexecdir'))
