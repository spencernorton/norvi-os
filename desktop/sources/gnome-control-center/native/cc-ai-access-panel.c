/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "config.h"
#include <glib/gi18n.h>
#include <string.h>
#include "shell/cc-panel.h"
#include "norvi-session-watch.h"

G_DECLARE_FINAL_TYPE (CcAiAccessPanel, cc_ai_access_panel, CC, AI_ACCESS_PANEL, CcPanel)

struct _CcAiAccessPanel {
  CcPanel parent_instance;
  AdwPreferencesPage *catalog_page;
  AdwPreferencesGroup *tools;
  GtkWidget *search;
  GtkLabel *count;
  AdwActionRow *helios, *terminal, *cli[2];
  AdwPreferencesGroup *sessions;
  GPtrArray *live_rows;
  guint coverage;
  GVariant *apps, *turns;
  GSubprocess *job;
  guint timeout_id;
};

CC_PANEL_REGISTER (CcAiAccessPanel, cc_ai_access_panel)

static AdwPreferencesPage *
add_page (AdwNavigationView *nav,
          const char        *name,
          const char        *tag)
{
  GtkWidget *content = adw_preferences_page_new ();
  GtkWidget *toolbar = adw_toolbar_view_new ();
  AdwNavigationPage *page = adw_navigation_page_new_with_tag (toolbar, name, tag);

  adw_toolbar_view_add_top_bar (ADW_TOOLBAR_VIEW (toolbar), adw_header_bar_new ());
  adw_toolbar_view_set_content (ADW_TOOLBAR_VIEW (toolbar), content);
  adw_navigation_view_add (nav, page);
  return ADW_PREFERENCES_PAGE (content);
}

static AdwPreferencesGroup *
section (AdwPreferencesPage *page,
         const char         *title,
         const char         *description)
{
  AdwPreferencesGroup *group = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
  if (title)
    adw_preferences_group_set_title (group, title);
  if (description)
    adw_preferences_group_set_description (group, description);
  adw_preferences_page_add (page, group);
  return group;
}

static void
open_page (AdwActionRow *item, AdwNavigationView *nav)
{
  adw_navigation_view_push_by_tag (nav, g_object_get_data (G_OBJECT (item), "page-tag"));
}

static AdwActionRow *
row (AdwPreferencesGroup *group,
     const char          *icon,
     const char          *title,
     const char          *subtitle,
     const char          *value,
     AdwNavigationView   *nav,
     const char          *tag)
{
  AdwActionRow *item = ADW_ACTION_ROW (adw_action_row_new ());
  adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (item), FALSE);
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (item), title);
  if (subtitle)
    adw_action_row_set_subtitle (item, subtitle);
  if (icon)
    adw_action_row_add_prefix (item, gtk_image_new_from_icon_name (icon));
  if (value) {
    GtkWidget *text = gtk_label_new (value);
    gtk_widget_add_css_class (text, "dim-label");
    adw_action_row_add_suffix (item, text);
  }
  if (tag) {
    gtk_list_box_row_set_activatable (GTK_LIST_BOX_ROW (item), TRUE);
    g_object_set_data_full (G_OBJECT (item), "page-tag", g_strdup (tag), g_free);
    g_signal_connect_object (item, "activated", G_CALLBACK (open_page), nav, 0);
    adw_action_row_add_suffix (item, gtk_image_new_from_icon_name ("go-next-symbolic"));
  }
  adw_preferences_group_add (group, GTK_WIDGET (item));
  return item;
}


static const char *
app_icon (CcAiAccessPanel *self, const char *package)
{
  GtkIconTheme *theme = gtk_icon_theme_get_for_display (gtk_widget_get_display (GTK_WIDGET (self)));
  gboolean helios = g_str_equal (package, "helios");
  const char *name = helios ? "dev.norvi.Helios" : "norvi-office";
  if (gtk_icon_theme_has_icon (theme, name))
    return name;
  return helios ? "org.gnome.Settings-ai-access-symbolic" : "x-office-document-symbolic";
}

