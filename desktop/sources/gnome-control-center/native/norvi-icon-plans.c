/* SPDX-License-Identifier: GPL-2.0-or-later */
#define _GNU_SOURCE
#include "norvi-icon-plans.h"
#include <gio/gfiledescriptorbased.h>
#include <gio/gunixinputstream.h>
#include <gio/gunixoutputstream.h>
#include <glib/gi18n.h>
#include <glib/gstdio.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <string.h>
#include <errno.h>

#define PLAN "tech.norvi.IconPlan1"
#define BATCH "tech.norvi.IconBatchResult1"
#define ASSET "tech.norvi.SettingsAsset1"
#define PROPERTIES "org.freedesktop.DBus.Properties"
#define MAX_BUNDLE_BYTES (256u * 1024u * 1024u)
enum { SETS, BACKUPS, MAINTENANCE, N_VIEWS };

typedef struct {
  GtkWidget *box;
  GtkListBox *items;
  GtkLabel *summary, *warnings, *feedback;
  GtkButton *previous, *next, *apply;
  char *path, *interface, *cursor, *next_cursor;
  GPtrArray *trail;
  guint serial;
  gboolean can_apply, page_ready;
} Review;

struct _NorviIconPlans {
  GObject parent_instance;
  NorviManagerClient *client;
  GCancellable *cancellable;
  GtkWidget *pages[N_VIEWS];
  Review reviews[N_VIEWS];
  GtkListBox *sets;
  GtkLabel *sets_status;
  GtkButton *sets_refresh, *sets_previous, *sets_next, *save_set, *delete_set, *preview_set, *restore;
  GtkButton *import, *export, *maintenance;
  AdwComboRow *sets_scope, *backup_scope;
  AdwDialog *dialog;
  char *selection, *selected_set, *selected_set_name, *set_cursor, *set_next_cursor;
  GPtrArray *set_trail;
  guint epoch, set_serial;
  gboolean file_busy, checking_name, test_replace;
};
G_DEFINE_TYPE (NorviIconPlans, norvi_icon_plans, G_TYPE_OBJECT)
enum { OPERATION_COMPLETED, SNAPSHOT_REFRESH_REQUESTED, N_SIGNALS };
static guint signals[N_SIGNALS];

typedef struct {
  GWeakRef plans;
  guint epoch, generation, view, serial;
  guint examined;
  guint64 revision, bytes;
  char *kind, *path, *target, *sha256;
  char **selection;
  GFile *file;
  GtkEntry *entry;
  NorviManagerClient *resource_client;
} Request;

typedef struct {
  int fd;
  guint64 bytes;
  char *sha256;
  GFile *destination;
} ExportJob;

static void update_controls (NorviIconPlans *self);
static void refresh_sets (NorviIconPlans *self);
static void load_review_page (NorviIconPlans *self, guint view);
static void start_operation (NorviIconPlans *self, const char *method, const char *capability,
                              GVariant *arguments, GUnixFDList *fds, Request *request);
static gboolean exercise_response (NorviIconPlans *self, const char *response);

static void
request_free (Request *request)
{
  if (request->resource_client && request->generation == norvi_manager_client_generation (request->resource_client))
    norvi_manager_client_resource_unref (request->resource_client, request->path);
  g_clear_object (&request->resource_client);
  g_weak_ref_clear (&request->plans);
  g_free (request->kind); g_free (request->path); g_free (request->target); g_free (request->sha256);
  g_strfreev (request->selection); g_clear_object (&request->file); g_free (request);
}
G_DEFINE_AUTOPTR_CLEANUP_FUNC (Request, request_free)

static Request *
request_new (NorviIconPlans *self, const char *kind, guint view)
{
  Request *request = g_new0 (Request, 1);
  g_weak_ref_init (&request->plans, self); request->epoch = self->epoch;
  request->generation = norvi_manager_client_generation (self->client);
  request->kind = g_strdup (kind); request->view = view;
  request->revision = norvi_manager_client_revision (self->client);
  return request;
}

static NorviIconPlans *
request_get (Request *request)
{
  NorviIconPlans *self = g_weak_ref_get (&request->plans);
  if (!self) return NULL;
  if (request->epoch != self->epoch || request->generation != norvi_manager_client_generation (self->client) ||
      (g_str_equal (request->kind, "sets-page") && request->serial != self->set_serial) ||
      ((g_str_equal (request->kind, "review-page") || g_str_equal (request->kind, "plan-properties")) &&
       request->serial != self->reviews[request->view].serial)) g_clear_object (&self);
  return self;
}

static guint
limit (NorviIconPlans *self, const char *name, guint maximum)
{
  return norvi_manager_client_limit (self->client, name, maximum);
}

static gboolean
can_operate (NorviIconPlans *self, const char *capability)
{
  return !self->file_busy && !self->checking_name && norvi_manager_client_has (self->client, capability) &&
      norvi_manager_client_has (self->client, "operations.v1") && !norvi_manager_client_busy (self->client);
}

static void
feedback (NorviIconPlans *self, guint view, const char *message)
{
  gtk_label_set_text (self->reviews[view].feedback, message ? message : "");
}

static GtkLabel *
label_new (const char *text)
{
  GtkLabel *label = GTK_LABEL (gtk_label_new (text));
  gtk_label_set_wrap (label, TRUE); gtk_label_set_xalign (label, 0);
  gtk_widget_add_css_class (GTK_WIDGET (label), "dim-label"); return label;
}

static AdwPreferencesGroup *
group_new (const char *title, const char *description)
{
  AdwPreferencesGroup *group = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
  adw_preferences_group_set_title (group, title);
  if (description) adw_preferences_group_set_description (group, description);
  return group;
}

static GtkButton *
button_new (NorviIconPlans *self, const char *label, GCallback callback, guint view)
{
  GtkButton *button = GTK_BUTTON (gtk_button_new_with_label (label));
  g_object_set_data (G_OBJECT (button), "view", GUINT_TO_POINTER (view));
  g_signal_connect_object (button, "clicked", callback, self, 0); return button;
}

static AdwActionRow *
row_new (const char *title, const char *subtitle)
{
  AdwActionRow *row = ADW_ACTION_ROW (adw_action_row_new ());
  adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (row), FALSE);
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), title);
  adw_action_row_set_subtitle (row, subtitle ? subtitle : "");
  adw_action_row_set_subtitle_lines (row, 0); return row;
}

static void
clear_list (GtkListBox *list)
{
  GtkWidget *child;
  while ((child = gtk_widget_get_first_child (GTK_WIDGET (list)))) gtk_list_box_remove (list, child);
}

static char **
scope_selection (NorviIconPlans *self, AdwComboRow *scope)
{
  if (adw_combo_row_get_selected (scope) == 0) return g_new0 (char *, 1);
  if (!self->selection) return NULL;
  char **ids = g_new0 (char *, 2); ids[0] = g_strdup (self->selection); return ids;
}

static GtkWindow *
parent_window (NorviIconPlans *self, guint view)
{
  GtkRoot *root = gtk_widget_get_root (self->pages[view]);
  return GTK_IS_WINDOW (root) ? GTK_WINDOW (root) : NULL;
}

static void
review_clear (NorviIconPlans *self, Review *review)
{
  if (review->path && self->client) norvi_manager_client_resource_unref (self->client, review->path);
  review->serial++; review->can_apply = review->page_ready = FALSE;
  g_clear_pointer (&review->path, g_free); g_clear_pointer (&review->interface, g_free);
  g_clear_pointer (&review->cursor, g_free); g_clear_pointer (&review->next_cursor, g_free);
  g_ptr_array_set_size (review->trail, 0); clear_list (review->items);
  gtk_label_set_text (review->summary, _("No changes have been prepared.")); gtk_label_set_text (review->warnings, "");
}

