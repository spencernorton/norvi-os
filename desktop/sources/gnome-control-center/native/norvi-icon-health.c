/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "norvi-icon-health.h"
#include <glib/gi18n.h>
#include <string.h>

#define HEALTH "tech.norvi.IconHealth1"
#define PROPERTIES "org.freedesktop.DBus.Properties"

struct _NorviIconHealth {
  GObject parent_instance;
  NorviManagerClient *client;
  GtkWidget *page;
  AdwActionRow *status, *evidence, *observed, *discovery, *counts, *maintenance, *next_maintenance, *automation, *issues, *restart, *schema;
  GtkLabel *feedback, *repairs_status;
  GtkListBox *repairs;
  GtkButton *refresh, *rescan, *previous, *next;
  char *path, *cursor, *next_cursor;
  GPtrArray *trail;
  guint epoch, health_serial, repairs_serial;
  gboolean valid, loading, repairs_loading, repairs_valid;
};
G_DEFINE_TYPE (NorviIconHealth, norvi_icon_health, G_TYPE_OBJECT)
enum { OPERATION_COMPLETED, SNAPSHOT_REFRESH_REQUESTED, N_SIGNALS };
static guint signals[N_SIGNALS];

typedef struct {
  GWeakRef health;
  NorviManagerClient *lease_client;
  guint epoch, generation, serial;
  char *path;
  gboolean repairs, lease_owned, operation;
} Request;

static void update_controls (NorviIconHealth *self);
static void load_repairs (NorviIconHealth *self);

static void
request_free (Request *request)
{
  if (request->lease_owned && request->lease_client &&
      request->generation == norvi_manager_client_generation (request->lease_client))
    norvi_manager_client_resource_unref (request->lease_client, request->path);
  g_clear_object (&request->lease_client); g_weak_ref_clear (&request->health); g_free (request->path); g_free (request);
}
G_DEFINE_AUTOPTR_CLEANUP_FUNC (Request, request_free)

static Request *
request_new (NorviIconHealth *self, gboolean repairs)
{
  Request *request = g_new0 (Request, 1); g_weak_ref_init (&request->health, self);
  request->epoch = self->epoch; request->generation = norvi_manager_client_generation (self->client);
  request->repairs = repairs; request->serial = repairs ? self->repairs_serial : self->health_serial; return request;
}

static NorviIconHealth *
request_get (Request *request)
{
  NorviIconHealth *self = g_weak_ref_get (&request->health); if (!self) return NULL;
  if (request->epoch != self->epoch || request->generation != norvi_manager_client_generation (self->client) ||
      (!request->operation && request->serial != (request->repairs ? self->repairs_serial : self->health_serial)) ||
      (request->repairs && g_strcmp0 (request->path, self->path))) g_clear_object (&self);
  return self;
}

static GtkLabel *
label_new (const char *text)
{
  GtkLabel *label = GTK_LABEL (gtk_label_new (text)); gtk_label_set_wrap (label, TRUE); gtk_label_set_xalign (label, 0);
  gtk_widget_add_css_class (GTK_WIDGET (label), "dim-label"); return label;
}

static AdwPreferencesGroup *
group_new (const char *title, const char *description)
{
  AdwPreferencesGroup *group = ADW_PREFERENCES_GROUP (adw_preferences_group_new ()); adw_preferences_group_set_title (group, title);
  if (description) adw_preferences_group_set_description (group, description);
  return group;
}

static AdwActionRow *
row_new (AdwPreferencesGroup *group, const char *title)
{
  AdwActionRow *row = ADW_ACTION_ROW (adw_action_row_new ());
  adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (row), FALSE); adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), title);
  adw_action_row_set_subtitle_lines (row, 0); if (group) adw_preferences_group_add (group, GTK_WIDGET (row)); return row;
}

static GtkButton *
button_new (NorviIconHealth *self, const char *label, GCallback callback)
{
  GtkButton *button = GTK_BUTTON (gtk_button_new_with_label (label)); g_signal_connect_object (button, "clicked", callback, self, 0); return button;
}

static void
clear_repairs (NorviIconHealth *self)
{
  GtkWidget *child;
  while ((child = gtk_widget_get_first_child (GTK_WIDGET (self->repairs)))) gtk_list_box_remove (self->repairs, child);
}

