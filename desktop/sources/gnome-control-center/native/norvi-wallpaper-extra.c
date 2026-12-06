/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "norvi-wallpaper-extra.h"
#include <glib/gi18n.h>
#include <stdio.h>
#include <string.h>

#define PROPERTIES "org.freedesktop.DBus.Properties"
#define CONFIG "tech.norvi.WallpaperConfiguration1"
#define HEALTH "tech.norvi.WallpaperHealth1"

struct _NorviWallpaperExtra {
  GObject parent_instance;
  NorviManagerClient *client;
  GtkWidget *display_controls, *health_page;
  AdwEntryRow *name;
  AdwComboRow *binding;
  GtkButton *save_name, *discard_name, *save_binding, *check_displays, *unpin_all;
  AdwSwitchRow *indicator;
  AdwSpinRow *quality;
  GtkButton *save_rendering, *discard_rendering, *refresh_health;
  AdwActionRow *runtime, *library, *render, *cache, *schedule, *last_rotation, *warning, *issues, *build;
  GtkLabel *display_feedback, *health_feedback;
  GPtrArray *remembered_ids;
  char *display_id, *display_name, *remembered_id, *topology, *draft_binding;
  guint epoch, config_serial, health_serial, remembered_serial, health_generation;
  guint64 revision, rendering_revision, name_revision, binding_revision, health_revision;
  gboolean can_bind, can_name, configuration_ready, model_ready, updating, rendering_dirty, name_dirty;
  gboolean health_requested, health_loading;
};
G_DEFINE_TYPE (NorviWallpaperExtra, norvi_wallpaper_extra, G_TYPE_OBJECT)

enum { OPERATION_COMPLETED, SNAPSHOT_REFRESH_REQUESTED, N_SIGNALS };
static guint signals[N_SIGNALS];

typedef struct {
  GWeakRef extra;
  guint epoch, generation, serial;
  char *kind, *path;
} Request;

static void update_controls (NorviWallpaperExtra *self);
static void refresh_configuration (NorviWallpaperExtra *self);
static void refresh_health (NorviWallpaperExtra *self);
static void maybe_refresh_health (NorviWallpaperExtra *self);
static void refresh_remembered (NorviWallpaperExtra *self);

static void
request_free (Request *request)
{
  g_weak_ref_clear (&request->extra);
  g_free (request->kind); g_free (request->path); g_free (request);
}
G_DEFINE_AUTOPTR_CLEANUP_FUNC (Request, request_free)

static Request *
request_new (NorviWallpaperExtra *self, const char *kind, guint serial)
{
  Request *request = g_new0 (Request, 1);
  g_weak_ref_init (&request->extra, self);
  request->epoch = self->epoch;
  request->generation = norvi_manager_client_generation (self->client);
  request->serial = serial; request->kind = g_strdup (kind);
  return request;
}

static NorviWallpaperExtra *
request_get (Request *request)
{
  NorviWallpaperExtra *self = g_weak_ref_get (&request->extra);
  if (!self) return NULL;
  guint serial = g_str_equal (request->kind, "config") ? self->config_serial :
                 g_str_equal (request->kind, "health") ? self->health_serial :
                 g_str_equal (request->kind, "remembered") ? self->remembered_serial : request->serial;
  if (request->epoch != self->epoch || request->serial != serial ||
      request->generation != norvi_manager_client_generation (self->client)) g_clear_object (&self);
  return self;
}

static GtkLabel *
feedback_new (void)
{
  GtkLabel *label = GTK_LABEL (gtk_label_new (NULL));
  gtk_label_set_wrap (label, TRUE); gtk_label_set_xalign (label, 0);
  gtk_widget_add_css_class (GTK_WIDGET (label), "dim-label");
  return label;
}

static void
notify (NorviWallpaperExtra *self, const char *message)
{
  gtk_label_set_text (self->display_feedback, message ? message : "");
  gtk_label_set_text (self->health_feedback, message ? message : "");
}

static AdwPreferencesGroup *
group_new (const char *title, const char *description)
{
  AdwPreferencesGroup *group = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
  adw_preferences_group_set_title (group, title);
  if (description) adw_preferences_group_set_description (group, description);
  return group;
}

static AdwActionRow *
row_new (AdwPreferencesGroup *group, const char *title, const char *subtitle, GtkWidget *suffix)
{
  AdwActionRow *row = ADW_ACTION_ROW (adw_action_row_new ());
  adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (row), FALSE);
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), title);
  adw_action_row_set_subtitle (row, subtitle ? subtitle : "");
  adw_action_row_set_subtitle_lines (row, 4);
  if (suffix) { gtk_widget_set_valign (suffix, GTK_ALIGN_CENTER); adw_action_row_add_suffix (row, suffix); }
  adw_preferences_group_add (group, GTK_WIDGET (row)); return row;
}

static GtkButton *
button_new (NorviWallpaperExtra *self, const char *label, GCallback callback)
{
  GtkButton *button = GTK_BUTTON (gtk_button_new_with_label (label));
  g_signal_connect_object (button, "clicked", callback, self, 0); return button;
}