static const char *
app_name (const char *package)
{
  if (g_str_equal (package, "norvi-office"))
    return _("Norvi Office");
  if (g_str_equal (package, "helios"))
    return _("Helios");
  return NULL;
}

static const char *
desktop_title (const char *id)
{
  if (g_str_equal (id, "desktop_click")) return _("Click a Control");
  if (g_str_equal (id, "desktop_inspect")) return _("Inspect a Window");
  if (g_str_equal (id, "desktop_open_app")) return _("Open an App");
  if (g_str_equal (id, "desktop_screenshot")) return _("Capture the Screen");
  if (g_str_equal (id, "desktop_type")) return _("Type Text or Press a Key");
  if (g_str_equal (id, "desktop_windows")) return _("List Windows");
  return NULL;
}

/* These labels describe the reviewed catalog. They grant no access. */
static const char *
effect_hint (const char *id)
{
  if (g_str_equal (id, "desktop_screenshot") || g_str_equal (id, "desktop_inspect") ||
      g_str_equal (id, "desktop_windows"))
    return _("View private screen content");
  if (g_str_equal (id, "desktop_click") || g_str_equal (id, "desktop_type"))
    return _("Control mouse or keyboard");
  if (g_str_equal (id, "desktop_open_app"))
    return _("Open an app");
  if (g_str_equal (id, "office_python") || g_str_equal (id, "office_command") ||
      g_str_equal (id, "office_batch"))
    return _("Run commands or multiple actions");
  if (g_str_has_prefix (id, "doc_"))
    return _("Read private document content");
  if (g_str_has_prefix (id, "writer_") || g_str_has_prefix (id, "calc_") ||
      g_str_equal (id, "office_save") || g_str_equal (id, "office_undo"))
    return _("May change a document");
  return _("Effects unverified");
}

static void
render (CcAiAccessPanel *self)
{
  GtkEditable *entry = GTK_EDITABLE (self->search);
  g_autofree char *filter = g_utf8_casefold (gtk_editable_get_text (entry), -1);
  g_autofree char *query = g_strdelimit (g_strdup (filter), " ", '_');
  guint matches = 0;

  if (self->tools)
    adw_preferences_page_remove (self->catalog_page, self->tools);
  self->tools = section (self->catalog_page, _("Installed Apps"),
                         _("These tools are declared by installed apps. Listing them grants no access."));
  if (self->job) {
    row (self->tools, NULL, _("Checking installed apps…"), NULL, NULL, NULL, NULL);
    return;
  }
  if (!self->apps) {
    row (self->tools, "dialog-warning-symbolic", _("Catalog Unavailable"),
         _("The local tool inventory is unavailable."), NULL, NULL, NULL);
    return;
  }

  if (!g_variant_n_children (self->apps)) {
    row (self->tools, "application-x-executable-symbolic", _("No Supported Apps Installed"),
         _("Settings can list tools from Helios and Norvi Office."), NULL, NULL, NULL);
    return;
  }

  for (gsize i = 0; i < g_variant_n_children (self->apps); i++) {
    const char *package, *version;
    g_autoptr(GVariant) names = NULL;
    g_variant_get_child (self->apps, i, "(&s&s@as)", &package, &version, &names);
    const char *name = app_name (package);
    g_autofree char *key = g_utf8_casefold (name, -1);
    gboolean include = strstr (key, filter) || strstr (package, filter);
    if (!g_variant_n_children (names)) {
      if (include) {
        row (self->tools, "dialog-warning-symbolic", name,
             _("Tool list unavailable for this installation."), NULL, NULL, NULL);
        matches++;
      }
      continue;
    }
    g_autoptr(AdwExpanderRow) app = g_object_ref_sink (ADW_EXPANDER_ROW (adw_expander_row_new ()));
    g_autofree char *details = g_strdup_printf (_("Version %s"), version);
    adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (app), FALSE);
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (app), name);
    adw_expander_row_set_subtitle (app, details);
    GtkWidget *image = gtk_image_new_from_icon_name (app_icon (self, package));
    gtk_image_set_pixel_size (GTK_IMAGE (image), 32);
    adw_expander_row_add_prefix (app, image);

    guint count = 0;
    for (gsize j = 0; j < g_variant_n_children (names); j++) {
      const char *id;
      g_variant_get_child (names, j, "&s", &id);
      const char *friendly = desktop_title (id);
      g_autofree char *words = friendly ? g_utf8_casefold (friendly, -1) : NULL;
      g_autofree char *effect = g_utf8_casefold (effect_hint (id), -1);
      if (!include && !strstr (id, query) && (!words || !strstr (words, filter)) &&
          (!effect || !strstr (effect, filter)))
        continue;
      g_autofree char *title = g_strdelimit (g_strdup (id), "_", ' ');
      for (gsize k = 0; title[k]; k++)
        if (k == 0 || title[k - 1] == ' ')
          title[k] = g_ascii_toupper (title[k]);
      GtkWidget *tool = adw_action_row_new ();
      adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (tool), FALSE);
      adw_preferences_row_set_title (ADW_PREFERENCES_ROW (tool), friendly ? friendly : title);
      g_autofree char *detail = g_strdup_printf ("%s · %s", effect_hint (id), id);
      adw_action_row_set_subtitle (ADW_ACTION_ROW (tool), detail);
      adw_expander_row_add_row (app, tool);
      count++;
    }
    if (count > 0) {
      g_autofree char *label = g_strdup_printf (ngettext ("%u tool", "%u tools", count), count);
      GtkWidget *number = gtk_label_new (label);
      gtk_widget_add_css_class (number, "dim-label");
      adw_expander_row_add_suffix (app, number);
      adw_expander_row_set_expanded (app, *filter != '\0');
      adw_preferences_group_add (self->tools, GTK_WIDGET (app));
      matches += count;
    }
  }
  if (matches == 0)
    row (self->tools, "edit-find-symbolic", *filter ? _("No Matching Tools") : _("No Supported Tools"),
         NULL, NULL, NULL, NULL);
}

