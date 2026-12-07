/* SPDX-License-Identifier: GPL-2.0-or-later */

#include <adwaita.h>
#include <glib/gi18n.h>

#define SERVICE "tech.norvi.AccentLighting1"
#define OBJECT_PATH "/tech/norvi/AccentLighting1"
#define SNAPSHOT_TYPE "(ububba(ssub)s)"

typedef struct
{
  GDBusProxy *proxy;
  GCancellable *cancellable;
  GHashTable *devices;
  AdwSwitchRow *enabled;
  AdwSpinRow *brightness;
  AdwExpanderRow *settings;
  AdwActionRow *scan_row;
  GtkWidget *scan;
  guint revision;
  gboolean ready;
  gboolean available;
  gboolean scanning;
  gboolean busy;
  gboolean updating;
} Lighting;

static Lighting *
get_lighting (GtkWidget *group)
{
  return g_object_get_data (G_OBJECT (group), "norvi-lighting");
}

static void
lighting_free (Lighting *self)
{
  g_cancellable_cancel (self->cancellable);
  g_clear_object (&self->cancellable);
  g_clear_object (&self->proxy);
  g_hash_table_unref (self->devices);
  g_free (self);
}

static GWeakRef *
weak_group (GtkWidget *group)
{
  GWeakRef *ref = g_new0 (GWeakRef, 1);
  g_weak_ref_init (ref, group);
  return ref;
}

static GtkWidget *
take_group (GWeakRef *ref)
{
  GtkWidget *group = g_weak_ref_get (ref);
  g_weak_ref_clear (ref);
  g_free (ref);
  return group;
}

static void lighting_write (GObject *row, GParamSpec *property, GtkWidget *group);

static const char *
device_type (const char *kind)
{
  if (g_ascii_strcasecmp (kind, "DRAM") == 0)
    return _("Memory");
  if (g_ascii_strcasecmp (kind, "GPU") == 0)
    return _("Graphics card");
  if (g_ascii_strcasecmp (kind, "Motherboard") == 0)
    return _("Motherboard");
  if (g_ascii_strcasecmp (kind, "Cooler") == 0)
    return _("Cooler");
  if (g_ascii_strcasecmp (kind, "Keyboard") == 0)
    return _("Keyboard");
  if (g_ascii_strcasecmp (kind, "Mouse") == 0)
    return _("Mouse");
  return NULL;
}

static void
update_sensitivity (Lighting *self)
{
  gboolean can_edit = self->ready && self->available && !self->busy;
  gboolean selected = FALSE;
  GHashTableIter iter;
  gpointer row;

  g_hash_table_iter_init (&iter, self->devices);
  while (g_hash_table_iter_next (&iter, NULL, &row))
    {
      selected |= adw_switch_row_get_active (ADW_SWITCH_ROW (row));
      gtk_widget_set_sensitive (GTK_WIDGET (row), can_edit);
    }

  gtk_widget_set_sensitive (GTK_WIDGET (self->enabled),
                            can_edit && (selected || adw_switch_row_get_active (self->enabled)));
  gtk_widget_set_sensitive (GTK_WIDGET (self->brightness), can_edit && selected);
  gtk_widget_set_sensitive (GTK_WIDGET (self->scan), can_edit && !self->scanning);
}

static const char *
state_description (gboolean available,
                   const char *status)
{
  if (!available)
    return _("Install a lighting driver such as OpenRGB or ckb-next.");
  if (g_str_equal (status, "no-devices"))
    return _("No compatible lighting found.");
  if (g_str_equal (status, "scan-failed"))
    return _("Couldn’t find lighting devices. Try searching again.");
  if (g_str_equal (status, "device-unavailable"))
    return _("Some selected lighting devices are unavailable.");
  if (g_str_equal (status, "apply-failed"))
    return _("Couldn’t update the lighting. Check the device connection.");
  return NULL;
}

