/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "norvi-panel-content.h"
#include "norvi-workflow.h"

#include <glib/gi18n.h>
#include <string.h>

typedef struct {
  const char *id;
  const char *title;
  const char *bus_name;
  const char *object_path;
} PanelSpec;

static const PanelSpec wallpaper_spec = {
  "wallpaper", N_("Wallpaper"), "tech.norvi.WallpaperManager1", "/tech/norvi/WallpaperManager1"
};
static const PanelSpec icons_spec = {
  "icons", N_("Icons"), "tech.norvi.IconManager1", "/tech/norvi/IconManager1"
};

struct _NorviPanelContent {
  GtkBox parent_instance;
  const PanelSpec *spec;
  AdwToastOverlay *toasts;
  AdwToast *last_toast; /* weak */
  GtkStack *sections;
  GtkBox *navigation;
  GtkButton *back_button;
  GtkMenuButton *more_button;
  AdwHeaderBar *header_bar;
  AdwWindowTitle *window_title;
  GtkWidget *status_banner;
  GtkWidget *status_separator;
  guint status_reveal_source;
  gboolean backend_ready;
  GtkLabel *status_title;
  GtkLabel *status_detail;
  GtkButton *retry_button;
  AdwActionRow *runtime_row;
  AdwActionRow *installed_row;
  AdwActionRow *revision_row;
  AdwActionRow *readiness_row;
  AdwActionRow *message_row;
  GCancellable *request;
  guint generation;
  guint name_watch;
  GDBusConnection *connection;
  char *owner;
  guint snapshot_subscription;
  guint refresh_source;
  guint64 minimum_revision;
  gboolean revision_seen;
  NorviWorkflow *workflow;
  GVariant *capabilities;
  GVariant *limits;
  gboolean activation_attempted;
  GPtrArray *section_clamps;
  GtkWidget *toolbar_view;
};

G_DEFINE_TYPE (NorviPanelContent, norvi_panel_content, GTK_TYPE_BOX)

typedef struct {
  GWeakRef content;
  GCancellable *cancellable;
  GDBusConnection *connection;
  guint generation;
  char *owner;
} Probe;

static void probe_backend (NorviPanelContent *self);
static void start_activation (NorviPanelContent *self, GDBusConnection *connection);
static void snapshot_changed (GDBusConnection *connection, const char *sender,
                              const char *object_path, const char *interface,
                              const char *signal, GVariant *parameters, gpointer data);
static void section_stack_changed (GtkStack *stack, GParamSpec *pspec, NorviPanelContent *self);

static GtkWidget *
label_new (const char *text, const char *css_class)
{
  GtkWidget *label = gtk_label_new (text);
  gtk_label_set_xalign (GTK_LABEL (label), 0.0f);
  gtk_label_set_wrap (GTK_LABEL (label), TRUE);
  if (css_class)
    gtk_widget_add_css_class (label, css_class);
  return label;
}

static GtkWidget *
unavailable_button (const char *label, gboolean suggested)
{
  GtkWidget *button = gtk_button_new_with_label (label);
  gtk_widget_set_valign (button, GTK_ALIGN_CENTER);
  gtk_widget_set_sensitive (button, FALSE);
  gtk_widget_set_tooltip_text (button, _("This workflow is not yet available in this build"));
  if (suggested)
    gtk_widget_add_css_class (button, "suggested-action");
  return button;
}

static AdwPreferencesGroup *
group_new (GtkBox *box, const char *title, const char *description)
{
  AdwPreferencesGroup *group = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
  if (title)
    adw_preferences_group_set_title (group, title);
  if (description)
    adw_preferences_group_set_description (group, description);
  gtk_box_append (box, GTK_WIDGET (group));
  return group;
}

static AdwActionRow *
row_new (AdwPreferencesGroup *group, const char *title, const char *subtitle,
         const char *button_label)
{
  AdwActionRow *row = ADW_ACTION_ROW (adw_action_row_new ());
  adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (row), FALSE);
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), title);
  if (subtitle)
    adw_action_row_set_subtitle (row, subtitle);
  if (button_label)
    adw_action_row_add_suffix (row, unavailable_button (button_label, FALSE));
  adw_preferences_group_add (group, GTK_WIDGET (row));
  return row;
}

static GtkBox *
section_new (NorviPanelContent *self, const char *id, const char *title)
{
  GtkWidget *scroll = gtk_scrolled_window_new ();
  GtkWidget *clamp = adw_clamp_new ();
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 24);
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
  adw_clamp_set_maximum_size (ADW_CLAMP (clamp), 880);
  adw_clamp_set_tightening_threshold (ADW_CLAMP (clamp), 620);
  if (!self->section_clamps) self->section_clamps = g_ptr_array_new ();
  g_ptr_array_add (self->section_clamps, clamp);
  gtk_widget_set_margin_top (box, 24);
  gtk_widget_set_margin_bottom (box, 32);
  gtk_widget_set_margin_start (box, 24);
  gtk_widget_set_margin_end (box, 24);
  adw_clamp_set_child (ADW_CLAMP (clamp), box);
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (scroll), clamp);
  gtk_stack_add_titled (self->sections, scroll, id, title);
  gtk_box_append (GTK_BOX (box), norvi_workflow_create_progress (self->workflow));
  return GTK_BOX (box);
}

static void
wallpaper_displays (NorviPanelContent *self)
{
  GtkBox *box = section_new (self, "displays", _("Wallpaper"));
  gtk_box_append (box, norvi_workflow_get_section (self->workflow, "displays"));
  gtk_box_append (box, norvi_workflow_get_section (self->workflow, "rotation"));
}

/* Library scrolls inside its own photo grid (virtualized), so the section is
 * not wrapped in a page scroller; search and options stay in view. */