static void
review_page_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = norvi_manager_client_call_finish (NORVI_MANAGER_CLIENT (source), result, NULL, &error);
  g_autoptr(NorviIconPlans) self = request_get (request);
  if (!self) return;
  Review *review = &self->reviews[request->view];
  if (!reply) { review->can_apply = FALSE; feedback (self, request->view, error->message); update_controls (self); return; }
  g_autoptr(GVariant) items = g_variant_get_child_value (reply, 0);
  g_autoptr(GVariant) cursor_value = g_variant_get_child_value (reply, 1);
  const char *cursor = g_variant_get_string (cursor_value, NULL);
  if (g_variant_get_size (reply) > 1024 * 1024 || g_variant_n_children (items) > limit (self, "page-items", 100) || strlen (cursor) > 2048) {
    review->can_apply = FALSE; feedback (self, request->view, _("The service returned an invalid review page.")); update_controls (self); return;
  }
  g_autoptr(GPtrArray) rows = g_ptr_array_new_with_free_func (g_object_unref);
  GVariantIter iter; const char *id, *name, *action, *code, *message;
  g_variant_iter_init (&iter, items);
  if (g_str_equal (review->interface, PLAN)) {
    while (g_variant_iter_next (&iter, "(&s&s&s&s&s)", &id, &name, &action, &code, &message)) {
      if (strlen (id) > 512 || strlen (name) > 512 || strlen (action) > 128 || strlen (code) > 128 || strlen (message) > 4096) goto invalid;
      g_autofree char *title = *name ? g_strdup_printf ("%s%s%s", name, *id ? " — " : "", id) : g_strdup (*id ? id : _("Maintenance"));
      g_autofree char *subtitle = g_strdup_printf ("%s%s%s%s%s", action, *code ? ": " : "", code, *message ? "\n" : "", message);
      g_ptr_array_add (rows, g_object_ref_sink (row_new (title, subtitle)));
    }
  } else {
    g_autoptr(GVariant) warnings = NULL;
    while (g_variant_iter_next (&iter, "(&s&s&s&s@as)", &id, &action, &code, &message, &warnings)) {
      if (strlen (id) > 512 || strlen (action) > 128 || strlen (code) > 128 || strlen (message) > 4096 ||
          (!g_str_equal (action, "succeeded") && !g_str_equal (action, "skipped") && !g_str_equal (action, "failed") && !g_str_equal (action, "not-started")) ||
          g_variant_n_children (warnings) > limit (self, "plan-warning-items", 64)) goto invalid;
      g_autoptr(GString) text = g_string_new (NULL);
      g_string_append_printf (text, "%s%s%s%s%s", action, *code ? ": " : "", code, *message ? "\n" : "", message);
      GVariantIter warning_iter; const char *warning;
      g_variant_iter_init (&warning_iter, warnings);
      while (g_variant_iter_next (&warning_iter, "&s", &warning)) {
        if (strlen (warning) > 4096) goto invalid;
        if (*warning) { g_string_append_c (text, '\n'); g_string_append (text, warning); }
      }
      g_ptr_array_add (rows, g_object_ref_sink (row_new (*id ? id : _("Application"), text->str)));
      g_clear_pointer (&warnings, g_variant_unref);
    }
  }
  clear_list (review->items);
  for (guint i = 0; i < rows->len; i++) gtk_list_box_append (review->items, g_ptr_array_index (rows, i));
  g_free (review->next_cursor); review->next_cursor = g_strdup (cursor);
  review->page_ready = TRUE;
  update_controls (self); return;
invalid:
  review->can_apply = FALSE; feedback (self, request->view, _("The service returned invalid per-application review data.")); update_controls (self);
}

static void
load_review_page (NorviIconPlans *self, guint view)
{
  Review *review = &self->reviews[view]; if (!review->path || !review->interface) return;
  review->page_ready = FALSE; update_controls (self);
  Request *request = request_new (self, "review-page", view); request->serial = ++review->serial;
  norvi_manager_client_call (self->client, review->path, review->interface, "GetPage",
      g_variant_new ("(su)", review->cursor ? review->cursor : "", limit (self, "page-items", 100)),
      g_str_equal (review->interface, PLAN) ? G_VARIANT_TYPE ("(a(sssss)s)") : G_VARIANT_TYPE ("(a(ssssas)s)"), NULL, review_page_ready, request);
}

static void
plan_properties_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = norvi_manager_client_call_finish (NORVI_MANAGER_CLIENT (source), result, NULL, &error);
  g_autoptr(NorviIconPlans) self = request_get (request);
  if (!self) return;
  Review *review = &self->reviews[request->view];
  if (!reply) { feedback (self, request->view, error->message); return; }
  g_autoptr(GVariant) props = g_variant_get_child_value (reply, 0);
  const char *kind; guint64 revision; guint count; gboolean can_apply;
  g_autoptr(GVariant) warnings = g_variant_lookup_value (props, "Warnings", G_VARIANT_TYPE ("a(ss)"));
  const char *expected = request->view == MAINTENANCE ? "maintenance-preview" :
      g_str_equal (request->target, "PrepareSetApply") ? "set-apply" :
      g_str_equal (request->target, "PrepareBulkRestore") ? "bulk-restore" : "bundle-import";
  if (g_variant_n_children (props) > 8 || !g_variant_lookup (props, "Kind", "&s", &kind) || !g_str_equal (kind, expected) ||
      !g_variant_lookup (props, "Revision", "t", &revision) || !g_variant_lookup (props, "ItemCount", "u", &count) ||
      count > limit (self, "plan-items", 1000) || !g_variant_lookup (props, "CanApply", "b", &can_apply) ||
      (request->view == MAINTENANCE && can_apply) || !warnings || g_variant_n_children (warnings) > limit (self, "plan-warning-items", 64)) {
    feedback (self, request->view, _("The service returned an invalid or incompatible change plan.")); return;
  }
  g_autoptr(GString) text = g_string_new (NULL); GVariantIter iter; const char *code, *message;
  g_variant_iter_init (&iter, warnings);
  while (g_variant_iter_next (&iter, "(&s&s)", &code, &message)) {
    if (strlen (code) > 128 || strlen (message) > 4096) { feedback (self, request->view, _("The service returned invalid plan warnings.")); return; }
    if (text->len) g_string_append_c (text, '\n');
    g_string_append (text, *message ? message : code);
  }
  g_autofree char *summary = request->view == MAINTENANCE ?
      g_strdup_printf (ngettext ("%u item in this read-only maintenance preview", "%u items in this read-only maintenance preview", count), count) :
      g_strdup_printf (ngettext ("%u application in this plan. Review every page before applying.", "%u applications in this plan. Review every page before applying.", count), count);
  gtk_label_set_text (review->summary, summary); gtk_label_set_text (review->warnings, text->str);
  review->can_apply = can_apply && count > 0 && request->view != MAINTENANCE;
  load_review_page (self, request->view); update_controls (self);
}

static void
show_review (NorviIconPlans *self, guint view, const char *path, const char *interface, const char *method)
{
  Review *review = &self->reviews[view]; review_clear (self, review);
  if (strlen (path) > 512 || g_str_equal (path, "/")) { feedback (self, view, _("The service did not return a review object.")); return; }
  review->path = g_strdup (path); review->interface = g_strdup (interface);
  norvi_manager_client_resource_ref (self->client, path);
  if (g_str_equal (interface, PLAN)) {
    Request *request = request_new (self, "plan-properties", view); request->serial = review->serial; request->target = g_strdup (method);
    norvi_manager_client_call (self->client, path, PROPERTIES, "GetAll", g_variant_new ("(s)", PLAN),
        G_VARIANT_TYPE ("(a{sv})"), NULL, plan_properties_ready, request);
  } else {
    gtk_label_set_text (review->summary, _("Per-application results. Skipped, failed and unfinished applications remain listed."));
    load_review_page (self, view);
  }
  update_controls (self);
}

static void
export_job_free (ExportJob *job)
{
  if (job->fd >= 0) close (job->fd);
  g_free (job->sha256); g_clear_object (&job->destination); g_free (job);
}

