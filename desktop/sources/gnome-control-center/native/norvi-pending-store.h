/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <gio/gio.h>

typedef struct {
  char *request;
  char *method;
  char *fingerprint;
  gint64 created_ms;
} NorviPendingRecord;
void norvi_pending_record_free (NorviPendingRecord *record);
G_DEFINE_AUTOPTR_CLEANUP_FUNC (NorviPendingRecord, norvi_pending_record_free)
void norvi_pending_store_load (const char *key, GAsyncReadyCallback callback, gpointer data);
NorviPendingRecord *norvi_pending_store_load_finish (GAsyncResult *result, GError **error);
void norvi_pending_store_save (const char *key, NorviPendingRecord *record,
                               GAsyncReadyCallback callback, gpointer data);
void norvi_pending_store_remove (const char *key, const char *request,
                                 GAsyncReadyCallback callback, gpointer data);
gboolean norvi_pending_store_finish (GAsyncResult *result, GError **error);