static void
wallpaper_library (NorviPanelContent *self)
{
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 12);
  gtk_widget_set_margin_top (box, 24);
  GtkWidget *clamp = adw_clamp_new ();
  adw_clamp_set_maximum_size (ADW_CLAMP (clamp), 880);
  adw_clamp_set_tightening_threshold (ADW_CLAMP (clamp), 620);
  if (!self->section_clamps) self->section_clamps = g_ptr_array_new ();
  g_ptr_array_add (self->section_clamps, clamp);
  GtkWidget *progress = norvi_workflow_create_progress (self->workflow);
  gtk_widget_set_margin_start (progress, 24); gtk_widget_set_margin_end (progress, 24);
  adw_clamp_set_child (ADW_CLAMP (clamp), progress);
  gtk_box_append (GTK_BOX (box), clamp);
  gtk_box_append (GTK_BOX (box), norvi_workflow_get_section (self->workflow, "library"));
  gtk_stack_add_titled (self->sections, box, "library", _("Library"));
}

static void
icons_applications (NorviPanelContent *self)
{
  GtkBox *box = section_new (self, "applications", _("Applications"));
  gtk_box_append (box, norvi_workflow_get_section (self->workflow, "applications"));
}

static void
icons_library (NorviPanelContent *self)
{
  GtkBox *box = section_new (self, "library", _("Choose icon"));
  gtk_box_append (box, norvi_workflow_get_section (self->workflow, "library"));
}

static void
icons_history (NorviPanelContent *self)
{
  GtkBox *box = section_new (self, "history", _("Previous icons"));
  gtk_box_append (box, norvi_workflow_get_section (self->workflow, "history"));
}

static void
icons_backups (NorviPanelContent *self)
{
  GtkBox *box = section_new (self, "backups", _("Backups and recovery"));
  gtk_box_append (box, norvi_workflow_get_section (self->workflow, "backups"));
}

static void
health_section (NorviPanelContent *self)
{
  gboolean wallpaper = self->spec == &wallpaper_spec;
  GtkBox *box = section_new (self, "health", _("Diagnostics"));
  AdwPreferencesGroup *group = group_new (box, _("Service"), _("Availability and version information for this user session."));
  self->readiness_row = row_new (group, _("Availability"), _("Not checked"), NULL);
  self->message_row = row_new (group, _("Details"), _("Not checked"), NULL);
  self->runtime_row = row_new (group, _("Running version"), _("Unavailable"), NULL);
  self->installed_row = row_new (group, _("Installed version"), _("Unavailable"), NULL);
  self->revision_row = row_new (group, _("State revision"), _("Unavailable"), NULL);
  if (wallpaper) {
    gtk_box_append (box, norvi_workflow_get_section (self->workflow, "health"));
    return;
  }
  gtk_box_append (box, norvi_workflow_get_section (self->workflow, "health"));
}

static void
probe_free (Probe *probe)
{
  g_weak_ref_clear (&probe->content);
  g_clear_object (&probe->cancellable);
  g_clear_object (&probe->connection);
  g_free (probe->owner);
  g_free (probe);
}

static NorviPanelContent *
probe_get_content (Probe *probe)
{
  NorviPanelContent *self = g_weak_ref_get (&probe->content);
  if (self && (self->generation != probe->generation ||
               g_strcmp0 (self->owner, probe->owner) != 0 ||
               g_cancellable_is_cancelled (probe->cancellable)))
    g_clear_object (&self);
  return self;
}

static gboolean
status_transient (const char *title)
{
  return g_str_equal (title, _("Opening…")) || g_str_equal (title, _("Loading settings…")) ||
         g_str_equal (title, _("Starting…"));
}

static gboolean
status_reveal (gpointer data)
{
  NorviPanelContent *self = NORVI_PANEL_CONTENT (data);
  self->status_reveal_source = 0;
  gtk_widget_set_visible (self->status_banner, TRUE);
  gtk_widget_set_visible (self->status_separator, TRUE);
  return G_SOURCE_REMOVE;
}

static void
set_status (NorviPanelContent *self, const char *title, const char *detail)
{
  gtk_label_set_text (self->status_title, title);
  gtk_label_set_text (self->status_detail, detail);
  gtk_widget_set_visible (GTK_WIDGET (self->status_detail), *detail != '\0');
  gboolean quiet = g_str_equal (title, _("Ready")) ||
    (self->backend_ready && (g_str_equal (title, _("Needs attention")) ||
                             g_str_equal (title, _("Loading settings…"))));
  gboolean transient = !quiet && status_transient (title);
  if (!transient && self->status_reveal_source) {
    g_source_remove (self->status_reveal_source);
    self->status_reveal_source = 0;
  }
  if (transient) {
    /* Opening normally takes well under a second. Reveal the banner only if
     * it genuinely stalls, so switching panels feels instantaneous and native. */
    if (!gtk_widget_get_visible (self->status_banner) && !self->status_reveal_source)
      self->status_reveal_source = g_timeout_add (2500, status_reveal, self);
  } else {
    gtk_widget_set_visible (self->status_banner, !quiet);
    gtk_widget_set_visible (self->status_separator, !quiet);
  }
  gboolean attention = !g_str_equal (title, _("Ready")) && !status_transient (title);
  gtk_menu_button_set_icon_name (self->more_button, attention ? "dialog-warning-symbolic" : "view-more-symbolic");
  gtk_widget_set_tooltip_text (GTK_WIDGET (self->more_button), attention ? _("More options — diagnostics need attention") : _("More options"));
  gtk_accessible_update_property (GTK_ACCESSIBLE (self->more_button), GTK_ACCESSIBLE_PROPERTY_LABEL,
                                  attention ? _("More options — diagnostics need attention") : _("More options"), -1);
}

