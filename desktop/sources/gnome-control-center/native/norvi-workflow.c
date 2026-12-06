/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "norvi-workflow.h"
#include "norvi-manager-client.h"
#include "norvi-manager-image.h"
#include "norvi-wallpaper-extra.h"
#include "norvi-icon-plans.h"
#include "norvi-icon-info.h"
#include "norvi-icon-health.h"
#include "norvi-source-stage.h"
#include <gio/gfiledescriptorbased.h>
#include <gio/gdesktopappinfo.h>
#include <glib/gi18n.h>
#include <string.h>

#define PROPERTIES "org.freedesktop.DBus.Properties"
#define WALL_DISPLAY "tech.norvi.WallpaperDisplay1"
#define WALL_CONFIG "tech.norvi.WallpaperConfiguration1"
#define WALL_LIBRARY "tech.norvi.WallpaperLibrary1"
#define ICON_APP "tech.norvi.IconApplication1"
#define ICON_PREPARED "tech.norvi.IconPreparedArtwork1"
#define PAGE_SIZE 30u

typedef struct { GtkWidget *box; GtkProgressBar *bar; GtkLabel *label; GtkButton *cancel; GtkSpinner *spinner; } ProgressView;

typedef struct {
  char *id, *name, *path, *kind, *status;
  char *uri, *mode, *draft_uri, *draft_mode, *connector, *identity, *last_apply, *remembered_id;
  gboolean managed, visible, pinned, can_bind, can_name;
  gint x, y, width, height;
  GtkPicture *tile_picture; /* weak: owned by the display overview */
} Item;

typedef struct { char *uri, *mode; GdkTexture *texture; } TilePreview;

#define DISPLAY_PREVIEW_EDGE 640u
/* Matches wallpaper-suite previewSizing.js LIBRARY_THUMBNAIL for the warm cache. */
#define LIBRARY_THUMB_WIDTH 432u
#define LIBRARY_THUMB_HEIGHT 270u

struct _NorviWorkflow {
  GObject parent_instance;
  gboolean wallpaper;
  NorviManagerClient *client;
  NorviWallpaperExtra *wallpaper_extra;
  NorviIconPlans *icon_plans;
  NorviIconInfo *icon_info;
  NorviIconHealth *icon_health;
  gboolean prepared_preview_loaded;
  GHashTable *pages, *leases;
  GPtrArray *items, *pending_items, *cursor_trail;
  guint pending_count;
  gboolean pending_invalid, model_ready, config_ready, updating, image_loaded, operation_pending, input_pending, catalog_failed;
  GCancellable *input_cancellable;
  GWeakRef recovery_dialog;
  guint catalog_serial, detail_serial, selection_serial, preview_serial;
  guint search_source;
  char *selected, *topology, *pending_topology, *cursor, *next_cursor;
  char *prepared, *prepared_app, *library;
  GVariant *preview_frames;
  char *prepared_canonical; /* transparent prepared artwork shown as the preview */
  char **application_actions;
  guint64 detail_revision, configuration_revision, preparation_revision, prepared_revision;
  gboolean policy_offered, policy_enabled, detail_ready;
  /* Set while a ready panel re-reads a new service revision: content stays on
   * screen and only actions pause until the fresh state is bound. */
  gboolean revalidating;
  /* The application on screen is being re-read: its content stays visible but
   * actions wait for a validated fresh detail (and stay off if that fails). */
  gboolean detail_stale;
  char *policy_id;
  char *detail_shown; /* application whose detail is on screen */
  char *last_operation, *last_code, *feedback_text;
  GtkSearchEntry *search;
  GtkListBox *list;
  AdwWrapBox *monitors;
  GHashTable *tile_previews;
  guint tiles_serial;
  gboolean tiles_inflight, tiles_again;
  GtkButton *recovery_retry;
  GtkScrolledWindow *list_scroll;
  GtkLabel *summary, *feedback, *selected_title, *details;
  GtkWidget *empty;
  GtkButton *previous, *next, *choose, *paste, *apply, *discard, *restore, *preview_button, *undo;
  GtkPicture *picture;
  GtkLabel *picture_status;
  guint picture_status_source;
  char *picture_status_pending;
  char *wallpaper_preview_key;
  GdkTexture *wallpaper_preview_texture;
  gboolean wallpaper_preview_pending;
  AdwComboRow *mode, *preview_size, *preview_background;
  AdwSwitchRow *pin, *protect, *policy;
  GtkButton *repair, *adopt, *forget, *draft_preview;
  GtkWidget *repair_row;
  GtkWidget *suggestions, *icon_detail, *icon_empty; /* search-as-you-type Icons layout */
  Item *selected_snapshot; /* the chosen app outlives later searches */
  char *preselect_id; /* deep-link target until served or superseded */
  guint preselect_serial;
  guint focus_check_source;
  gboolean catalog_from_search;
  GtkMenuButton *icon_menu;
  GtkButton *icon_browse, *icon_history;
  GtkCheckButton *show_hidden, *dock_only;
  GtkDropDown *filter;
  GtkButton *rotation_save, *rotation_next, *rotation_discard, *rotation_toggle;
  gboolean rotation_dirty, rotation_current_enabled, rotation_current_reset;
  guint64 configuration_latest_revision;
  GVariant *configuration_properties;
  AdwSwitchRow *rotation_enabled, *rotation_sync, *rotation_reset;
  AdwSpinRow *rotation_interval;
  AdwComboRow *rotation_order;
  GtkWidget *rotation_options, *rotation_advanced, *rotation_actions;
  GtkGridView *library_grid;
  GtkWidget *library_header_clamp, *library_grid_clamp;
  GtkScrolledWindow *library_scroller;
  GListStore *library_store;
  GQueue *library_wanted;
  GPtrArray *library_loading_items, *library_op_batch;
  char *library_model_query;
  guint64 library_revision;
  guint library_model_serial, library_op_serial, library_thumb_source, library_thumb_inflight, library_loaded_count;
  gboolean library_loading;
  GtkAdjustment *library_adjustment; /* weak: the Library grid's scroller */
  char *library_target_uri;
  gboolean library_loading_more, quiet_operation;
  AdwAnimation *library_scroll; /* wheel glide on the Library section */
  double library_scroll_target;
  /* Test-only scroll benchmark (NORVI_READINESS_TEST). */
  GArray *bench_frames; GdkFrameClock *bench_clock; gulong bench_paint, bench_layout; guint bench_layouts, bench_source; gint64 bench_last, bench_started; gboolean bench_done; double bench_stats[6];
  GtkSearchEntry *library_search;
  GtkButton *library_refresh, *library_current, *library_random, *library_folder;
  GtkDropDown *library_sort, *library_kind;
  GtkLabel *library_folder_label;
  char *library_cursor, *library_next_cursor, *library_current_id;
  GPtrArray *library_trail;
  guint library_serial;
  guint library_auto_source;
  gboolean library_requested, library_refresh_pending, library_thumbnails_pending, library_failed;
  GtkLabel *library_status, *library_diagnostics;
  GPtrArray *feedback_labels, *progress_views;
  GtkDropDown *artwork_kind;
  GtkSearchEntry *artwork_search;
  GtkListBox *history_list;
  GtkFlowBox *artwork_grid;
  GtkLabel *artwork_status, *history_status;
  GtkButton *history_refresh;
  char *artwork_next_cursor;
  GHashTable *artwork_textures;  /* "kind\nid" -> GdkTexture, reused across reloads */
  GPtrArray *artwork_staging;    /* tiles of a refresh, swapped in when complete */
  guint artwork_pending;         /* thumbnails of the current page still loading */
  gboolean artwork_inflight, artwork_scroll_top;
  guint64 artwork_revision;          /* revision of the last complete grid */
  guint64 artwork_loading_revision;  /* revision of the load in progress */
  guint artwork_serial, history_serial;
};
G_DEFINE_TYPE (NorviWorkflow, norvi_workflow, G_TYPE_OBJECT)

enum { SECTION_REQUESTED, TOAST_REQUESTED, N_SIGNALS };
static guint signals[N_SIGNALS];

typedef struct {
  GWeakRef workflow, widget;
  guint generation, serial, selection, preview, index;
  guint64 revision;
  gboolean choice;
  char *kind, *target, *path, *lease;
  GPtrArray *batch;
} Request;

static void update_controls (NorviWorkflow *self);
static void progress_view_free (ProgressView *view);
static void refresh_catalog (NorviWorkflow *self);
static void refresh_configuration (NorviWorkflow *self);
static void load_selected (NorviWorkflow *self);
static void preselect_resolve (NorviWorkflow *self);
static void prepare_wallpaper_preview (NorviWorkflow *self);
static void operation_ready (GObject *source, GAsyncResult *result, gpointer data);
static void start_operation (NorviWorkflow *self, const char *method, GVariant *arguments,
                             GUnixFDList *fds, const char *kind);
static void load_library_page (NorviWorkflow *self, gboolean append);
static void library_mark_current (NorviWorkflow *self);
static void library_load_thumbnails (GtkButton *button, NorviWorkflow *self);
static void queue_library_work (NorviWorkflow *self);
static gboolean section_mapped (NorviWorkflow *self, const char *section);
static void refresh_icon_extras (NorviWorkflow *self, const char *section);
static void icon_art_activated (GtkListBox *list, GtkListBoxRow *row, NorviWorkflow *self);
static void artwork_tile_activated (GtkFlowBox *grid, GtkFlowBoxChild *child, NorviWorkflow *self);
static void artwork_update_status (NorviWorkflow *self, gboolean empty);
static void artwork_scroll_top (NorviWorkflow *self);
static void icon_extra_refresh_clicked (GtkButton *button, NorviWorkflow *self);
static void artwork_search_changed (GtkSearchEntry *entry, NorviWorkflow *self);
static void artwork_kind_changed (GtkDropDown *dropdown, GParamSpec *pspec, NorviWorkflow *self);

static void
tile_preview_free (TilePreview *preview)
{
  g_free (preview->uri); g_free (preview->mode); g_clear_object (&preview->texture); g_free (preview);
}

static gboolean
norvi_live_ui_mode (void)
{
  return g_strcmp0 (g_getenv ("NORVI_READINESS_TEST"), "1") != 0 &&
         g_strcmp0 (g_getenv ("NORVI_SETTINGS_PREVIEW"), "1") != 0;
}

typedef struct {
  char *id, *name, *connector, *uri, *mode, *identity, *remembered_id;
  gint x, y, width, height;
  gboolean pinned, can_bind, can_name;
} CachedDisplay;

static struct {
  gboolean has_displays;
  GPtrArray *displays;
  char *selected_id;
  GHashTable *textures; /* "id\x1furi\x1fmode" -> GdkTexture* */
  gboolean has_rotation;
  gboolean rotation_enabled, rotation_sync, rotation_reset;
  guint rotation_interval;
  char *rotation_order;
} wallpaper_cache;

static void
cached_display_free (CachedDisplay *entry)
{
  if (!entry) return;
  g_free (entry->id); g_free (entry->name); g_free (entry->connector);
  g_free (entry->uri); g_free (entry->mode); g_free (entry->identity); g_free (entry->remembered_id);
  g_free (entry);
}

static void
wallpaper_cache_save_displays (NorviWorkflow *self)
{
  if (!self->wallpaper || !norvi_live_ui_mode ()) return;
  if (!wallpaper_cache.displays)
    wallpaper_cache.displays = g_ptr_array_new_with_free_func ((GDestroyNotify) cached_display_free);
  g_ptr_array_set_size (wallpaper_cache.displays, 0);
  for (guint i = 0; i < self->items->len; i++) {
    Item *item = g_ptr_array_index (self->items, i);
    CachedDisplay *copy = g_new0 (CachedDisplay, 1);
    copy->id = g_strdup (item->id); copy->name = g_strdup (item->name);
    copy->connector = g_strdup (item->connector); copy->uri = g_strdup (item->uri);
    copy->mode = g_strdup (item->mode); copy->identity = g_strdup (item->identity);
    copy->remembered_id = g_strdup (item->remembered_id);
    copy->x = item->x; copy->y = item->y; copy->width = item->width; copy->height = item->height;
    copy->pinned = item->pinned; copy->can_bind = item->can_bind; copy->can_name = item->can_name;
    g_ptr_array_add (wallpaper_cache.displays, copy);
  }
  g_free (wallpaper_cache.selected_id);
  wallpaper_cache.selected_id = g_strdup (self->selected);
  wallpaper_cache.has_displays = TRUE;
}

static void
wallpaper_cache_save_texture (const char *id, const char *uri, const char *mode, GdkTexture *texture)
{
  if (!norvi_live_ui_mode () || !id || !uri || !mode || !texture) return;
  if (!wallpaper_cache.textures)
    wallpaper_cache.textures = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_object_unref);
  if (g_hash_table_size (wallpaper_cache.textures) >= 16)
    g_hash_table_remove_all (wallpaper_cache.textures);
  g_hash_table_replace (wallpaper_cache.textures,
                        g_strconcat (id, "\x1f", uri, "\x1f", mode, NULL),
                        g_object_ref (texture));
}

static GdkTexture *
wallpaper_cache_lookup_texture (const char *id, const char *uri, const char *mode)
{
  if (!wallpaper_cache.textures || !id || !uri || !mode) return NULL;
  g_autofree char *key = g_strconcat (id, "\x1f", uri, "\x1f", mode, NULL);
  return g_hash_table_lookup (wallpaper_cache.textures, key);
}

static void
wallpaper_cache_save_rotation (gboolean enabled, guint interval, const char *order, gboolean sync, gboolean reset)
{
  if (!norvi_live_ui_mode ()) return;
  wallpaper_cache.has_rotation = TRUE;
  wallpaper_cache.rotation_enabled = enabled;
  wallpaper_cache.rotation_interval = interval;
  g_free (wallpaper_cache.rotation_order);
  wallpaper_cache.rotation_order = g_strdup (order);
  wallpaper_cache.rotation_sync = sync;
  wallpaper_cache.rotation_reset = reset;
}

static void
picture_status_cancel (NorviWorkflow *self)
{
  if (self->picture_status_source) {
    g_source_remove (self->picture_status_source);
    self->picture_status_source = 0;
  }
  g_clear_pointer (&self->picture_status_pending, g_free);
}

static gboolean
picture_status_reveal_cb (gpointer data)
{
  NorviWorkflow *self = data;
  self->picture_status_source = 0;
  if (self->picture_status && self->picture_status_pending && !self->image_loaded) {
    gtk_label_set_text (self->picture_status, self->picture_status_pending);
    gtk_widget_set_visible (GTK_WIDGET (self->picture_status), TRUE);
  }
  g_clear_pointer (&self->picture_status_pending, g_free);
  return G_SOURCE_REMOVE;
}

static void
picture_status_show_delayed (NorviWorkflow *self, const char *text, guint delay_ms)
{
  picture_status_cancel (self);
  if (!self->picture_status || !text || !*text) return;
  if (!norvi_live_ui_mode ()) {
    gtk_label_set_text (self->picture_status, text);
    gtk_widget_set_visible (GTK_WIDGET (self->picture_status), TRUE);
    return;
  }
  self->picture_status_pending = g_strdup (text);
  self->picture_status_source = g_timeout_add (delay_ms, picture_status_reveal_cb, self);
}

/* Integer-only twin of wallpaper-suite's displayPreviewSize(): identical
 * dimensions let interactive previews reuse the background warmer's cache. */
static void
display_preview_size (gint width, gint height, guint *out_width, guint *out_height)
{
  guint64 w = MAX (width, 1), h = MAX (height, 1), e = DISPLAY_PREVIEW_EDGE;
  if (w >= h) { *out_width = (guint) e; *out_height = (guint) ((2 * e * h + w) / (2 * w)); }
  else { *out_height = (guint) e; *out_width = (guint) ((2 * e * w + h) / (2 * h)); }
  *out_width = CLAMP (*out_width, 1u, 2048u); *out_height = CLAMP (*out_height, 1u, 2048u);
}

static void
item_set_tile (Item *item, GtkPicture *picture)
{
  if (item->tile_picture) g_object_remove_weak_pointer (G_OBJECT (item->tile_picture), (gpointer *) &item->tile_picture);
  item->tile_picture = picture;
  if (picture) g_object_add_weak_pointer (G_OBJECT (picture), (gpointer *) &item->tile_picture);
}

static void
item_free (Item *item)
{
  if (!item) return;
  item_set_tile (item, NULL);
  g_free (item->id); g_free (item->name); g_free (item->path); g_free (item->kind); g_free (item->status);
  g_free (item->uri); g_free (item->mode); g_free (item->draft_uri); g_free (item->draft_mode);
  g_free (item->connector); g_free (item->identity); g_free (item->last_apply); g_free (item->remembered_id); g_free (item);
}

static Request *
request_new (NorviWorkflow *self, const char *kind)
{
  Request *request = g_new0 (Request, 1);
  g_weak_ref_init (&request->workflow, self); g_weak_ref_init (&request->widget, NULL);
  request->generation = norvi_manager_client_generation (self->client);
  request->serial = self->catalog_serial; request->selection = self->selection_serial;
  request->preview = self->preview_serial; request->kind = g_strdup (kind);
  request->target = g_strdup (self->selected); request->revision = self->detail_revision;
  return request;
}

static void
lease_clear (NorviWorkflow *self, const char *group)
{
  GPtrArray *paths = g_hash_table_lookup (self->leases, group);
  if (!paths) return;
  for (guint i = 0; i < paths->len; i++) norvi_manager_client_resource_unref (self->client, g_ptr_array_index (paths, i));
  g_hash_table_remove (self->leases, group);
}

static void
lease_add (NorviWorkflow *self, const char *group, const char *path)
{
  if (!path || g_str_equal (path, "/")) return;
  GPtrArray *paths = g_hash_table_lookup (self->leases, group);
  if (!paths) { paths = g_ptr_array_new_with_free_func (g_free); g_hash_table_insert (self->leases, g_strdup (group), paths); }
  norvi_manager_client_resource_ref (self->client, path); g_ptr_array_add (paths, g_strdup (path));
}

static void
lease_replace (NorviWorkflow *self, const char *group, const char *replacement)
{
  GPtrArray *paths = g_hash_table_lookup (self->leases, replacement);
  if (paths) g_ptr_array_ref (paths);
  lease_clear (self, group); g_hash_table_remove (self->leases, replacement);
  if (paths) g_hash_table_insert (self->leases, g_strdup (group), paths);
}

static void
request_hold (Request *request, NorviWorkflow *self, const char *path)
{
  request->lease = g_strdup (path); norvi_manager_client_resource_ref (self->client, path);
}

static void
request_free (Request *request)
{
  g_autoptr(NorviWorkflow) self = g_weak_ref_get (&request->workflow);
  if (self && request->generation == norvi_manager_client_generation (self->client) && request->lease)
    norvi_manager_client_resource_unref (self->client, request->lease);
  g_free (request->lease); g_weak_ref_clear (&request->widget); g_weak_ref_clear (&request->workflow); g_free (request->kind);
  g_free (request->target); g_free (request->path); g_clear_pointer (&request->batch, g_ptr_array_unref); g_free (request);
}
G_DEFINE_AUTOPTR_CLEANUP_FUNC (Request, request_free)

static NorviWorkflow *
request_get (Request *request)
{
  NorviWorkflow *self = g_weak_ref_get (&request->workflow);
  if (self && request->generation != norvi_manager_client_generation (self->client))
    g_clear_object (&self);
  return self;
}

static gboolean
get_string (GVariant *properties, const char *name, const char **value, gsize maximum)
{
  return g_variant_lookup (properties, name, "&s", value) && strlen (*value) <= maximum;
}

static gboolean
known_value (const char *value, const char * const *values)
{
  return value && g_strv_contains (values, value);
}

static GtkWidget *
text_label (const char *text, const char *style)
{
  GtkWidget *label = gtk_label_new (text);
  gtk_label_set_xalign (GTK_LABEL (label), 0); gtk_label_set_wrap (GTK_LABEL (label), TRUE);
  gtk_label_set_wrap_mode (GTK_LABEL (label), PANGO_WRAP_WORD_CHAR);
  if (style) gtk_widget_add_css_class (label, style);
  return label;
}

static void
toast (NorviWorkflow *self, const char *message, guint seconds)
{
  g_free (self->feedback_text); self->feedback_text = g_strdup (message ? message : "");
  if (message && *message) g_signal_emit (self, signals[TOAST_REQUESTED], 0, message, seconds);
}

/* Problems stay up long enough to read; confirmations disappear quickly. */
static void
notify (NorviWorkflow *self, const char *message)
{
  toast (self, message, 8);
}

static void
notify_saved (NorviWorkflow *self, const char *message)
{
  toast (self, message && *message ? message : _("Changes saved"), 3);
}

static Item *
selected_item (NorviWorkflow *self)
{
  for (guint i = 0; i < self->items->len; i++) {
    Item *item = g_ptr_array_index (self->items, i);
    if (g_strcmp0 (item->id, self->selected) == 0) return item;
  }
  if (self->selected_snapshot && !g_strcmp0 (self->selected_snapshot->id, self->selected)) return self->selected_snapshot;
  return NULL;
}

static Item *
item_copy (const Item *source)
{
  Item *item = g_new0 (Item, 1);
  item->id = g_strdup (source->id); item->name = g_strdup (source->name); item->path = g_strdup (source->path);
  item->kind = g_strdup (source->kind); item->status = g_strdup (source->status);
  item->managed = source->managed; item->visible = source->visible;
  return item;
}

static char *
wallpaper_preview_key (NorviWorkflow *self, Item *item)
{
  if (!item || !self->topology) return NULL;
  g_autoptr(GVariant) value = g_variant_ref_sink (g_variant_new ("(ssss)", item->id, item->draft_uri, item->draft_mode, self->topology));
  return g_variant_print (value, TRUE);
}

static GtkWidget *
action_button (NorviWorkflow *self, const char *label, GCallback callback, gboolean suggested)
{
  GtkWidget *button = gtk_button_new_with_label (label);
  gtk_widget_set_valign (button, GTK_ALIGN_CENTER);
  if (suggested) gtk_widget_add_css_class (button, "suggested-action");
  if (callback) g_signal_connect_object (button, "clicked", callback, self, 0);
  return button;
}

static AdwActionRow *
action_row (AdwPreferencesGroup *group, const char *title, const char *subtitle, GtkWidget *suffix)
{
  AdwActionRow *row = ADW_ACTION_ROW (adw_action_row_new ());
  adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (row), FALSE);
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), title);
  if (subtitle) adw_action_row_set_subtitle (row, subtitle);
  if (suffix) adw_action_row_add_suffix (row, suffix);
  adw_preferences_group_add (group, GTK_WIDGET (row)); return row;
}

static AdwComboRow *
combo_row (NorviWorkflow *self, AdwPreferencesGroup *group, const char *title,
            const char * const *options, GCallback callback)
{
  AdwComboRow *row = ADW_COMBO_ROW (adw_combo_row_new ());
  g_autoptr(GtkStringList) choices = gtk_string_list_new (options);
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), title);
  adw_combo_row_set_model (row, G_LIST_MODEL (choices));
  adw_preferences_group_add (group, GTK_WIDGET (row));
  if (callback) g_signal_connect_object (row, "notify::selected", callback, self, 0);
  return row;
}

static AdwSwitchRow *
switch_row (NorviWorkflow *self, AdwPreferencesGroup *group, const char *title,
             const char *subtitle, GCallback callback)
{
  AdwSwitchRow *row = ADW_SWITCH_ROW (adw_switch_row_new ());
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), title);
  if (subtitle) adw_action_row_set_subtitle (ADW_ACTION_ROW (row), subtitle);
  adw_preferences_group_add (group, GTK_WIDGET (row));
  if (callback) g_signal_connect_object (row, "notify::active", callback, self, 0);
  return row;
}

static void
clear_list (GtkListBox *list)
{
  GtkWidget *child;
  while ((child = gtk_widget_get_first_child (GTK_WIDGET (list)))) gtk_list_box_remove (list, child);
}

static void
reset_prepared (NorviWorkflow *self)
{
  self->prepared_preview_loaded = FALSE; self->prepared_revision = 0;
  if (self->icon_info) norvi_icon_info_clear_prepared (self->icon_info);
  lease_clear (self, "prepared");
  g_clear_pointer (&self->prepared, g_free); g_clear_pointer (&self->prepared_app, g_free);
  g_clear_pointer (&self->preview_frames, g_variant_unref); g_clear_pointer (&self->prepared_canonical, g_free);
}

static void
picture_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data;
  g_autoptr(GError) error = NULL;
  g_autoptr(GdkTexture) texture = norvi_manager_image_load_finish (NORVI_MANAGER_CLIENT (source), result, &error);
  g_autoptr(NorviWorkflow) self = request_get (request);
  if (!self || request->selection != self->selection_serial || request->preview != self->preview_serial) return;
  if (self->wallpaper) self->wallpaper_preview_pending = FALSE;
  if (texture) {
    picture_status_cancel (self);
    gtk_picture_set_paintable (self->picture, GDK_PAINTABLE (texture)); self->image_loaded = TRUE;
    if (request->choice) self->prepared_preview_loaded = TRUE;
    gtk_widget_set_visible (GTK_WIDGET (self->picture_status), FALSE);
    if (self->wallpaper) g_set_object (&self->wallpaper_preview_texture, texture);
  } else if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
    picture_status_cancel (self);
    gtk_label_set_text (self->picture_status, _("Preview unavailable. Choose another image or refresh."));
    gtk_widget_set_visible (GTK_WIDGET (self->picture_status), TRUE); notify (self, error->message);
  }
  update_controls (self);
}

static void
thumbnail_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GdkTexture) texture = norvi_manager_image_load_finish (NORVI_MANAGER_CLIENT (source), result, &error);
  g_autoptr(NorviWorkflow) self = request_get (request);
  g_autoptr(GtkWidget) picture = g_weak_ref_get (&request->widget);
  if (self && picture && texture) gtk_picture_set_paintable (GTK_PICTURE (picture), GDK_PAINTABLE (texture));
}

static void
add_thumbnail (NorviWorkflow *self, AdwActionRow *row, const char *asset)
{
  GtkWidget *previous = g_object_get_data (G_OBJECT (row), "norvi-thumbnail");
  if (previous) { g_object_set_data (G_OBJECT (row), "norvi-thumbnail", NULL); adw_action_row_remove (row, previous); }
  if (!asset || g_str_equal (asset, "/") || !norvi_manager_client_has (self->client, "assets.fd.v1")) return;
  GtkWidget *picture = gtk_picture_new (); gtk_picture_set_can_shrink (GTK_PICTURE (picture), TRUE);
  gtk_widget_set_size_request (picture, 36, 36); gtk_widget_set_valign (picture, GTK_ALIGN_CENTER);
  adw_action_row_add_prefix (row, picture); g_object_set_data (G_OBJECT (row), "norvi-thumbnail", picture);
  Request *request = request_new (self, "thumbnail"); g_weak_ref_set (&request->widget, picture);
  norvi_manager_image_load (self->client, asset, 64, thumbnail_ready, request);
}

static void
show_asset (NorviWorkflow *self, const char *path)
{
  /* An icon already on screen stays until its replacement is decoded (a few
   * milliseconds), so switching frames or refreshing never flashes empty. */
  gboolean keep = !self->wallpaper && path && !g_str_equal (path, "/") && gtk_picture_get_paintable (self->picture);
  if (!keep) gtk_picture_set_paintable (self->picture, NULL);
  self->image_loaded = FALSE; self->prepared_preview_loaded = FALSE; update_controls (self);
  picture_status_cancel (self);
  if (!keep) {
    gtk_widget_set_visible (GTK_WIDGET (self->picture_status), FALSE);
    if (path && !g_str_equal (path, "/"))
      picture_status_show_delayed (self, _("Loading preview…"), 250);
  } else {
    gtk_widget_set_visible (GTK_WIDGET (self->picture_status), FALSE);
  }
  self->preview_serial++;
  if (!path || g_str_equal (path, "/")) {
    picture_status_cancel (self);
    gtk_label_set_text (self->picture_status, self->wallpaper ? _("No wallpaper preview is available.") : _("No current icon preview is available. Choose an image to preview a replacement."));
    gtk_widget_set_visible (GTK_WIDGET (self->picture_status), TRUE);
    return;
  }
  if (!norvi_manager_client_has (self->client, "assets.fd.v1")) {
    picture_status_cancel (self);
    gtk_label_set_text (self->picture_status, _("Image previews are unavailable from this service version."));
    gtk_widget_set_visible (GTK_WIDGET (self->picture_status), TRUE);
    return;
  }
  guint maximum = self->wallpaper ? 1024 : 128;
  if (!self->wallpaper) gtk_widget_set_size_request (GTK_WIDGET (self->picture), maximum, maximum);
  Request *request = request_new (self, "image");
  if (self->prepared_canonical && g_str_equal (path, self->prepared_canonical)) request->choice = TRUE;
  if (self->preview_frames) {
    GVariantIter iter; guint width, height; const char *bg, *asset;
    g_variant_iter_init (&iter, self->preview_frames);
    while (g_variant_iter_next (&iter, "(uu&s&o)", &width, &height, &bg, &asset))
      if (g_str_equal (asset, path)) request->choice = TRUE;
  }
  norvi_manager_image_load (self->client, path, maximum, picture_ready, request);
}

/* The prepared artwork keeps its transparency, so the preview shows the icon
 * on the page itself rather than on a light or dark square. */
static void
show_prepared_frame (NorviWorkflow *self)
{
  if (!self->prepared_canonical) return;
  norvi_icon_info_select_draft (self->icon_info);
  show_asset (self, self->prepared_canonical);
}

static void
draft_preview_clicked (GtkButton *button, NorviWorkflow *self)
{
  (void) button; show_prepared_frame (self);
}

static void
display_mode_changed (AdwComboRow *row, GParamSpec *pspec, NorviWorkflow *self)
{
  (void) pspec;
  static const char * const modes[] = {"zoom","fit","stretch","center","tile"};
  Item *item = selected_item (self); guint index = adw_combo_row_get_selected (row);
  if (self->updating || !item || index >= G_N_ELEMENTS (modes)) return;
  g_free (item->draft_mode); item->draft_mode = g_strdup (modes[index]);
  self->preview_serial++; gtk_picture_set_paintable (self->picture, NULL);
  update_controls (self); prepare_wallpaper_preview (self);
}

static void
pin_changed (AdwSwitchRow *row, GParamSpec *pspec, NorviWorkflow *self)
{
  (void) pspec; Item *item = selected_item (self);
  if (self->updating || !item) return;
  gboolean requested = adw_switch_row_get_active (row);
  self->updating = TRUE; adw_switch_row_set_active (row, item->pinned); self->updating = FALSE;
  start_operation (self, "SetPinned", g_variant_new ("(sbst)", item->id, requested, self->topology,
                  norvi_manager_client_revision (self->client)), NULL, "pin");
}

static void
select_item (NorviWorkflow *self, const char *id)
{
  if (!id || self->updating) return;
  self->preselect_serial++; /* any explicit choice supersedes a deep link */
  if (g_strcmp0 (id, self->selected)) {
    g_cancellable_cancel (self->input_cancellable); g_clear_object (&self->input_cancellable);
    self->input_cancellable = g_cancellable_new (); self->input_pending = FALSE;
    g_free (self->selected); self->selected = g_strdup (id); self->selection_serial++;
    g_clear_pointer (&self->library_current_id, g_free);
    reset_prepared (self); self->preview_serial++;
  }
  load_selected (self);
}

static void update_tiles (NorviWorkflow *self);
static void refresh_tile_previews (NorviWorkflow *self);

/* Holds one child at a fixed width:height ratio and shrinks with the window,
 * so equal-width display tiles keep each monitor's shape at any size. */
#define NORVI_TYPE_RATIO_BIN (norvi_ratio_bin_get_type ())
G_DECLARE_FINAL_TYPE (NorviRatioBin, norvi_ratio_bin, NORVI, RATIO_BIN, GtkWidget)
struct _NorviRatioBin { GtkWidget parent_instance; GtkWidget *child; double ratio; int natural; };
G_DEFINE_FINAL_TYPE (NorviRatioBin, norvi_ratio_bin, GTK_TYPE_WIDGET)

static GtkSizeRequestMode
norvi_ratio_bin_request_mode (GtkWidget *widget)
{
  (void) widget; return GTK_SIZE_REQUEST_HEIGHT_FOR_WIDTH;
}

static void
norvi_ratio_bin_measure (GtkWidget *widget, GtkOrientation orientation, int for_size,
                         int *minimum, int *natural, int *minimum_baseline, int *natural_baseline)
{
  NorviRatioBin *self = NORVI_RATIO_BIN (widget);
  if (orientation == GTK_ORIENTATION_HORIZONTAL) {
    *minimum = 48; *natural = for_size > 0 ? MAX (48, (int) (for_size * self->ratio)) : self->natural;
  } else if (for_size > 0) {
    *minimum = *natural = MAX (1, (int) (for_size / self->ratio + 0.5));
  } else {
    *minimum = MAX (1, (int) (48 / self->ratio)); *natural = MAX (1, (int) (self->natural / self->ratio));
  }
  *minimum_baseline = *natural_baseline = -1;
}

static void
norvi_ratio_bin_size_allocate (GtkWidget *widget, int width, int height, int baseline)
{
  NorviRatioBin *self = NORVI_RATIO_BIN (widget);
  if (self->child) gtk_widget_allocate (self->child, width, height, baseline, NULL);
}

static void
norvi_ratio_bin_dispose (GObject *object)
{
  NorviRatioBin *self = NORVI_RATIO_BIN (object);
  g_clear_pointer (&self->child, gtk_widget_unparent);
  G_OBJECT_CLASS (norvi_ratio_bin_parent_class)->dispose (object);
}

static void
norvi_ratio_bin_class_init (NorviRatioBinClass *klass)
{
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);
  G_OBJECT_CLASS (klass)->dispose = norvi_ratio_bin_dispose;
  widget_class->get_request_mode = norvi_ratio_bin_request_mode;
  widget_class->measure = norvi_ratio_bin_measure;
  widget_class->size_allocate = norvi_ratio_bin_size_allocate;
}

static void
norvi_ratio_bin_init (NorviRatioBin *self)
{
  self->ratio = 16.0 / 9.0; self->natural = 224;
}

static GtkWidget *
norvi_ratio_bin_new (gint width, gint height, GtkWidget *child)
{
  NorviRatioBin *self = g_object_new (NORVI_TYPE_RATIO_BIN, NULL);
  if (width > 0 && height > 0) self->ratio = CLAMP ((double) width / height, 0.1, 10.0);
  self->child = child; gtk_widget_set_parent (child, GTK_WIDGET (self));
  return GTK_WIDGET (self);
}

