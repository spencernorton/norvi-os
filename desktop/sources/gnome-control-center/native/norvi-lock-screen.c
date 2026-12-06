/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "norvi-lock-screen.h"

#include <gdk-pixbuf/gdk-pixbuf.h>
#include <glib/gi18n.h>
#include <json-glib/json-glib.h>
#include <libsoup/soup.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define LSS_SCHEMA_ID "org.gnome.shell.extensions.lock-screen-suite"
#define WS_SCHEMA_ID  "org.gnome.shell.extensions.wallpaper-suite"
#define MAX_MONITORS  4u

/* ---- Shared in-process texture cache so reopening Lock Screen is instant --- */

static GHashTable *lock_texture_cache;

static GdkTexture *
lock_cache_get (const char *uri)
{
  if (!lock_texture_cache || !uri || !*uri)
    return NULL;
  return g_hash_table_lookup (lock_texture_cache, uri);
}

static void
lock_cache_put (const char *uri, GdkTexture *texture)
{
  if (!uri || !*uri || !texture)
    return;
  if (!lock_texture_cache)
    lock_texture_cache = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_object_unref);
  if (g_hash_table_size (lock_texture_cache) >= 12)
    g_hash_table_remove_all (lock_texture_cache);
  g_hash_table_replace (lock_texture_cache, g_strdup (uri), g_object_ref (texture));
}

/* ---- Async scaled image decoder (off main thread, bounded memory) ---------- */

typedef struct {
  char *uri;
  int max_width;
  int max_height;
} DecodeSpec;

static void
decode_spec_free (DecodeSpec *spec)
{
  g_free (spec->uri);
  g_free (spec);
}

static void
decode_image_worker (GTask *task, gpointer source, gpointer task_data, GCancellable *cancellable)
{
  (void) source;
  DecodeSpec *spec = task_data;
  g_autoptr(GError) error = NULL;
  g_autoptr(GFile) file = g_str_has_prefix (spec->uri, "file://")
    ? g_file_new_for_uri (spec->uri)
    : g_file_new_for_path (spec->uri);
  g_autofree char *path = g_file_get_path (file);
  if (!path || !g_file_test (path, G_FILE_TEST_IS_REGULAR)) {
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "Image not found");
    return;
  }
  g_autoptr(GFileInputStream) stream = g_file_read (file, cancellable, &error);
  if (!stream) {
    g_task_return_error (task, g_steal_pointer (&error));
    return;
  }
  GdkPixbuf *pixbuf = gdk_pixbuf_new_from_stream_at_scale (G_INPUT_STREAM (stream),
                                                           spec->max_width, spec->max_height,
                                                           TRUE, cancellable, &error);
  if (!pixbuf) {
    g_task_return_error (task, g_steal_pointer (&error));
    return;
  }
  g_task_return_pointer (task, pixbuf, g_object_unref);
}

static GdkTexture *
decode_image_finish (GAsyncResult *result, GError **error)
{
  g_autoptr(GdkPixbuf) pixbuf = g_task_propagate_pointer (G_TASK (result), error);
  if (!pixbuf)
    return NULL;
  g_autoptr(GBytes) bytes = gdk_pixbuf_read_pixel_bytes (pixbuf);
  return gdk_memory_texture_new (gdk_pixbuf_get_width (pixbuf),
                                 gdk_pixbuf_get_height (pixbuf),
                                 gdk_pixbuf_get_has_alpha (pixbuf) ? GDK_MEMORY_R8G8B8A8 : GDK_MEMORY_R8G8B8,
                                 bytes,
                                 gdk_pixbuf_get_rowstride (pixbuf));
}

/* ---- NorviLockPreview: live GPU/Cairo blurred & dimmed wallpaper canvas ---- */

#define NORVI_TYPE_LOCK_PREVIEW (norvi_lock_preview_get_type ())
G_DECLARE_FINAL_TYPE (NorviLockPreview, norvi_lock_preview, NORVI, LOCK_PREVIEW, GtkWidget)

struct _NorviLockPreview {
  GtkWidget parent_instance;
  GdkTexture *texture;
  double aspect;
  int natural_width;
  float corner_radius;
  float blur_radius;
  float dim_percent;
};

G_DEFINE_FINAL_TYPE (NorviLockPreview, norvi_lock_preview, GTK_TYPE_WIDGET)

static GtkSizeRequestMode
norvi_lock_preview_get_request_mode (GtkWidget *widget)
{
  (void) widget;
  return GTK_SIZE_REQUEST_HEIGHT_FOR_WIDTH;
}

static void
norvi_lock_preview_measure (GtkWidget *widget, GtkOrientation orientation, int for_size,
                            int *minimum, int *natural, int *min_baseline, int *nat_baseline)
{
  NorviLockPreview *self = NORVI_LOCK_PREVIEW (widget);
  double ratio = CLAMP (self->aspect, 0.5, 4.0);
  int max_h = MAX (48, (int) lround (self->natural_width * 0.625));
  int cap_w = MAX (48, MIN (self->natural_width, (int) lround (max_h * ratio)));
  int min_w = MIN (cap_w, 112);
  if (orientation == GTK_ORIENTATION_HORIZONTAL) {
    *minimum = min_w;
    *natural = cap_w;
  } else if (for_size < 0) {
    int min_h = CLAMP ((int) lround (min_w / ratio), 48, max_h);
    int nat_h = CLAMP ((int) lround (cap_w / ratio), min_h, max_h);
    *minimum = min_h;
    *natural = nat_h;
  } else {
    int width = CLAMP (for_size, min_w, cap_w);
    *minimum = *natural = CLAMP ((int) lround (width / ratio), 48, max_h);
  }
  *min_baseline = *nat_baseline = -1;
}

static void
norvi_lock_preview_snapshot (GtkWidget *widget, GtkSnapshot *snapshot)
{
  NorviLockPreview *self = NORVI_LOCK_PREVIEW (widget);
  float w = (float) gtk_widget_get_width (widget);
  float h = (float) gtk_widget_get_height (widget);
  if (w < 1.0f || h < 1.0f)
    return;

  graphene_rect_t bounds = GRAPHENE_RECT_INIT (0, 0, w, h);
  GskRoundedRect clip;
  gsk_rounded_rect_init_from_rect (&clip, &bounds, self->corner_radius);
  gtk_snapshot_push_rounded_clip (snapshot, &clip);

  /* Clean deep backdrop when no image is available yet. */
  GskColorStop stops[2] = {
    { 0.0f, { 0.11f, 0.13f, 0.18f, 1.0f } },
    { 1.0f, { 0.07f, 0.08f, 0.11f, 1.0f } },
  };
  gtk_snapshot_append_linear_gradient (snapshot, &bounds,
                                       &GRAPHENE_POINT_INIT (0, 0),
                                       &GRAPHENE_POINT_INIT (w, h),
                                       stops, 2);

  if (self->texture) {
    float tw = (float) gdk_texture_get_width (self->texture);
    float th = (float) gdk_texture_get_height (self->texture);
    if (tw > 0.0f && th > 0.0f) {
      /* Scale blur proportionally to the preview width so dragging 0..80 reads
       * accurately on both the 480 px hero and 128 px monitor thumbnails. */
      float blur_px = self->blur_radius * (w / 960.0f);
      float pad = blur_px > 0.5f ? blur_px * 1.5f : 0.0f;
      float target_w = w + pad * 2.0f;
      float target_h = h + pad * 2.0f;
      float scale = MAX (target_w / tw, target_h / th);
      float draw_w = tw * scale;
      float draw_h = th * scale;
      graphene_rect_t tex_rect = GRAPHENE_RECT_INIT ((w - draw_w) * 0.5f, (h - draw_h) * 0.5f, draw_w, draw_h);

      if (blur_px > 0.5f) {
        GtkSnapshot *inner = gtk_snapshot_new ();
        gtk_snapshot_append_scaled_texture (inner, self->texture, GSK_SCALING_FILTER_LINEAR, &tex_rect);
        GskRenderNode *tex_node = gtk_snapshot_free_to_node (inner);
        if (tex_node) {
          GskRenderNode *blurred = gsk_blur_node_new (tex_node, blur_px);
          gtk_snapshot_append_node (snapshot, blurred);
          gsk_render_node_unref (blurred);
          gsk_render_node_unref (tex_node);
        }
      } else {
        gtk_snapshot_append_scaled_texture (snapshot, self->texture, GSK_SCALING_FILTER_LINEAR, &tex_rect);
      }
    }
  }

  /* Dim overlay matching Lock Screen Suite's lss-dim-overlay alpha. */
  float alpha = CLAMP (self->dim_percent / 100.0f, 0.0f, 0.90f);
  if (alpha > 0.001f) {
    GdkRGBA shade = { 0.0f, 0.0f, 0.0f, alpha };
    gtk_snapshot_append_color (snapshot, &shade, &bounds);
  }

  /* Crisp inner edge highlight for legibility on dark and light styles. */
  GdkRGBA border_colors[4] = {
    { 1.0f, 1.0f, 1.0f, 0.14f },
    { 1.0f, 1.0f, 1.0f, 0.14f },
    { 1.0f, 1.0f, 1.0f, 0.14f },
    { 1.0f, 1.0f, 1.0f, 0.14f },
  };
  float widths[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
  gtk_snapshot_append_border (snapshot, &clip, widths, border_colors);

  gtk_snapshot_pop (snapshot);
}

static void
norvi_lock_preview_dispose (GObject *object)
{
  NorviLockPreview *self = NORVI_LOCK_PREVIEW (object);
  g_clear_object (&self->texture);
  G_OBJECT_CLASS (norvi_lock_preview_parent_class)->dispose (object);
}

static void
norvi_lock_preview_class_init (NorviLockPreviewClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);
  object_class->dispose = norvi_lock_preview_dispose;
  widget_class->get_request_mode = norvi_lock_preview_get_request_mode;
  widget_class->measure = norvi_lock_preview_measure;
  widget_class->snapshot = norvi_lock_preview_snapshot;
}

static void
norvi_lock_preview_init (NorviLockPreview *self)
{
  self->aspect = 16.0 / 9.0;
  self->natural_width = 480;
  self->corner_radius = 14.0f;
  gtk_widget_set_overflow (GTK_WIDGET (self), GTK_OVERFLOW_HIDDEN);
}

static NorviLockPreview *
norvi_lock_preview_new (int natural_width, float corner_radius)
{
  NorviLockPreview *self = g_object_new (NORVI_TYPE_LOCK_PREVIEW, NULL);
  self->natural_width = natural_width;
  self->corner_radius = corner_radius;
  return self;
}

static void
norvi_lock_preview_set_texture (NorviLockPreview *self, GdkTexture *texture)
{
  if (self->texture == texture)
    return;
  g_set_object (&self->texture, texture);
  gtk_widget_queue_draw (GTK_WIDGET (self));
}

static void
norvi_lock_preview_set_effects (NorviLockPreview *self, float blur_radius, float dim_percent)
{
  if (fabsf (self->blur_radius - blur_radius) < 0.05f && fabsf (self->dim_percent - dim_percent) < 0.05f)
    return;
  self->blur_radius = blur_radius;
  self->dim_percent = dim_percent;
  gtk_widget_queue_draw (GTK_WIDGET (self));
}

/* ---- Monitor metadata ------------------------------------------------------ */

typedef struct {
  guint index; /* 0..3 -> wallpaper-monitor-(index+1) matching Mutter logical monitor index */
  gboolean is_primary;
  char *key;
  char *label;
  char *connector;
  char *fallback_uri;
  int x, y, width, height;
  NorviLockPreview *thumb;
  GtkToggleButton *toggle;
  GtkLabel *badge;
  char *loaded_uri;
  GCancellable *cancellable;
} MonitorSlot;

/* ---- Date format & delay presets ------------------------------------------ */

typedef struct {
  const char *format;
  const char *fallback_label;
} DatePreset;

static const DatePreset date_presets[] = {
  { "%A, %B %-d", "Wednesday, December 2" },
  { "%a, %b %-d", "Wed, Dec 2" },
  { "%B %-d, %Y", "December 2, 2026" },
  { "%Y-%m-%d",   "2026-12-02" },
};

static const struct { const char *value; const char *label; } weight_choices[] = {
  { "300", N_("Light") },
  { "400", N_("Regular") },
  { "500", N_("Medium") },
  { "600", N_("Semibold") },
  { "700", N_("Bold") },
};

static const struct { const char *value; const char *label; } unit_choices[] = {
  { "imperial", N_("Imperial (°F, mph)") },
  { "metric",   N_("Metric (°C, km/h)") },
};

static const struct { guint seconds; const char *label; } blank_choices[] = {
  { 60,   N_("1 minute") },
  { 120,  N_("2 minutes") },
  { 180,  N_("3 minutes") },
  { 240,  N_("4 minutes") },
  { 300,  N_("5 minutes") },
  { 480,  N_("8 minutes") },
  { 600,  N_("10 minutes") },
  { 720,  N_("12 minutes") },
  { 900,  N_("15 minutes") },
  { 1800, N_("30 minutes") },
  { 0,    N_("Never") },
};

static const struct { guint seconds; const char *label; } lock_delay_choices[] = {
  { 0,    N_("Screen Turns Off") },
  { 30,   N_("30 seconds") },
  { 60,   N_("1 minute") },
  { 120,  N_("2 minutes") },
  { 180,  N_("3 minutes") },
  { 300,  N_("5 minutes") },
  { 1800, N_("30 minutes") },
  { 3600, N_("1 hour") },
};

/* ---- Main NorviLockScreen widget ------------------------------------------ */

struct _NorviLockScreen {
  GtkBox parent_instance;
  AdwToastOverlay *toasts;
  GSettings *lss;          /* org.gnome.shell.extensions.lock-screen-suite (optional) */
  GSettings *ws;           /* org.gnome.shell.extensions.wallpaper-suite (optional) */
  GSettings *screensaver;  /* org.gnome.desktop.screensaver */
  GSettings *session;      /* org.gnome.desktop.session */
  GSettings *notifications;/* org.gnome.desktop.notifications */
  gboolean has_clock_enabled;
  gboolean updating;

  /* Live preview */
  NorviLockPreview *hero_preview;
  GtkBox *clock_overlay;
  GtkLabel *preview_time;
  GtkLabel *preview_date;
  GtkBox *preview_weather_box;
  GtkImage *preview_weather_icon;
  GtkLabel *preview_weather_label;
  GtkCssProvider *clock_css;
  guint clock_timer;
  GCancellable *hero_cancellable;
  char *hero_loaded_uri;

  /* Monitors */
  MonitorSlot monitors[MAX_MONITORS];
  guint monitor_count;
  guint selected_monitor;
  GtkWidget *monitor_strip;

