/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "config.h"
#include "cc-wallpaper-panel.h"
#include "norvi-panel-content.h"

struct _CcWallpaperPanel {
  CcPanel parent_instance;
  NorviPanelContent *content;
};

CC_PANEL_REGISTER (CcWallpaperPanel, cc_wallpaper_panel)

static void
cc_wallpaper_panel_set_property (GObject *object, guint property_id,
                                 const GValue *value, GParamSpec *pspec)
{
  CcWallpaperPanel *self = CC_WALLPAPER_PANEL (object);
  if (g_str_equal (pspec->name, "parameters")) {
    GVariant *parameters = g_value_get_variant (value);
    if (parameters && g_variant_n_children (parameters)) {
      g_autoptr(GVariant) section = NULL;
      g_variant_get_child (parameters, 0, "v", &section);
      if (g_variant_is_of_type (section, G_VARIANT_TYPE_STRING))
        norvi_panel_content_select_section (self->content, g_variant_get_string (section, NULL));
    }
    return;
  }
  G_OBJECT_CLASS (cc_wallpaper_panel_parent_class)->set_property (object, property_id, value, pspec);
}

static void
cc_wallpaper_panel_dispose (GObject *object)
{
  CcWallpaperPanel *self = CC_WALLPAPER_PANEL (object);
  if (self->content)
    norvi_panel_content_cancel (self->content);
  self->content = NULL;
  G_OBJECT_CLASS (cc_wallpaper_panel_parent_class)->dispose (object);
}

static void
cc_wallpaper_panel_class_init (CcWallpaperPanelClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  object_class->set_property = cc_wallpaper_panel_set_property;
  object_class->dispose = cc_wallpaper_panel_dispose;
  g_object_class_override_property (object_class, 1, "parameters");
}

static void
cc_wallpaper_panel_init (CcWallpaperPanel *self)
{
  self->content = NORVI_PANEL_CONTENT (norvi_panel_content_new ("wallpaper"));
  adw_navigation_page_set_child (ADW_NAVIGATION_PAGE (self), GTK_WIDGET (self->content));
}