static void
clear_rows (NorviIconHealth *self, const char *message)
{
  AdwActionRow *rows[] = {self->status,self->evidence,self->observed,self->discovery,self->counts,self->maintenance,
    self->next_maintenance,self->automation,self->issues,self->restart,self->schema};
  for (guint i = 0; i < G_N_ELEMENTS (rows); i++) adw_action_row_set_subtitle (rows[i], message);
}

static char *
format_time (gint64 milliseconds)
{
  if (!milliseconds) return g_strdup (_("No dated evidence"));
  g_autoptr(GDateTime) date = g_date_time_new_from_unix_local (milliseconds / 1000);
  return date ? g_date_time_format (date, "%c") : g_strdup (_("Date unavailable"));
}

static gboolean
known_value (const char *value, const char * const *known)
{
  for (guint i = 0; known[i]; i++) if (g_str_equal (value, known[i])) return TRUE;
  return FALSE;
}

static void
repairs_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = norvi_manager_client_call_finish (NORVI_MANAGER_CLIENT (source), result, NULL, &error);
  g_autoptr(NorviIconHealth) self = request_get (request); if (!self) return;
  self->repairs_loading = FALSE;
  if (!reply) { gtk_label_set_text (self->repairs_status, error->message); update_controls (self); return; }
  g_autoptr(GVariant) items = NULL; const char *cursor;
  g_variant_get (reply, "(@a(sssx)&s)", &items, &cursor);
  if (g_variant_get_size (reply) > 1024 * 1024 || g_variant_n_children (items) > norvi_manager_client_limit (self->client, "page-items", 100) ||
      strlen (cursor) > 2048 || (*cursor && !g_strcmp0 (cursor, self->cursor))) {
    gtk_label_set_text (self->repairs_status, _("The service returned an invalid repair-history page.")); update_controls (self); return;
  }
  g_autoptr(GPtrArray) rows = g_ptr_array_new_with_free_func (g_object_unref);
  GVariantIter iter; const char *id, *action, *message; gint64 time;
  g_variant_iter_init (&iter, items);
  while (g_variant_iter_next (&iter, "(&s&s&sx)", &id, &action, &message, &time)) {
    if (strlen (id) > 512 || strlen (action) > 128 || strlen (message) > 4096 || time < 0) {
      gtk_label_set_text (self->repairs_status, _("The service returned invalid repair-history records.")); update_controls (self); return;
    }
    g_autofree char *date = format_time (time); g_autofree char *text = g_strdup_printf ("%s%s%s\n%s", action, *message ? ": " : "", message, date);
    AdwActionRow *row = row_new (NULL, *id ? id : _("Application")); adw_action_row_set_subtitle (row, text);
    g_ptr_array_add (rows, g_object_ref_sink (row));
  }
  clear_repairs (self);
  for (guint i = 0; i < rows->len; i++) gtk_list_box_append (self->repairs, g_ptr_array_index (rows, i));
  g_free (self->next_cursor); self->next_cursor = g_strdup (cursor);
  g_autofree char *summary = rows->len ? g_strdup_printf (ngettext ("%u repair record in this page", "%u repair records in this page", rows->len), rows->len) :
      g_strdup (_("No recent repairs in this report."));
  self->repairs_valid = TRUE;
  gtk_label_set_text (self->repairs_status, summary); update_controls (self);
}

static void
load_repairs (NorviIconHealth *self)
{
  if (!self->valid || !self->path) return;
  self->repairs_serial++; self->repairs_loading = TRUE; self->repairs_valid = FALSE; clear_repairs (self); update_controls (self);
  gtk_label_set_text (self->repairs_status, _("Reading recent repair records…"));
  Request *request = request_new (self, TRUE); request->path = g_strdup (self->path);
  norvi_manager_client_call (self->client, self->path, HEALTH, "GetRecentRepairs",
      g_variant_new ("(su)", self->cursor ? self->cursor : "", norvi_manager_client_limit (self->client, "page-items", 100)),
      G_VARIANT_TYPE ("(a(sssx)s)"), NULL, repairs_ready, request);
}