static void
save_export_worker (GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
  (void) source; ExportJob *job = data; g_autoptr(GError) error = NULL;
  struct stat st; int flags = fcntl (job->fd, F_GETFL);
  if (flags < 0 || (flags & O_ACCMODE) != O_RDONLY || fstat (job->fd, &st) || !S_ISREG (st.st_mode) ||
      st.st_size <= 0 || (guint64) st.st_size != job->bytes || lseek (job->fd, 0, SEEK_SET) < 0) {
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "The backup is not a bounded read-only regular file"); return;
  }
  g_autofree char *destination = g_file_get_path (job->destination);
  if (!destination) { g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "Choose a local destination for the backup"); return; }
  g_autofree char *directory = g_path_get_dirname (destination);
  g_autofree char *temporary = g_build_filename (directory, ".icon-manager-backup-XXXXXX", NULL);
  int temporary_fd = g_mkstemp_full (temporary, O_WRONLY | O_CLOEXEC, 0600);
  if (temporary_fd < 0) { g_task_return_new_error (task, G_IO_ERROR, g_io_error_from_errno (errno), "Could not create the backup file: %s", g_strerror (errno)); return; }
  g_autoptr(GChecksum) checksum = g_checksum_new (G_CHECKSUM_SHA256);
  g_autoptr(GInputStream) input = g_unix_input_stream_new (job->fd, FALSE);
  g_autoptr(GOutputStream) staged = g_unix_output_stream_new (temporary_fd, FALSE);
  guint64 total = 0; guchar buffer[65536]; gssize count;
  while ((count = g_input_stream_read (input, buffer, sizeof buffer, cancellable, &error)) > 0) {
    total += count;
    if (total > job->bytes) { g_set_error_literal (&error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "The backup exceeds its declared size"); break; }
    g_checksum_update (checksum, buffer, count);
    if (!g_output_stream_write_all (staged, buffer, count, NULL, cancellable, &error)) break;
  }
  if (!error && (total != job->bytes || g_strcmp0 (g_checksum_get_string (checksum), job->sha256)))
    g_set_error_literal (&error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "The backup checksum or size did not match");
  if (!error && fsync (temporary_fd) < 0)
    g_set_error (&error, G_IO_ERROR, g_io_error_from_errno (errno), "Could not finish the backup file: %s", g_strerror (errno));
  if (close (temporary_fd) < 0 && !error)
    g_set_error (&error, G_IO_ERROR, g_io_error_from_errno (errno), "Could not close the backup file: %s", g_strerror (errno));
  if (!error) g_cancellable_set_error_if_cancelled (cancellable, &error);
  if (!error && g_rename (temporary, destination) < 0)
    g_set_error (&error, G_IO_ERROR, g_io_error_from_errno (errno), "Could not save the backup: %s", g_strerror (errno));
  if (error) g_unlink (temporary);
  if (error) g_task_return_error (task, g_steal_pointer (&error)); else g_task_return_boolean (task, TRUE);
}

static void
export_saved (GObject *source, GAsyncResult *result, gpointer data)
{
  (void) source; g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  gboolean saved = g_task_propagate_boolean (G_TASK (result), &error);
  g_autoptr(NorviIconPlans) self = request_get (request); if (!self) return;
  self->file_busy = FALSE; feedback (self, BACKUPS, saved ? _("Backup saved.") : error->message); update_controls (self);
}

static void
export_opened (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL; g_autoptr(GUnixFDList) fds = NULL;
  g_autoptr(GVariant) reply = norvi_manager_client_call_finish (NORVI_MANAGER_CLIENT (source), result, &fds, &error);
  g_autoptr(NorviIconPlans) self = request_get (request); if (!self) return;
  if (!reply) goto fail;
  int index; g_variant_get (reply, "(h)", &index);
  if (!fds || g_unix_fd_list_get_length (fds) != 1 || index != 0) {
    g_set_error_literal (&error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "The service returned an invalid backup descriptor"); goto fail;
  }
  ExportJob *job = g_new0 (ExportJob, 1); job->fd = g_unix_fd_list_get (fds, index, &error);
  if (job->fd < 0) { export_job_free (job); goto fail; }
  job->bytes = request->bytes; job->sha256 = g_strdup (request->sha256); job->destination = g_object_ref (request->file);
  GTask *task = g_task_new (self, self->cancellable, export_saved, g_steal_pointer (&request));
  g_task_set_task_data (task, job, (GDestroyNotify) export_job_free); g_task_run_in_thread (task, save_export_worker); g_object_unref (task); return;
fail:
  self->file_busy = FALSE; feedback (self, BACKUPS, error->message); update_controls (self);
}

static void
export_properties_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = norvi_manager_client_call_finish (NORVI_MANAGER_CLIENT (source), result, NULL, &error);
  g_autoptr(GVariant) props = NULL;
  g_autoptr(NorviIconPlans) self = request_get (request); if (!self) return;
  if (!reply) goto fail;
  props = g_variant_get_child_value (reply, 0);
  const char *kind, *mime, *sha256; guint width, height; guint64 bytes;
  if (g_variant_n_children (props) > 8 || !g_variant_lookup (props, "Kind", "&s", &kind) || !g_str_equal (kind, "icon-bundle") ||
      !g_variant_lookup (props, "MimeType", "&s", &mime) || !g_str_equal (mime, "application/zip") ||
      !g_variant_lookup (props, "Width", "u", &width) || width || !g_variant_lookup (props, "Height", "u", &height) || height ||
      !g_variant_lookup (props, "SizeBytes", "t", &bytes) || !bytes || bytes > limit (self, "bundle-source-bytes", MAX_BUNDLE_BYTES) ||
      !g_variant_lookup (props, "Sha256", "&s", &sha256) || strlen (sha256) != 64 || strspn (sha256, "0123456789abcdef") != 64) {
    g_set_error_literal (&error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "The service returned an invalid backup asset"); goto fail;
  }
  request->bytes = bytes; request->sha256 = g_strdup (sha256);
  Request *continuation = g_steal_pointer (&request);
  norvi_manager_client_call (self->client, continuation->path, ASSET, "OpenReadOnly", NULL, G_VARIANT_TYPE ("(h)"), NULL,
      export_opened, continuation); return;
fail:
  self->file_busy = FALSE; feedback (self, BACKUPS, error->message); update_controls (self);
}

static void
operation_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(NorviOperationResult) receipt = norvi_manager_client_operation_finish (NORVI_MANAGER_CLIENT (source), result, &error);
  g_autoptr(NorviIconPlans) self = request_get (request); if (!self) return;
  if (!receipt) { self->file_busy = FALSE; feedback (self, request->view, error->message); update_controls (self); return; }
  const char *message = *receipt->message ? receipt->message : receipt->partial ?
      _("Only part of this request completed. Review each application below.") :
      g_str_equal (receipt->state, "succeeded") ? _("Changes saved") : _("The request did not complete. Review the reported result.");
  feedback (self, request->view, g_str_equal (receipt->state, "succeeded") && !receipt->partial ? "" : message);
  g_signal_emit (self, signals[OPERATION_COMPLETED], 0, receipt->state, receipt->code, message);
  if (g_str_equal (receipt->result_interface, BATCH) && g_strcmp0 (receipt->result, "/")) {
    show_review (self, request->view, receipt->result, BATCH, request->kind);
  } else if (g_str_equal (receipt->state, "succeeded") && !receipt->partial && g_strcmp0 (receipt->result, "/")) {
    if (g_str_equal (request->kind, "PrepareExport") && g_str_equal (receipt->result_interface, ASSET)) {
      self->file_busy = TRUE; request->path = g_strdup (receipt->result);
      request->resource_client = g_object_ref (self->client); norvi_manager_client_resource_ref (self->client, request->path);
      Request *continuation = g_steal_pointer (&request);
      norvi_manager_client_call (self->client, continuation->path, PROPERTIES, "GetAll", g_variant_new ("(s)", ASSET),
          G_VARIANT_TYPE ("(a{sv})"), NULL, export_properties_ready, continuation);
      update_controls (self); return;
    } else if (g_str_equal (receipt->result_interface, PLAN)) show_review (self, request->view, receipt->result, PLAN, request->kind);
    else if (g_str_has_prefix (request->kind, "Prepare") || g_str_equal (request->kind, "ApplyPlan") || g_str_equal (request->kind, "PreviewMaintenance"))
      feedback (self, request->view, _("The manager did not return the expected review or backup object."));
  } else if (g_str_equal (receipt->state, "succeeded") &&
      (g_str_has_prefix (request->kind, "Prepare") || g_str_equal (request->kind, "ApplyPlan") || g_str_equal (request->kind, "PreviewMaintenance"))) {
    feedback (self, request->view, _("The manager did not provide the expected per-application result."));
  }
  self->file_busy = FALSE; refresh_sets (self);
  g_signal_emit (self, signals[SNAPSHOT_REFRESH_REQUESTED], 0); update_controls (self);
}

