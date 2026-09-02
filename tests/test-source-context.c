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

    return g_test_run();
}