static void
health_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = norvi_manager_client_call_finish (NORVI_MANAGER_CLIENT (source), result, NULL, &error);
  g_autoptr(NorviIconHealth) self = request_get (request); if (!self) return;
  self->loading = FALSE;
  if (!reply) { gtk_label_set_text (self->feedback, error->message); update_controls (self); return; }
  g_autoptr(GVariant) props = g_variant_get_child_value (reply, 0);
  const char *maintenance, *automation; gint64 observed, discovery, last, next;
  guint schema, managed, active, drifted, missing, orphaned, review;
  gboolean attention, complete, restart;
  static const char * const maintenance_states[] = {"never","unreadable","unknown","recent","stale",NULL};
  static const char * const automation_states[] = {"unknown","degraded","ok",NULL};
  g_autoptr(GVariant) issues = g_variant_lookup_value (props, "AutomationIssues", G_VARIANT_TYPE ("a(sss)"));
  if (g_variant_get_size (reply) > 1024 * 1024 || g_variant_n_children (props) > 24 ||
      !g_variant_lookup (props, "ObservedAtMs", "x", &observed) || observed < 0 ||
      !g_variant_lookup (props, "StateSchema", "u", &schema) || !schema ||
      !g_variant_lookup (props, "AttentionNeeded", "b", &attention) || !g_variant_lookup (props, "HealthComplete", "b", &complete) ||
      !g_variant_lookup (props, "LastDiscoveryAtMs", "x", &discovery) || discovery < 0 ||
      !g_variant_lookup (props, "LastMaintenanceAtMs", "x", &last) || last < 0 ||
      !g_variant_lookup (props, "NextMaintenanceAtMs", "x", &next) || next < 0 ||
      !g_variant_lookup (props, "MaintenanceState", "&s", &maintenance) || !known_value (maintenance, maintenance_states) ||
      !g_variant_lookup (props, "AutomationState", "&s", &automation) || !known_value (automation, automation_states) ||
      !g_variant_lookup (props, "ManagedCount", "u", &managed) || !g_variant_lookup (props, "ActiveCount", "u", &active) ||
      !g_variant_lookup (props, "DriftedCount", "u", &drifted) || !g_variant_lookup (props, "MissingCount", "u", &missing) ||
      !g_variant_lookup (props, "OrphanedCount", "u", &orphaned) || !g_variant_lookup (props, "ReviewCount", "u", &review) ||
      !g_variant_lookup (props, "RestartNeeded", "b", &restart) || !issues || g_variant_n_children (issues) > 100) {
    gtk_label_set_text (self->feedback, _("The service returned invalid or incompatible icon diagnostics.")); update_controls (self); return;
  }
  g_autoptr(GString) issue_text = g_string_new (NULL); GVariantIter iter; const char *id, *code, *message;
  g_variant_iter_init (&iter, issues);
  while (g_variant_iter_next (&iter, "(&s&s&s)", &id, &code, &message)) {
    if (strlen (id) > 512 || strlen (code) > 128 || strlen (message) > 4096) {
      gtk_label_set_text (self->feedback, _("The service returned invalid automation diagnostics.")); update_controls (self); return;
    }
    if (issue_text->len) g_string_append_c (issue_text, '\n');
    g_string_append (issue_text, *message ? message : code);
  }
  adw_action_row_set_subtitle (self->status, !complete ? attention ? _("Attention is needed; some checks are incomplete.") : _("Report incomplete; current customizations are not fully verified.") :
      attention ? _("This report needs attention.") : _("No issues reported in this snapshot."));
  adw_action_row_set_subtitle (self->evidence, complete ? _("The manager completed its health checks.") : _("Some checks could not finish. Review the available evidence below."));
  g_autofree char *observed_text = format_time (observed); g_autofree char *discovery_text = format_time (discovery);
  g_autofree char *last_text = format_time (last); g_autofree char *next_text = next ? format_time (next) : g_strdup (_("No dated schedule reported"));
  g_autofree char *counts = g_strdup_printf (_("%u managed; %u active; %u drifted; %u missing; %u orphaned; %u need review"), managed, active, drifted, missing, orphaned, review);
  const char *maintenance_text = g_str_equal (maintenance, "never") ? _("No maintenance report") :
      g_str_equal (maintenance, "unreadable") ? _("Maintenance report unreadable") : g_str_equal (maintenance, "recent") ? _("Recent report") :
      g_str_equal (maintenance, "stale") ? _("Stale report") : _("Maintenance status unknown");
  g_autofree char *maintenance_summary = g_strdup_printf ("%s\n%s", maintenance_text, last_text);
  const char *automation_text = g_str_equal (automation, "ok") ? _("No automation issues reported") :
      g_str_equal (automation, "degraded") ? _("Automation needs attention") : _("Automation status unknown");
  g_autofree char *schema_text = g_strdup_printf (_("Version %u"), schema);
  adw_action_row_set_subtitle (self->observed, observed_text); adw_action_row_set_subtitle (self->discovery, discovery_text);
  adw_action_row_set_subtitle (self->counts, counts); adw_action_row_set_subtitle (self->maintenance, maintenance_summary);
  adw_action_row_set_subtitle (self->next_maintenance, next_text); adw_action_row_set_subtitle (self->automation, automation_text);
  adw_action_row_set_subtitle (self->issues, issue_text->len ? issue_text->str : _("No specific automation issues reported"));
  adw_action_row_set_subtitle (self->restart, restart ? _("A restart is needed to use the installed version.") : _("No restart reported as needed"));
  adw_action_row_set_subtitle (self->schema, schema_text);
  // Acquire the new reply before releasing an old handle, including providers
  // which happen to reuse the same immutable snapshot path for this owner.
  if (self->path) norvi_manager_client_resource_unref (self->client, self->path);
  g_free (self->path); self->path = g_strdup (request->path); request->lease_owned = FALSE;
  self->valid = TRUE; g_clear_pointer (&self->cursor, g_free); g_clear_pointer (&self->next_cursor, g_free); g_ptr_array_set_size (self->trail, 0);
  gtk_label_set_text (self->feedback, _("Showing the manager’s timestamped report. Refresh the report or rescan applications for new evidence."));
  load_repairs (self); update_controls (self);
}