static void
start_operation (NorviIconPlans *self, const char *method, const char *capability,
                   GVariant *arguments, GUnixFDList *fds, Request *request)
{
  if (!can_operate (self, capability)) {
    g_variant_unref (g_variant_ref_sink (arguments)); feedback (self, request->view, _("Wait for the manager to finish or reconnect, then try again.")); request_free (request); return;
  }
  norvi_manager_client_operation (self->client, method, arguments, fds, operation_ready, request);
  feedback (self, request->view, _("Waiting for the manager’s result…")); update_controls (self);
}

static void
sets_page_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = norvi_manager_client_call_finish (NORVI_MANAGER_CLIENT (source), result, NULL, &error);
  g_autoptr(NorviIconPlans) self = request_get (request); if (!self) return;
  if (!reply) { gtk_label_set_text (self->sets_status, error->message); return; }
  g_autoptr(GVariant) items = NULL; const char *cursor;
  g_variant_get (reply, "(@a(ssux)&s)", &items, &cursor);
  if (g_variant_get_size (reply) > 1024 * 1024 || g_variant_n_children (items) > limit (self, "page-items", 100) || strlen (cursor) > 2048) {
    gtk_label_set_text (self->sets_status, _("The service returned an invalid set list.")); return;
  }
  g_autoptr(GPtrArray) rows = g_ptr_array_new_with_free_func (g_object_unref);
  GVariantIter iter; const char *id, *name; guint count; gint64 modified;
  g_variant_iter_init (&iter, items);
  while (g_variant_iter_next (&iter, "(&s&sux)", &id, &name, &count, &modified)) {
    if (!*id || strlen (id) > 512 || strlen (name) > 512 || count > limit (self, "plan-items", 1000) || modified < 0) {
      gtk_label_set_text (self->sets_status, _("The service returned invalid saved-set metadata.")); return;
    }
    g_autofree char *subtitle = g_strdup_printf (ngettext ("%u application", "%u applications", count), count);
    AdwActionRow *row = row_new (name, subtitle);
    g_object_set_data_full (G_OBJECT (row), "set-id", g_strdup (id), g_free);
    g_object_set_data_full (G_OBJECT (row), "set-name", g_strdup (name), g_free);
    g_ptr_array_add (rows, g_object_ref_sink (row));
  }
  g_autofree char *selected = g_strdup (self->selected_set);
  clear_list (self->sets);
  for (guint i = 0; i < rows->len; i++) {
    GtkListBoxRow *row = g_ptr_array_index (rows, i); gtk_list_box_append (self->sets, GTK_WIDGET (row));
    if (!g_strcmp0 (selected, g_object_get_data (G_OBJECT (row), "set-id"))) gtk_list_box_select_row (self->sets, row);
  }
  g_free (self->set_next_cursor); self->set_next_cursor = g_strdup (cursor);
  gtk_label_set_text (self->sets_status, rows->len ? _("Select a set to preview its per-application changes.") : _("No saved sets in this view. Save your current managed icons to create one."));
  update_controls (self);
}

static void
refresh_sets (NorviIconPlans *self)
{
  self->set_serial++;
  if (!norvi_manager_client_has (self->client, "icons.sets.read.v1")) return;
  Request *request = request_new (self, "sets-page", SETS); request->serial = self->set_serial;
  norvi_manager_client_call (self->client, norvi_manager_client_root (self->client), norvi_manager_client_interface (self->client),
      "GetSets", g_variant_new ("(su)", self->set_cursor ? self->set_cursor : "", limit (self, "page-items", 100)),
      G_VARIANT_TYPE ("(a(ssux)s)"), NULL, sets_page_ready, request);
}

static void
set_selected (GtkListBox *list, GtkListBoxRow *row, NorviIconPlans *self)
{
  (void) list; g_free (self->selected_set); g_free (self->selected_set_name);
  self->selected_set = row ? g_strdup (g_object_get_data (G_OBJECT (row), "set-id")) : NULL;
  self->selected_set_name = row ? g_strdup (g_object_get_data (G_OBJECT (row), "set-name")) : NULL;
  update_controls (self);
}

static void
refresh_clicked (GtkButton *button, NorviIconPlans *self)
{
  (void) button; refresh_sets (self);
}

static void
sets_next_clicked (GtkButton *button, NorviIconPlans *self)
{
  (void) button; if (!self->set_next_cursor || !*self->set_next_cursor) return;
  g_ptr_array_add (self->set_trail, g_strdup (self->set_cursor ? self->set_cursor : ""));
  g_free (self->set_cursor); self->set_cursor = g_strdup (self->set_next_cursor); refresh_sets (self);
}

static void
sets_previous_clicked (GtkButton *button, NorviIconPlans *self)
{
  (void) button; if (!self->set_trail->len) return;
  g_free (self->set_cursor); self->set_cursor = g_ptr_array_steal_index (self->set_trail, self->set_trail->len - 1); refresh_sets (self);
}

static void
review_next_clicked (GtkButton *button, NorviIconPlans *self)
{
  guint view = GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (button), "view")); Review *review = &self->reviews[view];
  if (!review->next_cursor || !*review->next_cursor) return;
  g_ptr_array_add (review->trail, g_strdup (review->cursor ? review->cursor : ""));
  g_free (review->cursor); review->cursor = g_strdup (review->next_cursor); load_review_page (self, view);
}

static void
review_previous_clicked (GtkButton *button, NorviIconPlans *self)
{
  guint view = GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (button), "view")); Review *review = &self->reviews[view];
  if (!review->trail->len) return;
  g_free (review->cursor); review->cursor = g_ptr_array_steal_index (review->trail, review->trail->len - 1); load_review_page (self, view);
}

static void
apply_clicked (GtkButton *button, NorviIconPlans *self)
{
  guint view = GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (button), "view")); Review *review = &self->reviews[view];
  if (view == MAINTENANCE || !review->can_apply || g_strcmp0 (review->interface, PLAN)) return;
  review->can_apply = FALSE;
  start_operation (self, "ApplyPlan", "icons.plans.v1", g_variant_new ("(o)", review->path), NULL, request_new (self, "ApplyPlan", view));
}

static void
preview_set_clicked (GtkButton *button, NorviIconPlans *self)
{
  (void) button; if (!self->selected_set) return;
  start_operation (self, "PrepareSetApply", "icons.plans.v1", g_variant_new ("(s)", self->selected_set), NULL, request_new (self, "PrepareSetApply", SETS));
}

static void
restore_clicked (GtkButton *button, NorviIconPlans *self)
{
  (void) button; g_auto(GStrv) selection = scope_selection (self, self->sets_scope); if (!selection) return;
  start_operation (self, "PrepareBulkRestore", "icons.plans.v1", g_variant_new ("(^as)", selection), NULL, request_new (self, "PrepareBulkRestore", SETS));
}

static void
maintenance_clicked (GtkButton *button, NorviIconPlans *self)
{
  (void) button;
  start_operation (self, "PreviewMaintenance", "icons.maintenance-preview.v1", g_variant_new ("()"), NULL, request_new (self, "PreviewMaintenance", MAINTENANCE));
}

static gboolean
valid_name (const char *name, guint maximum)
{
  gsize length = strlen (name);
  if (!length || length > maximum || !g_ascii_isalnum (name[0])) return FALSE;
  return strspn (name, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-") == length;
}

static void
set_name_changed (GtkEditable *entry, AdwAlertDialog *dialog)
{
  guint maximum = GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (dialog), "name-maximum"));
  adw_alert_dialog_set_response_enabled (dialog, "save", valid_name (gtk_editable_get_text (entry), maximum));
}

static void
submit_saved_set (NorviIconPlans *self, Request *request)
{
  self->checking_name = FALSE;
  start_operation (self, "SaveSet", "icons.sets.write.v1",
      g_variant_new ("(s^ast)", request->target, request->selection, request->revision), NULL, request_new (self, "SaveSet", SETS));
}