/* ---- Library photo grid -------------------------------------------------
 * A GtkGridView only creates widgets for photos on screen. Each photo is a
 * small model object; its tile paints the thumbnail itself so a texture
 * arriving repaints one tile instead of relaying out the page. */

typedef enum { PHOTO_IDLE, PHOTO_WANTED, PHOTO_REQUESTED, PHOTO_LOADED, PHOTO_FAILED } PhotoState;

#define NORVI_TYPE_LIBRARY_PHOTO (norvi_library_photo_get_type ())
G_DECLARE_FINAL_TYPE (NorviLibraryPhoto, norvi_library_photo, NORVI, LIBRARY_PHOTO, GObject)
struct _NorviLibraryPhoto {
  GObject parent_instance;
  char *id, *uri, *name, *key;
  GdkTexture *texture;
  PhotoState state;
  gboolean current;
  guint bound;
  gint64 used;
};
G_DEFINE_FINAL_TYPE (NorviLibraryPhoto, norvi_library_photo, G_TYPE_OBJECT)
static guint photo_changed_signal;

static void
norvi_library_photo_finalize (GObject *object)
{
  NorviLibraryPhoto *self = NORVI_LIBRARY_PHOTO (object);
  g_free (self->id); g_free (self->uri); g_free (self->name); g_free (self->key); g_clear_object (&self->texture);
  G_OBJECT_CLASS (norvi_library_photo_parent_class)->finalize (object);
}

static void
norvi_library_photo_class_init (NorviLibraryPhotoClass *klass)
{
  G_OBJECT_CLASS (klass)->finalize = norvi_library_photo_finalize;
  /* (texture_changed) */
  photo_changed_signal = g_signal_new ("changed", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST,
                                       0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_BOOLEAN);
}

static void norvi_library_photo_init (NorviLibraryPhoto *self) { (void) self; }

static NorviLibraryPhoto *
library_photo_new (const char *id, const char *uri, const char *name, const char *key)
{
  NorviLibraryPhoto *photo = g_object_new (NORVI_TYPE_LIBRARY_PHOTO, NULL);
  photo->id = g_strdup (id); photo->uri = g_strdup (uri); photo->name = g_strdup (name); photo->key = g_strdup (key);
  return photo;
}

static void
library_photo_set_texture (NorviLibraryPhoto *photo, GdkTexture *texture)
{
  g_set_object (&photo->texture, texture);
  photo->state = texture ? PHOTO_LOADED : PHOTO_IDLE;
  g_signal_emit (photo, photo_changed_signal, 0, TRUE);
}

static void
library_photo_set_current (NorviLibraryPhoto *photo, gboolean current)
{
  if (photo->current == current) return;
  photo->current = current; g_signal_emit (photo, photo_changed_signal, 0, FALSE);
}

#define NORVI_TYPE_PHOTO_TILE (norvi_photo_tile_get_type ())
G_DECLARE_FINAL_TYPE (NorviPhotoTile, norvi_photo_tile, NORVI, PHOTO_TILE, GtkWidget)
struct _NorviPhotoTile {
  GtkWidget parent_instance;
  NorviLibraryPhoto *photo;
  gulong changed_id;
  double fade;
  AdwAnimation *fade_in;
};
G_DEFINE_FINAL_TYPE (NorviPhotoTile, norvi_photo_tile, GTK_TYPE_WIDGET)

static GtkSizeRequestMode
photo_tile_request_mode (GtkWidget *widget)
{
  (void) widget; return GTK_SIZE_REQUEST_HEIGHT_FOR_WIDTH;
}

/* 16:10, matching the 432x270 thumbnails. GtkGridView derives its column
 * count from the minimum width: three large columns at the Settings clamp,
 * two or one as the window narrows. */
static void
photo_tile_measure (GtkWidget *widget, GtkOrientation orientation, int for_size,
                    int *minimum, int *natural, int *minimum_baseline, int *natural_baseline)
{
  (void) widget;
  if (orientation == GTK_ORIENTATION_HORIZONTAL) { *minimum = 240; *natural = 270; }
  else { int width = for_size > 0 ? for_size : 270; *minimum = *natural = MAX (1, width * 10 / 16); }
  *minimum_baseline = *natural_baseline = -1;
}

static void
photo_tile_snapshot (GtkWidget *widget, GtkSnapshot *snapshot)
{
  NorviPhotoTile *self = NORVI_PHOTO_TILE (widget);
  GdkTexture *texture = self->photo ? self->photo->texture : NULL;
  float width = gtk_widget_get_width (widget), height = gtk_widget_get_height (widget);
  if (!texture || width < 1 || height < 1) return;
  float tw = gdk_texture_get_width (texture), th = gdk_texture_get_height (texture);
  float scale = MAX (width / tw, height / th);
  GskRoundedRect clip;
  gsk_rounded_rect_init_from_rect (&clip, &GRAPHENE_RECT_INIT (0, 0, width, height), 6);
  gtk_snapshot_push_rounded_clip (snapshot, &clip);
  if (self->fade < 1) gtk_snapshot_push_opacity (snapshot, self->fade);
  gtk_snapshot_append_scaled_texture (snapshot, texture, GSK_SCALING_FILTER_LINEAR,
      &GRAPHENE_RECT_INIT ((width - tw * scale) / 2, (height - th * scale) / 2, tw * scale, th * scale));
  if (self->fade < 1) gtk_snapshot_pop (snapshot);
  gtk_snapshot_pop (snapshot);
}

static void
photo_tile_fade_step (double value, gpointer data)
{
  NorviPhotoTile *self = data; self->fade = value; gtk_widget_queue_draw (GTK_WIDGET (self));
}

static void
photo_tile_changed (NorviLibraryPhoto *photo, gboolean texture_changed, NorviPhotoTile *self)
{
  if (photo->current) gtk_widget_add_css_class (GTK_WIDGET (self), "norvi-current");
  else gtk_widget_remove_css_class (GTK_WIDGET (self), "norvi-current");
  if (texture_changed && photo->texture && gtk_widget_get_mapped (GTK_WIDGET (self))) {
    if (!self->fade_in) {
      self->fade_in = adw_timed_animation_new (GTK_WIDGET (self), 0, 1, 160,
                                               adw_callback_animation_target_new (photo_tile_fade_step, self, NULL));
      adw_timed_animation_set_easing (ADW_TIMED_ANIMATION (self->fade_in), ADW_EASE_OUT_QUAD);
    }
    adw_animation_play (self->fade_in);
  }
  gtk_widget_queue_draw (GTK_WIDGET (self));
}

static void
norvi_photo_tile_set_photo (NorviPhotoTile *self, NorviLibraryPhoto *photo)
{
  if (self->photo) { g_clear_signal_handler (&self->changed_id, self->photo); g_clear_object (&self->photo); }
  if (self->fade_in) adw_animation_skip (self->fade_in);
  self->fade = 1;
  if (photo) {
    self->photo = g_object_ref (photo);
    self->changed_id = g_signal_connect (photo, "changed", G_CALLBACK (photo_tile_changed), self);
    photo_tile_changed (photo, FALSE, self);
  } else gtk_widget_remove_css_class (GTK_WIDGET (self), "norvi-current");
  gtk_widget_queue_draw (GTK_WIDGET (self));
}

static void
norvi_photo_tile_dispose (GObject *object)
{
  NorviPhotoTile *self = NORVI_PHOTO_TILE (object);
  norvi_photo_tile_set_photo (self, NULL); g_clear_object (&self->fade_in);
  G_OBJECT_CLASS (norvi_photo_tile_parent_class)->dispose (object);
}

static void
norvi_photo_tile_class_init (NorviPhotoTileClass *klass)
{
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);
  G_OBJECT_CLASS (klass)->dispose = norvi_photo_tile_dispose;
  widget_class->get_request_mode = photo_tile_request_mode;
  widget_class->measure = photo_tile_measure;
  widget_class->snapshot = photo_tile_snapshot;
  gtk_widget_class_set_css_name (widget_class, "photo");
}

static void
norvi_photo_tile_init (NorviPhotoTile *self)
{
  self->fade = 1; gtk_widget_set_overflow (GTK_WIDGET (self), GTK_OVERFLOW_HIDDEN);
}

static void
ensure_overview_style (void)
{
  static gboolean loaded;
  GdkDisplay *display = gdk_display_get_default ();
  if (loaded || !display) return;
  g_autoptr(GtkCssProvider) provider = gtk_css_provider_new ();
  gtk_css_provider_load_from_string (provider,
    "button.norvi-display-tile, button.norvi-display-tile:checked, button.norvi-display-tile:active {"
    " background: none; box-shadow: none; padding: 6px; border-radius: 14px; }\n"
    "button.norvi-display-tile:hover { background-color: alpha(currentColor, 0.05); }\n"
    ".norvi-display-tile-box.selected .norvi-display-name { font-weight: bold; }\n"
    ".norvi-display-rename { min-width: 24px; min-height: 24px; padding: 0; opacity: 0; transition: opacity 150ms ease-out; }\n"
    ".norvi-display-tile-box:hover .norvi-display-rename, .norvi-display-rename:focus-visible { opacity: 0.7; }\n"
    ".norvi-display-rename:hover { opacity: 1; }\n"
    ".norvi-display-screen { border-radius: 8px; }\n"
    ".norvi-display-screen.norvi-display-empty { background-color: alpha(currentColor, 0.08); }\n"
    "button.norvi-display-tile:checked .norvi-display-screen {"
    " outline: 3px solid var(--accent-bg-color); outline-offset: 3px; }\n"
    "gridview.norvi-library-grid { background: none; padding: 0 21px 32px 21px; }\n"
    "gridview.norvi-library-grid > child { padding: 3px; border-radius: 9px; background: none; }\n"
    "gridview.norvi-library-grid > child:hover { background-color: alpha(currentColor, 0.06); }\n"
    "gridview.norvi-library-grid > child:selected { background: none; }\n"
    "photo { border-radius: 6px; background-color: alpha(currentColor, 0.08); }\n"
    "photo.norvi-current { outline: 3px solid var(--accent-bg-color); outline-offset: 0; }\n"
    ".norvi-suggestions { background-color: var(--popover-bg-color); margin-top: 4px; border-radius: 12px; box-shadow: 0 6px 18px alpha(black, 0.18), 0 1px 3px alpha(black, 0.12); }\n"
    "flowbox.norvi-icon-grid > flowboxchild { padding: 12px; border-radius: 12px; }\n"
    "flowbox.norvi-icon-grid > flowboxchild:hover { background-color: alpha(currentColor, 0.07); }\n"
    ".norvi-icon-favorite { min-width: 22px; min-height: 22px; padding: 0; margin: -6px; opacity: 0; transition: opacity 150ms ease-out; }\n"
    "flowbox.norvi-icon-grid > flowboxchild:hover .norvi-icon-favorite, .norvi-icon-favorite.starred, .norvi-icon-favorite:focus-visible { opacity: 1; }\n");
  gtk_style_context_add_provider_for_display (display, GTK_STYLE_PROVIDER (provider), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
  loaded = TRUE;
}

static void
monitor_selected (GtkToggleButton *button, NorviWorkflow *self)
{
  if (gtk_toggle_button_get_active (button)) {
    select_item (self, g_object_get_data (G_OBJECT (button), "item-id"));
    update_tiles (self);
  }
}

static void
clear_monitors (NorviWorkflow *self)
{
  if (!self->monitors) return;
  for (guint i = 0; i < self->items->len; i++) item_set_tile (g_ptr_array_index (self->items, i), NULL);
  gboolean updating = self->updating; self->updating = TRUE;
  GtkWidget *child;
  while ((child = gtk_widget_get_first_child (GTK_WIDGET (self->monitors))))
    adw_wrap_box_remove (self->monitors, child);
  self->updating = updating;
}

static gint
compare_geometry (gconstpointer a, gconstpointer b)
{
  const Item *left = *(Item * const *) a, *right = *(Item * const *) b;
  if (left->x != right->x) return left->x < right->x ? -1 : 1;
  return left->y < right->y ? -1 : left->y > right->y;
}

static GtkWidget *
tile_child (GtkWidget *tile, const char *name)
{
  return tile ? g_object_get_data (G_OBJECT (tile), name) : NULL;
}

/* Rename in place: the name swaps for an entry; Enter or leaving saves,
 * Escape cancels. */
static void
tile_start_rename (GtkWidget *tile, NorviWorkflow *self)
{
  (void) self;
  GtkStack *stack = GTK_STACK (tile_child (tile, "name-stack"));
  GtkLabel *label = GTK_LABEL (tile_child (tile, "name-label"));
  GtkEditable *entry = GTK_EDITABLE (tile_child (tile, "name-entry"));
  if (!stack || !g_object_get_data (G_OBJECT (tile), "can-name") || !g_strcmp0 (gtk_stack_get_visible_child_name (stack), "edit")) return;
  gtk_editable_set_text (entry, gtk_label_get_text (label));
  gtk_stack_set_visible_child_name (stack, "edit");
  gtk_widget_grab_focus (GTK_WIDGET (entry));
  gtk_editable_select_region (entry, 0, -1);
}

static void
tile_finish_rename (GtkWidget *tile, NorviWorkflow *self, gboolean commit)
{
  GtkStack *stack = GTK_STACK (tile_child (tile, "name-stack"));
  if (!stack || g_strcmp0 (gtk_stack_get_visible_child_name (stack), "edit")) return;
  GtkLabel *label = GTK_LABEL (tile_child (tile, "name-label"));
  g_autofree char *name = g_strstrip (g_strdup (gtk_editable_get_text (GTK_EDITABLE (tile_child (tile, "name-entry")))));
  gtk_stack_set_visible_child_name (stack, "view");
  const char *id = g_object_get_data (G_OBJECT (tile), "item-id");
  if (!commit || !*name || !g_strcmp0 (name, gtk_label_get_text (label)) || !id || !self->topology) return;
  if (g_utf8_strlen (name, -1) > 80) { notify (self, _("Display names can be up to 80 characters.")); return; }
  if (norvi_manager_client_busy (self->client)) { notify (self, _("Try renaming again in a moment.")); return; }
  gtk_label_set_text (label, name);
  start_operation (self, "NameDisplay", g_variant_new ("(ssst)", id, name, self->topology,
                   norvi_manager_client_revision (self->client)), NULL, "display-name");
}

static void
tile_entry_activated (GtkEntry *entry, NorviWorkflow *self)
{
  tile_finish_rename (g_object_get_data (G_OBJECT (entry), "tile"), self, TRUE);
}

static gboolean
tile_entry_key (GtkEventControllerKey *keys, guint keyval, guint keycode, GdkModifierType state, NorviWorkflow *self)
{
  (void) keycode; (void) state;
  if (keyval != GDK_KEY_Escape) return FALSE;
  tile_finish_rename (g_object_get_data (G_OBJECT (gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (keys))), "tile"), self, FALSE);
  return TRUE;
}

static void
tile_entry_left (GtkEventControllerFocus *focus, NorviWorkflow *self)
{
  tile_finish_rename (g_object_get_data (G_OBJECT (gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (focus))), "tile"), self, TRUE);
}

static void
tile_rename_clicked (GtkButton *button, NorviWorkflow *self)
{
  tile_start_rename (g_object_get_data (G_OBJECT (button), "tile"), self);
}

static void
tile_name_pressed (GtkGestureClick *gesture, int presses, double x, double y, NorviWorkflow *self)
{
  (void) x; (void) y;
  GtkWidget *tile = g_object_get_data (G_OBJECT (gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (gesture))), "tile");
  guint button = gtk_gesture_single_get_current_button (GTK_GESTURE_SINGLE (gesture));
  GtkToggleButton *toggle = GTK_TOGGLE_BUTTON (tile_child (tile, "toggle"));
  if (toggle && button == GDK_BUTTON_PRIMARY && presses == 1) gtk_toggle_button_set_active (toggle, TRUE);
  if (button == GDK_BUTTON_SECONDARY || (button == GDK_BUTTON_PRIMARY && presses == 2)) {
    if (toggle) gtk_toggle_button_set_active (toggle, TRUE);
    tile_start_rename (tile, self);
  }
}

static gboolean
tile_key (GtkEventControllerKey *keys, guint keyval, guint keycode, GdkModifierType state, NorviWorkflow *self)
{
  (void) keycode; (void) state;
  if (keyval != GDK_KEY_F2) return FALSE;
  tile_start_rename (g_object_get_data (G_OBJECT (gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (keys))), "tile"), self);
  return TRUE;
}

/* Every display shows its own wallpaper, arranged left to right. The radio
 * group keeps keyboard and accessible selection; styling removes the button
 * chrome. The selected display, which the controls below act on, carries the
 * accent outline and shows a pending choice in place once it is ready. Names
 * sit below the screens and can be renamed in place. */
static gboolean
monitors_match_in_place (NorviWorkflow *self, GPtrArray *order)
{
  guint count = 0;
  for (GtkWidget *tile = gtk_widget_get_first_child (GTK_WIDGET (self->monitors));
       tile; tile = gtk_widget_get_next_sibling (tile), count++) {
    if (count >= order->len || g_object_get_data (G_OBJECT (tile), "seed-placeholder"))
      return FALSE;
    Item *item = g_ptr_array_index (order, count);
    if (g_strcmp0 (g_object_get_data (G_OBJECT (tile), "item-id"), item->id) != 0)
      return FALSE;
    int tw = GPOINTER_TO_INT (g_object_get_data (G_OBJECT (tile), "item-width"));
    int th = GPOINTER_TO_INT (g_object_get_data (G_OBJECT (tile), "item-height"));
    if (tw != item->width || th != item->height)
      return FALSE;
  }
  return count == order->len && count > 0;
}

static void
render_monitors (NorviWorkflow *self)
{
  g_autoptr(GPtrArray) order = g_ptr_array_new ();
  for (guint i = 0; i < self->items->len; i++) g_ptr_array_add (order, g_ptr_array_index (self->items, i));
  g_ptr_array_sort (order, compare_geometry);
  GtkToggleButton *first = NULL, *selected = NULL;
  gboolean naming = norvi_manager_client_has (self->client, "wallpaper.identity.v1") && norvi_manager_client_has (self->client, "operations.v1");
  if (monitors_match_in_place (self, order)) {
    guint idx = 0;
    for (GtkWidget *tile = gtk_widget_get_first_child (GTK_WIDGET (self->monitors));
         tile && idx < order->len; tile = gtk_widget_get_next_sibling (tile), idx++) {
      Item *item = g_ptr_array_index (order, idx);
      g_object_set_data (G_OBJECT (tile), "can-name", GINT_TO_POINTER (naming && item->can_name));
      GtkToggleButton *button = GTK_TOGGLE_BUTTON (tile_child (tile, "toggle"));
      GtkWidget *picture = tile_child (tile, "picture");
      GtkWidget *name = tile_child (tile, "name-label");
      GtkWidget *rename = tile_child (tile, "rename-button");
      GtkWidget *spacer = tile_child (tile, "rename-spacer");
      g_autofree char *description = g_strdup_printf ("%s · %s · %d × %d", item->name, item->connector, item->width, item->height);
      if (button) {
        gtk_widget_set_tooltip_text (GTK_WIDGET (button), description);
        gtk_accessible_update_property (GTK_ACCESSIBLE (button), GTK_ACCESSIBLE_PROPERTY_LABEL, description, -1);
      }
      if (name) gtk_label_set_text (GTK_LABEL (name), item->name);
      if (rename) gtk_widget_set_visible (rename, naming && item->can_name);
      if (spacer) gtk_widget_set_visible (spacer, naming && item->can_name);
      if (picture) item_set_tile (item, GTK_PICTURE (picture));
      if (!first) first = button;
      if (!g_strcmp0 (item->id, self->selected)) selected = button;
    }
  } else {
    clear_monitors (self);
    for (guint i = 0; i < order->len; i++) {
      Item *item = g_ptr_array_index (order, i);
      GtkWidget *tile = gtk_box_new (GTK_ORIENTATION_VERTICAL, 4);
      gtk_widget_add_css_class (tile, "norvi-display-tile-box");
      gtk_widget_set_hexpand (tile, FALSE);
      g_object_set_data_full (G_OBJECT (tile), "item-id", g_strdup (item->id), g_free);
      g_object_set_data (G_OBJECT (tile), "item-width", GINT_TO_POINTER (item->width));
      g_object_set_data (G_OBJECT (tile), "item-height", GINT_TO_POINTER (item->height));
      g_object_set_data (G_OBJECT (tile), "can-name", GINT_TO_POINTER (naming && item->can_name));
      GtkToggleButton *button = GTK_TOGGLE_BUTTON (gtk_toggle_button_new ());
      gtk_widget_add_css_class (GTK_WIDGET (button), "norvi-display-tile");
      GtkWidget *picture = gtk_picture_new ();
      gtk_picture_set_can_shrink (GTK_PICTURE (picture), TRUE);
      gtk_picture_set_content_fit (GTK_PICTURE (picture), GTK_CONTENT_FIT_COVER);
      gtk_widget_set_overflow (picture, GTK_OVERFLOW_HIDDEN);
      gtk_widget_add_css_class (picture, "norvi-display-screen");
      gtk_button_set_child (GTK_BUTTON (button), norvi_ratio_bin_new (item->width, item->height, picture));
      g_autofree char *description = g_strdup_printf ("%s · %s · %d × %d", item->name, item->connector, item->width, item->height);
      gtk_widget_set_tooltip_text (GTK_WIDGET (button), description);
      gtk_accessible_update_property (GTK_ACCESSIBLE (button), GTK_ACCESSIBLE_PROPERTY_LABEL, description, -1);
      g_object_set_data_full (G_OBJECT (button), "item-id", g_strdup (item->id), g_free);
      g_object_set_data (G_OBJECT (button), "tile", tile);
      if (first) gtk_toggle_button_set_group (button, first); else first = button;
      g_signal_connect_object (button, "toggled", G_CALLBACK (monitor_selected), self, 0);
      GtkEventController *keys = gtk_event_controller_key_new ();
      g_signal_connect_object (keys, "key-pressed", G_CALLBACK (tile_key), self, 0);
      gtk_widget_add_controller (GTK_WIDGET (button), keys);
      gtk_box_append (GTK_BOX (tile), GTK_WIDGET (button));
      g_object_set_data (G_OBJECT (tile), "toggle", button);
      g_object_set_data (G_OBJECT (tile), "picture", picture);

      GtkWidget *stack = gtk_stack_new ();
      gtk_stack_set_hhomogeneous (GTK_STACK (stack), FALSE); gtk_stack_set_vhomogeneous (GTK_STACK (stack), TRUE);
      GtkWidget *view = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 2);
      gtk_widget_set_halign (view, GTK_ALIGN_CENTER);
      g_object_set_data (G_OBJECT (view), "tile", tile);
      GtkWidget *spacer = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
      gtk_widget_set_size_request (spacer, 24, -1);
      GtkWidget *name = gtk_label_new (item->name);
      gtk_label_set_ellipsize (GTK_LABEL (name), PANGO_ELLIPSIZE_END);
      gtk_label_set_max_width_chars (GTK_LABEL (name), 20);
      gtk_widget_add_css_class (name, "norvi-display-name");
      GtkWidget *rename = gtk_button_new_from_icon_name ("document-edit-symbolic");
      gtk_widget_add_css_class (rename, "flat"); gtk_widget_add_css_class (rename, "circular");
      gtk_widget_add_css_class (rename, "norvi-display-rename");
      gtk_widget_set_valign (rename, GTK_ALIGN_CENTER);
      g_autofree char *rename_label = g_strdup_printf (_("Rename %s"), item->name);
      gtk_widget_set_tooltip_text (rename, _("Rename"));
      gtk_accessible_update_property (GTK_ACCESSIBLE (rename), GTK_ACCESSIBLE_PROPERTY_LABEL, rename_label, -1);
      g_object_set_data (G_OBJECT (rename), "tile", tile);
      g_signal_connect_object (rename, "clicked", G_CALLBACK (tile_rename_clicked), self, 0);
      gtk_widget_set_visible (rename, naming && item->can_name); gtk_widget_set_visible (spacer, naming && item->can_name);
      gtk_box_append (GTK_BOX (view), spacer); gtk_box_append (GTK_BOX (view), name); gtk_box_append (GTK_BOX (view), rename);
      GtkGesture *click = gtk_gesture_click_new ();
      gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (click), 0);
      g_signal_connect_object (click, "pressed", G_CALLBACK (tile_name_pressed), self, 0);
      gtk_widget_add_controller (view, GTK_EVENT_CONTROLLER (click));
      GtkWidget *entry = gtk_entry_new ();
      gtk_entry_set_max_length (GTK_ENTRY (entry), 80);
      gtk_editable_set_width_chars (GTK_EDITABLE (entry), 14);
      gtk_widget_set_halign (entry, GTK_ALIGN_CENTER);
      gtk_accessible_update_property (GTK_ACCESSIBLE (entry), GTK_ACCESSIBLE_PROPERTY_LABEL, _("Display name"), -1);
      g_object_set_data (G_OBJECT (entry), "tile", tile);
      g_signal_connect_object (entry, "activate", G_CALLBACK (tile_entry_activated), self, 0);
      GtkEventController *entry_keys = gtk_event_controller_key_new ();
      g_signal_connect_object (entry_keys, "key-pressed", G_CALLBACK (tile_entry_key), self, 0);
      gtk_widget_add_controller (entry, entry_keys);
      GtkEventController *focus = gtk_event_controller_focus_new ();
      g_signal_connect_object (focus, "leave", G_CALLBACK (tile_entry_left), self, 0);
      gtk_widget_add_controller (entry, focus);
      gtk_stack_add_named (GTK_STACK (stack), view, "view");
      gtk_stack_add_named (GTK_STACK (stack), entry, "edit");
      gtk_stack_set_visible_child_name (GTK_STACK (stack), "view");
      gtk_box_append (GTK_BOX (tile), stack);
      g_object_set_data (G_OBJECT (tile), "name-stack", stack);
      g_object_set_data (G_OBJECT (tile), "name-label", name);
      g_object_set_data (G_OBJECT (tile), "name-entry", entry);
      g_object_set_data (G_OBJECT (tile), "rename-button", rename);
      g_object_set_data (G_OBJECT (tile), "rename-spacer", spacer);
      adw_wrap_box_append (self->monitors, tile);
      item_set_tile (item, GTK_PICTURE (picture));
      if (!g_strcmp0 (item->id, self->selected)) selected = button;
    }
  }
  gtk_widget_set_visible (self->empty, self->items->len == 0 && self->model_ready);
  if (!selected) selected = first;
  if (selected) {
    if (gtk_toggle_button_get_active (selected)) select_item (self, g_object_get_data (G_OBJECT (selected), "item-id"));
    else gtk_toggle_button_set_active (selected, TRUE);
  } else {
    g_clear_pointer (&self->selected, g_free); self->selection_serial++; reset_prepared (self);
    gtk_label_set_text (self->selected_title, _("No display selected"));
    gtk_label_set_text (self->details, ""); gtk_picture_set_paintable (self->picture, NULL);
  }
  update_tiles (self);
  refresh_tile_previews (self);
  update_controls (self);
}

static gboolean
tile_current (TilePreview *preview, Item *item)
{
  return preview && !g_strcmp0 (preview->uri, item->uri) && !g_strcmp0 (preview->mode, item->mode);
}

static void
update_tiles (NorviWorkflow *self)
{
  if (!self->wallpaper || !self->monitors || !self->tile_previews) return;
  Item *selected = selected_item (self);
  for (GtkWidget *tile = gtk_widget_get_first_child (GTK_WIDGET (self->monitors)); tile; tile = gtk_widget_get_next_sibling (tile)) {
    if (selected && !g_strcmp0 (g_object_get_data (G_OBJECT (tile), "item-id"), selected->id)) gtk_widget_add_css_class (tile, "selected");
    else gtk_widget_remove_css_class (tile, "selected");
  }
  for (guint i = 0; i < self->items->len; i++) {
    Item *item = g_ptr_array_index (self->items, i);
    if (!item->tile_picture) continue;
    GdkPaintable *paintable = NULL;
    if (item == selected && self->image_loaded && self->picture) paintable = gtk_picture_get_paintable (self->picture);
    if (!paintable) {
      TilePreview *preview = g_hash_table_lookup (self->tile_previews, item->id);
      if (preview) paintable = GDK_PAINTABLE (preview->texture);
    }
    if (gtk_picture_get_paintable (item->tile_picture) != paintable) gtk_picture_set_paintable (item->tile_picture, paintable);
    if (paintable) gtk_widget_remove_css_class (GTK_WIDGET (item->tile_picture), "norvi-display-empty");
    else gtk_widget_add_css_class (GTK_WIDGET (item->tile_picture), "norvi-display-empty");
  }
  /* The overview already shows the current wallpaper; status text is only
   * needed for a pending choice or a missing preview. */
  if (selected && self->picture_status && !g_strcmp0 (selected->draft_uri, selected->uri) &&
      !g_strcmp0 (selected->draft_mode, selected->mode) &&
      (self->image_loaded || tile_current (g_hash_table_lookup (self->tile_previews, selected->id), selected)))
    gtk_widget_set_visible (GTK_WIDGET (self->picture_status), FALSE);
}

static void
picture_paintable_changed (GtkPicture *picture, GParamSpec *pspec, NorviWorkflow *self)
{
  (void) picture; (void) pspec; update_tiles (self);
}

static void
tile_image_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GdkTexture) texture = norvi_manager_image_load_finish (NORVI_MANAGER_CLIENT (source), result, &error);
  g_autoptr(NorviWorkflow) self = request_get (request);
  if (!self || !self->tile_previews || !texture || !request->target || !request->path) return;
  g_auto(GStrv) parts = g_strsplit (request->path, "\x1f", 2);
  if (!parts[0] || !parts[1]) return;
  Item *item = NULL;
  for (guint i = 0; i < self->items->len && !item; i++)
    if (!g_strcmp0 (((Item *) g_ptr_array_index (self->items, i))->id, request->target)) item = g_ptr_array_index (self->items, i);
  TilePreview *existing = g_hash_table_lookup (self->tile_previews, request->target);
  /* A late result for an older wallpaper must not replace a newer preview. */
  if (!item || (existing && tile_current (existing, item) &&
                (g_strcmp0 (parts[0], item->uri) || g_strcmp0 (parts[1], item->mode)))) return;
  TilePreview *preview = g_new0 (TilePreview, 1);
  preview->uri = g_strdup (parts[0]); preview->mode = g_strdup (parts[1]); preview->texture = g_steal_pointer (&texture);
  wallpaper_cache_save_texture (request->target, preview->uri, preview->mode, preview->texture);
  g_hash_table_replace (self->tile_previews, g_strdup (request->target), preview);
  Item *selected = selected_item (self);
  if (selected == item && !g_strcmp0 (item->draft_uri, preview->uri) && !g_strcmp0 (item->draft_mode, preview->mode)) {
    picture_status_cancel (self);
    gtk_picture_set_paintable (self->picture, GDK_PAINTABLE (preview->texture));
    self->image_loaded = TRUE;
    g_free (self->wallpaper_preview_key);
    self->wallpaper_preview_key = wallpaper_preview_key (self, item);
    g_set_object (&self->wallpaper_preview_texture, preview->texture);
    if (self->picture_status) gtk_widget_set_visible (GTK_WIDGET (self->picture_status), FALSE);
    update_controls (self);
  }
  update_tiles (self);
}

static void
display_previews_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = norvi_manager_client_call_finish (NORVI_MANAGER_CLIENT (source), result, NULL, &error);
  g_autoptr(NorviWorkflow) self = request_get (request);
  if (!self || request->index != self->tiles_serial) return;
  self->tiles_inflight = FALSE;
  if (reply) {
    g_autoptr(GVariant) items = g_variant_get_child_value (reply, 0);
    GVariantIter iter; const char *id, *uri, *mode, *asset, *code;
    g_variant_iter_init (&iter, items);
    for (guint count = 0; g_variant_iter_next (&iter, "(&s&s&s&o&s)", &id, &uri, &mode, &asset, &code) && count < 64; count++) {
      if (g_str_equal (asset, "/") || strlen (id) > 512 || strlen (uri) > 8192 || strlen (mode) > 32) continue;
      Request *image = request_new (self, "tile-image");
      g_free (image->target); image->target = g_strdup (id);
      image->path = g_strconcat (uri, "\x1f", mode, NULL);
      request_hold (image, self, asset);
      norvi_manager_image_load (self->client, asset, 1024, tile_image_ready, image);
    }
  }
  if (self->tiles_again) { self->tiles_again = FALSE; refresh_tile_previews (self); }
}

static void
refresh_tile_previews (NorviWorkflow *self)
{
  if (!self->wallpaper || !self->monitors || !self->topology || !self->items->len ||
      !norvi_manager_client_has (self->client, "wallpaper.display-previews.v1") ||
      !norvi_manager_client_has (self->client, "assets.fd.v1")) return;
  gboolean missing = FALSE;
  for (guint i = 0; i < self->items->len && !missing; i++) {
    Item *item = g_ptr_array_index (self->items, i);
    missing = *item->uri && !tile_current (g_hash_table_lookup (self->tile_previews, item->id), item);
  }
  if (!missing) return;
  if (self->tiles_inflight) { self->tiles_again = TRUE; return; }
  self->tiles_inflight = TRUE;
  Request *request = request_new (self, "display-previews"); request->index = ++self->tiles_serial;
  norvi_manager_client_call (self->client, norvi_manager_client_root (self->client), norvi_manager_client_interface (self->client),
                             "GetDisplayPreviews", g_variant_new ("(su)", self->topology, DISPLAY_PREVIEW_EDGE),
                             G_VARIANT_TYPE ("(a(sssos))"), NULL, display_previews_ready, request);
}

/* ---- Icons: search with suggestions ------------------------------------
 * The app list is a dropdown card under the search field: it opens as you
 * type, shows the best eight matches with their icons, and closes once an app
 * is chosen. The chosen app stays selected across later searches. */

static void
suggestions_hide (NorviWorkflow *self)
{
  if (self->suggestions) gtk_widget_set_visible (self->suggestions, FALSE);
}

static gboolean
search_has_focus (NorviWorkflow *self)
{
  GtkRoot *root = self->search ? gtk_widget_get_root (GTK_WIDGET (self->search)) : NULL;
  GtkWidget *focus = root ? gtk_root_get_focus (root) : NULL;
  if (!focus) return FALSE;
  return focus == GTK_WIDGET (self->search) || gtk_widget_is_ancestor (focus, GTK_WIDGET (self->search)) ||
         (self->suggestions && gtk_widget_is_ancestor (focus, self->suggestions));
}

