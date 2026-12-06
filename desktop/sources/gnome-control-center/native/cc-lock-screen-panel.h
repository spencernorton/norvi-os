/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "shell/cc-panel.h"

G_BEGIN_DECLS
#define CC_TYPE_LOCK_SCREEN_PANEL (cc_lock_screen_panel_get_type ())
G_DECLARE_FINAL_TYPE (CcLockScreenPanel, cc_lock_screen_panel, CC, LOCK_SCREEN_PANEL, CcPanel)
G_END_DECLS
