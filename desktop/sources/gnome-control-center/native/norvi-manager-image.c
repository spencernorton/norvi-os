/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "norvi-manager-image.h"
#include <gio/gunixinputstream.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <string.h>

#define MAX_IMAGE_BYTES (8u * 1024u * 1024u)
#define MAX_IMAGE_DIMENSION 2048u

typedef struct {
  char *path;
  guint generation;
  guint width, height;
  guint maximum_dimension;
  guint64 bytes;
  char *sha256;
  int fd;
  gboolean held;
} ImageRequest;

static void
image_request_free (ImageRequest *request)
{
  if (request->fd >= 0) close (request->fd);
  g_free (request->path); g_free (request->sha256); g_free (request);
}

static guint32
read_be32 (const guchar *p)
{
  return ((guint32) p[0] << 24) | ((guint32) p[1] << 16) | ((guint32) p[2] << 8) | p[3];
}

static void
decode_worker (GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
  (void) source;
  ImageRequest *request = data; g_autoptr(GError) error = NULL;
  struct stat st;
  int flags = fcntl (request->fd, F_GETFL);
  if (flags < 0 || (flags & O_ACCMODE) != O_RDONLY || fstat (request->fd, &st) ||
      !S_ISREG (st.st_mode) || st.st_size <= 0 || (guint64) st.st_size != request->bytes) {
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "The preview asset is not a bounded read-only regular file"); return;
  }
  if (lseek (request->fd, 0, SEEK_SET) < 0) {
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "The preview asset cannot be read safely"); return;
  }
  g_autoptr(GInputStream) stream = g_unix_input_stream_new (request->fd, FALSE);
  g_autofree guchar *data_bytes = g_malloc (request->bytes);
  gsize read_bytes = 0;
  if (!g_input_stream_read_all (stream, data_bytes, request->bytes, &read_bytes, cancellable, &error) ||
      read_bytes != request->bytes) {
    if (error) g_task_return_error (task, g_steal_pointer (&error));
    else g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "The preview asset was truncated");
    return;
  }
  static const guchar png_signature[] = {137,80,78,71,13,10,26,10};
  if (read_bytes < 33 || memcmp (data_bytes, png_signature, 8) ||
      read_be32 (data_bytes + 8) != 13 || memcmp (data_bytes + 12, "IHDR", 4) ||
      read_be32 (data_bytes + 16) != request->width || read_be32 (data_bytes + 20) != request->height) {
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "The preview PNG does not match its declared dimensions"); return;
  }
  g_autofree char *sha256 = g_compute_checksum_for_data (G_CHECKSUM_SHA256, data_bytes, read_bytes);
  if (!g_str_equal (sha256, request->sha256)) {
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "The preview asset checksum did not match"); return;
  }
  g_autoptr(GBytes) bytes = g_bytes_new_take (g_steal_pointer (&data_bytes), read_bytes);
  /* GTK's own PNG loader is thread-safe and avoids starting a sandboxed
   * GdkPixbuf loader per thumbnail; only downscaling uses GdkPixbuf. */
  if (request->width <= request->maximum_dimension && request->height <= request->maximum_dimension) {
    GdkTexture *texture = gdk_texture_new_from_bytes (bytes, &error);
    if (texture && ((guint) gdk_texture_get_width (texture) != request->width || (guint) gdk_texture_get_height (texture) != request->height)) {
      g_clear_object (&texture);
      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "The preview PNG decoded to unexpected dimensions"); return;
    }
    if (texture) { g_task_return_pointer (task, texture, g_object_unref); return; }
    g_clear_error (&error);
  }
  g_autoptr(GInputStream) image = g_memory_input_stream_new_from_bytes (bytes);
  GdkPixbuf *pixbuf = gdk_pixbuf_new_from_stream_at_scale (image,
      MIN (request->maximum_dimension, request->width), MIN (request->maximum_dimension, request->height),
      TRUE, cancellable, &error);
  if (!pixbuf) { g_task_return_error (task, g_steal_pointer (&error)); return; }
  g_task_return_pointer (task, pixbuf, g_object_unref);
}

static void
asset_opened (GObject *source, GAsyncResult *result, gpointer data)
{
  GTask *task = data; ImageRequest *request = g_task_get_task_data (task);
  g_autoptr(GError) error = NULL; g_autoptr(GUnixFDList) fds = NULL;
  g_autoptr(GVariant) reply = norvi_manager_client_call_finish (NORVI_MANAGER_CLIENT (source), result, &fds, &error);
  if (!reply) { g_task_return_error (task, g_steal_pointer (&error)); g_object_unref (task); return; }
  gint index; g_variant_get (reply, "(h)", &index);
  if (!fds || g_unix_fd_list_get_length (fds) != 1 || index != 0) {
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "The service returned an invalid preview descriptor"); g_object_unref (task); return;
  }
  request->fd = g_unix_fd_list_get (fds, index, &error);
  if (request->fd < 0) { g_task_return_error (task, g_steal_pointer (&error)); g_object_unref (task); return; }
  g_task_run_in_thread (task, decode_worker); g_object_unref (task);
}