static gboolean
validate (GVariant *reply, GVariant **apps, guint *count, gboolean *partial)
{
  guint major;
  guint seen = 0;
  if (g_variant_get_size (reply) > 12288)
    return FALSE;
  g_variant_get (reply, "(u@a(ssas))", &major, apps);
  if (major != 1 || g_variant_n_children (*apps) > 2)
    return FALSE;
  *count = 0;
  for (gsize i = 0; i < g_variant_n_children (*apps); i++) {
    const char *package, *version, *last = NULL;
    g_autoptr(GVariant) names = NULL;
    g_variant_get_child (*apps, i, "(&s&s@as)", &package, &version, &names);
    guint bit = g_str_equal (package, "helios") ? 1 : 2;
    if (!app_name (package) || (seen & bit) ||
        (version[0] && !g_regex_match_simple ("^[A-Za-z0-9:.~+-]{1,64}\\z", version, 0, 0)) ||
        (!version[0] && g_variant_n_children (names)) || g_variant_n_children (names) > 64)
      return FALSE;
    seen |= bit;
    if (!g_variant_n_children (names))
      *partial = TRUE;
    for (gsize j = 0; j < g_variant_n_children (names); j++) {
      const char *id;
      g_variant_get_child (names, j, "&s", &id);
      if (!g_regex_match_simple ("^[a-z][a-z0-9_]{1,47}\\z", id, 0, 0) || (last && strcmp (id, last) <= 0))
        return FALSE;
      last = id;
      (*count)++;
    }
  }
  return TRUE;
}