static void
replace_dialog_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data;
  const char *response = adw_alert_dialog_choose_finish (ADW_ALERT_DIALOG (source), result);
  g_autoptr(NorviIconPlans) self = request_get (request); if (!self) return;
  if (self->dialog == ADW_DIALOG (source)) g_clear_object (&self->dialog);
  self->test_replace = FALSE;
  if (g_str_equal (response, "replace")) submit_saved_set (self, request);
  update_controls (self);
}

static void
confirm_replacement (NorviIconPlans *self, Request *request, gboolean found)
{
  self->checking_name = FALSE;
  g_autofree char *title = found ? g_strdup_printf (_("Replace saved set “%s”?"), request->target) :
      g_strdup_printf (_("Save or replace “%s”?"), request->target);
  AdwAlertDialog *dialog = ADW_ALERT_DIALOG (adw_alert_dialog_new (title,
      found ? _("The saved set will be replaced by the current managed icons. Current application icons stay as they are.") :
      _("The saved-set list is too large to check completely. If a set already has this name, it will be replaced.")));
  self->dialog = g_object_ref_sink (ADW_DIALOG (dialog));
  adw_alert_dialog_add_responses (dialog, "cancel", _("Cancel"), "replace", found ? _("Replace set") : _("Save or replace"), NULL);
  adw_alert_dialog_set_close_response (dialog, "cancel"); adw_alert_dialog_set_response_appearance (dialog, "replace", ADW_RESPONSE_DESTRUCTIVE);
  adw_alert_dialog_choose (dialog, GTK_WIDGET (parent_window (self, SETS)), self->cancellable, replace_dialog_ready, request);
  update_controls (self);
  if (self->test_replace && !g_strcmp0 (g_getenv ("NORVI_READINESS_TEST"), "1")) exercise_response (self, "replace");
}

static void
saved_name_checked (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = norvi_manager_client_call_finish (NORVI_MANAGER_CLIENT (source), result, NULL, &error);
  g_autoptr(NorviIconPlans) self = request_get (request); if (!self) return;
  if (!reply) { self->checking_name = self->test_replace = FALSE; feedback (self, SETS, error->message); update_controls (self); return; }
  g_autoptr(GVariant) items = NULL; const char *cursor;
  g_variant_get (reply, "(@a(ssux)&s)", &items, &cursor);
  if (g_variant_get_size (reply) > 1024 * 1024 || g_variant_n_children (items) > limit (self, "page-items", 100) || strlen (cursor) > 2048 ||
      (*cursor && !g_strcmp0 (cursor, request->path))) {
    self->checking_name = self->test_replace = FALSE; feedback (self, SETS, _("The saved-set list could not be checked safely.")); update_controls (self); return;
  }
  GVariantIter iter; const char *id, *name; guint count; gint64 modified;
  g_variant_iter_init (&iter, items);
  while (g_variant_iter_next (&iter, "(&s&sux)", &id, &name, &count, &modified)) {
    if (!*id || strlen (id) > 512 || strlen (name) > 512 || modified < 0 || count > limit (self, "plan-items", 1000)) {
      self->checking_name = self->test_replace = FALSE; feedback (self, SETS, _("The service returned invalid saved-set metadata.")); update_controls (self); return;
    }
    if (g_str_equal (name, request->target) || g_str_equal (id, request->target)) { confirm_replacement (self, g_steal_pointer (&request), TRUE); return; }
  }
  request->examined += g_variant_n_children (items);
  if (!*cursor) { self->test_replace = FALSE; submit_saved_set (self, request); return; }
  if (request->examined >= 1000) { confirm_replacement (self, g_steal_pointer (&request), FALSE); return; }
  g_free (request->path); request->path = g_strdup (cursor);
  norvi_manager_client_call (self->client, norvi_manager_client_root (self->client), norvi_manager_client_interface (self->client), "GetSets",
      g_variant_new ("(su)", cursor, limit (self, "page-items", 100)), G_VARIANT_TYPE ("(a(ssux)s)"), NULL, saved_name_checked, g_steal_pointer (&request));
}

static void
set_dialog_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data;
  const char *response = adw_alert_dialog_choose_finish (ADW_ALERT_DIALOG (source), result);
  g_autoptr(NorviIconPlans) self = request_get (request); if (!self) return;
  if (self->dialog == ADW_DIALOG (source)) g_clear_object (&self->dialog);
  if (g_str_equal (request->kind, "SaveSet") && g_str_equal (response, "save")) {
    const char *name = gtk_editable_get_text (GTK_EDITABLE (request->entry));
    if (!valid_name (name, limit (self, "set-name-bytes", 64))) { feedback (self, SETS, _("Use a set name containing letters, numbers, dots, dashes or underscores.")); return; }
    request->target = g_strdup (name); self->checking_name = TRUE; update_controls (self);
    feedback (self, SETS, _("Checking existing saved sets…"));
    norvi_manager_client_call (self->client, norvi_manager_client_root (self->client), norvi_manager_client_interface (self->client), "GetSets",
        g_variant_new ("(su)", "", limit (self, "page-items", 100)), G_VARIANT_TYPE ("(a(ssux)s)"), NULL, saved_name_checked, g_steal_pointer (&request));
  } else if (g_str_equal (request->kind, "DeleteSet") && g_str_equal (response, "delete"))
    start_operation (self, "DeleteSet", "icons.sets.write.v1", g_variant_new ("(st)", request->target, request->revision),
        NULL, request_new (self, "DeleteSet", SETS));
  update_controls (self);
}

static void
save_set_clicked (GtkButton *button, NorviIconPlans *self)
{
  (void) button; if (self->dialog || !can_operate (self, "icons.sets.write.v1")) return;
  Request *request = request_new (self, "SaveSet", SETS); request->selection = scope_selection (self, self->sets_scope);
  if (!request->selection) { request_free (request); return; }
  AdwAlertDialog *dialog = ADW_ALERT_DIALOG (adw_alert_dialog_new (_("Save current icons as a set"),
      _("Start the name with a letter or number. Use letters, numbers, dots, dashes or underscores, up to 64 characters.")));
  self->dialog = g_object_ref_sink (ADW_DIALOG (dialog));
  request->entry = GTK_ENTRY (gtk_entry_new ()); gtk_entry_set_max_length (request->entry, limit (self, "set-name-bytes", 64));
  gtk_entry_set_activates_default (request->entry, TRUE);
  gtk_accessible_update_property (GTK_ACCESSIBLE (request->entry), GTK_ACCESSIBLE_PROPERTY_LABEL, _("Set name"), -1);
  adw_alert_dialog_set_extra_child (dialog, GTK_WIDGET (request->entry));
  adw_alert_dialog_add_responses (dialog, "cancel", _("Cancel"), "save", _("Save set"), NULL);
  adw_alert_dialog_set_default_response (dialog, "save"); adw_alert_dialog_set_close_response (dialog, "cancel");
  adw_alert_dialog_set_response_appearance (dialog, "save", ADW_RESPONSE_SUGGESTED); adw_alert_dialog_set_response_enabled (dialog, "save", FALSE);
  g_object_set_data (G_OBJECT (dialog), "name-maximum", GUINT_TO_POINTER (limit (self, "set-name-bytes", 64)));
  g_signal_connect_object (request->entry, "changed", G_CALLBACK (set_name_changed), dialog, 0);
  adw_alert_dialog_choose (dialog, GTK_WIDGET (parent_window (self, SETS)), self->cancellable, set_dialog_ready, request);
  update_controls (self);
}

static void
delete_set_clicked (GtkButton *button, NorviIconPlans *self)
{
  (void) button; if (self->dialog || !self->selected_set || !can_operate (self, "icons.sets.write.v1")) return;
  Request *request = request_new (self, "DeleteSet", SETS); request->target = g_strdup (self->selected_set);
  g_autofree char *title = g_strdup_printf (_("Delete “%s”?"), self->selected_set_name);
  AdwAlertDialog *dialog = ADW_ALERT_DIALOG (adw_alert_dialog_new (title, _("This removes the saved set. Current application icons stay as they are.")));
  self->dialog = g_object_ref_sink (ADW_DIALOG (dialog));
  adw_alert_dialog_add_responses (dialog, "cancel", _("Cancel"), "delete", _("Delete set"), NULL);
  adw_alert_dialog_set_close_response (dialog, "cancel"); adw_alert_dialog_set_response_appearance (dialog, "delete", ADW_RESPONSE_DESTRUCTIVE);
  adw_alert_dialog_choose (dialog, GTK_WIDGET (parent_window (self, SETS)), self->cancellable, set_dialog_ready, request);
  update_controls (self);
}

