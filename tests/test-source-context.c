/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-source-context.c - Timers land on the loop the caller is running
 *
 * lc_app_start_embedded() pushes the caller's #GMainContext as the
 * thread-default and its comment claimed that this makes "any
 * g_*_source_attach(src, NULL) inside libreclaw component constructors
 * pick it up instead of silently landing on the default context".
 *
 * It does not.  g_source_attach(src, NULL) resolves to the *global*
 * default, and so do g_timeout_add(), g_timeout_add_seconds() and
 * g_idle_add(); a pushed thread-default changes g_task_new() and the
 * *_async() family and nothing else.  So under lc_app_new_embedded() --
 * which exists so a host can drive its own loop -- twenty-two timers
 * never fired, and nothing logged.
 *
 * The assertions here are on the *private* context being driven and the
 * global default not being, because a test that only checks the timer
 * eventually fires cannot tell the two versions apart.
 */

#include <libreclaw.h>

#include "util/lc-source.h"

static guint fired;

static gboolean
count_one(gpointer data)
{
    (void)data;

    fired++;

    return G_SOURCE_REMOVE;
}

/* Drive @context until @fired moves or the budget runs out. */
static void
pump(GMainContext *context, guint turns)
{
    guint i;

    for (i = 0; i < turns && fired == 0; i++) {
        g_main_context_iteration(context, FALSE);
        g_usleep(1000);
    }
}

static void
test_a_timeout_lands_on_the_pushed_context(void)
{
    g_autoptr(GMainContext) private_context = g_main_context_new();
    guint id;

    fired = 0;

    g_main_context_push_thread_default(private_context);
    id = lc_timeout_add(1, count_one, NULL);
    g_main_context_pop_thread_default(private_context);

    g_assert_cmpuint(id, >, 0);

    /*
     * The global default must NOT dispatch it.  This is the assertion
     * that separates the fix from the bug: g_timeout_add() passes the
     * "it fires eventually" test and fails this one.
     */
    pump(g_main_context_default(), 50);
    g_assert_cmpuint(fired, ==, 0);

    pump(private_context, 500);
    g_assert_cmpuint(fired, ==, 1);
}

static void
test_an_idle_lands_on_the_pushed_context(void)
{
    g_autoptr(GMainContext) private_context = g_main_context_new();

    fired = 0;

    g_main_context_push_thread_default(private_context);
    lc_idle_add(count_one, NULL);
    g_main_context_pop_thread_default(private_context);

    pump(g_main_context_default(), 50);
    g_assert_cmpuint(fired, ==, 0);

    pump(private_context, 500);
    g_assert_cmpuint(fired, ==, 1);
}

/*
 * With nothing pushed the behaviour is the GLib original, because the
 * thread-default is then the global default.  Without this the fix
 * could quietly break every non-embedded app.
 */
static void
test_with_nothing_pushed_it_is_the_default_context(void)
{
    fired = 0;

    lc_timeout_add(1, count_one, NULL);

    pump(g_main_context_default(), 500);
    g_assert_cmpuint(fired, ==, 1);
}

/*
 * Removal has to find the source where it actually is.
 *
 * g_source_remove() searches the global default only, and ids are
 * allocated per context with every context starting at 1 -- so an id
 * from a private context either criticals or matches an unrelated
 * source and destroys that instead.
 */
static void
test_removal_finds_the_right_context(void)
{
    g_autoptr(GMainContext) private_context = g_main_context_new();
    guint id;

    fired = 0;

    g_main_context_push_thread_default(private_context);
    id = lc_timeout_add(1, count_one, NULL);
    g_main_context_pop_thread_default(private_context);

    g_assert_true(lc_source_remove(id));

    pump(private_context, 100);
    g_assert_cmpuint(fired, ==, 0);

    /* And a second removal is not a second destroy. */
    g_assert_false(lc_source_remove(id));
    g_assert_false(lc_source_remove(0));
}