static void
health_path_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = norvi_manager_client_call_finish (NORVI_MANAGER_CLIENT (source), result, NULL, &error);
  g_autoptr(NorviIconHealth) self = request_get (request); if (!self) return;
  if (!reply) { self->loading = FALSE; gtk_label_set_text (self->feedback, error->message); update_controls (self); return; }
  const char *path; g_variant_get (reply, "(&o)", &path);
  const char *root = norvi_manager_client_root (self->client);
  if (strlen (path) > 512 || !g_str_has_prefix (path, root) || path[strlen (root)] != '/') {
    self->loading = FALSE; gtk_label_set_text (self->feedback, _("The service did not provide a valid health report.")); update_controls (self); return;
  }
  request->path = g_strdup (path); request->lease_client = g_object_ref (self->client); request->lease_owned = TRUE;
  norvi_manager_client_resource_ref (self->client, path);
  Request *continuation = g_steal_pointer (&request);
  norvi_manager_client_call (self->client, path, PROPERTIES, "GetAll", g_variant_new ("(s)", HEALTH), G_VARIANT_TYPE ("(a{sv})"), NULL, health_ready, continuation);
}

void
norvi_icon_health_refresh (NorviIconHealth *self)
{
  self->health_serial++; self->repairs_serial++; self->valid = FALSE; self->repairs_loading = FALSE;
  clear_rows (self, _("Not checked")); clear_repairs (self); gtk_label_set_text (self->repairs_status, _("No current repair-history report."));
  self->loading = norvi_manager_client_has (self->client, "icons.health.v1");
  if (self->loading) {
    gtk_label_set_text (self->feedback, _("Reading icon health diagnostics…"));
    norvi_manager_client_call (self->client, norvi_manager_client_root (self->client), norvi_manager_client_interface (self->client),
        "GetHealth", NULL, G_VARIANT_TYPE ("(o)"), NULL, health_path_ready, request_new (self, FALSE));
  }
  update_controls (self);
}

static void
refresh_clicked (GtkButton *button, NorviIconHealth *self)
{
  (void) button; norvi_icon_health_refresh (self);
}

static void
rescan_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(NorviOperationResult) receipt = norvi_manager_client_operation_finish (NORVI_MANAGER_CLIENT (source), result, &error);
  g_autoptr(NorviIconHealth) self = request_get (request); if (!self) return;
  if (!receipt) { gtk_label_set_text (self->feedback, error->message); update_controls (self); return; }
  const char *message = *receipt->message ? receipt->message : receipt->partial ? _("Only part of the scan completed. Review the available report.") :
      g_str_equal (receipt->state, "succeeded") ? _("Application scan complete") : _("The application scan did not complete.");
  gtk_label_set_text (self->feedback, g_str_equal (receipt->state, "succeeded") && !receipt->partial ? "" : message);
  g_signal_emit (self, signals[OPERATION_COMPLETED], 0, receipt->state, receipt->code, message);
  norvi_icon_health_refresh (self); g_signal_emit (self, signals[SNAPSHOT_REFRESH_REQUESTED], 0); update_controls (self);
}

