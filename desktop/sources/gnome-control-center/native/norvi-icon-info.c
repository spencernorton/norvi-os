/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "norvi-icon-info.h"
#include <glib/gi18n.h>
#include <string.h>

struct _NorviIconInfo {
  GObject parent_instance;
  GtkWidget *details, *artwork_notes;
  AdwPreferencesGroup *visibility, *identity, *issues, *comparison, *prepared;
  AdwActionRow *visibility_row, *dimensions;
  AdwComboRow *compare;
  GPtrArray *identity_rows, *issue_rows, *advisory_rows, *assets, *asset_labels;
  gboolean updating, has_draft;
};
G_DEFINE_TYPE (NorviIconInfo, norvi_icon_info, G_TYPE_OBJECT)
enum { ASSET_SELECTED, DRAFT_SELECTED, N_SIGNALS };
static guint signals[N_SIGNALS];

static gboolean
bounded_text (const char *value, gsize limit)
{
  return value && strlen (value) <= limit && g_utf8_validate (value, -1, NULL);
}

static const char *
string_property (GVariant *properties, const char *name, const GVariantType *type, gsize limit)
{
  g_autoptr(GVariant) value = g_variant_lookup_value (properties, name, type);
  const char *text;
  if (!value) return NULL;
  text = g_variant_get_string (value, NULL);
  return bounded_text (text, limit) ? text : NULL;
}

static gboolean
valid_properties (GVariant *properties)
{
  return properties && g_variant_is_of_type (properties, G_VARIANT_TYPE_VARDICT) &&
      g_variant_n_children (properties) <= 64 && g_variant_get_size (properties) <= 512 * 1024;
}

static gboolean
valid_pairs (GVariant *pairs, guint maximum)
{
  GVariantIter iter;
  const char *code, *message;
  if (!pairs || g_variant_n_children (pairs) > maximum) return FALSE;
  g_variant_iter_init (&iter, pairs);
  while (g_variant_iter_next (&iter, "(&s&s)", &code, &message))
    if (!bounded_text (code, 128) || !bounded_text (message, 4096)) return FALSE;
  return TRUE;
}

static gboolean
valid_identity (GVariant *identity)
{
  GVariantIter iter;
  const char *key, *value;
  guint seen = 0;
  if (!valid_pairs (identity, 6)) return FALSE;
  g_variant_iter_init (&iter, identity);
  while (g_variant_iter_next (&iter, "(&s&s)", &key, &value)) {
    guint bit;
    if (g_str_equal (key, "desktop-id")) {
      bit = 1;
      if (!*value || !bounded_text (value, 512)) return FALSE;
    } else if (g_str_equal (key, "kind")) {
      bit = 2;
      if (!g_str_equal (value, "native") && !g_str_equal (value, "flatpak") &&
          !g_str_equal (value, "snap") && !g_str_equal (value, "pwa") &&
          !g_str_equal (value, "custom") && !g_str_equal (value, "unknown")) return FALSE;
    } else if (g_str_equal (key, "startup-wm-class")) {
      bit = 4;
    } else if (g_str_equal (key, "dbus-service")) {
      bit = 8;
      if (!g_str_equal (value, "found") && !g_str_equal (value, "missing") &&
          !g_str_equal (value, "not_applicable") && !g_str_equal (value, "unknown")) return FALSE;
    } else if (g_str_equal (key, "launcher-source")) {
      bit = 16;
    } else if (g_str_equal (key, "override-origin")) {
      bit = 32;
    } else return FALSE;
    if (seen & bit) return FALSE;
    seen |= bit;
  }
  return TRUE;
}

static void
clear_rows (AdwPreferencesGroup *group, GPtrArray *rows)
{
  for (guint i = 0; i < rows->len; i++)
    adw_preferences_group_remove (group, g_ptr_array_index (rows, i));
  g_ptr_array_set_size (rows, 0);
}

static AdwActionRow *
add_row (AdwPreferencesGroup *group, GPtrArray *rows, const char *title, const char *subtitle)
{
  AdwActionRow *row = ADW_ACTION_ROW (adw_action_row_new ());
  adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (row), FALSE);
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), title);
  adw_action_row_set_subtitle (row, subtitle);
  adw_action_row_set_subtitle_lines (row, 0);
  adw_preferences_group_add (group, GTK_WIDGET (row));
  if (rows) g_ptr_array_add (rows, row);
  return row;
}

static AdwPreferencesGroup *
group_new (GtkWidget *box, const char *title)
{
  AdwPreferencesGroup *group = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
  adw_preferences_group_set_title (group, title);
  gtk_box_append (GTK_BOX (box), GTK_WIDGET (group));
  return group;
}