  /* Wallpaper rows */
  AdwActionRow *wallpaper_row;
  GtkButton *wallpaper_clear_btn;
  AdwActionRow *apply_all_row;
  AdwActionRow *reset_all_row;

  /* Effects rows */
  AdwSwitchRow *blur_toggle;
  AdwActionRow *blur_row;
  GtkScale *blur_scale;
  GtkLabel *blur_value;
  int remembered_blur;
  GtkScale *dim_scale;
  GtkLabel *dim_value;

  /* Clock rows */
  AdwSwitchRow *clock_enabled_row;
  AdwSwitchRow *clock_24h_row;
  AdwSwitchRow *clock_seconds_row;
  AdwSwitchRow *clock_date_row;
  AdwComboRow *date_format_combo;
  AdwEntryRow *date_format_custom;
  AdwActionRow *clock_size_row;
  GtkScale *clock_size_scale;
  GtkLabel *clock_size_value;
  AdwComboRow *clock_weight_row;
  AdwActionRow *clock_spacing_row;
  GtkScale *clock_spacing_scale;
  GtkLabel *clock_spacing_value;
  AdwActionRow *clock_color_row;
  GtkColorDialogButton *clock_color_btn;

  /* Weather rows */
  AdwPreferencesGroup *weather_group;
  AdwSwitchRow *weather_enabled_row;
  AdwComboRow *weather_units_row;
  AdwEntryRow *place_search_row;
  AdwActionRow *place_current_row;
  GPtrArray *place_result_rows;
  SoupSession *soup;
  GCancellable *geocode_cancellable;
  AdwSwitchRow *atmo_enabled_row;
  AdwSwitchRow *atmo_animate_row;
  AdwActionRow *atmo_density_row;
  GtkScale *atmo_density_scale;
  GtkLabel *atmo_density_value;
  AdwSwitchRow *atmo_grading_row;
  AdwSwitchRow *atmo_lightning_row;
  AdwExpanderRow *weather_more_row;
  AdwSpinRow *weather_refresh_row;
  AdwSpinRow *weather_font_row;
  AdwSpinRow *weather_icon_row;
  AdwSpinRow *weather_lat_row;
  AdwSpinRow *weather_lon_row;

  /* System lock behavior rows */
  AdwComboRow *blank_delay_row;
  AdwSwitchRow *auto_lock_row;
  AdwComboRow *lock_delay_row;
  AdwSwitchRow *lock_suspend_row;
  AdwSwitchRow *lock_notifications_row;
};

G_DEFINE_FINAL_TYPE (NorviLockScreen, norvi_lock_screen, GTK_TYPE_BOX)

static void ensure_lock_screen_style (void)
{
  static gboolean loaded;
  GdkDisplay *display = gdk_display_get_default ();
  if (loaded || !display)
    return;
  g_autoptr(GtkCssProvider) provider = gtk_css_provider_new ();
  gtk_css_provider_load_from_string (provider,
    ".norvi-lock-hero-frame { border-radius: 14px; box-shadow: 0 8px 24px alpha(black, 0.28), 0 2px 6px alpha(black, 0.16); }\n"
    ".norvi-lock-weather-line { color: alpha(white, 0.92); text-shadow: 0 1px 6px rgba(0,0,0,0.5); }\n"
    "button.norvi-lock-monitor-card, button.norvi-lock-monitor-card:checked, button.norvi-lock-monitor-card:active {"
    " background: none; box-shadow: none; padding: 5px; border-radius: 11px; }\n"
    "button.norvi-lock-monitor-card:hover { background-color: alpha(currentColor, 0.05); }\n"
    "button.norvi-lock-monitor-card:checked .norvi-lock-thumb-frame { outline: 3px solid var(--accent-bg-color); outline-offset: 2px; border-radius: 8px; }\n"
    ".norvi-lock-slider-readout { font-variant-numeric: tabular-nums; min-width: 52px; }\n");
  gtk_style_context_add_provider_for_display (display, GTK_STYLE_PROVIDER (provider),
                                              GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
  loaded = TRUE;
}

static GSettings *
try_settings_new (const char *schema_id, GSettingsSchema **out_schema)
{
  GSettingsSchemaSource *src = g_settings_schema_source_get_default ();
  g_autoptr(GSettingsSchema) schema = src ? g_settings_schema_source_lookup (src, schema_id, TRUE) : NULL;
  if (!schema)
    return NULL;
  if (out_schema)
    *out_schema = g_settings_schema_ref (schema);
  return g_settings_new (schema_id);
}

static void
show_toast (NorviLockScreen *self, const char *message)
{
  if (!self->toasts || !message || !*message)
    return;
  AdwToast *toast = adw_toast_new (message);
  adw_toast_set_timeout (toast, 3);
  adw_toast_overlay_add_toast (self->toasts, toast);
}

/* ---- Weather condition helpers (matching Lock Screen Suite WMO table) ------ */

static const char *
wmo_condition_label (int code)
{
  if (code == 0) return _("Clear");
  if (code == 1) return _("Mostly clear");
  if (code == 2) return _("Partly cloudy");
  if (code == 3) return _("Overcast");
  if (code == 45 || code == 48) return _("Fog");
  if (code >= 51 && code <= 57) return _("Drizzle");
  if ((code >= 61 && code <= 67) || (code >= 80 && code <= 82)) return _("Rain");
  if ((code >= 71 && code <= 77) || code == 85 || code == 86) return _("Snow");
  if (code >= 95) return _("Thunderstorm");
  return _("Clear");
}

static const char *
wmo_condition_icon (int code, gboolean is_day)
{
  if (code == 0) return is_day ? "weather-clear-symbolic" : "weather-clear-night-symbolic";
  if (code == 1 || code == 2) return is_day ? "weather-few-clouds-symbolic" : "weather-few-clouds-night-symbolic";
  if (code == 3) return "weather-overcast-symbolic";
  if (code == 45 || code == 48) return "weather-fog-symbolic";
  if ((code >= 51 && code <= 67) || (code >= 80 && code <= 82)) return "weather-showers-symbolic";
  if ((code >= 71 && code <= 77) || code == 85 || code == 86) return "weather-snow-symbolic";
  if (code >= 95) return "weather-storm-symbolic";
  return is_day ? "weather-clear-symbolic" : "weather-clear-night-symbolic";
}

/* ---- Live Preview rendering ------------------------------------------------ */

static gboolean
selected_monitor_is_primary (NorviLockScreen *self)
{
  if (self->monitor_count == 0 || self->selected_monitor >= self->monitor_count)
    return TRUE;
  return self->monitors[self->selected_monitor].is_primary;
}

static gboolean
clock_is_enabled (NorviLockScreen *self)
{
  if (!self->lss)
    return TRUE;
  if (!self->has_clock_enabled)
    return TRUE;
  return g_settings_get_boolean (self->lss, "clock-enabled");
}

static void
sync_clock_overlay_visibility (NorviLockScreen *self)
{
  if (!self->clock_overlay)
    return;
  /* GNOME Shell's lock screen only places the clock and weather on the primary
   * display; secondary displays show only the blurred/dimmed wallpaper. */
  gtk_widget_set_visible (GTK_WIDGET (self->clock_overlay), selected_monitor_is_primary (self));
}

static void
update_preview_weather (NorviLockScreen *self)
{
  if (!self->preview_weather_box)
    return;
  if (!self->lss || !g_settings_get_boolean (self->lss, "weather-enabled")) {
    gtk_widget_set_visible (GTK_WIDGET (self->preview_weather_box), FALSE);
    return;
  }
  double lat = g_settings_get_double (self->lss, "weather-latitude");
  double lon = g_settings_get_double (self->lss, "weather-longitude");
  if (fabs (lat) < 0.0001 && fabs (lon) < 0.0001) {
    gtk_widget_set_visible (GTK_WIDGET (self->preview_weather_box), FALSE);
    return;
  }

  g_autofree char *payload = g_settings_get_string (self->lss, "weather-last-payload");
  g_autofree char *units = g_settings_get_string (self->lss, "weather-units");
  gboolean imperial = g_strcmp0 (units, "metric") != 0;
  const char *icon_name = "weather-clear-symbolic";
  g_autofree char *line = NULL;

  if (payload && *payload) {
    g_autoptr(JsonParser) parser = json_parser_new ();
    if (json_parser_load_from_data (parser, payload, -1, NULL)) {
      JsonNode *root = json_parser_get_root (parser);
      if (root && JSON_NODE_HOLDS_OBJECT (root)) {
        JsonObject *obj = json_node_get_object (root);
        double temp = json_object_get_double_member_with_default (obj, "temperature", 68.0);
        const char *unit = json_object_get_string_member_with_default (obj, "tempUnit", imperial ? "°F" : "°C");
        int code = (int) json_object_get_int_member_with_default (obj, "weatherCode", 0);
        gboolean is_day = json_object_get_boolean_member_with_default (obj, "isDay", TRUE);
        icon_name = wmo_condition_icon (code, is_day);
        if (json_object_has_member (obj, "tempMax") && json_object_has_member (obj, "tempMin")) {
          double hi = json_object_get_double_member (obj, "tempMax");
          double lo = json_object_get_double_member (obj, "tempMin");
          line = g_strdup_printf ("%.0f%s  %s  ·  H:%.0f° L:%.0f°", temp, unit, wmo_condition_label (code), hi, lo);
        } else {
          line = g_strdup_printf ("%.0f%s  %s", temp, unit, wmo_condition_label (code));
        }
      }
    }
  }
  if (!line)
    line = g_strdup (imperial ? "72°F  Clear" : "22°C  Clear");

  int icon_px = CLAMP ((int) lround (g_settings_get_int (self->lss, "weather-icon-size") * 0.5), 12, 26);
  gtk_image_set_from_icon_name (self->preview_weather_icon, icon_name);
  gtk_image_set_pixel_size (self->preview_weather_icon, icon_px);
  gtk_label_set_text (self->preview_weather_label, line);
  gtk_widget_set_visible (GTK_WIDGET (self->preview_weather_box), TRUE);
}

static void
update_preview_clock_text (NorviLockScreen *self)
{
  if (!self->preview_time)
    return;
  gboolean enabled = clock_is_enabled (self);
  gtk_widget_set_visible (GTK_WIDGET (self->preview_time), enabled);

  gboolean show_date = enabled && (!self->lss || g_settings_get_boolean (self->lss, "clock-show-date"));
  gtk_widget_set_visible (GTK_WIDGET (self->preview_date), show_date);
  if (!enabled)
    return;

  gboolean use_24h = !self->lss || g_settings_get_boolean (self->lss, "clock-24h");
  gboolean show_sec = self->lss && g_settings_get_boolean (self->lss, "clock-show-seconds");
  g_autoptr(GDateTime) now = g_date_time_new_now_local ();
  int h24 = g_date_time_get_hour (now);
  int h12 = h24 % 12;
  if (h12 == 0) h12 = 12;
  int min = g_date_time_get_minute (now);
  int sec = g_date_time_get_second (now);

  g_autofree char *time_str = NULL;
  if (use_24h)
    time_str = show_sec ? g_strdup_printf ("%02d:%02d:%02d", h24, min, sec)
                        : g_strdup_printf ("%02d:%02d", h24, min);
  else
    time_str = show_sec ? g_strdup_printf ("%d:%02d:%02d %s", h12, min, sec, h24 >= 12 ? "PM" : "AM")
                        : g_strdup_printf ("%d:%02d %s", h12, min, h24 >= 12 ? "PM" : "AM");
  gtk_label_set_text (self->preview_time, time_str);

  if (show_date) {
    g_autofree char *fmt = self->lss ? g_settings_get_string (self->lss, "clock-date-format") : g_strdup ("%A, %B %-d");
    g_autofree char *date_str = g_date_time_format (now, (fmt && *fmt) ? fmt : "%A, %B %-d");
    gtk_label_set_text (self->preview_date, date_str ? date_str : "");
  }
}

static void
update_preview_clock_style (NorviLockScreen *self)
{
  if (!self->clock_css)
    return;
  int font_size = self->lss ? g_settings_get_int (self->lss, "clock-font-size") : 112;
  g_autofree char *weight = self->lss ? g_settings_get_string (self->lss, "clock-font-weight") : g_strdup ("300");
  g_autofree char *color = self->lss ? g_settings_get_string (self->lss, "clock-color") : g_strdup ("#ffffff");
  double spacing = self->lss ? g_settings_get_double (self->lss, "clock-letter-spacing") : -2.0;
  int weather_font = self->lss ? g_settings_get_int (self->lss, "weather-font-size") : 44;

  /* Validate color so a half-typed CSS string cannot break preview rendering. */
  GdkRGBA parsed;
  const char *safe_color = (color && gdk_rgba_parse (&parsed, color)) ? color : "#ffffff";
  const char *safe_weight = (weight && *weight) ? weight : "300";

  int time_px = CLAMP ((int) lround (font_size * 0.36), 16, 76);
  int date_px = MAX (11, (int) lround (time_px / 3.8));
  double letter_px = spacing * 0.36;
  int weather_px = CLAMP ((int) lround (weather_font * 0.28), 10, 22);

  g_autofree char *css = g_strdup_printf (
    ".norvi-lock-preview-time { font-size: %dpx; font-weight: %s; color: %s;"
    " letter-spacing: %.2fpx; font-feature-settings: \"tnum\";"
    " text-shadow: 0 2px 10px rgba(0,0,0,0.48); }\n"
    ".norvi-lock-preview-date { font-size: %dpx; font-weight: %s; color: %s;"
    " letter-spacing: 0.4px; margin-top: 2px;"
    " text-shadow: 0 1px 6px rgba(0,0,0,0.48); }\n"
    ".norvi-lock-preview-weather { font-size: %dpx; color: %s;"
    " text-shadow: 0 1px 6px rgba(0,0,0,0.48); }\n",
    time_px, safe_weight, safe_color, letter_px,
    date_px, safe_weight, safe_color,
    weather_px, safe_color);
  gtk_css_provider_load_from_string (self->clock_css, css);
}

static gboolean
clock_tick_cb (gpointer data)
{
  NorviLockScreen *self = NORVI_LOCK_SCREEN (data);
  if (!gtk_widget_get_mapped (GTK_WIDGET (self)) || !clock_is_enabled (self) || !selected_monitor_is_primary (self)) {
    self->clock_timer = 0;
    return G_SOURCE_REMOVE;
  }
  update_preview_clock_text (self);
  return G_SOURCE_CONTINUE;
}

static void
sync_clock_timer (NorviLockScreen *self)
{
  gboolean want = gtk_widget_get_mapped (GTK_WIDGET (self)) &&
                  clock_is_enabled (self) &&
                  selected_monitor_is_primary (self);
  if (want && !self->clock_timer)
    self->clock_timer = g_timeout_add_seconds (1, clock_tick_cb, self);
  else if (!want && self->clock_timer) {
    g_source_remove (self->clock_timer);
    self->clock_timer = 0;
  }
}

/* ---- Effective wallpaper URI resolution & async texture loading ------------ */

static char *
slot_custom_uri (NorviLockScreen *self, guint index)
{
  if (self->lss && index < self->monitor_count) {
    g_autofree char *v = g_settings_get_string (self->lss, self->monitors[index].key);
    if (v && *v)
      return g_steal_pointer (&v);
  }
  return NULL;
}

static char *
slot_effective_uri (NorviLockScreen *self, guint index)
{
  char *custom = slot_custom_uri (self, index);
  if (custom)
    return custom;
  if (index < self->monitor_count && self->monitors[index].fallback_uri && *self->monitors[index].fallback_uri)
    return g_strdup (self->monitors[index].fallback_uri);
  if (self->screensaver) {
    g_autofree char *ss = g_settings_get_string (self->screensaver, "picture-uri");
    if (ss && *ss)
      return g_steal_pointer (&ss);
  }
  return NULL;
}

typedef struct {
  GWeakRef panel;
  guint slot_index;
  gboolean is_hero;
  char *uri;
} LoadTarget;

static void
load_target_free (LoadTarget *target)
{
  g_weak_ref_clear (&target->panel);
  g_free (target->uri);
  g_free (target);
}

static void
preview_image_loaded (GObject *source, GAsyncResult *result, gpointer data)
{
  (void) source;
  LoadTarget *target = data;
  g_autoptr(GError) error = NULL;
  g_autoptr(GdkTexture) texture = decode_image_finish (result, &error);
  g_autoptr(NorviLockScreen) self = g_weak_ref_get (&target->panel);
  if (self && texture) {
    lock_cache_put (target->uri, texture);
    if (target->is_hero && g_strcmp0 (self->hero_loaded_uri, target->uri) == 0) {
      norvi_lock_preview_set_texture (self->hero_preview, texture);
    } else if (!target->is_hero && target->slot_index < self->monitor_count) {
      MonitorSlot *slot = &self->monitors[target->slot_index];
      if (slot->thumb && g_strcmp0 (slot->loaded_uri, target->uri) == 0)
        norvi_lock_preview_set_texture (slot->thumb, texture);
    }
  }
  load_target_free (target);
}

static void
load_preview_uri (NorviLockScreen *self, guint slot_index, gboolean is_hero, const char *uri)
{
  NorviLockPreview *widget = is_hero ? self->hero_preview : self->monitors[slot_index].thumb;
  if (!widget)
    return;

  char **tracked_uri = is_hero ? &self->hero_loaded_uri : &self->monitors[slot_index].loaded_uri;
  GCancellable **tracked_cancel = is_hero ? &self->hero_cancellable : &self->monitors[slot_index].cancellable;

  if (!uri || !*uri) {
    if (*tracked_cancel) g_cancellable_cancel (*tracked_cancel);
    g_clear_object (tracked_cancel);
    g_clear_pointer (tracked_uri, g_free);
    norvi_lock_preview_set_texture (widget, NULL);
    return;
  }

  GdkTexture *cached = lock_cache_get (uri);
  if (cached) {
    if (*tracked_cancel) g_cancellable_cancel (*tracked_cancel);
    g_clear_object (tracked_cancel);
    g_free (*tracked_uri); *tracked_uri = g_strdup (uri);
    norvi_lock_preview_set_texture (widget, cached);
    return;
  }

  if (g_strcmp0 (*tracked_uri, uri) == 0 && *tracked_cancel && !g_cancellable_is_cancelled (*tracked_cancel))
    return;

  if (*tracked_cancel) g_cancellable_cancel (*tracked_cancel);
  g_clear_object (tracked_cancel);
  *tracked_cancel = g_cancellable_new ();
  g_free (*tracked_uri); *tracked_uri = g_strdup (uri);

  LoadTarget *target = g_new0 (LoadTarget, 1);
  g_weak_ref_init (&target->panel, self);
  target->slot_index = slot_index;
  target->is_hero = is_hero;
  target->uri = g_strdup (uri);

  DecodeSpec *spec = g_new0 (DecodeSpec, 1);
  spec->uri = g_strdup (uri);
  /* Decode once at hero HiDPI resolution so switching displays reuses the sharp
   * cached texture immediately without a lower-res thumbnail bleed. */
  spec->max_width = 960;
  spec->max_height = 540;

  GTask *task = g_task_new (NULL, *tracked_cancel, preview_image_loaded, target);
  g_task_set_task_data (task, spec, (GDestroyNotify) decode_spec_free);
  g_task_run_in_thread (task, decode_image_worker);
  g_object_unref (task);
}

/* ---- Sync all UI controls from GSettings ----------------------------------- */

static char *
pretty_wallpaper_name (const char *uri)
{
  if (!uri || !*uri)
    return g_strdup (_("Matching desktop wallpaper"));
  g_autoptr(GFile) file = g_str_has_prefix (uri, "file://")
    ? g_file_new_for_uri (uri)
    : g_file_new_for_path (uri);
  g_autofree char *base = g_file_get_basename (file);
  return base ? g_steal_pointer (&base) : g_strdup (uri);
}

static void
sync_effects_to_previews (NorviLockScreen *self)
{
  float blur = self->lss ? (float) g_settings_get_int (self->lss, "wallpaper-blur-radius") : 20.0f;
  float dim = self->lss ? (float) g_settings_get_int (self->lss, "wallpaper-dim-percent") : 35.0f;
  norvi_lock_preview_set_effects (self->hero_preview, blur, dim);
  for (guint i = 0; i < self->monitor_count; i++) {
    if (self->monitors[i].thumb)
      norvi_lock_preview_set_effects (self->monitors[i].thumb, blur, dim);
  }
}

static void
sync_wallpaper_ui (NorviLockScreen *self)
{
  if (self->selected_monitor >= self->monitor_count)
    self->selected_monitor = 0;

  MonitorSlot *active = &self->monitors[self->selected_monitor];
  double new_aspect = (double) MAX (active->width, 1) / (double) MAX (active->height, 1);
  if (fabs (self->hero_preview->aspect - new_aspect) > 0.005) {
    self->hero_preview->aspect = new_aspect;
    gtk_widget_queue_resize (GTK_WIDGET (self->hero_preview));
  }

  g_autofree char *active_custom = slot_custom_uri (self, self->selected_monitor);
  g_autofree char *active_effective = slot_effective_uri (self, self->selected_monitor);
  load_preview_uri (self, self->selected_monitor, TRUE, active_effective);

  gboolean any_custom = FALSE;
  for (guint i = 0; i < self->monitor_count; i++) {
    g_autofree char *c = slot_custom_uri (self, i);
    g_autofree char *eff = slot_effective_uri (self, i);
    if (c && *c) any_custom = TRUE;
    if (self->monitors[i].thumb)
      load_preview_uri (self, i, FALSE, eff);
    if (self->monitors[i].badge) {
      gboolean custom = (c && *c);
      if (self->monitors[i].is_primary && self->monitor_count > 1)
        gtk_label_set_text (self->monitors[i].badge, custom ? _("Primary · Custom") : _("Primary · Desktop"));
      else
        gtk_label_set_text (self->monitors[i].badge, custom ? _("Custom") : _("Desktop"));
    }
  }
  sync_clock_overlay_visibility (self);
  sync_clock_timer (self);

  if (self->wallpaper_row) {
    if (self->monitor_count > 1) {
      g_autofree char *title = g_strdup_printf (_("%s Wallpaper"), active->label);
      adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->wallpaper_row), title);
    } else {
      adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->wallpaper_row), _("Lock Screen Wallpaper"));
    }
    g_autofree char *sub = NULL;
    if (self->lss)
      sub = pretty_wallpaper_name (active_custom);
    else {
      g_autofree char *ss = self->screensaver ? g_settings_get_string (self->screensaver, "picture-uri") : NULL;
      sub = pretty_wallpaper_name (ss);
    }
    adw_action_row_set_subtitle (self->wallpaper_row, sub);
  }
  if (self->wallpaper_clear_btn)
    gtk_widget_set_sensitive (GTK_WIDGET (self->wallpaper_clear_btn), active_custom != NULL);
  if (self->apply_all_row)
    gtk_widget_set_visible (GTK_WIDGET (self->apply_all_row),
                            self->lss != NULL && self->monitor_count > 1 && active_custom != NULL);
  if (self->reset_all_row)
    gtk_widget_set_visible (GTK_WIDGET (self->reset_all_row),
                            self->lss != NULL && any_custom);
}