static void
asset_properties_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  GTask *task = data; ImageRequest *request = g_task_get_task_data (task);
  NorviManagerClient *client = NORVI_MANAGER_CLIENT (source);
  g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = norvi_manager_client_call_finish (client, result, NULL, &error);
  if (!reply) { g_task_return_error (task, g_steal_pointer (&error)); g_object_unref (task); return; }
  g_autoptr(GVariant) props = g_variant_get_child_value (reply, 0);
  const char *mime, *sha256;
  if (g_variant_n_children (props) > 12 ||
      !g_variant_lookup (props, "MimeType", "&s", &mime) || !g_str_equal (mime, "image/png") ||
      !g_variant_lookup (props, "Width", "u", &request->width) || !request->width || request->width > norvi_manager_client_limit (client, "preview-edge", MAX_IMAGE_DIMENSION) ||
      !g_variant_lookup (props, "Height", "u", &request->height) || !request->height || request->height > norvi_manager_client_limit (client, "preview-edge", MAX_IMAGE_DIMENSION) ||
      !g_variant_lookup (props, "SizeBytes", "t", &request->bytes) || request->bytes < 33 || request->bytes > norvi_manager_client_limit (client, "preview-bytes", MAX_IMAGE_BYTES) ||
      !g_variant_lookup (props, "Sha256", "&s", &sha256) || strlen (sha256) != 64) {
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "The service returned unsupported preview metadata"); g_object_unref (task); return;
  }
  for (guint i = 0; i < 64; i++) if (!g_ascii_isxdigit (sha256[i])) {
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "The service returned an invalid preview checksum"); g_object_unref (task); return;
  }
  request->sha256 = g_ascii_strdown (sha256, -1);
  norvi_manager_client_call (client, request->path, "tech.norvi.SettingsAsset1", "OpenReadOnly", NULL,
                             G_VARIANT_TYPE ("(h)"), NULL, asset_opened, task);
}

void
norvi_manager_image_load (NorviManagerClient *client, const char *asset, guint maximum_dimension,
                          GAsyncReadyCallback callback, gpointer data)
{
  GTask *task = g_task_new (client, NULL, callback, data);
  if (!norvi_manager_client_has (client, "assets.fd.v1") || !g_variant_is_object_path (asset) ||
      g_str_equal (asset, "/") || strlen (asset) > 512) {
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "This preview asset is unavailable"); g_object_unref (task); return;
  }
  ImageRequest *request = g_new0 (ImageRequest, 1);
  request->path = g_strdup (asset); request->fd = -1;
  request->generation = norvi_manager_client_generation (client);
  norvi_manager_client_resource_ref (client, asset); request->held = TRUE;
  request->maximum_dimension = CLAMP (maximum_dimension, 1, 1024);
  g_task_set_task_data (task, request, (GDestroyNotify) image_request_free);
  norvi_manager_client_call (client, asset, "org.freedesktop.DBus.Properties", "GetAll",
                             g_variant_new ("(s)", "tech.norvi.SettingsAsset1"),
                             G_VARIANT_TYPE ("(a{sv})"), NULL, asset_properties_ready, task);
}

GdkTexture *
norvi_manager_image_load_finish (NorviManagerClient *client, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, client), NULL);
  ImageRequest *request = g_task_get_task_data (G_TASK (result));
  if (request && request->held) {
    if (request->generation == norvi_manager_client_generation (client)) norvi_manager_client_resource_unref (client, request->path);
    request->held = FALSE;
  }
  g_autoptr(GObject) decoded = g_task_propagate_pointer (G_TASK (result), error);
  if (!decoded) return NULL;
  if (request->generation != norvi_manager_client_generation (client)) {
    g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_CANCELLED, "The preview belongs to an earlier service owner"); return NULL;
  }
  if (GDK_IS_TEXTURE (decoded)) return GDK_TEXTURE (g_steal_pointer (&decoded));
  GdkPixbuf *pixels = GDK_PIXBUF (decoded);
  g_autoptr(GBytes) bytes = gdk_pixbuf_read_pixel_bytes (pixels);
  return gdk_memory_texture_new (gdk_pixbuf_get_width (pixels), gdk_pixbuf_get_height (pixels),
                                 gdk_pixbuf_get_has_alpha (pixels) ? GDK_MEMORY_R8G8B8A8 : GDK_MEMORY_R8G8B8,
                                 bytes, gdk_pixbuf_get_rowstride (pixels));
}