static gboolean
can_operate (NorviWallpaperExtra *self, const char *capability)
{
  return norvi_manager_client_has (self->client, capability) &&
         norvi_manager_client_has (self->client, "operations.v1") &&
         !norvi_manager_client_busy (self->client);
}

static void
operation_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data;
  g_autoptr(GError) error = NULL;
  g_autoptr(NorviOperationResult) receipt = norvi_manager_client_operation_finish (NORVI_MANAGER_CLIENT (source), result, &error);
  g_autoptr(NorviWallpaperExtra) self = request_get (request);
  if (!self) return;
  if (!receipt) { notify (self, error->message); update_controls (self); return; }
  if (g_str_equal (receipt->state, "succeeded") && !receipt->partial) {
    if (g_str_equal (request->kind, "SetRendering")) self->rendering_dirty = FALSE;
    if (g_str_equal (request->kind, "SetDisplayBinding")) g_clear_pointer (&self->draft_binding, g_free);
    if (g_str_equal (request->kind, "NameDisplay")) self->name_dirty = FALSE;
  }
  const char *message = *receipt->message ? receipt->message :
      receipt->partial ? _("The service completed only part of this change. Review the current settings.") :
      g_str_equal (receipt->state, "succeeded") ? _("Changes saved") : _("The service could not complete this action.");
  notify (self, "");
  g_signal_emit (self, signals[OPERATION_COMPLETED], 0, receipt->state, receipt->code, message);
  self->health_requested = FALSE;
  norvi_wallpaper_extra_refresh (self);
  g_signal_emit (self, signals[SNAPSHOT_REFRESH_REQUESTED], 0);
  update_controls (self);
}

static void
operate (NorviWallpaperExtra *self, const char *method, const char *capability, GVariant *arguments)
{
  if (!can_operate (self, capability)) {
    g_variant_unref (g_variant_ref_sink (arguments));
    notify (self, _("Wait for the service to finish or reconnect, then try again.")); return;
  }
  norvi_manager_client_operation (self->client, method, arguments, NULL, operation_ready, request_new (self, method, 0));
  update_controls (self);
}

static void
save_name_clicked (GtkButton *button, NorviWallpaperExtra *self)
{
  (void) button;
  g_autofree char *name = g_strdup (gtk_editable_get_text (GTK_EDITABLE (self->name)));
  g_strstrip (name);
  if (!self->display_id || !self->can_name || !self->configuration_ready) return;
  if (!*name || g_utf8_strlen (name, -1) > 80 || strpbrk (name, "\n\r\t")) { notify (self, _("Enter a display name of up to 80 characters.")); return; }
  operate (self, "NameDisplay", "wallpaper.identity.v1", g_variant_new ("(ssst)", self->display_id, name, self->topology,
      self->name_dirty ? self->name_revision : self->revision));
}

static void
name_changed (GtkEditable *editable, NorviWallpaperExtra *self)
{
  (void) editable;
  if (self->updating) return;
  if (!self->name_dirty) self->name_revision = self->revision;
  self->name_dirty = TRUE; update_controls (self);
}

static void
discard_name_clicked (GtkButton *button, NorviWallpaperExtra *self)
{
  (void) button; self->name_dirty = FALSE; self->updating = TRUE;
  gtk_editable_set_text (GTK_EDITABLE (self->name), self->display_name ? self->display_name : "");
  self->updating = FALSE; self->name_revision = self->revision; update_controls (self);
}

static void
save_binding_clicked (GtkButton *button, NorviWallpaperExtra *self)
{
  (void) button;
  guint selected = adw_combo_row_get_selected (self->binding);
  if (!self->display_id || !self->can_bind || !self->configuration_ready || selected >= self->remembered_ids->len) return;
  operate (self, "SetDisplayBinding", "wallpaper.identity.v1", g_variant_new ("(ssst)", self->display_id,
      (const char *) g_ptr_array_index (self->remembered_ids, selected), self->topology,
      self->draft_binding ? self->binding_revision : self->revision));
}

static void
check_displays_clicked (GtkButton *button, NorviWallpaperExtra *self)
{
  (void) button; operate (self, "RefreshDisplays", "wallpaper.displays.v1", g_variant_new ("()"));
}

static void
unpin_all_clicked (GtkButton *button, NorviWallpaperExtra *self)
{
  (void) button;
  if (self->configuration_ready) operate (self, "UnpinAll", "wallpaper.pin.v1", g_variant_new ("(t)", self->revision));
}

static void
save_rendering_clicked (GtkButton *button, NorviWallpaperExtra *self)
{
  (void) button;
  if (self->configuration_ready) operate (self, "SetRendering", "wallpaper.rendering.v1",
      g_variant_new ("(but)", adw_switch_row_get_active (self->indicator),
      (guint) adw_spin_row_get_value (self->quality), self->rendering_revision));
}