static void
make_desktop (AdwNavigationView *nav)
{
  AdwPreferencesPage *page = add_page (nav, _("Screen & Workspaces"), "desktop");
  AdwPreferencesGroup *g = section (page, _("Screen &amp; Input"),
    _("AI Access cannot grant screen or input access. Apps may have separate desktop permissions."));
  row (g, "org.gnome.Settings-display-symbolic", _("View a Selected Window"), NULL, _("Not supported"), NULL, NULL);
  row (g, "input-mouse-symbolic", _("Control Mouse & Keyboard"), NULL, _("Not supported"), NULL, NULL);
  row (g, "edit-paste-symbolic", _("Read Clipboard"), NULL, _("Not supported"), NULL, NULL);
  g = section (page, _("Workspaces"), NULL);
  row (g, "view-grid-symbolic", _("Private Desktop"), _("An isolated environment for AI tasks"), _("Not supported"), NULL, NULL);
  row (g, "window-new-symbolic", _("Move Windows"), _("Changing workspaces grants no access"), _("Not supported"), NULL, NULL);
}


static const char *const clients[] = { "Codex CLI", "Claude Code" };
static char *
terminal_count (guint count)
{
  if (count == 0)
    return g_strdup (_("None detected"));
  return g_strdup_printf (ngettext ("%u open client", "%u open clients", count), count);
}

static void
display_turns (CcAiAccessPanel *self, guint coverage, GVariant *turns)
{
  const char *providers[] = { "Codex", "Claude Code", "Gemini", "Kimi", "Muse",
                              "OpenRouter", _("Other provider") };
  const char *states[] = { _("Working"), _("Using a tool"), _("Needs a reply"), _("Waiting") };
  const char *icons[] = { "media-playback-start-symbolic", "applications-engineering-symbolic",
                          "dialog-question-symbolic", "alarm-symbolic" };
  guint count = turns ? g_variant_n_children (turns) : 0;
  guint questions = 0;

  if (self->coverage == coverage && ((!self->turns && !turns) ||
      (self->turns && turns && g_variant_equal (self->turns, turns))))
    return;
  g_clear_pointer (&self->turns, g_variant_unref);
  self->turns = turns ? g_variant_ref (turns) : NULL;
  self->coverage = coverage;

  while (self->live_rows->len > count)
    adw_preferences_group_remove (self->sessions,
      g_ptr_array_steal_index (self->live_rows, self->live_rows->len - 1));
  g_autoptr(GDateTime) now = g_date_time_new_now_local ();
  for (guint i = 0; i < count; i++) {
    guint provider, state;
    guint64 started;
    g_variant_get_child (turns, i, "(uut)", &provider, &state, &started);
    questions += state == 2;
    if (i == self->live_rows->len) {
      AdwActionRow *item = row (self->sessions, NULL, "", NULL, NULL, NULL, NULL);
      GtkWidget *icon = gtk_image_new ();
      adw_action_row_add_prefix (item, icon);
      g_object_set_data (G_OBJECT (item), "activity-icon", icon);
      g_ptr_array_add (self->live_rows, item);
    }
    AdwActionRow *item = g_ptr_array_index (self->live_rows, i);
    GtkImage *icon = g_object_get_data (G_OBJECT (item), "activity-icon");
    gtk_image_set_from_icon_name (icon, icons[state]);
    if (state == 2)
      gtk_widget_add_css_class (GTK_WIDGET (icon), "accent");
    else
      gtk_widget_remove_css_class (GTK_WIDGET (icon), "accent");
    g_autoptr(GDateTime) date = g_date_time_new_from_unix_local (started);
    gboolean today = g_date_time_get_year (date) == g_date_time_get_year (now) &&
                     g_date_time_get_day_of_year (date) == g_date_time_get_day_of_year (now);
    g_autofree char *time = g_date_time_format (date, today ? "%X" : "%x %X");
    g_autofree char *description = g_strdup_printf (_("%s · Started %s"), states[state], time);
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (item), providers[provider]);
    adw_action_row_set_subtitle (item, description);
  }
  g_autofree char *total = g_strdup_printf (
    ngettext ("%u active session", "%u active sessions", count), count);
  g_autofree char *detail = NULL;
  if (coverage == 0)
    detail = g_strdup (_("Session status unavailable"));
  else if (coverage == 2)
    detail = g_strdup_printf (ngettext ("%u confirmed session · Partial view",
                                        "%u confirmed sessions · Partial view", count), count);
  else if (!count)
    detail = g_strdup (_("No active sessions"));
  else if (questions)
    detail = g_strdup_printf (ngettext ("%s · %u needs a reply", "%s · %u need a reply", questions),
                              total, questions);
  else
    detail = g_strdup (total);
  adw_action_row_set_subtitle (self->helios, detail);
  adw_preferences_group_set_title (self->sessions, detail);
  adw_preferences_group_set_description (self->sessions,
    coverage == 0 ? _("Live status needs a compatible Helios version and its default profile. Settings checks again automatically.") :
    coverage == 2 ? _("Some activity couldn’t be confirmed. Only current reports are shown.") :
    _("Shows active turns in your default Helios profile. Idle chats are hidden."));
}

