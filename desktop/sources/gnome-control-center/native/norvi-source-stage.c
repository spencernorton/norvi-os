/* SPDX-License-Identifier: GPL-2.0-or-later */
#define _GNU_SOURCE
#include "norvi-source-stage.h"
#include <gio/gunixoutputstream.h>
#include <glib/gstdio.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>

static void
stage_worker (GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
  guint64 limit = *(guint64 *) data; guint64 total = 0;
  g_autoptr(GError) error = NULL; int writer = -1, reader = -1;
  g_autoptr(GOutputStream) output = NULL; g_autoptr(GUnixFDList) descriptors = NULL;
  g_autofree char *descriptor = NULL;
  g_autofree char *directory = g_build_filename (g_get_user_cache_dir (), "norvi-settings", NULL);
  struct stat st;
  if (!limit || limit > 64u * 1024u * 1024u || g_mkdir_with_parents (directory, 0700) ||
      g_lstat (directory, &st) || !S_ISDIR (st.st_mode) || st.st_uid != geteuid () || (st.st_mode & 0077)) {
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_FAILED, "A private image staging directory is unavailable"); return;
  }
  g_autofree char *temporary = g_build_filename (directory, "image-XXXXXX", NULL);
  writer = g_mkstemp_full (temporary, O_RDWR | O_CLOEXEC, 0600);
  if (writer < 0) { g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_FAILED, "The selected image could not be staged safely"); return; }
  if (unlink (temporary)) { close (writer); g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_FAILED, "The private image staging file could not be secured"); return; }
  output = g_unix_output_stream_new (writer, FALSE);
  for (;;) {
    guchar buffer[65536];
    gssize count = g_input_stream_read (G_INPUT_STREAM (source), buffer, sizeof buffer, cancellable, &error);
    if (count < 0) goto failed;
    if (!count) break;
    if ((guint64) count > limit - total) {
      g_set_error_literal (&error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "The selected image exceeds the supported size. Choose a smaller image."); goto failed;
    }
    if (!g_output_stream_write_all (output, buffer, count, NULL, cancellable, &error)) goto failed;
    total += count;
  }
  if (!total) { g_set_error_literal (&error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "The selected image is empty"); goto failed; }
  if (!g_output_stream_flush (output, cancellable, &error)) goto failed;
  descriptor = g_strdup_printf ("/proc/self/fd/%d", writer);
  reader = open (descriptor, O_RDONLY | O_CLOEXEC);
  if (reader < 0) { g_set_error_literal (&error, G_IO_ERROR, G_IO_ERROR_FAILED, "The staged image could not be opened read-only"); goto failed; }
  descriptors = g_unix_fd_list_new ();
  if (g_unix_fd_list_append (descriptors, reader, &error) != 0) goto failed;
  close (reader); close (writer);
  g_task_return_pointer (task, g_steal_pointer (&descriptors), g_object_unref); return;
failed:
  if (reader >= 0) close (reader);
  if (writer >= 0) close (writer);
  if (!error) g_set_error_literal (&error, G_IO_ERROR, G_IO_ERROR_FAILED, "The image could not be staged");
  g_task_return_error (task, g_steal_pointer (&error));
}

void
norvi_source_stage_stream (GInputStream *stream, guint64 limit, GCancellable *cancellable,
                           GAsyncReadyCallback callback, gpointer data)
{
  GTask *task = g_task_new (stream, cancellable, callback, data);
  guint64 *bound = g_new (guint64, 1); *bound = limit;
  g_task_set_task_data (task, bound, g_free); g_task_run_in_thread (task, stage_worker); g_object_unref (task);
}

GUnixFDList *
norvi_source_stage_stream_finish (GAsyncResult *result, GError **error)
{
  return g_task_propagate_pointer (G_TASK (result), error);
}
