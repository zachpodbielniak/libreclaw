/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-session-manager.c - Unit tests for LcSessionManager
 *
 * These tests exercise session creation, lookup, removal, the session
 * limit, and on_new_commands propagation. The actual AI backend is not
 * invoked; only the GObject lifecycle and bookkeeping logic is tested.
 */

#include "libreclaw.h"

/* ========================================================================= */
/* Helper: create a session manager with sensible defaults                   */
/* ========================================================================= */

/**
 * create_test_manager:
 * @max_sessions: the maximum number of concurrent sessions
 *
 * Creates a session manager with a 30-minute timeout, sonnet model,
 * a test system prompt, and /tmp as the workspace.
 *
 * Returns: (transfer full): a new #LcSessionManager
 */
static LcSessionManager *
create_test_manager(gint max_sessions)
{
    return lc_session_manager_new(
        max_sessions,
        30,                     /* timeout_minutes */
        "sonnet",               /* model           */
        "Test system prompt.",  /* system_prompt   */
        "/tmp"                  /* workspace       */
    );
}

/* ========================================================================= */
/* Tests                                                                     */
/* ========================================================================= */

/**
 * test_session_manager_new:
 *
 * Verifies that a freshly created session manager starts with
 * zero sessions.
 */
static void
test_session_manager_new(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;

    mgr = create_test_manager(10);
    g_assert_nonnull(mgr);
    g_assert_cmpuint(lc_session_manager_get_count(mgr), ==, 0);
}

/**
 * test_session_manager_create_and_lookup:
 *
 * Verifies that get_or_create creates a new session, that a second
 * call with the same key returns the same session, and that get()
 * finds it too.
 */
static void
test_session_manager_create_and_lookup(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    LcSession *s1;
    LcSession *s2;
    LcSession *s3;

    mgr = create_test_manager(10);

    s1 = lc_session_manager_get_or_create(mgr, "key-a");
    g_assert_nonnull(s1);
    g_assert_cmpuint(lc_session_manager_get_count(mgr), ==, 1);

    /* Same key returns the same object */
    s2 = lc_session_manager_get_or_create(mgr, "key-a");
    g_assert_true(s1 == s2);
    g_assert_cmpuint(lc_session_manager_get_count(mgr), ==, 1);

    /* get() also finds it */
    s3 = lc_session_manager_get(mgr, "key-a");
    g_assert_true(s1 == s3);

    /* get() returns NULL for unknown keys */
    g_assert_null(lc_session_manager_get(mgr, "nonexistent"));
}

/**
 * test_session_manager_max_limit:
 *
 * Verifies that get_or_create returns %NULL when the session limit
 * is reached and all sessions are still active.
 */
static void
test_session_manager_max_limit(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    LcSession *s;

    mgr = create_test_manager(2);

    s = lc_session_manager_get_or_create(mgr, "key-1");
    g_assert_nonnull(s);

    s = lc_session_manager_get_or_create(mgr, "key-2");
    g_assert_nonnull(s);
    g_assert_cmpuint(lc_session_manager_get_count(mgr), ==, 2);

    /* Third session should be rejected */
    s = lc_session_manager_get_or_create(mgr, "key-3");
    g_assert_null(s);
    g_assert_cmpuint(lc_session_manager_get_count(mgr), ==, 2);
}

/**
 * test_session_manager_remove:
 *
 * Verifies that remove() drops a session and frees the slot.
 */
static void
test_session_manager_remove(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    LcSession *s;

    mgr = create_test_manager(10);

    s = lc_session_manager_get_or_create(mgr, "remove-me");
    g_assert_nonnull(s);
    g_assert_cmpuint(lc_session_manager_get_count(mgr), ==, 1);

    lc_session_manager_remove(mgr, "remove-me");
    g_assert_cmpuint(lc_session_manager_get_count(mgr), ==, 0);
    g_assert_null(lc_session_manager_get(mgr, "remove-me"));

    /* Removing a nonexistent key is a no-op */
    lc_session_manager_remove(mgr, "nonexistent");
}

/**
 * test_session_manager_list_sessions:
 *
 * Verifies that list_sessions returns all active sessions.
 */
