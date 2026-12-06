/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <gio/gio.h>
#include <gio/gunixfdlist.h>

G_BEGIN_DECLS

#define NORVI_TYPE_MANAGER_CLIENT (norvi_manager_client_get_type ())
G_DECLARE_FINAL_TYPE (NorviManagerClient, norvi_manager_client, NORVI, MANAGER_CLIENT, GObject)

typedef struct {
  char *request_id;
  char *state;
  char *code;
  char *message;
  char *result;
  char *result_interface;
  gboolean partial;
} NorviOperationResult;

NorviManagerClient *norvi_manager_client_new (const char *root_path, const char *interface);
void norvi_manager_client_bind (NorviManagerClient *self, GDBusConnection *connection,
                                const char *owner, GVariant *capabilities,
                                guint64 revision, gboolean ready);
void norvi_manager_client_clear (NorviManagerClient *self);
void norvi_manager_client_set_ready (NorviManagerClient *self, gboolean ready);
gboolean norvi_manager_client_has (NorviManagerClient *self, const char *capability);
guint64 norvi_manager_client_revision (NorviManagerClient *self);
guint norvi_manager_client_generation (NorviManagerClient *self);
gboolean norvi_manager_client_busy (NorviManagerClient *self);
GVariant *norvi_manager_client_dup_progress (NorviManagerClient *self);
gboolean norvi_manager_client_cancel_active (NorviManagerClient *self);
void norvi_manager_client_retry_recovery (NorviManagerClient *self);
const char *norvi_manager_client_recovery_message (NorviManagerClient *self);
void norvi_manager_client_set_limits (NorviManagerClient *self, GVariant *limits);
guint norvi_manager_client_limit (NorviManagerClient *self, const char *key, guint fallback);
/* Main-context lease references, shared across client objects on this connection. */
void norvi_manager_client_resource_ref (NorviManagerClient *self, const char *path);
void norvi_manager_client_resource_unref (NorviManagerClient *self, const char *path);
const char *norvi_manager_client_root (NorviManagerClient *self);
const char *norvi_manager_client_interface (NorviManagerClient *self);

void norvi_manager_client_call (NorviManagerClient *self, const char *path,
                                const char *interface, const char *method,
                                GVariant *parameters, const GVariantType *reply_type,
                                GUnixFDList *input_fds, GAsyncReadyCallback callback,
                                gpointer data);
GVariant *norvi_manager_client_call_finish (NorviManagerClient *self, GAsyncResult *result,
                                           GUnixFDList **output_fds, GError **error);
void norvi_manager_client_operation (NorviManagerClient *self, const char *method,
                                     GVariant *arguments_without_request,
                                     GUnixFDList *input_fds,
                                     GAsyncReadyCallback callback, gpointer data);
NorviOperationResult *norvi_manager_client_operation_finish (NorviManagerClient *self,
                                                            GAsyncResult *result,
                                                            GError **error);
void norvi_operation_result_free (NorviOperationResult *result);
G_DEFINE_AUTOPTR_CLEANUP_FUNC (NorviOperationResult, norvi_operation_result_free)

G_END_DECLS