static void
display_live (GtkWidget *widget, GVariant *report)
{
  CcAiAccessPanel *self = CC_AI_ACCESS_PANEL (widget);
  g_autoptr(GVariant) turns = NULL;
  gboolean visible = FALSE;
  guint coverage = 0, codex = 0, claude = 0;
  if (!self->live_rows)
    return;
  if (report) {
    guint version;
    guint64 sampled;
    g_variant_get (report, "(utubuu@a(uut))", &version, &sampled, &coverage, &visible,
                   &codex, &claude, &turns);
  }
  display_turns (self, coverage, turns);
  AdwActionRow *items[] = { self->terminal, self->cli[0], self->cli[1] };
  guint counts[] = { codex + claude, codex, claude };
  for (guint i = 0; i < G_N_ELEMENTS (items); i++) {
    g_autofree char *text = visible ? terminal_count (counts[i]) : g_strdup (_("Status unavailable"));
    if (g_strcmp0 (adw_action_row_get_subtitle (items[i]), text) != 0)
      adw_action_row_set_subtitle (items[i], text);
  }
}

static void
make_live (CcAiAccessPanel *self, AdwNavigationView *nav, AdwPreferencesPage *page)
{
  AdwPreferencesGroup *g = section (page, _("Live Sessions"), NULL);
  GtkWidget *refresh = gtk_button_new_from_icon_name ("view-refresh-symbolic");
  gtk_widget_add_css_class (refresh, "flat");
  gtk_widget_set_tooltip_text (refresh, _("Refresh Live Sessions"));
  gtk_accessible_update_property (GTK_ACCESSIBLE (refresh), GTK_ACCESSIBLE_PROPERTY_LABEL,
                                  _("Refresh Live Sessions"), -1);
  g_signal_connect_object (refresh, "clicked", G_CALLBACK (norvi_session_refresh), self, G_CONNECT_SWAPPED);
  adw_preferences_group_set_header_suffix (g, refresh);
  self->helios = row (g, app_icon (self, "helios"), _("Helios"), _("Checking sessions…"), _("Limited"), nav, "helios");
  self->terminal = row (g, "utilities-terminal-symbolic", _("Terminal Clients"),
                        _("Checking clients…"), NULL, nav, "terminals");
  AdwPreferencesPage *live = add_page (nav, _("Helios Sessions"), "helios");
  self->sessions = section (live, _("Checking sessions…"), NULL);
  section (live, NULL, _("This view is read-only. Use Helios to answer requests and stop sessions. AI Access cannot change their permissions."));
  self->coverage = G_MAXUINT;
  self->live_rows = g_ptr_array_new ();
  AdwPreferencesPage *terminals = add_page (nav, _("Terminal Clients"), "terminals");
  g = section (terminals, _("Open Clients"),
               _("Counts supported Codex CLI and Claude Code programs attached to your terminals. An open client may be idle."));
  for (guint i = 0; i < 2; i++)
    self->cli[i] = row (g, "utilities-terminal-symbolic", clients[i],
                        _("Checking clients…"), NULL, NULL, NULL);
  section (terminals, NULL, _("Status only. Background services, other accounts and custom installations may be missing. Commands and conversations stay private."));
  norvi_session_watch (GTK_WIDGET (self), display_live);
}

