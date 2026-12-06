/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <adwaita.h>
#include "norvi-manager-client.h"

G_BEGIN_DECLS
#define NORVI_TYPE_ICON_PLANS (norvi_icon_plans_get_type ())
G_DECLARE_FINAL_TYPE (NorviIconPlans, norvi_icon_plans, NORVI, ICON_PLANS, GObject)
NorviIconPlans *norvi_icon_plans_new (NorviManagerClient *client);
GtkWidget *norvi_icon_plans_get_sets_page (NorviIconPlans *self);
GtkWidget *norvi_icon_plans_get_backups_page (NorviIconPlans *self);
GtkWidget *norvi_icon_plans_get_maintenance_controls (NorviIconPlans *self);
void norvi_icon_plans_set_selection (NorviIconPlans *self, const char *desktop_id);
void norvi_icon_plans_refresh (NorviIconPlans *self);
void norvi_icon_plans_clear (NorviIconPlans *self);
gboolean norvi_icon_plans_exercise (NorviIconPlans *self, const char *action, const char *fixture);
G_END_DECLS
