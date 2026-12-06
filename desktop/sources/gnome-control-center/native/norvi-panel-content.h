/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <adwaita.h>

G_BEGIN_DECLS

#define NORVI_TYPE_PANEL_CONTENT (norvi_panel_content_get_type ())
G_DECLARE_FINAL_TYPE (NorviPanelContent, norvi_panel_content, NORVI, PANEL_CONTENT, GtkBox)

GtkWidget *norvi_panel_content_new            (const char *panel_id);
gboolean   norvi_panel_content_select_section (NorviPanelContent *self,
                                               const char        *section);
void       norvi_panel_content_cancel         (NorviPanelContent *self);
void       norvi_panel_content_select_application (NorviPanelContent *self,
                                               const char        *desktop_id);
void       norvi_panel_content_set_embedded   (NorviPanelContent *self,
                                               gboolean           embedded);
GVariant  *norvi_panel_content_dup_status     (NorviPanelContent *self);
GVariant  *norvi_panel_content_dup_workflow_details (NorviPanelContent *self);
GVariant  *norvi_panel_content_dup_workflow   (NorviPanelContent *self);
gboolean   norvi_panel_content_workflow_select (NorviPanelContent *self, const char *id);
gboolean   norvi_panel_content_workflow_exercise (NorviPanelContent *self, const char *action,
                                                  const char *fixture);

G_END_DECLS
