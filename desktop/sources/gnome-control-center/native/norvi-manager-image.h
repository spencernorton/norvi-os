/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <gtk/gtk.h>
#include "norvi-manager-client.h"

void norvi_manager_image_load (NorviManagerClient *client, const char *asset, guint maximum_dimension,
                               GAsyncReadyCallback callback, gpointer data);
GdkTexture *norvi_manager_image_load_finish (NorviManagerClient *client,
                                            GAsyncResult *result, GError **error);
