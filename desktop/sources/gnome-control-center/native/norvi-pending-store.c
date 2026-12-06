/* SPDX-License-Identifier: GPL-2.0-or-later */
#define _GNU_SOURCE
#include "norvi-pending-store.h"
#include <glib/gstdio.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>

typedef struct { char *key; char *request; char *contents; guint action; } StoreWork;

void
norvi_pending_record_free (NorviPendingRecord *record)
{
  if (!record) return;
  g_free (record->request); g_free (record->method); g_free (record->fingerprint); g_free (record);
}

static void
store_work_free (StoreWork *work)
{
  g_free (work->key); g_free (work->request); g_free (work->contents); g_free (work);
}

static void
store_error (GTask *task, const char *message)
{
  g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_FAILED, "%s", message);
}

static NorviPendingRecord *
parse_record (const char *contents, gsize length)
{
  g_autoptr(GKeyFile) file = g_key_file_new ();
  if (!g_key_file_load_from_data (file, contents, length, G_KEY_FILE_NONE, NULL)) return NULL;
  NorviPendingRecord *record = g_new0 (NorviPendingRecord, 1);
  record->request = g_key_file_get_string (file, "PendingAction", "Request", NULL);
  record->method = g_key_file_get_string (file, "PendingAction", "Method", NULL);
  record->fingerprint = g_key_file_get_string (file, "PendingAction", "Fingerprint", NULL);
  record->created_ms = g_key_file_get_int64 (file, "PendingAction", "CreatedAtMs", NULL);
  if (!record->request || !*record->request || strlen (record->request) > 128 ||
      !record->method || !*record->method || strlen (record->method) > 64 ||
      !record->fingerprint || strlen (record->fingerprint) != 64 || record->created_ms <= 0 ||
      !g_dbus_is_member_name (record->method)) { norvi_pending_record_free (record); return NULL; }
  for (guint i = 0; i < 64; i++) if (!g_ascii_isxdigit (record->fingerprint[i])) {
    norvi_pending_record_free (record); return NULL;
  }
  return record;
}

