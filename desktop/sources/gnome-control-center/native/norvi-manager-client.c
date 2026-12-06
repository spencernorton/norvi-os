/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "norvi-manager-client.h"
#include "norvi-pending-store.h"
#include <string.h>

#define OPERATIONS_IFACE "tech.norvi.SettingsOperations1"
#define OPERATION_IFACE "tech.norvi.SettingsOperation1"
#define PROPERTIES_IFACE "org.freedesktop.DBus.Properties"

struct _NorviManagerClient {
  GObject parent_instance;
  char *root_path;
  char *interface;
  GDBusConnection *connection;
  char *owner;
  GVariant *capabilities;
  GVariant *limits;
  GCancellable *cancellable;
  guint generation;
  guint64 revision;
  gboolean ready;
  gboolean uncertain;
  GPtrArray *operations;
  GHashTable *resources;
  char *store_key;
  NorviPendingRecord *pending;
  gboolean recovery_loading, recovery_attempted;
  char *recovery_message;
};
G_DEFINE_TYPE (NorviManagerClient, norvi_manager_client, G_TYPE_OBJECT)
enum { CLIENT_CHANGED, CLIENT_RECOVERED, CLIENT_N_SIGNALS };
static guint client_signals[CLIENT_N_SIGNALS];

typedef struct { GVariant *value; GUnixFDList *fds; } CallResult;
typedef struct {
  guint generation;
  char *method;
  GVariant *arguments;
  GUnixFDList *input_fds;
  char *request_id;
  char *fingerprint;
  char *path;
  GDBusConnection *connection;
  guint finished_subscription;
  guint changed_subscription;
  char *phase, *progress_message;
  guint progress;
  guint64 completed_units, total_units;
  gboolean can_cancel, cancel_pending, cancel_requested;
  gboolean reading;
  gboolean read_again;
  gboolean done;
  gboolean persistent, persisted, clearing, recovery, submission_error;
  NorviOperationResult *terminal;
} Operation;

static void operation_read (GTask *task);
static void operation_complete (GTask *task, NorviOperationResult *result, GError *error);
static void operation_return (GTask *task, NorviOperationResult *result, GError *error);
static void maybe_recover (NorviManagerClient *self);
static void pending_loaded (GObject *source, GAsyncResult *result, gpointer data);

static GHashTable *
connection_resources (GDBusConnection *connection)
{
  GHashTable *resources = g_object_get_data (G_OBJECT (connection), "norvi-settings-resource-refs");
  if (!resources) {
    resources = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
    g_object_set_data_full (G_OBJECT (connection), "norvi-settings-resource-refs", resources, (GDestroyNotify) g_hash_table_unref);
  }
  return resources;
}

static void
release_count (NorviManagerClient *self, const char *path, guint count)
{
  if (!self->connection || !self->owner) return;
  GHashTable *shared = connection_resources (self->connection);
  g_autofree char *key = g_strconcat (self->owner, "\n", path, NULL);
  guint total = GPOINTER_TO_UINT (g_hash_table_lookup (shared, key));
  if (total > count) { g_hash_table_replace (shared, g_strdup (key), GUINT_TO_POINTER (total - count)); return; }
  if (!total) return;
  g_hash_table_remove (shared, key);
  g_autoptr(GDBusMessage) message = g_dbus_message_new_method_call (self->owner, path, "tech.norvi.SettingsResource1", "Release");
  g_dbus_message_set_flags (message, G_DBUS_MESSAGE_FLAGS_NO_AUTO_START | G_DBUS_MESSAGE_FLAGS_NO_REPLY_EXPECTED);
  g_dbus_connection_send_message (self->connection, message, G_DBUS_SEND_MESSAGE_FLAGS_NONE, NULL, NULL);
}

void
norvi_manager_client_resource_ref (NorviManagerClient *self, const char *path)
{
  if (!self->connection || !self->owner || !path || !g_variant_is_object_path (path) || strlen (path) > 512 ||
      !g_str_has_prefix (path, self->root_path) || path[strlen (self->root_path)] != '/') return;
  GHashTable *shared = connection_resources (self->connection);
  g_autofree char *key = g_strconcat (self->owner, "\n", path, NULL);
  guint local = GPOINTER_TO_UINT (g_hash_table_lookup (self->resources, path));
  guint total = GPOINTER_TO_UINT (g_hash_table_lookup (shared, key));
  if (local == G_MAXUINT || total == G_MAXUINT) return;
  g_hash_table_replace (self->resources, g_strdup (path), GUINT_TO_POINTER (local + 1));
  g_hash_table_replace (shared, g_strdup (key), GUINT_TO_POINTER (total + 1));
}