static void
import_opened (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GFileInputStream) stream = g_file_read_finish (G_FILE (source), result, &error);
  g_autoptr(NorviIconPlans) self = request_get (request); if (!self) return;
  self->file_busy = FALSE;
  if (!stream) { feedback (self, BACKUPS, error->message); update_controls (self); return; }
  if (!G_IS_FILE_DESCRIPTOR_BASED (stream)) { feedback (self, BACKUPS, _("Choose a local backup file.")); update_controls (self); return; }
  int fd = g_file_descriptor_based_get_fd (G_FILE_DESCRIPTOR_BASED (stream));
  struct stat st;
  if (fstat (fd, &st) || !S_ISREG (st.st_mode) || st.st_size <= 0 || (guint64) st.st_size > limit (self, "bundle-source-bytes", MAX_BUNDLE_BYTES)) {
    feedback (self, BACKUPS, _("The backup must be a regular file within the manager’s size limit.")); update_controls (self); return;
  }
  g_autoptr(GUnixFDList) fds = g_unix_fd_list_new ();
  int handle = g_unix_fd_list_append (fds, fd, &error);
  if (handle < 0) { feedback (self, BACKUPS, error->message); update_controls (self); return; }
  start_operation (self, "PrepareImport", "icons.backups.v1", g_variant_new ("(h)", handle), fds, request_new (self, "PrepareImport", BACKUPS));
}

static void
import_file (NorviIconPlans *self, GFile *file)
{
  if (!can_operate (self, "icons.backups.v1")) return;
  self->file_busy = TRUE; update_controls (self);
  g_file_read_async (file, G_PRIORITY_DEFAULT, self->cancellable, import_opened, request_new (self, "import-file", BACKUPS));
}

static void
import_chosen (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GFile) file = gtk_file_dialog_open_finish (GTK_FILE_DIALOG (source), result, &error);
  g_autoptr(NorviIconPlans) self = request_get (request); if (!self) return;
  self->file_busy = FALSE; update_controls (self);
  if (file) import_file (self, file);
  else if (!g_error_matches (error, GTK_DIALOG_ERROR, GTK_DIALOG_ERROR_DISMISSED) && !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) feedback (self, BACKUPS, error->message);
}

static void
import_clicked (GtkButton *button, NorviIconPlans *self)
{
  (void) button;
  if (!can_operate (self, "icons.backups.v1")) return;
  g_autoptr(GtkFileDialog) dialog = gtk_file_dialog_new (); gtk_file_dialog_set_title (dialog, _("Import icon backup"));
  g_autoptr(GtkFileFilter) filter = gtk_file_filter_new (); gtk_file_filter_set_name (filter, _("Icon Manager backups"));
  gtk_file_filter_add_pattern (filter, "*.zip"); gtk_file_filter_add_mime_type (filter, "application/zip");
  gtk_file_dialog_set_default_filter (dialog, filter);
  self->file_busy = TRUE; update_controls (self);
  gtk_file_dialog_open (dialog, parent_window (self, BACKUPS), self->cancellable, import_chosen, request_new (self, "import-dialog", BACKUPS));
}

static void
export_file (NorviIconPlans *self, GFile *file, char **selection)
{
  if (!can_operate (self, "icons.backups.v1") || !selection) return;
  Request *request = request_new (self, "PrepareExport", BACKUPS); request->file = g_object_ref (file);
  start_operation (self, "PrepareExport", "icons.backups.v1", g_variant_new ("(^as)", selection), NULL, request);
}

static void
export_chosen (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GFile) file = gtk_file_dialog_save_finish (GTK_FILE_DIALOG (source), result, &error);
  g_autoptr(NorviIconPlans) self = request_get (request); if (!self) return;
  self->file_busy = FALSE; update_controls (self);
  if (file) export_file (self, file, request->selection);
  else if (!g_error_matches (error, GTK_DIALOG_ERROR, GTK_DIALOG_ERROR_DISMISSED) && !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) feedback (self, BACKUPS, error->message);
}

static void
export_clicked (GtkButton *button, NorviIconPlans *self)
{
  (void) button;
  if (!can_operate (self, "icons.backups.v1")) return;
  Request *request = request_new (self, "export-dialog", BACKUPS); request->selection = scope_selection (self, self->backup_scope);
  if (!request->selection) { request_free (request); return; }
  g_autoptr(GtkFileDialog) dialog = gtk_file_dialog_new (); gtk_file_dialog_set_title (dialog, _("Export icon backup"));
  gtk_file_dialog_set_initial_name (dialog, "icon-manager-backup.zip");
  self->file_busy = TRUE; update_controls (self);
  gtk_file_dialog_save (dialog, parent_window (self, BACKUPS), self->cancellable, export_chosen, request);
}

static void
scope_changed (GObject *object, GParamSpec *pspec, NorviIconPlans *self)
{
  (void) object; (void) pspec; update_controls (self);
}

static void
update_controls (NorviIconPlans *self)
{
  if (!self->client) return;
  gboolean sets_read = norvi_manager_client_has (self->client, "icons.sets.read.v1");
  gboolean sets_write = can_operate (self, "icons.sets.write.v1");
  gboolean set_scope = adw_combo_row_get_selected (self->sets_scope) == 0 || self->selection;
  gboolean backup_scope = adw_combo_row_get_selected (self->backup_scope) == 0 || self->selection;
  gtk_widget_set_sensitive (GTK_WIDGET (self->sets_refresh), sets_read);
  gtk_widget_set_sensitive (GTK_WIDGET (self->sets_previous), sets_read && self->set_trail->len);
  gtk_widget_set_sensitive (GTK_WIDGET (self->sets_next), sets_read && self->set_next_cursor && *self->set_next_cursor);
  gtk_widget_set_sensitive (GTK_WIDGET (self->save_set), sets_write && set_scope && !self->dialog);
  gtk_widget_set_sensitive (GTK_WIDGET (self->delete_set), sets_write && self->selected_set && !self->dialog);
  gtk_widget_set_sensitive (GTK_WIDGET (self->preview_set), can_operate (self, "icons.plans.v1") && self->selected_set);
  gtk_widget_set_sensitive (GTK_WIDGET (self->restore), can_operate (self, "icons.plans.v1") && set_scope);
  gtk_widget_set_sensitive (GTK_WIDGET (self->import), can_operate (self, "icons.backups.v1"));
  gtk_widget_set_sensitive (GTK_WIDGET (self->export), can_operate (self, "icons.backups.v1") && backup_scope);
  gtk_widget_set_sensitive (GTK_WIDGET (self->maintenance), can_operate (self, "icons.maintenance-preview.v1"));
  for (guint i = 0; i < N_VIEWS; i++) {
    Review *review = &self->reviews[i]; gboolean ready = review->path && norvi_manager_client_has (self->client,
        i == MAINTENANCE ? "icons.maintenance-preview.v1" : "icons.plans.v1");
    gtk_widget_set_sensitive (GTK_WIDGET (review->previous), ready && review->trail->len);
    gtk_widget_set_sensitive (GTK_WIDGET (review->next), ready && review->next_cursor && *review->next_cursor);
    gtk_widget_set_sensitive (GTK_WIDGET (review->apply), i != MAINTENANCE && review->can_apply && review->page_ready && can_operate (self, "icons.plans.v1"));
  }
}

static void
client_changed (NorviManagerClient *client, NorviIconPlans *self)
{
  (void) client; update_controls (self);
}