static void
discard_rendering_clicked (GtkButton *button, NorviWallpaperExtra *self)
{
  (void) button; self->rendering_dirty = FALSE; refresh_configuration (self);
}

static void
rendering_changed (GObject *object, GParamSpec *pspec, NorviWallpaperExtra *self)
{
  (void) object; (void) pspec;
  if (!self->updating) self->rendering_dirty = TRUE;
  update_controls (self);
}

static void
binding_changed (GObject *object, GParamSpec *pspec, NorviWallpaperExtra *self)
{
  (void) object; (void) pspec;
  if (self->updating) return;
  guint selected = adw_combo_row_get_selected (self->binding);
  if (!self->draft_binding) self->binding_revision = self->revision;
  g_clear_pointer (&self->draft_binding, g_free);
  if (selected < self->remembered_ids->len)
    self->draft_binding = g_strdup (g_ptr_array_index (self->remembered_ids, selected));
}

static void
refresh_health_clicked (GtkButton *button, NorviWallpaperExtra *self)
{
  (void) button; refresh_health (self);
}

static gboolean
get_string (GVariant *props, const char *key, const char **value, gsize limit)
{
  return g_variant_lookup (props, key, "&s", value) && strlen (*value) <= limit;
}

static void
config_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = norvi_manager_client_call_finish (NORVI_MANAGER_CLIENT (source), result, NULL, &error);
  g_autoptr(NorviWallpaperExtra) self = request_get (request);
  if (!self) return;
  if (!reply) { notify (self, error->message); return; }
  g_autoptr(GVariant) props = g_variant_get_child_value (reply, 0);
  gboolean indicator; guint quality; guint64 revision;
  if (g_variant_n_children (props) > 16 || !g_variant_lookup (props, "Revision", "t", &revision) ||
      !g_variant_lookup (props, "ShowIndicator", "b", &indicator) ||
      !g_variant_lookup (props, "JpegQuality", "u", &quality) || quality < 60 || quality > 100) {
    notify (self, _("The service returned invalid rendering settings.")); return;
  }
  self->updating = TRUE;
  if (!self->rendering_dirty) {
    adw_switch_row_set_active (self->indicator, indicator); adw_spin_row_set_value (self->quality, quality);
    self->rendering_revision = revision;
  }
  self->revision = revision; self->configuration_ready = TRUE; self->updating = FALSE; update_controls (self);
}

static void
configuration_path_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = norvi_manager_client_call_finish (NORVI_MANAGER_CLIENT (source), result, NULL, &error);
  g_autoptr(NorviWallpaperExtra) self = request_get (request);
  if (!self) return;
  if (!reply) { notify (self, error->message); return; }
  const char *path; g_variant_get (reply, "(&o)", &path);
  if (strlen (path) > 512 || g_str_equal (path, "/")) { notify (self, _("Rendering settings are unavailable.")); return; }
  norvi_manager_client_call (self->client, path, PROPERTIES, "GetAll", g_variant_new ("(s)", CONFIG),
      G_VARIANT_TYPE ("(a{sv})"), NULL, config_ready, g_steal_pointer (&request));
}

static void
refresh_configuration (NorviWallpaperExtra *self)
{
  self->configuration_ready = FALSE; self->config_serial++;
  if (norvi_manager_client_has (self->client, "wallpaper.configuration.v1"))
    norvi_manager_client_call (self->client, norvi_manager_client_root (self->client),
      norvi_manager_client_interface (self->client), "GetConfiguration", NULL, G_VARIANT_TYPE ("(o)"), NULL,
      configuration_path_ready, request_new (self, "config", self->config_serial));
  update_controls (self);
}

static void
remembered_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = norvi_manager_client_call_finish (NORVI_MANAGER_CLIENT (source), result, NULL, &error);
  g_autoptr(NorviWallpaperExtra) self = request_get (request);
  if (!self) return;
  if (!reply) { notify (self, error->message); return; }
  g_autoptr(GVariant) records = g_variant_get_child_value (reply, 0);
  if (g_variant_n_children (records) > 256) { notify (self, _("The saved display list exceeds its limit.")); return; }
  g_autoptr(GtkStringList) names = gtk_string_list_new (NULL);
  g_autoptr(GPtrArray) ids = g_ptr_array_new_with_free_func (g_free);
  gtk_string_list_append (names, _("This layout only")); g_ptr_array_add (ids, g_strdup (""));
  GVariantIter iter; const char *id, *name; guint selected = 0;
  g_variant_iter_init (&iter, records);
  while (g_variant_iter_next (&iter, "(&s&s)", &id, &name)) {
    if (!*id || strlen (id) > 512 || strlen (name) > 512) { notify (self, _("The service returned an invalid saved display.")); return; }
    for (guint i = 1; i < ids->len; i++) if (g_str_equal (g_ptr_array_index (ids, i), id)) {
      notify (self, _("The service returned duplicate saved displays.")); return;
    }
    if (!g_strcmp0 (id, self->draft_binding ? self->draft_binding : self->remembered_id)) selected = ids->len;
    gtk_string_list_append (names, *name ? name : _("Remembered display")); g_ptr_array_add (ids, g_strdup (id));
  }
  self->updating = TRUE;
  g_clear_pointer (&self->remembered_ids, g_ptr_array_unref); self->remembered_ids = g_steal_pointer (&ids);
  adw_combo_row_set_model (self->binding, G_LIST_MODEL (names)); adw_combo_row_set_selected (self->binding, selected);
  self->updating = FALSE; update_controls (self);
}