static GtkWidget *
app_icon_for (const char *id)
{
  g_autofree char *desktop = g_str_has_suffix (id, ".desktop") ? g_strdup (id) : g_strconcat (id, ".desktop", NULL);
  g_autoptr(GDesktopAppInfo) info = g_desktop_app_info_new (desktop);
  GIcon *icon = info ? g_app_info_get_icon (G_APP_INFO (info)) : NULL;
  GtkWidget *image = icon ? gtk_image_new_from_gicon (icon) : gtk_image_new_from_icon_name ("application-x-executable");
  gtk_image_set_pixel_size (GTK_IMAGE (image), 32);
  return image;
}

static void
choose_application (NorviWorkflow *self, const char *id)
{
  Item *found = NULL;
  for (guint i = 0; i < self->items->len && !found; i++)
    if (!g_strcmp0 (((Item *) g_ptr_array_index (self->items, i))->id, id)) found = g_ptr_array_index (self->items, i);
  if (!found) return;
  g_autofree char *chosen = g_strdup (id);
  Item *snapshot = item_copy (found);
  g_clear_pointer (&self->selected_snapshot, item_free); self->selected_snapshot = snapshot;
  suggestions_hide (self);
  select_item (self, chosen);
  if (self->search && *gtk_editable_get_text (GTK_EDITABLE (self->search))) gtk_editable_set_text (GTK_EDITABLE (self->search), "");
  update_controls (self);
}

static void
render_suggestions (NorviWorkflow *self)
{
  clear_list (self->list);
  const char *query = self->search ? gtk_editable_get_text (GTK_EDITABLE (self->search)) : "";
  if (!*query) { suggestions_hide (self); update_controls (self); return; }
  guint shown = 0;
  for (; shown < self->items->len && shown < 8; shown++) {
    Item *item = g_ptr_array_index (self->items, shown);
    AdwActionRow *row = ADW_ACTION_ROW (adw_action_row_new ());
    adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (row), FALSE);
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), item->name);
    if (item->managed) adw_action_row_set_subtitle (row, _("Custom icon"));
    adw_action_row_add_prefix (row, app_icon_for (item->id));
    gtk_list_box_row_set_activatable (GTK_LIST_BOX_ROW (row), TRUE);
    g_object_set_data_full (G_OBJECT (row), "item-id", g_strdup (item->id), g_free);
    gtk_list_box_append (self->list, GTK_WIDGET (row));
  }
  if (!shown) {
    AdwActionRow *row = ADW_ACTION_ROW (adw_action_row_new ());
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), _("No apps match"));
    gtk_list_box_row_set_activatable (GTK_LIST_BOX_ROW (row), FALSE);
    gtk_widget_add_css_class (GTK_WIDGET (row), "dim-label");
    gtk_list_box_append (self->list, GTK_WIDGET (row));
  }
  gtk_widget_set_visible (self->suggestions, search_has_focus (self));
  update_controls (self);
}

static void
suggestion_activated (GtkListBox *list, GtkListBoxRow *row, NorviWorkflow *self)
{
  (void) list;
  const char *id = g_object_get_data (G_OBJECT (row), "item-id");
  if (id) choose_application (self, id);
}

static void
search_activated (GtkSearchEntry *entry, NorviWorkflow *self)
{
  (void) entry;
  GtkListBoxRow *row = self->list ? gtk_list_box_get_row_at_index (self->list, 0) : NULL;
  const char *id = row ? g_object_get_data (G_OBJECT (row), "item-id") : NULL;
  if (id) choose_application (self, id);
}

static void
search_stopped (GtkSearchEntry *entry, NorviWorkflow *self)
{
  (void) entry; suggestions_hide (self);
}

static gboolean
search_key_pressed (GtkEventControllerKey *keys, guint keyval, guint keycode, GdkModifierType state, NorviWorkflow *self)
{
  (void) keys; (void) keycode; (void) state;
  if ((keyval != GDK_KEY_Down && keyval != GDK_KEY_KP_Down) || !self->suggestions || !gtk_widget_get_visible (self->suggestions)) return FALSE;
  GtkListBoxRow *row = gtk_list_box_get_row_at_index (self->list, 0);
  if (row) gtk_widget_grab_focus (GTK_WIDGET (row));
  return row != NULL;
}

static gboolean
suggestions_key_pressed (GtkEventControllerKey *keys, guint keyval, guint keycode, GdkModifierType state, NorviWorkflow *self)
{
  (void) keys; (void) keycode; (void) state;
  GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (self->list));
  GtkWidget *focus = root ? gtk_root_get_focus (root) : NULL;
  GtkListBoxRow *first = gtk_list_box_get_row_at_index (self->list, 0);
  if (keyval == GDK_KEY_Escape || ((keyval == GDK_KEY_Up || keyval == GDK_KEY_KP_Up) && first && focus == GTK_WIDGET (first))) {
    if (keyval == GDK_KEY_Escape) suggestions_hide (self);
    gtk_widget_grab_focus (GTK_WIDGET (self->search)); return TRUE;
  }
  return FALSE;
}

static gboolean
focus_check (gpointer data)
{
  NorviWorkflow *self = data; self->focus_check_source = 0;
  if (!search_has_focus (self)) suggestions_hide (self);
  return G_SOURCE_REMOVE;
}

static void
search_focus_left (GtkEventControllerFocus *focus, NorviWorkflow *self)
{
  (void) focus;
  if (!self->focus_check_source) self->focus_check_source = g_idle_add_full (G_PRIORITY_DEFAULT, focus_check, g_object_ref (self), g_object_unref);
}

static void
search_focus_entered (GtkEventControllerFocus *focus, NorviWorkflow *self)
{
  (void) focus;
  if (self->suggestions && self->list && *gtk_editable_get_text (GTK_EDITABLE (self->search)) && gtk_list_box_get_row_at_index (self->list, 0))
    gtk_widget_set_visible (self->suggestions, TRUE);
}

static void
render_items (NorviWorkflow *self)
{
  self->catalog_failed = FALSE;
  if (self->wallpaper) { render_monitors (self); return; }
  if (self->suggestions) {
    /* Keep the chosen app current; a refresh after an action (not a search
     * keystroke) reloads its detail, as selecting it again used to. */
    for (guint i = 0; i < self->items->len; i++) {
      Item *item = g_ptr_array_index (self->items, i);
      if (self->selected_snapshot && !g_strcmp0 (item->id, self->selected_snapshot->id)) {
        g_clear_pointer (&self->selected_snapshot, item_free); self->selected_snapshot = item_copy (item); break;
      }
    }
    /* A search reply also re-reads a stale detail: a keystroke during a
     * rebind must not strand the chosen application with actions held. */
    gboolean reload = (!self->catalog_from_search || self->detail_stale) && self->selected;
    self->catalog_from_search = FALSE;
    render_suggestions (self);
    if (reload) load_selected (self);
    return;
  }
  clear_list (self->list);
  GtkListBoxRow *selected_row = NULL;
  for (guint i = 0; i < self->items->len; i++) {
    Item *item = g_ptr_array_index (self->items, i);
    AdwActionRow *row = ADW_ACTION_ROW (adw_action_row_new ());
    adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (row), FALSE);
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), item->name);
    g_autofree char *subtitle = self->wallpaper ? g_strdup_printf ("%s · %d × %d", item->connector, item->width, item->height)
                                               : g_strdup_printf ("%s · %s", item->kind, item->status);
    adw_action_row_set_subtitle (row, subtitle);
    gtk_list_box_row_set_selectable (GTK_LIST_BOX_ROW (row), TRUE);
    g_object_set_data_full (G_OBJECT (row), "item-id", g_strdup (item->id), g_free);
    gtk_list_box_append (self->list, GTK_WIDGET (row));
    if (!g_strcmp0 (item->id, self->selected)) selected_row = GTK_LIST_BOX_ROW (row);
  }
  gtk_widget_set_visible (self->empty, self->items->len == 0);
  if (!selected_row && self->items->len) selected_row = gtk_list_box_get_row_at_index (self->list, 0);
  if (selected_row) gtk_list_box_select_row (self->list, selected_row);
  else {
    g_clear_pointer (&self->selected, g_free); self->selection_serial++; reset_prepared (self);
    gtk_label_set_text (self->selected_title, self->wallpaper ? _("No display selected") : _("No application selected"));
    gtk_label_set_text (self->details, ""); gtk_picture_set_paintable (self->picture, NULL);
  }
  update_controls (self);
}

static void
application_detail_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = norvi_manager_client_call_finish (NORVI_MANAGER_CLIENT (source), result, NULL, &error);
  g_autoptr(NorviWorkflow) self = request_get (request);
  if (!self || request->index != self->detail_serial || request->selection != self->selection_serial) return;
  if (!reply) { notify (self, error->message); return; }
  g_autoptr(GVariant) props = g_variant_get_child_value (reply, 0);
  const char *id, *name, *status, *kind, *current, *policy_id; gboolean policy, enabled;
  guint64 revision;
  g_autoptr(GVariant) actions = g_variant_lookup_value (props, "Actions", G_VARIANT_TYPE_STRING_ARRAY);
  if (g_variant_n_children (props) > 32 || !get_string (props, "DesktopId", &id, 512) || g_strcmp0 (id, self->selected) ||
      !get_string (props, "Name", &name, 512) || !get_string (props, "Status", &status, 64) ||
      !get_string (props, "Kind", &kind, 64) || !g_variant_lookup (props, "Revision", "t", &revision) ||
      revision < norvi_manager_client_revision (self->client) || !actions || g_variant_n_children (actions) > 16 ||
      !g_variant_lookup (props, "CurrentIcon", "&o", &current) || strlen (current) > 512 ||
      !g_variant_lookup (props, "PolicyOffered", "b", &policy) || !get_string (props, "PolicyId", &policy_id, 128) ||
      (policy && g_strcmp0 (policy_id, "telegram-desktop-integration-v1")) || !g_variant_lookup (props, "PolicyEnabled", "b", &enabled)) {
    notify (self, _("The service returned an invalid application detail.")); return;
  }
  gsize action_count; g_auto(GStrv) offered = g_variant_dup_strv (actions, &action_count);
  static const char * const valid_actions[] = {"apply","repair","adopt","restore","forget","policy","history",NULL};
  for (gsize i = 0; i < action_count; i++) if (!known_value (offered[i], valid_actions)) {
    notify (self, _("The service returned an unsupported application action.")); return;
  }
  self->updating = TRUE;
  gboolean information_valid = norvi_icon_info_set_application (self->icon_info, props); self->updating = FALSE;
  if (!information_valid) { notify (self, _("The application identity or ownership information is invalid. Refresh before making changes.")); return; }
  lease_add (self, "detail-next", request->lease); lease_add (self, "detail-next", current);
  const char *other_asset;
  if (g_variant_lookup (props, "OriginalIcon", "&o", &other_asset)) lease_add (self, "detail-next", other_asset);
  if (g_variant_lookup (props, "ManagedIcon", "&o", &other_asset)) lease_add (self, "detail-next", other_asset);
  lease_replace (self, "detail", "detail-next");
  if (self->prepared && revision != self->prepared_revision) {
    reset_prepared (self); notify (self, _("Application settings changed while an icon choice was pending. Choose the artwork again after reviewing the current application."));
  }
  self->detail_ready = TRUE; self->detail_revision = revision; self->policy_offered = policy; self->policy_enabled = enabled;
  g_free (self->detail_shown); self->detail_shown = g_strdup (id); self->detail_stale = FALSE;
  g_free (self->policy_id); self->policy_id = g_strdup (policy_id);
  g_strfreev (self->application_actions); self->application_actions = g_steal_pointer (&offered);
  gtk_label_set_text (self->selected_title, name);
  g_autofree char *description = g_strdup_printf ("%s\n%s · %s", id, kind, status);
  gtk_label_set_text (self->details, description);
  self->updating = TRUE; adw_switch_row_set_active (self->protect, enabled); adw_switch_row_set_active (self->policy, enabled); self->updating = FALSE;
  gtk_widget_set_visible (GTK_WIDGET (self->protect), policy); gtk_widget_set_visible (GTK_WIDGET (self->policy), policy);
  if (self->prepared && !g_strcmp0 (self->prepared_app, id)) show_prepared_frame (self);
  else {
    const char *visible_asset = current;
    if (g_str_equal (visible_asset, "/") && g_variant_lookup (props, "OriginalIcon", "&o", &other_asset) && !g_str_equal (other_asset, "/")) visible_asset = other_asset;
    if (g_str_equal (visible_asset, "/") && g_variant_lookup (props, "ManagedIcon", "&o", &other_asset) && !g_str_equal (other_asset, "/")) visible_asset = other_asset;
    show_asset (self, visible_asset);
  }
  update_controls (self);
}

static void
application_path_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = norvi_manager_client_call_finish (NORVI_MANAGER_CLIENT (source), result, NULL, &error);
  g_autoptr(NorviWorkflow) self = request_get (request);
  if (!self || request->index != self->detail_serial || request->selection != self->selection_serial) return;
  if (!reply) { notify (self, error->message); gtk_label_set_text (self->picture_status, _("The current application icon could not be loaded. Refresh to try again.")); return; }
  const char *path; g_variant_get (reply, "(&o)", &path);
  if (strlen (path) > 512 || g_str_equal (path, "/")) { notify (self, _("The service did not provide application detail.")); return; }
  Request *detail = request_new (self, "application-detail"); detail->index = self->detail_serial; request_hold (detail, self, path);
  norvi_manager_client_call (self->client, path, PROPERTIES, "GetAll", g_variant_new ("(s)", ICON_APP),
                             G_VARIANT_TYPE ("(a{sv})"), NULL, application_detail_ready, detail);
}

static void
load_selected (NorviWorkflow *self)
{
  Item *item = selected_item (self);
  /* Re-reading the application already on screen (after an action or a
   * background refresh) keeps its icon and details until the new ones land. */
  gboolean same = !self->wallpaper && item && !g_strcmp0 (self->detail_shown, item->id);
  self->detail_serial++; self->detail_stale = same;
  if (!same) {
    self->detail_ready = FALSE; self->detail_revision = 0; g_clear_pointer (&self->detail_shown, g_free);
    if (self->icon_info) norvi_icon_info_clear_application (self->icon_info);
    g_clear_pointer (&self->application_actions, g_strfreev);
  }
  if (self->icon_plans) norvi_icon_plans_set_selection (self->icon_plans, item ? item->id : NULL);
  if (!self->wallpaper && self->artwork_grid && gtk_flow_box_get_child_at_index (self->artwork_grid, 0)) artwork_update_status (self, FALSE);
  if (!item) { update_controls (self); return; }
  if (!same) {
    gtk_label_set_text (self->selected_title, item->name);
    gtk_picture_set_paintable (self->picture, NULL);
    self->image_loaded = FALSE;
    picture_status_cancel (self);
    gtk_widget_set_visible (GTK_WIDGET (self->picture_status), FALSE);
    if (!self->wallpaper)
      picture_status_show_delayed (self, _("Loading the current application icon…"), 250);
  }
  if (self->wallpaper) {
    static const char * const modes[] = {"zoom","fit","stretch","center","tile"};
    self->updating = TRUE;
    guint index = 0; while (index < G_N_ELEMENTS (modes) && g_strcmp0 (modes[index], item->draft_mode)) index++;
    adw_combo_row_set_selected (self->mode, index < G_N_ELEMENTS (modes) ? index : GTK_INVALID_LIST_POSITION);
    adw_switch_row_set_active (self->pin, item->pinned); self->updating = FALSE;
    g_autofree char *description = g_strdup_printf ("%s · %d × %d", item->connector, item->width, item->height);
    gtk_label_set_text (self->details, description);
    norvi_wallpaper_extra_set_display (self->wallpaper_extra, item->id, item->name, item->remembered_id,
                                       item->can_bind, item->can_name, self->topology);
    norvi_wallpaper_extra_set_model_ready (self->wallpaper_extra, self->model_ready);
    g_autofree char *key = wallpaper_preview_key (self, item);
    TilePreview *tile = g_hash_table_lookup (self->tile_previews, item->id);
    gboolean draft_changed = g_strcmp0 (item->draft_uri, item->uri) != 0 || g_strcmp0 (item->draft_mode, item->mode) != 0;
    if (key && !g_strcmp0 (key, self->wallpaper_preview_key) && self->wallpaper_preview_texture) {
      gtk_picture_set_paintable (self->picture, GDK_PAINTABLE (self->wallpaper_preview_texture));
      self->image_loaded = TRUE; gtk_widget_set_visible (GTK_WIDGET (self->picture_status), FALSE);
    } else if (!draft_changed && tile && tile_current (tile, item) && tile->texture) {
      gtk_picture_set_paintable (self->picture, GDK_PAINTABLE (tile->texture));
      self->image_loaded = TRUE;
      g_free (self->wallpaper_preview_key); self->wallpaper_preview_key = g_strdup (key);
      g_set_object (&self->wallpaper_preview_texture, tile->texture);
      gtk_widget_set_visible (GTK_WIDGET (self->picture_status), FALSE);
    } else if (*item->draft_uri) {
      /* For unmodified displays when batch display previews are supported, let
       * GetDisplayPreviews populate all monitor tiles cleanly without a second
       * PreparePreview swap or loading label jump. */
      if (draft_changed || !norvi_manager_client_has (self->client, "wallpaper.display-previews.v1")) {
        if (g_strcmp0 (key, self->wallpaper_preview_key)) { self->preview_serial++; prepare_wallpaper_preview (self); }
        else if (!self->wallpaper_preview_pending) {
          gtk_label_set_text (self->picture_status, _("Preview unavailable. Try again or choose another image."));
          gtk_widget_set_visible (GTK_WIDGET (self->picture_status), TRUE);
        }
      }
    } else {
      gtk_label_set_text (self->picture_status, _("No wallpaper is assigned yet. Choose a library folder, then use Next wallpaper to initialize the displays."));
      gtk_widget_set_visible (GTK_WIDGET (self->picture_status), TRUE);
    }
    update_tiles (self); library_mark_current (self);
  } else if (norvi_manager_client_has (self->client, "icons.detail.v1")) {
    Request *request = request_new (self, "application-detail"); request->index = self->detail_serial;
    norvi_manager_client_call (self->client, norvi_manager_client_root (self->client), norvi_manager_client_interface (self->client),
                               "GetApplication", g_variant_new ("(s)", item->id), G_VARIANT_TYPE ("(o)"), NULL, application_path_ready, request);
  }
  update_controls (self);
  if (!self->wallpaper && self->history_list && section_mapped (self, "history")) refresh_icon_extras (self, "history");
}

static void
applications_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = norvi_manager_client_call_finish (NORVI_MANAGER_CLIENT (source), result, NULL, &error);
  g_autoptr(NorviWorkflow) self = request_get (request);
  if (!self || request->serial != self->catalog_serial) return;
  if (!reply) { self->catalog_failed = TRUE; notify (self, error->message); update_controls (self); return; }
  guint64 revision; guint total; const char *cursor;
  g_autoptr(GVariant) entries = NULL;
  g_variant_get (reply, "(t@a(ssssbbo)&su)", &revision, &entries, &cursor, &total);
  if (revision < norvi_manager_client_revision (self->client) || strlen (cursor) > 2048 ||
      g_variant_n_children (entries) > PAGE_SIZE || total > 1000000) {
    self->catalog_failed = TRUE; notify (self, _("The application catalog response is invalid or out of date.")); update_controls (self); return;
  }
  g_autoptr(GPtrArray) items = g_ptr_array_new_with_free_func ((GDestroyNotify) item_free);
  GVariantIter iter; const char *id, *name, *kind, *status, *path; gboolean visible, managed;
  static const char * const kinds[] = {"native","flatpak","snap","pwa","custom","unknown",NULL};
  static const char * const statuses[] = {"unmanaged","active","drifted","missing","orphaned","unsafe","unknown",NULL};
  g_variant_iter_init (&iter, entries);
  while (g_variant_iter_next (&iter, "(&s&s&s&sbb&o)", &id, &name, &kind, &status, &visible, &managed, &path)) {
    if (!*id || strlen (id) > 512 || strlen (name) > 512 || strlen (path) > 512 || g_str_equal (path, "/") ||
        !known_value (kind, kinds) || !known_value (status, statuses)) {
      notify (self, _("The catalog contains an invalid application entry.")); return;
    }
    for (guint i = 0; i < items->len; i++) if (g_str_equal (((Item *) g_ptr_array_index (items, i))->id, id)) {
      notify (self, _("The catalog contains duplicate application identities.")); return;
    }
    Item *item = g_new0 (Item, 1); item->id = g_strdup (id); item->name = g_strdup (name);
    item->kind = g_strdup (kind); item->status = g_strdup (status); item->path = g_strdup (path);
    item->visible = visible; item->managed = managed; g_ptr_array_add (items, item);
  }
  for (guint i = 0; i < items->len; i++) lease_add (self, "catalog-next", ((Item *) g_ptr_array_index (items, i))->path);
  lease_replace (self, "catalog", "catalog-next");
  g_ptr_array_unref (self->items); self->items = g_steal_pointer (&items); self->model_ready = TRUE;
  g_free (self->next_cursor); self->next_cursor = g_strdup (cursor);
  g_autofree char *summary = g_strdup_printf (ngettext ("%u application shown · %u matching", "%u applications shown · %u matching", self->items->len), self->items->len, total);
  gtk_label_set_text (self->summary, summary); render_items (self);
  preselect_resolve (self);
}

static void preselect_resolve (NorviWorkflow *self);

static void
preselect_detail_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = norvi_manager_client_call_finish (NORVI_MANAGER_CLIENT (source), result, NULL, &error);
  g_autoptr(NorviWorkflow) self = request_get (request);
  if (!self || request->index != self->preselect_serial) return;
  if (!reply) {
    g_clear_pointer (&self->preselect_id, g_free);
    notify (self, _("That application is not available in Icons.")); return;
  }
  g_autoptr(GVariant) props = g_variant_get_child_value (reply, 0);
  const char *id, *name, *kind, *status, *visibility;
  gboolean managed = FALSE;
  if (!get_string (props, "DesktopId", &id, 512) || !*id ||
      !get_string (props, "Name", &name, 512) ||
      !get_string (props, "Kind", &kind, 64) ||
      !get_string (props, "Status", &status, 64) ||
      !get_string (props, "Visibility", &visibility, 64) ||
      !g_variant_lookup (props, "Managed", "b", &managed)) {
    notify (self, _("That application is not available in Icons.")); return;
  }
  for (guint i = 0; i < self->items->len; i++)
    if (!g_strcmp0 (((Item *) g_ptr_array_index (self->items, i))->id, id)) {
      g_ptr_array_remove_index (self->items, i); break;
    }
  Item *item = g_new0 (Item, 1);
  item->id = g_strdup (id); item->name = g_strdup (name);
  item->kind = g_strdup (kind); item->status = g_strdup (status);
  item->path = g_strdup (request->path); item->visible = g_str_equal (visibility, "visible");
  item->managed = managed;
  g_ptr_array_add (self->items, item);
  self->model_ready = TRUE;
  g_autofree char *wanted = g_steal_pointer (&self->preselect_id);
  choose_application (self, wanted);
}

static void
preselect_path_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = norvi_manager_client_call_finish (NORVI_MANAGER_CLIENT (source), result, NULL, &error);
  g_autoptr(NorviWorkflow) self = request_get (request);
  if (!self || request->index != self->preselect_serial) return;
  if (!reply) {
    g_clear_pointer (&self->preselect_id, g_free);
    notify (self, _("That application is not available in Icons.")); return;
  }
  const char *path; g_variant_get (reply, "(&o)", &path);
  if (strlen (path) > 512 || g_str_equal (path, "/")) {
    g_clear_pointer (&self->preselect_id, g_free);
    notify (self, _("That application is not available in Icons.")); return;
  }
  Request *detail = request_new (self, "preselect");
  detail->index = self->preselect_serial; detail->path = g_strdup (path);
  request_hold (detail, self, path);
  norvi_manager_client_call (self->client, path, PROPERTIES, "GetAll", g_variant_new ("(s)", ICON_APP),
                             G_VARIANT_TYPE ("(a{sv})"), NULL, preselect_detail_ready, detail);
}

static void
preselect_resolve (NorviWorkflow *self)
{
  if (!self->preselect_id) return;
  for (guint i = 0; i < self->items->len; i++)
    if (!g_strcmp0 (((Item *) g_ptr_array_index (self->items, i))->id, self->preselect_id)) {
      g_autofree char *wanted = g_steal_pointer (&self->preselect_id);
      choose_application (self, wanted);
      return;
    }
  if (!norvi_manager_client_has (self->client, "icons.detail.v1")) return;
  Request *request = request_new (self, "preselect");
  request->index = self->preselect_serial;
  norvi_manager_client_call (self->client, norvi_manager_client_root (self->client),
                             norvi_manager_client_interface (self->client),
                             "GetApplication", g_variant_new ("(s)", self->preselect_id),
                             G_VARIANT_TYPE ("(o)"), NULL, preselect_path_ready, request);
}

void
norvi_workflow_set_embedded (NorviWorkflow *self, gboolean embedded)
{
  if (!self) return;
  if (self->library_header_clamp)
    adw_clamp_set_maximum_size (ADW_CLAMP (self->library_header_clamp), embedded ? 100000 : 880);
  if (self->library_grid_clamp)
    adw_clamp_scrollable_set_maximum_size (ADW_CLAMP_SCROLLABLE (self->library_grid_clamp), embedded ? 100000 : 880);
  if (self->library_header_clamp) {
    GtkWidget *header = adw_clamp_get_child (ADW_CLAMP (self->library_header_clamp));
    gtk_widget_set_margin_start (header, embedded ? 0 : 24);
    gtk_widget_set_margin_end (header, embedded ? 0 : 24);
  }
  if (self->library_scroller) {
    gtk_scrolled_window_set_min_content_height (self->library_scroller, embedded ? 360 : -1);
    gtk_widget_set_vexpand (GTK_WIDGET (self->library_scroller), !embedded);
  }
}

gboolean
norvi_workflow_select_application (NorviWorkflow *self, const char *id)
{
  if (!self || self->wallpaper || !id || !*id) return FALSE;
  self->preselect_serial++;
  g_free (self->preselect_id);
  self->preselect_id = g_strdup (id);
  preselect_resolve (self);
  return TRUE;
}

static Item *
display_from_properties (GVariant *props, const char *path)
{
  const char *id, *name, *connector, *uri, *mode, *identity, *remembered;
  static const char * const modes[] = {"zoom","fit","stretch","center","tile",NULL};
  static const char * const identities[] = {"automatic","bound","layout-only","ambiguous","pending","unavailable",NULL};
  Item *item = g_new0 (Item, 1); guint numerator, denominator;
  if (g_variant_n_children (props) > 20 || !get_string (props, "Id", &id, 512) || !*id ||
      !get_string (props, "Name", &name, 512) || !get_string (props, "Connector", &connector, 256) ||
      !get_string (props, "ImageUri", &uri, 8192) || !get_string (props, "Mode", &mode, 32) || !known_value (mode, modes) ||
      !get_string (props, "IdentityState", &identity, 64) || !known_value (identity, identities) ||
      !get_string (props, "RememberedId", &remembered, 512) ||
      !g_variant_lookup (props, "CanBind", "b", &item->can_bind) || !g_variant_lookup (props, "CanName", "b", &item->can_name) ||
      !g_variant_lookup (props, "Pinned", "b", &item->pinned) ||
      !g_variant_lookup (props, "Geometry", "(iiii)", &item->x, &item->y, &item->width, &item->height) ||
      item->width <= 0 || item->height <= 0 || item->width > 32768 || item->height > 32768 ||
      !g_variant_lookup (props, "Scale", "(uu)", &numerator, &denominator) || !numerator || !denominator) {
    item_free (item); return NULL;
  }
  item->id = g_strdup (id); item->name = g_strdup (*name ? name : connector); item->path = g_strdup (path);
  item->connector = g_strdup (connector); item->identity = g_strdup (identity);
  item->remembered_id = g_strdup (remembered);
  item->uri = g_strdup (uri); item->mode = g_strdup (mode);
  item->draft_uri = g_strdup (uri); item->draft_mode = g_strdup (mode); return item;
}

static void
display_detail_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = norvi_manager_client_call_finish (NORVI_MANAGER_CLIENT (source), result, NULL, &error);
  g_autoptr(NorviWorkflow) self = request_get (request);
  if (!self || request->serial != self->catalog_serial || !self->pending_items) return;
  Item *item = NULL;
  if (reply) { g_autoptr(GVariant) props = g_variant_get_child_value (reply, 0); item = display_from_properties (props, request->path); }
  if (!item) self->pending_invalid = TRUE;
  else g_ptr_array_index (self->pending_items, request->index) = item;
  if (--self->pending_count) return;
  if (self->pending_invalid) { self->catalog_failed = TRUE; g_clear_pointer (&self->pending_items, g_ptr_array_unref); notify (self, _("Display information is incomplete or invalid. Try again before making changes.")); update_controls (self); return; }
  gboolean same_topology = !g_strcmp0 (self->topology, self->pending_topology);
  for (guint i = 0; i < self->pending_items->len; i++) {
    Item *fresh = g_ptr_array_index (self->pending_items, i);
    for (guint j = 0; j < i; j++) if (g_str_equal (fresh->id, ((Item *) g_ptr_array_index (self->pending_items, j))->id)) {
      g_clear_pointer (&self->pending_items, g_ptr_array_unref); notify (self, _("The service returned duplicate display identities.")); return;
    }
    if (same_topology) for (guint j = 0; j < self->items->len; j++) {
      Item *old = g_ptr_array_index (self->items, j);
      if (!g_strcmp0 (old->id, fresh->id)) {
        if (!g_strcmp0 (old->uri, fresh->uri) && !g_strcmp0 (old->mode, fresh->mode)) {
          g_free (fresh->draft_uri); fresh->draft_uri = g_strdup (old->draft_uri);
          g_free (fresh->draft_mode); fresh->draft_mode = g_strdup (old->draft_mode);
        }
        fresh->last_apply = g_strdup (old->last_apply); break;
      }
    }
  }
  if (self->topology && !same_topology) notify (self, _("The display arrangement changed. Pending display choices were discarded."));
  g_free (self->topology); self->topology = g_steal_pointer (&self->pending_topology);
  g_ptr_array_unref (self->items); self->items = g_steal_pointer (&self->pending_items); self->model_ready = TRUE;
  for (guint i = 0; i < self->items->len; i++) {
    Item *item = g_ptr_array_index (self->items, i);
    if (*item->uri && !g_hash_table_lookup (self->tile_previews, item->id)) {
      GdkTexture *cached = wallpaper_cache_lookup_texture (item->id, item->uri, item->mode);
      if (cached) {
        TilePreview *preview = g_new0 (TilePreview, 1);
        preview->uri = g_strdup (item->uri); preview->mode = g_strdup (item->mode);
        preview->texture = g_object_ref (cached);
        g_hash_table_replace (self->tile_previews, g_strdup (item->id), preview);
      }
    }
  }
  g_autofree char *summary = g_strdup_printf (ngettext ("%u display", "%u displays", self->items->len), self->items->len);
  gtk_label_set_text (self->summary, summary); render_monitors (self);
  wallpaper_cache_save_displays (self);
}

static void
displays_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = norvi_manager_client_call_finish (NORVI_MANAGER_CLIENT (source), result, NULL, &error);
  g_autoptr(NorviWorkflow) self = request_get (request);
  if (!self || request->serial != self->catalog_serial) return;
  if (!reply) { self->catalog_failed = TRUE; notify (self, error->message); update_controls (self); return; }
  const char *topology; g_autoptr(GVariant) paths = NULL;
  g_variant_get (reply, "(&s@ao)", &topology, &paths);
  if (!*topology || strlen (topology) > 2048 || g_variant_n_children (paths) > 64) { notify (self, _("The display topology response is invalid.")); return; }
  g_free (self->pending_topology); self->pending_topology = g_strdup (topology);
  g_clear_pointer (&self->pending_items, g_ptr_array_unref);
  self->pending_items = g_ptr_array_new_with_free_func ((GDestroyNotify) item_free);
  g_ptr_array_set_size (self->pending_items, g_variant_n_children (paths));
  self->pending_count = self->pending_items->len; self->pending_invalid = FALSE;
  if (!self->pending_count) {
    g_ptr_array_unref (self->items); self->items = g_steal_pointer (&self->pending_items);
    g_free (self->topology); self->topology = g_steal_pointer (&self->pending_topology);
    self->model_ready = TRUE; gtk_label_set_text (self->summary, _("No active displays")); render_items (self); return;
  }
  for (guint i = 0; i < self->pending_count; i++) {
    g_autoptr(GVariant) child = g_variant_get_child_value (paths, i); const char *path = g_variant_get_string (child, NULL);
    if (strlen (path) > 512 || g_str_equal (path, "/")) { self->pending_invalid = TRUE; }
    Request *detail = request_new (self, "display-detail"); detail->index = i; detail->path = g_strdup (path); request_hold (detail, self, path);
    norvi_manager_client_call (self->client, path, PROPERTIES, "GetAll", g_variant_new ("(s)", WALL_DISPLAY),
                               G_VARIANT_TYPE ("(a{sv})"), NULL, display_detail_ready, detail);
  }
}

static void
refresh_catalog (NorviWorkflow *self)
{
  self->catalog_serial++; self->catalog_failed = FALSE; self->catalog_from_search = FALSE;
  /* Icons keep the chosen application usable while the catalog is re-read. */
  if (self->wallpaper || !self->items->len) self->model_ready = FALSE;
  update_controls (self);
  if (self->wallpaper_extra) norvi_wallpaper_extra_set_model_ready (self->wallpaper_extra, FALSE);
  if (self->wallpaper) {
    if (!norvi_manager_client_has (self->client, "wallpaper.displays.v1")) return;
    norvi_manager_client_call (self->client, norvi_manager_client_root (self->client), norvi_manager_client_interface (self->client),
                               "GetDisplays", NULL, G_VARIANT_TYPE ("(sao)"), NULL, displays_ready, request_new (self, "displays"));
  } else {
    if (!norvi_manager_client_has (self->client, "icons.catalog.v1")) return;
    guint filter = self->filter ? gtk_drop_down_get_selected (self->filter) : 0;
    const char *flags[6]; guint flag_count = 0;
    flags[flag_count++] = filter == 1 ? "all-launchers" : "current-desktop";
    if (filter == 2) flags[flag_count++] = "managed";
    if (filter == 3) flags[flag_count++] = "attention";
    if (filter == 4) flags[flag_count++] = "unmanaged";
    if (self->show_hidden && gtk_check_button_get_active (self->show_hidden)) flags[flag_count++] = "show-hidden";
    if (self->dock_only && norvi_manager_client_has (self->client, "icons.dock.v1") && gtk_check_button_get_active (self->dock_only)) flags[flag_count++] = "dock";
    flags[flag_count] = NULL;
    const char *query = gtk_editable_get_text (GTK_EDITABLE (self->search));
    norvi_manager_client_call (self->client, norvi_manager_client_root (self->client), norvi_manager_client_interface (self->client),
                               "GetApplications", g_variant_new ("(s^assu)", query, flags, self->cursor ? self->cursor : "",
                               /* The suggestion card shows eight rows; every row is a
                                * service handle, so never ask for a full page. */
                               self->suggestions ? 8u : norvi_manager_client_limit (self->client, "page-items", PAGE_SIZE)),
                               G_VARIANT_TYPE ("(ta(ssssbbo)su)"), NULL, applications_ready, request_new (self, "applications"));
  }
}