static void
sync_lss_controls (NorviLockScreen *self)
{
  if (!self->lss)
    return;

  self->updating = TRUE;

  /* Effects */
  int blur = g_settings_get_int (self->lss, "wallpaper-blur-radius");
  if (blur > 0)
    self->remembered_blur = blur;
  adw_switch_row_set_active (self->blur_toggle, blur > 0);
  gtk_range_set_value (GTK_RANGE (self->blur_scale), blur);
  gtk_widget_set_visible (GTK_WIDGET (self->blur_row), blur > 0);
  g_autofree char *blur_txt = g_strdup_printf ("%d px", blur);
  gtk_label_set_text (self->blur_value, blur_txt);

  int dim = g_settings_get_int (self->lss, "wallpaper-dim-percent");
  gtk_range_set_value (GTK_RANGE (self->dim_scale), dim);
  g_autofree char *dim_txt = g_strdup_printf ("%d%%", dim);
  gtk_label_set_text (self->dim_value, dim_txt);

  /* Clock */
  gboolean clock_on = clock_is_enabled (self);
  if (self->clock_enabled_row)
    adw_switch_row_set_active (self->clock_enabled_row, clock_on);
  gboolean show_date = g_settings_get_boolean (self->lss, "clock-show-date");
  adw_switch_row_set_active (self->clock_24h_row, g_settings_get_boolean (self->lss, "clock-24h"));
  adw_switch_row_set_active (self->clock_seconds_row, g_settings_get_boolean (self->lss, "clock-show-seconds"));
  adw_switch_row_set_active (self->clock_date_row, show_date);

  gtk_widget_set_visible (GTK_WIDGET (self->clock_24h_row), clock_on);
  gtk_widget_set_visible (GTK_WIDGET (self->clock_seconds_row), clock_on);
  gtk_widget_set_visible (GTK_WIDGET (self->clock_date_row), clock_on);
  gtk_widget_set_visible (GTK_WIDGET (self->date_format_combo), clock_on && show_date);

  g_autofree char *date_fmt = g_settings_get_string (self->lss, "clock-date-format");
  guint preset_idx = G_N_ELEMENTS (date_presets); /* "Custom…" */
  for (guint i = 0; i < G_N_ELEMENTS (date_presets); i++) {
    if (g_strcmp0 (date_fmt, date_presets[i].format) == 0) {
      preset_idx = i;
      break;
    }
  }
  adw_combo_row_set_selected (self->date_format_combo, preset_idx);
  if (g_strcmp0 (gtk_editable_get_text (GTK_EDITABLE (self->date_format_custom)), date_fmt ? date_fmt : "") != 0)
    gtk_editable_set_text (GTK_EDITABLE (self->date_format_custom), date_fmt ? date_fmt : "");
  gtk_widget_set_visible (GTK_WIDGET (self->date_format_custom),
                          clock_on && show_date && preset_idx == G_N_ELEMENTS (date_presets));

  int clock_size = g_settings_get_int (self->lss, "clock-font-size");
  gtk_range_set_value (GTK_RANGE (self->clock_size_scale), clock_size);
  g_autofree char *size_txt = g_strdup_printf ("%d px", clock_size);
  gtk_label_set_text (self->clock_size_value, size_txt);
  gtk_widget_set_visible (GTK_WIDGET (self->clock_size_row), clock_on);

  g_autofree char *weight = g_settings_get_string (self->lss, "clock-font-weight");
  guint w_idx = 0;
  for (guint i = 0; i < G_N_ELEMENTS (weight_choices); i++) {
    if (g_strcmp0 (weight, weight_choices[i].value) == 0) { w_idx = i; break; }
  }
  adw_combo_row_set_selected (self->clock_weight_row, w_idx);
  gtk_widget_set_visible (GTK_WIDGET (self->clock_weight_row), clock_on);

  double spacing = g_settings_get_double (self->lss, "clock-letter-spacing");
  gtk_range_set_value (GTK_RANGE (self->clock_spacing_scale), spacing);
  g_autofree char *sp_txt = g_strdup_printf ("%.1f px", spacing);
  gtk_label_set_text (self->clock_spacing_value, sp_txt);
  gtk_widget_set_visible (GTK_WIDGET (self->clock_spacing_row), clock_on);

  g_autofree char *color = g_settings_get_string (self->lss, "clock-color");
  GdkRGBA rgba = { 1.0f, 1.0f, 1.0f, 1.0f };
  if (color) gdk_rgba_parse (&rgba, color);
  gtk_color_dialog_button_set_rgba (self->clock_color_btn, &rgba);
  gtk_widget_set_visible (GTK_WIDGET (self->clock_color_row), clock_on);

  /* Weather & Atmosphere */
  gboolean weather_on = g_settings_get_boolean (self->lss, "weather-enabled");
  gboolean atmo_on = g_settings_get_boolean (self->lss, "weather-atmosphere");
  adw_switch_row_set_active (self->weather_enabled_row, weather_on);

  g_autofree char *units = g_settings_get_string (self->lss, "weather-units");
  adw_combo_row_set_selected (self->weather_units_row, g_strcmp0 (units, "metric") == 0 ? 1 : 0);

  g_autofree char *place_name = g_settings_get_string (self->lss, "weather-location-name");
  double lat = g_settings_get_double (self->lss, "weather-latitude");
  double lon = g_settings_get_double (self->lss, "weather-longitude");
  g_autofree char *loc_sub = NULL;
  if (place_name && *place_name)
    loc_sub = g_strdup_printf ("%s (%.3f, %.3f)", place_name, lat, lon);
  else if (fabs (lat) > 0.0001 || fabs (lon) > 0.0001)
    loc_sub = g_strdup_printf ("%.4f, %.4f", lat, lon);
  else
    loc_sub = g_strdup (_("Not set — search for a place to enable forecasts"));
  adw_action_row_set_subtitle (self->place_current_row, loc_sub);

  adw_switch_row_set_active (self->atmo_enabled_row, atmo_on);
  adw_switch_row_set_active (self->atmo_animate_row, g_settings_get_boolean (self->lss, "weather-show-animation"));
  int density = g_settings_get_int (self->lss, "weather-atmosphere-density");
  gtk_range_set_value (GTK_RANGE (self->atmo_density_scale), density);
  g_autofree char *dens_txt = g_strdup_printf ("%d%%", density);
  gtk_label_set_text (self->atmo_density_value, dens_txt);
  adw_switch_row_set_active (self->atmo_grading_row, g_settings_get_boolean (self->lss, "weather-grading"));
  adw_switch_row_set_active (self->atmo_lightning_row, g_settings_get_boolean (self->lss, "weather-lightning"));

  adw_spin_row_set_value (self->weather_refresh_row, g_settings_get_int (self->lss, "weather-refresh-minutes"));
  adw_spin_row_set_value (self->weather_font_row, g_settings_get_int (self->lss, "weather-font-size"));
  adw_spin_row_set_value (self->weather_icon_row, g_settings_get_int (self->lss, "weather-icon-size"));
  adw_spin_row_set_value (self->weather_lat_row, lat);
  adw_spin_row_set_value (self->weather_lon_row, lon);

  gtk_widget_set_visible (GTK_WIDGET (self->weather_units_row), weather_on);
  gtk_widget_set_visible (GTK_WIDGET (self->place_search_row), weather_on);
  gtk_widget_set_visible (GTK_WIDGET (self->place_current_row), weather_on);
  gtk_widget_set_visible (GTK_WIDGET (self->atmo_enabled_row), weather_on);
  gtk_widget_set_visible (GTK_WIDGET (self->atmo_animate_row), weather_on && atmo_on);
  gtk_widget_set_visible (GTK_WIDGET (self->atmo_density_row), weather_on && atmo_on);
  gtk_widget_set_visible (GTK_WIDGET (self->atmo_grading_row), weather_on && atmo_on);
  gtk_widget_set_visible (GTK_WIDGET (self->atmo_lightning_row), weather_on && atmo_on);
  gtk_widget_set_visible (GTK_WIDGET (self->weather_more_row), weather_on);

  self->updating = FALSE;

  sync_effects_to_previews (self);
  update_preview_clock_style (self);
  update_preview_clock_text (self);
  update_preview_weather (self);
  sync_clock_timer (self);
}

