/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <adwaita.h>

G_BEGIN_DECLS
#define NORVI_TYPE_ICON_INFO (norvi_icon_info_get_type ())
G_DECLARE_FINAL_TYPE (NorviIconInfo, norvi_icon_info, NORVI, ICON_INFO, GObject)

NorviIconInfo *norvi_icon_info_new (void);
/* Borrowed widgets; the caller may parent each exactly once. */
GtkWidget *norvi_icon_info_get_details (NorviIconInfo *self);
GtkWidget *norvi_icon_info_get_artwork_notes (NorviIconInfo *self);
/* Complete a{sv} properties. Invalid data clears the affected view. */
gboolean norvi_icon_info_set_application (NorviIconInfo *self, GVariant *properties);
gboolean norvi_icon_info_set_prepared (NorviIconInfo *self, GVariant *properties);
void norvi_icon_info_select_draft (NorviIconInfo *self);
gboolean norvi_icon_info_select_application_artwork (NorviIconInfo *self, const char *kind);
void norvi_icon_info_clear_application (NorviIconInfo *self);
void norvi_icon_info_clear_prepared (NorviIconInfo *self);
/* asset-selected(const char *object_path): available assets only, never '/'.
 * The caller owns IPC, generation checks, asset leases and image loading. */
G_END_DECLS