static void
probe_finish_details (Probe *probe, const char *title, const char *detail, const char *diagnostic)
{
  NorviPanelContent *self = probe_get_content (probe);
  if (self) {
    set_status (self, title, detail);
    adw_action_row_set_subtitle (self->readiness_row, title);
    adw_action_row_set_subtitle (self->message_row, diagnostic ? diagnostic : detail);
    gtk_widget_set_sensitive (GTK_WIDGET (self->retry_button), TRUE);
    g_clear_object (&self->request);
    g_object_unref (self);
  }
  probe_free (probe);
}

static void
probe_finish (Probe *probe, const char *title, const char *detail)
{
  probe_finish_details (probe, title, detail, NULL);
}

static void
probe_error (Probe *probe, const GError *error)
{
  if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
    probe_free (probe);
    return;
  }
  const char *detail = _("These controls could not be loaded. Try again, or open Diagnostics from the menu.");
  const char *title = _("Unavailable");
  if (g_error_matches (error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD) ||
      g_error_matches (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT)) {
    title = _("Update needed");
    detail = _("Install the latest updates, then reopen Settings.");
  }
  probe_finish_details (probe, title, detail, error->message);
}

static void
clear_health_rows (NorviPanelContent *self)
{
  adw_action_row_set_subtitle (self->runtime_row, _("Unavailable"));
  adw_action_row_set_subtitle (self->installed_row, _("Unavailable"));
  adw_action_row_set_subtitle (self->revision_row, _("Unavailable"));
  adw_action_row_set_subtitle (self->message_row, _("Not checked"));
}

static gboolean
snapshot_state_valid (const char *state, gboolean ready)
{
  static const char * const states[] = {
    "ready", "starting", "runtime-unavailable", "state-corrupt",
    "state-unsupported", "degraded", "shutting-down", NULL
  };
  if (!g_strv_contains (states, state))
    return FALSE;
  if (g_str_equal (state, "degraded"))
    return TRUE;
  return ready == g_str_equal (state, "ready");
}

static void
snapshot_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  Probe *probe = data;
  g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), result, &error);
  if (!reply) {
    probe_error (probe, error);
    return;
  }
  const char *instance, *state, *message, *running, *installed;
  guint64 revision;
  gboolean ready, restart;
  g_variant_get (reply, "(&stb&s&s&s&sb)", &instance, &revision, &ready, &state, &message, &running, &installed, &restart);
  if (!*instance || strlen (instance) > 128 || strlen (state) > 64 || strlen (message) > 4096 ||
      strlen (running) > 128 || strlen (installed) > 128 ||
      !snapshot_state_valid (state, ready)) {
    probe_finish_details (probe, _("Could not load settings"), _("Try again, or install the latest updates."),
                          _("The manager returned an unsupported status response."));
    return;
  }
  g_autoptr(NorviPanelContent) self = probe_get_content (probe);
  if (!self) {
    probe_free (probe);
    return;
  }
  if (self->revision_seen && revision < self->minimum_revision) {
    probe_finish_details (probe, _("Could not load settings"), _("Try again, or install the latest updates."),
                          _("The manager returned an outdated status response."));
    return;
  }
  self->minimum_revision = revision;
  self->revision_seen = TRUE;
  self->backend_ready = ready && !restart;
  norvi_workflow_bind (self->workflow, self->connection, self->owner, self->capabilities, self->limits, revision, ready && !restart);
  g_autofree char *revision_text = g_strdup_printf ("%" G_GUINT64_FORMAT, revision);
  adw_action_row_set_subtitle (self->runtime_row, *running ? running : _("Unknown"));
  adw_action_row_set_subtitle (self->installed_row, *installed ? installed : _("Unknown"));
  adw_action_row_set_subtitle (self->revision_row, revision_text);
  const char *title;
  const char *detail;
  if (restart) {
    title = _("Restart needed");
    detail = _("An update is installed. Open Diagnostics from the menu to review its status.");
  } else if (ready) {
    title = g_str_equal (state, "degraded") ? _("Needs attention") : _("Ready");
    detail = g_str_equal (state, "degraded") ? _("Open Diagnostics from the menu to review what needs attention.") : "";
  } else if (g_str_equal (state, "starting")) {
    title = _("Starting…"); detail = _("The controls will be ready in a moment.");
  } else if (g_str_equal (state, "shutting-down")) {
    title = _("Closing…"); detail = _("Wait a moment, then try again.");
  } else if (g_str_equal (state, "state-unsupported")) {
    title = _("Update needed"); detail = _("Install the latest updates, then reopen Settings.");
  } else if (g_str_equal (state, "state-corrupt")) {
    title = _("Needs attention"); detail = _("Some saved data could not be read. Open Diagnostics from the menu before making changes.");
  } else if (g_str_equal (state, "runtime-unavailable")) {
    title = _("Unavailable"); detail = _("These controls are unavailable in this session. Open Diagnostics from the menu, then try again.");
  } else {
    title = _("Not ready"); detail = _("Open Diagnostics from the menu to review the problem, then try again.");
  }
  g_autofree char *diagnostic = g_strdup_printf ("%s%s%s", state, *message ? "\n" : "", message);
  probe_finish_details (probe, title, detail, diagnostic);
}