static void
sync_system_lock_controls (NorviLockScreen *self)
{
  self->updating = TRUE;
  if (self->session && self->blank_delay_row) {
    guint idle = g_settings_get_uint (self->session, "idle-delay");
    guint idx = G_N_ELEMENTS (blank_choices) - 1;
    for (guint i = 0; i < G_N_ELEMENTS (blank_choices); i++) {
      if (blank_choices[i].seconds == idle) { idx = i; break; }
    }
    adw_combo_row_set_selected (self->blank_delay_row, idx);
  }
  if (self->screensaver && self->lock_delay_row) {
    guint delay = g_settings_get_uint (self->screensaver, "lock-delay");
    guint idx = 0;
    for (guint i = 0; i < G_N_ELEMENTS (lock_delay_choices); i++) {
      if (lock_delay_choices[i].seconds == delay) { idx = i; break; }
    }
    adw_combo_row_set_selected (self->lock_delay_row, idx);
  }
  self->updating = FALSE;
}

/* ---- User interaction callbacks -------------------------------------------- */

static void
lock_now_dbus_done (GObject *source, GAsyncResult *res, gpointer data)
{
  (void) data;
  g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), res, &error);
  if (!reply && !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
    const char *argv[] = { "loginctl", "lock-session", NULL };
    g_autoptr(GError) sub_err = NULL;
    g_autoptr(GSubprocess) proc = g_subprocess_newv (argv, G_SUBPROCESS_FLAGS_NONE, &sub_err);
    (void) proc;
  }
}

static void
lock_now_clicked (GtkButton *button, NorviLockScreen *self)
{
  (void) button; (void) self;
  g_autoptr(GError) error = NULL;
  g_autoptr(GDBusConnection) bus = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, &error);
  if (bus) {
    g_dbus_connection_call (bus, "org.gnome.ScreenSaver", "/org/gnome/ScreenSaver",
                            "org.gnome.ScreenSaver", "Lock", NULL, NULL,
                            G_DBUS_CALL_FLAGS_NONE, 3000, NULL, lock_now_dbus_done, NULL);
  } else {
    const char *argv[] = { "loginctl", "lock-session", NULL };
    g_autoptr(GSubprocess) proc = g_subprocess_newv (argv, G_SUBPROCESS_FLAGS_NONE, NULL);
    (void) proc;
  }
}

static void
set_monitor_wallpaper_uri (NorviLockScreen *self, guint index, const char *uri)
{
  if (self->lss && index < self->monitor_count) {
    g_settings_set_string (self->lss, self->monitors[index].key, uri ? uri : "");
  } else if (self->screensaver && uri && *uri) {
    g_settings_set_string (self->screensaver, "picture-uri", uri);
  }
  sync_wallpaper_ui (self);
}

static void
wallpaper_file_chosen (GObject *source, GAsyncResult *result, gpointer data)
{
  NorviLockScreen *self = NORVI_LOCK_SCREEN (data);
  g_autoptr(GError) error = NULL;
  g_autoptr(GFile) file = gtk_file_dialog_open_finish (GTK_FILE_DIALOG (source), result, &error);
  if (file) {
    g_autofree char *uri = g_file_get_uri (file);
    set_monitor_wallpaper_uri (self, self->selected_monitor, uri);
    show_toast (self, _("Lock screen wallpaper updated"));
  }
  g_object_unref (self);
}

static void
choose_wallpaper_clicked (GtkButton *button, NorviLockScreen *self)
{
  (void) button;
  g_autoptr(GtkFileDialog) dialog = gtk_file_dialog_new ();
  if (self->monitor_count > 1) {
    g_autofree char *title = g_strdup_printf (_("Lock Screen Wallpaper — %s"),
                                              self->monitors[self->selected_monitor].label);
    gtk_file_dialog_set_title (dialog, title);
  } else {
    gtk_file_dialog_set_title (dialog, _("Choose Lock Screen Wallpaper"));
  }

  g_autoptr(GtkFileFilter) filter = gtk_file_filter_new ();
  gtk_file_filter_set_name (filter, _("Images"));
  gtk_file_filter_add_mime_type (filter, "image/png");
  gtk_file_filter_add_mime_type (filter, "image/jpeg");
  gtk_file_filter_add_mime_type (filter, "image/webp");
  gtk_file_filter_add_mime_type (filter, "image/avif");
  g_autoptr(GListStore) filters = g_list_store_new (GTK_TYPE_FILE_FILTER);
  g_list_store_append (filters, filter);
  gtk_file_dialog_set_filters (dialog, G_LIST_MODEL (filters));

  /* Start in current lock wallpaper folder -> Wallpaper Suite folder -> Pictures. */
  g_autofree char *current = slot_custom_uri (self, self->selected_monitor);
  g_autoptr(GFile) initial = NULL;
  if (current && *current) {
    g_autoptr(GFile) cur = g_file_new_for_uri (current);
    initial = g_file_get_parent (cur);
  }
  if (!initial && self->ws) {
    g_autofree char *folder = g_settings_get_string (self->ws, "wallpaper-folder");
    if (folder && *folder && g_file_test (folder, G_FILE_TEST_IS_DIR))
      initial = g_file_new_for_path (folder);
  }
  if (!initial) {
    const char *pics = g_get_user_special_dir (G_USER_DIRECTORY_PICTURES);
    if (pics && g_file_test (pics, G_FILE_TEST_IS_DIR))
      initial = g_file_new_for_path (pics);
  }
  if (initial)
    gtk_file_dialog_set_initial_folder (dialog, initial);

  GtkWindow *win = GTK_WINDOW (gtk_widget_get_root (GTK_WIDGET (self)));
  gtk_file_dialog_open (dialog, win, NULL, wallpaper_file_chosen, g_object_ref (self));
}

static void
clear_wallpaper_clicked (GtkButton *button, NorviLockScreen *self)
{
  (void) button;
  set_monitor_wallpaper_uri (self, self->selected_monitor, "");
  show_toast (self, _("Using desktop wallpaper"));
}

static void
apply_all_clicked (GtkButton *button, NorviLockScreen *self)
{
  (void) button;
  if (!self->lss)
    return;
  g_autofree char *uri = slot_custom_uri (self, self->selected_monitor);
  if (!uri || !*uri)
    return;
  for (guint i = 0; i < self->monitor_count; i++)
    g_settings_set_string (self->lss, self->monitors[i].key, uri);
  sync_wallpaper_ui (self);
  show_toast (self, _("Applied wallpaper to all displays"));
}

static void
reset_all_clicked (GtkButton *button, NorviLockScreen *self)
{
  (void) button;
  if (!self->lss)
    return;
  for (guint i = 0; i < MAX_MONITORS; i++) {
    g_autofree char *key = g_strdup_printf ("wallpaper-monitor-%u", i + 1);
    g_settings_set_string (self->lss, key, "");
  }
  sync_wallpaper_ui (self);
  show_toast (self, _("Reset all displays to desktop wallpapers"));
}

static gboolean
wallpaper_dropped (GtkDropTarget *target, const GValue *value, double x, double y, NorviLockScreen *self)
{
  (void) x; (void) y;
  if (!G_VALUE_HOLDS (value, GDK_TYPE_FILE_LIST))
    return FALSE;
  GSList *files = gdk_file_list_get_files (g_value_get_boxed (value));
  if (!files || !files->data)
    return FALSE;
  GFile *file = G_FILE (files->data);
  g_autofree char *uri = g_file_get_uri (file);
  if (!uri || !*uri)
    return FALSE;
  guint slot_idx = GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (target), "slot-index"));
  if (g_object_get_data (G_OBJECT (target), "is-hero"))
    slot_idx = self->selected_monitor;
  set_monitor_wallpaper_uri (self, slot_idx, uri);
  show_toast (self, _("Lock screen wallpaper updated"));
  return TRUE;
}

static void
monitor_card_toggled (GtkToggleButton *button, NorviLockScreen *self)
{
  if (self->updating || !gtk_toggle_button_get_active (button))
    return;
  guint idx = GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (button), "slot-index"));
  if (idx < self->monitor_count && idx != self->selected_monitor) {
    self->selected_monitor = idx;
    sync_wallpaper_ui (self);
    update_preview_clock_text (self);
  }
}

/* ---- Effects / Clock / Weather callbacks ----------------------------------- */

static void
blur_toggle_changed (AdwSwitchRow *row, GParamSpec *pspec, NorviLockScreen *self)
{
  (void) pspec;
  if (self->updating || !self->lss)
    return;
  gboolean on = adw_switch_row_get_active (row);
  g_settings_set_int (self->lss, "wallpaper-blur-radius", on ? MAX (self->remembered_blur, 12) : 0);
}

static void
blur_scale_changed (GtkRange *range, NorviLockScreen *self)
{
  if (self->updating || !self->lss)
    return;
  int val = (int) lround (gtk_range_get_value (range));
  if (val > 0) self->remembered_blur = val;
  g_settings_set_int (self->lss, "wallpaper-blur-radius", val);
}

static void
dim_scale_changed (GtkRange *range, NorviLockScreen *self)
{
  if (self->updating || !self->lss)
    return;
  g_settings_set_int (self->lss, "wallpaper-dim-percent", (int) lround (gtk_range_get_value (range)));
}

static void
clock_enabled_changed (AdwSwitchRow *row, GParamSpec *pspec, NorviLockScreen *self)
{
  (void) pspec;
  if (self->updating || !self->lss || !self->has_clock_enabled)
    return;
  g_settings_set_boolean (self->lss, "clock-enabled", adw_switch_row_get_active (row));
}

static void
bool_setting_changed (AdwSwitchRow *row, GParamSpec *pspec, NorviLockScreen *self)
{
  (void) pspec;
  if (self->updating || !self->lss)
    return;
  const char *key = g_object_get_data (G_OBJECT (row), "gsettings-key");
  if (key)
    g_settings_set_boolean (self->lss, key, adw_switch_row_get_active (row));
}

static void
date_format_combo_changed (AdwComboRow *row, GParamSpec *pspec, NorviLockScreen *self)
{
  (void) pspec;
  if (self->updating || !self->lss)
    return;
  guint idx = adw_combo_row_get_selected (row);
  if (idx < G_N_ELEMENTS (date_presets)) {
    gtk_widget_set_visible (GTK_WIDGET (self->date_format_custom), FALSE);
    g_settings_set_string (self->lss, "clock-date-format", date_presets[idx].format);
  } else {
    gtk_widget_set_visible (GTK_WIDGET (self->date_format_custom), TRUE);
  }
}

static void
date_format_custom_applied (AdwEntryRow *row, NorviLockScreen *self)
{
  if (self->updating || !self->lss)
    return;
  const char *text = gtk_editable_get_text (GTK_EDITABLE (row));
  if (text && *text)
    g_settings_set_string (self->lss, "clock-date-format", text);
}

static void
clock_size_changed (GtkRange *range, NorviLockScreen *self)
{
  if (self->updating || !self->lss)
    return;
  g_settings_set_int (self->lss, "clock-font-size", (int) lround (gtk_range_get_value (range)));
}

static void
clock_weight_changed (AdwComboRow *row, GParamSpec *pspec, NorviLockScreen *self)
{
  (void) pspec;
  if (self->updating || !self->lss)
    return;
  guint idx = adw_combo_row_get_selected (row);
  if (idx < G_N_ELEMENTS (weight_choices))
    g_settings_set_string (self->lss, "clock-font-weight", weight_choices[idx].value);
}

static void
clock_spacing_changed (GtkRange *range, NorviLockScreen *self)
{
  if (self->updating || !self->lss)
    return;
  double val = round (gtk_range_get_value (range) * 2.0) / 2.0;
  g_settings_set_double (self->lss, "clock-letter-spacing", val);
}

static void
clock_color_changed (GtkColorDialogButton *button, GParamSpec *pspec, NorviLockScreen *self)
{
  (void) pspec;
  if (self->updating || !self->lss)
    return;
  const GdkRGBA *rgba = gtk_color_dialog_button_get_rgba (button);
  if (!rgba)
    return;
  g_autofree char *hex = g_strdup_printf ("#%02x%02x%02x",
                                          CLAMP ((int) lround (rgba->red * 255.0), 0, 255),
                                          CLAMP ((int) lround (rgba->green * 255.0), 0, 255),
                                          CLAMP ((int) lround (rgba->blue * 255.0), 0, 255));
  g_settings_set_string (self->lss, "clock-color", hex);
}