void
norvi_manager_client_resource_unref (NorviManagerClient *self, const char *path)
{
  if (!path) return;
  guint count = GPOINTER_TO_UINT (g_hash_table_lookup (self->resources, path));
  if (!count) return;
  if (count == 1) g_hash_table_remove (self->resources, path);
  else g_hash_table_replace (self->resources, g_strdup (path), GUINT_TO_POINTER (count - 1));
  release_count (self, path, 1);
}

static void
call_result_free (CallResult *result)
{
  g_clear_pointer (&result->value, g_variant_unref);
  g_clear_object (&result->fds);
  g_free (result);
}

void
norvi_operation_result_free (NorviOperationResult *result)
{
  if (!result) return;
  g_free (result->request_id); g_free (result->state); g_free (result->code);
  g_free (result->message); g_free (result->result); g_free (result->result_interface);
  g_free (result);
}

static void
operation_free (Operation *op)
{
  g_free (op->phase); g_free (op->progress_message);
  g_free (op->method); g_free (op->request_id); g_free (op->path); g_free (op->fingerprint);
  g_clear_pointer (&op->arguments, g_variant_unref);
  g_clear_object (&op->input_fds);
  g_clear_object (&op->connection);
  norvi_operation_result_free (op->terminal);
  g_free (op);
}

void
norvi_manager_client_clear (NorviManagerClient *self)
{
  self->generation++;
  self->ready = FALSE;
  GHashTableIter iter; gpointer path, count;
  g_hash_table_iter_init (&iter, self->resources);
  while (g_hash_table_iter_next (&iter, &path, &count)) release_count (self, path, GPOINTER_TO_UINT (count));
  g_hash_table_remove_all (self->resources);
  while (self->operations->len) {
    GTask *task = g_ptr_array_index (self->operations, 0);
    operation_return (task, NULL, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED,
                        "The service changed while an action was pending. Its outcome must be checked before retrying."));
  }
  if (self->cancellable) g_cancellable_cancel (self->cancellable);
  g_clear_object (&self->cancellable);
  g_clear_object (&self->connection);
  g_clear_pointer (&self->owner, g_free);
  g_clear_pointer (&self->capabilities, g_variant_unref);
  g_clear_pointer (&self->limits, g_variant_unref);
  self->revision = 0;
}

static void
norvi_manager_client_dispose (GObject *object)
{
  norvi_manager_client_clear (NORVI_MANAGER_CLIENT (object));
  G_OBJECT_CLASS (norvi_manager_client_parent_class)->dispose (object);
}

static void
norvi_manager_client_finalize (GObject *object)
{
  NorviManagerClient *self = NORVI_MANAGER_CLIENT (object);
  g_free (self->root_path); g_free (self->interface);
  g_free (self->store_key); g_free (self->recovery_message); norvi_pending_record_free (self->pending);
  g_ptr_array_unref (self->operations);
  g_hash_table_unref (self->resources);
  G_OBJECT_CLASS (norvi_manager_client_parent_class)->finalize (object);
}

