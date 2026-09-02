/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * lc-source.c - Timers that land on the loop the caller is running.
 */

#include "util/lc-source.h"

/*
 * The sources these helpers attached, by a token of our own.
 *
 * Not by GLib's source id: ids are allocated *per context* and every
 * context starts at 1, so two contexts routinely hand out the same one.
 * Keying on it means the second timer's entry overwrites the first's,
 * and removing the first destroys the second -- which is the same class
 * of bug as calling g_source_remove() with an id from a private
 * context, arrived at from the other direction.  A test with two
 * contexts caught it; one with a single context cannot.
 *
 * The token is ours, monotonic and never reused, so it identifies one
 * source for the life of the process.  The table holds a reference, so
 * the GSource cannot be finalised while an id for it is outstanding.
 */
static GHashTable *live_sources;      /* token -> GSource* (owned) */
static guint       next_token = 1;
static GMutex      source_lock;

static guint
attach(GSource *source, GSourceFunc function, gpointer data,
       GDestroyNotify notify, gint priority)
{
    /*
     * The context is read here rather than at the call site.  Naming it
     * at the caller is what this codebase family has forgotten five
     * times; the function that attaches the source is the one place
     * that cannot forget.
     */
    GMainContext *context = g_main_context_get_thread_default();
    guint token;

    if (priority != G_PRIORITY_DEFAULT)
        g_source_set_priority(source, priority);

    g_source_set_callback(source, function, data, notify);
    g_source_attach(source, context);

    g_mutex_lock(&source_lock);

    if (live_sources == NULL)
        live_sources = g_hash_table_new_full(g_direct_hash, g_direct_equal,
                                             NULL,
                                             (GDestroyNotify)g_source_unref);

    token = next_token++;
    g_hash_table_insert(live_sources, GUINT_TO_POINTER(token), source);
    g_mutex_unlock(&source_lock);

    return token;
}

guint
lc_timeout_add_seconds(guint interval, GSourceFunc function, gpointer data)
{
    return attach(g_timeout_source_new_seconds(interval), function, data,
                  NULL, G_PRIORITY_DEFAULT);
}

guint
lc_timeout_add_seconds_full(gint priority, guint interval,
                            GSourceFunc function, gpointer data,
                            GDestroyNotify notify)
{
    return attach(g_timeout_source_new_seconds(interval), function, data,
                  notify, priority);
}

guint
lc_timeout_add(guint interval_ms, GSourceFunc function, gpointer data)
{
    return attach(g_timeout_source_new(interval_ms), function, data, NULL,
                  G_PRIORITY_DEFAULT);
}

guint
lc_idle_add(GSourceFunc function, gpointer data)
{
    return attach(g_idle_source_new(), function, data, NULL,
                  G_PRIORITY_DEFAULT_IDLE);
}

gboolean
lc_source_remove(guint source_id)
{
    GSource *source;

    if (source_id == 0)
        return FALSE;

    g_mutex_lock(&source_lock);

    source = (live_sources != NULL)
        ? g_hash_table_lookup(live_sources, GUINT_TO_POINTER(source_id))
        : NULL;

    if (source != NULL)
        g_source_destroy(source);

    /*
     * Dropped from the table after destroying, which also releases the
     * reference taken at attach time.  A second removal then finds
     * nothing and says so rather than destroying a source that has
     * since been finalised.
     */
    if (live_sources != NULL)
        g_hash_table_remove(live_sources, GUINT_TO_POINTER(source_id));

    g_mutex_unlock(&source_lock);

    return source != NULL;
}
