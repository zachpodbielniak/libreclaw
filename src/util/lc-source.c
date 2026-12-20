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

/*
 * The loop the calling code is running on (VENTURE #887).
 *
 * The thread-default when one is pushed.  Otherwise, inside a dispatch,
 * the context of the source being dispatched: dispatching a source does
 * not push its context, so a timer, an idle, a file monitor or a socket
 * callback on an embedded host's private context sees no thread-default
 * at all, and reading only that sent every source it attached to the
 * global default -- a loop nobody runs there.  The matrix watchdog's
 * reconnect, the cron restart after a config reload and a cron-started
 * turn's completion all went that way.
 */
static GMainContext *
running_context(void)
{
    GMainContext *context = g_main_context_get_thread_default();
    GSource      *current;

    if (context != NULL)
        return context;

    current = g_main_current_source();
    if (current != NULL && !g_source_is_destroyed(current))
        return g_source_get_context(current);
    return NULL;
}

GMainContext *
lc_source_enter_dispatch_context(void)
{
    GMainContext *context;

    if (g_main_context_get_thread_default() != NULL)
        return NULL;

    context = running_context();
    if (context == NULL || context == g_main_context_default())
        return NULL;

    g_main_context_push_thread_default(context);
    return context;
}

void
lc_source_leave_dispatch_context(GMainContext *pushed)
{
    if (pushed != NULL)
        g_main_context_pop_thread_default(pushed);
}

/*
 * The callback as the caller gave it, run with the source's own context
 * pushed as thread-default, so whatever it starts -- another lc_ timer,
 * a g_task_new(), an *_async() call -- reports to the same loop.
 */
typedef struct {
    GSourceFunc    function;
    gpointer       data;
    GDestroyNotify notify;
    guint          token;      /* its entry in live_sources */
} Trampoline;

/*
 * The source is destroyed -- removed, or ended by its callback returning
 * G_SOURCE_REMOVE -- so its entry goes from the table too (VENTURE
 * #887).  Only lc_source_remove() used to take one out, and a one-shot
 * timer or idle that simply ran was kept, with its GSource, for the life
 * of the process.  GLib calls this with the context unlocked and the
 * context's own reference still held, so dropping ours here cannot
 * finalise the source under it.  Called after the callback has
 * returned even when the callback removed its own source.
 */
static void
trampoline_free(gpointer data)
{
    Trampoline *t = data;
    GSource    *source = NULL;

    g_mutex_lock(&source_lock);
    if (live_sources != NULL &&
        g_hash_table_steal_extended(live_sources,
                                    GUINT_TO_POINTER(t->token), NULL,
                                    (gpointer *)&source) == FALSE)
        source = NULL;
    g_mutex_unlock(&source_lock);

    if (source != NULL)
        g_source_unref(source);

    if (t->notify != NULL)
        t->notify(t->data);
    g_free(t);
}

static gboolean
trampoline_dispatch(gpointer data)
{
    Trampoline   *t = data;
    GMainContext *pushed;
    gboolean      again;

    pushed = lc_source_enter_dispatch_context();
    again = t->function(t->data);
    lc_source_leave_dispatch_context(pushed);
    return again;
}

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
    GMainContext *context = running_context();
    Trampoline   *t;
    guint token;

    if (priority != G_PRIORITY_DEFAULT)
        g_source_set_priority(source, priority);

    t = g_new0(Trampoline, 1);
    t->function = function;
    t->data     = data;
    t->notify   = notify;

    /*
     * Filed before it is attached: once attached it can run, and end,
     * on another thread, and its entry has to be there to be removed.
     */
    g_mutex_lock(&source_lock);

    if (live_sources == NULL)
        live_sources = g_hash_table_new_full(g_direct_hash, g_direct_equal,
                                             NULL,
                                             (GDestroyNotify)g_source_unref);

    token = next_token++;
    t->token = token;
    g_hash_table_insert(live_sources, GUINT_TO_POINTER(token), source);
    g_mutex_unlock(&source_lock);

    g_source_set_callback(source, trampoline_dispatch, t, trampoline_free);
    g_source_attach(source, context);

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

    /*
     * Taken out of the table first, under the lock, then destroyed
     * without it: destroying runs the trampoline's notify, which takes
     * the lock to drop the same entry (and finds it gone).  The
     * reference the table held is ours now, released after.  A second
     * removal finds nothing and says so rather than destroying a source
     * that has since been finalised.
     */
    g_mutex_lock(&source_lock);
    if (live_sources == NULL ||
        !g_hash_table_steal_extended(live_sources,
                                     GUINT_TO_POINTER(source_id), NULL,
                                     (gpointer *)&source))
        source = NULL;
    g_mutex_unlock(&source_lock);

    if (source == NULL)
        return FALSE;

    g_source_destroy(source);
    g_source_unref(source);
    return TRUE;
}

guint
lc_source_test_count_live(void)
{
    guint n;

    g_mutex_lock(&source_lock);
    n = live_sources != NULL ? g_hash_table_size(live_sources) : 0;
    g_mutex_unlock(&source_lock);
    return n;
}