static void
capabilities_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  Probe *probe = data;
  g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), result, &error);
  if (!reply) {
    probe_error (probe, error);
    return;
  }
  guint major, minor;
  g_autoptr(GVariant) capabilities = NULL;
  g_autoptr(GVariant) limits = NULL;
  g_variant_get (reply, "(uu@as@a{su})", &major, &minor, &capabilities, &limits);
  if (major != 1 || g_variant_n_children (capabilities) > 64 || g_variant_n_children (limits) > 64) {
    probe_finish_details (probe, _("Update needed"), _("Install the latest updates, then reopen Settings."),
                          _("This version of Settings requires manager API version 1 and a bounded capability response."));
    return;
  }
  gboolean has_snapshot = FALSE;
  GVariantIter iter;
  const char *capability;
  g_variant_iter_init (&iter, capabilities);
  while (g_variant_iter_next (&iter, "&s", &capability)) {
    if (strlen (capability) > 128) {
      probe_finish_details (probe, _("Could not load settings"), _("Try again, or install the latest updates."),
                            _("The manager returned unsupported capabilities."));
      return;
    }
    if (g_str_equal (capability, "service.snapshot.v1"))
      has_snapshot = TRUE;
  }
  if (!has_snapshot) {
    probe_finish_details (probe, _("Update needed"), _("Install the latest updates, then reopen Settings."),
                          _("The manager does not provide the required status capability."));
    return;
  }
  g_autoptr(NorviPanelContent) self = probe_get_content (probe);
  if (!self) {
    probe_free (probe);
    return;
  }
  g_clear_pointer (&self->capabilities, g_variant_unref);
  self->capabilities = g_variant_ref (capabilities);
  g_clear_pointer (&self->limits, g_variant_unref);
  self->limits = g_variant_ref (limits);
  if (!self->snapshot_subscription)
    self->snapshot_subscription = g_dbus_connection_signal_subscribe (
      probe->connection, probe->owner, self->spec->bus_name, "SnapshotChanged",
      self->spec->object_path, NULL, G_DBUS_SIGNAL_FLAGS_NONE, snapshot_changed, self, NULL);
  g_dbus_connection_call (probe->connection, probe->owner, self->spec->object_path,
                          self->spec->bus_name, "GetSnapshot", NULL, G_VARIANT_TYPE ("(stbssssb)"),
                          G_DBUS_CALL_FLAGS_NO_AUTO_START, 3000, probe->cancellable, snapshot_ready, probe);
}

void
norvi_panel_content_select_application (NorviPanelContent *self, const char *desktop_id)
{
  g_return_if_fail (NORVI_IS_PANEL_CONTENT (self));
  g_return_if_fail (desktop_id != NULL);
  /* Shell and desktop launchers carry the ".desktop" suffix; the icon
   * service catalogues applications by their suffix-free desktop IDs. */
  g_autofree char *id = g_strdup (desktop_id);
  if (g_str_has_suffix (id, ".desktop")) id[strlen (id) - strlen (".desktop")] = '\0';
  norvi_panel_content_select_section (self, "applications");
  if (self->workflow) norvi_workflow_select_application (self->workflow, id);
}

void
norvi_panel_content_cancel (NorviPanelContent *self)
{
  g_return_if_fail (NORVI_IS_PANEL_CONTENT (self));
  self->generation++;
  if (self->request)
    g_cancellable_cancel (self->request);
  g_clear_object (&self->request);
}

static void
show_service_unavailable (NorviPanelContent *self)
{
  self->backend_ready = FALSE;
  norvi_workflow_clear (self->workflow);
  set_status (self, _("Unavailable"), _("These controls could not be opened. Try again, or open Diagnostics from the menu."));
  adw_action_row_set_subtitle (self->readiness_row, _("Unavailable"));
  clear_health_rows (self);
  gtk_widget_set_sensitive (GTK_WIDGET (self->retry_button), TRUE);
}

static void
show_service_checking (NorviPanelContent *self)
{
  norvi_workflow_set_ready (self->workflow, FALSE);
  clear_health_rows (self);
  adw_action_row_set_subtitle (self->readiness_row, _("Loading settings…"));
  set_status (self, _("Loading settings…"), "");
  gtk_widget_set_sensitive (GTK_WIDGET (self->retry_button), FALSE);
}

static void
probe_backend (NorviPanelContent *self)
{
  norvi_panel_content_cancel (self);
  if (!self->connection || !self->owner) {
    show_service_unavailable (self);
    return;
  }
  if (self->backend_ready) norvi_workflow_set_revalidating (self->workflow, TRUE);
  else show_service_checking (self);
  self->request = g_cancellable_new ();
  Probe *probe = g_new0 (Probe, 1);
  g_weak_ref_init (&probe->content, self);
  probe->cancellable = g_object_ref (self->request);
  probe->generation = self->generation;
  probe->connection = g_object_ref (self->connection);
  probe->owner = g_strdup (self->owner);
  g_dbus_connection_call (probe->connection, probe->owner, self->spec->object_path,
                          self->spec->bus_name, "GetCapabilities", NULL, G_VARIANT_TYPE ("(uuasa{su})"),
                          G_DBUS_CALL_FLAGS_NO_AUTO_START, 3000, probe->cancellable, capabilities_ready, probe);
}

static gboolean
refresh_backend (gpointer data)
{
  NorviPanelContent *self = NORVI_PANEL_CONTENT (data);
  self->refresh_source = 0;
  probe_backend (self);
  return G_SOURCE_REMOVE;
}