static void
refresh_remembered (NorviWallpaperExtra *self)
{
  self->remembered_serial++;
  if (norvi_manager_client_has (self->client, "wallpaper.identity.v1"))
    norvi_manager_client_call (self->client, norvi_manager_client_root (self->client),
      norvi_manager_client_interface (self->client), "GetRememberedDisplays", NULL,
      G_VARIANT_TYPE ("(a(ss))"), NULL, remembered_ready, request_new (self, "remembered", self->remembered_serial));
}

static char *
format_time (gint64 milliseconds)
{
  if (milliseconds <= 0) return g_strdup (_("No report"));
  g_autoptr(GDateTime) date = g_date_time_new_from_unix_local (milliseconds / 1000);
  return date ? g_date_time_format (date, "%c") : g_strdup (_("Unavailable"));
}

static gboolean
known_value (const char *value, const char * const *known)
{
  for (guint i = 0; known[i]; i++) if (g_str_equal (value, known[i])) return TRUE;
  return FALSE;
}

static void
health_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = norvi_manager_client_call_finish (NORVI_MANAGER_CLIENT (source), result, NULL, &error);
  g_autoptr(NorviWallpaperExtra) self = request_get (request);
  if (!self) return;
  self->health_loading = FALSE; update_controls (self);
  if (!reply) { gtk_label_set_text (self->health_feedback, error->message); return; }
  g_autoptr(GVariant) props = g_variant_get_child_value (reply, 0);
  const char *extension, *library, *version, *revision, *warning_code, *warning, *session;
  gboolean available, current; guint api; guint64 bytes;
  gint64 observed, rendered, next, last, success; guint width, height;
  static const char * const extensions[] = {"active","disabled","error","incompatible","uninstalled","starting","unavailable",NULL};
  static const char * const libraries[] = {"unconfigured","awaiting-index","indexing","ready","degraded","error",NULL};
  g_autoptr(GVariant) issues = g_variant_lookup_value (props, "AssignmentIssues", G_VARIANT_TYPE ("a(sss)"));
  if (g_variant_n_children (props) > 24 || !g_variant_lookup (props, "ObservedAtMs", "x", &observed) || observed <= 0 ||
      !g_variant_lookup (props, "RuntimeAvailable", "b", &available) || !g_variant_lookup (props, "RuntimeApiVersion", "u", &api) ||
      !get_string (props, "ExtensionState", &extension, 64) || !known_value (extension, extensions) ||
      !get_string (props, "LibraryState", &library, 64) || !known_value (library, libraries) ||
      !get_string (props, "BuildVersion", &version, 128) || !get_string (props, "SourceRevision", &revision, 128) ||
      (available && api < 2) || !get_string (props, "LastRenderSession", &session, 128) ||
      !g_variant_lookup (props, "LastRenderAtMs", "x", &rendered) || rendered < 0 ||
      !g_variant_lookup (props, "LastRenderIsCurrentSession", "b", &current) || (current && (!available || !rendered)) ||
      !g_variant_lookup (props, "LastCompositeSize", "(uu)", &width, &height) ||
      !g_variant_lookup (props, "CacheBytes", "t", &bytes) || !g_variant_lookup (props, "NextRotationAtMs", "x", &next) || next < 0 ||
      !g_variant_lookup (props, "LastRotationAtMs", "x", &last) || last < 0 ||
      !g_variant_lookup (props, "LastRotationSuccessAtMs", "x", &success) || success < 0 ||
      !get_string (props, "LastWarningCode", &warning_code, 128) || !get_string (props, "LastWarningMessage", &warning, 4096) ||
      !issues || g_variant_n_children (issues) > 128) {
    gtk_label_set_text (self->health_feedback, _("The service returned invalid or inconsistent diagnostics.")); return;
  }
  g_autoptr(GString) issue_text = g_string_new (NULL);
  GVariantIter iter; const char *display, *code, *message;
  g_variant_iter_init (&iter, issues);
  while (g_variant_iter_next (&iter, "(&s&s&s)", &display, &code, &message)) {
    if (strlen (display) > 512 || strlen (code) > 128 || strlen (message) > 1024) {
      gtk_label_set_text (self->health_feedback, _("The service returned invalid display diagnostics.")); return;
    }
    if (issue_text->len) g_string_append_c (issue_text, '\n');
    g_string_append (issue_text, message);
  }
  g_autofree char *runtime = available ? g_strdup_printf (_("Extension: %s. Control API %u."), extension, api) :
      g_strdup_printf (_("Extension: %s. The wallpaper runtime is unavailable."), extension);
  const char *library_text = g_str_equal (library, "ready") ? _("The wallpaper library is ready.") :
      g_str_equal (library, "indexing") ? _("The wallpaper library is being indexed.") :
      g_str_equal (library, "unconfigured") ? _("Choose a wallpaper library folder.") :
      g_str_equal (library, "awaiting-index") ? _("Waiting for the wallpaper library to be indexed.") :
      g_str_equal (library, "degraded") ? _("Library monitoring needs attention.") : _("The wallpaper library needs attention.");
  g_autofree char *render_time = format_time (rendered);
  g_autofree char *render_text = rendered ? g_strdup_printf (current ? _("%s — this session") : _("%s — historical report; current rendering is unverified"), render_time) :
      g_strdup (_("No successful render has been reported."));
  g_autofree char *size = g_format_size (bytes);
  g_autofree char *cache = width && height ? g_strdup_printf (_("%s; last composite %u × %u"), size, width, height) :
      g_strdup_printf (_("%s; no composite dimensions reported"), size);
  g_autofree char *next_time = next ? format_time (next) : g_strdup (_("No change scheduled"));
  g_autofree char *last_time = format_time (last); g_autofree char *success_time = format_time (success);
  g_autofree char *rotation_text = g_strdup_printf (_("Last attempt: %s\nLast success: %s"), last_time, success_time);
  g_autofree char *build = g_strdup_printf ("%s\n%s", version, revision);
  g_autofree char *warning_text = *warning ? g_strdup (warning) : *warning_code ? g_strdup (warning_code) : g_strdup (_("No warning reported"));
  adw_action_row_set_subtitle (self->runtime, runtime); adw_action_row_set_subtitle (self->library, library_text);
  adw_action_row_set_subtitle (self->render, render_text); adw_action_row_set_subtitle (self->cache, cache);
  adw_action_row_set_subtitle (self->schedule, next_time); adw_action_row_set_subtitle (self->last_rotation, rotation_text);
  adw_action_row_set_subtitle (self->build, build); adw_action_row_set_subtitle (self->warning, warning_text);
  adw_action_row_set_subtitle (self->issues, issue_text->len ? issue_text->str : _("No assignment issues reported"));
  g_autofree char *observed_time = format_time (observed);
  g_autofree char *observed_text = g_strdup_printf (_("Checked %s"), observed_time);
  gtk_label_set_text (self->health_feedback, observed_text);
}

