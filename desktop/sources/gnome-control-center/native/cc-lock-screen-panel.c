/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "config.h"
#include "cc-lock-screen-panel.h"
#include "norvi-lock-screen.h"

struct _CcLockScreenPanel {
  CcPanel parent_instance;
  GtkWidget *content;
};

CC_PANEL_REGISTER (CcLockScreenPanel, cc_lock_screen_panel)

static void
cc_lock_screen_panel_class_init (CcLockScreenPanelClass *klass)
{
  (void) klass;
}

static void
cc_lock_screen_panel_init (CcLockScreenPanel *self)
{
  self->content = norvi_lock_screen_new ();
  adw_navigation_page_set_child (ADW_NAVIGATION_PAGE (self), self->content);
}