static gboolean
search_delayed (gpointer data)
{
  NorviWorkflow *self = data; self->search_source = 0;
  g_clear_pointer (&self->cursor, g_free); g_ptr_array_set_size (self->cursor_trail, 0);
  refresh_catalog (self); self->catalog_from_search = TRUE; return G_SOURCE_REMOVE;
}

static void
search_changed (GtkSearchEntry *entry, NorviWorkflow *self)
{
  (void) entry;
  if (self->search_source) g_source_remove (self->search_source);
  self->search_source = g_timeout_add (self->suggestions ? 120 : 250, search_delayed, self);
}

static void
configuration_properties_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = norvi_manager_client_call_finish (NORVI_MANAGER_CLIENT (source), result, NULL, &error);
  g_autoptr(NorviWorkflow) self = request_get (request);
  if (!self) return;
  if (!reply) { notify (self, error->message); return; }
  g_autoptr(GVariant) props = g_variant_get_child_value (reply, 0);
  guint64 revision; gboolean enabled, sync, reset; guint interval; const char *order, *folder;
  if (g_variant_n_children (props) > 16 || !g_variant_lookup (props, "Revision", "t", &revision) ||
      revision < norvi_manager_client_revision (self->client) ||
      !get_string (props, "FolderUri", &folder, 8192) ||
      !g_variant_lookup (props, "RotationEnabled", "b", &enabled) ||
      !g_variant_lookup (props, "IntervalMinutes", "u", &interval) || interval < 1 || interval > 10080 ||
      !get_string (props, "Selection", &order, 32) || (!g_str_equal (order, "random") && !g_str_equal (order, "sequential")) ||
      !g_variant_lookup (props, "Synchronize", "b", &sync) || !g_variant_lookup (props, "ResetAfterNext", "b", &reset)) {
    notify (self, _("The wallpaper configuration response is invalid or out of date.")); return;
  }
  if (self->library_folder_label) gtk_label_set_text (self->library_folder_label, *folder ? folder : _("No library folder selected"));
  const char *previous_folder = NULL;
  if (self->configuration_properties && g_variant_lookup (self->configuration_properties, "FolderUri", "&s", &previous_folder) && g_strcmp0 (previous_folder, folder))
    self->library_refresh_pending = TRUE;
  g_clear_pointer (&self->configuration_properties, g_variant_unref); self->configuration_properties = g_variant_ref (props);
  self->configuration_latest_revision = revision; self->rotation_current_enabled = enabled; self->rotation_current_reset = reset;
  wallpaper_cache_save_rotation (enabled, interval, order, sync, reset);
  gtk_button_set_label (self->rotation_toggle, enabled ? _("Pause rotation") : _("Resume rotation"));
  self->config_ready = TRUE;
  if (self->rotation_dirty) { update_controls (self); return; }
  self->configuration_revision = revision; self->updating = TRUE;
  adw_switch_row_set_active (self->rotation_enabled, enabled);
  adw_spin_row_set_value (self->rotation_interval, interval);
  adw_combo_row_set_selected (self->rotation_order, g_str_equal (order, "sequential") ? 1 : 0);
  adw_switch_row_set_active (self->rotation_sync, sync); adw_switch_row_set_active (self->rotation_reset, reset);
  self->updating = FALSE; update_controls (self);
}

static void
configuration_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = norvi_manager_client_call_finish (NORVI_MANAGER_CLIENT (source), result, NULL, &error);
  g_autoptr(NorviWorkflow) self = request_get (request);
  if (!self) return;
  if (!reply) { notify (self, error->message); return; }
  const char *path; g_variant_get (reply, "(&o)", &path);
  if (strlen (path) > 512 || g_str_equal (path, "/")) { notify (self, _("The service did not provide wallpaper configuration.")); return; }
  Request *detail = request_new (self, "configuration-detail"); request_hold (detail, self, path);
  norvi_manager_client_call (self->client, path, PROPERTIES, "GetAll", g_variant_new ("(s)", WALL_CONFIG),
                             G_VARIANT_TYPE ("(a{sv})"), NULL, configuration_properties_ready, detail);
}

static void
refresh_configuration (NorviWorkflow *self)
{
  self->config_ready = FALSE;
  if (!self->wallpaper || !norvi_manager_client_has (self->client, "wallpaper.configuration.v1")) return;
  norvi_manager_client_call (self->client, norvi_manager_client_root (self->client), norvi_manager_client_interface (self->client),
                             "GetConfiguration", NULL, G_VARIANT_TYPE ("(o)"), NULL,
                             configuration_ready, request_new (self, "configuration"));
}

static void
prepared_properties_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = norvi_manager_client_call_finish (NORVI_MANAGER_CLIENT (source), result, NULL, &error);
  g_autoptr(NorviWorkflow) self = request_get (request);
  if (!self || request->selection != self->selection_serial) return;
  if (!reply) { notify (self, error->message); return; }
  g_autoptr(GVariant) props = g_variant_get_child_value (reply, 0);
  g_autoptr(GVariant) frames = g_variant_lookup_value (props, "PreviewFrames", G_VARIANT_TYPE ("a(uuso)"));
  const char *canonical; guint source_width, source_height;
  if (g_variant_n_children (props) > 12 || !g_variant_lookup (props, "CanonicalImage", "&o", &canonical) ||
      strlen (canonical) > 512 || g_str_equal (canonical, "/") || !frames || g_variant_n_children (frames) != 6 ||
      !g_variant_lookup (props, "SourceWidth", "u", &source_width) || !source_width ||
      !g_variant_lookup (props, "SourceHeight", "u", &source_height) || !source_height) {
    notify (self, _("The service returned incomplete artwork previews.")); return;
  }
  guint seen = 0; GVariantIter iter; guint width, height; const char *background, *asset;
  g_variant_iter_init (&iter, frames);
  while (g_variant_iter_next (&iter, "(uu&s&o)", &width, &height, &background, &asset)) {
    guint index = width == 32 ? 0 : width == 64 ? 1 : width == 128 ? 2 : 99;
    if (index == 99 || width != height || (g_strcmp0 (background, "light") && g_strcmp0 (background, "dark")) ||
        strlen (asset) > 512 || g_str_equal (asset, "/")) { notify (self, _("The artwork preview frames are invalid.")); return; }
    guint bit = 1u << (index + (g_str_equal (background, "dark") ? 3 : 0));
    if (seen & bit) { notify (self, _("The artwork preview frames are duplicated.")); return; }
    seen |= bit;
  }
  if (seen != 63) { notify (self, _("Some artwork preview frames are missing.")); return; }
  lease_add (self, "prepared-next", request->path); lease_add (self, "prepared-next", canonical);
  g_variant_iter_init (&iter, frames);
  while (g_variant_iter_next (&iter, "(uu&s&o)", &width, &height, &background, &asset)) lease_add (self, "prepared-next", asset);
  reset_prepared (self);
  if (norvi_manager_client_revision (self->client) > request->revision) {
    lease_clear (self, "prepared-next"); notify (self, _("Application settings changed during preparation. Review the current application and choose the artwork again.")); update_controls (self); return;
  }
  if (!norvi_icon_info_set_prepared (self->icon_info, props)) { lease_clear (self, "prepared-next"); notify (self, _("The artwork dimensions or advisories are invalid. Choose the image again.")); return; }
  lease_replace (self, "prepared", "prepared-next");
  self->prepared_revision = request->revision; self->prepared = g_strdup (request->path); self->prepared_app = g_strdup (self->selected);
  self->preview_frames = g_variant_ref (frames); self->prepared_canonical = g_strdup (canonical);
  show_prepared_frame (self); update_controls (self);
  notify (self, _("Artwork is prepared. Review the preview, then apply it to the selected application."));
  g_signal_emit (self, signals[SECTION_REQUESTED], 0, "applications");
}

static void
library_set_status (NorviWorkflow *self, const char *text)
{
  if (!self->library_status) return;
  gtk_label_set_text (self->library_status, text ? text : "");
  gtk_widget_set_visible (GTK_WIDGET (self->library_status), text && *text);
}

static guint
library_count (NorviWorkflow *self)
{
  return self->library_store ? g_list_model_get_n_items (G_LIST_MODEL (self->library_store)) : 0;
}

/* The selected display's current image is outlined, like the overview. */
static void
library_mark_current (NorviWorkflow *self)
{
  Item *item = selected_item (self);
  g_clear_pointer (&self->library_current_id, g_free);
  for (guint i = 0, n = library_count (self); i < n; i++) {
    g_autoptr(NorviLibraryPhoto) photo = g_list_model_get_item (G_LIST_MODEL (self->library_store), i);
    gboolean current = item && *item->uri && !g_strcmp0 (photo->uri, item->uri);
    library_photo_set_current (photo, current);
    if (current) self->library_current_id = g_strdup (photo->id);
  }
}

static gboolean
library_reveal_target (NorviWorkflow *self)
{
  if (!self->library_target_uri || !self->library_grid) return FALSE;
  for (guint i = 0, n = library_count (self); i < n; i++) {
    g_autoptr(NorviLibraryPhoto) photo = g_list_model_get_item (G_LIST_MODEL (self->library_store), i);
    if (!g_strcmp0 (photo->uri, self->library_target_uri)) {
      g_clear_pointer (&self->library_target_uri, g_free);
      gtk_grid_view_scroll_to (self->library_grid, i, GTK_LIST_SCROLL_FOCUS, NULL);
      return TRUE;
    }
  }
  return FALSE;
}

static void
library_activated (GtkGridView *grid, guint position, NorviWorkflow *self)
{
  (void) grid;
  Item *item = selected_item (self);
  g_autoptr(NorviLibraryPhoto) photo = position < library_count (self) ? g_list_model_get_item (G_LIST_MODEL (self->library_store), position) : NULL;
  if (!self->wallpaper || !item || !photo) return;
  g_free (item->draft_uri); item->draft_uri = g_strdup (photo->uri); self->preview_serial++;
  g_signal_emit (self, signals[SECTION_REQUESTED], 0, "displays");
  update_controls (self); prepare_wallpaper_preview (self);
}

/* Thumbnails follow what is on screen: bound tiles queue their photo, newest
 * first, and up to two small batches are fetched without an operation slot. */
#define LIBRARY_THUMB_BATCH 12u
#define LIBRARY_THUMB_PARALLEL 2u
#define LIBRARY_TEXTURE_BUDGET 300u
static void library_schedule_thumbnails (NorviWorkflow *self);

static void
library_trim_textures (NorviWorkflow *self)
{
  /* Keep memory bounded on large libraries: drop the least recently shown
   * off-screen thumbnails; they reload when scrolled back into view. */
  while (self->library_loaded_count > LIBRARY_TEXTURE_BUDGET) {
    NorviLibraryPhoto *oldest = NULL;
    for (guint i = 0, n = library_count (self); i < n; i++) {
      NorviLibraryPhoto *photo = g_list_model_get_item (G_LIST_MODEL (self->library_store), i);
      if (photo->texture && !photo->bound && (!oldest || photo->used < oldest->used)) oldest = photo;
      g_object_unref (photo);
    }
    if (!oldest) break;
    library_photo_set_texture (oldest, NULL); self->library_loaded_count--;
  }
}

static void
library_image_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GdkTexture) texture = norvi_manager_image_load_finish (NORVI_MANAGER_CLIENT (source), result, &error);
  g_autoptr(NorviWorkflow) self = request_get (request);
  g_autoptr(NorviLibraryPhoto) photo = g_weak_ref_get (&request->widget);
  if (!self || !photo || request->index != self->library_model_serial) return;
  if (!texture) { photo->state = PHOTO_FAILED; return; }
  if (!photo->texture) self->library_loaded_count++;
  library_photo_set_texture (photo, texture); library_trim_textures (self);
}

/* A visible photo whose request did not complete goes back in the queue. */
static void
library_requeue (NorviWorkflow *self, NorviLibraryPhoto *photo)
{
  if (photo->state != PHOTO_REQUESTED && photo->state != PHOTO_IDLE) return;
  photo->state = PHOTO_IDLE;
  if (photo->bound && self->library_wanted) { photo->state = PHOTO_WANTED; g_queue_push_tail (self->library_wanted, g_object_ref (photo)); }
}

static gboolean
library_retry_thumbnails (gpointer data)
{
  NorviWorkflow *self = data; library_schedule_thumbnails (self); return G_SOURCE_REMOVE;
}

static void
library_release_asset (NorviWorkflow *self, const char *asset)
{
  if (!asset || g_str_equal (asset, "/")) return;
  norvi_manager_client_resource_ref (self->client, asset); norvi_manager_client_resource_unref (self->client, asset);
}

static void
library_accept_thumbnails (NorviWorkflow *self, GPtrArray *batch, GVariant *entries, guint serial)
{
  GVariantIter iter; const char *id, *asset, *code, *message;
  g_variant_iter_init (&iter, entries);
  while (g_variant_iter_next (&iter, "(&s&o&s&s)", &id, &asset, &code, &message)) {
    NorviLibraryPhoto *photo = NULL;
    for (guint i = 0; batch && i < batch->len && !photo; i++)
      if (!g_strcmp0 (((NorviLibraryPhoto *) g_ptr_array_index (batch, i))->id, id)) photo = g_ptr_array_index (batch, i);
    if (!photo || serial != self->library_model_serial || g_str_equal (asset, "/") || strlen (asset) > 512 ||
        !norvi_manager_client_has (self->client, "assets.fd.v1")) {
      library_release_asset (self, asset);
      if (photo && g_str_equal (asset, "/")) photo->state = PHOTO_FAILED;
      else if (photo && serial == self->library_model_serial) library_requeue (self, photo);
      else if (photo) photo->state = PHOTO_IDLE;
      continue;
    }
    Request *image = request_new (self, "library-image"); image->index = serial; g_weak_ref_set (&image->widget, photo);
    norvi_manager_image_load (self->client, asset, LIBRARY_THUMB_WIDTH, library_image_ready, image);
  }
  for (guint i = 0; batch && i < batch->len; i++) {
    NorviLibraryPhoto *photo = g_ptr_array_index (batch, i);
    if (photo->state == PHOTO_REQUESTED) library_requeue (self, photo);
  }
}

static void
library_thumbs_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = norvi_manager_client_call_finish (NORVI_MANAGER_CLIENT (source), result, NULL, &error);
  g_autoptr(NorviWorkflow) self = request_get (request);
  if (!self) return;
  if (self->library_thumb_inflight) self->library_thumb_inflight--;
  if (reply) {
    g_autoptr(GVariant) entries = g_variant_get_child_value (reply, 0);
    if (g_variant_n_children (entries) <= LIBRARY_THUMB_BATCH) library_accept_thumbnails (self, request->batch, entries, request->index);
  } else {
    for (guint i = 0; request->batch && i < request->batch->len; i++) {
      NorviLibraryPhoto *photo = g_ptr_array_index (request->batch, i);
      if (photo->state == PHOTO_REQUESTED) library_requeue (self, photo);
    }
    /* e.g. the manager's resource limit: back off briefly instead of spinning. */
    if (request->index == self->library_model_serial)
      g_timeout_add_full (G_PRIORITY_DEFAULT, 400, library_retry_thumbnails, g_object_ref (self), g_object_unref);
    return;
  }
  if (request->index == self->library_model_serial) library_schedule_thumbnails (self);
}

static GPtrArray *
library_take_wanted (NorviWorkflow *self, guint limit)
{
  GPtrArray *batch = g_ptr_array_new_with_free_func (g_object_unref);
  NorviLibraryPhoto *photo;
  while (batch->len < limit && self->library_wanted && (photo = g_queue_pop_head (self->library_wanted))) {
    if (photo->state == PHOTO_WANTED && photo->bound) { photo->state = PHOTO_REQUESTED; g_ptr_array_add (batch, photo); }
    else { if (photo->state == PHOTO_WANTED) photo->state = PHOTO_IDLE; g_object_unref (photo); }
  }
  return batch;
}

static gboolean
library_thumb_idle (gpointer data)
{
  NorviWorkflow *self = data; self->library_thumb_source = 0;
  if (!self->library || !self->library_wanted || g_queue_is_empty (self->library_wanted)) return G_SOURCE_REMOVE;
  if (!norvi_manager_client_has (self->client, "wallpaper.thumbnails.direct.v1") || !norvi_manager_client_has (self->client, "assets.fd.v1")) {
    /* Older managers: fall back to batched thumbnail operations. */
    self->library_thumbnails_pending = TRUE; queue_library_work (self); return G_SOURCE_REMOVE;
  }
  while (self->library_thumb_inflight < LIBRARY_THUMB_PARALLEL) {
    g_autoptr(GPtrArray) batch = library_take_wanted (self, LIBRARY_THUMB_BATCH);
    if (!batch->len) break;
    GVariantBuilder ids; g_variant_builder_init (&ids, G_VARIANT_TYPE_STRING_ARRAY);
    for (guint i = 0; i < batch->len; i++) g_variant_builder_add (&ids, "s", ((NorviLibraryPhoto *) g_ptr_array_index (batch, i))->id);
    Request *request = request_new (self, "library-thumbs"); request->index = self->library_model_serial;
    request->batch = g_steal_pointer (&batch);
    self->library_thumb_inflight++;
    norvi_manager_client_call (self->client, norvi_manager_client_root (self->client), norvi_manager_client_interface (self->client),
                               "GetThumbnails", g_variant_new ("(o@asuu)", self->library, g_variant_builder_end (&ids),
                               LIBRARY_THUMB_WIDTH, LIBRARY_THUMB_HEIGHT), G_VARIANT_TYPE ("(a(soss))"), NULL, library_thumbs_ready, request);
  }
  return G_SOURCE_REMOVE;
}

static void
library_schedule_thumbnails (NorviWorkflow *self)
{
  if (!self->library_thumb_source)
    self->library_thumb_source = g_idle_add_full (G_PRIORITY_DEFAULT_IDLE, library_thumb_idle, g_object_ref (self), g_object_unref);
}

static void
library_want (NorviWorkflow *self, NorviLibraryPhoto *photo)
{
  photo->used = g_get_monotonic_time ();
  if (photo->state != PHOTO_IDLE) return;
  photo->state = PHOTO_WANTED; g_queue_push_head (self->library_wanted, g_object_ref (photo));
  library_schedule_thumbnails (self);
}

static void
library_item_setup (GtkSignalListItemFactory *factory, GObject *object, NorviWorkflow *self)
{
  (void) factory; (void) self;
  gtk_list_item_set_child (GTK_LIST_ITEM (object), g_object_new (NORVI_TYPE_PHOTO_TILE, NULL));
}

static void
library_item_bind (GtkSignalListItemFactory *factory, GObject *object, NorviWorkflow *self)
{
  (void) factory;
  GtkListItem *item = GTK_LIST_ITEM (object); NorviLibraryPhoto *photo = gtk_list_item_get_item (item);
  norvi_photo_tile_set_photo (NORVI_PHOTO_TILE (gtk_list_item_get_child (item)), photo);
  gtk_list_item_set_accessible_label (item, photo->name);
  photo->bound++; library_want (self, photo);
}

static void
library_item_unbind (GtkSignalListItemFactory *factory, GObject *object, NorviWorkflow *self)
{
  (void) factory; (void) self;
  GtkListItem *item = GTK_LIST_ITEM (object); NorviLibraryPhoto *photo = gtk_list_item_get_item (item);
  if (photo && photo->bound) photo->bound--;
  norvi_photo_tile_set_photo (NORVI_PHOTO_TILE (gtk_list_item_get_child (item)), NULL);
}

/* The whole filtered library is loaded as a model (100 entries per call);
 * only visible photos get widgets and thumbnails. */
static void library_request_page (NorviWorkflow *self, const char *cursor);

static char *
library_query_key (NorviWorkflow *self)
{
  return g_strdup_printf ("%s\x1f%u\x1f%u", gtk_editable_get_text (GTK_EDITABLE (self->library_search)),
                          gtk_drop_down_get_selected (self->library_sort), gtk_drop_down_get_selected (self->library_kind));
}

static void
library_commit_model (NorviWorkflow *self, guint total)
{
  /* Carry already painted thumbnails into the new model by id, mtime and size. */
  g_autoptr(GHashTable) painted = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_object_unref);
  for (guint i = 0, n = library_count (self); i < n; i++) {
    g_autoptr(NorviLibraryPhoto) photo = g_list_model_get_item (G_LIST_MODEL (self->library_store), i);
    if (photo->texture) g_hash_table_replace (painted, g_strdup (photo->key), g_object_ref (photo->texture));
  }
  GPtrArray *items = self->library_loading_items;
  /* The manager revision also moves on rotation and Apply; when the photos are
   * unchanged keep the grid untouched so its scroll position survives. */
  gboolean same = items->len == library_count (self);
  for (guint i = 0; same && i < items->len; i++) {
    g_autoptr(NorviLibraryPhoto) old = g_list_model_get_item (G_LIST_MODEL (self->library_store), i);
    same = !g_strcmp0 (old->key, ((NorviLibraryPhoto *) g_ptr_array_index (items, i))->key);
  }
  if (same && items->len) {
    g_ptr_array_set_size (items, 0); self->library_loading = FALSE; library_set_status (self, "");
    library_mark_current (self); library_reveal_target (self); library_schedule_thumbnails (self); update_controls (self);
    return;
  }
  self->library_loaded_count = 0;
  for (guint i = 0; i < items->len; i++) {
    NorviLibraryPhoto *photo = g_ptr_array_index (items, i);
    GdkTexture *texture = g_hash_table_lookup (painted, photo->key);
    if (texture) { g_set_object (&photo->texture, texture); photo->state = PHOTO_LOADED; self->library_loaded_count++; }
  }
  while (self->library_wanted && !g_queue_is_empty (self->library_wanted)) g_object_unref (g_queue_pop_head (self->library_wanted));
  self->library_model_serial++;
  g_list_store_splice (self->library_store, 0, library_count (self), items->pdata, items->len);
  g_ptr_array_set_size (items, 0);
  self->library_loading = FALSE;
  const char *query = gtk_editable_get_text (GTK_EDITABLE (self->library_search));
  library_set_status (self, total ? "" : *query ? _("No wallpapers match this search.") : _("This folder has no images yet."));
  self->library_failed = FALSE;
  library_mark_current (self);
  library_reveal_target (self);
  library_schedule_thumbnails (self);
  update_controls (self);
}

static void
library_page_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = norvi_manager_client_call_finish (NORVI_MANAGER_CLIENT (source), result, NULL, &error);
  g_autoptr(NorviWorkflow) self = request_get (request);
  if (!self || request->index != self->library_serial || g_strcmp0 (request->path, self->library)) return;
  if (!reply) { self->library_loading = FALSE; self->library_failed = TRUE; library_set_status (self, error->message); update_controls (self); return; }
  g_autoptr(GVariant) entries = NULL; const char *cursor; guint total;
  g_variant_get (reply, "(@a(sssuutx)&su)", &entries, &cursor, &total);
  if (g_variant_n_children (entries) > 100 || strlen (cursor) > 2048) {
    self->library_loading = FALSE; library_set_status (self, _("The image library response is invalid.")); return;
  }
  GVariantIter iter; const char *id, *uri, *name; guint width, height; guint64 bytes; gint64 modified;
  g_variant_iter_init (&iter, entries);
  while (g_variant_iter_next (&iter, "(&s&s&suutx)", &id, &uri, &name, &width, &height, &bytes, &modified)) {
    if (!*id || strlen (id) > 512 || strlen (uri) > 8192 || strlen (name) > 512 || !g_str_has_prefix (uri, "file:")) {
      self->library_loading = FALSE; g_ptr_array_set_size (self->library_loading_items, 0);
      library_set_status (self, _("The library contains an invalid image entry.")); return;
    }
    g_autofree char *key = g_strdup_printf ("%s|%" G_GINT64_FORMAT "|%" G_GUINT64_FORMAT, id, modified, bytes);
    g_ptr_array_add (self->library_loading_items, library_photo_new (id, uri, name, key));
  }
  if (*cursor && self->library_loading_items->len < 25000) library_request_page (self, cursor);
  else library_commit_model (self, total);
}

static void
library_request_page (NorviWorkflow *self, const char *cursor)
{
  static const char * const sorts[] = {"name-asc","name-desc","newest"};
  static const char * const kinds[] = {"all","jpeg","png","other"};
  Request *request = request_new (self, "library-page"); request->path = g_strdup (self->library); request->index = self->library_serial;
  norvi_manager_client_call (self->client, self->library, WALL_LIBRARY, "GetPage",
                             g_variant_new ("(ssssu)", gtk_editable_get_text (GTK_EDITABLE (self->library_search)),
                             sorts[MIN (gtk_drop_down_get_selected (self->library_sort), 2)],
                             kinds[MIN (gtk_drop_down_get_selected (self->library_kind), 3)], cursor, 100u),
                             G_VARIANT_TYPE ("(a(sssuutx)su)"), NULL, library_page_ready, request);
}

static void
load_library_page (NorviWorkflow *self, gboolean append)
{
  (void) append;
  if (!self->library || !self->library_search) return;
  const char *query = gtk_editable_get_text (GTK_EDITABLE (self->library_search));
  if (strlen (query) > norvi_manager_client_limit (self->client, "query-bytes", 512)) { library_set_status (self, _("Shorten the wallpaper search and try again.")); return; }
  self->library_serial++; self->library_loading = TRUE;
  g_ptr_array_set_size (self->library_loading_items, 0);
  g_free (self->library_model_query); self->library_model_query = library_query_key (self);
  library_request_page (self, "");
}

static gboolean
library_work_idle (gpointer data)
{
  NorviWorkflow *self = data; self->library_auto_source = 0;
  GtkWidget *page = g_hash_table_lookup (self->pages, "library");
  if (!page || !gtk_widget_get_mapped (page) || self->operation_pending || self->input_pending ||
      norvi_manager_client_busy (self->client) || !norvi_manager_client_has (self->client, "operations.v1")) return G_SOURCE_REMOVE;
  if (self->library_refresh_pending && !self->library_requested && norvi_manager_client_has (self->client, "wallpaper.library.v1")) {
    self->library_refresh_pending = FALSE; self->library_requested = TRUE; self->library_failed = FALSE;
    start_operation (self, "RefreshLibrary", g_variant_new ("()"), NULL, "library");
  } else if (self->library_thumbnails_pending && self->library && norvi_manager_client_has (self->client, "wallpaper.thumbnails.v1")) {
    self->library_thumbnails_pending = FALSE; library_load_thumbnails (NULL, self);
  }
  return G_SOURCE_REMOVE;
}

static void
queue_library_work (NorviWorkflow *self)
{
  GtkWidget *page = g_hash_table_lookup (self->pages, "library");
  if (!self->wallpaper || self->library_auto_source || !page || !gtk_widget_get_mapped (page) ||
      (!self->library_refresh_pending && !self->library_thumbnails_pending)) return;
  self->library_auto_source = g_idle_add_full (G_PRIORITY_DEFAULT_IDLE, library_work_idle,
                                              g_object_ref (self), g_object_unref);
}

static void
library_scroll_step (double value, gpointer data)
{
  NorviWorkflow *self = data;
  if (self->library_adjustment) gtk_adjustment_set_value (self->library_adjustment, value);
}

static void
library_glide_to (NorviWorkflow *self, double value)
{
  GtkAdjustment *adjustment = self->library_adjustment;
  GtkWidget *scroller = GTK_WIDGET (self->library_scroller);
  if (!adjustment || !scroller) return;
  if (!self->library_scroll) {
    AdwAnimationTarget *target = adw_callback_animation_target_new (library_scroll_step, self, NULL);
    self->library_scroll = adw_timed_animation_new (scroller, 0, 0, 220, target);
    adw_timed_animation_set_easing (ADW_TIMED_ANIMATION (self->library_scroll), ADW_EASE_OUT_CUBIC);
  }
  double end = CLAMP (value, gtk_adjustment_get_lower (adjustment),
                      gtk_adjustment_get_upper (adjustment) - gtk_adjustment_get_page_size (adjustment));
  self->library_scroll_target = end;
  adw_timed_animation_set_value_from (ADW_TIMED_ANIMATION (self->library_scroll), gtk_adjustment_get_value (adjustment));
  adw_timed_animation_set_value_to (ADW_TIMED_ANIMATION (self->library_scroll), end);
  adw_animation_play (self->library_scroll);
}

/* Mouse wheels move in coarse notches; glide each notch with a short ease-out
 * so browsing photos feels continuous. Touchpads keep GTK's kinetic scroll. */
static gboolean
library_wheel (GtkEventControllerScroll *controller, double dx, double dy, NorviWorkflow *self)
{
  (void) dx;
  GtkAdjustment *adjustment = self->library_adjustment;
  if (!adjustment || dy == 0 || gtk_event_controller_scroll_get_unit (controller) != GDK_SCROLL_UNIT_WHEEL) return FALSE;
  gboolean gliding = self->library_scroll && adw_animation_get_state (self->library_scroll) == ADW_ANIMATION_PLAYING;
  double step = MAX (48.0, gtk_adjustment_get_page_size (adjustment) / 8.0);
  library_glide_to (self, (gliding ? self->library_scroll_target : gtk_adjustment_get_value (adjustment)) + dy * step);
  return TRUE;
}

static void
library_mapped (GtkWidget *page, NorviWorkflow *self)
{
  (void) page;
  library_reveal_target (self);
  self->library_refresh_pending = TRUE; queue_library_work (self);
}

static void
library_search_changed (GtkSearchEntry *entry, NorviWorkflow *self)
{
  (void) entry; g_clear_pointer (&self->library_cursor, g_free); g_ptr_array_set_size (self->library_trail, 0); load_library_page (self, FALSE);
}

static void
library_options_changed (GtkDropDown *row, GParamSpec *pspec, NorviWorkflow *self)
{
  (void) row; (void) pspec; library_search_changed (NULL, self);
}

static void
library_show_current (GtkButton *button, NorviWorkflow *self)
{
  (void) button; Item *item = selected_item (self); if (!item || !*item->uri) return;
  g_free (self->library_target_uri); self->library_target_uri = g_strdup (item->uri);
  if (!library_reveal_target (self) && !self->library_loading) {
    g_clear_pointer (&self->library_target_uri, g_free);
    notify (self, _("The current wallpaper is not in this filtered library."));
  }
}

static void
library_random_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = norvi_manager_client_call_finish (NORVI_MANAGER_CLIENT (source), result, NULL, &error);
  g_autoptr(NorviWorkflow) self = request_get (request);
  if (!self || request->selection != self->selection_serial || g_strcmp0 (request->path, self->library)) return;
  if (!reply) { notify (self, error->message); return; }
  const char *id, *uri; g_variant_get (reply, "(&s&s)", &id, &uri);
  if (!*id || strlen (id) > 512 || strlen (uri) > 8192 || !g_str_has_prefix (uri, "file:")) { notify (self, _("The library returned an invalid random choice.")); return; }
  Item *item = selected_item (self); if (!item) return;
  g_free (item->draft_uri); item->draft_uri = g_strdup (uri); self->preview_serial++;
  g_signal_emit (self, signals[SECTION_REQUESTED], 0, "displays"); prepare_wallpaper_preview (self);
}

static void
library_choose_random (GtkButton *button, NorviWorkflow *self)
{
  (void) button; if (!self->library || !selected_item (self)) return;
  Request *request = request_new (self, "library-random"); request->path = g_strdup (self->library);
  norvi_manager_client_call (self->client, norvi_manager_client_root (self->client), norvi_manager_client_interface (self->client),
    "ChooseRandom", g_variant_new ("(os)", self->library, self->library_current_id ? self->library_current_id : ""), G_VARIANT_TYPE ("(ss)"), NULL, library_random_ready, request);
}

static void
library_folder_chosen (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GFile) folder = gtk_file_dialog_select_folder_finish (GTK_FILE_DIALOG (source), result, &error);
  g_autoptr(NorviWorkflow) self = request_get (request); if (!self) return;
  self->input_pending = FALSE;
  if (folder && g_file_is_native (folder)) {
    g_autofree char *uri = g_file_get_uri (folder);
    start_operation (self, "SetLibraryFolder", g_variant_new ("(st)", uri, request->revision), NULL, "library-folder");
  } else if (folder) notify (self, _("Choose a local wallpaper library folder."));
  else if (error && !g_error_matches (error, GTK_DIALOG_ERROR, GTK_DIALOG_ERROR_DISMISSED) && !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) notify (self, error->message);
  update_controls (self);
}

static void
library_choose_folder (GtkButton *button, NorviWorkflow *self)
{
  (void) button;
  g_autoptr(GtkFileDialog) dialog = gtk_file_dialog_new (); gtk_file_dialog_set_title (dialog, _("Choose wallpaper library folder"));
  GtkWidget *page = g_hash_table_lookup (self->pages, "library"); GtkRoot *root = gtk_widget_get_root (page);
  Request *request = request_new (self, "library-folder-dialog"); request->revision = self->configuration_latest_revision;
  self->input_pending = TRUE; update_controls (self);
  gtk_file_dialog_select_folder (dialog, GTK_IS_WINDOW (root) ? GTK_WINDOW (root) : NULL, self->input_cancellable, library_folder_chosen, request);
}

static void
library_thumbnail_items (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = norvi_manager_client_call_finish (NORVI_MANAGER_CLIENT (source), result, NULL, &error);
  g_autoptr(NorviWorkflow) self = request_get (request); if (!self) return;
  g_autoptr(GPtrArray) batch = g_steal_pointer (&self->library_op_batch);
  if (!reply) { notify (self, error->message); return; }
  g_autoptr(GVariant) entries = g_variant_get_child_value (reply, 0);
  if (g_variant_n_children (entries) <= 32) library_accept_thumbnails (self, batch, entries, self->library_op_serial);
  library_schedule_thumbnails (self);
}

