/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-session-manager.c - Unit tests for LcSessionManager
 *
 * These tests exercise session creation, lookup, removal, the session
 * limit, and hooks propagation. The actual AI backend is not
 * invoked; only the GObject lifecycle and bookkeeping logic is tested.
 */

#include "libreclaw.h"
#include <glib/gstdio.h>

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

/*
 * The per-turn suffix carries a policy that has to hold on every turn of
 * every session -- including sessions nothing else touches, like the
 * cron-driven ones, which is exactly where it used to be missing.
 */
static void
test_manager_suffix_pushed_to_new_sessions(void)
{
    g_autoptr(LcSessionManager) mgr = create_test_manager(10);
    LcSession *s;

    lc_session_manager_set_prompt_suffix(mgr, "[system] policy");

    /* A session key that no channel would produce: cron and webhook
     * sessions are created the same way and must be covered too. */
    s = lc_session_manager_get_or_create(mgr, "cron::daily-report");
    g_assert_nonnull(s);
    g_assert_cmpstr(lc_session_get_prompt_suffix(s), ==, "[system] policy");
}

static void
test_manager_suffix_updates_existing_sessions(void)
{
    g_autoptr(LcSessionManager) mgr = create_test_manager(10);
    LcSession *a;
    LcSession *b;

    a = lc_session_manager_get_or_create(mgr, "cron::nightly");
    b = lc_session_manager_get_or_create(mgr, "matrix:!room:@u");
    g_assert_null(lc_session_get_prompt_suffix(a));

    /* Sessions that already exist are updated, not left behind on the
     * old value -- a long-lived cron session would otherwise never pick
     * the policy up at all. */
    lc_session_manager_set_prompt_suffix(mgr, "[system] policy");
    g_assert_cmpstr(lc_session_get_prompt_suffix(a), ==, "[system] policy");
    g_assert_cmpstr(lc_session_get_prompt_suffix(b), ==, "[system] policy");
}

