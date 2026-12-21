/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <gtk/gtk.h>

/* NULL clears stale data. v1 reports contain coverage, terminal counts and
 * active Helios turns (provider enum, state enum, start time in Unix seconds). */
typedef void (*NorviSessionUpdate) (GtkWidget *widget,
                                    GVariant  *report);

void norvi_session_watch   (GtkWidget          *widget,
                            NorviSessionUpdate  update);
void norvi_session_refresh (GtkWidget          *widget);
