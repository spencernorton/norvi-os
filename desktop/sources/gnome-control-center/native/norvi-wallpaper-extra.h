/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <adwaita.h>
#include "norvi-manager-client.h"

G_BEGIN_DECLS

#define NORVI_TYPE_WALLPAPER_EXTRA (norvi_wallpaper_extra_get_type ())
G_DECLARE_FINAL_TYPE (NorviWallpaperExtra, norvi_wallpaper_extra, NORVI, WALLPAPER_EXTRA, GObject)

NorviWallpaperExtra *norvi_wallpaper_extra_new (NorviManagerClient *client);
GtkWidget *norvi_wallpaper_extra_get_health_page (NorviWallpaperExtra *self);
GtkWidget *norvi_wallpaper_extra_get_display_controls (NorviWallpaperExtra *self);
void norvi_wallpaper_extra_set_display (NorviWallpaperExtra *self,
                                        const char *id, const char *name,
                                        const char *remembered_id,
                                        gboolean can_bind, gboolean can_name,
                                        const char *topology);
void norvi_wallpaper_extra_refresh (NorviWallpaperExtra *self);
void norvi_wallpaper_extra_set_model_ready (NorviWallpaperExtra *self, gboolean ready);
void norvi_wallpaper_extra_clear (NorviWallpaperExtra *self);
/* Private harness actions go through the same enabled controls and client. */
gboolean norvi_wallpaper_extra_exercise (NorviWallpaperExtra *self,
                                         const char *action, const char *fixture);

G_END_DECLS