static void
norvi_manager_client_class_init (NorviManagerClientClass *klass)
{
  GObjectClass *object = G_OBJECT_CLASS (klass);
  object->dispose = norvi_manager_client_dispose;
  object->finalize = norvi_manager_client_finalize;
  client_signals[CLIENT_CHANGED] = g_signal_new ("state-changed", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST,
                                                0, NULL, NULL, NULL, G_TYPE_NONE, 0);
  client_signals[CLIENT_RECOVERED] = g_signal_new ("operation-recovered", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST,
                                                  0, NULL, NULL, NULL, G_TYPE_NONE, 3,
                                                  G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
}

static void
norvi_manager_client_init (NorviManagerClient *self)
{
  self->operations = g_ptr_array_new_with_free_func (g_object_unref);
  self->resources = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
}

NorviManagerClient *
norvi_manager_client_new (const char *root_path, const char *interface)
{
  NorviManagerClient *self = g_object_new (NORVI_TYPE_MANAGER_CLIENT, NULL);
  self->root_path = g_strdup (root_path); self->interface = g_strdup (interface);
  self->store_key = g_strdup (g_str_has_suffix (interface, "WallpaperManager1") ? "wallpaper" : "icons");
  self->recovery_loading = TRUE;
  norvi_pending_store_load (self->store_key, pending_loaded, g_object_ref (self));
  return self;
}

void
norvi_manager_client_bind (NorviManagerClient *self, GDBusConnection *connection,
                           const char *owner, GVariant *capabilities,
                           guint64 revision, gboolean ready)
{
  g_return_if_fail (connection && owner && owner[0] == ':');
  if (connection != self->connection || g_strcmp0 (owner, self->owner)) {
    norvi_manager_client_clear (self);
    self->connection = g_object_ref (connection); self->owner = g_strdup (owner);
    self->cancellable = g_cancellable_new ();
    self->recovery_attempted = FALSE;
  }
  g_clear_pointer (&self->capabilities, g_variant_unref);
  self->capabilities = g_variant_ref (capabilities);
  self->revision = revision; self->ready = ready;
  maybe_recover (self);
  g_signal_emit (self, client_signals[CLIENT_CHANGED], 0);
}

void norvi_manager_client_set_ready (NorviManagerClient *self, gboolean ready) {
  if (self->ready == ready) return;
  self->ready = ready; g_signal_emit (self, client_signals[CLIENT_CHANGED], 0);
}
guint64 norvi_manager_client_revision (NorviManagerClient *self) { return self->revision; }
guint norvi_manager_client_generation (NorviManagerClient *self) { return self->generation; }
gboolean norvi_manager_client_busy (NorviManagerClient *self) { return self->operations->len > 0 || self->uncertain || self->recovery_loading || self->pending; }
const char *norvi_manager_client_recovery_message (NorviManagerClient *self) { return self->recovery_message; }
const char *norvi_manager_client_root (NorviManagerClient *self) { return self->root_path; }
const char *norvi_manager_client_interface (NorviManagerClient *self) { return self->interface; }

void
norvi_manager_client_set_limits (NorviManagerClient *self, GVariant *limits)
{
  g_clear_pointer (&self->limits, g_variant_unref);
  if (limits && g_variant_is_of_type (limits, G_VARIANT_TYPE ("a{su}"))) self->limits = g_variant_ref (limits);
}

guint
norvi_manager_client_limit (NorviManagerClient *self, const char *key, guint fallback)
{
  guint value;
  return self->limits && g_variant_lookup (self->limits, key, "u", &value) ? MIN (value, fallback) : fallback;
}

gboolean
norvi_manager_client_has (NorviManagerClient *self, const char *capability)
{
  if (!self->ready || !self->capabilities || !self->owner) return FALSE;
  GVariantIter iter; const char *value;
  g_variant_iter_init (&iter, self->capabilities);
  while (g_variant_iter_next (&iter, "&s", &value))
    if (g_str_equal (value, capability)) return TRUE;
  return FALSE;
}

static void
call_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(GTask) task = data;
  NorviManagerClient *self = g_task_get_source_object (task);
  g_autoptr(GError) error = NULL; GUnixFDList *fds = NULL;
  GVariant *reply = g_dbus_connection_call_with_unix_fd_list_finish (G_DBUS_CONNECTION (source), &fds, result, &error);
  guint generation = GPOINTER_TO_UINT (g_task_get_task_data (task));
  if (generation != self->generation) {
    g_clear_pointer (&reply, g_variant_unref); g_clear_object (&fds);
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "The connection changed. Refresh this panel to load the current settings.");
  } else if (!reply) {
    g_clear_object (&fds);
    g_dbus_error_strip_remote_error (error);
    if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT) || g_error_matches (error, G_DBUS_ERROR, G_DBUS_ERROR_NO_REPLY)) {
      GQuark domain = error->domain; gint code = error->code; g_clear_error (&error);
      error = g_error_new_literal (domain, code, "The service did not respond. Refresh this panel to try again.");
    }
    g_task_return_error (task, g_steal_pointer (&error));
  } else {
    CallResult *value = g_new0 (CallResult, 1); value->value = reply; value->fds = fds;
    g_task_return_pointer (task, value, (GDestroyNotify) call_result_free);
  }
}

void
norvi_manager_client_call (NorviManagerClient *self, const char *path,
                           const char *interface, const char *method,
                           GVariant *parameters, const GVariantType *reply_type,
                           GUnixFDList *input_fds, GAsyncReadyCallback callback, gpointer data)
{
  GTask *task = g_task_new (self, NULL, callback, data);
  g_autoptr(GVariant) owned_parameters = parameters ? g_variant_ref_sink (parameters) : NULL;
  g_task_set_task_data (task, GUINT_TO_POINTER (self->generation), NULL);
  if (!self->connection || !self->owner || !self->cancellable) {
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED, "The manager is unavailable");
    g_object_unref (task); return;
  }
  g_dbus_connection_call_with_unix_fd_list (self->connection, self->owner, path, interface, method,
                                           owned_parameters, reply_type, G_DBUS_CALL_FLAGS_NO_AUTO_START,
                                           (g_str_equal (method, "GetApplication") || g_str_equal (method, "GetArtwork") || g_str_equal (method, "GetHistory") ||
                                            g_str_equal (method, "GetDisplayPreviews")) ? 35000 :
                                           g_str_equal (method, "GetHealth") ? 10000 : 5000,
                                           input_fds, self->cancellable, call_ready, task);
}