static void
clock_color_reset_clicked (GtkButton *button, NorviLockScreen *self)
{
  (void) button;
  if (self->lss)
    g_settings_set_string (self->lss, "clock-color", "#ffffff");
}

static void
weather_units_changed (AdwComboRow *row, GParamSpec *pspec, NorviLockScreen *self)
{
  (void) pspec;
  if (self->updating || !self->lss)
    return;
  guint idx = adw_combo_row_get_selected (row);
  if (idx < G_N_ELEMENTS (unit_choices))
    g_settings_set_string (self->lss, "weather-units", unit_choices[idx].value);
}

static void
atmo_density_changed (GtkRange *range, NorviLockScreen *self)
{
  if (self->updating || !self->lss)
    return;
  g_settings_set_int (self->lss, "weather-atmosphere-density", (int) lround (gtk_range_get_value (range)));
}

static void
int_spin_changed (AdwSpinRow *row, GParamSpec *pspec, NorviLockScreen *self)
{
  (void) pspec;
  if (self->updating || !self->lss)
    return;
  const char *key = g_object_get_data (G_OBJECT (row), "gsettings-key");
  if (key)
    g_settings_set_int (self->lss, key, (int) lround (adw_spin_row_get_value (row)));
}

static void
double_spin_changed (AdwSpinRow *row, GParamSpec *pspec, NorviLockScreen *self)
{
  (void) pspec;
  if (self->updating || !self->lss)
    return;
  const char *key = g_object_get_data (G_OBJECT (row), "gsettings-key");
  if (key)
    g_settings_set_double (self->lss, key, adw_spin_row_get_value (row));
}

/* ---- Open-Meteo place search (keyless, on-demand only) --------------------- */

static void
clear_place_results (NorviLockScreen *self)
{
  if (!self->place_result_rows || !self->weather_group)
    return;
  for (guint i = 0; i < self->place_result_rows->len; i++)
    adw_preferences_group_remove (self->weather_group, GTK_WIDGET (g_ptr_array_index (self->place_result_rows, i)));
  g_ptr_array_set_size (self->place_result_rows, 0);
}

typedef struct {
  char *name;
  double lat;
  double lon;
} PlaceChoice;

static void
place_choice_free (PlaceChoice *choice)
{
  g_free (choice->name);
  g_free (choice);
}

static void
place_use_clicked (GtkButton *button, NorviLockScreen *self)
{
  PlaceChoice *choice = g_object_get_data (G_OBJECT (button), "place-choice");
  if (!choice || !self->lss)
    return;
  g_settings_set_double (self->lss, "weather-latitude", choice->lat);
  g_settings_set_double (self->lss, "weather-longitude", choice->lon);
  g_settings_set_string (self->lss, "weather-location-name", choice->name);
  clear_place_results (self);
  gtk_editable_set_text (GTK_EDITABLE (self->place_search_row), "");
  show_toast (self, _("Weather location updated"));
}

static void
place_search_done (GObject *source, GAsyncResult *res, gpointer data)
{
  g_autoptr(NorviLockScreen) self = data;
  g_autoptr(GError) error = NULL;
  g_autoptr(GBytes) body = soup_session_send_and_read_finish (SOUP_SESSION (source), res, &error);
  if (!body) {
    if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
      adw_action_row_set_subtitle (self->place_current_row, error->message);
    return;
  }

  gsize len = 0;
  const char *raw = g_bytes_get_data (body, &len);
  g_autoptr(JsonParser) parser = json_parser_new ();
  if (!json_parser_load_from_data (parser, raw, (gssize) len, NULL)) {
    adw_action_row_set_subtitle (self->place_current_row, _("Could not read search response"));
    return;
  }
  JsonNode *root = json_parser_get_root (parser);
  JsonObject *obj = (root && JSON_NODE_HOLDS_OBJECT (root)) ? json_node_get_object (root) : NULL;
  JsonArray *results = (obj && json_object_has_member (obj, "results")) ? json_object_get_array_member (obj, "results") : NULL;
  guint count = results ? json_array_get_length (results) : 0;
  if (!count) {
    adw_action_row_set_subtitle (self->place_current_row, _("No matching places found"));
    return;
  }

  sync_lss_controls (self);
  for (guint i = 0; i < count && i < 5; i++) {
    JsonObject *place = json_array_get_object_element (results, i);
    const char *name = json_object_get_string_member_with_default (place, "name", "");
    const char *admin1 = json_object_get_string_member_with_default (place, "admin1", "");
    const char *country = json_object_get_string_member_with_default (place, "country", "");
    double lat = json_object_get_double_member_with_default (place, "latitude", 0.0);
    double lon = json_object_get_double_member_with_default (place, "longitude", 0.0);
    if (!*name) continue;

    g_autoptr(GString) label = g_string_new (name);
    if (*admin1) g_string_append_printf (label, ", %s", admin1);
    if (*country) g_string_append_printf (label, ", %s", country);

    AdwActionRow *row = ADW_ACTION_ROW (adw_action_row_new ());
    adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (row), FALSE);
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), label->str);
    g_autofree char *coords = g_strdup_printf ("%.3f, %.3f", lat, lon);
    adw_action_row_set_subtitle (row, coords);

    GtkWidget *use_btn = gtk_button_new_with_label (_("Use"));
    gtk_widget_set_valign (use_btn, GTK_ALIGN_CENTER);
    PlaceChoice *choice = g_new0 (PlaceChoice, 1);
    choice->name = g_strdup (label->str);
    choice->lat = lat;
    choice->lon = lon;
    g_object_set_data_full (G_OBJECT (use_btn), "place-choice", choice, (GDestroyNotify) place_choice_free);
    g_signal_connect_object (use_btn, "clicked", G_CALLBACK (place_use_clicked), self, 0);
    adw_action_row_add_suffix (row, use_btn);
    adw_action_row_set_activatable_widget (row, use_btn);
    adw_preferences_group_add (self->weather_group, GTK_WIDGET (row));
    g_ptr_array_add (self->place_result_rows, row);
  }
}

static void
place_search_triggered (AdwEntryRow *entry, NorviLockScreen *self)
{
  g_autofree char *query = g_strstrip (g_strdup (gtk_editable_get_text (GTK_EDITABLE (entry))));
  clear_place_results (self);
  if (!*query)
    return;

  if (self->geocode_cancellable)
    g_cancellable_cancel (self->geocode_cancellable);
  g_clear_object (&self->geocode_cancellable);
  self->geocode_cancellable = g_cancellable_new ();

  if (!self->soup) {
    self->soup = soup_session_new ();
    soup_session_set_user_agent (self->soup, "norvi-settings-lock-screen/1");
    soup_session_set_timeout (self->soup, 15);
  }

  adw_action_row_set_subtitle (self->place_current_row, _("Searching…"));
  g_autofree char *escaped = g_uri_escape_string (query, NULL, FALSE);
  g_autofree char *url = g_strdup_printf (
    "https://geocoding-api.open-meteo.com/v1/search?count=5&format=json&language=en&name=%s", escaped);
  g_autoptr(SoupMessage) msg = soup_message_new ("GET", url);
  soup_session_send_and_read_async (self->soup, msg, G_PRIORITY_DEFAULT,
                                    self->geocode_cancellable, place_search_done, g_object_ref (self));
}

/* ---- System lock behavior callbacks ---------------------------------------- */

static void
blank_delay_changed (AdwComboRow *row, GParamSpec *pspec, NorviLockScreen *self)
{
  (void) pspec;
  if (self->updating || !self->session)
    return;
  guint idx = adw_combo_row_get_selected (row);
  if (idx < G_N_ELEMENTS (blank_choices))
    g_settings_set_uint (self->session, "idle-delay", blank_choices[idx].seconds);
}

static void
lock_delay_changed (AdwComboRow *row, GParamSpec *pspec, NorviLockScreen *self)
{
  (void) pspec;
  if (self->updating || !self->screensaver)
    return;
  guint idx = adw_combo_row_get_selected (row);
  if (idx < G_N_ELEMENTS (lock_delay_choices))
    g_settings_set_uint (self->screensaver, "lock-delay", lock_delay_choices[idx].seconds);
}

/* ---- Settings change listeners --------------------------------------------- */

static void
on_lss_changed (GSettings *settings, const char *key, NorviLockScreen *self)
{
  (void) settings;
  if (g_str_has_prefix (key, "wallpaper-monitor-"))
    sync_wallpaper_ui (self);
  else
    sync_lss_controls (self);
}

static void
on_screensaver_changed (GSettings *settings, const char *key, NorviLockScreen *self)
{
  (void) settings;
  if (g_strcmp0 (key, "picture-uri") == 0)
    sync_wallpaper_ui (self);
  else
    sync_system_lock_controls (self);
}

static void
on_session_changed (GSettings *settings, const char *key, NorviLockScreen *self)
{
  (void) settings; (void) key;
  sync_system_lock_controls (self);
}

/* ---- Monitor discovery ----------------------------------------------------- */

typedef struct {
  int width;
  int height;
} PhysMode;

static int
compare_monitor_slots (const void *a, const void *b)
{
  const MonitorSlot *left = a;
  const MonitorSlot *right = b;
  if (left->x != right->x)
    return left->x < right->x ? -1 : 1;
  if (left->y != right->y)
    return left->y < right->y ? -1 : 1;
  if (left->index != right->index)
    return left->index < right->index ? -1 : 1;
  return 0;
}

static char *
build_ws_display_key (const char *vendor, const char *product, const char *serial)
{
  if (!vendor || !*vendor || !product || !*product || !serial || !*serial)
    return NULL;
  g_autofree char *ev = g_uri_escape_string (vendor, NULL, FALSE);
  g_autofree char *ep = g_uri_escape_string (product, NULL, FALSE);
  g_autofree char *es = g_uri_escape_string (serial, NULL, FALSE);
  return g_strdup_printf ("display:%s/%s/%s", ev, ep, es);
}

static const char *
resolve_friendly_label (GVariant *labels, GVariant *assignments,
                        const char *display_key, const char *connector,
                        const char *matched_path)
{
  if (!labels)
    return NULL;
  if (display_key && *display_key) {
    const char *lbl = NULL;
    if (g_variant_lookup (labels, display_key, "&s", &lbl) && lbl && *lbl)
      return lbl;
  }
  if (connector && *connector) {
    GVariantIter iter;
    const char *k, *v;
    g_variant_iter_init (&iter, labels);
    while (g_variant_iter_next (&iter, "{&s&s}", &k, &v)) {
      if (strstr (k, connector) && *v)
        return v;
    }
  }
  if (assignments && matched_path && *matched_path) {
    GVariantIter iter;
    const char *k, *v;
    const char *unique_key = NULL;
    guint hits = 0;
    g_variant_iter_init (&iter, assignments);
    while (g_variant_iter_next (&iter, "{&s&s}", &k, &v)) {
      if (g_str_has_prefix (k, "display:") && g_strcmp0 (v, matched_path) == 0) {
        unique_key = k;
        hits++;
      }
    }
    if (hits == 1 && unique_key) {
      const char *lbl = NULL;
      if (g_variant_lookup (labels, unique_key, "&s", &lbl) && lbl && *lbl)
        return lbl;
    }
  }
  return NULL;
}

static gboolean
discover_monitors_from_mutter (NorviLockScreen *self, GVariant *assignments, GVariant *labels)
{
  g_autoptr(GError) error = NULL;
  g_autoptr(GDBusConnection) bus = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, &error);
  if (!bus)
    return FALSE;

  g_autoptr(GVariant) reply = g_dbus_connection_call_sync (
    bus,
    "org.gnome.Mutter.DisplayConfig",
    "/org/gnome/Mutter/DisplayConfig",
    "org.gnome.Mutter.DisplayConfig",
    "GetCurrentState",
    NULL,
    G_VARIANT_TYPE ("(ua((ssss)a(siiddada{sv})a{sv})a(iiduba(ssss)a{sv})a{sv})"),
    G_DBUS_CALL_FLAGS_NONE,
    1000,
    NULL,
    &error);
  if (!reply)
    return FALSE;

  g_autoptr(GVariant) monitors_var = g_variant_get_child_value (reply, 1);
  g_autoptr(GVariant) logical_var = g_variant_get_child_value (reply, 2);
  gsize n_logical = g_variant_n_children (logical_var);
  if (n_logical == 0)
    return FALSE;

  /* Map connector -> active physical mode dimensions. */
  g_autoptr(GHashTable) phys_modes = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  GVariantIter mon_iter;
  g_variant_iter_init (&mon_iter, monitors_var);
  GVariant *mon_entry = NULL;
  while ((mon_entry = g_variant_iter_next_value (&mon_iter))) {
    g_autoptr(GVariant) spec = g_variant_get_child_value (mon_entry, 0);
    g_autoptr(GVariant) modes = g_variant_get_child_value (mon_entry, 1);
    const char *conn = NULL;
    g_variant_get_child (spec, 0, "&s", &conn);

    GVariantIter mode_iter;
    g_variant_iter_init (&mode_iter, modes);
    GVariant *mode_entry = NULL;
    while ((mode_entry = g_variant_iter_next_value (&mode_iter))) {
      gint32 mw = 0, mh = 0;
      g_autoptr(GVariant) mprops = NULL;
      g_variant_get_child (mode_entry, 1, "i", &mw);
      g_variant_get_child (mode_entry, 2, "i", &mh);
      mprops = g_variant_get_child_value (mode_entry, 6);
      gboolean is_current = FALSE;
      if (g_variant_lookup (mprops, "is-current", "b", &is_current) && is_current && conn && *conn) {
        PhysMode *pm = g_new0 (PhysMode, 1);
        pm->width = MAX (mw, 1);
        pm->height = MAX (mh, 1);
        g_hash_table_replace (phys_modes, g_strdup (conn), pm);
        g_variant_unref (mode_entry);
        break;
      }
      g_variant_unref (mode_entry);
    }
    g_variant_unref (mon_entry);
  }

  guint count = (guint) MIN (n_logical, MAX_MONITORS);
  for (guint i = 0; i < count; i++) {
    g_autoptr(GVariant) lm = g_variant_get_child_value (logical_var, i);
    gint32 lx = 0, ly = 0;
    double scale = 1.0;
    guint32 transform = 0;
    gboolean is_primary = FALSE;
    g_autoptr(GVariant) attached = NULL;
    g_variant_get_child (lm, 0, "i", &lx);
    g_variant_get_child (lm, 1, "i", &ly);
    g_variant_get_child (lm, 2, "d", &scale);
    g_variant_get_child (lm, 3, "u", &transform);
    g_variant_get_child (lm, 4, "b", &is_primary);
    attached = g_variant_get_child_value (lm, 5);
    if (scale <= 0.1) scale = 1.0;

    const char *conn = NULL, *vendor = NULL, *product = NULL, *serial = NULL;
    if (g_variant_n_children (attached) > 0) {
      g_autoptr(GVariant) first = g_variant_get_child_value (attached, 0);
      g_variant_get (first, "(&s&s&s&s)", &conn, &vendor, &product, &serial);
    }

    int pw = 1920, ph = 1080;
    PhysMode *pm = conn ? g_hash_table_lookup (phys_modes, conn) : NULL;
    if (pm) { pw = pm->width; ph = pm->height; }
    if (transform % 2 == 1) { int tmp = pw; pw = ph; ph = tmp; }
    int lw = MAX (1, (int) lround (pw / scale));
    int lh = MAX (1, (int) lround (ph / scale));

    MonitorSlot *slot = &self->monitors[i];
    /* index matches Mutter logical monitor index == Main.layoutManager.monitors[i]. */
    slot->index = i;
    slot->is_primary = is_primary;
    slot->key = g_strdup_printf ("wallpaper-monitor-%u", i + 1);
    slot->connector = g_strdup (conn ? conn : "");
    slot->x = lx;
    slot->y = ly;
    slot->width = lw;
    slot->height = lh;

    g_autofree char *display_key = build_ws_display_key (vendor, product, serial);
    const char *matched_path = NULL;
    if (assignments) {
      g_autofree char *logical_key = g_strdup_printf ("%dx%d+%d+%d", lw, lh, lx, ly);
      g_autofree char *phys_key = g_strdup_printf ("%dx%d+%ld+%ld", pw, ph,
                                                   lround (lx * scale), lround (ly * scale));
      if (!display_key || !g_variant_lookup (assignments, display_key, "&s", &matched_path)) {
        if (!g_variant_lookup (assignments, phys_key, "&s", &matched_path))
          g_variant_lookup (assignments, logical_key, "&s", &matched_path);
      }
      if (matched_path && *matched_path)
        slot->fallback_uri = g_str_has_prefix (matched_path, "file://")
          ? g_strdup (matched_path)
          : g_filename_to_uri (matched_path, NULL, NULL);
    }

    const char *friendly = resolve_friendly_label (labels, assignments, display_key, conn, matched_path);
    if (friendly)
      slot->label = g_strdup (friendly);
    else if (conn && *conn)
      slot->label = g_strdup_printf (_("Display %u (%s)"), i + 1, conn);
    else if (product && *product)
      slot->label = g_strdup (product);
    else
      slot->label = g_strdup_printf (_("Display %u"), i + 1);
  }
  self->monitor_count = count;
  return TRUE;
}