static void
health_path_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = norvi_manager_client_call_finish (NORVI_MANAGER_CLIENT (source), result, NULL, &error);
  g_autoptr(NorviWallpaperExtra) self = request_get (request);
  if (!self) return;
  if (!reply) {
    self->health_loading = FALSE; gtk_label_set_text (self->health_feedback, error->message); update_controls (self); return;
  }
  const char *path; g_variant_get (reply, "(&o)", &path);
  if (strlen (path) > 512 || g_str_equal (path, "/")) {
    self->health_loading = FALSE; gtk_label_set_text (self->health_feedback, _("Diagnostics are unavailable.")); update_controls (self); return;
  }
  request->path = g_strdup (path);
  norvi_manager_client_call (self->client, path, PROPERTIES, "GetAll", g_variant_new ("(s)", HEALTH),
      G_VARIANT_TYPE ("(a{sv})"), NULL, health_ready, g_steal_pointer (&request));
}

static void
health_rows_clear (NorviWallpaperExtra *self, const char *message)
{
  AdwActionRow *rows[] = {self->runtime,self->library,self->render,self->cache,self->schedule,self->last_rotation,self->warning,self->issues,self->build};
  for (guint i = 0; i < G_N_ELEMENTS (rows); i++) adw_action_row_set_subtitle (rows[i], message);
}

static void
refresh_health (NorviWallpaperExtra *self)
{
  if (!gtk_widget_get_mapped (self->health_page) ||
      !norvi_manager_client_has (self->client, "wallpaper.health.v1")) return;
  guint generation = norvi_manager_client_generation (self->client);
  guint64 revision = norvi_manager_client_revision (self->client);
  if (self->health_loading && self->health_generation == generation && self->health_revision == revision) return;
  self->health_serial++;
  self->health_generation = generation; self->health_revision = revision;
  self->health_requested = self->health_loading = TRUE;
  health_rows_clear (self, _("Not checked"));
  gtk_label_set_text (self->health_feedback, _("Checking wallpaper diagnostics…"));
  norvi_manager_client_call (self->client, norvi_manager_client_root (self->client), norvi_manager_client_interface (self->client),
      "GetHealth", NULL, G_VARIANT_TYPE ("(o)"), NULL, health_path_ready, request_new (self, "health", self->health_serial));
  update_controls (self);
}

static void
maybe_refresh_health (NorviWallpaperExtra *self)
{
  if (!self->health_requested || self->health_generation != norvi_manager_client_generation (self->client) ||
      self->health_revision != norvi_manager_client_revision (self->client)) refresh_health (self);
}