static void
store_worker (GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
  (void) source; (void) cancellable;
  StoreWork *work = data;
  if (!g_str_equal (work->key, "wallpaper") && !g_str_equal (work->key, "icons")) { store_error (task, "The action recovery store is invalid"); return; }
  g_autofree char *directory = g_build_filename (g_get_user_state_dir (), "norvi-settings", NULL);
  if (g_mkdir_with_parents (directory, 0700) != 0) { store_error (task, "The private action recovery directory is unavailable"); return; }
  int dir = open (directory, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  struct stat st;
  if (dir < 0 || fstat (dir, &st) || st.st_uid != geteuid () || (st.st_mode & 0077)) {
    if (dir >= 0) close (dir);
    store_error (task, "The action recovery directory must be private and owned by this user"); return;
  }
  g_autofree char *filename = g_strdup_printf ("pending-%s.ini", work->key);
  int lock = openat (dir, ".pending.lock", O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (lock < 0 || fstat (lock, &st) || !S_ISREG (st.st_mode) || st.st_uid != geteuid () || (st.st_mode & 0077) || flock (lock, LOCK_EX)) {
    if (lock >= 0) close (lock);
    close (dir); store_error (task, "The private action recovery lock is unavailable"); return;
  }
  int fd = openat (dir, filename, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  gboolean absent = fd < 0 && errno == ENOENT;
  g_autoptr(NorviPendingRecord) existing = NULL;
  if (fd >= 0) {
    char bytes[8193]; gsize length = 0;
    if (fstat (fd, &st) || !S_ISREG (st.st_mode) || st.st_uid != geteuid () ||
        (st.st_mode & 0077) || st.st_size <= 0 || st.st_size > 8192) {
      close (fd); close (lock); close (dir); store_error (task, "An earlier action has an unreadable recovery record; no new action was started"); return;
    }
    while (length < (gsize) st.st_size) {
      ssize_t count = read (fd, bytes + length, (gsize) st.st_size - length);
      if (count < 0 && errno == EINTR) continue;
      if (count <= 0) break;
      length += count;
    }
    close (fd); existing = parse_record (bytes, length);
    if (length != (gsize) st.st_size || !existing) {
      close (lock); close (dir); store_error (task, "An earlier action has an invalid recovery record; check it before starting another action"); return;
    }
  } else if (!absent) { close (lock); close (dir); store_error (task, "The earlier action recovery record cannot be opened safely"); return; }
  if (work->action == 0) {
    close (lock); close (dir); g_task_return_pointer (task, g_steal_pointer (&existing), (GDestroyNotify) norvi_pending_record_free); return;
  }
  if (work->action == 2) {
    if (existing && g_strcmp0 (existing->request, work->request)) {
      close (lock); close (dir); store_error (task, "A different action still needs recovery; its record was preserved"); return;
    }
    if (existing && (unlinkat (dir, filename, 0) || fsync (dir))) {
      close (lock); close (dir); store_error (task, "The completed action recovery record could not be cleared"); return;
    }
    close (lock); close (dir); g_task_return_boolean (task, TRUE); return;
  }
  if (existing) { close (lock); close (dir); store_error (task, "An earlier action must be checked before starting another action"); return; }
  fd = openat (dir, filename, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd < 0) { close (lock); close (dir); store_error (task, "The pending action could not be recorded safely; it was not dispatched"); return; }
  gsize length = strlen (work->contents), written = 0;
  while (written < length) {
    ssize_t count = write (fd, work->contents + written, length - written);
    if (count < 0 && errno == EINTR) continue;
    if (count <= 0) break;
    written += count;
  }
  gboolean saved = written == length && fsync (fd) == 0;
  close (fd); saved = saved && fsync (dir) == 0;
  close (lock); close (dir);
  if (!saved) { store_error (task, "The pending action was not durably recorded; it was not dispatched"); return; }
  g_task_return_boolean (task, TRUE);
}

static void
run_store (StoreWork *work, GAsyncReadyCallback callback, gpointer data)
{
  GTask *task = g_task_new (NULL, NULL, callback, data);
  g_task_set_task_data (task, work, (GDestroyNotify) store_work_free);
  g_task_run_in_thread (task, store_worker); g_object_unref (task);
}

void
norvi_pending_store_load (const char *key, GAsyncReadyCallback callback, gpointer data)
{
  StoreWork *work = g_new0 (StoreWork, 1); work->key = g_strdup (key); run_store (work, callback, data);
}

NorviPendingRecord *
norvi_pending_store_load_finish (GAsyncResult *result, GError **error)
{
  return g_task_propagate_pointer (G_TASK (result), error);
}

void
norvi_pending_store_save (const char *key, NorviPendingRecord *record, GAsyncReadyCallback callback, gpointer data)
{
  StoreWork *work = g_new0 (StoreWork, 1); work->key = g_strdup (key); work->action = 1;
  g_autoptr(GKeyFile) file = g_key_file_new ();
  g_key_file_set_string (file, "PendingAction", "Request", record->request);
  g_key_file_set_string (file, "PendingAction", "Method", record->method);
  g_key_file_set_string (file, "PendingAction", "Fingerprint", record->fingerprint);
  g_key_file_set_int64 (file, "PendingAction", "CreatedAtMs", record->created_ms);
  work->contents = g_key_file_to_data (file, NULL, NULL); run_store (work, callback, data);
}

void
norvi_pending_store_remove (const char *key, const char *request, GAsyncReadyCallback callback, gpointer data)
{
  StoreWork *work = g_new0 (StoreWork, 1); work->key = g_strdup (key); work->action = 2;
  work->request = g_strdup (request); run_store (work, callback, data);
}

gboolean
norvi_pending_store_finish (GAsyncResult *result, GError **error)
{
  return g_task_propagate_boolean (G_TASK (result), error);
}
