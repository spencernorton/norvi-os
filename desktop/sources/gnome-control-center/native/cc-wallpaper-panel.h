/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "shell/cc-panel.h"

G_BEGIN_DECLS
#define CC_TYPE_WALLPAPER_PANEL (cc_wallpaper_panel_get_type ())
G_DECLARE_FINAL_TYPE (CcWallpaperPanel, cc_wallpaper_panel, CC, WALLPAPER_PANEL, CcPanel)
G_END_DECLS