static void
snapshot_changed (GDBusConnection *connection, const char *sender,
                   const char *object_path, const char *interface,
                   const char *signal, GVariant *parameters, gpointer data)
{
  NorviPanelContent *self = NORVI_PANEL_CONTENT (data);
  (void) object_path;
  (void) interface;
  (void) signal;
  if (connection != self->connection || g_strcmp0 (sender, self->owner) != 0 ||
      !g_variant_is_of_type (parameters, G_VARIANT_TYPE ("(t)")))
    return;
  guint64 revision;
  g_variant_get (parameters, "(t)", &revision);
  if (self->revision_seen && revision <= self->minimum_revision)
    return;
  self->minimum_revision = revision;
  self->revision_seen = TRUE;
  /* Invalidate immediately; one scheduled refresh coalesces a signal burst.
   * A ready panel keeps its content in place and only pauses actions, so a
   * background refresh never blanks the page or takes focus from search. */
  norvi_panel_content_cancel (self);
  if (self->backend_ready) norvi_workflow_set_revalidating (self->workflow, TRUE);
  else show_service_checking (self);
  if (!self->refresh_source)
    self->refresh_source = g_timeout_add (50, refresh_backend, self);
}

static void
clear_backend_binding (NorviPanelContent *self)
{
  norvi_workflow_clear (self->workflow);
  g_clear_pointer (&self->capabilities, g_variant_unref);
  g_clear_pointer (&self->limits, g_variant_unref);
  if (self->refresh_source) {
    g_source_remove (self->refresh_source);
    self->refresh_source = 0;
  }
  if (self->snapshot_subscription) {
    g_dbus_connection_signal_unsubscribe (self->connection, self->snapshot_subscription);
    self->snapshot_subscription = 0;
  }
  g_clear_object (&self->connection);
  g_clear_pointer (&self->owner, g_free);
  self->minimum_revision = 0;
  self->revision_seen = FALSE;
}

static gboolean
can_auto_activate (NorviPanelContent *self)
{
  return !self->owner && !self->activation_attempted &&
         g_strcmp0 (g_getenv ("NORVI_READINESS_TEST"), "1") != 0 &&
         g_strcmp0 (g_getenv ("NORVI_SETTINGS_PREVIEW"), "1") != 0;
}

static void
backend_appeared (GDBusConnection *connection, const char *name,
                  const char *owner, gpointer data)
{
  NorviPanelContent *self = NORVI_PANEL_CONTENT (data);
  (void) name;
  norvi_panel_content_cancel (self);
  if (self->owner)
    clear_backend_binding (self);
  self->connection = g_object_ref (connection);
  self->owner = g_strdup (owner);
  self->activation_attempted = FALSE;
  probe_backend (self);
}

static void
backend_vanished (GDBusConnection *connection, const char *name, gpointer data)
{
  NorviPanelContent *self = NORVI_PANEL_CONTENT (data);
  (void) name;
  gboolean had_owner = self->owner != NULL;
  norvi_panel_content_cancel (self);
  if (!had_owner && can_auto_activate (self)) {
    /* Service is simply waking on demand: activate quietly without flashing an
     * unavailable banner or clearing pre-seeded UI state. */
    start_activation (self, connection);
    return;
  }
  clear_backend_binding (self);
  show_service_unavailable (self);
  start_activation (self, connection);
}

static void
activation_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  Probe *probe = data; g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), result, &error);
  g_autoptr(NorviPanelContent) self = probe_get_content (probe);
  if (!self) { probe_free (probe); return; }
  if (!reply) {
    if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) { probe_free (probe); return; }
    probe_finish_details (probe, _("Unavailable"),
                          _("These controls could not be opened. Install the latest updates, then try again."), error->message);
    return;
  }
  probe_finish (probe, _("Opening…"), "");
}

static void
activate_on_bus (Probe *probe)
{
  g_autoptr(NorviPanelContent) self = probe_get_content (probe);
  if (!self) { probe_free (probe); return; }
  g_dbus_connection_call (probe->connection, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                          "org.freedesktop.DBus", "StartServiceByName",
                          g_variant_new ("(su)", self->spec->bus_name, 0u), G_VARIANT_TYPE ("(u)"),
                          G_DBUS_CALL_FLAGS_NO_AUTO_START, 25000, probe->cancellable, activation_ready, probe);
}

static void
activation_bus_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  (void) source; Probe *probe = data; g_autoptr(GError) error = NULL;
  probe->connection = g_bus_get_finish (result, &error);
  if (!probe->connection) { probe_error (probe, error); return; }
  activate_on_bus (probe);
}

static void
start_activation (NorviPanelContent *self, GDBusConnection *connection)
{
  if (self->owner || self->activation_attempted ||
      g_strcmp0 (g_getenv ("NORVI_READINESS_TEST"), "1") == 0 ||
      g_strcmp0 (g_getenv ("NORVI_SETTINGS_PREVIEW"), "1") == 0) return;
  self->activation_attempted = TRUE; norvi_panel_content_cancel (self);
  self->request = g_cancellable_new ();
  Probe *probe = g_new0 (Probe, 1); g_weak_ref_init (&probe->content, self);
  probe->cancellable = g_object_ref (self->request); probe->generation = self->generation;
  probe->connection = connection ? g_object_ref (connection) : NULL;
  set_status (self, _("Opening…"), "");
  gtk_widget_set_sensitive (GTK_WIDGET (self->retry_button), FALSE);
  if (probe->connection) activate_on_bus (probe);
  else g_bus_get (G_BUS_TYPE_SESSION, probe->cancellable, activation_bus_ready, probe);
}

static void
retry_clicked (GtkButton *button, NorviPanelContent *self)
{
  (void) button;
  if (!self->owner) { self->activation_attempted = FALSE; start_activation (self, NULL); }
  else probe_backend (self);
}

static void
norvi_panel_content_dispose (GObject *object)
{
  NorviPanelContent *self = NORVI_PANEL_CONTENT (object);
  g_clear_weak_pointer (&self->last_toast);
  g_clear_handle_id (&self->status_reveal_source, g_source_remove);
  if (self->name_watch) {
    g_bus_unwatch_name (self->name_watch);
    self->name_watch = 0;
  }
  norvi_panel_content_cancel (self);
  clear_backend_binding (self);
  if (self->sections) {
    g_signal_handlers_disconnect_by_func (self->sections, section_stack_changed, self);
    self->sections = NULL;
  }
  g_clear_pointer (&self->section_clamps, g_ptr_array_unref);
  g_clear_object (&self->workflow);
  G_OBJECT_CLASS (norvi_panel_content_parent_class)->dispose (object);
}