static void
load_inventory (CcAiAccessPanel *self, const char *data)
{
  g_autoptr(GVariant) reply = NULL;
  g_autoptr(GVariant) apps = NULL;
  guint count;
  gboolean partial = FALSE;

  g_clear_pointer (&self->apps, g_variant_unref);
  if (data && strlen (data) <= 16384)
    reply = g_variant_parse (G_VARIANT_TYPE ("(ua(ssas))"), data, NULL, NULL, NULL);
  if (reply && validate (reply, &apps, &count, &partial)) {
    g_autofree char *total = g_strdup_printf (ngettext ("%u tool", "%u tools", count), count);
    g_autofree char *label = partial ? g_strdup_printf (_("%s · Partial view"), total) : g_strdup (total);
    gtk_label_set_text (self->count, label);
    self->apps = g_steal_pointer (&apps);
  } else {
    gtk_label_set_text (self->count, _("Unavailable"));
  }
  render (self);
}

static void
cancel_catalog (CcAiAccessPanel *self)
{
  g_clear_handle_id (&self->timeout_id, g_source_remove);
  if (self->job)
    g_subprocess_force_exit (self->job);
  g_clear_object (&self->job);
}

static gboolean
catalog_expired (gpointer data)
{
  CcAiAccessPanel *self = data;
  self->timeout_id = 0;
  cancel_catalog (self);
  load_inventory (self, NULL);
  return G_SOURCE_REMOVE;
}

static void
catalog_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  GWeakRef *ref = data;
  g_autoptr(CcAiAccessPanel) self = g_weak_ref_get (ref);
  g_autofree char *out = NULL;
  gboolean ok = g_subprocess_communicate_utf8_finish (G_SUBPROCESS (source), result, &out, NULL, NULL) &&
                g_subprocess_get_successful (G_SUBPROCESS (source));
  g_weak_ref_clear (ref);
  g_free (ref);
  if (!self || self->job != G_SUBPROCESS (source))
    return;
  g_clear_handle_id (&self->timeout_id, g_source_remove);
  g_clear_object (&self->job);
  load_inventory (self, ok ? out : NULL);
}

static void
refresh_catalog (CcAiAccessPanel *self)
{
  if (self->job || !gtk_widget_get_mapped (GTK_WIDGET (self)))
    return;
  g_autoptr(GSubprocessLauncher) launcher =
    g_subprocess_launcher_new (G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE);
  char *env[] = { "PATH=/usr/bin", "LANG=C.UTF-8", NULL };
  g_subprocess_launcher_set_environ (launcher, env);
  g_subprocess_launcher_set_cwd (launcher, "/");
  self->job = g_subprocess_launcher_spawn (launcher, NULL, "/usr/bin/python3", "-ISB",
                                           "/usr/libexec/norvi-ai-access", "1", "catalog", NULL);
  if (!self->job) {
    load_inventory (self, NULL);
    return;
  }
  g_clear_pointer (&self->apps, g_variant_unref);
  gtk_label_set_text (self->count, _("Checking…"));
  render (self);
  GWeakRef *ref = g_new0 (GWeakRef, 1);
  g_weak_ref_init (ref, self);
  self->timeout_id = g_timeout_add (5000, catalog_expired, self);
  g_subprocess_communicate_utf8_async (self->job, NULL, NULL, catalog_ready, ref);
}

static void
cc_ai_access_panel_dispose (GObject *object)
{
  CcAiAccessPanel *self = CC_AI_ACCESS_PANEL (object);
  cancel_catalog (self);
  g_clear_pointer (&self->apps, g_variant_unref);
  g_clear_pointer (&self->live_rows, g_ptr_array_unref);
  g_clear_pointer (&self->turns, g_variant_unref);
  G_OBJECT_CLASS (cc_ai_access_panel_parent_class)->dispose (object);
}