static void
show_snapshot (GtkWidget *group,
               GVariant  *value)
{
  Lighting *self = get_lighting (group);
  g_autoptr(GVariant) devices = NULL;
  g_autoptr(GHashTable) seen = NULL;
  GVariantIter iter;
  GHashTableIter rows;
  gpointer row_key;
  gpointer row_value;
  gboolean enabled;
  const char *status;
  const char *name;
  const char *kind;
  guint count;
  guint brightness;
  guint selected = 0;
  gboolean active;

  if (!g_variant_is_of_type (value, G_VARIANT_TYPE (SNAPSHOT_TYPE)))
    return;

  self->updating = TRUE;
  self->ready = TRUE;
  g_variant_get (value, "(ububb@a(ssub)&s)", &self->revision, &enabled, &brightness,
                 &self->available, &self->scanning, &devices, &status);

  adw_switch_row_set_active (self->enabled, enabled);
  adw_spin_row_set_value (self->brightness, brightness);

  seen = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  g_variant_iter_init (&iter, devices);
  while (g_variant_iter_loop (&iter, "(&s&sub)", &name, &kind, &count, &active))
    {
      GtkWidget *row = g_hash_table_lookup (self->devices, name);
      const char *type = device_type (kind);
      g_autofree char *multiple = NULL;

      if (!row)
        {
          row = adw_switch_row_new ();
          adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), name);
          adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (row), FALSE);
          adw_expander_row_add_row (self->settings, row);
          g_hash_table_insert (self->devices, g_strdup (name), row);
          g_signal_connect (row, "notify::active", G_CALLBACK (lighting_write), group);
        }

      if (count > 1)
        multiple = g_strdup_printf (ngettext ("%u matching device", "%u matching devices", count), count);
      adw_action_row_set_subtitle (ADW_ACTION_ROW (row), multiple ? multiple : (type ? type : ""));
      adw_switch_row_set_active (ADW_SWITCH_ROW (row), active);
      g_hash_table_add (seen, g_strdup (name));
      selected += active;
    }

  g_hash_table_iter_init (&rows, self->devices);
  while (g_hash_table_iter_next (&rows, &row_key, &row_value))
    if (!g_hash_table_contains (seen, row_key))
      {
        adw_expander_row_remove (self->settings, GTK_WIDGET (row_value));
        g_hash_table_iter_remove (&rows);
      }

  g_autofree char *selection = g_strdup_printf (ngettext ("%u selected", "%u selected", selected), selected);
  adw_expander_row_set_subtitle (self->settings, selected ? selection : _("Choose lighting devices"));
  adw_action_row_set_subtitle (self->scan_row, self->scanning ? _("Searching for lighting…") : "");
  adw_preferences_group_set_description (ADW_PREFERENCES_GROUP (group),
                                         state_description (self->available, status));
  self->updating = FALSE;
  update_sensitivity (self);
}

static void lighting_call (GtkWidget *group, const char *method, GVariant *arguments);

static void
call_finished (GObject      *source,
               GAsyncResult *result,
               gpointer      data)
{
  g_autoptr(GtkWidget) group = take_group (data);
  g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) value = g_dbus_proxy_call_finish (G_DBUS_PROXY (source), result, &error);
  Lighting *self;
  gboolean was_ready;

  if (!group)
    return;

  self = get_lighting (group);
  was_ready = self->ready;
  self->busy = FALSE;
  if (value && g_variant_is_of_type (value, G_VARIANT_TYPE (SNAPSHOT_TYPE)))
    {
      show_snapshot (group, value);
      return;
    }

  self->ready = FALSE;
  adw_preferences_group_set_description (ADW_PREFERENCES_GROUP (group),
                                         _("Hardware lighting is unavailable."));
  update_sensitivity (self);
  if (was_ready)
    lighting_call (group, "GetState", NULL);
}

static void
lighting_call (GtkWidget  *group,
               const char *method,
               GVariant   *arguments)
{
  Lighting *self = get_lighting (group);

  self->busy = TRUE;
  update_sensitivity (self);
  g_dbus_proxy_call (self->proxy, method, arguments, G_DBUS_CALL_FLAGS_NONE, 5500,
                     self->cancellable, call_finished, weak_group (group));
}

static void
lighting_write (GObject    *row,
                GParamSpec *property,
                GtkWidget  *group)
{
  Lighting *self = get_lighting (group);
  GVariantBuilder selected;
  GHashTableIter iter;
  gpointer name;
  gpointer device;
  guint count = 0;

  (void) row;
  (void) property;

  if (self->updating || self->busy || !self->ready)
    return;

  g_variant_builder_init (&selected, G_VARIANT_TYPE ("as"));
  g_hash_table_iter_init (&iter, self->devices);
  while (g_hash_table_iter_next (&iter, &name, &device))
    if (adw_switch_row_get_active (ADW_SWITCH_ROW (device)))
      {
        g_variant_builder_add (&selected, "s", (const char *) name);
        count++;
      }

  lighting_call (group, "Configure",
                 g_variant_new ("(ubuas)", self->revision,
                                count > 0 && adw_switch_row_get_active (self->enabled),
                                (guint) adw_spin_row_get_value (self->brightness), &selected));
}

static void
scan_clicked (GtkButton *button,
              GtkWidget *group)
{
  (void) button;
  lighting_call (group, "Scan", NULL);
}