/* Fallback for managers without direct thumbnails: one batched operation. */
static void
library_load_thumbnails (GtkButton *button, NorviWorkflow *self)
{
  (void) button; if (!self->library || self->library_op_batch) return;
  g_autoptr(GPtrArray) batch = library_take_wanted (self, MIN (norvi_manager_client_limit (self->client, "thumbnails", 32), 32u));
  if (!batch->len) return;
  GVariantBuilder ids; g_variant_builder_init (&ids, G_VARIANT_TYPE_STRING_ARRAY);
  for (guint i = 0; i < batch->len; i++) g_variant_builder_add (&ids, "s", ((NorviLibraryPhoto *) g_ptr_array_index (batch, i))->id);
  self->library_op_batch = g_steal_pointer (&batch); self->library_op_serial = self->library_model_serial;
  start_operation (self, "PrepareThumbnails", g_variant_new ("(o@asuu)", self->library, g_variant_builder_end (&ids),
                                LIBRARY_THUMB_WIDTH, LIBRARY_THUMB_HEIGHT), NULL, "library-thumbnails");
}

static void
library_properties_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = norvi_manager_client_call_finish (NORVI_MANAGER_CLIENT (source), result, NULL, &error);
  g_autoptr(NorviWorkflow) self = request_get (request); if (!self || g_strcmp0 (request->path, self->library)) return;
  if (!reply) { load_library_page (self, FALSE); return; }
  g_autoptr(GVariant) props = g_variant_get_child_value (reply, 0);
  g_autoptr(GVariant) warnings = g_variant_lookup_value (props, "Warnings", G_VARIANT_TYPE ("a(ss)"));
  gboolean truncated; guint total; guint64 revision; const char *folder;
  if (g_variant_n_children (props) > 8 || g_variant_get_size (props) > 262144 || !warnings || g_variant_n_children (warnings) > 64 ||
      !g_variant_lookup (props, "Revision", "t", &revision) || !get_string (props, "FolderUri", &folder, 8192) ||
      !g_variant_lookup (props, "Truncated", "b", &truncated) || !g_variant_lookup (props, "Total", "u", &total)) {
    load_library_page (self, FALSE); return;
  }
  /* Revisiting Library refreshes the scan; an unchanged library keeps its grid,
   * scroll position and painted thumbnails. */
  g_autofree char *query = library_query_key (self);
  if (revision != self->library_revision || !library_count (self) || g_strcmp0 (query, self->library_model_query)) load_library_page (self, FALSE);
  self->library_revision = revision;
  g_autoptr(GString) text = g_string_new (truncated ? _("The scan reached its limit. Some images are not listed.") : "");
  GVariantIter iter; const char *code, *message; g_variant_iter_init (&iter, warnings);
  while (g_variant_iter_next (&iter, "(&s&s)", &code, &message)) {
    if (strlen (code) > 64 || strlen (message) > 4096) { gtk_label_set_text (self->library_diagnostics, _("The library returned invalid scan warnings.")); return; }
    if (text->len) g_string_append_c (text, '\n');
    g_string_append (text, message);
  }
  gtk_label_set_text (self->library_diagnostics, text->str);
  gtk_widget_set_visible (GTK_WIDGET (self->library_diagnostics), text->len > 0);
}

static void
operation_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(NorviOperationResult) receipt = norvi_manager_client_operation_finish (NORVI_MANAGER_CLIENT (source), result, &error);
  g_autoptr(NorviWorkflow) self = request_get (request);
  if (!self) return;
  self->operation_pending = FALSE; self->quiet_operation = FALSE;
  if (g_str_equal (request->kind, "library")) self->library_requested = FALSE;
  g_free (self->last_operation); g_free (self->last_code);
  self->last_operation = g_strdup (receipt ? receipt->state : "unknown");
  self->last_code = g_strdup (receipt ? receipt->code : "transport-error");
  if (!receipt) {
    if (g_str_equal (request->kind, "library") || g_str_equal (request->kind, "library-thumbnails")) self->library_failed = TRUE;
    notify (self, error->message); update_controls (self); return;
  }
  gboolean read_batch = g_str_equal (request->kind, "library") || g_str_equal (request->kind, "library-thumbnails");
  gboolean success = g_str_equal (receipt->state, "succeeded") && (!receipt->partial || read_batch);
  if (!success) {
    if (read_batch) self->library_failed = TRUE;
    gboolean preparation = g_str_equal (request->kind, "icon-prepare") || g_str_equal (request->kind, "wall-preview") || read_batch;
    if (!preparation && (g_str_equal (receipt->state, "interrupted") || g_str_equal (receipt->code, "outcome-unknown")))
      notify (self, _("The action was interrupted and may have changed the desktop. Further changes are blocked until its outcome is known."));
    else if (self->wallpaper && g_str_equal (receipt->code, "missing-assignment"))
      notify (self, _("Some displays do not have wallpaper assignments yet. Choose a library folder and use Next wallpaper to initialize the arrangement, then apply your choice."));
    else notify (self, *receipt->message ? receipt->message : receipt->partial ? _("The action completed with partial results. Review the current state.") : _("The action did not complete successfully."));
    if (g_str_equal (request->kind, "wall-preview")) {
      self->wallpaper_preview_pending = FALSE;
      gtk_label_set_text (self->picture_status, _("Preview unavailable. Choose another image or try again."));
    }
    update_controls (self);
    if (!preparation) { refresh_catalog (self); if (self->wallpaper) refresh_configuration (self); }
    return;
  }
  notify (self, "");
  if (g_str_equal (request->kind, "icon-prepare")) {
    if (request->selection != self->selection_serial) { update_controls (self); return; }
    if (g_strcmp0 (receipt->result_interface, ICON_PREPARED) || g_str_equal (receipt->result, "/")) {
      notify (self, _("The service completed preparation without a supported artwork result.")); update_controls (self); return;
    }
    Request *detail = request_new (self, "prepared-detail"); detail->path = g_strdup (receipt->result); detail->revision = request->revision; request_hold (detail, self, receipt->result);
    norvi_manager_client_call (self->client, receipt->result, PROPERTIES, "GetAll", g_variant_new ("(s)", ICON_PREPARED),
                               G_VARIANT_TYPE ("(a{sv})"), NULL, prepared_properties_ready, detail);
  } else if (g_str_equal (request->kind, "wall-preview")) {
    if (request->selection == self->selection_serial && request->preview == self->preview_serial) {
      if (g_strcmp0 (receipt->result_interface, "tech.norvi.SettingsAsset1") || g_str_equal (receipt->result, "/")) {
        self->wallpaper_preview_pending = FALSE;
        notify (self, _("The service did not return a supported wallpaper preview."));
      }
      else show_asset (self, receipt->result);
    } else { self->wallpaper_preview_pending = FALSE; prepare_wallpaper_preview (self); }
  } else if (g_str_equal (request->kind, "library-thumbnails")) {
    if (g_strcmp0 (receipt->result_interface, "tech.norvi.SettingsAssetCollection1") || g_str_equal (receipt->result, "/")) notify (self, _("The service returned no thumbnail collection."));
    else if (request->index == self->library_serial) {
      Request *items = request_new (self, "thumbnail-items"); items->index = request->index; request_hold (items, self, receipt->result);
      norvi_manager_client_call (self->client, receipt->result, "tech.norvi.SettingsAssetCollection1", "GetItems", NULL, G_VARIANT_TYPE ("(a(soss))"), NULL, library_thumbnail_items, items);
    }
  } else if (g_str_equal (request->kind, "library")) {
    if (g_strcmp0 (receipt->result_interface, WALL_LIBRARY) || g_str_equal (receipt->result, "/")) notify (self, _("The service did not return a supported image library."));
    else { lease_add (self, "library-next", receipt->result); lease_replace (self, "library", "library-next");
      g_free (self->library); self->library = g_strdup (receipt->result);
      g_clear_pointer (&self->library_cursor, g_free); g_clear_pointer (&self->library_current_id, g_free); g_ptr_array_set_size (self->library_trail, 0);
      Request *properties = request_new (self, "library-properties"); properties->path = g_strdup (self->library);
      norvi_manager_client_call (self->client, self->library, PROPERTIES, "GetAll", g_variant_new ("(s)", WALL_LIBRARY), G_VARIANT_TYPE ("(a{sv})"), NULL, library_properties_ready, properties); }
  } else {
    if (g_str_equal (request->kind, "wall-apply")) for (guint i = 0; i < self->items->len; i++) {
      Item *item = g_ptr_array_index (self->items, i);
      if (!g_strcmp0 (item->id, request->target)) { g_free (item->last_apply); item->last_apply = g_strdup (receipt->request_id); }
    }
    if (!g_str_equal (request->kind, "next")) notify_saved (self, receipt->message);
    if (!self->wallpaper && (g_str_equal (request->kind, "icon-apply") || g_str_equal (request->kind, "icon-restore") || g_str_equal (request->kind, "icon-recovery"))) reset_prepared (self);
    if (self->wallpaper && g_str_equal (request->kind, "rotation")) self->rotation_dirty = FALSE;
    refresh_catalog (self); if (self->wallpaper) refresh_configuration (self);
    else if (g_str_equal (request->kind, "icon-favorite")) refresh_icon_extras (self, "library");
    if (g_str_equal (request->kind, "library-folder")) {
      self->library_requested = TRUE; self->library_refresh_pending = FALSE;
      start_operation (self, "RefreshLibrary", g_variant_new ("()"), NULL, "library");
    }
  }
  if (self->wallpaper && !norvi_manager_client_busy (self->client) && !self->wallpaper_preview_pending) {
    Item *item = selected_item (self);
    g_autofree char *key = item ? wallpaper_preview_key (self, item) : NULL;
    if (item && *item->draft_uri && key && g_strcmp0 (key, self->wallpaper_preview_key)) prepare_wallpaper_preview (self);
  }
  update_controls (self);
}

static void
start_operation (NorviWorkflow *self, const char *method, GVariant *arguments,
                  GUnixFDList *fds, const char *kind)
{
  static const struct { const char *method, *capability; } methods[] = {
    {"Apply", "wallpaper.apply.v1"}, {"Next", "wallpaper.next.v1"}, {"Undo", "wallpaper.undo.v1"},
    {"PreparePreview", "wallpaper.preview.v1"}, {"RefreshLibrary", "wallpaper.library.v1"},
    {"SetLibraryFolder", "wallpaper.configuration.v1"}, {"PrepareThumbnails", "wallpaper.thumbnails.v1"},
    {"SetPinned", "wallpaper.pin.v1"}, {"SetRotation", "wallpaper.rotation.v1"}, {"NameDisplay", "wallpaper.identity.v1"},
    {"PrepareArtwork", "icons.prepare.v1"}, {"ApplyArtwork", "icons.apply.v1"}, {"RecoverIcon", "icons.restore.v1"},
    {"SetLauncherPolicy", "icons.policy.v1"}, {"SetFavorite", "icons.favorites.v1"}, {"Refresh", "icons.catalog.v1"}
    ,{"PrepareStoredArtwork", "icons.prepare.v1"}
  };
  const char *capability = NULL;
  for (guint i = 0; i < G_N_ELEMENTS (methods); i++) if (g_str_equal (method, methods[i].method)) capability = methods[i].capability;
  if (g_str_equal (method, "RecoverIcon") && !g_str_equal (kind, "icon-restore")) capability = "icons.recovery.v1";
  if (!capability || !norvi_manager_client_has (self->client, capability) || !norvi_manager_client_has (self->client, "operations.v1") ||
      norvi_manager_client_busy (self->client)) {
    g_variant_unref (g_variant_ref_sink (arguments)); notify (self, _("This action is unavailable while the service is updating or busy.")); return;
  }
  g_free (self->last_operation); self->last_operation = g_strdup ("pending");
  g_clear_pointer (&self->last_code, g_free);
  self->operation_pending = TRUE;
  /* Background reads must not push the page around with a progress row. */
  self->quiet_operation = g_str_equal (kind, "library-thumbnails") || g_str_equal (kind, "library") || g_str_equal (kind, "wall-preview");
  if (g_str_equal (kind, "icon-prepare")) {
    reset_prepared (self); self->image_loaded = FALSE;
    gtk_picture_set_paintable (self->picture, NULL);
    gtk_label_set_text (self->picture_status, _("Preparing icon preview…"));
    gtk_widget_set_visible (GTK_WIDGET (self->picture_status), TRUE);
  }
  Request *request = request_new (self, kind); request->index = self->library_serial;
  if (g_str_equal (kind, "icon-prepare")) request->revision = self->preparation_revision;
  norvi_manager_client_operation (self->client, method, arguments, fds, operation_ready, request);
  update_controls (self);
}

static void
prepare_wallpaper_preview (NorviWorkflow *self)
{
  Item *item = selected_item (self);
  if (!item || !self->model_ready || !self->topology || !*item->draft_uri ||
      !norvi_manager_client_has (self->client, "wallpaper.preview.v1") ||
      !norvi_manager_client_has (self->client, "assets.fd.v1") ||
      !norvi_manager_client_has (self->client, "operations.v1") || norvi_manager_client_busy (self->client)) return;
  self->preview_serial++; self->image_loaded = FALSE;
  self->wallpaper_preview_pending = TRUE;
  g_free (self->wallpaper_preview_key); self->wallpaper_preview_key = wallpaper_preview_key (self, item);
  g_clear_object (&self->wallpaper_preview_texture);
  if (g_strcmp0 (item->draft_uri, item->uri) || g_strcmp0 (item->draft_mode, item->mode))
    picture_status_show_delayed (self, _("Preparing wallpaper preview…"), 350);
  guint width, height; display_preview_size (item->width, item->height, &width, &height);
  start_operation (self, "PreparePreview", g_variant_new ("(ssssuu)", item->id, item->draft_uri, item->draft_mode,
                    self->topology, width, height), NULL, "wall-preview");
}

static void
preview_clicked (GtkButton *button, NorviWorkflow *self)
{
  (void) button; prepare_wallpaper_preview (self);
}

static void
apply_clicked (GtkButton *button, NorviWorkflow *self)
{
  (void) button; Item *item = selected_item (self); if (!item) return;
  if (self->wallpaper) start_operation (self, "Apply", g_variant_new ("(ssssss)", item->id, item->draft_uri, item->draft_mode,
                                      item->uri, item->mode, self->topology), NULL, "wall-apply");
  else if (self->prepared && self->detail_ready)
    start_operation (self, "ApplyArtwork", g_variant_new ("(sobt)", item->id, self->prepared,
                      self->policy_offered && adw_switch_row_get_active (self->protect), self->prepared_revision), NULL, "icon-apply");
}

static void
restore_clicked (GtkButton *button, NorviWorkflow *self)
{
  (void) button; Item *item = selected_item (self); if (!item || !self->detail_ready) return;
  start_operation (self, "RecoverIcon", g_variant_new ("(sst)", item->id, "restore", self->detail_revision), NULL, "icon-restore");
}

static void
recovery_confirmed (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data;
  const char *response = adw_alert_dialog_choose_finish (ADW_ALERT_DIALOG (source), result);
  g_autoptr(NorviWorkflow) self = request_get (request);
  if (!self || request->selection != self->selection_serial) return;
  self->input_pending = FALSE;
  if (g_str_equal (response, "confirm")) {
    if (g_str_equal (request->kind, "policy"))
      start_operation (self, "SetLauncherPolicy", g_variant_new ("(ssbt)", request->target, request->path, request->choice, request->revision), NULL, "icon-policy");
    else start_operation (self, "RecoverIcon", g_variant_new ("(sst)", request->target, request->kind, request->revision), NULL, "icon-recovery");
  }
  update_controls (self);
}

static void
confirm_application_action (NorviWorkflow *self, const char *action, gboolean choice)
{
  Item *item = selected_item (self);
  if (!item || !self->detail_ready || !self->application_actions || !g_strv_contains ((const char * const *) self->application_actions, action)) return;
  const char *verb = g_str_equal (action, "repair") ? _("Repair icon") : g_str_equal (action, "adopt") ? _("Keep external customization") :
                     g_str_equal (action, "forget") ? _("Forget saved icon") : choice ? _("Enable icon protection") : _("Disable icon protection");
  g_autofree char *heading = g_strdup_printf (_("%s for %s?"), verb, item->name);
  const char *body = g_str_equal (action, "repair") ? _("Repair this application's managed launcher using its saved artwork. The service will recheck its current ownership and identity before changing it.") :
                     g_str_equal (action, "adopt") ? _("Keep this application’s current launcher unchanged and stop managing its override. Saved artwork stays available if the launcher still uses it.") :
                     g_str_equal (action, "forget") ? _("Forget this uninstalled application’s saved icon and management record. The service refuses this action while an installed or protected launcher is present.") :
                     _("Change the offered Telegram desktop integration policy for this application. The service will recheck the application before making this change.");
  AdwAlertDialog *dialog = ADW_ALERT_DIALOG (adw_alert_dialog_new (heading, body));
  adw_alert_dialog_add_responses (dialog, "cancel", _("Cancel"), "confirm", verb, NULL);
  adw_alert_dialog_set_close_response (dialog, "cancel");
  adw_alert_dialog_set_response_appearance (dialog, "confirm", g_str_equal (action, "forget") ? ADW_RESPONSE_DESTRUCTIVE : ADW_RESPONSE_SUGGESTED);
  Request *request = request_new (self, action); request->revision = self->detail_revision; request->choice = choice;
  request->path = g_strdup (self->policy_id);
  self->input_pending = TRUE; update_controls (self);
  GtkWidget *page = g_hash_table_lookup (self->pages, "applications");
  g_weak_ref_set (&self->recovery_dialog, dialog);
  adw_alert_dialog_choose (dialog, page, self->input_cancellable, recovery_confirmed, request);
}

static void
recovery_clicked (GtkButton *button, NorviWorkflow *self)
{
  confirm_application_action (self, g_object_get_data (G_OBJECT (button), "recovery-action"), FALSE);
}

static void
policy_changed (AdwSwitchRow *row, GParamSpec *pspec, NorviWorkflow *self)
{
  (void) pspec; if (self->updating) return;
  gboolean requested = adw_switch_row_get_active (row);
  self->updating = TRUE; adw_switch_row_set_active (row, self->policy_enabled); self->updating = FALSE;
  confirm_application_action (self, "policy", requested);
}

static void
discard_clicked (GtkButton *button, NorviWorkflow *self)
{
  (void) button; Item *item = selected_item (self); if (!item) return;
  if (self->wallpaper) {
    g_free (item->draft_uri); item->draft_uri = g_strdup (item->uri);
    g_free (item->draft_mode); item->draft_mode = g_strdup (item->mode);
    load_selected (self); notify (self, _("Pending display changes discarded."));
  } else { reset_prepared (self); load_selected (self); notify (self, _("Prepared icon choice discarded.")); }
}

static void
undo_clicked (GtkButton *button, NorviWorkflow *self)
{
  (void) button; Item *item = selected_item (self);
  if (item && item->last_apply) start_operation (self, "Undo", g_variant_new ("(ss)", item->last_apply, self->topology), NULL, "wall-undo");
}

static void
rotation_save_clicked (GtkButton *button, NorviWorkflow *self)
{
  (void) button;
  start_operation (self, "SetRotation", g_variant_new ("(busbbt)", adw_switch_row_get_active (self->rotation_enabled),
                    (guint) adw_spin_row_get_value (self->rotation_interval),
                    adw_combo_row_get_selected (self->rotation_order) ? "sequential" : "random",
                    adw_switch_row_get_active (self->rotation_sync), adw_switch_row_get_active (self->rotation_reset),
                    self->configuration_revision), NULL, "rotation");
}

static void
rotation_draft_changed (GObject *widget, GParamSpec *pspec, NorviWorkflow *self)
{
  (void) widget; (void) pspec;
  if (!self->updating && self->config_ready) { self->rotation_dirty = TRUE; update_controls (self); }
}

static void
rotation_discard_clicked (GtkButton *button, NorviWorkflow *self)
{
  (void) button; self->rotation_dirty = FALSE; refresh_configuration (self);
}

static void
rotation_toggle_clicked (GtkButton *button, NorviWorkflow *self)
{
  (void) button; if (!self->configuration_properties || self->rotation_dirty) return;
  guint interval; const char *order; gboolean sync, reset;
  if (!g_variant_lookup (self->configuration_properties, "IntervalMinutes", "u", &interval) ||
      !g_variant_lookup (self->configuration_properties, "Selection", "&s", &order) ||
      !g_variant_lookup (self->configuration_properties, "Synchronize", "b", &sync) ||
      !g_variant_lookup (self->configuration_properties, "ResetAfterNext", "b", &reset)) return;
  start_operation (self, "SetRotation", g_variant_new ("(busbbt)", !self->rotation_current_enabled, interval, order, sync, reset, self->configuration_latest_revision), NULL, "rotation-toggle");
}

static void
rotation_next_clicked (GtkButton *button, NorviWorkflow *self)
{
  (void) button;
  start_operation (self, "Next", g_variant_new ("(b)", self->config_ready && self->rotation_current_reset), NULL, "next");
}

static void
library_refresh_clicked (GtkButton *button, NorviWorkflow *self)
{
  (void) button;
  if (self->operation_pending || norvi_manager_client_busy (self->client)) return;
  self->library_requested = TRUE; self->library_refresh_pending = FALSE; self->library_failed = FALSE;
  start_operation (self, "RefreshLibrary", g_variant_new ("()"), NULL, "library");
}

static void
source_staged (GObject *source, GAsyncResult *result, gpointer data)
{
  (void) source; g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GUnixFDList) fds = norvi_source_stage_stream_finish (result, &error);
  g_autoptr(NorviWorkflow) self = request_get (request);
  if (!self || request->selection != self->selection_serial) return;
  self->input_pending = FALSE;
  if (!fds) {
    if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) notify (self, error->message);
    update_controls (self); return;
  }
  self->preparation_revision = request->revision;
  start_operation (self, "PrepareArtwork", g_variant_new ("(hs)", 0, request->path ? request->path : "image"), fds, "icon-prepare");
}

static void
source_opened (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GFileInputStream) stream = g_file_read_finish (G_FILE (source), result, &error);
  g_autoptr(NorviWorkflow) self = request_get (request);
  if (!self || request->selection != self->selection_serial) return;
  if (!stream) { self->input_pending = FALSE; notify (self, error->message); update_controls (self); return; }
  g_autofree char *name = g_file_get_basename (G_FILE (source));
  Request *staged = request_new (self, "source-staged"); staged->revision = request->revision; staged->path = g_strdup (name ? name : "image");
  norvi_source_stage_stream (G_INPUT_STREAM (stream), norvi_manager_client_limit (self->client, "image-source-bytes", 64u * 1024u * 1024u),
                             self->input_cancellable, source_staged, staged);
}

static void
choose_source (NorviWorkflow *self, GFile *file, guint64 revision)
{
  if (!selected_item (self) || !g_file_is_native (file)) { notify (self, _("Select an item and choose a local image file.")); return; }
  if (self->wallpaper) {
    self->input_pending = FALSE;
    Item *item = selected_item (self); g_free (item->draft_uri); item->draft_uri = g_file_get_uri (file);
    self->image_loaded = FALSE; update_controls (self); prepare_wallpaper_preview (self);
  } else {
    self->input_pending = TRUE; update_controls (self);
    Request *request = request_new (self, "source-file"); request->revision = revision;
    g_file_read_async (file, G_PRIORITY_DEFAULT, self->input_cancellable, source_opened, request);
  }
}

static void
file_chosen (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GFile) file = gtk_file_dialog_open_finish (GTK_FILE_DIALOG (source), result, &error);
  g_autoptr(NorviWorkflow) self = request_get (request);
  if (!self || request->selection != self->selection_serial) return;
  self->input_pending = FALSE;
  if (file) choose_source (self, file, request->revision);
  else if (!g_error_matches (error, GTK_DIALOG_ERROR, GTK_DIALOG_ERROR_DISMISSED) &&
           !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) notify (self, error->message);
  update_controls (self);
}

static void
choose_clicked (GtkButton *button, NorviWorkflow *self)
{
  GtkWidget *popover = button ? gtk_widget_get_ancestor (GTK_WIDGET (button), GTK_TYPE_POPOVER) : NULL;
  if (popover) gtk_popover_popdown (GTK_POPOVER (popover));
  if (self->wallpaper) {
    /* Wallpapers come from the library: open it at this display's image. */
    Item *item = selected_item (self);
    g_free (self->library_target_uri); self->library_target_uri = item && *item->uri ? g_strdup (item->uri) : NULL;
    g_signal_emit (self, signals[SECTION_REQUESTED], 0, "library");
    return; /* opening Library reloads it; the page load reveals the target */
  }
  g_autoptr(GtkFileDialog) dialog = gtk_file_dialog_new ();
  gtk_file_dialog_set_title (dialog, self->wallpaper ? _("Choose a wallpaper") : _("Choose an application icon"));
  GtkWidget *page = g_hash_table_lookup (self->pages, self->wallpaper ? "displays" : "applications");
  GtkRoot *root = gtk_widget_get_root (page);
  self->input_pending = TRUE; update_controls (self);
  gtk_file_dialog_open (dialog, GTK_IS_WINDOW (root) ? GTK_WINDOW (root) : NULL, NULL, file_chosen, request_new (self, "file-chooser"));
}

static void
clipboard_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL; const char *mime = NULL;
  g_autoptr(GInputStream) stream = gdk_clipboard_read_finish (GDK_CLIPBOARD (source), result, &mime, &error);
  g_autoptr(NorviWorkflow) self = request_get (request);
  if (!self || request->selection != self->selection_serial) return;
  if (!stream) { self->input_pending = FALSE; notify (self, _("The clipboard does not contain a supported image. Copy an image or choose a local file.")); update_controls (self); return; }
  Request *staged = request_new (self, "clipboard-staged"); staged->revision = request->revision;
  staged->path = g_strdup (!g_strcmp0 (mime, "image/jpeg") ? "Clipboard.jpg" : !g_strcmp0 (mime, "image/webp") ? "Clipboard.webp" : "Clipboard.png");
  norvi_source_stage_stream (stream, norvi_manager_client_limit (self->client, "image-source-bytes", 64u * 1024u * 1024u),
                             self->input_cancellable, source_staged, staged);
}

static void
paste_clicked (GtkButton *button, NorviWorkflow *self)
{
  GtkWidget *popover = gtk_widget_get_ancestor (GTK_WIDGET (button), GTK_TYPE_POPOVER);
  if (popover) gtk_popover_popdown (GTK_POPOVER (popover));
  static const char *mimes[] = {"image/png","image/jpeg","image/webp",NULL};
  self->input_pending = TRUE; update_controls (self);
  gdk_clipboard_read_async (gtk_widget_get_clipboard (GTK_WIDGET (button)), mimes, G_PRIORITY_DEFAULT,
                            self->input_cancellable, clipboard_ready, request_new (self, "clipboard"));
}

static gboolean
image_dropped (GtkDropTarget *target, const GValue *value, double x, double y, NorviWorkflow *self)
{
  (void) target; (void) x; (void) y;
  if (!gtk_widget_get_sensitive (GTK_WIDGET (self->choose))) return FALSE;
  GdkFileList *list = g_value_get_boxed (value); GSList *files = gdk_file_list_get_files (list);
  if (!files || files->next) { notify (self, _("Drop one image at a time for the selected item.")); return FALSE; }
  choose_source (self, G_FILE (files->data), self->detail_revision); return TRUE;
}

static void
refresh_clicked (GtkButton *button, NorviWorkflow *self)
{
  (void) button; norvi_manager_client_retry_recovery (self->client);
  if (self->wallpaper) self->library_refresh_pending = TRUE;
  refresh_catalog (self); if (self->wallpaper) refresh_configuration (self);
}

static void
sensitive (gpointer widget, gboolean enabled)
{
  if (widget) gtk_widget_set_sensitive (GTK_WIDGET (widget), enabled);
}

static void
update_controls (NorviWorkflow *self)
{
  gboolean idle = !norvi_manager_client_busy (self->client) && !self->operation_pending && !self->input_pending;
  gboolean catalog = norvi_manager_client_has (self->client, self->wallpaper ? "wallpaper.displays.v1" : "icons.catalog.v1");
  Item *item = selected_item (self);
  gboolean selected = catalog && self->model_ready && item && idle;
  gboolean operations = norvi_manager_client_has (self->client, "operations.v1");
  if (self->recovery_retry) {
    const char *recovery = norvi_manager_client_recovery_message (self->client);
    gtk_button_set_label (self->recovery_retry, recovery && *recovery ? _("Check action status") : _("Try again"));
    gtk_widget_set_visible (GTK_WIDGET (self->recovery_retry), (recovery && *recovery) || self->catalog_failed);
    sensitive (self->recovery_retry, !self->input_pending);
  }
  sensitive (self->search, catalog || (!self->wallpaper && norvi_live_ui_mode () && !self->catalog_failed));
  sensitive (self->filter, catalog);
  sensitive (self->show_hidden, catalog); sensitive (self->dock_only, catalog && norvi_manager_client_has (self->client, "icons.dock.v1"));
  if (self->dock_only) gtk_widget_set_visible (GTK_WIDGET (self->dock_only), norvi_manager_client_has (self->client, "icons.dock.v1"));
  sensitive (self->previous, catalog && self->cursor_trail->len && idle);
  sensitive (self->next, catalog && self->next_cursor && *self->next_cursor && idle);
  if (self->wallpaper) {
    gboolean changed = item && (g_strcmp0 (item->draft_uri, item->uri) || g_strcmp0 (item->draft_mode, item->mode));
    sensitive (self->choose, selected && operations && norvi_manager_client_has (self->client, "wallpaper.preview.v1"));
    sensitive (self->mode, selected && operations && norvi_manager_client_has (self->client, "wallpaper.preview.v1"));
    sensitive (self->preview_button, selected && operations && norvi_manager_client_has (self->client, "wallpaper.preview.v1"));
    if (self->preview_button) gtk_widget_set_visible (GTK_WIDGET (self->preview_button),
      item && *item->draft_uri && idle && !self->image_loaded && !self->wallpaper_preview_pending);
    sensitive (self->apply, selected && operations && changed && self->image_loaded && !self->revalidating && norvi_manager_client_has (self->client, "wallpaper.apply.v1"));
    sensitive (self->discard, item && changed && idle);
    if (self->apply) gtk_widget_set_visible (GTK_WIDGET (self->apply), changed);
    if (self->discard) gtk_widget_set_visible (GTK_WIDGET (self->discard), changed);
    sensitive (self->pin, selected && operations && norvi_manager_client_has (self->client, "wallpaper.pin.v1"));
    sensitive (self->undo, selected && operations && item->last_apply && norvi_manager_client_has (self->client, "wallpaper.undo.v1"));
    if (self->undo) gtk_widget_set_visible (GTK_WIDGET (self->undo), item && item->last_apply && *item->last_apply &&
                                           norvi_manager_client_has (self->client, "wallpaper.undo.v1"));
    gboolean rotation = idle && self->config_ready && operations && norvi_manager_client_has (self->client, "wallpaper.rotation.v1");
    sensitive (self->rotation_enabled, rotation); sensitive (self->rotation_interval, rotation);
    sensitive (self->rotation_order, rotation); sensitive (self->rotation_sync, rotation); sensitive (self->rotation_reset, rotation);
    sensitive (self->rotation_save, rotation && self->rotation_dirty);
    sensitive (self->rotation_discard, idle && self->rotation_dirty);
    sensitive (self->rotation_toggle, rotation && !self->rotation_dirty);
    sensitive (self->rotation_next, idle && self->config_ready && operations && norvi_manager_client_has (self->client, "wallpaper.next.v1"));
    sensitive (self->library_refresh, idle && operations && norvi_manager_client_has (self->client, "wallpaper.library.v1"));
    if (self->library_refresh) gtk_widget_set_visible (GTK_WIDGET (self->library_refresh), self->library_failed);
    if (self->rotation_options && self->rotation_enabled)
      gtk_widget_set_visible (self->rotation_options, adw_switch_row_get_active (self->rotation_enabled));
    if (self->rotation_actions) gtk_widget_set_visible (self->rotation_actions, self->rotation_dirty);
    sensitive (self->library_search, self->library && idle);
    sensitive (self->library_sort, self->library && idle); sensitive (self->library_kind, self->library && idle);
    sensitive (self->library_current, self->library && selected && item && *item->uri);
    sensitive (self->library_random, self->library && selected && operations && norvi_manager_client_has (self->client, "wallpaper.preview.v1"));
    sensitive (self->library_folder, idle && self->config_ready && operations && norvi_manager_client_has (self->client, "wallpaper.configuration.v1"));
    /* Stays live while thumbnails stream in; a choice made during other work
     * is previewed as soon as the service is idle (see operation_ready). */
    sensitive (self->library_grid, self->library && self->model_ready && item);
  } else {
    gboolean shown = selected && self->detail_ready && self->application_actions;
    gboolean application = shown && !self->revalidating && !self->detail_stale;
    sensitive (self->choose, application && operations && g_strv_contains ((const char * const *) self->application_actions, "apply") &&
               norvi_manager_client_has (self->client, "icons.prepare.v1") && norvi_manager_client_has (self->client, "assets.fd.v1"));
    sensitive (self->paste, self->choose && gtk_widget_get_sensitive (GTK_WIDGET (self->choose)));
    sensitive (self->icon_menu, selected);
    sensitive (self->icon_browse, selected && (norvi_manager_client_has (self->client, "icons.theme.read.v1") || norvi_manager_client_has (self->client, "icons.library.read.v1")));
    sensitive (self->icon_history, selected && norvi_manager_client_has (self->client, "icons.history.read.v1"));
    sensitive (self->apply, application && operations && self->prepared && !g_strcmp0 (self->prepared_app, self->selected) && self->image_loaded && self->prepared_preview_loaded &&
               g_strv_contains ((const char * const *) self->application_actions, "apply") && norvi_manager_client_has (self->client, "icons.apply.v1"));
    sensitive (self->discard, self->prepared && idle);
    sensitive (self->restore, application && operations && g_strv_contains ((const char * const *) self->application_actions, "restore") &&
               norvi_manager_client_has (self->client, "icons.restore.v1"));
    sensitive (self->draft_preview, self->prepared && idle && norvi_manager_client_has (self->client, "assets.fd.v1"));
    sensitive (self->preview_size, self->prepared && idle); sensitive (self->preview_background, self->prepared && idle);
    sensitive (self->protect, application && self->policy_offered && idle);
    sensitive (self->policy, application && self->policy_offered && operations && norvi_manager_client_has (self->client, "icons.policy.v1") && g_strv_contains ((const char * const *) self->application_actions, "policy"));
    GtkButton *recovery[] = {self->repair, self->adopt, self->forget};
    const char *recovery_actions[] = {"repair","adopt","forget"};
    for (guint i = 0; i < 3; i++) sensitive (recovery[i], application && operations && norvi_manager_client_has (self->client, "icons.recovery.v1") && g_strv_contains ((const char * const *) self->application_actions, recovery_actions[i]));
    if (self->repair_row) gtk_widget_set_visible (self->repair_row, shown && norvi_manager_client_has (self->client, "icons.recovery.v1") &&
                                                  g_strv_contains ((const char * const *) self->application_actions, "repair"));
    if (self->icon_detail) {
      gboolean chosen = selected_item (self) != NULL;
      gtk_widget_set_visible (self->icon_detail, chosen); gtk_widget_set_visible (self->icon_empty, !chosen);
    }
    gboolean library = norvi_manager_client_has (self->client, "icons.library.read.v1");
    gboolean theme = norvi_manager_client_has (self->client, "icons.theme.read.v1");
    sensitive (self->artwork_kind, library || theme); sensitive (self->artwork_search, library || theme);
    sensitive (self->artwork_grid, library || theme);
    sensitive (self->history_refresh, self->selected && idle && norvi_manager_client_has (self->client, "icons.history.read.v1"));
    sensitive (self->history_list, application && idle && operations && norvi_manager_client_has (self->client, "icons.prepare.v1"));
  }
  queue_library_work (self);
}

