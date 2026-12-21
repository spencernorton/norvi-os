/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "norvi-session-watch.h"
#include <string.h>

#define READER "/usr/libexec/norvi-ai-access"
#define WATCH "norvi-session-watch"

typedef struct {
  NorviSessionUpdate update;
  GSubprocess *job;
  GVariant *sample;
  guint poll_id, timeout_id, expiry_id;
} SessionWatch;

static GVariant *
parse_report (const char *text)
{
  g_autoptr(GVariant) report = NULL;
  g_autoptr(GVariant) turns = NULL;
  guint version, coverage, codex, claude;
  guint64 sampled;
  gboolean visible;
  gint64 now = g_get_monotonic_time ();

  if (!text || strlen (text) > 16384)
    return NULL;
  report = g_variant_parse (G_VARIANT_TYPE ("(utubuua(uutt))"), text, NULL, NULL, NULL);
  if (!report)
    return NULL;
  g_variant_get (report, "(utubuu@a(uutt))", &version, &sampled, &coverage, &visible,
                 &codex, &claude, &turns);
  if (version != 1 || sampled > (guint64) now || now - sampled >= 6 * G_USEC_PER_SEC ||
      coverage > 2 || (!coverage && g_variant_n_children (turns)) ||
      g_variant_n_children (turns) > 256 ||
      (!visible && (codex || claude)) || codex > 32768 || claude > 32768)
    return NULL;
  for (gsize i = 0; i < g_variant_n_children (turns); i++) {
    guint provider, state;
    guint64 started, observed;
    g_variant_get_child (turns, i, "(uutt)", &provider, &state, &started, &observed);
    if (observed > (guint64) now || provider > 6 || state > 3 || !started ||
        started > (guint64) (g_get_real_time () / G_USEC_PER_SEC + 60))
      return NULL;
  }
  return g_steal_pointer (&report);
}

static void
cancel_read (SessionWatch *watch)
{
  g_clear_handle_id (&watch->timeout_id, g_source_remove);
  if (watch->job)
    g_subprocess_force_exit (watch->job);
  g_clear_object (&watch->job);
}

/* Arm a separate deadline for each sampler. Expiry in one Helios instance
 * must not erase fresh reports or unrelated terminal client counts. */
static GVariant *
current_rows (GVariant *sample, gint64 now, gint64 *deadline)
{
  guint version, coverage, codex, claude;
  guint64 sampled;
  gboolean visible;
  g_autoptr(GVariant) turns = NULL;
  GVariantBuilder filtered;

  if (!sample)
    return NULL;
  g_variant_get (sample, "(utubuu@a(uutt))", &version, &sampled, &coverage, &visible,
                 &codex, &claude, &turns);
  *deadline = (gint64) sampled + 6 * G_USEC_PER_SEC;
  if (*deadline <= now)
    return NULL;
  g_variant_builder_init (&filtered, G_VARIANT_TYPE ("a(uut)"));
  for (gsize i = 0; i < g_variant_n_children (turns); i++) {
    guint provider, state;
    guint64 started, observed;
    g_variant_get_child (turns, i, "(uutt)", &provider, &state, &started, &observed);
    gint64 expiry = (gint64) observed + 6 * G_USEC_PER_SEC;
    if (expiry <= now) {
      coverage = 2;
      continue;
    }
    *deadline = MIN (*deadline, expiry);
    g_variant_builder_add (&filtered, "(uut)", provider, state, started);
  }
  return g_variant_ref_sink (g_variant_new ("(utubuua(uut))", version, sampled, coverage,
                                           visible, codex, claude, &filtered));
}

static gboolean
publish (gpointer data)
{
  GtkWidget *widget = data;
  SessionWatch *watch = g_object_get_data (G_OBJECT (widget), WATCH);
  gint64 now = g_get_monotonic_time ();
  gint64 deadline = 0;
  g_autoptr(GVariant) report = current_rows (watch->sample, now, &deadline);
  watch->expiry_id = 0;
  if (report)
    watch->expiry_id = g_timeout_add ((deadline - now + 999) / 1000, publish, widget);
  else
    g_clear_pointer (&watch->sample, g_variant_unref);
  watch->update (widget, report);
  return G_SOURCE_REMOVE;
}