static void
review_init (NorviIconPlans *self, guint view)
{
  Review *review = &self->reviews[view]; review->trail = g_ptr_array_new_with_free_func (g_free);
  review->box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 10);
  review->summary = label_new (_("No changes have been prepared.")); review->warnings = label_new (NULL); review->feedback = label_new (NULL);
  gtk_box_append (GTK_BOX (review->box), GTK_WIDGET (review->summary)); gtk_box_append (GTK_BOX (review->box), GTK_WIDGET (review->warnings));
  review->items = GTK_LIST_BOX (gtk_list_box_new ()); gtk_list_box_set_selection_mode (review->items, GTK_SELECTION_NONE);
  gtk_widget_add_css_class (GTK_WIDGET (review->items), "boxed-list"); gtk_box_append (GTK_BOX (review->box), GTK_WIDGET (review->items));
  GtkWidget *actions = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  review->previous = button_new (self, _("Previous"), G_CALLBACK (review_previous_clicked), view);
  review->next = button_new (self, _("Next page"), G_CALLBACK (review_next_clicked), view);
  review->apply = button_new (self, _("Apply reviewed changes"), G_CALLBACK (apply_clicked), view);
  gtk_widget_add_css_class (GTK_WIDGET (review->apply), "suggested-action");
  gtk_box_append (GTK_BOX (actions), GTK_WIDGET (review->previous)); gtk_box_append (GTK_BOX (actions), GTK_WIDGET (review->next));
  if (view != MAINTENANCE) gtk_box_append (GTK_BOX (actions), GTK_WIDGET (review->apply));
  else g_object_ref_sink (review->apply);
  gtk_box_append (GTK_BOX (review->box), actions); gtk_box_append (GTK_BOX (review->box), GTK_WIDGET (review->feedback));
  gtk_box_append (GTK_BOX (self->pages[view]), review->box);
}

static AdwComboRow *
scope_new (NorviIconPlans *self, AdwPreferencesGroup *group)
{
  const char *choices[] = {_("All managed applications"), _("Selected application"), NULL};
  g_autoptr(GtkStringList) model = gtk_string_list_new (choices);
  AdwComboRow *scope = ADW_COMBO_ROW (adw_combo_row_new ());
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (scope), _("Applications"));
  adw_action_row_set_subtitle (ADW_ACTION_ROW (scope), _("Choose an application in Applications to use the selected scope"));
  adw_combo_row_set_model (scope, G_LIST_MODEL (model)); adw_preferences_group_add (group, GTK_WIDGET (scope));
  g_signal_connect_object (scope, "notify::selected", G_CALLBACK (scope_changed), self, 0); return scope;
}

static void
norvi_icon_plans_dispose (GObject *object)
{
  NorviIconPlans *self = NORVI_ICON_PLANS (object); self->epoch++;
  if (self->cancellable) g_cancellable_cancel (self->cancellable);
  if (self->dialog) adw_dialog_force_close (self->dialog);
  if (self->client) for (guint i = 0; i < N_VIEWS; i++) review_clear (self, &self->reviews[i]);
  g_clear_object (&self->dialog); g_clear_object (&self->cancellable); g_clear_object (&self->client);
  for (guint i = 0; i < N_VIEWS; i++) g_clear_object (&self->pages[i]);
  G_OBJECT_CLASS (norvi_icon_plans_parent_class)->dispose (object);
}

static void
norvi_icon_plans_finalize (GObject *object)
{
  NorviIconPlans *self = NORVI_ICON_PLANS (object);
  g_free (self->selection); g_free (self->selected_set); g_free (self->selected_set_name);
  g_free (self->set_cursor); g_free (self->set_next_cursor); g_ptr_array_unref (self->set_trail);
  for (guint i = 0; i < N_VIEWS; i++) {
    Review *review = &self->reviews[i]; g_free (review->path); g_free (review->interface); g_free (review->cursor); g_free (review->next_cursor);
    g_ptr_array_unref (review->trail);
  }
  g_object_unref (self->reviews[MAINTENANCE].apply);
  G_OBJECT_CLASS (norvi_icon_plans_parent_class)->finalize (object);
}