GVariant *
norvi_manager_client_call_finish (NorviManagerClient *self, GAsyncResult *result,
                                  GUnixFDList **output_fds, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), NULL);
  CallResult *value = g_task_propagate_pointer (G_TASK (result), error);
  if (!value) return NULL;
  GVariant *reply = g_steal_pointer (&value->value);
  if (output_fds) *output_fds = g_steal_pointer (&value->fds);
  call_result_free (value); return reply;
}

static void
operation_return (GTask *task, NorviOperationResult *result, GError *error)
{
  Operation *op = g_task_get_task_data (task);
  if (op->done) { norvi_operation_result_free (result); g_clear_error (&error); return; }
  g_object_ref (task);
  op->done = TRUE;
  NorviManagerClient *self = g_task_get_source_object (task);
  if (error && op->request_id && op->persistent) self->uncertain = TRUE;
  if (op->finished_subscription) g_dbus_connection_signal_unsubscribe (op->connection, op->finished_subscription);
  if (op->changed_subscription) g_dbus_connection_signal_unsubscribe (op->connection, op->changed_subscription);
  op->finished_subscription = op->changed_subscription = 0;
  g_ptr_array_remove (self->operations, task);
  if (error) g_task_return_error (task, error);
  else g_task_return_pointer (task, result, (GDestroyNotify) norvi_operation_result_free);
  g_signal_emit (self, client_signals[CLIENT_CHANGED], 0);
  g_object_unref (task);
}

static void
pending_removed (GObject *source, GAsyncResult *result, gpointer data)
{
  (void) source; g_autoptr(GTask) task = data;
  Operation *op = g_task_get_task_data (task); NorviManagerClient *self = g_task_get_source_object (task);
  g_autoptr(GError) error = NULL;
  gboolean cleared = norvi_pending_store_finish (result, &error);
  if (cleared && self->pending && !g_strcmp0 (self->pending->request, op->request_id)) {
    g_clear_pointer (&self->pending, norvi_pending_record_free); self->uncertain = FALSE;
  }
  if (op->done) { g_signal_emit (self, client_signals[CLIENT_CHANGED], 0); return; }
  if (!cleared) {
    self->uncertain = TRUE;
    operation_return (task, NULL, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED,
                      "The action finished, but its recovery record could not be cleared. Check its status before starting another action."));
  } else operation_return (task, g_steal_pointer (&op->terminal), NULL);
  g_signal_emit (self, client_signals[CLIENT_CHANGED], 0);
}

static void
operation_complete (GTask *task, NorviOperationResult *result, GError *error)
{
  Operation *op = g_task_get_task_data (task);
  if (op->done) { norvi_operation_result_free (result); g_clear_error (&error); return; }
  NorviManagerClient *self = g_task_get_source_object (task);
  if (result && op->persistent && (g_str_equal (result->state, "interrupted") || g_str_equal (result->code, "outcome-unknown"))) {
    self->uncertain = TRUE;
    operation_return (task, result, NULL); return;
  }
  if (result && op->persisted && !op->clearing) {
    op->clearing = TRUE; op->terminal = result;
    norvi_pending_store_remove (self->store_key, op->request_id, pending_removed, g_object_ref (task)); return;
  }
  operation_return (task, result, error);
}

GVariant *
norvi_manager_client_dup_progress (NorviManagerClient *self)
{
  Operation *op = self->operations->len ? g_task_get_task_data (g_ptr_array_index (self->operations, 0)) : NULL;
  GVariantBuilder data; g_variant_builder_init (&data, G_VARIANT_TYPE_VARDICT);
  g_variant_builder_add (&data, "{sv}", "active", g_variant_new_boolean (op != NULL));
  g_variant_builder_add (&data, "{sv}", "phase", g_variant_new_string (op && op->phase ? op->phase : ""));
  g_variant_builder_add (&data, "{sv}", "message", g_variant_new_string (op && op->progress_message ? op->progress_message : ""));
  g_variant_builder_add (&data, "{sv}", "fraction", g_variant_new_double (op ? op->progress / 10000.0 : 0));
  g_variant_builder_add (&data, "{sv}", "determinate", g_variant_new_boolean (op && (op->progress > 0 || op->total_units > 0)));
  g_variant_builder_add (&data, "{sv}", "cancel-enabled", g_variant_new_boolean (op && op->path && op->can_cancel && !op->done && !op->clearing && !op->cancel_pending && !op->cancel_requested));
  g_variant_builder_add (&data, "{sv}", "cancel-pending", g_variant_new_boolean (op && op->cancel_pending));
  g_variant_builder_add (&data, "{sv}", "cancel-requested", g_variant_new_boolean (op && op->cancel_requested));
  return g_variant_ref_sink (g_variant_builder_end (&data));
}