static void
discover_monitors (NorviLockScreen *self)
{
  g_autoptr(GVariant) assignments = NULL;
  g_autoptr(GVariant) labels = NULL;
  if (self->ws) {
    GSettingsSchemaSource *src = g_settings_schema_source_get_default ();
    g_autoptr(GSettingsSchema) schema = src ? g_settings_schema_source_lookup (src, WS_SCHEMA_ID, TRUE) : NULL;
    if (schema && g_settings_schema_has_key (schema, "monitor-assignments"))
      assignments = g_settings_get_value (self->ws, "monitor-assignments");
    if (schema && g_settings_schema_has_key (schema, "display-labels"))
      labels = g_settings_get_value (self->ws, "display-labels");
  }

  if (!discover_monitors_from_mutter (self, assignments, labels)) {
    GdkDisplay *display = gdk_display_get_default ();
    GListModel *list = display ? gdk_display_get_monitors (display) : NULL;
    guint n = list ? MIN (g_list_model_get_n_items (list), MAX_MONITORS) : 0;

    if (n == 0) {
      MonitorSlot *slot = &self->monitors[0];
      slot->index = 0;
      slot->is_primary = TRUE;
      slot->key = g_strdup ("wallpaper-monitor-1");
      slot->label = g_strdup (_("Primary Display"));
      slot->width = 1920;
      slot->height = 1080;
      self->monitor_count = 1;
      self->selected_monitor = 0;
      return;
    }

    for (guint i = 0; i < n; i++) {
      g_autoptr(GdkMonitor) mon = g_list_model_get_item (list, i);
      GdkRectangle geom = { 0, 0, 1920, 1080 };
      const char *connector = NULL;
      const char *model = NULL;
      double scale = 1.0;
      if (mon) {
        gdk_monitor_get_geometry (mon, &geom);
        connector = gdk_monitor_get_connector (mon);
        model = gdk_monitor_get_model (mon);
        scale = MAX (gdk_monitor_get_scale (mon), 1.0);
      }

      MonitorSlot *slot = &self->monitors[i];
      slot->index = i;
      slot->is_primary = (i == 0);
      slot->key = g_strdup_printf ("wallpaper-monitor-%u", i + 1);
      slot->connector = g_strdup (connector ? connector : "");
      slot->x = geom.x;
      slot->y = geom.y;
      slot->width = MAX (geom.width, 1);
      slot->height = MAX (geom.height, 1);

      const char *matched_path = NULL;
      if (assignments) {
        g_autofree char *logical_key = g_strdup_printf ("%dx%d+%d+%d", geom.width, geom.height, geom.x, geom.y);
        g_autofree char *phys_key = g_strdup_printf ("%ldx%ld+%ld+%ld",
                                                     lround (geom.width * scale), lround (geom.height * scale),
                                                     lround (geom.x * scale), lround (geom.y * scale));
        if (!g_variant_lookup (assignments, phys_key, "&s", &matched_path))
          g_variant_lookup (assignments, logical_key, "&s", &matched_path);
        if (matched_path && *matched_path)
          slot->fallback_uri = g_str_has_prefix (matched_path, "file://")
            ? g_strdup (matched_path)
            : g_filename_to_uri (matched_path, NULL, NULL);
      }

      const char *friendly = resolve_friendly_label (labels, assignments, NULL, connector, matched_path);
      if (friendly)
        slot->label = g_strdup (friendly);
      else if (connector && *connector)
        slot->label = g_strdup_printf (_("Display %u (%s)"), i + 1, connector);
      else if (model && *model)
        slot->label = g_strdup (model);
      else
        slot->label = g_strdup_printf (_("Display %u"), i + 1);
    }
    self->monitor_count = n;
  }

  /* Arrange display rectangles spatially left-to-right (then top-to-bottom),
   * while each slot retains its Mutter index key (wallpaper-monitor-N). */
  if (self->monitor_count > 1)
    qsort (self->monitors, self->monitor_count, sizeof (MonitorSlot), compare_monitor_slots);

  /* Ensure at least one primary monitor exists and select it by default so the
   * hero preview opens on the display that carries the lock screen clock. */
  gboolean found_primary = FALSE;
  for (guint i = 0; i < self->monitor_count; i++) {
    if (self->monitors[i].is_primary) {
      self->selected_monitor = i;
      found_primary = TRUE;
      break;
    }
  }
  if (!found_primary && self->monitor_count > 0) {
    self->monitors[0].is_primary = TRUE;
    self->selected_monitor = 0;
  }
}

/* ---- Row construction helpers ---------------------------------------------- */

static AdwActionRow *
slider_row_new (AdwPreferencesGroup *group, const char *title, const char *subtitle,
                double min, double max, double step,
                GtkScale **out_scale, GtkLabel **out_value,
                GCallback callback, NorviLockScreen *self)
{
  AdwActionRow *row = ADW_ACTION_ROW (adw_action_row_new ());
  adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (row), FALSE);
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), title);
  if (subtitle)
    adw_action_row_set_subtitle (row, subtitle);

  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 10);
  gtk_widget_set_valign (box, GTK_ALIGN_CENTER);

  GtkWidget *scale = gtk_scale_new_with_range (GTK_ORIENTATION_HORIZONTAL, min, max, step);
  gtk_scale_set_draw_value (GTK_SCALE (scale), FALSE);
  gtk_widget_set_size_request (scale, 168, -1);
  gtk_widget_set_valign (scale, GTK_ALIGN_CENTER);
  gtk_accessible_update_property (GTK_ACCESSIBLE (scale), GTK_ACCESSIBLE_PROPERTY_LABEL, title, -1);
  g_signal_connect_object (scale, "value-changed", callback, self, 0);

  GtkWidget *readout = gtk_label_new ("");
  gtk_label_set_xalign (GTK_LABEL (readout), 1.0f);
  gtk_widget_add_css_class (readout, "dim-label");
  gtk_widget_add_css_class (readout, "norvi-lock-slider-readout");

  gtk_box_append (GTK_BOX (box), scale);
  gtk_box_append (GTK_BOX (box), readout);
  adw_action_row_add_suffix (row, box);
  adw_preferences_group_add (group, GTK_WIDGET (row));

  *out_scale = GTK_SCALE (scale);
  *out_value = GTK_LABEL (readout);
  return row;
}

static AdwSwitchRow *
lss_switch_row_new (AdwPreferencesGroup *group, const char *title, const char *subtitle,
                    const char *gsettings_key, NorviLockScreen *self)
{
  AdwSwitchRow *row = ADW_SWITCH_ROW (adw_switch_row_new ());
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), title);
  if (subtitle)
    adw_action_row_set_subtitle (ADW_ACTION_ROW (row), subtitle);
  g_object_set_data_full (G_OBJECT (row), "gsettings-key", g_strdup (gsettings_key), g_free);
  g_signal_connect_object (row, "notify::active", G_CALLBACK (bool_setting_changed), self, 0);
  adw_preferences_group_add (group, GTK_WIDGET (row));
  return row;
}

/* ---- Lifecycle ------------------------------------------------------------- */

static void
on_mapped (GtkWidget *widget, gpointer data)
{
  (void) data;
  NorviLockScreen *self = NORVI_LOCK_SCREEN (widget);
  update_preview_clock_text (self);
  sync_clock_timer (self);
}

static void
on_unmapped (GtkWidget *widget, gpointer data)
{
  (void) data;
  sync_clock_timer (NORVI_LOCK_SCREEN (widget));
}

static void
norvi_lock_screen_dispose (GObject *object)
{
  NorviLockScreen *self = NORVI_LOCK_SCREEN (object);
  if (self->clock_timer) {
    g_source_remove (self->clock_timer);
    self->clock_timer = 0;
  }
  if (self->hero_cancellable) g_cancellable_cancel (self->hero_cancellable);
  g_clear_object (&self->hero_cancellable);
  g_clear_pointer (&self->hero_loaded_uri, g_free);
  if (self->geocode_cancellable) g_cancellable_cancel (self->geocode_cancellable);
  g_clear_object (&self->geocode_cancellable);
  g_clear_object (&self->soup);
  for (guint i = 0; i < MAX_MONITORS; i++) {
    if (self->monitors[i].cancellable) g_cancellable_cancel (self->monitors[i].cancellable);
    g_clear_object (&self->monitors[i].cancellable);
    g_clear_pointer (&self->monitors[i].key, g_free);
    g_clear_pointer (&self->monitors[i].label, g_free);
    g_clear_pointer (&self->monitors[i].connector, g_free);
    g_clear_pointer (&self->monitors[i].fallback_uri, g_free);
    g_clear_pointer (&self->monitors[i].loaded_uri, g_free);
  }
  g_clear_pointer (&self->place_result_rows, g_ptr_array_unref);
  if (self->clock_css) {
    GdkDisplay *display = gdk_display_get_default ();
    if (display)
      gtk_style_context_remove_provider_for_display (display, GTK_STYLE_PROVIDER (self->clock_css));
    g_clear_object (&self->clock_css);
  }
  g_clear_object (&self->lss);
  g_clear_object (&self->ws);
  g_clear_object (&self->screensaver);
  g_clear_object (&self->session);
  g_clear_object (&self->notifications);
  G_OBJECT_CLASS (norvi_lock_screen_parent_class)->dispose (object);
}

static void
norvi_lock_screen_class_init (NorviLockScreenClass *klass)
{
  G_OBJECT_CLASS (klass)->dispose = norvi_lock_screen_dispose;
}