static void
append_feedback (NorviWorkflow *self, GtkBox *page)
{
  /* Results are shown as toasts by the panel; no per-page status text. */
  (void) self; (void) page;
}

static void
icon_menu_section (GtkButton *button, NorviWorkflow *self)
{
  GtkWidget *popover = gtk_widget_get_ancestor (GTK_WIDGET (button), GTK_TYPE_POPOVER);
  if (popover) gtk_popover_popdown (GTK_POPOVER (popover));
  const char *section = g_object_get_data (G_OBJECT (button), "section-id");
  if (section) g_signal_emit (self, signals[SECTION_REQUESTED], 0, section);
}

static GtkWidget *
primary_page_new (NorviWorkflow *self)
{
  GtkWidget *page = gtk_box_new (GTK_ORIENTATION_VERTICAL, 16);
  GtkWidget *tools = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  if (!self->wallpaper) {
    self->search = GTK_SEARCH_ENTRY (gtk_search_entry_new ());
    g_object_set (self->search, "placeholder-text", _("Search applications"), NULL);
    gtk_accessible_update_property (GTK_ACCESSIBLE (self->search), GTK_ACCESSIBLE_PROPERTY_LABEL, _("Search applications"), -1);
    gtk_widget_set_hexpand (GTK_WIDGET (self->search), TRUE);
    g_signal_connect_object (self->search, "search-changed", G_CALLBACK (search_changed), self, 0);
    g_signal_connect_object (self->search, "activate", G_CALLBACK (search_activated), self, 0);
    g_signal_connect_object (self->search, "stop-search", G_CALLBACK (search_stopped), self, 0);
    GtkEventController *keys = gtk_event_controller_key_new ();
    g_signal_connect_object (keys, "key-pressed", G_CALLBACK (search_key_pressed), self, 0);
    gtk_widget_add_controller (GTK_WIDGET (self->search), keys);
    GtkEventController *focus = gtk_event_controller_focus_new ();
    g_signal_connect_object (focus, "leave", G_CALLBACK (search_focus_left), self, 0);
    g_signal_connect_object (focus, "enter", G_CALLBACK (search_focus_entered), self, 0);
    gtk_widget_add_controller (GTK_WIDGET (self->search), focus);
    gtk_box_append (GTK_BOX (tools), GTK_WIDGET (self->search));
  }
  self->recovery_retry = GTK_BUTTON (action_button (self, _("Check action status"), G_CALLBACK (refresh_clicked), FALSE));
  gtk_widget_set_visible (GTK_WIDGET (self->recovery_retry), FALSE);
  gtk_box_append (GTK_BOX (tools), GTK_WIDGET (self->recovery_retry));
  gtk_box_append (GTK_BOX (page), tools);
  self->summary = GTK_LABEL (text_label (self->wallpaper ? _("Display service not connected") : _("Application service not connected"), "dim-label"));
  gtk_box_append (GTK_BOX (page), GTK_WIDGET (self->summary));
  /* Neither page needs a count: the overview shows the displays, and Icons
   * works from search. */
  gtk_widget_set_visible (GTK_WIDGET (self->summary), FALSE);
  GtkWidget *columns = gtk_box_new (GTK_ORIENTATION_VERTICAL, 24);
  gtk_widget_set_valign (columns, GTK_ALIGN_START);
  GtkWidget *listing = gtk_box_new (GTK_ORIENTATION_VERTICAL, 10);
  gtk_widget_set_hexpand (listing, TRUE); gtk_widget_set_size_request (listing, 180, -1);
  if (self->wallpaper) {
    ensure_overview_style ();
    self->monitors = ADW_WRAP_BOX (adw_wrap_box_new ());
    adw_wrap_box_set_child_spacing (self->monitors, 12);
    adw_wrap_box_set_line_spacing (self->monitors, 16);
    adw_wrap_box_set_align (self->monitors, 0.5);
    adw_wrap_box_set_natural_line_length (self->monitors, 1040);
    gtk_widget_add_css_class (GTK_WIDGET (self->monitors), "norvi-display-overview");
    gtk_accessible_update_property (GTK_ACCESSIBLE (self->monitors), GTK_ACCESSIBLE_PROPERTY_LABEL, _("Displays"), -1);
  } else {
    self->list = GTK_LIST_BOX (gtk_list_box_new ());
    gtk_list_box_set_selection_mode (self->list, GTK_SELECTION_NONE);
    gtk_widget_add_css_class (GTK_WIDGET (self->list), "boxed-list");
    g_signal_connect_object (self->list, "row-activated", G_CALLBACK (suggestion_activated), self, 0);
    GtkEventController *list_keys = gtk_event_controller_key_new ();
    g_signal_connect_object (list_keys, "key-pressed", G_CALLBACK (suggestions_key_pressed), self, 0);
    gtk_widget_add_controller (GTK_WIDGET (self->list), list_keys);
    GtkEventController *list_focus = gtk_event_controller_focus_new ();
    g_signal_connect_object (list_focus, "leave", G_CALLBACK (search_focus_left), self, 0);
    gtk_widget_add_controller (GTK_WIDGET (self->list), list_focus);
  }
  self->empty = text_label (self->wallpaper ? _("No display information is available.") : _("No applications are available in this view."), "dim-label");
  if (self->wallpaper) {
    gtk_widget_set_visible (self->empty, FALSE);
    gtk_box_append (GTK_BOX (listing), self->empty);
  }
  GtkWidget *scroll = gtk_scrolled_window_new ();
  self->list_scroll = GTK_SCROLLED_WINDOW (scroll);
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
  gtk_scrolled_window_set_propagate_natural_height (GTK_SCROLLED_WINDOW (scroll), TRUE);
  gtk_scrolled_window_set_max_content_height (GTK_SCROLLED_WINDOW (scroll), self->wallpaper ? 440 : 420);
  gtk_scrolled_window_set_min_content_height (GTK_SCROLLED_WINDOW (scroll), self->wallpaper ? 140 : 0);
  gtk_scrolled_window_set_overlay_scrolling (GTK_SCROLLED_WINDOW (scroll), FALSE);
  if (self->wallpaper) {
    g_object_ref_sink (scroll); g_object_unref (scroll); self->list_scroll = NULL;
    gtk_box_append (GTK_BOX (listing), GTK_WIDGET (self->monitors));
  } else {
    gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (scroll), GTK_WIDGET (self->list));
    gtk_box_append (GTK_BOX (listing), scroll);
  }
  if (self->wallpaper) gtk_box_append (GTK_BOX (columns), listing);
  else {
    /* The suggestions card floats over the page just below the search field. */
    ensure_overview_style ();
    gtk_widget_add_css_class (listing, "norvi-suggestions");
    gtk_widget_set_valign (listing, GTK_ALIGN_START);
    gtk_widget_set_visible (listing, FALSE);
    self->suggestions = listing;
    gtk_search_entry_set_key_capture_widget (self->search, listing);
  }
  GtkWidget *detail = gtk_box_new (GTK_ORIENTATION_VERTICAL, 12);
  gtk_widget_set_hexpand (detail, TRUE); gtk_widget_set_size_request (detail, 220, -1);
  self->selected_title = GTK_LABEL (text_label (self->wallpaper ? _("Selected display") : _("Selected application"), "heading"));
  self->details = GTK_LABEL (text_label ("", "dim-label"));
  gtk_box_append (GTK_BOX (detail), GTK_WIDGET (self->selected_title)); gtk_box_append (GTK_BOX (detail), GTK_WIDGET (self->details));
  /* The selected display is outlined and named in the overview. */
  if (self->wallpaper) { gtk_widget_set_visible (GTK_WIDGET (self->selected_title), FALSE); gtk_widget_set_visible (GTK_WIDGET (self->details), FALSE); }
  else { gtk_widget_add_css_class (GTK_WIDGET (self->selected_title), "title-2"); gtk_widget_set_visible (GTK_WIDGET (self->details), FALSE); }
  self->picture = GTK_PICTURE (gtk_picture_new ()); gtk_picture_set_can_shrink (self->picture, TRUE);
  /* Wallpaper previews render inside the selected display of the overview;
   * this picture keeps the reviewed preview state that Apply depends on. */
  if (self->wallpaper) {
    g_object_ref_sink (self->picture);
    g_signal_connect_object (self->picture, "notify::paintable", G_CALLBACK (picture_paintable_changed), self, 0);
  }
  gtk_picture_set_content_fit (self->picture, GTK_CONTENT_FIT_CONTAIN);
  gtk_widget_set_size_request (GTK_WIDGET (self->picture), self->wallpaper ? 320 : 128, self->wallpaper ? 210 : 128);
  gtk_widget_set_halign (GTK_WIDGET (self->picture), self->wallpaper ? GTK_ALIGN_FILL : GTK_ALIGN_CENTER);
  if (!self->wallpaper) { gtk_widget_set_valign (GTK_WIDGET (self->picture), GTK_ALIGN_CENTER); gtk_widget_set_hexpand (GTK_WIDGET (self->picture), FALSE); gtk_widget_set_vexpand (GTK_WIDGET (self->picture), FALSE); }
  GtkWidget *preview_overlay = self->wallpaper ? NULL : gtk_overlay_new ();
  if (preview_overlay) {
    /* A horizontal holder measures the icon at its own 128 px width; measured
     * at the full column width a GtkPicture would ask for a tall square. */
    GtkWidget *holder = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_halign (holder, GTK_ALIGN_CENTER);
    gtk_widget_set_margin_top (holder, 12); gtk_widget_set_margin_bottom (holder, 12);
    gtk_box_append (GTK_BOX (holder), GTK_WIDGET (self->picture));
    gtk_overlay_set_child (GTK_OVERLAY (preview_overlay), holder);
  }
  self->picture_status = GTK_LABEL (text_label ("", "dim-label"));
  gtk_widget_set_visible (GTK_WIDGET (self->picture_status), FALSE);
  gtk_widget_set_halign (GTK_WIDGET (self->picture_status), GTK_ALIGN_CENTER);
  gtk_widget_set_valign (GTK_WIDGET (self->picture_status), GTK_ALIGN_CENTER);
  gtk_widget_set_can_target (GTK_WIDGET (self->picture_status), FALSE);
  gtk_label_set_max_width_chars (self->picture_status, 34);
  gtk_widget_set_margin_start (GTK_WIDGET (self->picture_status), 8); gtk_widget_set_margin_end (GTK_WIDGET (self->picture_status), 8);
  GtkDropTarget *drop = gtk_drop_target_new (GDK_TYPE_FILE_LIST, GDK_ACTION_COPY);
  g_signal_connect_object (drop, "drop", G_CALLBACK (image_dropped), self, 0);
  if (self->wallpaper) {
    gtk_label_set_xalign (self->picture_status, 0); gtk_widget_set_halign (GTK_WIDGET (self->picture_status), GTK_ALIGN_START);
    gtk_widget_set_margin_start (GTK_WIDGET (self->picture_status), 6);
    gtk_box_append (GTK_BOX (listing), GTK_WIDGET (self->picture_status));
    gtk_widget_add_controller (GTK_WIDGET (self->monitors), GTK_EVENT_CONTROLLER (drop));
  } else {
    gtk_overlay_add_overlay (GTK_OVERLAY (preview_overlay), GTK_WIDGET (self->picture_status));
    gtk_widget_add_controller (preview_overlay, GTK_EVENT_CONTROLLER (drop));
    gtk_box_append (GTK_BOX (detail), preview_overlay);
  }
  if (self->wallpaper) {
    self->preview_button = GTK_BUTTON (action_button (self, _("Try preview again"), G_CALLBACK (preview_clicked), FALSE));
    gtk_widget_set_visible (GTK_WIDGET (self->preview_button), FALSE);
    gtk_box_append (GTK_BOX (detail), GTK_WIDGET (self->preview_button));
  }
  if (self->icon_info) gtk_box_append (GTK_BOX (detail), norvi_icon_info_get_artwork_notes (self->icon_info));
  AdwPreferencesGroup *group = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
  self->choose = GTK_BUTTON (action_button (self, self->wallpaper ? _("Choose…") : _("Choose file…"), G_CALLBACK (choose_clicked), FALSE));
  if (self->wallpaper)
    action_row (group, _("Wallpaper"), _("Pick from your library"), GTK_WIDGET (self->choose));
  else {
    self->icon_menu = GTK_MENU_BUTTON (gtk_menu_button_new ());
    gtk_menu_button_set_label (self->icon_menu, _("Change icon…"));
    GtkWidget *popover = gtk_popover_new (), *choices = gtk_box_new (GTK_ORIENTATION_VERTICAL, 4);
    gtk_box_append (GTK_BOX (choices), GTK_WIDGET (self->choose));
    self->icon_browse = GTK_BUTTON (action_button (self, _("Browse icons…"), G_CALLBACK (icon_menu_section), FALSE));
    self->icon_history = GTK_BUTTON (action_button (self, _("Previous icons…"), G_CALLBACK (icon_menu_section), FALSE));
    g_object_set_data (G_OBJECT (self->icon_browse), "section-id", "library");
    g_object_set_data (G_OBJECT (self->icon_history), "section-id", "history");
    gtk_box_append (GTK_BOX (choices), GTK_WIDGET (self->icon_browse));
    gtk_box_append (GTK_BOX (choices), GTK_WIDGET (self->icon_history));
    self->paste = GTK_BUTTON (action_button (self, _("Paste image"), G_CALLBACK (paste_clicked), FALSE));
    gtk_box_append (GTK_BOX (choices), GTK_WIDGET (self->paste));
    gtk_popover_set_child (GTK_POPOVER (popover), choices); gtk_menu_button_set_popover (self->icon_menu, popover);
    action_row (group, _("Custom icon"), _("Choose artwork and review it before applying"), GTK_WIDGET (self->icon_menu));
  }
  if (self->wallpaper) {
    static const char * const modes[] = {N_("Zoom"),N_("Fit"),N_("Stretch"),N_("Center"),N_("Tile"),NULL};
    self->mode = combo_row (self, group, _("Display mode"), modes, G_CALLBACK (display_mode_changed));
    self->pin = switch_row (self, group, _("Keep this wallpaper"), _("Other displays can continue rotating"), G_CALLBACK (pin_changed));
  } else {
    self->draft_preview = GTK_BUTTON (action_button (self, _("Preview selected artwork"), G_CALLBACK (draft_preview_clicked), FALSE));
    action_row (group, _("Selected replacement"), _("Return to the prepared artwork after comparing application icons"), GTK_WIDGET (self->draft_preview));
    self->protect = switch_row (self, group, _("Protect this Telegram icon when applying"), _("Use the offered desktop integration policy with this replacement"), NULL);
    self->policy = switch_row (self, group, _("Current icon protection"), _("Change protection without replacing the icon"), G_CALLBACK (policy_changed));
    gtk_widget_set_visible (GTK_WIDGET (self->policy), FALSE);
    gtk_widget_set_visible (GTK_WIDGET (self->protect), FALSE);
  }
  gtk_box_append (GTK_BOX (detail), GTK_WIDGET (group));
  GtkWidget *actions = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  if (self->wallpaper) {
    self->undo = GTK_BUTTON (action_button (self, _("Undo"), G_CALLBACK (undo_clicked), FALSE));
    gtk_box_append (GTK_BOX (actions), GTK_WIDGET (self->undo));
  } else {
    self->restore = GTK_BUTTON (action_button (self, _("Restore original"), G_CALLBACK (restore_clicked), FALSE));
    gtk_box_append (GTK_BOX (actions), GTK_WIDGET (self->restore));
  }
  GtkWidget *spacer = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0); gtk_widget_set_hexpand (spacer, TRUE); gtk_box_append (GTK_BOX (actions), spacer);
  self->discard = GTK_BUTTON (action_button (self, _("Discard"), G_CALLBACK (discard_clicked), FALSE));
  self->apply = GTK_BUTTON (action_button (self, _("Apply"), G_CALLBACK (apply_clicked), TRUE));
  gtk_box_append (GTK_BOX (actions), GTK_WIDGET (self->discard)); gtk_box_append (GTK_BOX (actions), GTK_WIDGET (self->apply));
  gtk_box_append (GTK_BOX (detail), actions);
  if (self->wallpaper) gtk_box_append (GTK_BOX (columns), detail);
  else {
    GtkWidget *area = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_valign (area, GTK_ALIGN_START); gtk_widget_set_valign (detail, GTK_ALIGN_START);
    gtk_widget_set_vexpand (detail, FALSE);
    if (preview_overlay) { gtk_widget_set_valign (preview_overlay, GTK_ALIGN_START); gtk_widget_set_vexpand (preview_overlay, FALSE); }
    self->icon_empty = adw_status_page_new ();
    adw_status_page_set_icon_name (ADW_STATUS_PAGE (self->icon_empty), "applications-graphics-symbolic");
    adw_status_page_set_title (ADW_STATUS_PAGE (self->icon_empty), _("Change an App's Icon"));
    adw_status_page_set_description (ADW_STATUS_PAGE (self->icon_empty), _("Search for an app above"));
    gtk_widget_add_css_class (self->icon_empty, "compact");
    gtk_box_append (GTK_BOX (area), self->icon_empty);
    gtk_box_append (GTK_BOX (area), self->empty); gtk_widget_set_visible (self->empty, FALSE);
    gtk_box_append (GTK_BOX (area), detail);
    self->icon_detail = detail;
    GtkWidget *overlay = gtk_overlay_new ();
    gtk_overlay_set_child (GTK_OVERLAY (overlay), area);
    gtk_overlay_add_overlay (GTK_OVERLAY (overlay), listing);
    gtk_box_append (GTK_BOX (columns), overlay);
  }
  if (!self->wallpaper) {
    /* Only Repair remains: it appears when the service offers it for this app. */
    AdwPreferencesGroup *recovery = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
    self->repair = GTK_BUTTON (action_button (self, _("Repair"), G_CALLBACK (recovery_clicked), FALSE));
    g_object_set_data (G_OBJECT (self->repair), "recovery-action", (gpointer) "repair");
    action_row (recovery, _("Repair icon"), _("Reapply this app's custom icon if something replaced it"), GTK_WIDGET (self->repair));
    self->repair_row = GTK_WIDGET (recovery);
    gtk_widget_set_visible (self->repair_row, FALSE);
    gtk_box_append (GTK_BOX (detail), self->repair_row);
  }
  gtk_box_append (GTK_BOX (page), columns); append_feedback (self, GTK_BOX (page));
  if (self->wallpaper && norvi_live_ui_mode ()) {
    if (wallpaper_cache.has_displays && wallpaper_cache.displays && wallpaper_cache.displays->len > 0) {
      g_ptr_array_set_size (self->items, 0);
      for (guint i = 0; i < wallpaper_cache.displays->len; i++) {
        CachedDisplay *src = g_ptr_array_index (wallpaper_cache.displays, i);
        Item *item = g_new0 (Item, 1);
        item->id = g_strdup (src->id); item->name = g_strdup (src->name);
        item->connector = g_strdup (src->connector); item->identity = g_strdup (src->identity);
        item->remembered_id = g_strdup (src->remembered_id);
        item->uri = g_strdup (src->uri); item->mode = g_strdup (src->mode);
        item->draft_uri = g_strdup (src->uri); item->draft_mode = g_strdup (src->mode);
        item->x = src->x; item->y = src->y; item->width = src->width; item->height = src->height;
        item->pinned = src->pinned; item->can_bind = src->can_bind; item->can_name = src->can_name;
        g_ptr_array_add (self->items, item);
        GdkTexture *cached = wallpaper_cache_lookup_texture (item->id, item->uri, item->mode);
        if (cached) {
          TilePreview *preview = g_new0 (TilePreview, 1);
          preview->uri = g_strdup (item->uri); preview->mode = g_strdup (item->mode);
          preview->texture = g_object_ref (cached);
          g_hash_table_replace (self->tile_previews, g_strdup (item->id), preview);
        }
      }
      g_free (self->selected);
      self->selected = g_strdup (wallpaper_cache.selected_id);
      render_monitors (self);
    } else {
      /* Reserve exact monitor tile height on frame 0 using live GdkMonitors so
       * Accent Color and Style below never jump when GetDisplays lands. */
      GdkDisplay *display = gdk_display_get_default ();
      GListModel *monitors = display ? gdk_display_get_monitors (display) : NULL;
      guint n = monitors ? g_list_model_get_n_items (monitors) : 0;
      for (guint i = 0; i < n && i < 8; i++) {
        g_autoptr(GdkMonitor) mon = g_list_model_get_item (monitors, i);
        GdkRectangle geom = {0, 0, 1920, 1080};
        if (mon) gdk_monitor_get_geometry (mon, &geom);
        GtkWidget *tile = gtk_box_new (GTK_ORIENTATION_VERTICAL, 4);
        gtk_widget_add_css_class (tile, "norvi-display-tile-box");
        gtk_widget_set_hexpand (tile, FALSE);
        g_object_set_data (G_OBJECT (tile), "seed-placeholder", GINT_TO_POINTER (1));
        GtkWidget *button = gtk_toggle_button_new ();
        gtk_widget_add_css_class (button, "norvi-display-tile");
        gtk_widget_set_sensitive (button, FALSE);
        GtkWidget *picture = gtk_picture_new ();
        gtk_widget_add_css_class (picture, "norvi-display-screen");
        gtk_widget_add_css_class (picture, "norvi-display-empty");
        gtk_button_set_child (GTK_BUTTON (button), norvi_ratio_bin_new (MAX (geom.width, 1), MAX (geom.height, 1), picture));
        gtk_box_append (GTK_BOX (tile), button);
        GtkWidget *label = gtk_label_new (" ");
        gtk_widget_add_css_class (label, "norvi-display-name");
        gtk_box_append (GTK_BOX (tile), label);
        adw_wrap_box_append (self->monitors, tile);
      }
    }
  }
  return page;
}

static GtkWidget *
rotation_page_new (NorviWorkflow *self)
{
  GtkWidget *page = gtk_box_new (GTK_ORIENTATION_VERTICAL, 16);
  AdwPreferencesGroup *group = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
  adw_preferences_group_set_title (group, _("Automatic rotation"));
  self->rotation_enabled = switch_row (self, group, _("Change wallpapers automatically"), NULL, NULL);
  gtk_box_append (GTK_BOX (page), GTK_WIDGET (group));
  self->rotation_options = gtk_box_new (GTK_ORIENTATION_VERTICAL, 12);
  AdwPreferencesGroup *timing = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
  GtkAdjustment *interval = gtk_adjustment_new (30, 1, 10080, 1, 30, 0);
  self->rotation_interval = ADW_SPIN_ROW (adw_spin_row_new (interval, 1, 0));
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->rotation_interval), _("Interval in minutes"));
  adw_preferences_group_add (timing, GTK_WIDGET (self->rotation_interval));
  static const char * const orders[] = {N_("Random"),N_("Sequential"),NULL};
  self->rotation_order = combo_row (self, timing, _("Order"), orders, NULL);
  gtk_box_append (GTK_BOX (self->rotation_options), GTK_WIDGET (timing));
  self->rotation_advanced = gtk_expander_new (_("More rotation options"));
  AdwPreferencesGroup *advanced = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
  self->rotation_sync = switch_row (self, advanced, _("Same wallpaper on every display"), _("Pinned displays keep their wallpaper"), NULL);
  self->rotation_reset = switch_row (self, advanced, _("Restart interval after Next"), _("Count the next interval from a manual wallpaper change"), NULL);
  gtk_expander_set_child (GTK_EXPANDER (self->rotation_advanced), GTK_WIDGET (advanced));
  gtk_box_append (GTK_BOX (self->rotation_options), self->rotation_advanced);
  gtk_box_append (GTK_BOX (page), self->rotation_options);
  g_signal_connect_object (self->rotation_enabled, "notify::active", G_CALLBACK (rotation_draft_changed), self, 0);
  g_signal_connect_object (self->rotation_sync, "notify::active", G_CALLBACK (rotation_draft_changed), self, 0);
  g_signal_connect_object (self->rotation_reset, "notify::active", G_CALLBACK (rotation_draft_changed), self, 0);
  g_signal_connect_object (self->rotation_interval, "notify::value", G_CALLBACK (rotation_draft_changed), self, 0);
  g_signal_connect_object (self->rotation_order, "notify::selected", G_CALLBACK (rotation_draft_changed), self, 0);
  self->rotation_actions = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  self->rotation_toggle = GTK_BUTTON (action_button (self, _("Pause rotation"), G_CALLBACK (rotation_toggle_clicked), FALSE));
  self->rotation_discard = GTK_BUTTON (action_button (self, _("Discard"), G_CALLBACK (rotation_discard_clicked), FALSE));
  self->rotation_save = GTK_BUTTON (action_button (self, _("Save rotation settings"), G_CALLBACK (rotation_save_clicked), TRUE));
  gtk_box_append (GTK_BOX (self->rotation_actions), GTK_WIDGET (self->rotation_discard));
  gtk_box_append (GTK_BOX (self->rotation_actions), GTK_WIDGET (self->rotation_save));
  gtk_box_append (GTK_BOX (page), self->rotation_actions);
  GtkWidget *actions = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  self->rotation_next = GTK_BUTTON (action_button (self, _("Next wallpaper"), G_CALLBACK (rotation_next_clicked), FALSE));
  gtk_box_append (GTK_BOX (actions), GTK_WIDGET (self->rotation_next));
  /* Retain the existing real quick-toggle path for the private harness. */
  gtk_widget_set_visible (GTK_WIDGET (self->rotation_toggle), FALSE);
  gtk_box_append (GTK_BOX (actions), GTK_WIDGET (self->rotation_toggle));
  gtk_box_append (GTK_BOX (page), actions); append_feedback (self, GTK_BOX (page));
  if (norvi_live_ui_mode ()) {
    self->updating = TRUE;
    if (wallpaper_cache.has_rotation) {
      adw_switch_row_set_active (self->rotation_enabled, wallpaper_cache.rotation_enabled);
      adw_spin_row_set_value (self->rotation_interval, wallpaper_cache.rotation_interval);
      adw_combo_row_set_selected (self->rotation_order, g_strcmp0 (wallpaper_cache.rotation_order, "sequential") == 0 ? 1 : 0);
      adw_switch_row_set_active (self->rotation_sync, wallpaper_cache.rotation_sync);
      adw_switch_row_set_active (self->rotation_reset, wallpaper_cache.rotation_reset);
    } else {
      GSettingsSchemaSource *src = g_settings_schema_source_get_default ();
      g_autoptr(GSettingsSchema) schema = src ? g_settings_schema_source_lookup (src, "org.gnome.shell.extensions.wallpaper-suite", TRUE) : NULL;
      if (schema) {
        g_autoptr(GSettings) ws = g_settings_new ("org.gnome.shell.extensions.wallpaper-suite");
        if (g_settings_schema_has_key (schema, "rotation-enabled"))
          adw_switch_row_set_active (self->rotation_enabled, g_settings_get_boolean (ws, "rotation-enabled"));
        if (g_settings_schema_has_key (schema, "rotation-interval-minutes"))
          adw_spin_row_set_value (self->rotation_interval, CLAMP (g_settings_get_int (ws, "rotation-interval-minutes"), 1, 10080));
        if (g_settings_schema_has_key (schema, "rotation-mode")) {
          g_autofree char *mode = g_settings_get_string (ws, "rotation-mode");
          adw_combo_row_set_selected (self->rotation_order, g_strcmp0 (mode, "sequential") == 0 ? 1 : 0);
        }
        if (g_settings_schema_has_key (schema, "rotation-sync-monitors"))
          adw_switch_row_set_active (self->rotation_sync, g_settings_get_boolean (ws, "rotation-sync-monitors"));
        if (g_settings_schema_has_key (schema, "manual-next-reset-timer"))
          adw_switch_row_set_active (self->rotation_reset, g_settings_get_boolean (ws, "manual-next-reset-timer"));
      }
    }
    self->updating = FALSE;
  }
  return page;
}