static void
norvi_panel_content_class_init (NorviPanelContentClass *klass)
{
  G_OBJECT_CLASS (klass)->dispose = norvi_panel_content_dispose;
}

static void
norvi_panel_content_init (NorviPanelContent *self)
{
  gtk_orientable_set_orientation (GTK_ORIENTABLE (self), GTK_ORIENTATION_VERTICAL);
}

static void
section_stack_changed (GtkStack *stack, GParamSpec *pspec, NorviPanelContent *self)
{
  (void) pspec;
  if (!gtk_stack_get_visible_child (stack))
    return;
  const char *section = gtk_stack_get_visible_child_name (stack);
  gboolean primary = FALSE; guint sections = 0;
  for (GtkWidget *button = gtk_widget_get_first_child (GTK_WIDGET (self->navigation));
       button; button = gtk_widget_get_next_sibling (button)) {
    const char *id = g_object_get_data (G_OBJECT (button), "section-id");
    gboolean selected = !g_strcmp0 (id, section);
    gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (button), selected);
    primary |= selected; sections++;
  }
  gtk_widget_set_visible (GTK_WIDGET (self->back_button), !primary);
  /* A single main section needs no switcher. */
  gtk_widget_set_visible (GTK_WIDGET (self->navigation), primary && sections > 1);
  GtkStackPage *page = gtk_stack_get_page (stack, gtk_stack_get_visible_child (stack));
  adw_window_title_set_title (self->window_title, primary ? _(self->spec->title) : gtk_stack_page_get_title (page));
  adw_window_title_set_subtitle (self->window_title, primary ? "" : _(self->spec->title));
}

static void
section_button_toggled (GtkToggleButton *button, NorviPanelContent *self)
{
  if (gtk_toggle_button_get_active (button))
    norvi_panel_content_select_section (self, g_object_get_data (G_OBJECT (button), "section-id"));
}

static void
add_navigation_button (NorviPanelContent *self, const char *section, const char *title)
{
  GtkWidget *button = gtk_toggle_button_new_with_label (title);
  GtkWidget *first = gtk_widget_get_first_child (GTK_WIDGET (self->navigation));
  if (first)
    gtk_toggle_button_set_group (GTK_TOGGLE_BUTTON (button), GTK_TOGGLE_BUTTON (first));
  gtk_widget_set_hexpand (button, TRUE);
  g_object_set_data_full (G_OBJECT (button), "section-id", g_strdup (section), g_free);
  g_signal_connect_object (button, "toggled", G_CALLBACK (section_button_toggled), self, 0);
  gtk_box_append (self->navigation, button);
}

static void
back_clicked (GtkButton *button, NorviPanelContent *self)
{
  (void) button;
  norvi_panel_content_select_section (self, self->spec == &wallpaper_spec ? "displays" : "applications");
}

static void
section_action (GSimpleAction *action, GVariant *parameter, NorviPanelContent *self)
{
  (void) action;
  norvi_panel_content_select_section (self, g_variant_get_string (parameter, NULL));
}

static void
status_action (GSimpleAction *action, GVariant *parameter, NorviPanelContent *self)
{
  (void) action;
  (void) parameter;
  retry_clicked (self->retry_button, self);
}

static void
append_section_menu (GMenu *menu, const char *title, const char *section)
{
  g_autoptr(GMenuItem) item = g_menu_item_new (title, NULL);
  g_menu_item_set_action_and_target (item, "panel.section", "s", section);
  g_menu_append_item (menu, item);
}

static GtkWidget *
create_more_menu (NorviPanelContent *self)
{
  g_autoptr(GSimpleActionGroup) actions = g_simple_action_group_new ();
  g_autoptr(GSimpleAction) section = g_simple_action_new ("section", G_VARIANT_TYPE_STRING);
  g_signal_connect_object (section, "activate", G_CALLBACK (section_action), self, 0);
  g_action_map_add_action (G_ACTION_MAP (actions), G_ACTION (section));
  g_autoptr(GSimpleAction) status = g_simple_action_new ("status", NULL);
  g_signal_connect_object (status, "activate", G_CALLBACK (status_action), self, 0);
  g_action_map_add_action (G_ACTION_MAP (actions), G_ACTION (status));
  gtk_widget_insert_action_group (GTK_WIDGET (self), "panel", G_ACTION_GROUP (actions));
  g_autoptr(GMenu) menu = g_menu_new ();
  if (self->spec == &icons_spec) {
    append_section_menu (menu, _("Browse icons…"), "library");
    append_section_menu (menu, _("Previous icons…"), "history");
    append_section_menu (menu, _("Backups and recovery…"), "backups");
  }
  append_section_menu (menu, _("Diagnostics…"), "health");
  g_menu_append (menu, _("Check service status"), "panel.status");
  GtkWidget *button = gtk_menu_button_new ();
  gtk_menu_button_set_icon_name (GTK_MENU_BUTTON (button), "view-more-symbolic");
  gtk_menu_button_set_menu_model (GTK_MENU_BUTTON (button), G_MENU_MODEL (menu));
  gtk_widget_set_tooltip_text (button, _("More options"));
  gtk_accessible_update_property (GTK_ACCESSIBLE (button), GTK_ACCESSIBLE_PROPERTY_LABEL, _("More options"), -1);
  self->more_button = GTK_MENU_BUTTON (button);
  return button;
}