static const char *
identity_title (const char *key)
{
  if (g_str_equal (key, "desktop-id")) return _("Application ID");
  if (g_str_equal (key, "kind")) return _("Application type");
  if (g_str_equal (key, "startup-wm-class")) return _("Window class");
  if (g_str_equal (key, "dbus-service")) return _("Application activation");
  if (g_str_equal (key, "launcher-source")) return _("Launcher source");
  if (g_str_equal (key, "override-origin")) return _("Override origin");
  return key;
}

static const char *
identity_value (const char *key, const char *value)
{
  if (!*value) return _("Not reported");
  if (g_str_equal (key, "kind")) {
    if (g_str_equal (value, "native")) return _("Native application");
    if (g_str_equal (value, "flatpak")) return _("Flatpak");
    if (g_str_equal (value, "snap")) return _("Snap");
    if (g_str_equal (value, "pwa")) return _("Web application");
    if (g_str_equal (value, "custom")) return _("Custom launcher");
    if (g_str_equal (value, "unknown")) return _("Unknown");
  }
  if (g_str_equal (key, "dbus-service")) {
    if (g_str_equal (value, "found")) return _("Activation service found");
    if (g_str_equal (value, "missing")) return _("Activation service missing");
    if (g_str_equal (value, "not_applicable")) return _("Not used by this application");
    if (g_str_equal (value, "unknown")) return _("Unknown");
  }
  return value;
}

static const char *
advisory_title (const char *code)
{
  if (g_str_equal (code, "low-resolution")) return _("Low resolution");
  if (g_str_equal (code, "non-square")) return _("Non-square artwork");
  if (g_str_equal (code, "excessive-padding")) return _("Large transparent border");
  if (g_str_equal (code, "opaque-background")) return _("Opaque background");
  return _("Artwork note");
}

static void
compare_changed (NorviIconInfo *self)
{
  guint selected = adw_combo_row_get_selected (self->compare);
  if (self->updating) return;
  if (self->has_draft && selected == 0) { g_signal_emit (self, signals[DRAFT_SELECTED], 0); return; }
  if (self->has_draft && selected != GTK_INVALID_LIST_POSITION) selected--;
  if (selected < self->assets->len) g_signal_emit (self, signals[ASSET_SELECTED], 0, g_ptr_array_index (self->assets, selected));
}

static void
rebuild_comparison (NorviIconInfo *self)
{
  g_autoptr(GtkStringList) choices = gtk_string_list_new (NULL);
  self->updating = TRUE;
  if (self->has_draft) gtk_string_list_append (choices, _("Selected artwork"));
  for (guint i = 0; i < self->asset_labels->len; i++) gtk_string_list_append (choices, g_ptr_array_index (self->asset_labels, i));
  if (!self->has_draft && !self->assets->len) gtk_string_list_append (choices, _("No preview available"));
  adw_combo_row_set_model (self->compare, G_LIST_MODEL (choices)); adw_combo_row_set_selected (self->compare, 0);
  gtk_widget_set_sensitive (GTK_WIDGET (self->compare), self->has_draft || self->assets->len > 0);
  self->updating = FALSE;
}

void
norvi_icon_info_select_draft (NorviIconInfo *self)
{
  if (!self->has_draft) return;
  self->updating = TRUE; adw_combo_row_set_selected (self->compare, 0); self->updating = FALSE;
}

gboolean
norvi_icon_info_select_application_artwork (NorviIconInfo *self, const char *kind)
{
  const char *label = g_str_equal (kind, "current") ? _("Current icon") : g_str_equal (kind, "original") ? _("Original icon") :
                      g_str_equal (kind, "managed") ? _("Managed icon") : NULL;
  if (!label) return FALSE;
  GListModel *model = adw_combo_row_get_model (self->compare);
  for (guint i = 0; model && i < g_list_model_get_n_items (model); i++) {
    g_autoptr(GtkStringObject) item = g_list_model_get_item (model, i);
    if (i >= (self->has_draft ? 1u : 0u) && i < self->assets->len + (self->has_draft ? 1u : 0u) && !g_strcmp0 (gtk_string_object_get_string (item), label)) { adw_combo_row_set_selected (self->compare, i); return TRUE; }
  }
  return FALSE;
}

void
norvi_icon_info_clear_application (NorviIconInfo *self)
{
  g_return_if_fail (NORVI_IS_ICON_INFO (self));
  self->updating = TRUE;
  clear_rows (self->identity, self->identity_rows);
  clear_rows (self->issues, self->issue_rows);
  g_ptr_array_set_size (self->assets, 0); g_ptr_array_set_size (self->asset_labels, 0);
  adw_combo_row_set_model (self->compare, NULL);
  gtk_widget_set_visible (self->details, FALSE);
  gtk_widget_set_visible (GTK_WIDGET (self->comparison), FALSE);
  self->updating = FALSE;
}

