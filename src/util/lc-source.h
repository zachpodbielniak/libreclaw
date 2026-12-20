/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * lc-source.h - Timers that land on the loop the caller is running.
 *
 * g_timeout_add(), g_timeout_add_seconds() and g_idle_add() attach to
 * the *global default* main context.  So does g_source_attach(src,
 * NULL).  Pushing a context as thread-default does not change that --
 * it changes where g_task_new() and the *_async() family report, and
 * nothing else.
 *
 * lc_app_start_embedded() pushes the caller's context and its comment
 * claimed that this makes "any g_*_source_attach(src, NULL) inside
 * libreclaw component constructors pick it up instead of silently
 * landing on the default context".  It does not, and the difference is
 * invisible: under lc_app_new_embedded() -- which exists precisely so a
 * host can drive its own loop -- the matrix reconnect, the sync
 * watchdog, the email poll, the session reap, the cron minute tick, the
 * delivery-queue retry, the clawtilla-channel reconnect, the subagent
 * sweep and three heartbeats simply never fired.  Nothing logged.
 *
 * These capture the thread-default in the function that attaches the
 * source, which is the only place that knows it: naming the context at
 * the call sites has been tried and forgotten five times in this
 * codebase family.  With nothing pushed they behave exactly as the GLib
 * originals, because the thread-default is then the global default.
 *
 * Removal has to match.  g_source_remove() searches the global default
 * only, so a GLib source id from a private context either fails with a
 * critical or -- worse -- matches an unrelated source, since ids are
 * allocated per context and every context starts at 1.
 *
 * So what these return is a token of ours, monotonic and never reused,
 * and it must be passed to lc_source_remove() rather than to
 * g_source_remove().  A GLib id would have the same collision the
 * registry does: two contexts hand out the same number, and removing
 * one source destroys the other.
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

/**
 * lc_timeout_add_seconds:
 * @interval: seconds between calls
 * @function: (scope notified): the callback
 * @data: user data for @function
 *
 * As g_timeout_add_seconds(), but attached to the thread-default main
 * context rather than to the global default -- or, with none pushed,
 * to the context of the source being dispatched, and @function runs
 * with its context pushed (see lc_source_enter_dispatch_context()).
 *
 * Returns: a token for lc_source_remove(); not a GLib source id
 */
guint lc_timeout_add_seconds(guint interval, GSourceFunc function,
                             gpointer data);

/**
 * lc_timeout_add_seconds_full:
 * @priority: the source priority
 * @interval: seconds between calls
 * @function: (scope notified): the callback
 * @data: user data for @function
 * @notify: (nullable): called when the source is destroyed
 *
 * As g_timeout_add_seconds_full(), on the thread-default context.
 *
 * Returns: a token for lc_source_remove(); not a GLib source id
 */
guint lc_timeout_add_seconds_full(gint priority, guint interval,
                                  GSourceFunc function, gpointer data,
                                  GDestroyNotify notify);

/**
 * lc_timeout_add:
 * @interval_ms: milliseconds between calls
 * @function: (scope notified): the callback
 * @data: user data for @function
 *
 * As g_timeout_add(), on the thread-default context.
 *
 * Returns: a token for lc_source_remove(); not a GLib source id
 */
guint lc_timeout_add(guint interval_ms, GSourceFunc function,
                     gpointer data);

/**
 * lc_idle_add:
 * @function: (scope notified): the callback
 * @data: user data for @function
 *
 * As g_idle_add(), on the thread-default context.
 *
 * Returns: a token for lc_source_remove(); not a GLib source id
 */
guint lc_idle_add(GSourceFunc function, gpointer data);

/**
 * lc_source_remove:
 * @source_id: a token from one of the helpers above
 *
 * Destroys the source the token names, wherever it was attached.
 * g_source_remove() would search the global default only, and the
 * token is not a GLib source id in any case.
 *
 * An id of 0 is a no-op, so the usual `if (id) { remove; id = 0; }`
 * dance can be written without the branch.
 *
 * Returns: %TRUE if a source was found and destroyed
 */
gboolean lc_source_remove(guint source_id);

/**
 * lc_source_enter_dispatch_context:
 *
 * Pushes, as thread-default, the context of the source this thread is
 * dispatching, when nothing is pushed and that context is not the
 * global default (VENTURE #887).  For a callback reached from a source
 * the lc_ helpers did not attach -- a GFileMonitor's ::changed, a
 * SoupServer handler -- so that what it starts (an lc_ timer, a
 * g_task_new(), an *_async() call) reports to the loop it is running
 * on, not to the global default.  The lc_ helpers' own callbacks need
 * nothing: they run inside it already.
 *
 * Returns: (nullable) (transfer none): the context pushed, for
 *   lc_source_leave_dispatch_context(); %NULL when nothing was
 */
GMainContext *lc_source_enter_dispatch_context(void);

/**
 * lc_source_leave_dispatch_context:
 * @pushed: (nullable): what lc_source_enter_dispatch_context() returned
 *
 * Pops what lc_source_enter_dispatch_context() pushed, if anything.
 */
void lc_source_leave_dispatch_context(GMainContext *pushed);

/*
 * lc_source_test_count_live:
 *
 * Test seam (VENTURE #887): how many sources the helpers hold an entry
 * for -- attached and not yet destroyed.  Private to liblc.
 */
G_GNUC_INTERNAL
guint lc_source_test_count_live(void);

G_END_DECLS
