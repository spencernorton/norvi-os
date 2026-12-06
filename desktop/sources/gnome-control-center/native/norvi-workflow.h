/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <adwaita.h>

#define NORVI_TYPE_WORKFLOW (norvi_workflow_get_type ())
G_DECLARE_FINAL_TYPE (NorviWorkflow, norvi_workflow, NORVI, WORKFLOW, GObject)

NorviWorkflow *norvi_workflow_new (const char *panel_id);
GtkWidget *norvi_workflow_create_progress (NorviWorkflow *self);
GtkWidget *norvi_workflow_get_section (NorviWorkflow *self, const char *section);
void norvi_workflow_bind (NorviWorkflow *self, GDBusConnection *connection,
                          const char *owner, GVariant *capabilities, GVariant *limits,
                          guint64 revision, gboolean ready);
void norvi_workflow_set_ready (NorviWorkflow *self, gboolean ready);
void norvi_workflow_set_revalidating (NorviWorkflow *self, gboolean revalidating);
void norvi_workflow_clear (NorviWorkflow *self);
GVariant *norvi_workflow_dup_state (NorviWorkflow *self);
GVariant *norvi_workflow_dup_details (NorviWorkflow *self);
/* Private harness entry points use the same real selection/action paths. */
gboolean norvi_workflow_select (NorviWorkflow *self, const char *id);
gboolean norvi_workflow_select_application (NorviWorkflow *self, const char *id);
void norvi_workflow_set_embedded (NorviWorkflow *self, gboolean embedded);
gboolean norvi_workflow_exercise (NorviWorkflow *self, const char *action, const char *fixture);