/*
 * Two contexts hand out the same id, which is the whole reason removal
 * cannot be done by id alone.  Removing one must leave the other armed.
 */
static void
test_two_contexts_reuse_an_id(void)
{
    g_autoptr(GMainContext) first = g_main_context_new();
    g_autoptr(GMainContext) second = g_main_context_new();
    guint id_first;
    guint id_second;

    fired = 0;

    g_main_context_push_thread_default(first);
    id_first = lc_timeout_add(1, count_one, NULL);
    g_main_context_pop_thread_default(first);

    g_main_context_push_thread_default(second);
    id_second = lc_timeout_add(1, count_one, NULL);
    g_main_context_pop_thread_default(second);

    /* Not required to collide, but on GLib today they do. */
    if (id_first == id_second)
        g_test_message("both contexts issued id %u", id_first);

    g_assert_true(lc_source_remove(id_first));

    pump(first, 100);
    g_assert_cmpuint(fired, ==, 0);

    pump(second, 500);
    g_assert_cmpuint(fired, ==, 1);

    lc_source_remove(id_second);
}

/* ── VENTURE #887: work scheduled from inside a callback ─────────── */

static GMainContext *seen_task_context;

/* A timer's callback that schedules more: an lc_ timer and a GTask. */
static gboolean
schedule_more(gpointer data)
{
    GTask *task;

    (void)data;

    lc_timeout_add(1, count_one, NULL);

    task = g_task_new(NULL, NULL, NULL, NULL);
    seen_task_context = g_task_get_context(task);
    g_object_unref(task);
    return G_SOURCE_REMOVE;
}

/*
 * A source is attached while the app's context is pushed, as at
 * lc_app_start_embedded(), and dispatched later by a host driving that
 * context without a push -- which is what a GMainLoop does.  What its
 * callback schedules used to read a NULL thread-default and land on the
 * global default: never fired, with the private context idle.
 */
static void
test_scheduled_from_a_callback_stays_on_its_context(void)
{
    g_autoptr(GMainContext) private_context = g_main_context_new();
    guint id;
    guint i;

    fired = 0;
    seen_task_context = NULL;

    g_main_context_push_thread_default(private_context);
    id = lc_timeout_add(1, schedule_more, NULL);
    g_main_context_pop_thread_default(private_context);

    /* the host: iterates, pushes nothing */
    for (i = 0; i < 500 && fired == 0; i++) {
        g_main_context_iteration(private_context, FALSE);
        g_usleep(1000);
    }

    g_assert_cmpuint(fired, ==, 1);
    g_assert_true(seen_task_context == private_context);
    g_assert_false(g_main_context_pending(NULL));

    lc_source_remove(id);
}

static GMainContext *entered_context;

/* A plain GLib source's callback, as a file monitor or a socket's is. */
static gboolean
foreign_callback(gpointer data)
{
    GMainContext *pushed;

    (void)data;

    lc_idle_add(count_one, NULL);

    pushed = lc_source_enter_dispatch_context();
    entered_context = g_main_context_get_thread_default();
    lc_source_leave_dispatch_context(pushed);
    return G_SOURCE_REMOVE;
}

/*
 * A callback from a source the helpers did not attach (GFileMonitor's
 * ::changed, a SoupServer handler) still schedules onto the context it
 * is dispatched from, and lc_source_enter_dispatch_context() pushes
 * that context for the GTasks it starts.
 */
static void
test_a_foreign_callback_finds_its_context(void)
{
    g_autoptr(GMainContext) private_context = g_main_context_new();
    GSource *source;
    guint i;

    fired = 0;
    entered_context = NULL;

    source = g_idle_source_new();
    g_source_set_callback(source, foreign_callback, NULL, NULL);
    g_source_attach(source, private_context);
    g_source_unref(source);

    for (i = 0; i < 500 && fired == 0; i++) {
        g_main_context_iteration(private_context, FALSE);
        g_usleep(1000);
    }

    g_assert_cmpuint(fired, ==, 1);
    g_assert_true(entered_context == private_context);
    g_assert_null(g_main_context_get_thread_default());
    g_assert_false(g_main_context_pending(NULL));
}

