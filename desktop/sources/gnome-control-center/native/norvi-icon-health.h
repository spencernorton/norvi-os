/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <adwaita.h>
#include "norvi-manager-client.h"

G_BEGIN_DECLS
#define NORVI_TYPE_ICON_HEALTH (norvi_icon_health_get_type ())
G_DECLARE_FINAL_TYPE (NorviIconHealth, norvi_icon_health, NORVI, ICON_HEALTH, GObject)
NorviIconHealth *norvi_icon_health_new (NorviManagerClient *client);
GtkWidget *norvi_icon_health_get_page (NorviIconHealth *self);
void norvi_icon_health_refresh (NorviIconHealth *self);
void norvi_icon_health_clear (NorviIconHealth *self);
gboolean norvi_icon_health_exercise (NorviIconHealth *self, const char *action, const char *fixture);
G_END_DECLS