void
norvi_icon_info_clear_prepared (NorviIconInfo *self)
{
  g_return_if_fail (NORVI_IS_ICON_INFO (self));
  clear_rows (self->prepared, self->advisory_rows);
  adw_action_row_set_subtitle (self->dimensions, "");
  gtk_widget_set_visible (GTK_WIDGET (self->prepared), FALSE);
  self->has_draft = FALSE;
  if (adw_combo_row_get_model (self->compare)) rebuild_comparison (self);
}

gboolean
norvi_icon_info_set_application (NorviIconInfo *self, GVariant *properties)
{
  g_autoptr(GVariant) identity = NULL, issues = NULL;
  const char *visibility, *reason, *paths[3];
  const char *labels[] = { N_("Current icon"), N_("Original icon"), N_("Managed icon") };
  const char *keys[] = { "CurrentIcon", "OriginalIcon", "ManagedIcon" };
  GVariantIter iter;
  const char *code, *severity, *message;
  g_return_val_if_fail (NORVI_IS_ICON_INFO (self), FALSE);
  if (!valid_properties (properties)) goto invalid;
  visibility = string_property (properties, "Visibility", G_VARIANT_TYPE_STRING, 64);
  reason = string_property (properties, "VisibilityReason", G_VARIANT_TYPE_STRING, 4096);
  if (!visibility || !reason || (!g_str_equal (visibility, "visible") &&
      !g_str_equal (visibility, "hidden"))) goto invalid;
  identity = g_variant_lookup_value (properties, "Identity", G_VARIANT_TYPE ("a(ss)"));
  issues = g_variant_lookup_value (properties, "Issues", G_VARIANT_TYPE ("a(sss)"));
  if (!valid_identity (identity) || !issues || g_variant_n_children (issues) > 64) goto invalid;
  g_variant_iter_init (&iter, issues);
  while (g_variant_iter_next (&iter, "(&s&s&s)", &code, &severity, &message))
    if (!bounded_text (code, 128) || !bounded_text (message, 4096) ||
        (!g_str_equal (severity, "info") && !g_str_equal (severity, "warning") &&
         !g_str_equal (severity, "error"))) goto invalid;
  for (guint i = 0; i < 3; i++) {
    paths[i] = string_property (properties, keys[i], G_VARIANT_TYPE_OBJECT_PATH, 1024);
    if (!paths[i] || !g_variant_is_object_path (paths[i])) goto invalid;
  }

  norvi_icon_info_clear_application (self);
  self->updating = TRUE;
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->visibility_row),
      g_str_equal (visibility, "visible") ? _("Visible on this desktop") : _("Hidden on this desktop"));
  adw_action_row_set_subtitle (self->visibility_row, reason);
  g_variant_iter_init (&iter, identity);
  while (g_variant_iter_next (&iter, "(&s&s)", &code, &message))
    add_row (self->identity, self->identity_rows, identity_title (code), identity_value (code, message));
  adw_preferences_group_set_description (self->identity,
      g_variant_n_children (identity) ? NULL : _("No identity details reported"));
  g_variant_iter_init (&iter, issues);
  while (g_variant_iter_next (&iter, "(&s&s&s)", &code, &severity, &message))
    add_row (self->issues, self->issue_rows,
        g_str_equal (severity, "error") ? _("Error") :
        g_str_equal (severity, "warning") ? _("Warning") : _("Note"), message);
  adw_preferences_group_set_description (self->issues,
      g_variant_n_children (issues) ? NULL : _("No application issues reported"));
  for (guint i = 0; i < 3; i++)
    if (!g_str_equal (paths[i], "/")) {
      g_ptr_array_add (self->asset_labels, g_strdup (_(labels[i])));
      g_ptr_array_add (self->assets, g_strdup (paths[i]));
    }
  rebuild_comparison (self);
  gtk_widget_set_visible (self->details, TRUE);
  gtk_widget_set_visible (GTK_WIDGET (self->comparison), TRUE);
  self->updating = FALSE;
  compare_changed (self);
  return TRUE;
invalid:
  norvi_icon_info_clear_application (self);
  return FALSE;
}