static void
test_manager_suffix_clear_propagates(void)
{
    g_autoptr(LcSessionManager) mgr = create_test_manager(10);
    LcSession *s;

    lc_session_manager_set_prompt_suffix(mgr, "[system] policy");
    s = lc_session_manager_get_or_create(mgr, "webhook::deploy");
    g_assert_nonnull(lc_session_get_prompt_suffix(s));

    /* Turning the subagent off must actually stop the injection. */
    lc_session_manager_set_prompt_suffix(mgr, NULL);
    g_assert_null(lc_session_get_prompt_suffix(s));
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
 * test_session_manager_hooks_propagation:
 *
 * Verifies that when hooks are set on the session manager, newly
 * created sessions receive them. We test indirectly by verifying
 * that the session is created successfully after setting hooks,
 * and that the manager + session finalize cleanly.
 */
static void
test_session_manager_hooks_propagation(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    g_autoptr(LcHooks) hooks = NULL;
    LcSession *session;
    const gchar *cmds[] = {
        "echo bootstrap-data",
        "/bin/true",
        NULL
    };

    mgr = create_test_manager(10);

    /* Set hooks on the manager */
    hooks = lc_hooks_new();
    lc_hooks_set_commands(hooks, LC_HOOK_SESSION_START, (GStrv)cmds);
    lc_session_manager_set_hooks(mgr, hooks);

    /* Create a session — it should inherit the hooks */
    session = lc_session_manager_get_or_create(mgr, "hooks-test-key");
    g_assert_nonnull(session);

    g_assert_cmpstr(lc_session_get_session_key(session), ==,
                    "hooks-test-key");
}

/**
 * test_session_manager_hooks_null:
 *
 * Verifies that set_hooks(NULL) clears any previously set hooks
 * and that new sessions are created normally.
 */
static void
test_session_manager_hooks_null(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    g_autoptr(LcHooks) hooks = NULL;
    LcSession *session;
    const gchar *cmds[] = { "echo hello", NULL };

    mgr = create_test_manager(10);

    /* Set and then clear */
    hooks = lc_hooks_new();
    lc_hooks_set_commands(hooks, LC_HOOK_PRE_PROMPT, (GStrv)cmds);
    lc_session_manager_set_hooks(mgr, hooks);
    lc_session_manager_set_hooks(mgr, NULL);

    /* Session should still be created normally */
    session = lc_session_manager_get_or_create(mgr, "null-hooks-key");
    g_assert_nonnull(session);
}

/**
 * test_session_manager_hooks_existing_session:
 *
 * Verifies that setting hooks after a session already exists does
 * not affect the existing session (hooks are only pushed to newly
 * created sessions, not existing ones).
 */
static void
test_session_manager_hooks_existing_session(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    g_autoptr(LcHooks) hooks = NULL;
    LcSession *s1;
    LcSession *s2;
    const gchar *cmds[] = { "echo late-hook", NULL };

    mgr = create_test_manager(10);

    /* Create session before hooks are set */
    s1 = lc_session_manager_get_or_create(mgr, "early-key");
    g_assert_nonnull(s1);

    /* Now set hooks */
    hooks = lc_hooks_new();
    lc_hooks_set_commands(hooks, LC_HOOK_SESSION_START, (GStrv)cmds);
    lc_session_manager_set_hooks(mgr, hooks);

    /* Getting the existing session should return the same object */
    s2 = lc_session_manager_get_or_create(mgr, "early-key");
    g_assert_true(s1 == s2);

    /* A new session should be created with hooks */
    s2 = lc_session_manager_get_or_create(mgr, "late-key");
    g_assert_nonnull(s2);
    g_assert_false(s1 == s2);
}

/* ========================================================================= */
/* Helper: create a temp directory for persistence tests                     */
/* ========================================================================= */

static gchar *
create_temp_dir(void)
{
    gchar *dir;

    dir = g_dir_make_tmp("lc-test-sm-XXXXXX", NULL);
    g_assert_nonnull(dir);
    return dir;
}

static void
remove_temp_dir(const gchar *dir)
{
    g_autofree gchar *filepath = NULL;

    filepath = g_build_filename(dir, "sessions.yaml", NULL);
    g_unlink(filepath);
    g_rmdir(dir);
}

/* ========================================================================= */
/* Session persistence tests                                                 */
/* ========================================================================= */

/**
 * test_session_manager_save_load_enriched:
 *
 * Verifies that saving and loading sessions round-trips the enriched
 * metadata (sender, channel, room, prompt_preview, created_at).
 */
static void
test_session_manager_save_load_enriched(void)
{
    g_autoptr(LcSessionManager) mgr1 = NULL;
    g_autoptr(LcSessionManager) mgr2 = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    LcSession *session;
    gboolean ret;

    dir = create_temp_dir();

    /* Create manager, add a session with metadata */
    mgr1 = create_test_manager(10);
    lc_session_manager_set_persist_dir(mgr1, dir);

    session = lc_session_manager_get_or_create(mgr1, "matrix:!room:@alice");
    g_assert_nonnull(session);
    lc_session_set_ai_session_id(session, "uuid-abc-123");
    lc_session_set_sender(session, "@alice:example.com");
    lc_session_set_channel(session, "matrix");
    lc_session_set_room(session, "!room:example.com");
    lc_session_set_prompt_preview(session, "Can you help me...");
    lc_session_set_created_at(session, 1740000000);

    ret = lc_session_manager_save_sessions(mgr1, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    /* Load into a fresh manager and verify */
    mgr2 = create_test_manager(10);
    lc_session_manager_set_persist_dir(mgr2, dir);

    ret = lc_session_manager_load_sessions(mgr2, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    g_assert_cmpuint(lc_session_manager_get_count(mgr2), ==, 1);

    session = lc_session_manager_get(mgr2, "matrix:!room:@alice");
    g_assert_nonnull(session);
    g_assert_cmpstr(lc_session_get_ai_session_id(session), ==,
                    "uuid-abc-123");
    g_assert_cmpstr(lc_session_get_sender(session), ==,
                    "@alice:example.com");
    g_assert_cmpstr(lc_session_get_channel(session), ==, "matrix");
    g_assert_cmpstr(lc_session_get_room(session), ==,
                    "!room:example.com");
    g_assert_cmpstr(lc_session_get_prompt_preview(session), ==,
                    "Can you help me...");
    g_assert_cmpint(lc_session_get_created_at(session), ==, 1740000000);

    remove_temp_dir(dir);
}

/**
 * test_session_manager_load_no_file:
 *
 * Verifies that loading with no sessions.yaml (first run) succeeds.
 */
static void
test_session_manager_load_no_file(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    gboolean ret;

    dir = create_temp_dir();
    mgr = create_test_manager(10);
    lc_session_manager_set_persist_dir(mgr, dir);

    ret = lc_session_manager_load_sessions(mgr, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    g_assert_cmpuint(lc_session_manager_get_count(mgr), ==, 0);

    g_rmdir(dir);
}

/**
 * test_session_manager_archive:
 *
 * Verifies that archiving a session clears its AI session ID
 * and that the archive can be listed via format_sessions.
 */
static void
test_session_manager_archive(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    g_autofree gchar *formatted = NULL;
    LcSession *session;

    mgr = create_test_manager(10);

    session = lc_session_manager_get_or_create(mgr, "matrix:!room:@alice");
    g_assert_nonnull(session);
    lc_session_set_ai_session_id(session, "uuid-first");
    lc_session_set_prompt_preview(session, "First conversation");
    lc_session_set_created_at(session, 1740000000);

    /* Archive it */
    lc_session_manager_archive_session(mgr, "matrix:!room:@alice");

    /* AI session ID should be cleared */
    g_assert_null(lc_session_get_ai_session_id(session));

    /* Format should mention the archived session */
    formatted = lc_session_manager_format_sessions(mgr);
    g_assert_nonnull(formatted);
    g_assert_nonnull(strstr(formatted, "uuid-first"));
    g_assert_nonnull(strstr(formatted, "Archived sessions"));
}

/**
 * test_session_manager_archive_no_session_id:
 *
 * Verifies that archiving a session with no AI session ID is a no-op.
 */
static void
test_session_manager_archive_no_session_id(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    g_autofree gchar *formatted = NULL;
    LcSession *session;

    mgr = create_test_manager(10);

    session = lc_session_manager_get_or_create(mgr, "key-1");
    g_assert_nonnull(session);

    /* Don't set an AI session ID */
    lc_session_manager_archive_session(mgr, "key-1");

    /* No archive entry should be created */
    formatted = lc_session_manager_format_sessions(mgr);
    g_assert_null(strstr(formatted, "Archived sessions"));
}

/**
 * test_session_manager_restore_archived:
 *
 * Verifies that restoring an archived session swaps it back to the
 * active session and archives the previously active one.
 */
static void
test_session_manager_restore_archived(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    LcSession *session;
    gboolean ret;

    mgr = create_test_manager(10);

    session = lc_session_manager_get_or_create(mgr, "matrix:!room:@alice");
    lc_session_set_ai_session_id(session, "uuid-first");
    lc_session_set_prompt_preview(session, "First conversation");

    /* Archive first, start a new conversation */
    lc_session_manager_archive_session(mgr, "matrix:!room:@alice");
    lc_session_set_ai_session_id(session, "uuid-second");
    lc_session_set_prompt_preview(session, "Second conversation");

    /* Restore the first conversation */
    ret = lc_session_manager_restore_archived(
        mgr, "matrix:!room:@alice", "uuid-first");
    g_assert_true(ret);

    /* Active session should now have uuid-first */
    g_assert_cmpstr(lc_session_get_ai_session_id(session), ==,
                    "uuid-first");
    g_assert_cmpstr(lc_session_get_prompt_preview(session), ==,
                    "First conversation");

    /* uuid-second should now be in archive - try restoring it */
    ret = lc_session_manager_restore_archived(
        mgr, "matrix:!room:@alice", "uuid-second");
    g_assert_true(ret);
    g_assert_cmpstr(lc_session_get_ai_session_id(session), ==,
                    "uuid-second");
}

/**
 * test_session_manager_restore_nonexistent:
 *
 * Verifies that restoring a nonexistent archive entry returns FALSE.
 */
static void
test_session_manager_restore_nonexistent(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    gboolean ret;

    mgr = create_test_manager(10);

    lc_session_manager_get_or_create(mgr, "key-1");

    ret = lc_session_manager_restore_archived(
        mgr, "key-1", "nonexistent-uuid");
    g_assert_false(ret);
}

/**
 * test_session_manager_remove_archived:
 *
 * Verifies that removing an archived session by UUID works correctly.
 */
static void
test_session_manager_remove_archived(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    LcSession *session;
    gboolean ret;

    mgr = create_test_manager(10);

    session = lc_session_manager_get_or_create(mgr, "key-1");
    lc_session_set_ai_session_id(session, "uuid-to-archive");

    lc_session_manager_archive_session(mgr, "key-1");

    /* Remove the archived session */
    ret = lc_session_manager_remove_archived(mgr, "uuid-to-archive");
    g_assert_true(ret);

    /* Removing again should return FALSE */
    ret = lc_session_manager_remove_archived(mgr, "uuid-to-archive");
    g_assert_false(ret);
}

/**
 * test_session_manager_remove_archived_active:
 *
 * Verifies that removing an active session's UUID via remove_archived
 * clears it from the active session.
 */
static void
test_session_manager_remove_archived_active(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    LcSession *session;
    gboolean ret;

    mgr = create_test_manager(10);

    session = lc_session_manager_get_or_create(mgr, "key-1");
    lc_session_set_ai_session_id(session, "uuid-active");

    ret = lc_session_manager_remove_archived(mgr, "uuid-active");
    g_assert_true(ret);
    g_assert_null(lc_session_get_ai_session_id(session));
}

/**
 * test_session_manager_archive_persistence:
 *
 * Verifies that the session archive is saved and loaded correctly
 * through YAML persistence.
 */
static void
test_session_manager_archive_persistence(void)
{
    g_autoptr(LcSessionManager) mgr1 = NULL;
    g_autoptr(LcSessionManager) mgr2 = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *formatted = NULL;
    LcSession *session;
    gboolean ret;

    dir = create_temp_dir();

    /* Create manager, add a session, archive it */
    mgr1 = create_test_manager(10);
    lc_session_manager_set_persist_dir(mgr1, dir);

    session = lc_session_manager_get_or_create(mgr1, "key-1");
    lc_session_set_ai_session_id(session, "uuid-archived");
    lc_session_set_prompt_preview(session, "Old conversation");
    lc_session_set_created_at(session, 1740000000);
    lc_session_manager_archive_session(mgr1, "key-1");

    ret = lc_session_manager_save_sessions(mgr1, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    /* Load into a fresh manager */
    mgr2 = create_test_manager(10);
    lc_session_manager_set_persist_dir(mgr2, dir);

    ret = lc_session_manager_load_sessions(mgr2, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    /* Verify the archive was loaded by trying to restore it */
    session = lc_session_manager_get_or_create(mgr2, "key-1");
    g_assert_nonnull(session);

    ret = lc_session_manager_restore_archived(
        mgr2, "key-1", "uuid-archived");
    g_assert_true(ret);
    g_assert_cmpstr(lc_session_get_ai_session_id(session), ==,
                    "uuid-archived");
    g_assert_cmpstr(lc_session_get_prompt_preview(session), ==,
                    "Old conversation");

    remove_temp_dir(dir);
}

/**
 * test_session_manager_format_sessions:
 *
 * Verifies that format_sessions produces output with expected content.
 */
static void
test_session_manager_format(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    g_autofree gchar *formatted = NULL;
    LcSession *session;

    mgr = create_test_manager(10);

    session = lc_session_manager_get_or_create(mgr, "matrix:!room:@alice");
    lc_session_set_ai_session_id(session, "uuid-123");
    lc_session_set_sender(session, "@alice:example.com");
    lc_session_set_channel(session, "matrix");
    lc_session_set_prompt_preview(session, "Hello world");

    formatted = lc_session_manager_format_sessions(mgr);
    g_assert_nonnull(formatted);
    g_assert_nonnull(strstr(formatted, "Active sessions (1)"));
    g_assert_nonnull(strstr(formatted, "uuid-123"));
    g_assert_nonnull(strstr(formatted, "@alice:example.com"));
    g_assert_nonnull(strstr(formatted, "Hello world"));
}

/* ========================================================================= */
/* edge case tests                                                           */
/* ========================================================================= */

/**
 * test_session_manager_timeout_never_expire:
 *
 * With timeout_minutes=-1, sessions must never be reaped.
 */
static void
test_session_manager_timeout_never_expire(void)
{
    LcSessionManager *mgr;
    LcSession        *session;

    mgr = lc_session_manager_new(10, -1, "sonnet",
                                  "Test prompt.", "/tmp");
    g_assert_nonnull(mgr);

    session = lc_session_manager_get_or_create(mgr, "key-1");
    g_assert_nonnull(session);

    /* Force reap -- should not remove anything with -1 timeout */
    lc_session_manager_reap_expired(mgr);

    session = lc_session_manager_get(mgr, "key-1");
    g_assert_nonnull(session);
}

/**
 * test_session_manager_max_sessions_one:
 *
 * With max_sessions=1, only one session can exist. Second creation
 * must fail.
 */
static void
test_session_manager_max_sessions_one(void)
{
    LcSessionManager *mgr;
    LcSession        *s1;
    LcSession        *s2;

    mgr = lc_session_manager_new(1, 30, "sonnet",
                                  "Test prompt.", "/tmp");
    g_assert_nonnull(mgr);

    s1 = lc_session_manager_get_or_create(mgr, "first");
    g_assert_nonnull(s1);

    s2 = lc_session_manager_get_or_create(mgr, "second");
    g_assert_null(s2);

    /* Removing the first should allow a new one */
    lc_session_manager_remove(mgr, "first");
    s2 = lc_session_manager_get_or_create(mgr, "second");
    g_assert_nonnull(s2);
}

/**
 * test_session_manager_get_or_create_idempotent:
 *
 * Calling get_or_create twice with the same key must return the
 * same session without consuming an extra slot.
 */
static void
test_session_manager_get_or_create_idempotent(void)
{
    LcSessionManager *mgr;
    LcSession        *s1;
    LcSession        *s2;

    mgr = lc_session_manager_new(1, 30, "sonnet",
                                  "Test prompt.", "/tmp");

    s1 = lc_session_manager_get_or_create(mgr, "key");
    s2 = lc_session_manager_get_or_create(mgr, "key");
    g_assert_true(s1 == s2);
}

/**
 * test_session_manager_remove_nonexistent:
 *
 * Removing a key that doesn't exist must not crash.
 */
static void
test_session_manager_remove_nonexistent(void)
{
    LcSessionManager *mgr;

    mgr = create_test_manager(10);
    /* Should silently do nothing */
    lc_session_manager_remove(mgr, "no-such-key");

    g_assert_cmpuint(
        g_list_length(lc_session_manager_list_sessions(mgr)),
        ==, 0);
}

/**
 * test_session_manager_format_empty:
 *
 * format_sessions with zero sessions must return a valid string,
 * not crash.
 */
static void
test_session_manager_format_empty(void)
{
    LcSessionManager *mgr;
    g_autofree gchar *formatted = NULL;

    mgr = create_test_manager(10);
    formatted = lc_session_manager_format_sessions(mgr);
    g_assert_nonnull(formatted);
    g_assert_nonnull(strstr(formatted, "0"));
}

/**
 * test_session_manager_archive_twice:
 *
 * Archiving the same session key twice must not crash or create
 * duplicate archive entries for sessions without an AI session ID.
 */
static void
test_session_manager_archive_twice(void)
{
    LcSessionManager *mgr;
    LcSession        *session;

    mgr = create_test_manager(10);
    session = lc_session_manager_get_or_create(mgr, "key-1");
    lc_session_set_ai_session_id(session, "uuid-1");

    lc_session_manager_archive_session(mgr, "key-1");

    /* Second archive on same key -- session now has no AI ID */
    lc_session_manager_archive_session(mgr, "key-1");

    /* Should not crash or double-archive */
}

/* ========================================================================= */
/* SQLite-backed persistence tests                                           */
/* ========================================================================= */

/**
 * test_session_manager_db_save_load:
 *
 * Verifies that sessions round-trip through SQLite (save -> load
 * into a fresh manager with the same database).
 */
static void
test_session_manager_db_save_load(void)
{
    g_autoptr(LcSessionManager) mgr1 = NULL;
    g_autoptr(LcSessionManager) mgr2 = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *db_path = NULL;
    LcSqliteDatabase *sqlite_db;
    LcSession *session;
    gboolean ret;

    dir = create_temp_dir();
    db_path = g_build_filename(dir, "test.db", NULL);

    /* Create DB, save sessions through it */
    sqlite_db = lc_sqlite_database_new();
    ret = lc_database_open(LC_DATABASE(sqlite_db), db_path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    mgr1 = create_test_manager(10);
    lc_session_manager_set_database(mgr1, LC_DATABASE(sqlite_db));

    session = lc_session_manager_get_or_create(mgr1, "db:!room:@bob");
    g_assert_nonnull(session);
    lc_session_set_ai_session_id(session, "uuid-db-001");
    lc_session_set_sender(session, "@bob:example.com");
    lc_session_set_channel(session, "matrix");
    lc_session_set_room(session, "!room:example.com");
    lc_session_set_prompt_preview(session, "Database test");
    lc_session_set_created_at(session, 1750000000);

    ret = lc_session_manager_save_sessions(mgr1, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    /* Load into a fresh manager using the same DB */
    mgr2 = create_test_manager(10);
    lc_session_manager_set_database(mgr2, LC_DATABASE(sqlite_db));

    ret = lc_session_manager_load_sessions(mgr2, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    g_assert_cmpuint(lc_session_manager_get_count(mgr2), ==, 1);

    session = lc_session_manager_get(mgr2, "db:!room:@bob");
    g_assert_nonnull(session);
    g_assert_cmpstr(lc_session_get_ai_session_id(session), ==,
                    "uuid-db-001");
    g_assert_cmpstr(lc_session_get_sender(session), ==,
                    "@bob:example.com");
    g_assert_cmpstr(lc_session_get_channel(session), ==, "matrix");
    g_assert_cmpstr(lc_session_get_room(session), ==,
                    "!room:example.com");
    g_assert_cmpstr(lc_session_get_prompt_preview(session), ==,
                    "Database test");
    g_assert_cmpint(lc_session_get_created_at(session), ==, 1750000000);

    g_object_unref(sqlite_db);
    g_unlink(db_path);
    g_rmdir(dir);
}

/**
 * test_session_manager_db_archive:
 *
 * Verifies that archived sessions round-trip through SQLite.
 */
static void
test_session_manager_db_archive(void)
{
    g_autoptr(LcSessionManager) mgr1 = NULL;
    g_autoptr(LcSessionManager) mgr2 = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *db_path = NULL;
    LcSqliteDatabase *sqlite_db;
    LcSession *session;
    gboolean ret;

    dir = create_temp_dir();
    db_path = g_build_filename(dir, "test.db", NULL);

    sqlite_db = lc_sqlite_database_new();
    ret = lc_database_open(LC_DATABASE(sqlite_db), db_path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    mgr1 = create_test_manager(10);
    lc_session_manager_set_database(mgr1, LC_DATABASE(sqlite_db));

    session = lc_session_manager_get_or_create(mgr1, "key-1");
    lc_session_set_ai_session_id(session, "uuid-archive-db");
    lc_session_set_prompt_preview(session, "To be archived");
    lc_session_set_created_at(session, 1740000000);
    lc_session_manager_archive_session(mgr1, "key-1");

    ret = lc_session_manager_save_sessions(mgr1, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    /* Load into fresh manager */
    mgr2 = create_test_manager(10);
    lc_session_manager_set_database(mgr2, LC_DATABASE(sqlite_db));

    ret = lc_session_manager_load_sessions(mgr2, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    /* Verify archive was loaded by restoring it */
    session = lc_session_manager_get_or_create(mgr2, "key-1");
    g_assert_nonnull(session);

    ret = lc_session_manager_restore_archived(
        mgr2, "key-1", "uuid-archive-db");
    g_assert_true(ret);
    g_assert_cmpstr(lc_session_get_ai_session_id(session), ==,
                    "uuid-archive-db");
    g_assert_cmpstr(lc_session_get_prompt_preview(session), ==,
                    "To be archived");

    g_object_unref(sqlite_db);
    g_unlink(db_path);
    g_rmdir(dir);
}

/**
 * test_session_manager_db_empty_load:
 *
 * Loading from an empty database should succeed with zero sessions.
 */
static void
test_session_manager_db_empty_load(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *db_path = NULL;
    LcSqliteDatabase *sqlite_db;
    gboolean ret;

    dir = create_temp_dir();
    db_path = g_build_filename(dir, "test.db", NULL);

    sqlite_db = lc_sqlite_database_new();
    ret = lc_database_open(LC_DATABASE(sqlite_db), db_path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    mgr = create_test_manager(10);
    lc_session_manager_set_database(mgr, LC_DATABASE(sqlite_db));

    ret = lc_session_manager_load_sessions(mgr, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    g_assert_cmpuint(lc_session_manager_get_count(mgr), ==, 0);

    g_object_unref(sqlite_db);
    g_unlink(db_path);
    g_rmdir(dir);
}

/**
 * test_session_manager_yaml_migration:
 *
 * Saves sessions via YAML, then loads them into a manager with a
 * database set -- simulating the migration path in lc-app.c.
 */
static void
test_session_manager_yaml_migration(void)
{
    g_autoptr(LcSessionManager) mgr_yaml = NULL;
    g_autoptr(LcSessionManager) mgr_migrate = NULL;
    g_autoptr(LcSessionManager) mgr_verify = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *db_path = NULL;
    LcSqliteDatabase *sqlite_db;
    LcSession *session;
    gboolean ret;

    dir = create_temp_dir();
    db_path = g_build_filename(dir, "test.db", NULL);

    /* Step 1: Save sessions via YAML */
    mgr_yaml = create_test_manager(10);
    lc_session_manager_set_persist_dir(mgr_yaml, dir);

    session = lc_session_manager_get_or_create(mgr_yaml,
        "matrix:!room:@alice");
    lc_session_set_ai_session_id(session, "uuid-yaml-001");
    lc_session_set_sender(session, "@alice:example.com");
    lc_session_set_channel(session, "matrix");
    lc_session_set_room(session, "!room:example.com");
    lc_session_set_prompt_preview(session, "YAML migration test");
    lc_session_set_created_at(session, 1740000000);

    ret = lc_session_manager_save_sessions(mgr_yaml, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    /* Step 2: Simulate the migration path:
     *   - Load from YAML (no DB set)
     *   - Set DB
     *   - Save to DB */
    sqlite_db = lc_sqlite_database_new();
    ret = lc_database_open(LC_DATABASE(sqlite_db), db_path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    mgr_migrate = create_test_manager(10);
    lc_session_manager_set_persist_dir(mgr_migrate, dir);

    /* Load from YAML (no database set) */
    ret = lc_session_manager_load_sessions(mgr_migrate, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    g_assert_cmpuint(lc_session_manager_get_count(mgr_migrate), ==, 1);

    /* Set database and save to migrate data */
    lc_session_manager_set_database(mgr_migrate, LC_DATABASE(sqlite_db));
    ret = lc_session_manager_save_sessions(mgr_migrate, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    /* Step 3: Verify the data was migrated to DB */
    mgr_verify = create_test_manager(10);
    lc_session_manager_set_database(mgr_verify, LC_DATABASE(sqlite_db));

    ret = lc_session_manager_load_sessions(mgr_verify, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    g_assert_cmpuint(lc_session_manager_get_count(mgr_verify), ==, 1);

    session = lc_session_manager_get(mgr_verify,
        "matrix:!room:@alice");
    g_assert_nonnull(session);
    g_assert_cmpstr(lc_session_get_ai_session_id(session), ==,
                    "uuid-yaml-001");
    g_assert_cmpstr(lc_session_get_sender(session), ==,
                    "@alice:example.com");
    g_assert_cmpstr(lc_session_get_prompt_preview(session), ==,
                    "YAML migration test");
    g_assert_cmpint(lc_session_get_created_at(session), ==, 1740000000);

    g_object_unref(sqlite_db);
    {
        g_autofree gchar *yaml_path = NULL;
        yaml_path = g_build_filename(dir, "sessions.yaml", NULL);
        g_unlink(yaml_path);
    }
    g_unlink(db_path);
    g_rmdir(dir);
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
    g_test_add_func("/session-manager/hooks-propagation",
                    test_session_manager_hooks_propagation);
    g_test_add_func("/session-manager/hooks-null",
                    test_session_manager_hooks_null);
    g_test_add_func("/session-manager/hooks-existing-session",
                    test_session_manager_hooks_existing_session);
    g_test_add_func("/session-manager/save-load-enriched",
                    test_session_manager_save_load_enriched);
    g_test_add_func("/session-manager/load-no-file",
                    test_session_manager_load_no_file);
    g_test_add_func("/session-manager/archive",
                    test_session_manager_archive);
    g_test_add_func("/session-manager/archive-no-session-id",
                    test_session_manager_archive_no_session_id);
    g_test_add_func("/session-manager/restore-archived",
                    test_session_manager_restore_archived);
    g_test_add_func("/session-manager/restore-nonexistent",
                    test_session_manager_restore_nonexistent);
    g_test_add_func("/session-manager/remove-archived",
                    test_session_manager_remove_archived);
    g_test_add_func("/session-manager/remove-archived-active",
                    test_session_manager_remove_archived_active);
    g_test_add_func("/session-manager/archive-persistence",
                    test_session_manager_archive_persistence);
    g_test_add_func("/session-manager/format",
                    test_session_manager_format);

    /* edge cases */
    g_test_add_func("/session-manager/timeout-never-expire",
                    test_session_manager_timeout_never_expire);
    g_test_add_func("/session-manager/max-sessions-one",
                    test_session_manager_max_sessions_one);
    g_test_add_func("/session-manager/get-or-create-idempotent",
                    test_session_manager_get_or_create_idempotent);
    g_test_add_func("/session-manager/remove-nonexistent",
                    test_session_manager_remove_nonexistent);
    g_test_add_func("/session-manager/format-empty",
                    test_session_manager_format_empty);
    g_test_add_func("/session-manager/archive-twice",
                    test_session_manager_archive_twice);

    g_test_add_func("/session-manager/prompt-suffix/pushed-to-new",
                    test_manager_suffix_pushed_to_new_sessions);
    g_test_add_func("/session-manager/prompt-suffix/updates-existing",
                    test_manager_suffix_updates_existing_sessions);
    g_test_add_func("/session-manager/prompt-suffix/clear-propagates",
                    test_manager_suffix_clear_propagates);

    /* SQLite-backed tests */
    g_test_add_func("/session-manager/db-save-load",
                    test_session_manager_db_save_load);
    g_test_add_func("/session-manager/db-archive",
                    test_session_manager_db_archive);
    g_test_add_func("/session-manager/db-empty-load",
                    test_session_manager_db_empty_load);
    g_test_add_func("/session-manager/yaml-migration",
                    test_session_manager_yaml_migration);

    return g_test_run();
}