static void
norvi_lock_screen_init (NorviLockScreen *self)
{
  gtk_orientable_set_orientation (GTK_ORIENTABLE (self), GTK_ORIENTATION_VERTICAL);
  ensure_lock_screen_style ();

  self->remembered_blur = 20;
  self->place_result_rows = g_ptr_array_new ();

  g_autoptr(GSettingsSchema) lss_schema = NULL;
  self->lss = try_settings_new (LSS_SCHEMA_ID, &lss_schema);
  self->has_clock_enabled = lss_schema && g_settings_schema_has_key (lss_schema, "clock-enabled");
  self->ws = try_settings_new (WS_SCHEMA_ID, NULL);
  g_autoptr(GSettingsSchema) ss_schema = NULL;
  self->screensaver = try_settings_new ("org.gnome.desktop.screensaver", &ss_schema);
  self->session = try_settings_new ("org.gnome.desktop.session", NULL);
  self->notifications = try_settings_new ("org.gnome.desktop.notifications", NULL);

  discover_monitors (self);

  /* Header bar with native title & quick Lock Now preview button. */
  GtkWidget *toolbar = adw_toolbar_view_new ();
  GtkWidget *header = adw_header_bar_new ();
  GtkWidget *lock_btn = gtk_button_new ();
  AdwButtonContent *lock_content = ADW_BUTTON_CONTENT (adw_button_content_new ());
  adw_button_content_set_icon_name (lock_content, "system-lock-screen-symbolic");
  adw_button_content_set_label (lock_content, _("Lock Now"));
  gtk_button_set_child (GTK_BUTTON (lock_btn), GTK_WIDGET (lock_content));
  gtk_widget_set_tooltip_text (lock_btn, _("Lock the screen now to preview your settings"));
  g_signal_connect_object (lock_btn, "clicked", G_CALLBACK (lock_now_clicked), self, 0);
  adw_header_bar_pack_end (ADW_HEADER_BAR (header), lock_btn);
  adw_toolbar_view_add_top_bar (ADW_TOOLBAR_VIEW (toolbar), header);

  GtkWidget *scroll = gtk_scrolled_window_new ();
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
  gtk_widget_set_vexpand (scroll, TRUE);

  GtkWidget *clamp = adw_clamp_new ();
  adw_clamp_set_maximum_size (ADW_CLAMP (clamp), 720);
  adw_clamp_set_tightening_threshold (ADW_CLAMP (clamp), 520);

  GtkWidget *content = gtk_box_new (GTK_ORIENTATION_VERTICAL, 24);
  gtk_widget_set_margin_top (content, 20);
  gtk_widget_set_margin_bottom (content, 36);
  gtk_widget_set_margin_start (content, 24);
  gtk_widget_set_margin_end (content, 24);

  /* ---- Hero Live Lock Screen Preview ------------------------------------- */
  GtkWidget *hero_box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 14);
  gtk_widget_set_halign (hero_box, GTK_ALIGN_CENTER);

  GtkWidget *hero_overlay = gtk_overlay_new ();
  gtk_widget_add_css_class (hero_overlay, "norvi-lock-hero-frame");
  gtk_widget_set_halign (hero_overlay, GTK_ALIGN_CENTER);
  self->hero_preview = norvi_lock_preview_new (480, 14.0f);
  gtk_overlay_set_child (GTK_OVERLAY (hero_overlay), GTK_WIDGET (self->hero_preview));

  GtkDropTarget *hero_drop = gtk_drop_target_new (GDK_TYPE_FILE_LIST, GDK_ACTION_COPY);
  g_object_set_data (G_OBJECT (hero_drop), "is-hero", GINT_TO_POINTER (1));
  g_signal_connect_object (hero_drop, "drop", G_CALLBACK (wallpaper_dropped), self, 0);
  gtk_widget_add_controller (hero_overlay, GTK_EVENT_CONTROLLER (hero_drop));

  self->clock_css = gtk_css_provider_new ();
  GdkDisplay *display = gdk_display_get_default ();
  if (display)
    gtk_style_context_add_provider_for_display (display, GTK_STYLE_PROVIDER (self->clock_css),
                                                GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 1);

  self->clock_overlay = GTK_BOX (gtk_box_new (GTK_ORIENTATION_VERTICAL, 4));
  gtk_widget_set_halign (GTK_WIDGET (self->clock_overlay), GTK_ALIGN_CENTER);
  gtk_widget_set_valign (GTK_WIDGET (self->clock_overlay), GTK_ALIGN_CENTER);
  gtk_widget_set_can_target (GTK_WIDGET (self->clock_overlay), FALSE);

  self->preview_time = GTK_LABEL (gtk_label_new (""));
  gtk_widget_add_css_class (GTK_WIDGET (self->preview_time), "norvi-lock-preview-time");
  gtk_box_append (self->clock_overlay, GTK_WIDGET (self->preview_time));

  self->preview_date = GTK_LABEL (gtk_label_new (""));
  gtk_widget_add_css_class (GTK_WIDGET (self->preview_date), "norvi-lock-preview-date");
  gtk_box_append (self->clock_overlay, GTK_WIDGET (self->preview_date));

  self->preview_weather_box = GTK_BOX (gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6));
  gtk_widget_set_halign (GTK_WIDGET (self->preview_weather_box), GTK_ALIGN_CENTER);
  gtk_widget_set_margin_top (GTK_WIDGET (self->preview_weather_box), 6);
  gtk_widget_add_css_class (GTK_WIDGET (self->preview_weather_box), "norvi-lock-weather-line");
  self->preview_weather_icon = GTK_IMAGE (gtk_image_new_from_icon_name ("weather-clear-symbolic"));
  self->preview_weather_label = GTK_LABEL (gtk_label_new (""));
  gtk_widget_add_css_class (GTK_WIDGET (self->preview_weather_label), "norvi-lock-preview-weather");
  gtk_box_append (self->preview_weather_box, GTK_WIDGET (self->preview_weather_icon));
  gtk_box_append (self->preview_weather_box, GTK_WIDGET (self->preview_weather_label));
  gtk_box_append (self->clock_overlay, GTK_WIDGET (self->preview_weather_box));

  gtk_overlay_add_overlay (GTK_OVERLAY (hero_overlay), GTK_WIDGET (self->clock_overlay));
  gtk_box_append (GTK_BOX (hero_box), hero_overlay);

  /* Compact per-monitor selector strip when > 1 display is attached. */
  if (self->lss && self->monitor_count > 1) {
    AdwWrapBox *strip = ADW_WRAP_BOX (adw_wrap_box_new ());
    adw_wrap_box_set_child_spacing (strip, 10);
    adw_wrap_box_set_line_spacing (strip, 8);
    adw_wrap_box_set_align (strip, 0.5f);
    self->monitor_strip = GTK_WIDGET (strip);

    GtkToggleButton *first = NULL;
    for (guint i = 0; i < self->monitor_count; i++) {
      MonitorSlot *slot = &self->monitors[i];
      GtkWidget *card = gtk_box_new (GTK_ORIENTATION_VERTICAL, 4);
      gtk_widget_set_halign (card, GTK_ALIGN_CENTER);

      GtkToggleButton *toggle = GTK_TOGGLE_BUTTON (gtk_toggle_button_new ());
      gtk_widget_add_css_class (GTK_WIDGET (toggle), "norvi-lock-monitor-card");
      if (first) gtk_toggle_button_set_group (toggle, first); else first = toggle;
      g_object_set_data (G_OBJECT (toggle), "slot-index", GUINT_TO_POINTER (i));
      g_signal_connect_object (toggle, "toggled", G_CALLBACK (monitor_card_toggled), self, 0);

      NorviLockPreview *thumb = norvi_lock_preview_new (128, 8.0f);
      thumb->aspect = (double) MAX (slot->width, 1) / (double) MAX (slot->height, 1);
      gtk_widget_add_css_class (GTK_WIDGET (thumb), "norvi-lock-thumb-frame");
      gtk_button_set_child (GTK_BUTTON (toggle), GTK_WIDGET (thumb));

      GtkDropTarget *drop = gtk_drop_target_new (GDK_TYPE_FILE_LIST, GDK_ACTION_COPY);
      g_object_set_data (G_OBJECT (drop), "slot-index", GUINT_TO_POINTER (i));
      g_signal_connect_object (drop, "drop", G_CALLBACK (wallpaper_dropped), self, 0);
      gtk_widget_add_controller (GTK_WIDGET (toggle), GTK_EVENT_CONTROLLER (drop));

      GtkWidget *name_lbl = gtk_label_new (slot->label);
      gtk_widget_add_css_class (name_lbl, "caption-heading");
      gtk_label_set_ellipsize (GTK_LABEL (name_lbl), PANGO_ELLIPSIZE_END);
      gtk_label_set_max_width_chars (GTK_LABEL (name_lbl), 18);

      GtkWidget *badge = gtk_label_new ("");
      gtk_widget_add_css_class (badge, "caption");
      gtk_widget_add_css_class (badge, "dim-label");

      gtk_box_append (GTK_BOX (card), GTK_WIDGET (toggle));
      gtk_box_append (GTK_BOX (card), name_lbl);
      gtk_box_append (GTK_BOX (card), badge);
      adw_wrap_box_append (strip, card);

      slot->toggle = toggle;
      slot->thumb = thumb;
      slot->badge = GTK_LABEL (badge);
    }
    if (self->selected_monitor < self->monitor_count && self->monitors[self->selected_monitor].toggle) {
      self->updating = TRUE;
      gtk_toggle_button_set_active (self->monitors[self->selected_monitor].toggle, TRUE);
      self->updating = FALSE;
    } else if (first) {
      self->updating = TRUE;
      gtk_toggle_button_set_active (first, TRUE);
      self->updating = FALSE;
    }
    gtk_box_append (GTK_BOX (hero_box), GTK_WIDGET (strip));
  }
  gtk_box_append (GTK_BOX (content), hero_box);

  /* ---- Wallpaper Group --------------------------------------------------- */
  AdwPreferencesGroup *wall_group = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
  adw_preferences_group_set_title (wall_group, _("Wallpaper"));
  if (self->lss && self->monitor_count > 1)
    adw_preferences_group_set_description (wall_group, _("Choose a wallpaper per display, or drop an image onto any preview above."));

  self->wallpaper_row = ADW_ACTION_ROW (adw_action_row_new ());
  adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (self->wallpaper_row), FALSE);
  GtkWidget *wall_btns = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  gtk_widget_set_valign (wall_btns, GTK_ALIGN_CENTER);
  GtkWidget *pick_btn = gtk_button_new_with_label (_("Choose…"));
  gtk_widget_set_valign (pick_btn, GTK_ALIGN_CENTER);
  g_signal_connect_object (pick_btn, "clicked", G_CALLBACK (choose_wallpaper_clicked), self, 0);
  gtk_box_append (GTK_BOX (wall_btns), pick_btn);

  if (self->lss) {
    self->wallpaper_clear_btn = GTK_BUTTON (gtk_button_new_from_icon_name ("edit-clear-symbolic"));
    gtk_widget_add_css_class (GTK_WIDGET (self->wallpaper_clear_btn), "flat");
    gtk_widget_set_valign (GTK_WIDGET (self->wallpaper_clear_btn), GTK_ALIGN_CENTER);
    gtk_widget_set_tooltip_text (GTK_WIDGET (self->wallpaper_clear_btn), _("Use desktop wallpaper"));
    g_signal_connect_object (self->wallpaper_clear_btn, "clicked", G_CALLBACK (clear_wallpaper_clicked), self, 0);
    gtk_box_append (GTK_BOX (wall_btns), GTK_WIDGET (self->wallpaper_clear_btn));
  }
  adw_action_row_add_suffix (self->wallpaper_row, wall_btns);
  adw_action_row_set_activatable_widget (self->wallpaper_row, pick_btn);
  adw_preferences_group_add (wall_group, GTK_WIDGET (self->wallpaper_row));

  if (self->lss && self->monitor_count > 1) {
    self->apply_all_row = ADW_ACTION_ROW (adw_action_row_new ());
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->apply_all_row), _("Apply to All Displays"));
    adw_action_row_set_subtitle (self->apply_all_row, _("Use the selected lock screen wallpaper on every monitor"));
    GtkWidget *apply_btn = gtk_button_new_with_label (_("Apply"));
    gtk_widget_set_valign (apply_btn, GTK_ALIGN_CENTER);
    g_signal_connect_object (apply_btn, "clicked", G_CALLBACK (apply_all_clicked), self, 0);
    adw_action_row_add_suffix (self->apply_all_row, apply_btn);
    adw_action_row_set_activatable_widget (self->apply_all_row, apply_btn);
    adw_preferences_group_add (wall_group, GTK_WIDGET (self->apply_all_row));
  }
  if (self->lss) {
    self->reset_all_row = ADW_ACTION_ROW (adw_action_row_new ());
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->reset_all_row), _("Match Desktop Wallpapers"));
    adw_action_row_set_subtitle (self->reset_all_row, _("Clear custom lock screen wallpapers"));
    GtkWidget *reset_btn = gtk_button_new_with_label (_("Reset"));
    gtk_widget_set_valign (reset_btn, GTK_ALIGN_CENTER);
    g_signal_connect_object (reset_btn, "clicked", G_CALLBACK (reset_all_clicked), self, 0);
    adw_action_row_add_suffix (self->reset_all_row, reset_btn);
    adw_action_row_set_activatable_widget (self->reset_all_row, reset_btn);
    adw_preferences_group_add (wall_group, GTK_WIDGET (self->reset_all_row));
  }
  gtk_box_append (GTK_BOX (content), GTK_WIDGET (wall_group));

  /* ---- Background Effects, Clock, and Weather (when Lock Screen Suite schema exists) ---- */
  if (self->lss) {
    /* Effects */
    AdwPreferencesGroup *fx_group = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
    adw_preferences_group_set_title (fx_group, _("Background Effects"));

    self->blur_toggle = ADW_SWITCH_ROW (adw_switch_row_new ());
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->blur_toggle), _("Blur Wallpaper"));
    adw_action_row_set_subtitle (ADW_ACTION_ROW (self->blur_toggle), _("Soften the background image behind the lock screen"));
    g_signal_connect_object (self->blur_toggle, "notify::active", G_CALLBACK (blur_toggle_changed), self, 0);
    adw_preferences_group_add (fx_group, GTK_WIDGET (self->blur_toggle));

    self->blur_row = slider_row_new (fx_group, _("Blur Strength"), NULL, 0, 80, 1,
                                     &self->blur_scale, &self->blur_value, G_CALLBACK (blur_scale_changed), self);
    slider_row_new (fx_group, _("Dim Wallpaper"),
                    _("Darken the background to keep text and controls legible"),
                    0, 80, 1, &self->dim_scale, &self->dim_value, G_CALLBACK (dim_scale_changed), self);
    gtk_box_append (GTK_BOX (content), GTK_WIDGET (fx_group));

    /* Clock */
    AdwPreferencesGroup *clock_group = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
    adw_preferences_group_set_title (clock_group, _("Clock"));

    if (self->has_clock_enabled) {
      self->clock_enabled_row = ADW_SWITCH_ROW (adw_switch_row_new ());
      adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->clock_enabled_row), _("Show Clock"));
      g_signal_connect_object (self->clock_enabled_row, "notify::active", G_CALLBACK (clock_enabled_changed), self, 0);
      adw_preferences_group_add (clock_group, GTK_WIDGET (self->clock_enabled_row));
    }

    self->clock_24h_row = lss_switch_row_new (clock_group, _("24-Hour Time"), NULL, "clock-24h", self);
    self->clock_seconds_row = lss_switch_row_new (clock_group, _("Show Seconds"), NULL, "clock-show-seconds", self);
    self->clock_date_row = lss_switch_row_new (clock_group, _("Show Date"), NULL, "clock-show-date", self);

    g_autoptr(GDateTime) now = g_date_time_new_now_local ();
    g_autoptr(GtkStringList) date_list = gtk_string_list_new (NULL);
    for (guint i = 0; i < G_N_ELEMENTS (date_presets); i++) {
      g_autofree char *sample = g_date_time_format (now, date_presets[i].format);
      gtk_string_list_append (date_list, sample ? sample : date_presets[i].fallback_label);
    }
    gtk_string_list_append (date_list, _("Custom…"));

    self->date_format_combo = ADW_COMBO_ROW (adw_combo_row_new ());
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->date_format_combo), _("Date Format"));
    adw_combo_row_set_model (self->date_format_combo, G_LIST_MODEL (date_list));
    g_signal_connect_object (self->date_format_combo, "notify::selected", G_CALLBACK (date_format_combo_changed), self, 0);
    adw_preferences_group_add (clock_group, GTK_WIDGET (self->date_format_combo));

    self->date_format_custom = ADW_ENTRY_ROW (adw_entry_row_new ());
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->date_format_custom), _("Custom Date Format (strftime)"));
    adw_entry_row_set_show_apply_button (self->date_format_custom, TRUE);
    g_signal_connect_object (self->date_format_custom, "apply", G_CALLBACK (date_format_custom_applied), self, 0);
    g_signal_connect_object (self->date_format_custom, "entry-activated", G_CALLBACK (date_format_custom_applied), self, 0);
    adw_preferences_group_add (clock_group, GTK_WIDGET (self->date_format_custom));

    self->clock_size_row = slider_row_new (clock_group, _("Font Size"), NULL, 32, 320, 2,
                                           &self->clock_size_scale, &self->clock_size_value,
                                           G_CALLBACK (clock_size_changed), self);

    g_autoptr(GtkStringList) weights = gtk_string_list_new (NULL);
    for (guint i = 0; i < G_N_ELEMENTS (weight_choices); i++)
      gtk_string_list_append (weights, _(weight_choices[i].label));
    self->clock_weight_row = ADW_COMBO_ROW (adw_combo_row_new ());
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->clock_weight_row), _("Font Weight"));
    adw_combo_row_set_model (self->clock_weight_row, G_LIST_MODEL (weights));
    g_signal_connect_object (self->clock_weight_row, "notify::selected", G_CALLBACK (clock_weight_changed), self, 0);
    adw_preferences_group_add (clock_group, GTK_WIDGET (self->clock_weight_row));

    self->clock_spacing_row = slider_row_new (clock_group, _("Letter Spacing"), NULL, -8.0, 16.0, 0.5,
                                              &self->clock_spacing_scale, &self->clock_spacing_value,
                                              G_CALLBACK (clock_spacing_changed), self);

    self->clock_color_row = ADW_ACTION_ROW (adw_action_row_new ());
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->clock_color_row), _("Text Color"));
    GtkWidget *color_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_set_valign (color_box, GTK_ALIGN_CENTER);
    GtkColorDialog *color_dialog = gtk_color_dialog_new ();
    gtk_color_dialog_set_with_alpha (color_dialog, FALSE);
    self->clock_color_btn = GTK_COLOR_DIALOG_BUTTON (gtk_color_dialog_button_new (color_dialog));
    gtk_widget_set_valign (GTK_WIDGET (self->clock_color_btn), GTK_ALIGN_CENTER);
    g_signal_connect_object (self->clock_color_btn, "notify::rgba", G_CALLBACK (clock_color_changed), self, 0);
    GtkWidget *reset_color_btn = gtk_button_new_from_icon_name ("edit-undo-symbolic");
    gtk_widget_add_css_class (reset_color_btn, "flat");
    gtk_widget_set_valign (reset_color_btn, GTK_ALIGN_CENTER);
    gtk_widget_set_tooltip_text (reset_color_btn, _("Reset to white"));
    g_signal_connect_object (reset_color_btn, "clicked", G_CALLBACK (clock_color_reset_clicked), self, 0);
    gtk_box_append (GTK_BOX (color_box), GTK_WIDGET (self->clock_color_btn));
    gtk_box_append (GTK_BOX (color_box), reset_color_btn);
    adw_action_row_add_suffix (self->clock_color_row, color_box);
    adw_preferences_group_add (clock_group, GTK_WIDGET (self->clock_color_row));

    gtk_box_append (GTK_BOX (content), GTK_WIDGET (clock_group));

    /* Weather & Atmosphere */
    self->weather_group = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
    adw_preferences_group_set_title (self->weather_group, _("Weather &amp; Atmosphere"));

    self->weather_enabled_row = lss_switch_row_new (self->weather_group, _("Show Weather"),
                                                    _("Display current conditions beneath the clock"),
                                                    "weather-enabled", self);

    g_autoptr(GtkStringList) unit_list = gtk_string_list_new (NULL);
    for (guint i = 0; i < G_N_ELEMENTS (unit_choices); i++)
      gtk_string_list_append (unit_list, _(unit_choices[i].label));
    self->weather_units_row = ADW_COMBO_ROW (adw_combo_row_new ());
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->weather_units_row), _("Units"));
    adw_combo_row_set_model (self->weather_units_row, G_LIST_MODEL (unit_list));
    g_signal_connect_object (self->weather_units_row, "notify::selected", G_CALLBACK (weather_units_changed), self, 0);
    adw_preferences_group_add (self->weather_group, GTK_WIDGET (self->weather_units_row));

    self->place_search_row = ADW_ENTRY_ROW (adw_entry_row_new ());
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->place_search_row), _("Search Location"));
    adw_entry_row_set_show_apply_button (self->place_search_row, TRUE);
    g_signal_connect_object (self->place_search_row, "apply", G_CALLBACK (place_search_triggered), self, 0);
    g_signal_connect_object (self->place_search_row, "entry-activated", G_CALLBACK (place_search_triggered), self, 0);
    adw_preferences_group_add (self->weather_group, GTK_WIDGET (self->place_search_row));

    self->place_current_row = ADW_ACTION_ROW (adw_action_row_new ());
    adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (self->place_current_row), FALSE);
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->place_current_row), _("Current Location"));
    adw_preferences_group_add (self->weather_group, GTK_WIDGET (self->place_current_row));

    self->atmo_enabled_row = lss_switch_row_new (self->weather_group, _("Weather Atmosphere"),
                                                 _("Rain, snow, fog, clouds, and stars matched to the wallpaper sky"),
                                                 "weather-atmosphere", self);
    self->atmo_animate_row = lss_switch_row_new (self->weather_group, _("Animate Atmosphere"), NULL,
                                                 "weather-show-animation", self);
    self->atmo_density_row = slider_row_new (self->weather_group, _("Atmosphere Density"), NULL,
                                             25, 200, 5, &self->atmo_density_scale, &self->atmo_density_value,
                                             G_CALLBACK (atmo_density_changed), self);
    self->atmo_grading_row = lss_switch_row_new (self->weather_group, _("Grade Wallpaper for Weather"),
                                                 _("Adjust blur, dim, and tint per weather condition"),
                                                 "weather-grading", self);
    self->atmo_lightning_row = lss_switch_row_new (self->weather_group, _("Lightning Flashes"),
                                                   _("Show flashes during thunderstorms"),
                                                   "weather-lightning", self);

    self->weather_more_row = ADW_EXPANDER_ROW (adw_expander_row_new ());
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->weather_more_row), _("More Weather Options"));

    self->weather_refresh_row = ADW_SPIN_ROW (adw_spin_row_new (gtk_adjustment_new (15, 5, 120, 5, 15, 0), 1, 0));
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->weather_refresh_row), _("Refresh Interval (minutes)"));
    g_object_set_data (G_OBJECT (self->weather_refresh_row), "gsettings-key", (gpointer) "weather-refresh-minutes");
    g_signal_connect_object (self->weather_refresh_row, "notify::value", G_CALLBACK (int_spin_changed), self, 0);
    adw_expander_row_add_row (self->weather_more_row, GTK_WIDGET (self->weather_refresh_row));

    self->weather_font_row = ADW_SPIN_ROW (adw_spin_row_new (gtk_adjustment_new (44, 12, 128, 2, 8, 0), 1, 0));
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->weather_font_row), _("Weather Text Size (px)"));
    g_object_set_data (G_OBJECT (self->weather_font_row), "gsettings-key", (gpointer) "weather-font-size");
    g_signal_connect_object (self->weather_font_row, "notify::value", G_CALLBACK (int_spin_changed), self, 0);
    adw_expander_row_add_row (self->weather_more_row, GTK_WIDGET (self->weather_font_row));

    self->weather_icon_row = ADW_SPIN_ROW (adw_spin_row_new (gtk_adjustment_new (30, 16, 64, 2, 8, 0), 1, 0));
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->weather_icon_row), _("Weather Icon Size (px)"));
    g_object_set_data (G_OBJECT (self->weather_icon_row), "gsettings-key", (gpointer) "weather-icon-size");
    g_signal_connect_object (self->weather_icon_row, "notify::value", G_CALLBACK (int_spin_changed), self, 0);
    adw_expander_row_add_row (self->weather_more_row, GTK_WIDGET (self->weather_icon_row));

    self->weather_lat_row = ADW_SPIN_ROW (adw_spin_row_new (gtk_adjustment_new (0, -90, 90, 0.05, 1.0, 0), 0.05, 4));
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->weather_lat_row), _("Latitude"));
    g_object_set_data (G_OBJECT (self->weather_lat_row), "gsettings-key", (gpointer) "weather-latitude");
    g_signal_connect_object (self->weather_lat_row, "notify::value", G_CALLBACK (double_spin_changed), self, 0);
    adw_expander_row_add_row (self->weather_more_row, GTK_WIDGET (self->weather_lat_row));

    self->weather_lon_row = ADW_SPIN_ROW (adw_spin_row_new (gtk_adjustment_new (0, -180, 180, 0.05, 1.0, 0), 0.05, 4));
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->weather_lon_row), _("Longitude"));
    g_object_set_data (G_OBJECT (self->weather_lon_row), "gsettings-key", (gpointer) "weather-longitude");
    g_signal_connect_object (self->weather_lon_row, "notify::value", G_CALLBACK (double_spin_changed), self, 0);
    adw_expander_row_add_row (self->weather_more_row, GTK_WIDGET (self->weather_lon_row));

    AdwActionRow *credit = ADW_ACTION_ROW (adw_action_row_new ());
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (credit), _("Weather Data by Open-Meteo.com"));
    adw_action_row_set_subtitle (credit, _("Forecasts and place search under CC BY 4.0"));
    GtkWidget *link = gtk_link_button_new_with_label ("https://open-meteo.com/", "open-meteo.com");
    gtk_widget_set_valign (link, GTK_ALIGN_CENTER);
    adw_action_row_add_suffix (credit, link);
    adw_expander_row_add_row (self->weather_more_row, GTK_WIDGET (credit));

    adw_preferences_group_add (self->weather_group, GTK_WIDGET (self->weather_more_row));
    gtk_box_append (GTK_BOX (content), GTK_WIDGET (self->weather_group));

    g_signal_connect_object (self->lss, "changed", G_CALLBACK (on_lss_changed), self, 0);
  }

  /* ---- System Lock Behavior Group (always present) ----------------------- */
  AdwPreferencesGroup *behavior_group = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
  adw_preferences_group_set_title (behavior_group, _("Lock Behavior"));

  if (self->session) {
    g_autoptr(GtkStringList) blanks = gtk_string_list_new (NULL);
    for (guint i = 0; i < G_N_ELEMENTS (blank_choices); i++)
      gtk_string_list_append (blanks, _(blank_choices[i].label));
    self->blank_delay_row = ADW_COMBO_ROW (adw_combo_row_new ());
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->blank_delay_row), _("Blank Screen Delay"));
    adw_action_row_set_subtitle (ADW_ACTION_ROW (self->blank_delay_row), _("Period of inactivity until screen blanks"));
    adw_combo_row_set_model (self->blank_delay_row, G_LIST_MODEL (blanks));
    g_signal_connect_object (self->blank_delay_row, "notify::selected", G_CALLBACK (blank_delay_changed), self, 0);
    adw_preferences_group_add (behavior_group, GTK_WIDGET (self->blank_delay_row));
    g_signal_connect_object (self->session, "changed::idle-delay", G_CALLBACK (on_session_changed), self, 0);
  }

  if (self->screensaver) {
    self->auto_lock_row = ADW_SWITCH_ROW (adw_switch_row_new ());
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->auto_lock_row), _("Automatic Screen Lock"));
    adw_action_row_set_subtitle (ADW_ACTION_ROW (self->auto_lock_row), _("Locks the screen after it blanks"));
    g_settings_bind (self->screensaver, "lock-enabled", self->auto_lock_row, "active", G_SETTINGS_BIND_DEFAULT);
    adw_preferences_group_add (behavior_group, GTK_WIDGET (self->auto_lock_row));

    g_autoptr(GtkStringList) delays = gtk_string_list_new (NULL);
    for (guint i = 0; i < G_N_ELEMENTS (lock_delay_choices); i++)
      gtk_string_list_append (delays, _(lock_delay_choices[i].label));
    self->lock_delay_row = ADW_COMBO_ROW (adw_combo_row_new ());
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->lock_delay_row), _("Automatic Lock Delay"));
    adw_action_row_set_subtitle (ADW_ACTION_ROW (self->lock_delay_row), _("Time from screen blank to screen lock"));
    adw_combo_row_set_model (self->lock_delay_row, G_LIST_MODEL (delays));
    g_settings_bind (self->screensaver, "lock-enabled", self->lock_delay_row, "sensitive", G_SETTINGS_BIND_GET);
    g_signal_connect_object (self->lock_delay_row, "notify::selected", G_CALLBACK (lock_delay_changed), self, 0);
    adw_preferences_group_add (behavior_group, GTK_WIDGET (self->lock_delay_row));

    if (ss_schema && g_settings_schema_has_key (ss_schema, "ubuntu-lock-on-suspend")) {
      self->lock_suspend_row = ADW_SWITCH_ROW (adw_switch_row_new ());
      adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->lock_suspend_row), _("Lock Screen on Suspend"));
      g_settings_bind (self->screensaver, "ubuntu-lock-on-suspend", self->lock_suspend_row, "active", G_SETTINGS_BIND_DEFAULT);
      adw_preferences_group_add (behavior_group, GTK_WIDGET (self->lock_suspend_row));
    }

    g_signal_connect_object (self->screensaver, "changed", G_CALLBACK (on_screensaver_changed), self, 0);
  }

  if (self->notifications) {
    self->lock_notifications_row = ADW_SWITCH_ROW (adw_switch_row_new ());
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->lock_notifications_row), _("Lock Screen Notifications"));
    g_settings_bind (self->notifications, "show-in-lock-screen", self->lock_notifications_row, "active", G_SETTINGS_BIND_DEFAULT);
    adw_preferences_group_add (behavior_group, GTK_WIDGET (self->lock_notifications_row));
  }

  gtk_box_append (GTK_BOX (content), GTK_WIDGET (behavior_group));

  adw_clamp_set_child (ADW_CLAMP (clamp), content);
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (scroll), clamp);

  self->toasts = ADW_TOAST_OVERLAY (adw_toast_overlay_new ());
  adw_toast_overlay_set_child (self->toasts, scroll);
  adw_toolbar_view_set_content (ADW_TOOLBAR_VIEW (toolbar), GTK_WIDGET (self->toasts));
  gtk_widget_set_vexpand (toolbar, TRUE);
  gtk_box_append (GTK_BOX (self), toolbar);

  g_signal_connect (self, "map", G_CALLBACK (on_mapped), NULL);
  g_signal_connect (self, "unmap", G_CALLBACK (on_unmapped), NULL);

  sync_wallpaper_ui (self);
  sync_lss_controls (self);
  sync_system_lock_controls (self);
  if (!self->lss) {
    sync_effects_to_previews (self);
    update_preview_clock_style (self);
    update_preview_clock_text (self);
    update_preview_weather (self);
  }
}

GtkWidget *
norvi_lock_screen_new (void)
{
  return g_object_new (NORVI_TYPE_LOCK_SCREEN, NULL);
}