static void
rescan_clicked (GtkButton *button, NorviIconHealth *self)
{
  (void) button;
  if (!norvi_manager_client_has (self->client, "icons.catalog.v1") || !norvi_manager_client_has (self->client, "operations.v1") || norvi_manager_client_busy (self->client)) return;
  // A report refresh during the scan must not discard its authoritative receipt.
  Request *request = request_new (self, FALSE); request->operation = TRUE;
  norvi_manager_client_operation (self->client, "Refresh", g_variant_new ("()"), NULL, rescan_ready, request);
  gtk_label_set_text (self->feedback, _("Rescanning applications…")); update_controls (self);
}

static void
previous_clicked (GtkButton *button, NorviIconHealth *self)
{
  (void) button; if (!self->trail->len) return;
  g_free (self->cursor); self->cursor = g_ptr_array_steal_index (self->trail, self->trail->len - 1); load_repairs (self);
}

static void
next_clicked (GtkButton *button, NorviIconHealth *self)
{
  (void) button; if (!self->next_cursor || !*self->next_cursor) return;
  g_ptr_array_add (self->trail, g_strdup (self->cursor ? self->cursor : "")); g_free (self->cursor); self->cursor = g_strdup (self->next_cursor); load_repairs (self);
}

static void
update_controls (NorviIconHealth *self)
{
  if (!self->client) return;
  gtk_widget_set_sensitive (GTK_WIDGET (self->refresh), !self->loading && norvi_manager_client_has (self->client, "icons.health.v1"));
  gtk_widget_set_sensitive (GTK_WIDGET (self->rescan), norvi_manager_client_has (self->client, "icons.catalog.v1") &&
      norvi_manager_client_has (self->client, "operations.v1") && !norvi_manager_client_busy (self->client));
  gboolean pages = self->valid && !self->loading && !self->repairs_loading && norvi_manager_client_has (self->client, "icons.health.v1");
  gtk_widget_set_sensitive (GTK_WIDGET (self->previous), pages && self->trail->len);
  gtk_widget_set_sensitive (GTK_WIDGET (self->next), pages && self->next_cursor && *self->next_cursor);
}

static void
client_changed (NorviManagerClient *client, NorviIconHealth *self)
{
  (void) client; update_controls (self);
}

void
norvi_icon_health_clear (NorviIconHealth *self)
{
  self->epoch++; self->health_serial++; self->repairs_serial++; self->valid = self->loading = self->repairs_loading = FALSE;
  if (self->path) norvi_manager_client_resource_unref (self->client, self->path);
  g_clear_pointer (&self->path, g_free); g_clear_pointer (&self->cursor, g_free); g_clear_pointer (&self->next_cursor, g_free); g_ptr_array_set_size (self->trail, 0);
  clear_rows (self, _("Unavailable")); clear_repairs (self); gtk_label_set_text (self->repairs_status, _("The icon manager is unavailable."));
  gtk_label_set_text (self->feedback, _("The icon manager is unavailable.")); update_controls (self);
}

static void
norvi_icon_health_dispose (GObject *object)
{
  NorviIconHealth *self = NORVI_ICON_HEALTH (object); self->epoch++;
  if (self->client && self->path) norvi_manager_client_resource_unref (self->client, self->path);
  g_clear_pointer (&self->path, g_free); g_clear_object (&self->client); g_clear_object (&self->page);
  G_OBJECT_CLASS (norvi_icon_health_parent_class)->dispose (object);
}

static void
norvi_icon_health_finalize (GObject *object)
{
  NorviIconHealth *self = NORVI_ICON_HEALTH (object); g_free (self->cursor); g_free (self->next_cursor); g_ptr_array_unref (self->trail);
  G_OBJECT_CLASS (norvi_icon_health_parent_class)->finalize (object);
}