static void
cancel_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(GTask) task = data; Operation *op = g_task_get_task_data (task);
  NorviManagerClient *self = NORVI_MANAGER_CLIENT (source); g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = norvi_manager_client_call_finish (self, result, NULL, &error);
  if (op->done) return;
  op->cancel_pending = FALSE;
  gboolean accepted = FALSE;
  if (reply) g_variant_get (reply, "(b)", &accepted);
  op->cancel_requested = accepted;
  g_free (op->progress_message);
  op->progress_message = g_strdup (accepted ? "Cancellation requested. Waiting for the action result…" :
                                  reply ? "The action is finishing. Waiting for its result…" :
                                          "Cancellation could not be requested. Waiting for the action result…");
  g_signal_emit (self, client_signals[CLIENT_CHANGED], 0);
  operation_read (task);
}

gboolean
norvi_manager_client_cancel_active (NorviManagerClient *self)
{
  if (!self->operations->len || !self->connection || !self->owner) return FALSE;
  GTask *task = g_ptr_array_index (self->operations, 0); Operation *op = g_task_get_task_data (task);
  if (!op->path || !op->can_cancel || op->done || op->clearing || op->cancel_pending || op->cancel_requested || op->generation != self->generation) return FALSE;
  op->cancel_pending = TRUE; g_signal_emit (self, client_signals[CLIENT_CHANGED], 0);
  norvi_manager_client_call (self, op->path, OPERATION_IFACE, "Cancel", NULL, G_VARIANT_TYPE ("(b)"), NULL, cancel_ready, g_object_ref (task));
  return TRUE;
}

static gboolean
read_progress (Operation *op, GVariant *properties)
{
  g_autoptr(GVariant) phase = g_variant_lookup_value (properties, "Phase", NULL);
  g_autoptr(GVariant) progress = g_variant_lookup_value (properties, "Progress", NULL);
  g_autoptr(GVariant) completed = g_variant_lookup_value (properties, "CompletedUnits", NULL);
  g_autoptr(GVariant) total = g_variant_lookup_value (properties, "TotalUnits", NULL);
  g_autoptr(GVariant) can_cancel = g_variant_lookup_value (properties, "CanCancel", NULL);
  if ((phase && (!g_variant_is_of_type (phase, G_VARIANT_TYPE_STRING) || strlen (g_variant_get_string (phase, NULL)) > 128)) ||
      (progress && (!g_variant_is_of_type (progress, G_VARIANT_TYPE_UINT32) || g_variant_get_uint32 (progress) > 10000)) ||
      (completed && !g_variant_is_of_type (completed, G_VARIANT_TYPE_UINT64)) ||
      (total && !g_variant_is_of_type (total, G_VARIANT_TYPE_UINT64)) ||
      (can_cancel && !g_variant_is_of_type (can_cancel, G_VARIANT_TYPE_BOOLEAN))) return FALSE;
  guint64 completed_value = completed ? g_variant_get_uint64 (completed) : 0;
  guint64 total_value = total ? g_variant_get_uint64 (total) : 0;
  if (total_value && completed_value > total_value) return FALSE;
  g_free (op->phase); op->phase = phase ? g_variant_dup_string (phase, NULL) : NULL;
  op->progress = progress ? g_variant_get_uint32 (progress) : 0;
  op->completed_units = completed_value; op->total_units = total_value;
  op->can_cancel = can_cancel && g_variant_get_boolean (can_cancel);
  return TRUE;
}

static gboolean
bounded_string (GVariant *properties, const char *name, const char **value, gsize maximum)
{
  return g_variant_lookup (properties, name, "&s", value) && strlen (*value) <= maximum;
}