static void
health_mapped (GtkWidget *page, NorviWallpaperExtra *self)
{
  (void) page; refresh_health (self);
}

void
norvi_wallpaper_extra_refresh (NorviWallpaperExtra *self)
{
  refresh_configuration (self); refresh_remembered (self); maybe_refresh_health (self);
}

static void
update_controls (NorviWallpaperExtra *self)
{
  if (!self->client) return;
  gboolean identity = self->model_ready && self->display_id && self->topology && self->configuration_ready && can_operate (self, "wallpaper.identity.v1");
  gtk_widget_set_sensitive (GTK_WIDGET (self->name), identity && self->can_name);
  gtk_widget_set_sensitive (GTK_WIDGET (self->save_name), identity && self->can_name);
  gtk_widget_set_sensitive (GTK_WIDGET (self->discard_name), identity && self->can_name && self->name_dirty);
  gtk_widget_set_sensitive (GTK_WIDGET (self->binding), identity && self->can_bind);
  gtk_widget_set_sensitive (GTK_WIDGET (self->save_binding), identity && self->can_bind && self->remembered_ids->len > 0);
  gtk_widget_set_sensitive (GTK_WIDGET (self->check_displays), can_operate (self, "wallpaper.displays.v1"));
  gtk_widget_set_sensitive (GTK_WIDGET (self->unpin_all), self->configuration_ready && can_operate (self, "wallpaper.pin.v1"));
  gboolean rendering = self->configuration_ready && can_operate (self, "wallpaper.rendering.v1");
  gtk_widget_set_sensitive (GTK_WIDGET (self->indicator), rendering); gtk_widget_set_sensitive (GTK_WIDGET (self->quality), rendering);
  gtk_widget_set_sensitive (GTK_WIDGET (self->save_rendering), rendering);
  gtk_widget_set_sensitive (GTK_WIDGET (self->discard_rendering), rendering && self->rendering_dirty);
  gtk_widget_set_sensitive (GTK_WIDGET (self->refresh_health), !self->health_loading && norvi_manager_client_has (self->client, "wallpaper.health.v1"));
}

static void
client_changed (NorviManagerClient *client, NorviWallpaperExtra *self)
{
  (void) client; maybe_refresh_health (self); update_controls (self);
}

void
norvi_wallpaper_extra_set_display (NorviWallpaperExtra *self, const char *id, const char *name,
                                    const char *remembered_id, gboolean can_bind, gboolean can_name, const char *topology)
{
  gboolean changed = g_strcmp0 (id, self->display_id) != 0;
  g_free (self->display_id); self->display_id = g_strdup (id);
  g_free (self->display_name); self->display_name = g_strdup (name);
  g_free (self->remembered_id); self->remembered_id = g_strdup (remembered_id);
  g_free (self->topology); self->topology = g_strdup (topology);
  self->can_bind = can_bind; self->can_name = can_name;
  if (changed) { self->name_dirty = FALSE; g_clear_pointer (&self->draft_binding, g_free); }
  if (!self->name_dirty) {
    self->updating = TRUE; gtk_editable_set_text (GTK_EDITABLE (self->name), name ? name : ""); self->updating = FALSE;
    self->name_revision = self->revision;
  }
  refresh_remembered (self); update_controls (self);
}

void
norvi_wallpaper_extra_set_model_ready (NorviWallpaperExtra *self, gboolean ready)
{
  self->model_ready = ready; update_controls (self);
}

void
norvi_wallpaper_extra_clear (NorviWallpaperExtra *self)
{
  self->epoch++; self->configuration_ready = FALSE; self->revision = self->rendering_revision = self->name_revision = 0;
  self->health_requested = self->health_loading = FALSE;
  self->rendering_dirty = self->name_dirty = FALSE;
  self->model_ready = FALSE;
  g_clear_pointer (&self->display_id, g_free); g_clear_pointer (&self->remembered_id, g_free); g_clear_pointer (&self->topology, g_free);
  g_clear_pointer (&self->display_name, g_free);
  g_clear_pointer (&self->draft_binding, g_free);
  self->can_bind = self->can_name = FALSE;
  self->updating = TRUE; gtk_editable_set_text (GTK_EDITABLE (self->name), ""); self->updating = FALSE;
  g_ptr_array_set_size (self->remembered_ids, 0);
  adw_combo_row_set_model (self->binding, NULL);
  health_rows_clear (self, _("Unavailable")); notify (self, ""); update_controls (self);
}

static void
norvi_wallpaper_extra_dispose (GObject *object)
{
  NorviWallpaperExtra *self = NORVI_WALLPAPER_EXTRA (object);
  self->epoch++; g_clear_object (&self->client);
  g_clear_object (&self->display_controls); g_clear_object (&self->health_page);
  G_OBJECT_CLASS (norvi_wallpaper_extra_parent_class)->dispose (object);
}