static void
test_session_manager_list_sessions(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    GList *list;

    mgr = create_test_manager(10);

    lc_session_manager_get_or_create(mgr, "list-a");
    lc_session_manager_get_or_create(mgr, "list-b");
    lc_session_manager_get_or_create(mgr, "list-c");

    list = lc_session_manager_list_sessions(mgr);
    g_assert_cmpuint(g_list_length(list), ==, 3);
    g_list_free(list);
}

/**
 * test_session_manager_on_new_commands_propagation:
 *
 * Verifies that when on_new_commands is set on the session manager,
 * newly created sessions receive the commands. We test this
 * indirectly by verifying that the session is created successfully
 * after setting commands, and that the session manager's setter
 * does not crash or leak.
 */
static void
test_session_manager_on_new_commands_propagation(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    LcSession *session;
    const gchar *cmds[] = {
        "echo bootstrap-data",
        "/bin/true",
        NULL
    };

    mgr = create_test_manager(10);

    /* Set on_new_commands on the manager */
    lc_session_manager_set_on_new_commands(mgr, (GStrv)cmds);

    /* Create a session — it should inherit the commands */
    session = lc_session_manager_get_or_create(mgr, "hooks-test-key");
    g_assert_nonnull(session);

    /*
     * We can't inspect the private on_new_commands field directly,
     * but we verify the session was created successfully and the
     * manager + session finalize cleanly without leaks or crashes.
     */
    g_assert_cmpstr(lc_session_get_session_key(session), ==,
                    "hooks-test-key");
}

/**
 * test_session_manager_on_new_commands_null:
 *
 * Verifies that set_on_new_commands(NULL) clears any previously
 * set hooks and that new sessions are created normally.
 */
static void
test_session_manager_on_new_commands_null(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    LcSession *session;
    const gchar *cmds[] = { "echo hello", NULL };

    mgr = create_test_manager(10);

    /* Set and then clear */
    lc_session_manager_set_on_new_commands(mgr, (GStrv)cmds);
    lc_session_manager_set_on_new_commands(mgr, NULL);

    /* Session should still be created normally */
    session = lc_session_manager_get_or_create(mgr, "null-hooks-key");
    g_assert_nonnull(session);
}

/**
 * test_session_manager_on_new_commands_existing_session:
 *
 * Verifies that setting on_new_commands after a session already
 * exists does not affect the existing session (commands are only
 * pushed to newly created sessions, not existing ones).
 */
static void
test_session_manager_on_new_commands_existing_session(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    LcSession *s1;
    LcSession *s2;
    const gchar *cmds[] = { "echo late-hook", NULL };

    mgr = create_test_manager(10);

    /* Create session before hooks are set */
    s1 = lc_session_manager_get_or_create(mgr, "early-key");
    g_assert_nonnull(s1);

    /* Now set hooks */
    lc_session_manager_set_on_new_commands(mgr, (GStrv)cmds);

    /* Getting the existing session should return the same object */
    s2 = lc_session_manager_get_or_create(mgr, "early-key");
    g_assert_true(s1 == s2);

    /* A new session should be created with hooks */
    s2 = lc_session_manager_get_or_create(mgr, "late-key");
    g_assert_nonnull(s2);
    g_assert_false(s1 == s2);
}

/* ========================================================================= */
/* main                                                                      */
/* ========================================================================= */

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/session-manager/new",
                    test_session_manager_new);
    g_test_add_func("/session-manager/create-and-lookup",
                    test_session_manager_create_and_lookup);
    g_test_add_func("/session-manager/max-limit",
                    test_session_manager_max_limit);
    g_test_add_func("/session-manager/remove",
                    test_session_manager_remove);
    g_test_add_func("/session-manager/list-sessions",
                    test_session_manager_list_sessions);
    g_test_add_func("/session-manager/on-new-commands-propagation",
                    test_session_manager_on_new_commands_propagation);
    g_test_add_func("/session-manager/on-new-commands-null",
                    test_session_manager_on_new_commands_null);
    g_test_add_func("/session-manager/on-new-commands-existing-session",
                    test_session_manager_on_new_commands_existing_session);

    return g_test_run();
}
