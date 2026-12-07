#!/usr/bin/env python3
"""Add the native panels to a fresh, exactly pinned Ubuntu source tree."""
import argparse
import json
from pathlib import Path
import shutil

ROOT = Path(__file__).resolve().parents[1]


def replace_once(text, anchor, replacement, path):
    if text.count(anchor) != 1:
        raise SystemExit(f'Expected one integration anchor in {path}: {anchor!r}')
    return text.replace(anchor, replacement, 1)


def appearance_edits(source):
    """Keep Ubuntu appearance controls alongside the embedded wallpaper space."""
    edits = {}
    path = source / 'panels/background/cc-background-panel.blp'
    text = path.read_text()
    anchor = '          Adw.PreferencesGroup {\n            title: _("Background");'
    if text.count(anchor) != 1:
        raise SystemExit(f'Expected the stock background chooser in {path}')
    start = text.index(anchor)
    end = text.index('\n        };', start)
    replacement = '''          Adw.PreferencesGroup {
            Box wallpaper_mount { orientation: vertical; }
          }'''
    text = text[:start] + replacement + text[end:]
    # Place wallpaper first, with large
    # display rectangles, Accent Color below them, then a compact Style
    # toggle. Cut whole PreferencesGroup blocks and reassemble.
    def group_block(source, title):
        block_start = source.index(f'          Adw.PreferencesGroup {{\n            title: _("{title}");')
        block_end = source.index('\n          }', block_start) + len('\n          }')
        return block_start, block_end
    style_start, style_end = group_block(text, 'Style')
    style_block = text[style_start:style_end]
    style_block = style_block.replace('maximum-size: 400;', 'maximum-size: 240;')
    style_block = style_block.replace('column-spacing: 24;', 'column-spacing: 12;')
    style_block = style_block.replace('margin-top: 18;', 'margin-top: 8;')
    style_block = style_block.replace('margin-bottom: 12;', 'margin-bottom: 8;')
    text = text[:style_start] + style_block + text[style_end:]
    wallpaper_start = text.index('          Adw.PreferencesGroup {\n            Box wallpaper_mount { orientation: vertical; }')
    wallpaper_end = text.index('\n          }', wallpaper_start) + len('\n          }')
    wallpaper_block = text[wallpaper_start:wallpaper_end]
    text = text[:wallpaper_start] + text[wallpaper_end:]
    style_start, style_end = group_block(text, 'Style')
    text = text[:style_start] + wallpaper_block + '\n\n' + text[style_start:]
    accent_start, accent_end = group_block(text, 'Accent Color')
    accent_block = text[accent_start:accent_end]
    text = text[:accent_start] + text[accent_end:]
    wallpaper_start = text.index('          Adw.PreferencesGroup {\n            Box wallpaper_mount { orientation: vertical; }')
    wallpaper_end = text.index('\n          }', wallpaper_start) + len('\n          }')
    lighting = '          Box lighting_mount { orientation: vertical; }'
    text = text[:wallpaper_end] + '\n\n' + accent_block + '\n\n' + lighting + text[wallpaper_end:]
    # One explicit scroll owner for Wallpaper, Accent, Style and OLED. Give
    # the photo overview more room than PreferencesPage's internal clamp.
    opening = '        child: Adw.PreferencesPage {'
    closing = '\n        };\n      };\n    };\n  };\n}'
    text = replace_once(text, opening, '''        child: ScrolledWindow appearance_scroll {
          hscrollbar-policy: never;
          vexpand: true;

          Adw.Clamp {
            maximum-size: 1040;
            tightening-threshold: 800;
            margin-start: 24;
            margin-end: 24;
            margin-top: 24;
            margin-bottom: 24;

            Box {
              orientation: vertical;
              spacing: 32;''', path)
    text = replace_once(text, closing, '\n            }\n          }\n        };\n      };\n    };\n  };\n}', path)
    edits[path] = text

    path = source / 'panels/background/cc-background-panel.c'
    text = replace_once(path.read_text(), '#include "cc-background-chooser.h"',
                        '/* Norvi wallpaper content (panels/norvi, linked into the shell binary). */\n'
                        'extern GtkWidget *norvi_panel_content_new (const char *panel_id);\n'
                        'extern GtkWidget *norvi_lighting_new (void);\n'
                        'extern void norvi_panel_content_cancel (void *content);\n'
                        'extern gboolean norvi_panel_content_select_section (void *content, const char *section);\n'
                        'extern void norvi_panel_content_set_embedded (void *content, gboolean embedded);', path)
    text = replace_once(text, 'cc_background_panel_class_init (CcBackgroundPanelClass *klass)\n{',
                        '''cc_background_panel_set_property (GObject *object, guint property_id, const GValue *value, GParamSpec *pspec)
{
  CcBackgroundPanel *self = CC_BACKGROUND_PANEL (object);

  if (g_str_equal (pspec->name, "parameters")) {
    GVariant *parameters = g_value_get_variant (value);
    if (parameters) {
      for (gsize i = 0; i < g_variant_n_children (parameters); i++) {
        g_autoptr(GVariant) child = NULL;
        g_variant_get_child (parameters, i, "v", &child);
        if (g_variant_is_of_type (child, G_VARIANT_TYPE_STRING) && self->wallpaper_content)
          norvi_panel_content_select_section (self->wallpaper_content, g_variant_get_string (child, NULL));
      }
    }
    return;
  }
  G_OBJECT_CLASS (cc_background_panel_parent_class)->set_property (object, property_id, value, pspec);
}

static void
cc_background_panel_class_init (CcBackgroundPanelClass *klass)
{''', path)
    text = replace_once(text, '  object_class->dispose = cc_background_panel_dispose;\n',
                        '  object_class->set_property = cc_background_panel_set_property;\n'
                        '  g_object_class_override_property (object_class, 1, "parameters");\n'
                        '  object_class->dispose = cc_background_panel_dispose;\n', path)
    text = replace_once(text, '  CcBackgroundChooser *background_chooser;\n',
                        '  GtkBox *wallpaper_mount;\n  GtkBox *lighting_mount;\n  GtkWidget *wallpaper_content;\n', path)
    text = replace_once(text,
                        '  gtk_widget_class_bind_template_child (widget_class, CcBackgroundPanel, background_chooser);\n',
                        '  gtk_widget_class_bind_template_child (widget_class, CcBackgroundPanel, wallpaper_mount);\n'
                        '  gtk_widget_class_bind_template_child (widget_class, CcBackgroundPanel, lighting_mount);\n', path)
    for anchor in [
        '#define WP_LOCK_PATH_ID "org.gnome.desktop.screensaver"\n',
        '  GSettings *lock_settings;\n',
        '  cc_background_chooser_set_active_item (self->background_chooser, configured);\n',
        '  g_clear_object (&self->lock_settings);\n',
        '  g_type_ensure (CC_TYPE_BACKGROUND_CHOOSER);\n',
        '  gtk_widget_class_bind_template_callback (widget_class, on_chooser_background_chosen_cb);\n',
        '  gtk_widget_class_bind_template_callback (widget_class, on_add_picture_button_clicked_cb);\n',
        '  g_settings_delay (self->settings);\n',
        '  self->lock_settings = g_settings_new (WP_LOCK_PATH_ID);\n  g_settings_delay (self->lock_settings);\n',
    ]:
        text = replace_once(text, anchor, '', path)
    start = text.index('static void\nreset_settings_if_defaults (')
    end = text.index('static const char *\ncc_background_panel_get_help_uri', start)
    text = text[:start] + text[end:]
    text = replace_once(text, '  gtk_widget_init_template (GTK_WIDGET (self));\n',
                        '  gtk_widget_init_template (GTK_WIDGET (self));\n\n'
                        '  self->wallpaper_content = norvi_panel_content_new ("wallpaper");\n'
                        '  norvi_panel_content_set_embedded (self->wallpaper_content, TRUE);\n'
                        '  gtk_box_append (self->wallpaper_mount, self->wallpaper_content);\n'
                        '  gtk_box_append (self->lighting_mount, norvi_lighting_new ());\n', path)
    text = replace_once(text,
                        'cc_background_panel_dispose (GObject *object)\n{\n  CcBackgroundPanel *self = CC_BACKGROUND_PANEL (object);\n',
                        'cc_background_panel_dispose (GObject *object)\n{\n  CcBackgroundPanel *self = CC_BACKGROUND_PANEL (object);\n\n'
                        '  if (self->wallpaper_content) norvi_panel_content_cancel (self->wallpaper_content);\n', path)
    edits[path] = text
    return edits


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source', type=Path)
    args = parser.parse_args()
    source = args.source.resolve()
    lock = json.loads((ROOT / 'upstream.lock.json').read_text())
    changelog = source / 'debian/changelog'
    expected = f'gnome-control-center ({lock["source_version"]})'
    if not changelog.is_file() or not changelog.read_text().startswith(expected):
        raise SystemExit('Source version differs from the locked Ubuntu package')
    native = ROOT / 'native'
    if not (native / 'meson.build').is_file():
        raise SystemExit('Missing native GCC integration source')
    destination = source / 'panels/norvi'
    if destination.exists():
        raise SystemExit('Panels already integrated; start with a fresh source tree')
    edits = appearance_edits(source)
    # Rename the Wellbeing panel to Screen Time and use the native screen-time icon.
    wellbeing_desktop = source / 'panels/wellbeing/gnome-wellbeing-panel.desktop.in'
    wb_text = wellbeing_desktop.read_text()
    wb_text = replace_once(wb_text, 'Name=Wellbeing\n', 'Name=Screen Time\n', wellbeing_desktop)
    wb_text = replace_once(wb_text, 'Icon=org.gnome.Settings-wellbeing-symbolic\n',
                           'Icon=org.gnome.Settings-screen-time-symbolic\n', wellbeing_desktop)
    wb_text = replace_once(wb_text, 'Keywords=Wellbeing;Screen Time;',
                           'Keywords=Screen Time;Wellbeing;', wellbeing_desktop)
    edits[wellbeing_desktop] = wb_text

    # Pre-warm the Wallpaper and Icons session managers asynchronously as soon as
    # Settings starts so switching to Icons or Appearance feels instantaneous.
    app_path = source / 'shell/cc-application.c'
    app_text = app_path.read_text()
    prewarm_code = '''static void
norvi_prewarm_bus_ready (GObject      *source,
                         GAsyncResult *res,
                         gpointer      user_data)
{
  (void) source;
  (void) user_data;
  g_autoptr(GError) error = NULL;
  g_autoptr(GDBusConnection) bus = g_bus_get_finish (res, &error);
  if (!bus)
    return;
  static const char * const services[] = {
    "tech.norvi.IconManager1",
    "tech.norvi.WallpaperManager1",
  };
  for (gsize i = 0; i < G_N_ELEMENTS (services); i++)
    g_dbus_connection_call (bus,
                            "org.freedesktop.DBus",
                            "/org/freedesktop/DBus",
                            "org.freedesktop.DBus",
                            "StartServiceByName",
                            g_variant_new ("(su)", services[i], 0u),
                            G_VARIANT_TYPE ("(u)"),
                            G_DBUS_CALL_FLAGS_NONE,
                            5000,
                            NULL,
                            NULL,
                            NULL);
}

static void
norvi_prewarm_managers (void)
{
  if (g_strcmp0 (g_getenv ("NORVI_READINESS_TEST"), "1") == 0 ||
      g_strcmp0 (g_getenv ("NORVI_SETTINGS_PREVIEW"), "1") == 0)
    return;
  g_bus_get (G_BUS_TYPE_SESSION, NULL, norvi_prewarm_bus_ready, NULL);
}

static void
cc_application_startup (GApplication *application)'''
    app_text = replace_once(app_text, 'static void\ncc_application_startup (GApplication *application)',
                            prewarm_code, app_path)
    app_text = replace_once(app_text, '  self->model = cc_shell_model_new ();\n',
                            '  self->model = cc_shell_model_new ();\n  norvi_prewarm_managers ();\n', app_path)
    edits[app_path] = app_text

    path = source / 'panels/meson.build'
    edits[path] = path.read_text() + "\n# Norvi native personalization panels\nsubdir('norvi')\n"
    path = source / 'shell/cc-panel-loader.c'
    text = replace_once(path.read_text(),
                        'extern GType cc_background_panel_get_type (void);',
                        'extern GType cc_background_panel_get_type (void);\n'
                        'extern GType cc_wallpaper_panel_get_type (void);\n'
                        'extern GType cc_icons_panel_get_type (void);\n'
                        'extern GType cc_lock_screen_panel_get_type (void);', path)
    anchor = '  PANEL_TYPE("background",       cc_background_panel_get_type,           NULL),'
    text = replace_once(text, anchor, anchor + '\n'
                              '  PANEL_TYPE("wallpaper",        cc_background_panel_get_type,           NULL),\n'
                              '  PANEL_TYPE("icons",            cc_icons_panel_get_type,                NULL),\n'
                              '  PANEL_TYPE("lock-screen",      cc_lock_screen_panel_get_type,          NULL),', path)
    # Sharing and Online Accounts are unregistered entirely.
    text = replace_once(text, '  PANEL_TYPE("online-accounts",  cc_online_accounts_panel_get_type,      NULL),\n', '', path)
    edits[path] = replace_once(text, '  PANEL_TYPE("sharing",          cc_sharing_panel_get_type,              cc_sharing_panel_static_init_func),\n', '', path)
    path = source / 'shell/cc-panel-list.c'
    text = replace_once(path.read_text(), '  "background",',
                              '  "background",\n  "icons",\n  "lock-screen",', path)
    text = replace_once(text, '  "online-accounts",\n', '', path)
    edits[path] = replace_once(text, '  "sharing",\n', '', path)
    path = source / 'po/POTFILES.in'
    translatable = sorted(p for p in native.rglob('*') if p.is_file() and (
        p.suffix in {'.c', '.blp'} or p.name.endswith('.desktop.in')))
    entries = ['panels/norvi/' + p.relative_to(native).as_posix() for p in translatable]
    edits[path] = path.read_text().rstrip() + '\n' + '\n'.join(entries) + '\n'
    package = source / 'debian/gnome-control-center.install'
    edits[package] = package.read_text().rstrip() + (
        '\netc/xdg/autostart/norvi-accent-rgb.desktop\n'
        'usr/lib/systemd/user/norvi-accent-rgb.service\n'
    )
    control = source / 'debian/control'
    text = replace_once(control.read_text(),
                        'Depends: accountsservice (>= 23.11.69),\n',
                        'Depends: accountsservice (>= 23.11.69),\n'
                        '         python3,\n         python3-gi,\n', control)
    edits[control] = replace_once(text, 'Suggests: gnome-software | gnome-packagekit,\n',
                                  'Suggests: openrgb, ckb-next,\n          gnome-software | gnome-packagekit,\n', control)
    # Preflight every anchor before modifying this disposable source tree.
    shutil.copytree(native, destination)
    lighting_source = ROOT.parents[1] / 'accent-rgb'
    lighting = destination / 'lighting'
    shutil.copytree(lighting_source / 'packaging', lighting)
    shutil.copyfile(lighting_source / 'sync.py', lighting / 'sync.py')
    for path, text in edits.items():
        path.write_text(text)
    print(f'Integrated Wallpaper, Icons, Lock Screen, and Screen Time into {source}')


if __name__ == '__main__':
    main()