static void
norvi_wallpaper_extra_finalize (GObject *object)
{
  NorviWallpaperExtra *self = NORVI_WALLPAPER_EXTRA (object);
  g_free (self->display_id); g_free (self->display_name); g_free (self->remembered_id); g_free (self->topology); g_free (self->draft_binding);
  g_ptr_array_unref (self->remembered_ids); G_OBJECT_CLASS (norvi_wallpaper_extra_parent_class)->finalize (object);
}

static void
norvi_wallpaper_extra_class_init (NorviWallpaperExtraClass *klass)
{
  G_OBJECT_CLASS (klass)->dispose = norvi_wallpaper_extra_dispose;
  G_OBJECT_CLASS (klass)->finalize = norvi_wallpaper_extra_finalize;
  signals[OPERATION_COMPLETED] = g_signal_new ("operation-completed", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST,
      0, NULL, NULL, NULL, G_TYPE_NONE, 3, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
  signals[SNAPSHOT_REFRESH_REQUESTED] = g_signal_new ("snapshot-refresh-requested", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST,
      0, NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
norvi_wallpaper_extra_init (NorviWallpaperExtra *self)
{
  self->remembered_ids = g_ptr_array_new_with_free_func (g_free);
  GtkWidget *display = gtk_box_new (GTK_ORIENTATION_VERTICAL, 12);
  self->display_controls = g_object_ref_sink (display);
  AdwPreferencesGroup *group = group_new (_("Remember this display"), _("A remembered identity keeps its wallpaper when the layout changes."));
  self->name = ADW_ENTRY_ROW (adw_entry_row_new ());
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->name), _("Display name"));
  self->save_name = button_new (self, _("Save name"), G_CALLBACK (save_name_clicked));
  self->discard_name = GTK_BUTTON (gtk_button_new_from_icon_name ("edit-undo-symbolic"));
  gtk_widget_set_tooltip_text (GTK_WIDGET (self->discard_name), _("Discard name"));
  gtk_accessible_update_property (GTK_ACCESSIBLE (self->discard_name), GTK_ACCESSIBLE_PROPERTY_LABEL, _("Discard name"), -1);
  gtk_widget_set_valign (GTK_WIDGET (self->discard_name), GTK_ALIGN_CENTER);
  g_signal_connect_object (self->discard_name, "clicked", G_CALLBACK (discard_name_clicked), self, 0);
  adw_entry_row_add_suffix (self->name, GTK_WIDGET (self->discard_name));
  gtk_widget_set_valign (GTK_WIDGET (self->save_name), GTK_ALIGN_CENTER);
  adw_entry_row_add_suffix (self->name, GTK_WIDGET (self->save_name));
  g_signal_connect_object (self->name, "changed", G_CALLBACK (name_changed), self, 0);
  adw_preferences_group_add (group, GTK_WIDGET (self->name));
  self->binding = ADW_COMBO_ROW (adw_combo_row_new ());
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->binding), _("Remember as"));
  adw_preferences_group_add (group, GTK_WIDGET (self->binding));
  g_signal_connect_object (self->binding, "notify::selected", G_CALLBACK (binding_changed), self, 0);
  self->save_binding = button_new (self, _("Save mapping"), G_CALLBACK (save_binding_clicked));
  row_new (group, _("Display mapping"), _("Use a saved identity or keep changes for this layout only"), GTK_WIDGET (self->save_binding));
  gtk_box_append (GTK_BOX (display), GTK_WIDGET (group));
  group = group_new (_("Display recovery"), NULL);
  self->check_displays = button_new (self, _("Check displays"), G_CALLBACK (check_displays_clicked));
  row_new (group, _("Display detection"), _("Refresh the connected displays and their identities"), GTK_WIDGET (self->check_displays));
  self->unpin_all = button_new (self, _("Unpin all"), G_CALLBACK (unpin_all_clicked));
  row_new (group, _("Pinned displays"), _("Allow every display to follow automatic rotation"), GTK_WIDGET (self->unpin_all));
  gtk_box_append (GTK_BOX (display), GTK_WIDGET (group));
  self->display_feedback = feedback_new (); gtk_box_append (GTK_BOX (display), GTK_WIDGET (self->display_feedback));

  GtkWidget *health = gtk_box_new (GTK_ORIENTATION_VERTICAL, 16);
  self->health_page = g_object_ref_sink (health);
  group = group_new (_("Wallpaper diagnostics"), _("Check the active runtime, image library and recent wallpaper changes."));
  self->runtime = row_new (group, _("Shell extension and control API"), NULL, NULL);
  self->build = row_new (group, _("Installed build"), NULL, NULL);
  self->library = row_new (group, _("Library health"), NULL, NULL);
  self->issues = row_new (group, _("Display assignments"), NULL, NULL);
  adw_action_row_set_subtitle_lines (self->issues, 0);
  self->render = row_new (group, _("Last successful render"), NULL, NULL);
  self->cache = row_new (group, _("Composite cache"), NULL, NULL);
  self->schedule = row_new (group, _("Next automatic change"), NULL, NULL);
  self->last_rotation = row_new (group, _("Recent rotation"), NULL, NULL);
  self->warning = row_new (group, _("Last action warning"), NULL, NULL);
  adw_action_row_set_subtitle_lines (self->warning, 0);
  self->refresh_health = button_new (self, _("Refresh diagnostics"), G_CALLBACK (refresh_health_clicked));
  row_new (group, _("Diagnostic report"), _("Read the latest available information"), GTK_WIDGET (self->refresh_health));
  gtk_box_append (GTK_BOX (health), GTK_WIDGET (group));
  group = group_new (_("Rendering"), NULL);
  self->indicator = ADW_SWITCH_ROW (adw_switch_row_new ());
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->indicator), _("Show top-bar indicator"));
  adw_action_row_set_subtitle (ADW_ACTION_ROW (self->indicator), _("Keep wallpaper controls in the desktop panel"));
  adw_preferences_group_add (group, GTK_WIDGET (self->indicator));
  GtkAdjustment *adjustment = gtk_adjustment_new (90, 60, 100, 1, 5, 0);
  self->quality = ADW_SPIN_ROW (adw_spin_row_new (adjustment, 1, 0));
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->quality), _("JPEG quality"));
  adw_action_row_set_subtitle (ADW_ACTION_ROW (self->quality), _("Quality of the combined wallpaper image"));
  adw_preferences_group_add (group, GTK_WIDGET (self->quality));
  g_signal_connect_object (self->indicator, "notify::active", G_CALLBACK (rendering_changed), self, 0);
  g_signal_connect_object (self->quality, "notify::value", G_CALLBACK (rendering_changed), self, 0);
  self->save_rendering = button_new (self, _("Save rendering settings"), G_CALLBACK (save_rendering_clicked));
  self->discard_rendering = button_new (self, _("Discard"), G_CALLBACK (discard_rendering_clicked));
  GtkWidget *rendering_actions = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_box_append (GTK_BOX (rendering_actions), GTK_WIDGET (self->discard_rendering));
  gtk_box_append (GTK_BOX (rendering_actions), GTK_WIDGET (self->save_rendering));
  row_new (group, _("Rendering settings"), NULL, rendering_actions);
  gtk_box_append (GTK_BOX (health), GTK_WIDGET (group));
  self->health_feedback = feedback_new (); gtk_box_append (GTK_BOX (health), GTK_WIDGET (self->health_feedback));
  health_rows_clear (self, _("Not checked"));
  g_signal_connect_object (health, "map", G_CALLBACK (health_mapped), self, 0);
}

