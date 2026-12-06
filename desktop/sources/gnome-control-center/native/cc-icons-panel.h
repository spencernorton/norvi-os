/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "shell/cc-panel.h"

G_BEGIN_DECLS
#define CC_TYPE_ICONS_PANEL (cc_icons_panel_get_type ())
G_DECLARE_FINAL_TYPE (CcIconsPanel, cc_icons_panel, CC, ICONS_PANEL, CcPanel)
G_END_DECLS