static void
norvi_icon_health_class_init (NorviIconHealthClass *klass)
{
  G_OBJECT_CLASS (klass)->dispose = norvi_icon_health_dispose; G_OBJECT_CLASS (klass)->finalize = norvi_icon_health_finalize;
  signals[OPERATION_COMPLETED] = g_signal_new ("operation-completed", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST,
      0, NULL, NULL, NULL, G_TYPE_NONE, 3, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
  signals[SNAPSHOT_REFRESH_REQUESTED] = g_signal_new ("snapshot-refresh-requested", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST,
      0, NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
norvi_icon_health_init (NorviIconHealth *self)
{
  self->trail = g_ptr_array_new_with_free_func (g_free); self->page = g_object_ref_sink (gtk_box_new (GTK_ORIENTATION_VERTICAL, 16));
  GtkWidget *actions = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  self->refresh = button_new (self, _("Refresh report"), G_CALLBACK (refresh_clicked)); self->rescan = button_new (self, _("Rescan applications"), G_CALLBACK (rescan_clicked));
  gtk_box_append (GTK_BOX (actions), GTK_WIDGET (self->refresh)); gtk_box_append (GTK_BOX (actions), GTK_WIDGET (self->rescan)); gtk_box_append (GTK_BOX (self->page), actions);
  AdwPreferencesGroup *group = group_new (_("Icon health"), _("Timestamped evidence from the manager. An incomplete report does not establish that every customization is healthy."));
  self->status = row_new (group, _("Report status")); self->evidence = row_new (group, _("Check completeness"));
  self->observed = row_new (group, _("Report observed")); self->discovery = row_new (group, _("Last application scan"));
  self->counts = row_new (group, _("Managed applications")); self->schema = row_new (group, _("State format")); self->restart = row_new (group, _("Restart"));
  gtk_box_append (GTK_BOX (self->page), GTK_WIDGET (group));
  group = group_new (_("Maintenance and automation"), NULL);
  self->maintenance = row_new (group, _("Maintenance report")); self->next_maintenance = row_new (group, _("Next maintenance"));
  self->automation = row_new (group, _("Automation status")); self->issues = row_new (group, _("Automation issues")); gtk_box_append (GTK_BOX (self->page), GTK_WIDGET (group));
  group = group_new (_("Recent repairs"), _("Records belong to the health snapshot above. Missing timestamps remain undated."));
  gtk_box_append (GTK_BOX (self->page), GTK_WIDGET (group));
  self->repairs_status = label_new (_("No report loaded.")); gtk_box_append (GTK_BOX (self->page), GTK_WIDGET (self->repairs_status));
  self->repairs = GTK_LIST_BOX (gtk_list_box_new ()); gtk_list_box_set_selection_mode (self->repairs, GTK_SELECTION_NONE);
  gtk_widget_add_css_class (GTK_WIDGET (self->repairs), "boxed-list"); gtk_box_append (GTK_BOX (self->page), GTK_WIDGET (self->repairs));
  actions = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  self->previous = button_new (self, _("Previous"), G_CALLBACK (previous_clicked)); self->next = button_new (self, _("Next page"), G_CALLBACK (next_clicked));
  gtk_box_append (GTK_BOX (actions), GTK_WIDGET (self->previous)); gtk_box_append (GTK_BOX (actions), GTK_WIDGET (self->next)); gtk_box_append (GTK_BOX (self->page), actions);
  self->feedback = label_new (NULL); gtk_box_append (GTK_BOX (self->page), GTK_WIDGET (self->feedback)); clear_rows (self, _("Not checked"));
}

NorviIconHealth *
norvi_icon_health_new (NorviManagerClient *client)
{
  g_return_val_if_fail (NORVI_IS_MANAGER_CLIENT (client), NULL);
  NorviIconHealth *self = g_object_new (NORVI_TYPE_ICON_HEALTH, NULL); self->client = g_object_ref (client);
  g_signal_connect_object (client, "state-changed", G_CALLBACK (client_changed), self, 0); update_controls (self); return self;
}

GtkWidget *norvi_icon_health_get_page (NorviIconHealth *self) { return self->page; }

gboolean
norvi_icon_health_exercise (NorviIconHealth *self, const char *action, const char *fixture)
{
  (void) fixture; if (g_strcmp0 (g_getenv ("NORVI_READINESS_TEST"), "1")) return FALSE;
  if (g_str_equal (action, "icon-health-ready")) return self->valid && !self->loading && !self->repairs_loading && self->repairs_valid;
  GtkButton *button = g_str_equal (action, "icon-health") ? self->refresh : g_str_equal (action, "icon-rescan") ? self->rescan : NULL;
  if (!button || !gtk_widget_get_sensitive (GTK_WIDGET (button))) return FALSE;
  g_signal_emit_by_name (button, "clicked"); return TRUE;
}