static void
operation_properties_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(GTask) task = data; Operation *op = g_task_get_task_data (task);
  g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = norvi_manager_client_call_finish (NORVI_MANAGER_CLIENT (source), result, NULL, &error);
  if (op->done || op->clearing) return;
  op->reading = FALSE;
  if (!reply) { operation_complete (task, NULL, g_steal_pointer (&error)); return; }
  g_autoptr(GVariant) properties = g_variant_get_child_value (reply, 0);
  const char *state, *code, *message, *request, *kind, *result_path, *result_interface; gboolean partial;
  if (g_variant_n_children (properties) > 32 ||
      !bounded_string (properties, "State", &state, 32) ||
      !bounded_string (properties, "ResultCode", &code, 128) ||
      !bounded_string (properties, "Message", &message, 4096) ||
      !bounded_string (properties, "RequestId", &request, 128) || g_strcmp0 (request, op->request_id) ||
      !bounded_string (properties, "Kind", &kind, 64) || g_strcmp0 (kind, op->method) ||
      !g_variant_lookup (properties, "Partial", "b", &partial) ||
      !g_variant_lookup (properties, "Result", "&o", &result_path) || strlen (result_path) > 512 ||
      !bounded_string (properties, "ResultInterface", &result_interface, 128) || !read_progress (op, properties)) {
    operation_complete (task, NULL, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "The action returned invalid status data")); return;
  }
  if (!op->cancel_pending && !op->cancel_requested) { g_free (op->progress_message); op->progress_message = g_strdup (message); }
  if (!g_str_equal (state, "queued") && !g_str_equal (state, "running")) op->can_cancel = FALSE;
  g_signal_emit (NORVI_MANAGER_CLIENT (source), client_signals[CLIENT_CHANGED], 0);
  if (g_str_equal (state, "queued") || g_str_equal (state, "running")) {
    if (op->read_again) { op->read_again = FALSE; operation_read (task); }
    return;
  }
  if (!g_str_equal (state, "succeeded") && !g_str_equal (state, "failed") &&
      !g_str_equal (state, "cancelled") && !g_str_equal (state, "interrupted")) {
    operation_complete (task, NULL, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "The action returned an unknown state")); return;
  }
  NorviOperationResult *value = g_new0 (NorviOperationResult, 1);
  value->request_id = g_strdup (request); value->state = g_strdup (state); value->code = g_strdup (code);
  value->message = g_strdup (message); value->partial = partial;
  value->result = g_strdup (result_path); value->result_interface = g_strdup (result_interface);
  operation_complete (task, value, NULL);
}

static void
operation_read (GTask *task)
{
  Operation *op = g_task_get_task_data (task);
  if (op->done || op->clearing) return;
  if (op->reading) { op->read_again = TRUE; return; }
  op->reading = TRUE;
  norvi_manager_client_call (g_task_get_source_object (task), op->path, PROPERTIES_IFACE, "GetAll",
                             g_variant_new ("(s)", OPERATION_IFACE), G_VARIANT_TYPE ("(a{sv})"),
                             NULL, operation_properties_ready, g_object_ref (task));
}

static void
operation_signal (GDBusConnection *connection, const char *sender, const char *path,
                   const char *interface, const char *name, GVariant *parameters, gpointer data)
{
  (void) connection; (void) sender; (void) path; (void) interface; (void) name; (void) parameters;
  operation_read (G_TASK (data));
}

static void
operation_watch (GTask *task, const char *path)
{
  Operation *op = g_task_get_task_data (task); NorviManagerClient *self = g_task_get_source_object (task);
  if (strlen (path) > 512 || g_str_equal (path, "/")) {
    operation_complete (task, NULL, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "The service did not provide an action receipt")); return;
  }
  op->path = g_strdup (path);
  op->finished_subscription = g_dbus_connection_signal_subscribe (op->connection, self->owner,
      OPERATION_IFACE, "Finished", path, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
      operation_signal, g_object_ref (task), g_object_unref);
  op->changed_subscription = g_dbus_connection_signal_subscribe (op->connection, self->owner,
      PROPERTIES_IFACE, "PropertiesChanged", path, OPERATION_IFACE, G_DBUS_SIGNAL_FLAGS_NONE,
      operation_signal, g_object_ref (task), g_object_unref);
  operation_read (task);
}

static void
lookup_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(GTask) task = data; Operation *op = g_task_get_task_data (task);
  g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = norvi_manager_client_call_finish (NORVI_MANAGER_CLIENT (source), result, NULL, &error);
  if (op->done) return;
  gboolean known = FALSE; const char *path = "/";
  if (reply) g_variant_get (reply, "(b&o)", &known, &path);
  if (reply && known && g_str_equal (path, "/")) {
    NorviOperationResult *unused = g_new0 (NorviOperationResult, 1);
    unused->request_id = g_strdup (op->request_id); unused->state = g_strdup (op->submission_error ? "failed" : "cancelled");
    unused->code = g_strdup (op->submission_error ? "request-rejected" : "not-dispatched");
    unused->message = g_strdup (op->submission_error ? "The service confirmed that the action was not accepted. Refresh the current settings, then try again."
                                                   : "No earlier change was dispatched. You can choose a new action.");
    unused->result = g_strdup ("/"); unused->result_interface = g_strdup ("");
    operation_complete (task, unused, NULL); return;
  }
  if (!reply || !known) {
    operation_complete (task, NULL, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED,
                        "The action outcome is unknown. Check the current state before retrying; the action was not dispatched again.")); return;
  }
  operation_watch (task, path);
}