static GtkWidget *
library_page_new (NorviWorkflow *self)
{
  /* Search and options stay put above a full-height photo grid that scrolls
   * on its own, with the scrollbar at the window edge. */
  ensure_overview_style ();
  GtkWidget *page = gtk_box_new (GTK_ORIENTATION_VERTICAL, 12);
  gtk_widget_set_vexpand (page, TRUE);
  GtkWidget *header = gtk_box_new (GTK_ORIENTATION_VERTICAL, 12);
  gtk_widget_set_margin_start (header, 24); gtk_widget_set_margin_end (header, 24);
  GtkWidget *header_clamp = adw_clamp_new ();
  self->library_header_clamp = header_clamp;
  adw_clamp_set_maximum_size (ADW_CLAMP (header_clamp), 880); adw_clamp_set_tightening_threshold (ADW_CLAMP (header_clamp), 620);
  adw_clamp_set_child (ADW_CLAMP (header_clamp), header);
  gtk_box_append (GTK_BOX (page), header_clamp);
  self->library_folder_label = GTK_LABEL (text_label (_("No library folder selected"), "dim-label"));
  GtkWidget *popover = gtk_popover_new ();
  GtkWidget *menu = gtk_box_new (GTK_ORIENTATION_VERTICAL, 12);
  gtk_widget_set_margin_top (menu, 8); gtk_widget_set_margin_bottom (menu, 8);
  gtk_widget_set_margin_start (menu, 8); gtk_widget_set_margin_end (menu, 8);
  GtkWidget *menu_button = gtk_menu_button_new ();
  gtk_menu_button_set_label (GTK_MENU_BUTTON (menu_button), _("Library options"));
  gtk_popover_set_child (GTK_POPOVER (popover), menu);
  gtk_menu_button_set_popover (GTK_MENU_BUTTON (menu_button), popover);
  self->library_folder = GTK_BUTTON (action_button (self, _("Choose library folder…"), G_CALLBACK (library_choose_folder), FALSE));
  gtk_box_append (GTK_BOX (menu), GTK_WIDGET (self->library_folder_label));
  gtk_box_append (GTK_BOX (menu), GTK_WIDGET (self->library_folder));
  GtkWidget *options = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  static const char * const sorts[] = {N_("Name A–Z"),N_("Name Z–A"),N_("Newest first"),NULL};
  static const char * const kinds[] = {N_("All images"),"JPEG","PNG",N_("Other images"),NULL};
  self->library_sort = GTK_DROP_DOWN (gtk_drop_down_new_from_strings (sorts)); self->library_kind = GTK_DROP_DOWN (gtk_drop_down_new_from_strings (kinds));
  gtk_accessible_update_property (GTK_ACCESSIBLE (self->library_sort), GTK_ACCESSIBLE_PROPERTY_LABEL, _("Wallpaper order"), -1);
  gtk_accessible_update_property (GTK_ACCESSIBLE (self->library_kind), GTK_ACCESSIBLE_PROPERTY_LABEL, _("Image type"), -1);
  g_signal_connect_object (self->library_sort, "notify::selected", G_CALLBACK (library_options_changed), self, 0);
  g_signal_connect_object (self->library_kind, "notify::selected", G_CALLBACK (library_options_changed), self, 0);
  gtk_box_append (GTK_BOX (options), GTK_WIDGET (self->library_sort)); gtk_box_append (GTK_BOX (options), GTK_WIDGET (self->library_kind));
  gtk_box_append (GTK_BOX (menu), options);
  GtkWidget *tools = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  self->library_search = GTK_SEARCH_ENTRY (gtk_search_entry_new ());
  g_object_set (self->library_search, "placeholder-text", _("Search wallpapers"), NULL);
  gtk_accessible_update_property (GTK_ACCESSIBLE (self->library_search), GTK_ACCESSIBLE_PROPERTY_LABEL, _("Search wallpapers"), -1);
  gtk_widget_set_hexpand (GTK_WIDGET (self->library_search), TRUE);
  g_signal_connect_object (self->library_search, "search-changed", G_CALLBACK (library_search_changed), self, 0);
  gtk_box_append (GTK_BOX (tools), GTK_WIDGET (self->library_search));
  gtk_box_append (GTK_BOX (tools), menu_button);
  self->library_refresh = GTK_BUTTON (action_button (self, _("Try again"), G_CALLBACK (library_refresh_clicked), FALSE));
  gtk_widget_set_visible (GTK_WIDGET (self->library_refresh), FALSE);
  gtk_box_append (GTK_BOX (tools), GTK_WIDGET (self->library_refresh)); gtk_box_append (GTK_BOX (header), tools);
  self->library_status = GTK_LABEL (text_label ("", "dim-label"));
  gtk_widget_set_visible (GTK_WIDGET (self->library_status), FALSE);
  gtk_box_append (GTK_BOX (header), GTK_WIDGET (self->library_status));
  self->library_diagnostics = GTK_LABEL (text_label ("", "dim-label"));
  gtk_widget_set_visible (GTK_WIDGET (self->library_diagnostics), FALSE);
  gtk_box_append (GTK_BOX (header), GTK_WIDGET (self->library_diagnostics));
  /* A virtualized photo grid: large thumbnails, no captions. */
  GtkListItemFactory *factory = gtk_signal_list_item_factory_new ();
  g_signal_connect_object (factory, "setup", G_CALLBACK (library_item_setup), self, 0);
  g_signal_connect_object (factory, "bind", G_CALLBACK (library_item_bind), self, 0);
  g_signal_connect_object (factory, "unbind", G_CALLBACK (library_item_unbind), self, 0);
  GtkSelectionModel *selection = GTK_SELECTION_MODEL (gtk_no_selection_new (G_LIST_MODEL (g_object_ref (self->library_store))));
  self->library_grid = GTK_GRID_VIEW (gtk_grid_view_new (selection, factory));
  gtk_grid_view_set_min_columns (self->library_grid, 1); gtk_grid_view_set_max_columns (self->library_grid, 6);
  gtk_grid_view_set_single_click_activate (self->library_grid, TRUE);
  gtk_widget_add_css_class (GTK_WIDGET (self->library_grid), "norvi-library-grid");
  gtk_accessible_update_property (GTK_ACCESSIBLE (self->library_grid), GTK_ACCESSIBLE_PROPERTY_LABEL, _("Wallpaper library"), -1);
  g_signal_connect_object (self->library_grid, "activate", G_CALLBACK (library_activated), self, 0);
  GtkWidget *grid_clamp = adw_clamp_scrollable_new ();
  self->library_grid_clamp = grid_clamp;
  adw_clamp_scrollable_set_maximum_size (ADW_CLAMP_SCROLLABLE (grid_clamp), 880);
  adw_clamp_scrollable_set_tightening_threshold (ADW_CLAMP_SCROLLABLE (grid_clamp), 620);
  adw_clamp_scrollable_set_child (ADW_CLAMP_SCROLLABLE (grid_clamp), GTK_WIDGET (self->library_grid));
  self->library_scroller = GTK_SCROLLED_WINDOW (gtk_scrolled_window_new ());
  gtk_scrolled_window_set_policy (self->library_scroller, GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
  gtk_widget_set_vexpand (GTK_WIDGET (self->library_scroller), TRUE);
  gtk_scrolled_window_set_child (self->library_scroller, grid_clamp);
  g_set_weak_pointer (&self->library_adjustment, gtk_scrolled_window_get_vadjustment (self->library_scroller));
  GtkEventController *wheel = gtk_event_controller_scroll_new (GTK_EVENT_CONTROLLER_SCROLL_VERTICAL);
  gtk_event_controller_set_propagation_phase (wheel, GTK_PHASE_CAPTURE);
  g_signal_connect_object (wheel, "scroll", G_CALLBACK (library_wheel), self, 0);
  gtk_widget_add_controller (GTK_WIDGET (self->library_scroller), wheel);
  gtk_box_append (GTK_BOX (page), GTK_WIDGET (self->library_scroller));
  GtkWidget *choices = gtk_box_new (GTK_ORIENTATION_VERTICAL, 8);
  self->library_current = GTK_BUTTON (action_button (self, _("Show current wallpaper"), G_CALLBACK (library_show_current), FALSE));
  self->library_random = GTK_BUTTON (action_button (self, _("Preview random choice"), G_CALLBACK (library_choose_random), FALSE));
  gtk_box_append (GTK_BOX (choices), GTK_WIDGET (self->library_current)); gtk_box_append (GTK_BOX (choices), GTK_WIDGET (self->library_random));
  g_signal_connect_object (page, "map", G_CALLBACK (library_mapped), self, 0);
  gtk_box_append (GTK_BOX (menu), choices); append_feedback (self, GTK_BOX (page)); return page;
}

static GtkWidget *
icon_library_page_new (NorviWorkflow *self)
{
  GtkWidget *page = gtk_box_new (GTK_ORIENTATION_VERTICAL, 12);
  GtkWidget *bar = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  self->artwork_search = GTK_SEARCH_ENTRY (gtk_search_entry_new ());
  g_object_set (self->artwork_search, "placeholder-text", _("Search icons"), NULL);
  gtk_widget_set_hexpand (GTK_WIDGET (self->artwork_search), TRUE);
  gtk_accessible_update_property (GTK_ACCESSIBLE (self->artwork_search), GTK_ACCESSIBLE_PROPERTY_LABEL, _("Search icons"), -1);
  g_signal_connect_object (self->artwork_search, "search-changed", G_CALLBACK (artwork_search_changed), self, 0);
  gtk_box_append (GTK_BOX (bar), GTK_WIDGET (self->artwork_search));
  static const char * const kinds[] = {N_("Installed icons"),N_("Your artwork"),N_("Favorites"),NULL};
  self->artwork_kind = GTK_DROP_DOWN (gtk_drop_down_new_from_strings (kinds));
  gtk_accessible_update_property (GTK_ACCESSIBLE (self->artwork_kind), GTK_ACCESSIBLE_PROPERTY_LABEL, _("Artwork source"), -1);
  g_signal_connect_object (self->artwork_kind, "notify::selected", G_CALLBACK (artwork_kind_changed), self, 0);
  gtk_box_append (GTK_BOX (bar), GTK_WIDGET (self->artwork_kind));
  gtk_box_append (GTK_BOX (page), bar);
  self->artwork_status = GTK_LABEL (text_label (_("Choose an application first, then pick its new icon here."), "dim-label"));
  gtk_box_append (GTK_BOX (page), GTK_WIDGET (self->artwork_status));
  /* Artwork only, names in tooltips: the icons are what you compare. */
  self->artwork_grid = GTK_FLOW_BOX (gtk_flow_box_new ());
  gtk_flow_box_set_selection_mode (self->artwork_grid, GTK_SELECTION_NONE);
  gtk_flow_box_set_homogeneous (self->artwork_grid, TRUE);
  gtk_flow_box_set_activate_on_single_click (self->artwork_grid, TRUE);
  gtk_flow_box_set_min_children_per_line (self->artwork_grid, 4);
  gtk_flow_box_set_max_children_per_line (self->artwork_grid, 24);
  gtk_flow_box_set_row_spacing (self->artwork_grid, 4); gtk_flow_box_set_column_spacing (self->artwork_grid, 4);
  gtk_widget_set_valign (GTK_WIDGET (self->artwork_grid), GTK_ALIGN_START);
  gtk_widget_add_css_class (GTK_WIDGET (self->artwork_grid), "norvi-icon-grid");
  gtk_accessible_update_property (GTK_ACCESSIBLE (self->artwork_grid), GTK_ACCESSIBLE_PROPERTY_LABEL, _("Icons"), -1);
  g_signal_connect_object (self->artwork_grid, "child-activated", G_CALLBACK (artwork_tile_activated), self, 0);
  gtk_box_append (GTK_BOX (page), GTK_WIDGET (self->artwork_grid));
  append_feedback (self, GTK_BOX (page)); return page;
}

static GtkWidget *
icon_history_page_new (NorviWorkflow *self)
{
  GtkWidget *page = gtk_box_new (GTK_ORIENTATION_VERTICAL, 16);
  self->history_status = GTK_LABEL (text_label (_("Select an application to review its previous custom icons. Restore original is a separate action in Applications."), "dim-label"));
  gtk_box_append (GTK_BOX (page), GTK_WIDGET (self->history_status));
  self->history_list = GTK_LIST_BOX (gtk_list_box_new ()); gtk_list_box_set_selection_mode (self->history_list, GTK_SELECTION_NONE);
  gtk_widget_add_css_class (GTK_WIDGET (self->history_list), "boxed-list");
  g_signal_connect_object (self->history_list, "row-activated", G_CALLBACK (icon_art_activated), self, 0);
  gtk_box_append (GTK_BOX (page), GTK_WIDGET (self->history_list));
  self->history_refresh = GTK_BUTTON (action_button (self, _("Refresh history"), G_CALLBACK (icon_extra_refresh_clicked), FALSE));
  gtk_box_append (GTK_BOX (page), GTK_WIDGET (self->history_refresh)); append_feedback (self, GTK_BOX (page)); return page;
}

static gboolean
section_mapped (NorviWorkflow *self, const char *section)
{
  GtkWidget *page = g_hash_table_lookup (self->pages, section);
  return page && gtk_widget_get_mapped (page);
}

static void
icon_section_mapped (GtkWidget *page, NorviWorkflow *self)
{
  const char *section = g_object_get_data (G_OBJECT (page), "workflow-section");
  if (!section || self->wallpaper) return;
  if (g_str_equal (section, "library") && self->artwork_grid && gtk_flow_box_get_child_at_index (self->artwork_grid, 0) &&
      self->artwork_revision == norvi_manager_client_revision (self->client)) artwork_update_status (self, FALSE);
  else if (g_str_equal (section, "library") || g_str_equal (section, "history")) refresh_icon_extras (self, section);
  else if (g_str_equal (section, "sets")) norvi_icon_plans_refresh (self->icon_plans);
  else if (g_str_equal (section, "health")) norvi_icon_health_refresh (self->icon_health);
}

GtkWidget *
norvi_workflow_get_section (NorviWorkflow *self, const char *section)
{
  GtkWidget *page = g_hash_table_lookup (self->pages, section); if (page) return page;
  if ((self->wallpaper && g_str_equal (section, "displays")) || (!self->wallpaper && g_str_equal (section, "applications"))) page = primary_page_new (self);
  else if (self->wallpaper && g_str_equal (section, "rotation")) page = rotation_page_new (self);
  else if (self->wallpaper && g_str_equal (section, "library")) page = library_page_new (self);
  else if (!self->wallpaper && g_str_equal (section, "library")) page = icon_library_page_new (self);
  else if (!self->wallpaper && g_str_equal (section, "history")) page = icon_history_page_new (self);
  else if (!self->wallpaper && g_str_equal (section, "sets")) page = norvi_icon_plans_get_sets_page (self->icon_plans);
  else if (!self->wallpaper && g_str_equal (section, "backups")) page = norvi_icon_plans_get_backups_page (self->icon_plans);
  else if (!self->wallpaper && g_str_equal (section, "health")) {
    page = gtk_box_new (GTK_ORIENTATION_VERTICAL, 20);
    gtk_box_append (GTK_BOX (page), norvi_icon_health_get_page (self->icon_health));
    gtk_box_append (GTK_BOX (page), norvi_icon_plans_get_maintenance_controls (self->icon_plans));
  }
  else if (self->wallpaper && g_str_equal (section, "health")) page = norvi_wallpaper_extra_get_health_page (self->wallpaper_extra);
  if (!page) return NULL;
  g_hash_table_insert (self->pages, g_strdup (section), g_object_ref_sink (page));
  if (!self->wallpaper) {
    g_object_set_data_full (G_OBJECT (page), "workflow-section", g_strdup (section), g_free);
    g_signal_connect_object (page, "map", G_CALLBACK (icon_section_mapped), self, 0);
  }
  update_controls (self); return page;
}

void
norvi_workflow_clear (NorviWorkflow *self)
{
  if (!self) return;
  if (self->library_auto_source) { g_source_remove (self->library_auto_source); self->library_auto_source = 0; }
  self->library_requested = self->library_refresh_pending = self->library_thumbnails_pending = self->library_failed = FALSE;
  self->library_loading_more = FALSE; g_clear_pointer (&self->library_target_uri, g_free);
  self->library_loading = FALSE; self->library_revision = 0; self->library_thumb_inflight = 0; self->library_loaded_count = 0;
  self->library_model_serial++;
  if (self->library_thumb_source) { g_source_remove (self->library_thumb_source); self->library_thumb_source = 0; }
  while (self->library_wanted && !g_queue_is_empty (self->library_wanted)) g_object_unref (g_queue_pop_head (self->library_wanted));
  if (self->library_loading_items) g_ptr_array_set_size (self->library_loading_items, 0);
  g_clear_pointer (&self->library_op_batch, g_ptr_array_unref);
  g_clear_pointer (&self->library_model_query, g_free);
  if (self->library_store) g_list_store_remove_all (self->library_store);
  self->catalog_serial++; self->detail_serial++; self->selection_serial++; self->preview_serial++; self->library_serial++;
  g_clear_pointer (&self->library_cursor, g_free); g_clear_pointer (&self->library_next_cursor, g_free); g_clear_pointer (&self->library_current_id, g_free); g_ptr_array_set_size (self->library_trail, 0);
  g_cancellable_cancel (self->input_cancellable); g_clear_object (&self->input_cancellable);
  self->input_cancellable = g_cancellable_new (); self->input_pending = FALSE;
  if (self->wallpaper_extra) norvi_wallpaper_extra_clear (self->wallpaper_extra);
  if (self->icon_plans) norvi_icon_plans_clear (self->icon_plans);
  if (self->icon_info) norvi_icon_info_clear_application (self->icon_info);
  if (self->icon_health) norvi_icon_health_clear (self->icon_health);
  if (self->search_source) { g_source_remove (self->search_source); self->search_source = 0; }
  const char *lease_groups[] = {"catalog", "detail", "prepared", "library", "artwork", "history", "catalog-next", "detail-next", "prepared-next", "library-next", "artwork-next", "history-next", "wall-thumbnails", "wall-thumbnails-next", NULL};
  for (guint i = 0; lease_groups[i]; i++) lease_clear (self, lease_groups[i]);
  norvi_manager_client_clear (self->client); self->model_ready = self->config_ready = self->image_loaded = FALSE;
  self->tiles_serial++; self->tiles_inflight = self->tiles_again = FALSE;
  if (self->tile_previews) g_hash_table_remove_all (self->tile_previews);
  self->operation_pending = FALSE;
  g_ptr_array_set_size (self->items, 0); g_clear_pointer (&self->pending_items, g_ptr_array_unref);
  g_clear_pointer (&self->selected, g_free); g_clear_pointer (&self->topology, g_free);
  g_clear_pointer (&self->pending_topology, g_free); g_clear_pointer (&self->library, g_free);
  g_clear_pointer (&self->application_actions, g_strfreev); reset_prepared (self);
  self->detail_revision = self->configuration_revision = self->configuration_latest_revision = 0; self->rotation_dirty = FALSE; self->detail_ready = FALSE;
  g_clear_pointer (&self->configuration_properties, g_variant_unref);
  if (self->list) { clear_list (self->list); suggestions_hide (self); }
  g_clear_pointer (&self->selected_snapshot, item_free);
  if (self->monitors) { clear_monitors (self); gtk_widget_set_visible (self->empty, !norvi_live_ui_mode ()); }
  picture_status_cancel (self);
  if (self->picture) gtk_picture_set_paintable (self->picture, NULL);
  g_clear_pointer (&self->wallpaper_preview_key, g_free); g_clear_object (&self->wallpaper_preview_texture);
  self->wallpaper_preview_pending = FALSE;
  if (self->picture_status) {
    gtk_label_set_text (self->picture_status, _("Connect the settings service to load previews."));
    gtk_widget_set_visible (GTK_WIDGET (self->picture_status), !norvi_live_ui_mode ());
  }
  if (self->artwork_grid) gtk_flow_box_remove_all (self->artwork_grid);
  self->artwork_serial++; self->artwork_pending = 0; self->artwork_inflight = FALSE; self->artwork_revision = 0;
  g_clear_pointer (&self->artwork_next_cursor, g_free); g_clear_pointer (&self->artwork_staging, g_ptr_array_unref);
  g_hash_table_remove_all (self->artwork_textures);
  g_clear_pointer (&self->detail_shown, g_free); self->revalidating = self->detail_stale = FALSE;
  if (self->history_list) clear_list (self->history_list);

  if (self->summary) gtk_label_set_text (self->summary, _("The service is unavailable."));
  update_controls (self);
}

static void
favorite_clicked (GtkButton *button, NorviWorkflow *self)
{
  const char *id = g_object_get_data (G_OBJECT (button), "artwork-id");
  guint64 *revision = g_object_get_data (G_OBJECT (button), "artwork-revision");
  gboolean current = GPOINTER_TO_INT (g_object_get_data (G_OBJECT (button), "artwork-favorite"));
  if (id && revision) start_operation (self, "SetFavorite", g_variant_new ("(sbt)", id, !current, *revision), NULL, "icon-favorite");
}

static void
choose_artwork (NorviWorkflow *self, const char *id, const char *kind)
{
  if (!id || !kind) return;
  if (!selected_item (self)) { notify (self, _("Choose an application before selecting replacement artwork.")); return; }
  /* The same validated-application rule as the Change icon button: never
   * prepare against detail that is being re-read or failed to refresh. */
  if (norvi_manager_client_busy (self->client) || self->operation_pending || self->input_pending || self->revalidating ||
      !self->detail_ready || self->detail_stale || !self->application_actions ||
      !g_strv_contains ((const char * const *) self->application_actions, "apply")) {
    notify (self, _("Wait for the current change to finish, then choose again.")); return;
  }
  self->preparation_revision = self->detail_revision;
  start_operation (self, "PrepareStoredArtwork", g_variant_new ("(sss)", kind, id,
                    g_str_equal (kind, "history") ? self->selected : ""), NULL, "icon-prepare");
}

static void
icon_art_activated (GtkListBox *list, GtkListBoxRow *row, NorviWorkflow *self)
{
  (void) list;
  choose_artwork (self, g_object_get_data (G_OBJECT (row), "artwork-id"), g_object_get_data (G_OBJECT (row), "artwork-kind"));
}

static void
artwork_tile_activated (GtkFlowBox *grid, GtkFlowBoxChild *child, NorviWorkflow *self)
{
  (void) grid;
  choose_artwork (self, g_object_get_data (G_OBJECT (child), "artwork-id"), g_object_get_data (G_OBJECT (child), "artwork-kind"));
}

/* Icon library grid. Pages load one after another in the background; each
 * tile's preview handle is released as soon as its picture is decoded, so the
 * service's per-client handle budget never fills. Decoded pictures are kept
 * for the session, so a refresh or a return visit paints instantly. */
static void artwork_request_page (NorviWorkflow *self, gboolean append);

static void
release_now (NorviWorkflow *self, const char *path)
{
  norvi_manager_client_resource_ref (self->client, path); norvi_manager_client_resource_unref (self->client, path);
}

static void
artwork_release_entries (NorviWorkflow *self, GVariant *entries)
{
  for (gsize i = 0; entries && i < g_variant_n_children (entries); i++) {
    const char *asset; g_variant_get_child (entries, i, "(&s&s&sb&o)", NULL, NULL, NULL, NULL, &asset);
    if (!g_str_equal (asset, "/")) release_now (self, asset);
  }
}

/* Swap a refreshed grid in only once its last page has arrived and every new
 * thumbnail has decoded, so the painted grid is never replaced by blanks. */
static void
artwork_commit (NorviWorkflow *self)
{
  if (!self->artwork_staging || self->artwork_inflight || self->artwork_pending ||
      (self->artwork_next_cursor && *self->artwork_next_cursor)) return;
  gtk_flow_box_remove_all (self->artwork_grid);
  for (guint i = 0; i < self->artwork_staging->len; i++) gtk_flow_box_append (self->artwork_grid, g_ptr_array_index (self->artwork_staging, i));
  g_clear_pointer (&self->artwork_staging, g_ptr_array_unref);
  self->artwork_revision = self->artwork_loading_revision;
  if (self->artwork_scroll_top) { self->artwork_scroll_top = FALSE; artwork_scroll_top (self); }
}

static void
artwork_update_status (NorviWorkflow *self, gboolean empty)
{
  if (!self->artwork_status) return;
  Item *item = selected_item (self);
  const char *query = self->artwork_search ? gtk_editable_get_text (GTK_EDITABLE (self->artwork_search)) : "";
  g_autofree char *text = NULL;
  if (empty && *query) text = g_strdup_printf (_("No icons match “%s”."), query);
  else if (empty) text = g_strdup (gtk_drop_down_get_selected (self->artwork_kind) == 2 ? _("Star icons in Your artwork to keep them here.") : _("No icons are available here yet."));
  else if (item) text = g_strdup_printf (_("Pick a new icon for %s."), item->name);
  else text = g_strdup (_("Choose an application first, then pick its new icon here."));
  gtk_label_set_text (self->artwork_status, text);
}

static void
artwork_continue (NorviWorkflow *self)
{
  if (!self->artwork_pending && !self->artwork_inflight && self->artwork_next_cursor && *self->artwork_next_cursor)
    artwork_request_page (self, TRUE);
}

static void
artwork_thumbnail_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GdkTexture) texture = norvi_manager_image_load_finish (NORVI_MANAGER_CLIENT (source), result, &error);
  g_autoptr(NorviWorkflow) self = request_get (request);
  if (!self) return;
  g_autoptr(GtkWidget) picture = g_weak_ref_get (&request->widget);
  if (texture) {
    /* Only the current load may fill the cache it may just have invalidated. */
    if (request->index == self->artwork_serial)
      g_hash_table_replace (self->artwork_textures, g_strdup (request->path), g_object_ref (texture));
    if (picture) gtk_image_set_from_paintable (GTK_IMAGE (picture), GDK_PAINTABLE (texture));
  } else if (picture) {
    GtkWidget *tile = gtk_widget_get_ancestor (picture, GTK_TYPE_FLOW_BOX_CHILD);
    if (tile) gtk_widget_set_visible (tile, FALSE);
  }
  if (request->index != self->artwork_serial) return;
  if (self->artwork_pending) self->artwork_pending--;
  artwork_commit (self);
  artwork_continue (self);
}

static GtkWidget *
artwork_tile_new (NorviWorkflow *self, const char *id, const char *name, const char *kind,
                  gboolean favorite, guint64 revision, const char *asset)
{
  /* An image at a fixed icon size: a picture would ask for the preview's full
   * 128 px and leave the grid sparse. The larger texture stays sharp on HiDPI. */
  GtkWidget *picture = gtk_image_new ();
  gtk_image_set_pixel_size (GTK_IMAGE (picture), 48);
  GtkWidget *overlay = gtk_overlay_new ();
  gtk_overlay_set_child (GTK_OVERLAY (overlay), picture);
  if (g_str_equal (kind, "library") && norvi_manager_client_has (self->client, "icons.favorites.v1")) {
    GtkWidget *star = gtk_button_new_from_icon_name (favorite ? "starred-symbolic" : "non-starred-symbolic");
    gtk_widget_add_css_class (star, "flat"); gtk_widget_add_css_class (star, "circular");
    gtk_widget_add_css_class (star, "norvi-icon-favorite");
    if (favorite) gtk_widget_add_css_class (star, "starred");
    gtk_widget_set_halign (star, GTK_ALIGN_END); gtk_widget_set_valign (star, GTK_ALIGN_START);
    gtk_widget_set_tooltip_text (star, favorite ? _("Remove from favorites") : _("Add to favorites"));
    guint64 *stamp = g_new (guint64, 1); *stamp = revision;
    g_object_set_data_full (G_OBJECT (star), "artwork-id", g_strdup (id), g_free);
    g_object_set_data_full (G_OBJECT (star), "artwork-revision", stamp, g_free);
    g_object_set_data (G_OBJECT (star), "artwork-favorite", GINT_TO_POINTER (favorite));
    g_signal_connect_object (star, "clicked", G_CALLBACK (favorite_clicked), self, 0);
    gtk_overlay_add_overlay (GTK_OVERLAY (overlay), star);
  }
  GtkWidget *child = gtk_flow_box_child_new ();
  gtk_flow_box_child_set_child (GTK_FLOW_BOX_CHILD (child), overlay);
  gtk_widget_set_tooltip_text (child, name);
  gtk_accessible_update_property (GTK_ACCESSIBLE (child), GTK_ACCESSIBLE_PROPERTY_LABEL, name, -1);
  g_object_set_data_full (G_OBJECT (child), "artwork-id", g_strdup (id), g_free);
  g_object_set_data_full (G_OBJECT (child), "artwork-kind", g_strdup (kind), g_free);
  g_autofree char *key = g_strconcat (kind, "\n", id, NULL);
  GdkTexture *cached = g_hash_table_lookup (self->artwork_textures, key);
  if (cached) {
    gtk_image_set_from_paintable (GTK_IMAGE (picture), GDK_PAINTABLE (cached)); release_now (self, asset);
  } else {
    Request *request = request_new (self, "artwork-thumbnail"); request->index = self->artwork_serial;
    request->path = g_steal_pointer (&key); g_weak_ref_set (&request->widget, picture);
    self->artwork_pending++;
    norvi_manager_image_load (self->client, asset, 128, artwork_thumbnail_ready, request);
  }
  return child;
}

static void
artwork_scroll_top (NorviWorkflow *self)
{
  GtkWidget *scroller = gtk_widget_get_ancestor (GTK_WIDGET (self->artwork_grid), GTK_TYPE_SCROLLED_WINDOW);
  if (scroller) gtk_adjustment_set_value (gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (scroller)), 0);
}

static void
artwork_page_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = norvi_manager_client_call_finish (NORVI_MANAGER_CLIENT (source), result, NULL, &error);
  g_autoptr(NorviWorkflow) self = request_get (request);
  if (!self) return;
  g_autoptr(GVariant) entries = NULL; const char *cursor = ""; guint total = 0;
  if (reply) g_variant_get (reply, "(@a(sssbo)&su)", &entries, &cursor, &total);
  if (request->index != self->artwork_serial) {
    /* Superseded by a newer search: hand the unused previews straight back. */
    artwork_release_entries (self, entries);
    return;
  }
  self->artwork_inflight = FALSE;
  if (!reply) {
    g_clear_pointer (&self->artwork_staging, g_ptr_array_unref);
    gtk_label_set_text (self->artwork_status, error->message); return;
  }
  if (strlen (cursor) > 2048 || g_variant_n_children (entries) > norvi_manager_client_limit (self->client, "page-items", PAGE_SIZE)) {
    artwork_release_entries (self, entries);
    g_clear_pointer (&self->artwork_staging, g_ptr_array_unref);
    gtk_label_set_text (self->artwork_status, _("The service returned an oversized list.")); return;
  }
  if (!request->choice && !self->artwork_staging) gtk_flow_box_remove_all (self->artwork_grid);
  for (gsize i = 0; i < g_variant_n_children (entries); i++) {
    const char *id, *name, *source_name, *asset; gboolean favorite;
    g_variant_get_child (entries, i, "(&s&s&sb&o)", &id, &name, &source_name, &favorite, &asset);
    if (!*id || strlen (id) > 1024 || strlen (name) > 512 || strlen (source_name) > 256 || strlen (asset) > 512) {
      if (!g_str_equal (asset, "/")) release_now (self, asset);
      continue;
    }
    if (g_str_equal (asset, "/")) continue; /* no usable artwork: leave it out */
    GtkWidget *tile = artwork_tile_new (self, id, name, request->path, favorite, request->revision, asset);
    if (self->artwork_staging) g_ptr_array_add (self->artwork_staging, g_object_ref_sink (tile));
    else gtk_flow_box_append (self->artwork_grid, tile);
  }
  g_free (self->artwork_next_cursor); self->artwork_next_cursor = g_strdup (cursor);
  /* Only a complete grid counts as current, so a failed refresh is retried. */
  self->artwork_loading_revision = request->revision;
  if (!*cursor && !self->artwork_staging) self->artwork_revision = request->revision;
  artwork_commit (self);
  if (self->artwork_scroll_top && !self->artwork_staging) { self->artwork_scroll_top = FALSE; artwork_scroll_top (self); }
  artwork_update_status (self, !request->choice && total == 0);
  artwork_continue (self);
  update_controls (self);
}

static void
artwork_request_page (NorviWorkflow *self, gboolean append)
{
  if (self->wallpaper || !self->artwork_grid) return;
  guint kind = gtk_drop_down_get_selected (self->artwork_kind);
  if (!norvi_manager_client_has (self->client, kind == 0 ? "icons.theme.read.v1" : "icons.library.read.v1")) return;
  const char *query = gtk_editable_get_text (GTK_EDITABLE (self->artwork_search));
  if (strlen (query) > norvi_manager_client_limit (self->client, "query-bytes", 512)) { gtk_label_set_text (self->artwork_status, _("Use a search shorter than 512 characters.")); return; }
  if (!append) {
    /* Artwork ids follow file paths, so a new service revision may mean new
     * pictures under the same id: decode afresh (tiles on screen keep theirs
     * until the staged grid is complete). */
    if (norvi_manager_client_revision (self->client) != self->artwork_revision) g_hash_table_remove_all (self->artwork_textures);
    self->artwork_serial++; self->artwork_pending = 0; g_clear_pointer (&self->artwork_next_cursor, g_free);
    g_clear_pointer (&self->artwork_staging, g_ptr_array_unref);
    /* A grid already on screen is rebuilt off-screen and swapped in whole, so
     * tiles and scroll position never jump while pages arrive. */
    if (gtk_flow_box_get_child_at_index (self->artwork_grid, 0))
      self->artwork_staging = g_ptr_array_new_with_free_func (g_object_unref);
  }
  self->artwork_inflight = TRUE;
  Request *request = request_new (self, "artwork"); request->index = self->artwork_serial; request->revision = norvi_manager_client_revision (self->client);
  request->choice = append; request->path = g_strdup (kind == 0 ? "theme" : "library");
  norvi_manager_client_call (self->client, norvi_manager_client_root (self->client), norvi_manager_client_interface (self->client),
                             "GetArtwork", g_variant_new ("(sssu)", kind == 0 ? "theme" : kind == 1 ? "library" : "favorites",
                             query, append && self->artwork_next_cursor ? self->artwork_next_cursor : "",
                             norvi_manager_client_limit (self->client, "page-items", PAGE_SIZE)),
                             G_VARIANT_TYPE ("(a(sssbo)su)"), NULL, artwork_page_ready, request);
}

static void
icon_extra_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(Request) request = data; g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = norvi_manager_client_call_finish (NORVI_MANAGER_CLIENT (source), result, NULL, &error);
  g_autoptr(NorviWorkflow) self = request_get (request);
  if (!self) return;
  gboolean history = TRUE; /* the artwork grid has its own loader */
  if (request->selection != self->selection_serial || request->index != self->history_serial) return;
  GtkListBox *list = self->history_list;
  GtkLabel *status_label = history ? self->history_status : self->artwork_status;
  if (!reply) { gtk_label_set_text (status_label, error->message); return; }
  g_autoptr(GVariant) entries = NULL; const char *cursor = ""; guint total = 0;
  if (history) g_variant_get (reply, "(@a(ssxo))", &entries);
  else g_variant_get (reply, "(@a(sssbo)&su)", &entries, &cursor, &total);
  if (strlen (cursor) > 2048 || g_variant_n_children (entries) > (history ? 5u : norvi_manager_client_limit (self->client, "page-items", PAGE_SIZE))) {
    gtk_label_set_text (status_label, _("The service returned an oversized list.")); return;
  }
  lease_clear (self, history ? "history-next" : "artwork-next");
  clear_list (list);
  for (gsize i = 0; i < g_variant_n_children (entries); i++) {
    g_autoptr(GVariant) entry = g_variant_get_child_value (entries, i);
    const char *id, *name, *source_name = "", *asset = "/";
    gboolean favorite = FALSE; gint64 created = 0;
    if (history) g_variant_get (entry, "(&s&sx&o)", &id, &name, &created, &asset);
    else g_variant_get (entry, "(&s&s&sb&o)", &id, &name, &source_name, &favorite, &asset);
    if (!*id || strlen (id) > 1024 || strlen (name) > 512 || strlen (source_name) > 256 ||
        strlen (asset) > 512 || created < 0) {
      clear_list (list); gtk_label_set_text (status_label, _("The service returned an invalid list entry.")); return;
    }
    AdwActionRow *row = ADW_ACTION_ROW (adw_action_row_new ());
    adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (row), FALSE);
    lease_add (self, history ? "history-next" : "artwork-next", asset); add_thumbnail (self, row, asset);
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), name);
    g_autofree char *subtitle = history ? g_strdup (_("Previous custom icon"))
                                             : g_strdup_printf ("%s%s", source_name, favorite ? _(" · Favorite") : "");
    adw_action_row_set_subtitle (row, subtitle);
    {
      g_object_set_data_full (G_OBJECT (row), "artwork-id", g_strdup (id), g_free);
      g_object_set_data_full (G_OBJECT (row), "artwork-kind", g_strdup (history ? "history" : request->path), g_free);
      gtk_list_box_row_set_activatable (GTK_LIST_BOX_ROW (row), TRUE);
    }
    if (!history && !g_strcmp0 (request->path, "library") && norvi_manager_client_has (self->client, "icons.favorites.v1")) {
      GtkWidget *favorite_button = gtk_button_new_from_icon_name (favorite ? "starred-symbolic" : "non-starred-symbolic");
      gtk_widget_set_tooltip_text (favorite_button, favorite ? _("Remove from favorites") : _("Add to favorites"));
      gtk_widget_set_valign (favorite_button, GTK_ALIGN_CENTER);
      guint64 *revision = g_new (guint64, 1); *revision = request->revision;
      g_object_set_data_full (G_OBJECT (favorite_button), "artwork-id", g_strdup (id), g_free);
      g_object_set_data_full (G_OBJECT (favorite_button), "artwork-revision", revision, g_free);
      g_object_set_data (G_OBJECT (favorite_button), "artwork-favorite", GINT_TO_POINTER (favorite));
      g_signal_connect_object (favorite_button, "clicked", G_CALLBACK (favorite_clicked), self, 0);
      adw_action_row_add_suffix (row, favorite_button);
    }
    gtk_list_box_append (list, GTK_WIDGET (row));
  }
  lease_replace (self, history ? "history" : "artwork", history ? "history-next" : "artwork-next");
  if (!history) { g_free (self->artwork_next_cursor); self->artwork_next_cursor = g_strdup (cursor); }
  g_autofree char *message = history ? g_strdup_printf (_("Previous choices for %s. Activate one to prepare its preview."), self->selected)
                                   : g_strdup_printf (_("%u matching artwork choices. Select one to preview it for the chosen application."), total);
  gtk_label_set_text (status_label, g_variant_n_children (entries) ? message : _("No matching entries."));
  update_controls (self);
}

static void
refresh_icon_extras (NorviWorkflow *self, const char *section)
{
  if (self->wallpaper) return;
  if (g_str_equal (section, "history")) {
    if (!self->history_list || !self->selected || !norvi_manager_client_has (self->client, "icons.history.read.v1")) return;
    Request *request = request_new (self, "history"); request->index = ++self->history_serial;
    norvi_manager_client_call (self->client, norvi_manager_client_root (self->client), norvi_manager_client_interface (self->client),
                               "GetHistory", g_variant_new ("(s)", self->selected), G_VARIANT_TYPE ("(a(ssxo))"), NULL, icon_extra_ready, request);
  } else if (g_str_equal (section, "library")) {
    artwork_update_status (self, FALSE);
    artwork_request_page (self, FALSE);
  }
}

static void
icon_extra_refresh_clicked (GtkButton *button, NorviWorkflow *self)
{
  refresh_icon_extras (self, GTK_BUTTON (self->history_refresh) == button ? "history" : "library");
}

static void
artwork_search_changed (GtkSearchEntry *entry, NorviWorkflow *self)
{
  (void) entry; self->artwork_scroll_top = TRUE; refresh_icon_extras (self, "library");
}