static void
drop_sample (SessionWatch *watch)
{
  g_clear_handle_id (&watch->expiry_id, g_source_remove);
  g_clear_pointer (&watch->sample, g_variant_unref);
}

static void
read_finished (GObject *source, GAsyncResult *result, gpointer data)
{
  GWeakRef *ref = data;
  g_autoptr(GtkWidget) widget = g_weak_ref_get (ref);
  g_autoptr(GVariant) report = NULL;
  g_autofree char *text = NULL;
  gboolean ok = g_subprocess_communicate_utf8_finish (G_SUBPROCESS (source), result, &text, NULL, NULL);
  g_weak_ref_clear (ref);
  g_free (ref);
  SessionWatch *watch = widget ? g_object_get_data (G_OBJECT (widget), WATCH) : NULL;
  if (!watch || watch->job != G_SUBPROCESS (source))
    return;
  if (ok && g_subprocess_get_successful (watch->job))
    report = parse_report (text);
  g_clear_handle_id (&watch->timeout_id, g_source_remove);
  g_clear_object (&watch->job);
  drop_sample (watch);
  watch->sample = g_steal_pointer (&report);
  publish (widget);
}

static gboolean
read_expired (gpointer data)
{
  GtkWidget *widget = data;
  SessionWatch *watch = g_object_get_data (G_OBJECT (widget), WATCH);
  watch->timeout_id = 0;
  drop_sample (watch);
  cancel_read (watch);
  watch->update (widget, NULL);
  return G_SOURCE_REMOVE;
}

void
norvi_session_refresh (GtkWidget *widget)
{
  SessionWatch *watch = g_object_get_data (G_OBJECT (widget), WATCH);
  if (!watch || watch->job || !gtk_widget_get_mapped (widget))
    return;

  g_autoptr(GSubprocessLauncher) launcher =
    g_subprocess_launcher_new (G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE);
  char *env[] = { "PATH=/usr/bin", "LANG=C.UTF-8", NULL };
  g_subprocess_launcher_set_environ (launcher, env);
  g_subprocess_launcher_setenv (launcher, "HOME", g_get_home_dir (), TRUE);
  g_subprocess_launcher_set_cwd (launcher, "/");
  watch->job = g_subprocess_launcher_spawn (launcher, NULL, "/usr/bin/python3", "-ISB", READER, "1", "sessions", NULL);
  if (!watch->job) {
    drop_sample (watch);
    watch->update (widget, NULL);
    return;
  }
  GWeakRef *ref = g_new0 (GWeakRef, 1);
  g_weak_ref_init (ref, widget);
  watch->timeout_id = g_timeout_add (2200, read_expired, widget);
  g_subprocess_communicate_utf8_async (watch->job, NULL, NULL, read_finished, ref);
}

static gboolean
poll_session (gpointer data)
{
  norvi_session_refresh (data);
  return G_SOURCE_CONTINUE;
}

static void
mapped (GtkWidget *widget, SessionWatch *watch)
{
  if (!watch->poll_id)
    watch->poll_id = g_timeout_add (3000, poll_session, widget);
  norvi_session_refresh (widget);
}

static void
unmapped (GtkWidget *widget, SessionWatch *watch)
{
  g_clear_handle_id (&watch->poll_id, g_source_remove);
  drop_sample (watch);
  cancel_read (watch);
  watch->update (widget, NULL);
}

static void
watch_free (gpointer data)
{
  SessionWatch *watch = data;
  g_clear_handle_id (&watch->poll_id, g_source_remove);
  drop_sample (watch);
  cancel_read (watch);
  g_free (watch);
}

void
norvi_session_watch (GtkWidget *widget, NorviSessionUpdate update)
{
  SessionWatch *watch = g_new0 (SessionWatch, 1);
  watch->update = update;
  g_object_set_data_full (G_OBJECT (widget), WATCH, watch, watch_free);
  g_signal_connect (widget, "map", G_CALLBACK (mapped), watch);
  g_signal_connect (widget, "unmap", G_CALLBACK (unmapped), watch);
  if (gtk_widget_get_mapped (widget))
    mapped (widget, watch);
}