static void
recovery_done (GObject *source, GAsyncResult *result, gpointer data)
{
  (void) data; NorviManagerClient *self = NORVI_MANAGER_CLIENT (source);
  g_autoptr(GError) error = NULL;
  g_autoptr(NorviOperationResult) receipt = norvi_manager_client_operation_finish (self, result, &error);
  g_free (self->recovery_message);
  self->recovery_message = g_strdup (receipt ? receipt->message : error->message);
  g_signal_emit (self, client_signals[CLIENT_RECOVERED], 0, receipt ? receipt->state : "unknown",
                 receipt ? receipt->code : "outcome-unknown", self->recovery_message);
  g_signal_emit (self, client_signals[CLIENT_CHANGED], 0);
}

static void
maybe_recover (NorviManagerClient *self)
{
  if (!self->pending || self->recovery_loading || self->recovery_attempted || self->operations->len ||
      !norvi_manager_client_has (self, "operations.v1")) return;
  self->recovery_attempted = TRUE;
  g_free (self->recovery_message); self->recovery_message = g_strdup ("Checking the status of an earlier action…");
  GTask *task = g_task_new (self, NULL, recovery_done, NULL);
  Operation *op = g_new0 (Operation, 1); op->generation = self->generation;
  op->method = g_strdup (self->pending->method); op->request_id = g_strdup (self->pending->request);
  op->fingerprint = g_strdup (self->pending->fingerprint);
  op->connection = g_object_ref (self->connection); op->persistent = op->persisted = op->recovery = TRUE;
  op->arguments = g_variant_ref_sink (g_variant_new ("()"));
  g_task_set_task_data (task, op, (GDestroyNotify) operation_free);
  g_ptr_array_add (self->operations, g_object_ref (task));
  norvi_manager_client_call (self, self->root_path, OPERATIONS_IFACE, "LookupRequest",
                             g_variant_new ("(s)", op->request_id), G_VARIANT_TYPE ("(bo)"), NULL, lookup_ready, task);
  g_signal_emit (self, client_signals[CLIENT_CHANGED], 0);
}

static void
pending_loaded (GObject *source, GAsyncResult *result, gpointer data)
{
  (void) source; g_autoptr(NorviManagerClient) self = data; g_autoptr(GError) error = NULL;
  NorviPendingRecord *record = norvi_pending_store_load_finish (result, &error);
  self->recovery_loading = FALSE;
  g_clear_pointer (&self->pending, norvi_pending_record_free); self->pending = record;
  g_free (self->recovery_message);
  self->recovery_message = error ? g_strdup (error->message) : record ? g_strdup ("An earlier action is being checked before changes are available.") : NULL;
  self->uncertain = error || record;
  self->recovery_attempted = FALSE;
  maybe_recover (self); g_signal_emit (self, client_signals[CLIENT_CHANGED], 0);
}

void
norvi_manager_client_retry_recovery (NorviManagerClient *self)
{
  if (self->operations->len || self->recovery_loading) return;
  if (self->pending) { self->recovery_attempted = FALSE; maybe_recover (self); }
  else if (self->uncertain) {
    self->recovery_loading = TRUE; norvi_pending_store_load (self->store_key, pending_loaded, g_object_ref (self));
    g_signal_emit (self, client_signals[CLIENT_CHANGED], 0);
  }
}

static void
operation_accepted (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(GTask) task = data; Operation *op = g_task_get_task_data (task);
  g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = norvi_manager_client_call_finish (NORVI_MANAGER_CLIENT (source), result, NULL, &error);
  if (op->done) return;
  if (!reply) {
    op->submission_error = TRUE;
    norvi_manager_client_call (NORVI_MANAGER_CLIENT (source), norvi_manager_client_root (NORVI_MANAGER_CLIENT (source)),
                               OPERATIONS_IFACE, "LookupRequest", g_variant_new ("(s)", op->request_id),
                               G_VARIANT_TYPE ("(bo)"), NULL, lookup_ready, g_object_ref (task));
    return;
  }
  const char *path; g_variant_get (reply, "(&o)", &path); operation_watch (task, path);
}