NorviWallpaperExtra *
norvi_wallpaper_extra_new (NorviManagerClient *client)
{
  g_return_val_if_fail (NORVI_IS_MANAGER_CLIENT (client), NULL);
  NorviWallpaperExtra *self = g_object_new (NORVI_TYPE_WALLPAPER_EXTRA, NULL);
  self->client = g_object_ref (client);
  g_signal_connect_object (client, "state-changed", G_CALLBACK (client_changed), self, 0);
  update_controls (self); return self;
}

GtkWidget *norvi_wallpaper_extra_get_health_page (NorviWallpaperExtra *self) { return self->health_page; }
GtkWidget *norvi_wallpaper_extra_get_display_controls (NorviWallpaperExtra *self) { return self->display_controls; }

gboolean
norvi_wallpaper_extra_exercise (NorviWallpaperExtra *self, const char *action, const char *fixture)
{
  if (g_strcmp0 (g_getenv ("NORVI_READINESS_TEST"), "1")) return FALSE;
  GtkButton *button = NULL;
  if (g_str_equal (action, "wall-name")) {
    gtk_editable_set_text (GTK_EDITABLE (self->name), fixture ? fixture : ""); button = self->save_name;
  } else if (g_str_equal (action, "wall-bind")) {
    for (guint i = 0; i < self->remembered_ids->len; i++) if (!g_strcmp0 (fixture ? fixture : "", g_ptr_array_index (self->remembered_ids, i))) {
      adw_combo_row_set_selected (self->binding, i); button = self->save_binding; break;
    }
  } else if (g_str_equal (action, "wall-check")) button = self->check_displays;
  else if (g_str_equal (action, "wall-unpin")) button = self->unpin_all;
  else if (g_str_equal (action, "wall-health")) button = self->refresh_health;
  else if (g_str_equal (action, "wall-rendering")) {
    guint quality; char indicator, trailing;
    if (!fixture || sscanf (fixture, "%c:%u%c", &indicator, &quality, &trailing) != 2 ||
        (indicator != '0' && indicator != '1') || quality < 60 || quality > 100) return FALSE;
    adw_switch_row_set_active (self->indicator, indicator == '1'); adw_spin_row_set_value (self->quality, quality);
    button = self->save_rendering;
  }
  if (!button || !gtk_widget_get_sensitive (GTK_WIDGET (button))) return FALSE;
  g_signal_emit_by_name (button, "clicked"); return TRUE;
}