static void
workflow_section_requested (NorviWorkflow *workflow, const char *section, NorviPanelContent *self)
{
  (void) workflow;
  norvi_panel_content_select_section (self, section);
}

/* A single transient notice: a newer one replaces the previous toast. */
static void
workflow_toast (NorviWorkflow *workflow, const char *message, guint seconds, NorviPanelContent *self)
{
  (void) workflow;
  if (!self->toasts || !message || !*message) return;
  if (self->last_toast) adw_toast_dismiss (self->last_toast);
  AdwToast *toast = adw_toast_new (message);
  adw_toast_set_timeout (toast, seconds);
  g_set_weak_pointer (&self->last_toast, toast);
  adw_toast_overlay_add_toast (self->toasts, toast);
}

GtkWidget *
norvi_panel_content_new (const char *panel_id)
{
  g_return_val_if_fail (g_strcmp0 (panel_id, "wallpaper") == 0 || g_strcmp0 (panel_id, "icons") == 0, NULL);
  NorviPanelContent *self = g_object_new (NORVI_TYPE_PANEL_CONTENT, NULL);
  self->spec = g_strcmp0 (panel_id, "wallpaper") == 0 ? &wallpaper_spec : &icons_spec;
  self->workflow = norvi_workflow_new (panel_id);
  g_signal_connect_object (self->workflow, "section-requested", G_CALLBACK (workflow_section_requested), self, 0);
  g_signal_connect_object (self->workflow, "toast-requested", G_CALLBACK (workflow_toast), self, 0);
  GtkWidget *toolbar = adw_toolbar_view_new ();
  self->toolbar_view = toolbar;
  GtkWidget *header = adw_header_bar_new ();
  self->header_bar = ADW_HEADER_BAR (header);
  self->window_title = ADW_WINDOW_TITLE (adw_window_title_new (_(self->spec->title), NULL));
  adw_header_bar_set_title_widget (ADW_HEADER_BAR (header), GTK_WIDGET (self->window_title));
  self->back_button = GTK_BUTTON (gtk_button_new_from_icon_name ("go-previous-symbolic"));
  gtk_widget_set_tooltip_text (GTK_WIDGET (self->back_button), _("Back"));
  gtk_accessible_update_property (GTK_ACCESSIBLE (self->back_button), GTK_ACCESSIBLE_PROPERTY_LABEL, _("Back"), -1);
  gtk_widget_set_visible (GTK_WIDGET (self->back_button), FALSE);
  g_signal_connect_object (self->back_button, "clicked", G_CALLBACK (back_clicked), self, 0);
  adw_header_bar_pack_start (ADW_HEADER_BAR (header), GTK_WIDGET (self->back_button));
  adw_header_bar_pack_end (ADW_HEADER_BAR (header), create_more_menu (self));
  adw_toolbar_view_add_top_bar (ADW_TOOLBAR_VIEW (toolbar), header);
  GtkWidget *body = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  GtkWidget *banner = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 12);
  self->status_banner = banner;
  gtk_widget_set_visible (banner, FALSE);
  gtk_widget_set_margin_start (banner, 24);
  gtk_widget_set_margin_end (banner, 24);
  gtk_widget_set_margin_top (banner, 12);
  gtk_widget_set_margin_bottom (banner, 12);
  gtk_box_append (GTK_BOX (banner), gtk_image_new_from_icon_name ("dialog-information-symbolic"));
  GtkWidget *status = gtk_box_new (GTK_ORIENTATION_VERTICAL, 3);
  gtk_widget_set_hexpand (status, TRUE);
  self->status_title = GTK_LABEL (label_new (_("Loading settings…"), "heading"));
  self->status_detail = GTK_LABEL (label_new ("", "caption"));
  gtk_box_append (GTK_BOX (status), GTK_WIDGET (self->status_title));
  gtk_box_append (GTK_BOX (status), GTK_WIDGET (self->status_detail));
  gtk_box_append (GTK_BOX (banner), status);
  self->retry_button = GTK_BUTTON (gtk_button_new_with_label (_("Retry")));
  gtk_widget_set_valign (GTK_WIDGET (self->retry_button), GTK_ALIGN_CENTER);
  g_signal_connect (self->retry_button, "clicked", G_CALLBACK (retry_clicked), self);
  gtk_box_append (GTK_BOX (banner), GTK_WIDGET (self->retry_button));
  gtk_box_append (GTK_BOX (body), banner);
  self->status_separator = gtk_separator_new (GTK_ORIENTATION_HORIZONTAL);
  gtk_widget_set_visible (self->status_separator, FALSE);
  gtk_box_append (GTK_BOX (body), self->status_separator);
  self->sections = GTK_STACK (gtk_stack_new ());
  gtk_stack_set_transition_type (self->sections, GTK_STACK_TRANSITION_TYPE_NONE);
  gtk_stack_set_hhomogeneous (self->sections, FALSE);
  gtk_stack_set_vhomogeneous (self->sections, FALSE);
  gtk_widget_set_vexpand (GTK_WIDGET (self->sections), TRUE);
  self->navigation = GTK_BOX (gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0));
  gtk_widget_add_css_class (GTK_WIDGET (self->navigation), "linked");
  gtk_widget_set_halign (GTK_WIDGET (self->navigation), GTK_ALIGN_CENTER);
  gtk_widget_set_margin_top (GTK_WIDGET (self->navigation), 12);
  gtk_widget_set_margin_start (GTK_WIDGET (self->navigation), 24);
  gtk_widget_set_margin_end (GTK_WIDGET (self->navigation), 24);
  gtk_box_append (GTK_BOX (body), GTK_WIDGET (self->navigation));
  gtk_box_append (GTK_BOX (body), GTK_WIDGET (self->sections));
  if (self->spec == &wallpaper_spec) {
    wallpaper_displays (self);
    wallpaper_library (self);
    add_navigation_button (self, "displays", _("Wallpaper"));
    add_navigation_button (self, "library", _("Library"));
  } else {
    icons_applications (self);
    icons_library (self);
    icons_history (self);
    icons_backups (self);
    add_navigation_button (self, "applications", _("Applications"));
  }
  health_section (self);
  g_signal_connect (self->sections, "notify::visible-child", G_CALLBACK (section_stack_changed), self);
  section_stack_changed (self->sections, NULL, self);
  self->toasts = ADW_TOAST_OVERLAY (adw_toast_overlay_new ());
  adw_toast_overlay_set_child (self->toasts, body);
  adw_toolbar_view_set_content (ADW_TOOLBAR_VIEW (toolbar), GTK_WIDGET (self->toasts));
  gtk_widget_set_vexpand (toolbar, TRUE);
  gtk_box_append (GTK_BOX (self), toolbar);
  set_status (self, _("Loading settings…"), "");
  self->name_watch = g_bus_watch_name (G_BUS_TYPE_SESSION, self->spec->bus_name,
                                      G_BUS_NAME_WATCHER_FLAGS_NONE, backend_appeared,
                                      backend_vanished, self, NULL);
  return GTK_WIDGET (self);
}

