/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <adwaita.h>

G_BEGIN_DECLS
#define NORVI_TYPE_LOCK_SCREEN (norvi_lock_screen_get_type ())
G_DECLARE_FINAL_TYPE (NorviLockScreen, norvi_lock_screen, NORVI, LOCK_SCREEN, GtkBox)

GtkWidget *norvi_lock_screen_new (void);
G_END_DECLS
