/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <gio/gio.h>
#include <gio/gunixfdlist.h>

void norvi_source_stage_stream (GInputStream *stream, guint64 limit, GCancellable *cancellable,
                                GAsyncReadyCallback callback, gpointer data);
GUnixFDList *norvi_source_stage_stream_finish (GAsyncResult *result, GError **error);