static void
norvi_icon_plans_class_init (NorviIconPlansClass *klass)
{
  G_OBJECT_CLASS (klass)->dispose = norvi_icon_plans_dispose; G_OBJECT_CLASS (klass)->finalize = norvi_icon_plans_finalize;
  signals[OPERATION_COMPLETED] = g_signal_new ("operation-completed", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST,
      0, NULL, NULL, NULL, G_TYPE_NONE, 3, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
  signals[SNAPSHOT_REFRESH_REQUESTED] = g_signal_new ("snapshot-refresh-requested", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST,
      0, NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
norvi_icon_plans_init (NorviIconPlans *self)
{
  self->cancellable = g_cancellable_new (); self->set_trail = g_ptr_array_new_with_free_func (g_free);
  for (guint i = 0; i < N_VIEWS; i++) self->pages[i] = g_object_ref_sink (gtk_box_new (GTK_ORIENTATION_VERTICAL, 16));
  AdwPreferencesGroup *group = group_new (_("Saved icon sets"), _("Save managed icons together, then review each application before applying a set."));
  self->sets_scope = scope_new (self, group); gtk_box_append (GTK_BOX (self->pages[SETS]), GTK_WIDGET (group));
  GtkWidget *tools = gtk_flow_box_new (); gtk_flow_box_set_selection_mode (GTK_FLOW_BOX (tools), GTK_SELECTION_NONE);
  gtk_flow_box_set_min_children_per_line (GTK_FLOW_BOX (tools), 1); gtk_flow_box_set_max_children_per_line (GTK_FLOW_BOX (tools), 3);
  gtk_flow_box_set_column_spacing (GTK_FLOW_BOX (tools), 8); gtk_flow_box_set_row_spacing (GTK_FLOW_BOX (tools), 8);
  self->sets_refresh = button_new (self, _("Refresh sets"), G_CALLBACK (refresh_clicked), SETS);
  self->save_set = button_new (self, _("Save current icons…"), G_CALLBACK (save_set_clicked), SETS);
  self->restore = button_new (self, _("Preview restore"), G_CALLBACK (restore_clicked), SETS);
  gtk_flow_box_insert (GTK_FLOW_BOX (tools), GTK_WIDGET (self->sets_refresh), -1);
  gtk_flow_box_insert (GTK_FLOW_BOX (tools), GTK_WIDGET (self->save_set), -1); gtk_flow_box_insert (GTK_FLOW_BOX (tools), GTK_WIDGET (self->restore), -1);
  gtk_box_append (GTK_BOX (self->pages[SETS]), tools);
  self->sets_status = label_new (_("Connect to the icon manager to browse saved sets.")); gtk_box_append (GTK_BOX (self->pages[SETS]), GTK_WIDGET (self->sets_status));
  self->sets = GTK_LIST_BOX (gtk_list_box_new ()); gtk_list_box_set_selection_mode (self->sets, GTK_SELECTION_SINGLE);
  gtk_widget_add_css_class (GTK_WIDGET (self->sets), "boxed-list"); g_signal_connect_object (self->sets, "row-selected", G_CALLBACK (set_selected), self, 0);
  gtk_box_append (GTK_BOX (self->pages[SETS]), GTK_WIDGET (self->sets));
  GtkWidget *actions = gtk_flow_box_new (); gtk_flow_box_set_selection_mode (GTK_FLOW_BOX (actions), GTK_SELECTION_NONE);
  gtk_flow_box_set_max_children_per_line (GTK_FLOW_BOX (actions), 4); gtk_flow_box_set_min_children_per_line (GTK_FLOW_BOX (actions), 1);
  self->sets_previous = button_new (self, _("Previous"), G_CALLBACK (sets_previous_clicked), SETS);
  self->sets_next = button_new (self, _("Next page"), G_CALLBACK (sets_next_clicked), SETS);
  self->preview_set = button_new (self, _("Preview set"), G_CALLBACK (preview_set_clicked), SETS);
  self->delete_set = button_new (self, _("Delete set…"), G_CALLBACK (delete_set_clicked), SETS);
  GtkButton *set_buttons[] = {self->sets_previous,self->sets_next,self->preview_set,self->delete_set};
  for (guint i = 0; i < G_N_ELEMENTS (set_buttons); i++) gtk_flow_box_insert (GTK_FLOW_BOX (actions), GTK_WIDGET (set_buttons[i]), -1);
  gtk_box_append (GTK_BOX (self->pages[SETS]), actions); review_init (self, SETS);
  group = group_new (_("Portable backups"), _("Export managed artwork and customizations. Imported changes are reviewed before any application is changed."));
  self->backup_scope = scope_new (self, group); gtk_box_append (GTK_BOX (self->pages[BACKUPS]), GTK_WIDGET (group));
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->backup_scope), _("Applications to export"));
  actions = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  self->export = button_new (self, _("Export backup…"), G_CALLBACK (export_clicked), BACKUPS);
  self->import = button_new (self, _("Import backup…"), G_CALLBACK (import_clicked), BACKUPS);
  gtk_box_append (GTK_BOX (actions), GTK_WIDGET (self->export)); gtk_box_append (GTK_BOX (actions), GTK_WIDGET (self->import));
  gtk_box_append (GTK_BOX (self->pages[BACKUPS]), actions); review_init (self, BACKUPS);
  self->maintenance = button_new (self, _("Preview maintenance"), G_CALLBACK (maintenance_clicked), MAINTENANCE);
  gtk_widget_set_halign (GTK_WIDGET (self->maintenance), GTK_ALIGN_START);
  gtk_box_append (GTK_BOX (self->pages[MAINTENANCE]), GTK_WIDGET (self->maintenance)); review_init (self, MAINTENANCE);
}

NorviIconPlans *
norvi_icon_plans_new (NorviManagerClient *client)
{
  g_return_val_if_fail (NORVI_IS_MANAGER_CLIENT (client), NULL);
  NorviIconPlans *self = g_object_new (NORVI_TYPE_ICON_PLANS, NULL); self->client = g_object_ref (client);
  g_signal_connect_object (client, "state-changed", G_CALLBACK (client_changed), self, 0); update_controls (self); return self;
}

GtkWidget *norvi_icon_plans_get_sets_page (NorviIconPlans *self) { return self->pages[SETS]; }
GtkWidget *norvi_icon_plans_get_backups_page (NorviIconPlans *self) { return self->pages[BACKUPS]; }
GtkWidget *norvi_icon_plans_get_maintenance_controls (NorviIconPlans *self) { return self->pages[MAINTENANCE]; }
void norvi_icon_plans_set_selection (NorviIconPlans *self, const char *desktop_id) { g_free (self->selection); self->selection = g_strdup (desktop_id); update_controls (self); }
void norvi_icon_plans_refresh (NorviIconPlans *self) { refresh_sets (self); update_controls (self); }

void
norvi_icon_plans_clear (NorviIconPlans *self)
{
  self->epoch++; self->set_serial++;
  g_cancellable_cancel (self->cancellable); g_clear_object (&self->cancellable); self->cancellable = g_cancellable_new ();
  if (self->dialog) adw_dialog_force_close (self->dialog);
  g_clear_object (&self->dialog); self->file_busy = self->checking_name = self->test_replace = FALSE;
  g_clear_pointer (&self->selection, g_free); g_clear_pointer (&self->selected_set, g_free); g_clear_pointer (&self->selected_set_name, g_free);
  g_clear_pointer (&self->set_cursor, g_free); g_clear_pointer (&self->set_next_cursor, g_free); g_ptr_array_set_size (self->set_trail, 0);
  clear_list (self->sets); gtk_label_set_text (self->sets_status, _("The icon manager is unavailable."));
  for (guint i = 0; i < N_VIEWS; i++) { review_clear (self, &self->reviews[i]); feedback (self, i, _("The icon manager is unavailable.")); }
  update_controls (self);
}

static GtkButton *
find_dialog_button (GtkWidget *widget, const char *label, guint depth)
{
  if (depth > 32) return NULL;
  if (GTK_IS_BUTTON (widget) && !g_strcmp0 (gtk_button_get_label (GTK_BUTTON (widget)), label)) return GTK_BUTTON (widget);
  for (GtkWidget *child = gtk_widget_get_first_child (widget); child; child = gtk_widget_get_next_sibling (child)) {
    GtkButton *found = find_dialog_button (child, label, depth + 1); if (found) return found;
  }
  return NULL;
}

static gboolean
exercise_response (NorviIconPlans *self, const char *response)
{
  if (!self->dialog || !adw_alert_dialog_get_response_enabled (ADW_ALERT_DIALOG (self->dialog), response)) return FALSE;
  GtkButton *button = find_dialog_button (GTK_WIDGET (self->dialog),
      adw_alert_dialog_get_response_label (ADW_ALERT_DIALOG (self->dialog), response), 0);
  if (!button || !gtk_widget_get_sensitive (GTK_WIDGET (button))) return FALSE;
  g_signal_emit_by_name (button, "clicked"); return TRUE;
}

gboolean
norvi_icon_plans_exercise (NorviIconPlans *self, const char *action, const char *fixture)
{
  if (g_strcmp0 (g_getenv ("NORVI_READINESS_TEST"), "1")) return FALSE;
  GtkButton *button = NULL;
  if (g_str_equal (action, "icon-plan-maintenance")) button = self->maintenance;
  else if (g_str_equal (action, "icon-plan-restore")) button = self->restore;
  else if (g_str_equal (action, "icon-plan-preview-set")) {
    for (GtkWidget *row = gtk_widget_get_first_child (GTK_WIDGET (self->sets)); row; row = gtk_widget_get_next_sibling (row))
      if (!g_strcmp0 (fixture, g_object_get_data (G_OBJECT (row), "set-id"))) { gtk_list_box_select_row (self->sets, GTK_LIST_BOX_ROW (row)); button = self->preview_set; break; }
  } else if (g_str_equal (action, "icon-plan-apply-set")) button = self->reviews[SETS].apply;
  else if (g_str_equal (action, "icon-plan-apply-import")) button = self->reviews[BACKUPS].apply;
  else if (g_str_equal (action, "icon-plan-import")) {
    if (!fixture || !g_path_is_absolute (fixture) || !gtk_widget_get_sensitive (GTK_WIDGET (self->import))) return FALSE;
    g_autoptr(GFile) file = g_file_new_for_path (fixture); import_file (self, file); return TRUE;
  } else if (g_str_equal (action, "icon-plan-export")) {
    if (!fixture || !g_path_is_absolute (fixture) || !gtk_widget_get_sensitive (GTK_WIDGET (self->export))) return FALSE;
    g_autoptr(GFile) file = g_file_new_for_path (fixture); g_auto(GStrv) selection = scope_selection (self, self->backup_scope);
    if (!selection) return FALSE;
    export_file (self, file, selection); return TRUE;
  } else if (g_str_equal (action, "icon-plan-save-set")) {
    if (!fixture || !valid_name (fixture, limit (self, "set-name-bytes", 64)) || !gtk_widget_get_sensitive (GTK_WIDGET (self->save_set))) return FALSE;
    self->test_replace = TRUE;
    g_signal_emit_by_name (self->save_set, "clicked");
    if (!self->dialog) return FALSE;
    GtkWidget *entry = adw_alert_dialog_get_extra_child (ADW_ALERT_DIALOG (self->dialog));
    if (!GTK_IS_ENTRY (entry)) return FALSE;
    gtk_editable_set_text (GTK_EDITABLE (entry), fixture);
    return exercise_response (self, "save");
  } else if (g_str_equal (action, "icon-plan-delete-set")) {
    if (!fixture || !*fixture) return FALSE;
    gboolean found = FALSE;
    for (GtkWidget *row = gtk_widget_get_first_child (GTK_WIDGET (self->sets)); row; row = gtk_widget_get_next_sibling (row))
      if (!g_strcmp0 (fixture, g_object_get_data (G_OBJECT (row), "set-id"))) { gtk_list_box_select_row (self->sets, GTK_LIST_BOX_ROW (row)); found = TRUE; break; }
    if (!found || !gtk_widget_get_sensitive (GTK_WIDGET (self->delete_set))) return FALSE;
    g_signal_emit_by_name (self->delete_set, "clicked");
    if (!self->dialog) return FALSE;
    return exercise_response (self, "delete");
  }
  if (!button || !gtk_widget_get_sensitive (GTK_WIDGET (button))) return FALSE;
  g_signal_emit_by_name (button, "clicked"); return TRUE;
}