static void
artwork_kind_changed (GtkDropDown *dropdown, GParamSpec *pspec, NorviWorkflow *self)
{
  (void) dropdown; (void) pspec; self->artwork_scroll_top = TRUE; refresh_icon_extras (self, "library");
}

void
norvi_workflow_set_ready (NorviWorkflow *self, gboolean ready)
{
  self->revalidating = FALSE; norvi_manager_client_set_ready (self->client, ready); update_controls (self);
}

void
norvi_workflow_set_revalidating (NorviWorkflow *self, gboolean revalidating)
{
  self->revalidating = revalidating; update_controls (self);
}

void
norvi_workflow_bind (NorviWorkflow *self, GDBusConnection *connection, const char *owner,
                      GVariant *capabilities, GVariant *limits, guint64 revision, gboolean ready)
{
  guint generation = norvi_manager_client_generation (self->client);
  self->revalidating = FALSE;
  /* A new revision may change what the application on screen allows: keep it
   * visible but hold its actions until its detail is re-read and validated. */
  if (!self->wallpaper && self->detail_shown) self->detail_stale = TRUE;
  norvi_manager_client_bind (self->client, connection, owner, capabilities, revision, ready);
  norvi_manager_client_set_limits (self->client, limits);
  if (generation != norvi_manager_client_generation (self->client)) {
    g_hash_table_remove_all (self->leases);
    self->selection_serial++; reset_prepared (self); g_clear_pointer (&self->library, g_free);
  }
  if (ready) { refresh_catalog (self); if (self->wallpaper) refresh_configuration (self); }
  if (ready && self->wallpaper && !self->library && !self->library_requested) self->library_refresh_pending = TRUE;
  if (ready && self->wallpaper_extra) norvi_wallpaper_extra_refresh (self->wallpaper_extra);
  if (ready && !self->wallpaper) {
    if (section_mapped (self, "library")) refresh_icon_extras (self, "library");
    if (section_mapped (self, "sets")) norvi_icon_plans_refresh (self->icon_plans);
    if (section_mapped (self, "health")) norvi_icon_health_refresh (self->icon_health);
  }
  update_controls (self);
}

static void
norvi_workflow_dispose (GObject *object)
{
  NorviWorkflow *self = NORVI_WORKFLOW (object);
  if (self->client) { norvi_workflow_clear (self); g_clear_object (&self->client); }
  picture_status_cancel (self);
  g_clear_object (&self->wallpaper_extra);
  g_clear_object (&self->icon_plans);
  g_clear_object (&self->icon_info);
  g_clear_object (&self->icon_health);
  g_clear_object (&self->input_cancellable);
  g_clear_pointer (&self->pages, g_hash_table_unref);
  if (self->wallpaper) g_clear_object (&self->picture);
  g_clear_object (&self->library_scroll);
  if (self->focus_check_source) { g_source_remove (self->focus_check_source); self->focus_check_source = 0; }
  g_clear_pointer (&self->selected_snapshot, item_free);
  g_clear_pointer (&self->preselect_id, g_free);
  if (self->library_thumb_source) { g_source_remove (self->library_thumb_source); self->library_thumb_source = 0; }
  if (self->library_wanted) { g_queue_free_full (self->library_wanted, g_object_unref); self->library_wanted = NULL; }
  g_clear_pointer (&self->library_loading_items, g_ptr_array_unref);
  g_clear_pointer (&self->library_op_batch, g_ptr_array_unref);
  g_clear_object (&self->library_store);
  if (self->bench_source) { g_source_remove (self->bench_source); self->bench_source = 0; }
  if (self->bench_clock) { g_clear_signal_handler (&self->bench_paint, self->bench_clock); g_clear_signal_handler (&self->bench_layout, self->bench_clock); g_clear_object (&self->bench_clock); }
  g_clear_pointer (&self->bench_frames, g_array_unref);
  g_clear_pointer (&self->leases, g_hash_table_unref);
  g_clear_pointer (&self->tile_previews, g_hash_table_unref);
  g_clear_weak_pointer (&self->library_adjustment);
  G_OBJECT_CLASS (norvi_workflow_parent_class)->dispose (object);
}

static void
norvi_workflow_finalize (GObject *object)
{
  NorviWorkflow *self = NORVI_WORKFLOW (object);
  g_free (self->library_cursor); g_free (self->library_next_cursor); g_free (self->library_current_id); g_ptr_array_unref (self->library_trail);
  g_ptr_array_unref (self->items); g_ptr_array_unref (self->cursor_trail); g_ptr_array_unref (self->feedback_labels); g_ptr_array_unref (self->progress_views);
  g_free (self->cursor); g_free (self->next_cursor); g_free (self->last_operation); g_free (self->last_code); g_free (self->feedback_text);
  g_free (self->library_target_uri); g_free (self->library_model_query);
  g_weak_ref_clear (&self->recovery_dialog);
  g_free (self->policy_id);
  g_free (self->artwork_next_cursor); g_hash_table_unref (self->artwork_textures);
  g_clear_pointer (&self->artwork_staging, g_ptr_array_unref); g_free (self->detail_shown);
  G_OBJECT_CLASS (norvi_workflow_parent_class)->finalize (object);
}

static void
norvi_workflow_class_init (NorviWorkflowClass *klass)
{
  GObjectClass *object = G_OBJECT_CLASS (klass); object->dispose = norvi_workflow_dispose; object->finalize = norvi_workflow_finalize;
  signals[SECTION_REQUESTED] = g_signal_new ("section-requested", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST,
                                            0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
  /* (message, timeout seconds): one transient notice replaces inline status text. */
  signals[TOAST_REQUESTED] = g_signal_new ("toast-requested", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST,
                                          0, NULL, NULL, NULL, G_TYPE_NONE, 2, G_TYPE_STRING, G_TYPE_UINT);
}

static void
norvi_workflow_init (NorviWorkflow *self)
{
  self->leases = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, (GDestroyNotify) g_ptr_array_unref);
  self->tile_previews = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, (GDestroyNotify) tile_preview_free);
  self->library_store = g_list_store_new (NORVI_TYPE_LIBRARY_PHOTO);
  self->library_wanted = g_queue_new ();
  self->library_loading_items = g_ptr_array_new_with_free_func (g_object_unref);
  self->pages = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_object_unref);
  self->items = g_ptr_array_new_with_free_func ((GDestroyNotify) item_free);
  self->artwork_textures = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_object_unref);
  self->library_trail = g_ptr_array_new_with_free_func (g_free);
  self->cursor_trail = g_ptr_array_new_with_free_func (g_free); self->feedback_labels = g_ptr_array_new (); self->progress_views = g_ptr_array_new_with_free_func ((GDestroyNotify) progress_view_free);
  self->input_cancellable = g_cancellable_new (); g_weak_ref_init (&self->recovery_dialog, NULL);
}

static void
progress_view_free (ProgressView *view)
{
  g_object_unref (view->box); g_free (view);
}

static void
progress_cancel_clicked (GtkButton *button, NorviWorkflow *self)
{
  (void) button; norvi_manager_client_cancel_active (self->client);
}

static void
update_progress (NorviWorkflow *self)
{
  g_autoptr(GVariant) progress = norvi_manager_client_dup_progress (self->client);
  gboolean active = FALSE, determinate = FALSE, cancel = FALSE, cancelling = FALSE, requested = FALSE;
  double fraction = 0; const char *message = "";
  g_variant_lookup (progress, "active", "b", &active); g_variant_lookup (progress, "fraction", "d", &fraction);
  g_variant_lookup (progress, "determinate", "b", &determinate); g_variant_lookup (progress, "cancel-enabled", "b", &cancel);
  g_variant_lookup (progress, "cancel-pending", "b", &cancelling); g_variant_lookup (progress, "cancel-requested", "b", &requested);
  g_variant_lookup (progress, "message", "&s", &message);
  for (guint i = 0; i < self->progress_views->len; i++) {
    ProgressView *view = g_ptr_array_index (self->progress_views, i);
    gtk_widget_set_visible (view->box, active && !self->quiet_operation);
    gtk_label_set_text (view->label, cancelling ? _("Requesting cancellation…") : requested ? _("Cancellation requested. Waiting for the result…") : *message ? message : _("Working…"));
    gtk_widget_set_visible (GTK_WIDGET (view->bar), determinate);
    gtk_progress_bar_set_fraction (view->bar, fraction);
    gtk_widget_set_visible (GTK_WIDGET (view->spinner), active && !determinate); gtk_spinner_set_spinning (view->spinner, active && !determinate);
    gtk_widget_set_sensitive (GTK_WIDGET (view->cancel), cancel); gtk_widget_set_visible (GTK_WIDGET (view->cancel), cancel || cancelling || requested);
  }
}

GtkWidget *
norvi_workflow_create_progress (NorviWorkflow *self)
{
  ProgressView *view = g_new0 (ProgressView, 1); view->box = g_object_ref_sink (gtk_box_new (GTK_ORIENTATION_VERTICAL, 8));
  GtkWidget *row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  view->spinner = GTK_SPINNER (gtk_spinner_new ()); gtk_box_append (GTK_BOX (row), GTK_WIDGET (view->spinner));
  view->label = GTK_LABEL (text_label (_("Working…"), NULL)); gtk_widget_set_hexpand (GTK_WIDGET (view->label), TRUE);
  view->cancel = GTK_BUTTON (action_button (self, _("Cancel"), G_CALLBACK (progress_cancel_clicked), FALSE));
  gtk_box_append (GTK_BOX (row), GTK_WIDGET (view->label)); gtk_box_append (GTK_BOX (row), GTK_WIDGET (view->cancel));
  gtk_box_append (GTK_BOX (view->box), row);
  view->bar = GTK_PROGRESS_BAR (gtk_progress_bar_new ()); gtk_box_append (GTK_BOX (view->box), GTK_WIDGET (view->bar));
  g_ptr_array_add (self->progress_views, view); update_progress (self); return view->box;
}

static void
client_state_changed (NorviManagerClient *client, NorviWorkflow *self)
{
  const char *message = norvi_manager_client_recovery_message (client);
  if (message) notify (self, message);
  update_progress (self); update_controls (self);
}

static void
client_operation_recovered (NorviManagerClient *client, const char *state,
                             const char *code, const char *message, NorviWorkflow *self)
{
  (void) client;
  g_free (self->last_operation); self->last_operation = g_strdup (state);
  g_free (self->last_code); self->last_code = g_strdup (code);
  notify (self, message); refresh_catalog (self); if (self->wallpaper) refresh_configuration (self);
}

static void
extra_operation_completed (NorviWallpaperExtra *extra, const char *state, const char *code,
                            const char *message, NorviWorkflow *self)
{
  (void) extra;
  g_free (self->last_operation); self->last_operation = g_strdup (state);
  g_free (self->last_code); self->last_code = g_strdup (code);
  if (!g_strcmp0 (state, "succeeded")) notify_saved (self, message); else notify (self, message);
  update_controls (self);
}

static void
extra_refresh_requested (NorviWallpaperExtra *extra, NorviWorkflow *self)
{
  (void) extra; refresh_catalog (self); if (self->wallpaper) refresh_configuration (self);
}

static void
comparison_asset_selected (NorviIconInfo *info, const char *asset, NorviWorkflow *self)
{
  (void) info; if (!self->updating && self->detail_ready && self->model_ready) show_asset (self, asset);
}

static void
comparison_draft_selected (NorviIconInfo *info, NorviWorkflow *self)
{
  (void) info; if (!self->updating && self->prepared) show_prepared_frame (self);
}

NorviWorkflow *
norvi_workflow_new (const char *panel_id)
{
  NorviWorkflow *self = g_object_new (NORVI_TYPE_WORKFLOW, NULL);
  self->wallpaper = g_str_equal (panel_id, "wallpaper");
  self->client = norvi_manager_client_new (self->wallpaper ? "/tech/norvi/WallpaperManager1" : "/tech/norvi/IconManager1",
                                          self->wallpaper ? "tech.norvi.WallpaperManager1" : "tech.norvi.IconManager1");
  g_signal_connect_object (self->client, "state-changed", G_CALLBACK (client_state_changed), self, 0);
  g_signal_connect_object (self->client, "operation-recovered", G_CALLBACK (client_operation_recovered), self, 0);
  if (self->wallpaper) {
    self->wallpaper_extra = norvi_wallpaper_extra_new (self->client);
    g_signal_connect_object (self->wallpaper_extra, "operation-completed", G_CALLBACK (extra_operation_completed), self, 0);
    g_signal_connect_object (self->wallpaper_extra, "snapshot-refresh-requested", G_CALLBACK (extra_refresh_requested), self, 0);
  } else {
    self->icon_health = norvi_icon_health_new (self->client);
    g_signal_connect_object (self->icon_health, "operation-completed", G_CALLBACK (extra_operation_completed), self, 0);
    g_signal_connect_object (self->icon_health, "snapshot-refresh-requested", G_CALLBACK (extra_refresh_requested), self, 0);
    self->icon_info = norvi_icon_info_new ();
    g_signal_connect_object (self->icon_info, "draft-selected", G_CALLBACK (comparison_draft_selected), self, 0);
    g_signal_connect_object (self->icon_info, "asset-selected", G_CALLBACK (comparison_asset_selected), self, 0);
    self->icon_plans = norvi_icon_plans_new (self->client);
    g_signal_connect_object (self->icon_plans, "operation-completed", G_CALLBACK (extra_operation_completed), self, 0);
    g_signal_connect_object (self->icon_plans, "snapshot-refresh-requested", G_CALLBACK (extra_refresh_requested), self, 0);
  }
  return self;
}

GVariant *
norvi_workflow_dup_state (NorviWorkflow *self)
{
  g_auto(GStrv) ids = g_new0 (char *, self->items->len + 1);
  for (guint i = 0; i < self->items->len; i++) ids[i] = g_strdup (((Item *) g_ptr_array_index (self->items, i))->id);
  Item *item = selected_item (self);
  return g_variant_ref_sink (g_variant_new ("(s^assubsssss)", self->wallpaper ? "wallpaper" : "icons", ids,
      self->selected ? self->selected : "", self->items->len, self->model_ready,
      self->last_operation ? self->last_operation : "", self->last_code ? self->last_code : "",
      self->wallpaper && item ? item->draft_uri : "", self->wallpaper && item ? item->draft_mode : "",
      self->feedback_text ? self->feedback_text : ""));
}

gboolean
norvi_workflow_select (NorviWorkflow *self, const char *id)
{
  if (self->wallpaper) {
    if (!self->monitors) return FALSE;
    for (GtkWidget *child = gtk_widget_get_first_child (GTK_WIDGET (self->monitors)); child; child = gtk_widget_get_next_sibling (child))
      if (!g_strcmp0 (g_object_get_data (G_OBJECT (child), "item-id"), id) && tile_child (child, "toggle")) {
        gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (tile_child (child, "toggle")), TRUE); return TRUE;
      }
    return FALSE;
  }
  if (self->suggestions) {
    for (guint i = 0; i < self->items->len; i++)
      if (!g_strcmp0 (((Item *) g_ptr_array_index (self->items, i))->id, id)) {
        if (g_strcmp0 (self->selected, id)) choose_application (self, id);
        return TRUE;
      }
    return !g_strcmp0 (self->selected, id);
  }
  if (!self->list) return FALSE;
  for (GtkWidget *child = gtk_widget_get_first_child (GTK_WIDGET (self->list)); child; child = gtk_widget_get_next_sibling (child))
    if (!g_strcmp0 (g_object_get_data (G_OBJECT (child), "item-id"), id)) {
      if (gtk_list_box_get_selected_row (self->list) != GTK_LIST_BOX_ROW (child)) gtk_list_box_select_row (self->list, GTK_LIST_BOX_ROW (child));
      return TRUE;
    }
  return FALSE;
}

static guint
list_count (gpointer list)
{
  guint count = 0;
  if (list) for (GtkWidget *child = gtk_widget_get_first_child (GTK_WIDGET (list)); child; child = gtk_widget_get_next_sibling (child)) count++;
  return count;
}

static guint
painted_count (GtkWidget *widget, guint depth)
{
  if (!widget || depth > 32) return 0;
  guint count = 0;
  GdkPaintable *paintable = GTK_IS_PICTURE (widget) ? gtk_picture_get_paintable (GTK_PICTURE (widget)) :
    GTK_IS_IMAGE (widget) && gtk_image_get_storage_type (GTK_IMAGE (widget)) == GTK_IMAGE_PAINTABLE ? gtk_image_get_paintable (GTK_IMAGE (widget)) : NULL;
  if (paintable && gdk_paintable_get_intrinsic_width (paintable) > 0 && gdk_paintable_get_intrinsic_height (paintable) > 0) count++;
  for (GtkWidget *child = gtk_widget_get_first_child (widget); child; child = gtk_widget_get_next_sibling (child)) count += painted_count (child, depth + 1);
  return count;
}

static void
bench_after_paint (GdkFrameClock *clock, NorviWorkflow *self)
{
  (void) clock; gint64 now = g_get_monotonic_time ();
  if (self->bench_last) { double ms = (now - self->bench_last) / 1000.0; g_array_append_val (self->bench_frames, ms); }
  self->bench_last = now;
}

static void
bench_layout (GdkFrameClock *clock, NorviWorkflow *self)
{
  (void) clock; self->bench_layouts++;
}

static int
bench_compare (gconstpointer a, gconstpointer b)
{
  double x = *(const double *) a, y = *(const double *) b; return x < y ? -1 : x > y;
}

static void
bench_finish (NorviWorkflow *self)
{
  if (self->bench_clock) {
    g_clear_signal_handler (&self->bench_paint, self->bench_clock); g_clear_signal_handler (&self->bench_layout, self->bench_clock);
    g_clear_object (&self->bench_clock);
  }
  guint n = self->bench_frames ? self->bench_frames->len : 0;
  if (n) {
    double *v = (double *) self->bench_frames->data, slow = 0;
    for (guint i = 0; i < n; i++) if (v[i] > 33.4) slow++;
    g_array_sort (self->bench_frames, bench_compare);
    self->bench_stats[0] = n; self->bench_stats[1] = v[n / 2]; self->bench_stats[2] = v[MIN (n - 1, (guint) (n * 0.95))];
    self->bench_stats[3] = v[n - 1]; self->bench_stats[4] = slow;
  }
  self->bench_stats[5] = (g_get_monotonic_time () - self->bench_started) / 1e6;
  self->bench_done = TRUE;
}

/* One simulated wheel notch every 100 ms from top to bottom, gliding exactly
 * like a real wheel, while every frame interval and layout pass is recorded. */
static gboolean
bench_step (gpointer data)
{
  NorviWorkflow *self = data; GtkAdjustment *adjustment = self->library_adjustment;
  if (!adjustment) { self->bench_source = 0; bench_finish (self); return G_SOURCE_REMOVE; }
  double value = gtk_adjustment_get_value (adjustment), page = gtk_adjustment_get_page_size (adjustment);
  gboolean gliding = self->library_scroll && adw_animation_get_state (self->library_scroll) == ADW_ANIMATION_PLAYING;
  double bottom = gtk_adjustment_get_upper (adjustment) - page - 1;
  if (value >= bottom && (!gliding || self->library_scroll_target >= bottom) &&
      !self->library_loading) {
    self->bench_source = 0; bench_finish (self); return G_SOURCE_REMOVE;
  }
  library_glide_to (self, (gliding ? self->library_scroll_target : value) + MAX (48.0, page / 8.0));
  return G_SOURCE_CONTINUE;
}

static gboolean
bench_start (NorviWorkflow *self)
{
  GtkWidget *anchor = self->library_grid ? GTK_WIDGET (self->library_grid) : NULL;
  GdkFrameClock *clock = anchor ? gtk_widget_get_frame_clock (anchor) : NULL;
  if (!clock || !self->library_adjustment || self->bench_source || !library_count (self) ||
      self->library_loading || norvi_manager_client_busy (self->client)) return FALSE;
  /* Like the old operation-based loader, start once visible thumbnails settle. */
  if (self->library_thumb_inflight || self->library_thumb_source || (self->library_wanted && !g_queue_is_empty (self->library_wanted))) return FALSE;
  if (!self->bench_frames) self->bench_frames = g_array_new (FALSE, FALSE, sizeof (double));
  g_array_set_size (self->bench_frames, 0); self->bench_layouts = 0; self->bench_last = 0; self->bench_done = FALSE;
  self->bench_started = g_get_monotonic_time ();
  self->bench_clock = g_object_ref (clock);
  self->bench_paint = g_signal_connect (clock, "after-paint", G_CALLBACK (bench_after_paint), self);
  self->bench_layout = g_signal_connect (clock, "layout", G_CALLBACK (bench_layout), self);
  self->bench_source = g_timeout_add (100, bench_step, self);
  return TRUE;
}

GVariant *
norvi_workflow_dup_details (NorviWorkflow *self)
{
  GVariantBuilder data; g_variant_builder_init (&data, G_VARIANT_TYPE_VARDICT);
  g_autoptr(GVariant) progress = norvi_manager_client_dup_progress (self->client);
  gboolean operation_active = FALSE, operation_cancel = FALSE, cancellation_requested = FALSE; double operation_fraction = 0;
  g_variant_lookup (progress, "active", "b", &operation_active); g_variant_lookup (progress, "fraction", "d", &operation_fraction);
  g_variant_lookup (progress, "cancel-enabled", "b", &operation_cancel); g_variant_lookup (progress, "cancel-requested", "b", &cancellation_requested);
  g_variant_builder_add (&data, "{sv}", "operation-active", g_variant_new_boolean (operation_active));
  g_variant_builder_add (&data, "{sv}", "operation-fraction", g_variant_new_double (operation_fraction));
  g_variant_builder_add (&data, "{sv}", "operation-cancel-enabled", g_variant_new_boolean (operation_cancel));
  g_variant_builder_add (&data, "{sv}", "cancellation-requested", g_variant_new_boolean (cancellation_requested));
  GdkPaintable *paintable = self->picture ? gtk_picture_get_paintable (self->picture) : NULL;
  g_variant_builder_add (&data, "{sv}", "picture-width", g_variant_new_int32 (self->picture ? gtk_widget_get_width (GTK_WIDGET (self->picture)) : 0));
  g_variant_builder_add (&data, "{sv}", "picture-height", g_variant_new_int32 (self->picture ? gtk_widget_get_height (GTK_WIDGET (self->picture)) : 0));
  g_variant_builder_add (&data, "{sv}", "texture-width", g_variant_new_int32 (paintable ? gdk_paintable_get_intrinsic_width (paintable) : 0));
  g_variant_builder_add (&data, "{sv}", "texture-height", g_variant_new_int32 (paintable ? gdk_paintable_get_intrinsic_height (paintable) : 0));
  g_variant_builder_add (&data, "{sv}", "picture-ready", g_variant_new_boolean (self->image_loaded));
  g_variant_builder_add (&data, "{sv}", "action-busy", g_variant_new_boolean (norvi_manager_client_busy (self->client) || self->operation_pending || self->input_pending));
  guint library_pictures = 0, library_visible = 0, library_visible_painted = 0; gboolean library_tail = FALSE;
  for (guint i = 0, n = library_count (self); i < n; i++) {
    g_autoptr(NorviLibraryPhoto) photo = g_list_model_get_item (G_LIST_MODEL (self->library_store), i);
    library_pictures += photo->texture != NULL; library_visible += photo->bound > 0;
    library_visible_painted += photo->bound > 0 && photo->texture; if (i + 1 == n) library_tail = photo->texture != NULL;
  }
  g_variant_builder_add (&data, "{sv}", "library-images", g_variant_new_uint32 (library_count (self)));
  g_variant_builder_add (&data, "{sv}", "library-pictures", g_variant_new_uint32 (library_pictures));
  g_variant_builder_add (&data, "{sv}", "library-visible", g_variant_new_uint32 (library_visible));
  g_variant_builder_add (&data, "{sv}", "library-visible-painted", g_variant_new_uint32 (library_visible_painted));
  g_variant_builder_add (&data, "{sv}", "library-tail-painted", g_variant_new_boolean (library_tail));
  if (self->bench_done) {
    static const char * const names[] = {"bench-frames","bench-p50-ms","bench-p95-ms","bench-max-ms","bench-slow-frames","bench-seconds"};
    for (guint i = 0; i < G_N_ELEMENTS (names); i++) g_variant_builder_add (&data, "{sv}", names[i], g_variant_new_double (self->bench_stats[i]));
    g_variant_builder_add (&data, "{sv}", "bench-layouts", g_variant_new_uint32 (self->bench_layouts));
  }
  g_variant_builder_add (&data, "{sv}", "display-tiles", g_variant_new_uint32 (self->wallpaper ? self->items->len : 0));
  g_variant_builder_add (&data, "{sv}", "display-pictures", g_variant_new_uint32 (self->monitors ? painted_count (GTK_WIDGET (self->monitors), 0) : 0));
  g_variant_builder_add (&data, "{sv}", "library-status", g_variant_new_string (self->library_status ? gtk_label_get_text (self->library_status) : ""));
  g_variant_builder_add (&data, "{sv}", "artwork-items", g_variant_new_uint32 (list_count (self->artwork_grid)));
  g_variant_builder_add (&data, "{sv}", "artwork-pictures", g_variant_new_uint32 (painted_count (GTK_WIDGET (self->artwork_grid), 0)));
  g_variant_builder_add (&data, "{sv}", "artwork-status", g_variant_new_string (self->artwork_status ? gtk_label_get_text (self->artwork_status) : ""));
  g_variant_builder_add (&data, "{sv}", "artwork-complete", g_variant_new_boolean (self->artwork_grid && !self->artwork_inflight && !self->artwork_pending &&
                                                                                !(self->artwork_next_cursor && *self->artwork_next_cursor)));
  g_variant_builder_add (&data, "{sv}", "history-items", g_variant_new_uint32 (list_count (self->history_list)));
  g_variant_builder_add (&data, "{sv}", "apply-enabled", g_variant_new_boolean (self->apply && gtk_widget_get_sensitive (GTK_WIDGET (self->apply))));
  g_variant_builder_add (&data, "{sv}", "prepared-reviewed", g_variant_new_boolean (self->prepared_preview_loaded));
  g_variant_builder_add (&data, "{sv}", "rotation-draft", g_variant_new_boolean (self->rotation_dirty));
  g_variant_builder_add (&data, "{sv}", "rotation-enabled", g_variant_new_boolean (self->rotation_current_enabled));
  return g_variant_ref_sink (g_variant_builder_end (&data));
}

static GtkButton *
response_button (GtkWidget *widget, const char *label, guint depth)
{
  if (!widget || depth > 32) return NULL;
  if (GTK_IS_BUTTON (widget) && !g_strcmp0 (gtk_button_get_label (GTK_BUTTON (widget)), label)) return GTK_BUTTON (widget);
  for (GtkWidget *child = gtk_widget_get_first_child (widget); child; child = gtk_widget_get_next_sibling (child)) {
    GtkButton *button = response_button (child, label, depth + 1); if (button) return button;
  }
  return NULL;
}

gboolean
norvi_workflow_exercise (NorviWorkflow *self, const char *action, const char *fixture)
{
  if (!g_strcmp0 (g_getenv ("NORVI_READINESS_TEST"), "1") && g_str_equal (action, "cancel")) {
    for (guint i = 0; i < self->progress_views->len; i++) {
      ProgressView *view = g_ptr_array_index (self->progress_views, i);
      if (gtk_widget_get_visible (GTK_WIDGET (view->cancel)) && gtk_widget_get_sensitive (GTK_WIDGET (view->cancel))) { g_signal_emit_by_name (view->cancel, "clicked"); return TRUE; }
    }
    return FALSE;
  }
  if (!g_strcmp0 (g_getenv ("NORVI_READINESS_TEST"), "1") && self->model_ready) {
    if (self->icon_health && (g_str_equal (action, "icon-health") || g_str_equal (action, "icon-health-ready") || g_str_equal (action, "icon-rescan"))) return norvi_icon_health_exercise (self->icon_health, action, fixture);
    if (self->icon_plans && g_str_has_prefix (action, "icon-plan-")) return norvi_icon_plans_exercise (self->icon_plans, action, fixture);
    if (self->wallpaper_extra && g_str_has_prefix (action, "wall-")) return norvi_wallpaper_extra_exercise (self->wallpaper_extra, action, fixture);
    if (g_str_equal (action, "display-rename") && fixture && self->monitors && !norvi_manager_client_busy (self->client)) {
      for (GtkWidget *tile = gtk_widget_get_first_child (GTK_WIDGET (self->monitors)); tile; tile = gtk_widget_get_next_sibling (tile))
        if (!g_strcmp0 (g_object_get_data (G_OBJECT (tile), "item-id"), self->selected) && g_object_get_data (G_OBJECT (tile), "can-name")) {
          tile_start_rename (tile, self);
          gtk_editable_set_text (GTK_EDITABLE (tile_child (tile, "name-entry")), fixture);
          g_signal_emit_by_name (tile_child (tile, "name-entry"), "activate"); return TRUE;
        }
      return FALSE;
    }
    if (g_str_equal (action, "library-bench")) return bench_start (self);
    if (g_str_equal (action, "search-text") && fixture && self->search) {
      if (!gtk_widget_has_focus (GTK_WIDGET (self->search)) && !search_has_focus (self)) gtk_widget_grab_focus (GTK_WIDGET (self->search));
      if (g_strcmp0 (gtk_editable_get_text (GTK_EDITABLE (self->search)), fixture)) gtk_editable_set_text (GTK_EDITABLE (self->search), fixture);
      return TRUE;
    }
    if (g_str_equal (action, "display-pictures"))
      return self->wallpaper && self->monitors && self->items->len > 0 && painted_count (GTK_WIDGET (self->monitors), 0) == self->items->len;
    if (!selected_item (self)) return FALSE;
    if (g_str_equal (action, "compare-current") && self->icon_info && self->prepared && self->prepared_preview_loaded && !norvi_manager_client_busy (self->client)) return norvi_icon_info_select_application_artwork (self->icon_info, "current");
    if (g_str_equal (action, "confirm")) {
      g_autoptr(AdwAlertDialog) dialog = g_weak_ref_get (&self->recovery_dialog);
      if (!dialog || !adw_alert_dialog_get_response_enabled (dialog, "confirm")) return FALSE;
      GtkButton *button = response_button (GTK_WIDGET (dialog), adw_alert_dialog_get_response_label (dialog, "confirm"), 0);
      if (!button || !gtk_widget_get_sensitive (GTK_WIDGET (button))) return FALSE;
      g_signal_emit_by_name (button, "clicked"); return TRUE;
    }
    if (g_str_equal (action, "library-pictures")) {
      for (guint i = 0, n = library_count (self); i < n; i++) {
        g_autoptr(NorviLibraryPhoto) photo = g_list_model_get_item (G_LIST_MODEL (self->library_store), i);
        if (photo->texture) return TRUE;
      }
      return FALSE;
    }
    if (g_str_equal (action, "library-next")) {
      guint n = library_count (self); if (!n || self->library_loading) return FALSE;
      gtk_grid_view_scroll_to (self->library_grid, n - 1, GTK_LIST_SCROLL_NONE, NULL); return TRUE;
    }
    if (g_str_equal (action, "artwork-pictures")) return painted_count (GTK_WIDGET (self->artwork_grid), 0) > 0;
    if (g_str_equal (action, "artwork-complete"))
      return self->artwork_grid && gtk_flow_box_get_child_at_index (self->artwork_grid, 0) && !self->artwork_inflight &&
             !self->artwork_pending && !(self->artwork_next_cursor && *self->artwork_next_cursor);
    if (g_str_equal (action, "library-choose-first") && self->library_grid && gtk_widget_get_sensitive (GTK_WIDGET (self->library_grid))) {
      if (!library_count (self)) return FALSE;
      g_signal_emit_by_name (self->library_grid, "activate", 0u); return TRUE;
    }
    if (g_str_equal (action, "artwork-choose-first") && self->artwork_grid && gtk_widget_get_sensitive (GTK_WIDGET (self->artwork_grid))) {
      GtkFlowBoxChild *tile = gtk_flow_box_get_child_at_index (self->artwork_grid, 0); if (!tile) return FALSE;
      g_signal_emit_by_name (self->artwork_grid, "child-activated", tile); return TRUE;
    }
    if (g_str_equal (action, "inspect")) {
      GdkPaintable *paintable = gtk_picture_get_paintable (self->picture);
      return self->image_loaded && paintable && gdk_paintable_get_intrinsic_width (paintable) > 0 &&
             gdk_paintable_get_intrinsic_height (paintable) > 0;
    }
    if (g_str_equal (action, "choose") && fixture && gtk_widget_get_sensitive (GTK_WIDGET (self->choose))) {
      g_autoptr(GFile) file = g_file_new_for_commandline_arg (fixture); choose_source (self, file, self->detail_revision); return TRUE;
    }
    if (g_str_equal (action, "library-thumbnails") && self->wallpaper && self->library && library_count (self) &&
        norvi_manager_client_has (self->client, "wallpaper.thumbnails.direct.v1")) {
      library_schedule_thumbnails (self); return TRUE;
    }
    if (g_str_equal (action, "library-thumbnails") && self->wallpaper && self->library && library_count (self) && !self->operation_pending && !norvi_manager_client_busy (self->client) &&
        norvi_manager_client_has (self->client, "wallpaper.thumbnails.v1")) {
      library_load_thumbnails (NULL, self); return TRUE;
    }
    GtkWidget *button = g_str_equal (action, "apply") ? GTK_WIDGET (self->apply) :
                        g_str_equal (action, "restore") ? GTK_WIDGET (self->restore) :
                        g_str_equal (action, "next") ? GTK_WIDGET (self->rotation_next) :
                        g_str_equal (action, "preview") ? GTK_WIDGET (self->preview_button) :
                        g_str_equal (action, "library") ? GTK_WIDGET (self->library_refresh) :
                        g_str_equal (action, "draft-preview") ? GTK_WIDGET (self->draft_preview) :
                        g_str_equal (action, "library-current") ? GTK_WIDGET (self->library_current) :
                        g_str_equal (action, "library-random") ? GTK_WIDGET (self->library_random) :
                        g_str_equal (action, "rotation-toggle") ? GTK_WIDGET (self->rotation_toggle) :
                        g_str_equal (action, "repair") ? GTK_WIDGET (self->repair) :
                        g_str_equal (action, "adopt") ? GTK_WIDGET (self->adopt) :
                        g_str_equal (action, "forget") ? GTK_WIDGET (self->forget) : NULL;
    if (button && gtk_widget_get_sensitive (button)) { g_signal_emit_by_name (button, "clicked"); return TRUE; }
  }
  return FALSE;
}