static void
bus_signal (GDBusProxy *proxy,
            const char *sender,
            const char *signal,
            GVariant   *parameters,
            GtkWidget  *group)
{
  (void) proxy;
  (void) sender;
  if (g_str_equal (signal, "Changed"))
    show_snapshot (group, parameters);
}

static void
owner_changed (GDBusProxy *proxy,
               GParamSpec *property,
               GtkWidget  *group)
{
  Lighting *self = get_lighting (group);
  g_autofree char *owner = g_dbus_proxy_get_name_owner (proxy);

  (void) property;
  if (owner && !self->busy)
    lighting_call (group, "GetState", NULL);
  else if (!owner)
    {
      self->ready = FALSE;
      adw_preferences_group_set_description (ADW_PREFERENCES_GROUP (group),
                                             _("Hardware lighting is unavailable."));
      update_sensitivity (self);
    }
}

static void
proxy_ready (GObject      *source,
             GAsyncResult *result,
             gpointer      data)
{
  g_autoptr(GtkWidget) group = take_group (data);
  g_autoptr(GDBusProxy) proxy = g_dbus_proxy_new_for_bus_finish (result, NULL);
  Lighting *self;

  (void) source;
  if (!group)
    return;
  if (!proxy)
    {
      adw_preferences_group_set_description (ADW_PREFERENCES_GROUP (group),
                                             _("Hardware lighting is unavailable."));
      return;
    }

  self = get_lighting (group);
  self->proxy = g_steal_pointer (&proxy);
  g_signal_connect_object (self->proxy, "g-signal", G_CALLBACK (bus_signal), group, 0);
  g_signal_connect_object (self->proxy, "notify::g-name-owner", G_CALLBACK (owner_changed), group, 0);
  lighting_call (group, "GetState", NULL);
}

GtkWidget *
norvi_lighting_new (void)
{
  GtkWidget *group = adw_preferences_group_new ();
  Lighting *self = g_new0 (Lighting, 1);
  GtkWidget *unit;

  self->cancellable = g_cancellable_new ();
  self->devices = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  g_object_set_data_full (G_OBJECT (group), "norvi-lighting", self, (GDestroyNotify) lighting_free);
  adw_preferences_group_set_title (ADW_PREFERENCES_GROUP (group), _("Hardware Lighting"));
  adw_preferences_group_set_description (ADW_PREFERENCES_GROUP (group), _("Checking lighting support…"));

  self->enabled = ADW_SWITCH_ROW (adw_switch_row_new ());
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->enabled), _("Match accent color"));
  adw_preferences_group_add (ADW_PREFERENCES_GROUP (group), GTK_WIDGET (self->enabled));
  g_signal_connect (self->enabled, "notify::active", G_CALLBACK (lighting_write), group);

  self->settings = ADW_EXPANDER_ROW (adw_expander_row_new ());
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->settings), _("Device settings"));
  adw_preferences_group_add (ADW_PREFERENCES_GROUP (group), GTK_WIDGET (self->settings));

  self->brightness = ADW_SPIN_ROW (adw_spin_row_new_with_range (10, 100, 5));
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->brightness), _("Brightness"));
  unit = gtk_label_new ("%");
  adw_action_row_add_suffix (ADW_ACTION_ROW (self->brightness), unit);
  adw_expander_row_add_row (self->settings, GTK_WIDGET (self->brightness));
  g_signal_connect (self->brightness, "notify::value", G_CALLBACK (lighting_write), group);

  self->scan_row = ADW_ACTION_ROW (adw_action_row_new ());
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->scan_row), _("Find devices"));
  self->scan = gtk_button_new_from_icon_name ("view-refresh-symbolic");
  gtk_widget_set_valign (self->scan, GTK_ALIGN_CENTER);
  gtk_widget_add_css_class (self->scan, "flat");
  gtk_widget_set_tooltip_text (self->scan, _("Find lighting devices"));
  adw_action_row_add_suffix (self->scan_row, self->scan);
  adw_action_row_set_activatable_widget (self->scan_row, self->scan);
  adw_expander_row_add_row (self->settings, GTK_WIDGET (self->scan_row));
  g_signal_connect (self->scan, "clicked", G_CALLBACK (scan_clicked), group);

  update_sensitivity (self);
  g_dbus_proxy_new_for_bus (G_BUS_TYPE_SESSION,
                            G_DBUS_PROXY_FLAGS_DO_NOT_LOAD_PROPERTIES |
                            G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START_AT_CONSTRUCTION,
                            NULL, SERVICE, OBJECT_PATH, SERVICE, self->cancellable,
                            proxy_ready, weak_group (group));
  return group;
}