void
norvi_panel_content_set_embedded (NorviPanelContent *self, gboolean embedded)
{
  g_return_if_fail (NORVI_IS_PANEL_CONTENT (self));
  /* Embedded in Appearance: match the surrounding groups' width, drop
   * the panel's own overflow menu and window title buttons, and size to
   * natural height so a taller window does not stretch a gap into the
   * section. Top-level panels (Icons) keep standard window controls. */
  if (self->header_bar) {
    adw_header_bar_set_show_start_title_buttons (self->header_bar, !embedded);
    adw_header_bar_set_show_end_title_buttons (self->header_bar, !embedded);
  }
  if (self->more_button) gtk_widget_set_visible (GTK_WIDGET (self->more_button), !embedded);
  if (self->sections) gtk_widget_set_vexpand (GTK_WIDGET (self->sections), !embedded);
  if (self->toolbar_view) gtk_widget_set_vexpand (self->toolbar_view, !embedded);
  gtk_widget_set_valign (GTK_WIDGET (self), embedded ? GTK_ALIGN_START : GTK_ALIGN_FILL);
  if (self->section_clamps)
    for (guint i = 0; i < self->section_clamps->len; i++) {
      AdwClamp *clamp = ADW_CLAMP (g_ptr_array_index (self->section_clamps, i));
      adw_clamp_set_maximum_size (clamp, embedded ? 100000 : 880);
      GtkWidget *child = adw_clamp_get_child (clamp);
      gtk_widget_set_margin_start (child, embedded ? 0 : 24);
      gtk_widget_set_margin_end (child, embedded ? 0 : 24);
    }
  /* Appearance's PreferencesPage owns vertical scrolling. An inner scroller
   * reports only its scrollbar minimum unless its content participates in
   * measurement; sizing the embedded panel naturally otherwise clips the
   * entire overview to that minimum. Library keeps its own bounded grid. */
  for (GtkWidget *page = gtk_widget_get_first_child (GTK_WIDGET (self->sections));
       page; page = gtk_widget_get_next_sibling (page))
    if (GTK_IS_SCROLLED_WINDOW (page)) {
      gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (page), GTK_POLICY_NEVER,
                                      embedded ? GTK_POLICY_NEVER : GTK_POLICY_AUTOMATIC);
      gtk_scrolled_window_set_propagate_natural_height (GTK_SCROLLED_WINDOW (page), embedded);
    }
  norvi_workflow_set_embedded (self->workflow, embedded);
}

gboolean
norvi_panel_content_select_section (NorviPanelContent *self, const char *section)
{
  g_return_val_if_fail (NORVI_IS_PANEL_CONTENT (self), FALSE);
  if (!self->sections)
    return FALSE;
  if (self->spec == &wallpaper_spec && !g_strcmp0 (section, "rotation"))
    section = "displays";
  if (!gtk_stack_get_child_by_name (self->sections, section))
    return FALSE;
  gtk_stack_set_visible_child_name (self->sections, section);
  return TRUE;
}

GVariant *
norvi_panel_content_dup_status (NorviPanelContent *self)
{
  g_return_val_if_fail (NORVI_IS_PANEL_CONTENT (self), NULL);
  return g_variant_ref_sink (g_variant_new ("(ssssss)",
                                           self->spec->id,
                                           gtk_label_get_text (self->status_title),
                                           adw_action_row_get_subtitle (self->readiness_row),
                                           adw_action_row_get_subtitle (self->runtime_row),
                                           adw_action_row_get_subtitle (self->installed_row),
                                           adw_action_row_get_subtitle (self->revision_row)));
}

GVariant *
norvi_panel_content_dup_workflow_details (NorviPanelContent *self)
{
  return norvi_workflow_dup_details (self->workflow);
}

GVariant *
norvi_panel_content_dup_workflow (NorviPanelContent *self)
{
  g_return_val_if_fail (NORVI_IS_PANEL_CONTENT (self), NULL);
  return norvi_workflow_dup_state (self->workflow);
}

gboolean
norvi_panel_content_workflow_select (NorviPanelContent *self, const char *id)
{
  return norvi_workflow_select (self->workflow, id);
}

gboolean
norvi_panel_content_workflow_exercise (NorviPanelContent *self, const char *action, const char *fixture)
{
  return norvi_workflow_exercise (self->workflow, action, fixture);
}
