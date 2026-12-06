/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "config.h"
#include "cc-icons-panel.h"
#include "norvi-panel-content.h"

struct _CcIconsPanel {
  CcPanel parent_instance;
  NorviPanelContent *content;
};

CC_PANEL_REGISTER (CcIconsPanel, cc_icons_panel)

static void
cc_icons_panel_set_property (GObject *object, guint property_id,
                             const GValue *value, GParamSpec *pspec)
{
  CcIconsPanel *self = CC_ICONS_PANEL (object);
  if (g_str_equal (pspec->name, "parameters")) {
    GVariant *parameters = g_value_get_variant (value);
    if (parameters) {
      for (gsize i = 0; i < g_variant_n_children (parameters); i++) {
        g_autoptr(GVariant) child = NULL;
        g_variant_get_child (parameters, i, "v", &child);
        if (!g_variant_is_of_type (child, G_VARIANT_TYPE_STRING)) continue;
        const char *value = g_variant_get_string (child, NULL);
        if (g_str_has_suffix (value, ".desktop"))
          norvi_panel_content_select_application (self->content, value);
        else
          norvi_panel_content_select_section (self->content, value);
      }
    }
    return;
  }
  G_OBJECT_CLASS (cc_icons_panel_parent_class)->set_property (object, property_id, value, pspec);
}

static void
cc_icons_panel_dispose (GObject *object)
{
  CcIconsPanel *self = CC_ICONS_PANEL (object);
  if (self->content)
    norvi_panel_content_cancel (self->content);
  self->content = NULL;
  G_OBJECT_CLASS (cc_icons_panel_parent_class)->dispose (object);
}

static void
cc_icons_panel_class_init (CcIconsPanelClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  object_class->set_property = cc_icons_panel_set_property;
  object_class->dispose = cc_icons_panel_dispose;
  g_object_class_override_property (object_class, 1, "parameters");
}

static void
cc_icons_panel_init (CcIconsPanel *self)
{
  self->content = NORVI_PANEL_CONTENT (norvi_panel_content_new ("icons"));
  adw_navigation_page_set_child (ADW_NAVIGATION_PAGE (self), GTK_WIDGET (self->content));
}