static void
dispatch_operation (GTask *task)
{
  Operation *op = g_task_get_task_data (task); NorviManagerClient *self = g_task_get_source_object (task);
  GVariantBuilder parameters; g_variant_builder_init (&parameters, G_VARIANT_TYPE_TUPLE);
  g_variant_builder_add (&parameters, "s", op->request_id);
  for (gsize i = 0; i < g_variant_n_children (op->arguments); i++) {
    g_autoptr(GVariant) value = g_variant_get_child_value (op->arguments, i);
    g_variant_builder_add_value (&parameters, value);
  }
  norvi_manager_client_call (self, self->root_path, self->interface, op->method,
                             g_variant_builder_end (&parameters), G_VARIANT_TYPE ("(o)"),
                             op->input_fds, operation_accepted, g_object_ref (task));
}

static void
pending_saved (GObject *source, GAsyncResult *result, gpointer data)
{
  (void) source; g_autoptr(GTask) task = data;
  Operation *op = g_task_get_task_data (task); NorviManagerClient *self = g_task_get_source_object (task);
  g_autoptr(GError) error = NULL;
  gboolean saved = norvi_pending_store_finish (result, &error);
  if (saved) {
    op->persisted = TRUE;
    g_clear_pointer (&self->pending, norvi_pending_record_free);
    self->pending = g_new0 (NorviPendingRecord, 1);
    self->pending->request = g_strdup (op->request_id); self->pending->method = g_strdup (op->method);
    self->pending->fingerprint = g_strdup (op->fingerprint); self->pending->created_ms = g_get_real_time () / 1000;
    self->recovery_attempted = TRUE;
  }
  if (op->done) { g_signal_emit (self, client_signals[CLIENT_CHANGED], 0); return; }
  if (!saved) { operation_complete (task, NULL, g_steal_pointer (&error)); return; }
  dispatch_operation (task);
}

static void
request_created (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(GTask) task = data; Operation *op = g_task_get_task_data (task);
  NorviManagerClient *self = NORVI_MANAGER_CLIENT (source); g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = norvi_manager_client_call_finish (self, result, NULL, &error);
  if (op->done) return;
  if (!reply) { operation_complete (task, NULL, g_steal_pointer (&error)); return; }
  const char *request; gint64 deadline;
  g_variant_get (reply, "(&sx)", &request, &deadline);
  if (!*request || strlen (request) > 128 || deadline <= g_get_real_time () / 1000) {
    operation_complete (task, NULL, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "The service returned an invalid request token")); return;
  }
  op->request_id = g_strdup (request);
  if (op->persistent) {
    g_autofree char *representation = g_variant_print (op->arguments, TRUE);
    g_autofree char *semantic = g_strconcat (op->method, ":", g_variant_get_type_string (op->arguments), ":", representation, NULL);
    op->fingerprint = g_compute_checksum_for_string (G_CHECKSUM_SHA256, semantic, -1);
    NorviPendingRecord record = {op->request_id, op->method, op->fingerprint, g_get_real_time () / 1000};
    norvi_pending_store_save (self->store_key, &record, pending_saved, g_object_ref (task));
  } else {
    dispatch_operation (task);
  }
}

void
norvi_manager_client_operation (NorviManagerClient *self, const char *method,
                                GVariant *arguments, GUnixFDList *input_fds,
                                GAsyncReadyCallback callback, gpointer data)
{
  GTask *task = g_task_new (self, NULL, callback, data);
  if (!norvi_manager_client_has (self, "operations.v1") || norvi_manager_client_busy (self)) {
    g_variant_unref (g_variant_ref_sink (arguments));
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_BUSY, "The manager cannot accept another action yet");
    g_object_unref (task); return;
  }
  Operation *op = g_new0 (Operation, 1);
  op->generation = self->generation; op->method = g_strdup (method);
  op->persistent = !g_str_has_prefix (method, "Prepare") && !g_str_has_prefix (method, "Refresh") && !g_str_equal (method, "PreviewMaintenance");
  op->arguments = g_variant_ref_sink (arguments);
  op->input_fds = input_fds ? g_object_ref (input_fds) : NULL;
  op->connection = g_object_ref (self->connection);
  g_task_set_task_data (task, op, (GDestroyNotify) operation_free);
  g_ptr_array_add (self->operations, g_object_ref (task));
  g_clear_pointer (&self->recovery_message, g_free);
  g_signal_emit (self, client_signals[CLIENT_CHANGED], 0);
  norvi_manager_client_call (self, self->root_path, OPERATIONS_IFACE, "CreateRequest",
                             g_variant_new ("(s)", method), G_VARIANT_TYPE ("(sx)"),
                             NULL, request_created, task);
}

NorviOperationResult *
norvi_manager_client_operation_finish (NorviManagerClient *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), NULL);
  return g_task_propagate_pointer (G_TASK (result), error);
}