static void
cc_ai_access_panel_class_init (CcAiAccessPanelClass *klass)
{
  G_OBJECT_CLASS (klass)->dispose = cc_ai_access_panel_dispose;
}

static void
focus_search (AdwNavigationPage *page, CcAiAccessPanel *self)
{
  (void) page;
  gtk_widget_grab_focus (self->search);
}

static void
cc_ai_access_panel_init (CcAiAccessPanel *self)
{
  AdwNavigationView *nav = ADW_NAVIGATION_VIEW (adw_navigation_view_new ());
  AdwPreferencesPage *page = add_page (nav, _("AI Access"), "overview");
  make_live (self, nav, page);
  AdwPreferencesGroup *g = section (page, _("Access Controls"),
    _("This view is read-only. Each app manages its own permissions."));
  AdwActionRow *browse = row (g, "view-grid-symbolic", _("Apps & Tools"), NULL, NULL, NULL, NULL);
  gtk_list_box_row_set_activatable (GTK_LIST_BOX_ROW (browse), TRUE);
  g_object_set_data (G_OBJECT (browse), "page-tag", "catalog");
  g_signal_connect_object (browse, "activated", G_CALLBACK (open_page), nav, 0);
  self->count = GTK_LABEL (gtk_label_new (_("Checking…")));
  gtk_widget_add_css_class (GTK_WIDGET (self->count), "dim-label");
  adw_action_row_add_suffix (browse, GTK_WIDGET (self->count));
  adw_action_row_add_suffix (browse, gtk_image_new_from_icon_name ("go-next-symbolic"));
  row (g, "changes-allow-symbolic", _("Permissions"), _("Managed by each app"), NULL, nav, "permissions");
  row (g, "video-display-symbolic", _("Screen & Workspaces"), NULL, _("Not supported"), nav, "desktop");

  self->catalog_page = add_page (nav, _("Apps & Tools"), "catalog");
  self->search = gtk_search_entry_new ();
  gtk_search_entry_set_placeholder_text (GTK_SEARCH_ENTRY (self->search), _("Search apps, tools and effects"));
  g = section (self->catalog_page, _("Find Tools"), NULL);
  GtkWidget *refresh = gtk_button_new_from_icon_name ("view-refresh-symbolic");
  gtk_widget_add_css_class (refresh, "flat");
  gtk_widget_set_tooltip_text (refresh, _("Refresh Apps and Tools"));
  gtk_accessible_update_property (GTK_ACCESSIBLE (refresh), GTK_ACCESSIBLE_PROPERTY_LABEL,
                                  _("Refresh Apps and Tools"), -1);
  g_signal_connect_object (refresh, "clicked", G_CALLBACK (refresh_catalog), self, G_CONNECT_SWAPPED);
  adw_preferences_group_set_header_suffix (g, refresh);
  adw_preferences_group_add (g, self->search);
  g_signal_connect_object (adw_navigation_view_find_page (nav, "catalog"), "shown",
                           G_CALLBACK (focus_search), self, 0);
  g_signal_connect_object (self->search, "search-changed", G_CALLBACK (render), self, G_CONNECT_SWAPPED);

  g = section (add_page (nav, _("Permissions"), "permissions"), _("Where to Manage Access"),
               _("AI Access cannot approve requests, revoke permissions or stop sessions."));
  row (g, app_icon (self, "helios"), _("Helios"),
       _("Use the original session in Helios to review requests or stop a task."), NULL, NULL, NULL);
  row (g, "utilities-terminal-symbolic", _("Terminal Clients"),
       _("Check the permissions and prompts in the terminal where you started the client."), NULL, NULL, NULL);
  make_desktop (nav);
  adw_navigation_page_set_child (ADW_NAVIGATION_PAGE (self), GTK_WIDGET (nav));
  g_signal_connect (self, "map", G_CALLBACK (refresh_catalog), NULL);
  g_signal_connect (self, "unmap", G_CALLBACK (cancel_catalog), NULL);
}