/* ── VENTURE #887: a source that ends leaves the table ──────────── */

static guint self_token;
static guint self_calls;

/* Removes its own source while it is being dispatched. */
static gboolean
remove_myself(gpointer data)
{
    (void)data;

    self_calls++;
    g_assert_true(lc_source_remove(self_token));
    return G_SOURCE_CONTINUE;
}

static guint notified;

static void
note_destroyed(gpointer data)
{
    (void)data;
    notified++;
}

/*
 * Only lc_source_remove() took an entry out of the helpers' table, so a
 * one-shot timer or idle that simply ran stayed in it, GSource and all,
 * for the life of the process.  Each way a source can end -- its
 * callback returning G_SOURCE_REMOVE, lc_source_remove() from outside,
 * lc_source_remove() from inside its own dispatch -- must leave the
 * table as it found it, run the caller's notify exactly once, and a
 * second removal must find nothing.
 */
static void
test_an_ended_source_leaves_the_table(void)
{
    g_autoptr(GMainContext) private_context = g_main_context_new();
    guint before;
    guint id;
    guint i;

    g_main_context_push_thread_default(private_context);
    before = lc_source_test_count_live();

    /* ends by returning G_SOURCE_REMOVE */
    fired = 0;
    id = lc_idle_add(count_one, NULL);
    g_assert_cmpuint(lc_source_test_count_live(), ==, before + 1);
    pump(private_context, 500);
    g_assert_cmpuint(fired, ==, 1);
    g_assert_cmpuint(lc_source_test_count_live(), ==, before);
    g_assert_false(lc_source_remove(id));

    /* removed from outside, with a notify */
    notified = 0;
    id = lc_timeout_add_seconds_full(G_PRIORITY_DEFAULT, 3600, count_one,
                                     NULL, note_destroyed);
    g_assert_true(lc_source_remove(id));
    g_assert_cmpuint(notified, ==, 1);
    g_assert_cmpuint(lc_source_test_count_live(), ==, before);
    g_assert_false(lc_source_remove(id));

    /* removed by its own callback, mid-dispatch */
    self_calls = 0;
    self_token = lc_timeout_add(1, remove_myself, NULL);
    for (i = 0; i < 500 && self_calls == 0; i++) {
        g_main_context_iteration(private_context, FALSE);
        g_usleep(1000);
    }
    /* a few more turns: it must not run again */
    for (i = 0; i < 20; i++) {
        g_main_context_iteration(private_context, FALSE);
        g_usleep(2000);
    }
    g_assert_cmpuint(self_calls, ==, 1);
    g_assert_cmpuint(lc_source_test_count_live(), ==, before);
    g_assert_false(lc_source_remove(self_token));

    g_main_context_pop_thread_default(private_context);
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/source-context/timeout-on-pushed-context",
                    test_a_timeout_lands_on_the_pushed_context);
    g_test_add_func("/source-context/idle-on-pushed-context",
                    test_an_idle_lands_on_the_pushed_context);
    g_test_add_func("/source-context/nothing-pushed-is-the-default",
                    test_with_nothing_pushed_it_is_the_default_context);
    g_test_add_func("/source-context/removal-finds-the-context",
                    test_removal_finds_the_right_context);
    g_test_add_func("/source-context/two-contexts-reuse-an-id",
                    test_two_contexts_reuse_an_id);
    g_test_add_func("/source-context/scheduled-from-a-callback",
                    test_scheduled_from_a_callback_stays_on_its_context);
    g_test_add_func("/source-context/foreign-callback-finds-its-context",
                    test_a_foreign_callback_finds_its_context);
    g_test_add_func("/source-context/an-ended-source-leaves-the-table",
                    test_an_ended_source_leaves_the_table);

    return g_test_run();
}