gboolean
norvi_icon_info_set_prepared (NorviIconInfo *self, GVariant *properties)
{
  g_autoptr(GVariant) advisories = NULL;
  g_autofree char *dimensions = NULL;
  GVariantIter iter;
  const char *code, *message;
  guint width, height;
  g_return_val_if_fail (NORVI_IS_ICON_INFO (self), FALSE);
  if (!valid_properties (properties) ||
      !g_variant_lookup (properties, "SourceWidth", "u", &width) ||
      !g_variant_lookup (properties, "SourceHeight", "u", &height) ||
      !width || !height || width > 16384 || height > 16384 ||
      (guint64) width * height > 100000000) goto invalid;
  advisories = g_variant_lookup_value (properties, "Advisories", G_VARIANT_TYPE ("a(ss)"));
  if (!valid_pairs (advisories, 64)) goto invalid;
  norvi_icon_info_clear_prepared (self);
  dimensions = g_strdup_printf (_("%u × %u pixels"), width, height);
  adw_action_row_set_subtitle (self->dimensions, dimensions);
  g_variant_iter_init (&iter, advisories);
  while (g_variant_iter_next (&iter, "(&s&s)", &code, &message))
    add_row (self->prepared, self->advisory_rows, advisory_title (code), message);
  gtk_widget_set_visible (GTK_WIDGET (self->prepared), TRUE);
  self->has_draft = TRUE; rebuild_comparison (self);
  norvi_icon_info_select_draft (self);
  return TRUE;
invalid:
  norvi_icon_info_clear_prepared (self);
  return FALSE;
}

GtkWidget *
norvi_icon_info_get_details (NorviIconInfo *self)
{
  g_return_val_if_fail (NORVI_IS_ICON_INFO (self), NULL);
  return self->details;
}

GtkWidget *
norvi_icon_info_get_artwork_notes (NorviIconInfo *self)
{
  g_return_val_if_fail (NORVI_IS_ICON_INFO (self), NULL);
  return self->artwork_notes;
}

static void
norvi_icon_info_dispose (GObject *object)
{
  NorviIconInfo *self = NORVI_ICON_INFO (object);
  g_clear_object (&self->details);
  g_clear_object (&self->artwork_notes);
  g_clear_pointer (&self->identity_rows, g_ptr_array_unref);
  g_clear_pointer (&self->issue_rows, g_ptr_array_unref);
  g_clear_pointer (&self->advisory_rows, g_ptr_array_unref);
  g_clear_pointer (&self->assets, g_ptr_array_unref);
  g_clear_pointer (&self->asset_labels, g_ptr_array_unref);
  G_OBJECT_CLASS (norvi_icon_info_parent_class)->dispose (object);
}

static void
norvi_icon_info_class_init (NorviIconInfoClass *klass)
{
  G_OBJECT_CLASS (klass)->dispose = norvi_icon_info_dispose;
  signals[ASSET_SELECTED] = g_signal_new ("asset-selected", G_TYPE_FROM_CLASS (klass),
      G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
  signals[DRAFT_SELECTED] = g_signal_new ("draft-selected", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
norvi_icon_info_init (NorviIconInfo *self)
{
  self->details = g_object_ref_sink (gtk_box_new (GTK_ORIENTATION_VERTICAL, 18));
  self->artwork_notes = g_object_ref_sink (gtk_box_new (GTK_ORIENTATION_VERTICAL, 18));
  self->identity_rows = g_ptr_array_new ();
  self->issue_rows = g_ptr_array_new ();
  self->advisory_rows = g_ptr_array_new ();
  self->assets = g_ptr_array_new_with_free_func (g_free);
  self->asset_labels = g_ptr_array_new_with_free_func (g_free);
  self->visibility = group_new (self->details, _("Desktop visibility"));
  self->visibility_row = add_row (self->visibility, NULL, _("Visibility"), "");
  self->identity = group_new (self->details, _("Application identity"));
  self->issues = group_new (self->details, _("Application checks"));
  self->comparison = group_new (self->artwork_notes, _("Compare application icons"));
  self->compare = ADW_COMBO_ROW (adw_combo_row_new ());
  adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (self->compare), FALSE);
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->compare), _("Preview artwork"));
  adw_preferences_group_add (self->comparison, GTK_WIDGET (self->compare));
  g_signal_connect_object (self->compare, "notify::selected", G_CALLBACK (compare_changed), self, G_CONNECT_SWAPPED);
  self->prepared = group_new (self->artwork_notes, _("Selected artwork"));
  self->dimensions = add_row (self->prepared, NULL, _("Source dimensions"), "");
  norvi_icon_info_clear_application (self);
  norvi_icon_info_clear_prepared (self);
}

NorviIconInfo *
norvi_icon_info_new (void)
{
  return g_object_new (NORVI_TYPE_ICON_INFO, NULL);
}
