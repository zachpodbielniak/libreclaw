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
#include "session/lc-session-private.h"
#include "session/lc-session-manager-private.h"
#include "db/lc-sqlite-database-private.h"
#include <glib/gstdio.h>
#include <sqlite3.h>
#include <string.h>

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
 * Verifies that the table never grows past the session limit: a third
 * session makes room by parking the least recently used idle one.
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

    /* A third session takes key-1's slot */
    s = lc_session_manager_get_or_create(mgr, "key-3");
    g_assert_nonnull(s);
    g_assert_cmpuint(lc_session_manager_get_count(mgr), ==, 2);
    g_assert_null(lc_session_manager_get(mgr, "key-1"));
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
    g_free(g_steal_pointer(&filepath));
    filepath = g_build_filename(dir, "test.db", NULL);
    g_unlink(filepath);
    g_free(g_steal_pointer(&filepath));
    filepath = g_build_filename(dir, "test.db-wal", NULL);
    g_unlink(filepath);
    g_free(g_steal_pointer(&filepath));
    filepath = g_build_filename(dir, "test.db-shm", NULL);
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

    g_assert_cmpuint(lc_session_manager_get_count(mgr2), ==, 0);

    session = lc_session_manager_get_or_create(mgr2, "matrix:!room:@alice");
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

/*
 * A stored id goes on the CLI's command line, and the store may be a file
 * the agent writes.  One that is no id is dropped from every store and the
 * conversation starts fresh; the good ones beside it are kept.
 */
static void
test_session_manager_stored_id_is_checked(gconstpointer data)
{
    gboolean use_db = GPOINTER_TO_INT(data);
    g_autoptr(LcSessionManager) mgr = create_test_manager(10);
    g_autoptr(LcSqliteDatabase) db = NULL;
    g_autoptr(LcMessageTracker) tracker = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = create_temp_dir();
    g_autofree gchar *sessions = g_build_filename(dir, "sessions.yaml", NULL);
    g_autofree gchar *messages = g_build_filename(dir, "messages.yaml", NULL);
    LcSession *session;
    GList *tracked;
    GLogLevelFlags fatal;

    fatal = g_log_set_always_fatal(
        (GLogLevelFlags)(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL));
    if (use_db) {
        db = lc_sqlite_database_new();
        g_assert_true(lc_database_open(LC_DATABASE(db), ":memory:", &error));
        g_assert_true(lc_database_save_session(
            LC_DATABASE(db), "bad", "--planted=x", "s", "c", "r", "p", 1,
            &error));
        g_assert_true(lc_database_save_session(
            LC_DATABASE(db), "good", "sid-1", "s", "c", "r", "p", 1, &error));
        g_assert_true(lc_database_save_archived_session(
            LC_DATABASE(db), "old", "a\nb", "p", 1, 2, &error));
        g_assert_true(lc_database_save_message(
            LC_DATABASE(db), "m", "k", "a\x1b[2J", "c", "r", "s", "b", 1,
            &error));
        lc_session_manager_set_database(mgr, LC_DATABASE(db));
    } else {
        g_assert_true(g_file_set_contents(sessions,
            "sessions:\n"
            "  bad:\n    ai_session_id: \"--planted=x\"\n"
            "  good:\n    ai_session_id: sid-1\n"
            "session_archive:\n"
            "  - key: old\n    ai_session_id: \"a\\nb\"\n",
            -1, NULL));
        g_assert_true(g_file_set_contents(messages,
            "messages:\n"
            "  - id: m\n    session_key: k\n"
            "    ai_session_id: \"a\\e[2J\"\n", -1, NULL));
        lc_session_manager_set_persist_dir(mgr, dir);
    }
    g_assert_true(lc_session_manager_load_sessions(mgr, &error));
    g_assert_no_error(error);

    session = lc_session_manager_get_or_create(mgr, "good");
    g_assert_cmpstr(lc_session_get_ai_session_id(session), ==, "sid-1");
    /* Which CLI it is of, and so whether it can be, is known by a turn. */
    session = lc_session_manager_get_or_create(mgr, "bad");
    lc_session_settle_restored(session);
    g_assert_null(lc_session_get_ai_session_id(session));
    g_assert_false(lc_session_manager_restore_archived(mgr, "old",
                                                     "a\nb"));

    tracker = lc_message_tracker_new(dir);
    if (use_db)
        lc_message_tracker_set_database(tracker, LC_DATABASE(db));
    g_assert_true(lc_message_tracker_load(tracker, &error));
    tracked = lc_message_tracker_list(tracker);
    g_assert_cmpuint(g_list_length(tracked), ==, 1);
    g_assert_null(lc_tracked_message_get_ai_session_id(tracked->data));
    g_list_free_full(tracked, (GDestroyNotify)lc_tracked_message_free);

    g_unlink(sessions);
    g_unlink(messages);
    g_rmdir(dir);
    g_log_set_always_fatal(fatal);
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
 * With max_sessions=1, only one session can exist: a second one
 * replaces the first, which is idle.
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
    g_assert_nonnull(s2);
    g_assert_cmpuint(lc_session_manager_get_count(mgr), ==, 1);
    g_assert_null(lc_session_manager_get(mgr, "first"));

    /* Removing it frees the slot without evicting anything */
    lc_session_manager_remove(mgr, "second");
    g_assert_cmpuint(lc_session_manager_get_count(mgr), ==, 0);
    g_assert_nonnull(lc_session_manager_get_or_create(mgr, "first"));

    g_object_unref(mgr);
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
    g_assert_cmpuint(lc_session_manager_get_count(mgr2), ==, 0);

    session = lc_session_manager_get_or_create(mgr2, "db:!room:@bob");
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
    g_assert_cmpuint(lc_session_manager_get_count(mgr_migrate), ==, 0);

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
    g_assert_cmpuint(lc_session_manager_get_count(mgr_verify), ==, 0);

    session = lc_session_manager_get_or_create(mgr_verify,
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

/* ========================================================================= */
/* The session limit: evict the least recently used idle session            */
/* ========================================================================= */

/*
 * The defect, at the size the default config has.  Ten rooms fill the
 * table; an eleventh used to get %NULL, which lc-app turns into
 * "Session limit reached; dropping message" -- the message is gone and
 * nobody is told.  With routing by room and sessions that never expire,
 * every room an agent has ever spoken in keeps its slot, so an agent
 * that has spoken in ten rooms can never be reached from an eleventh.
 *
 * The eleventh room gets a session, the table stays at its limit, and
 * the slot it takes is the one used least recently -- room-2, because
 * room-1 is used again after the other nine.
 */
static void
test_session_manager_limit_eleventh_room_is_not_dropped(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    LcSession *s;
    gint i;

    mgr = create_test_manager(10);

    for (i = 1; i <= 10; i++) {
        g_autofree gchar *key = g_strdup_printf("room-%d", i);

        g_assert_nonnull(lc_session_manager_get_or_create(mgr, key));
    }
    g_assert_cmpuint(lc_session_manager_get_count(mgr), ==, 10);

    /* room-1 speaks again: room-2 is now the least recently used */
    g_assert_nonnull(lc_session_manager_get_or_create(mgr, "room-1"));

    s = lc_session_manager_get_or_create(mgr, "room-11");
    g_assert_nonnull(s);
    g_assert_true(lc_session_manager_get(mgr, "room-11") == s);
    g_assert_cmpuint(lc_session_manager_get_count(mgr), ==, 10);
    g_assert_null(lc_session_manager_get(mgr, "room-2"));
    g_assert_nonnull(lc_session_manager_get(mgr, "room-1"));
    g_assert_nonnull(lc_session_manager_get(mgr, "room-3"));
}

/*
 * An evicted session is parked, not forgotten: its room comes back to
 * the conversation it left, as it would after a restart.
 */
static void
test_session_manager_limit_evicted_session_resumes(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    LcSession *s;

    mgr = create_test_manager(1);

    s = lc_session_manager_get_or_create(mgr, "room-a");
    g_assert_nonnull(s);
    lc_session_set_ai_session_id(s, "uuid-room-a");
    lc_session_set_sender(s, "@alice:example.com");
    lc_session_set_channel(s, "matrix");
    lc_session_set_room(s, "!a:example.com");
    lc_session_set_prompt_preview(s, "first words in a");
    lc_session_set_created_at(s, 1740000000);

    s = lc_session_manager_get_or_create(mgr, "room-b");
    g_assert_nonnull(s);
    g_assert_null(lc_session_manager_get(mgr, "room-a"));
    g_assert_null(lc_session_get_ai_session_id(s));

    s = lc_session_manager_get_or_create(mgr, "room-a");
    g_assert_nonnull(s);
    g_assert_null(lc_session_manager_get(mgr, "room-b"));
    g_assert_cmpstr(lc_session_get_ai_session_id(s), ==, "uuid-room-a");
    g_assert_cmpstr(lc_session_get_sender(s), ==, "@alice:example.com");
    g_assert_cmpstr(lc_session_get_channel(s), ==, "matrix");
    g_assert_cmpstr(lc_session_get_room(s), ==, "!a:example.com");
    g_assert_cmpstr(lc_session_get_prompt_preview(s), ==,
                    "first words in a");
    g_assert_cmpint(lc_session_get_created_at(s), ==, 1740000000);
}

/*
 * A session somebody still holds is in use -- lc-app holds the one it
 * routed a message to while the guardian judges that message, before
 * the turn is queued -- and is never the one evicted.
 */
static void
test_session_manager_limit_held_session_is_not_evicted(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    LcSession *a;

    mgr = create_test_manager(1);

    a = lc_session_manager_get_or_create(mgr, "room-a");
    g_assert_nonnull(a);
    g_object_ref(a);

    g_assert_null(lc_session_manager_get_or_create(mgr, "room-b"));
    g_assert_true(lc_session_manager_get(mgr, "room-a") == a);

    g_object_unref(a);
    g_assert_nonnull(lc_session_manager_get_or_create(mgr, "room-b"));
    g_assert_null(lc_session_manager_get(mgr, "room-a"));
}

typedef struct {
    gboolean          done;
    LcOutboundMessage *out;
    GError           *error;
} LimitTurnResult;

static void
on_limit_turn_finish(
    GObject      *source,
    GAsyncResult *result,
    gpointer      data
){
    LimitTurnResult *r = data;

    r->out  = lc_session_process_message_finish(LC_SESSION(source),
                                                result, &r->error);
    r->done = TRUE;
}

typedef struct {
    guint      calls;
    LcSession *session;
} LimitReady;

static void
on_limit_session_ready(
    LcSessionManager *manager,
    LcSession        *session,
    gpointer          data
){
    LimitReady *r = data;

    r->calls++;
    r->session = session;
}

static void
limit_pump(gboolean *until, gint64 limit_us)
{
    gint64 start = g_get_monotonic_time();

    while ((until == NULL || !*until) &&
           g_get_monotonic_time() - start < limit_us) {
        g_main_context_iteration(NULL, FALSE);
        g_usleep(1000);
    }
}

/*
 * A turn in flight is never evicted, and the message that found every
 * slot busy waits for one instead of being dropped.
 *
 * A fake `claude` runs room-a's turn and does not answer until the test
 * says so.  While it runs, room-b finds the only slot busy: it gets no
 * session, and the wait it registers is not answered.  When room-a's
 * turn ends, the wait is answered with room-b's session; room-a's turn
 * finished normally and its conversation is parked, so it comes back
 * when room-a speaks again.
 */
static void
test_session_manager_limit_busy_session_waits(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("lc-limit-XXXXXX", NULL);
    g_autofree gchar *script = g_build_filename(dir, "claude", NULL);
    g_autofree gchar *release = g_build_filename(dir, "release", NULL);
    g_autofree gchar *body = NULL;
    g_autofree gchar *old_path = g_strdup(g_getenv("CLAUDE_CODE_PATH"));
    g_autoptr(LcSessionManager) mgr = NULL;
    LimitTurnResult turn = { FALSE, NULL, NULL };
    LimitReady ready = { 0, NULL };
    LcInboundMessage *msg;
    LcSession *a;
    LcSession *s;

    g_assert_nonnull(dir);
    body = g_strdup_printf(
        "#!/bin/sh\ncat >/dev/null\n"
        "while [ ! -e '%s' ]; do sleep 0.02; done\n"
        "printf '%%s\\n' '{\"type\":\"result\",\"subtype\":\"success\","
        "\"is_error\":false,\"result\":\"done\",\"session_id\":\"uuid-busy-a\"}'\n",
        release);
    g_assert_true(g_file_set_contents(script, body, -1, NULL));
    g_assert_cmpint(g_chmod(script, 0700), ==, 0);
    g_setenv("CLAUDE_CODE_PATH", script, TRUE);

    mgr = lc_session_manager_new(1, -1, "sonnet", "sys", dir);

    a = lc_session_manager_get_or_create(mgr, "room-a");
    g_assert_nonnull(a);
    msg = lc_inbound_message_new("test", "user", NULL, "room-a", NULL,
                                 "hello", 0);
    lc_session_process_message_async(a, msg, NULL,
                                     on_limit_turn_finish, &turn);
    lc_inbound_message_free(msg);
    g_assert_true(lc_session_is_busy(a));

    /* The only slot is busy: no session, and nothing is evicted */
    g_assert_null(lc_session_manager_get_or_create(mgr, "room-b"));
    g_assert_true(lc_session_manager_get(mgr, "room-a") == a);

    lc_session_manager_wait_for_session(mgr, "room-b",
                                        on_limit_session_ready, &ready,
                                        NULL);
    g_assert_cmpuint(lc_session_manager_get_waiting(mgr), ==, 1);

    /* Still running: the wait is not answered */
    limit_pump(NULL, 200 * 1000);
    g_assert_false(turn.done);
    g_assert_cmpuint(ready.calls, ==, 0);
    g_assert_true(lc_session_manager_get(mgr, "room-a") == a);

    g_assert_true(g_file_set_contents(release, "", -1, NULL));
    limit_pump(&turn.done, 10 * G_USEC_PER_SEC);
    g_assert_true(turn.done);
    g_assert_no_error(turn.error);
    g_assert_nonnull(turn.out);
    g_assert_cmpstr(lc_outbound_message_get_body(turn.out), ==, "done");

    {
        gint64 deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;

        while (ready.calls == 0 && g_get_monotonic_time() < deadline) {
            g_main_context_iteration(NULL, FALSE);
            g_usleep(1000);
        }
    }
    g_assert_cmpuint(ready.calls, ==, 1);
    g_assert_nonnull(ready.session);
    g_assert_true(lc_session_manager_get(mgr, "room-b") == ready.session);
    g_assert_null(lc_session_manager_get(mgr, "room-a"));
    g_assert_cmpuint(lc_session_manager_get_waiting(mgr), ==, 0);
    g_assert_cmpuint(lc_session_manager_get_count(mgr), ==, 1);

    /* room-a's conversation, as its turn left it */
    s = lc_session_manager_get_or_create(mgr, "room-a");
    g_assert_nonnull(s);
    g_assert_cmpstr(lc_session_get_ai_session_id(s), ==, "uuid-busy-a");

    g_clear_pointer(&turn.out, lc_outbound_message_free);
    g_clear_object(&mgr);
    if (old_path != NULL)
        g_setenv("CLAUDE_CODE_PATH", old_path, TRUE);
    else
        g_unsetenv("CLAUDE_CODE_PATH");
    g_unlink(release);
    g_unlink(script);
    g_rmdir(dir);
}

/*
 * A parked session is a conversation like any other: it is saved, and
 * after a restart it is still there to resume -- parked, because the
 * limit is what it was.  YAML and database both.
 */
static void
limit_check_parked_survives(LcSessionManager *mgr1, LcSessionManager *mgr2)
{
    g_autoptr(GError) error = NULL;
    LcSession *s;

    s = lc_session_manager_get_or_create(mgr1, "room-a");
    lc_session_set_ai_session_id(s, "uuid-park-a");
    lc_session_set_room(s, "!a:example.com");
    s = lc_session_manager_get_or_create(mgr1, "room-b");
    lc_session_set_ai_session_id(s, "uuid-park-b");
    g_assert_null(lc_session_manager_get(mgr1, "room-a"));

    g_assert_true(lc_session_manager_save_sessions(mgr1, &error));
    g_assert_no_error(error);

    g_assert_true(lc_session_manager_load_sessions(mgr2, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(lc_session_manager_get_count(mgr2), ==, 0);

    s = lc_session_manager_get_or_create(mgr2, "room-a");
    g_assert_nonnull(s);
    g_assert_cmpstr(lc_session_get_ai_session_id(s), ==, "uuid-park-a");
    g_assert_cmpstr(lc_session_get_room(s), ==, "!a:example.com");
    s = lc_session_manager_get_or_create(mgr2, "room-b");
    g_assert_nonnull(s);
    g_assert_cmpstr(lc_session_get_ai_session_id(s), ==, "uuid-park-b");
}

static void
test_session_manager_limit_parked_survives_restart(void)
{
    g_autoptr(LcSessionManager) mgr1 = create_test_manager(1);
    g_autoptr(LcSessionManager) mgr2 = create_test_manager(1);
    g_autofree gchar *dir = create_temp_dir();

    lc_session_manager_set_persist_dir(mgr1, dir);
    lc_session_manager_set_persist_dir(mgr2, dir);
    limit_check_parked_survives(mgr1, mgr2);
    remove_temp_dir(dir);
}

static void
test_session_manager_limit_parked_survives_restart_db(void)
{
    g_autoptr(LcSessionManager) mgr1 = create_test_manager(1);
    g_autoptr(LcSessionManager) mgr2 = create_test_manager(1);
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = create_temp_dir();
    g_autofree gchar *db_path = g_build_filename(dir, "test.db", NULL);
    LcSqliteDatabase *db = lc_sqlite_database_new();

    g_assert_true(lc_database_open(LC_DATABASE(db), db_path, &error));
    g_assert_no_error(error);
    lc_session_manager_set_database(mgr1, LC_DATABASE(db));
    lc_session_manager_set_database(mgr2, LC_DATABASE(db));
    limit_check_parked_survives(mgr1, mgr2);

    g_clear_object(&mgr1);
    g_clear_object(&mgr2);
    g_object_unref(db);
    g_unlink(db_path);
    g_rmdir(dir);
}

/*
 * !close_session in a room whose session is parked closes it: the
 * conversation goes to the archive, and the room's next message starts
 * fresh instead of resuming the one that was closed.
 */
static void
test_session_manager_limit_close_parked_session(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    g_autofree gchar *listing = NULL;
    LcSession *s;

    mgr = create_test_manager(1);

    s = lc_session_manager_get_or_create(mgr, "room-a");
    lc_session_set_ai_session_id(s, "uuid-closed-a");
    g_assert_nonnull(lc_session_manager_get_or_create(mgr, "room-b"));

    lc_session_manager_archive_session(mgr, "room-a");

    /* In the archive, and no longer parked: a parked one is listed too */
    listing = lc_session_manager_format_sessions(mgr);
    g_assert_null(strstr(listing, "Parked sessions"));
    g_assert_nonnull(strstr(listing, "Archived sessions"));
    g_assert_nonnull(strstr(strstr(listing, "Archived sessions"),
                            "uuid-closed-a"));

    s = lc_session_manager_get_or_create(mgr, "room-a");
    g_assert_nonnull(s);
    g_assert_null(lc_session_get_ai_session_id(s));
}

/*
 * A session removed outright is not resumed either.
 */
static void
test_session_manager_limit_remove_parked_session(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    LcSession *s;

    mgr = create_test_manager(1);

    s = lc_session_manager_get_or_create(mgr, "room-a");
    lc_session_set_ai_session_id(s, "uuid-removed-a");
    g_assert_nonnull(lc_session_manager_get_or_create(mgr, "room-b"));

    lc_session_manager_remove(mgr, "room-a");

    s = lc_session_manager_get_or_create(mgr, "room-a");
    g_assert_nonnull(s);
    g_assert_null(lc_session_get_ai_session_id(s));
}


/*
 * Waiters, in the order they were answered.
 */
typedef struct {
    GString *order;
    guint    answered;
} LimitOrder;

static void
on_limit_order_ready(
    LcSessionManager *manager,
    LcSession        *session,
    gpointer          user_data
){
    LimitOrder *o = (LimitOrder *)user_data;

    (void)manager;
    if (o->order->len > 0)
        g_string_append_c(o->order, ',');
    g_string_append(o->order, lc_session_get_session_key(session));
    o->answered++;
}

/* Run the main loop until @o has @n answers, or two seconds pass */
static void
limit_order_await(LimitOrder *o, guint n)
{
    gint64 deadline = g_get_monotonic_time() + 2 * G_USEC_PER_SEC;

    while (o->answered < n && g_get_monotonic_time() < deadline) {
        if (!g_main_context_iteration(NULL, FALSE))
            g_usleep(1000);
    }
}

/*
 * A full table whose only session is held (the guardian is judging its
 * message) makes room-b wait.  The holder lets go without running a
 * turn -- a guardian BLOCK does exactly that -- so no turn-finished
 * comes.  The reap timer's pass is the backstop that answers it.
 */
static void
test_session_manager_limit_released_hold_answers_waiter(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    LimitOrder o = { NULL, 0 };
    LcSession *held;

    o.order = g_string_new(NULL);
    mgr = create_test_manager(1);

    held = g_object_ref(lc_session_manager_get_or_create(mgr, "room-a"));
    g_assert_null(lc_session_manager_get_or_create(mgr, "room-b"));
    lc_session_manager_wait_for_session(mgr, "room-b",
                                        on_limit_order_ready, &o, NULL);
    limit_order_await(&o, 1);
    g_assert_cmpuint(o.answered, ==, 0);

    g_object_unref(held);
    lc_session_manager_reap_expired(mgr);
    limit_order_await(&o, 1);

    g_assert_cmpstr(o.order->str, ==, "room-b");
    g_assert_cmpuint(lc_session_manager_get_waiting(mgr), ==, 0);
    g_assert_nonnull(lc_session_manager_get(mgr, "room-b"));
    g_string_free(o.order, TRUE);
}

/*
 * Every session is in use: the only one is held, then released with
 * no turn.  A guardian BLOCK does exactly that, so turn-finished
 * never runs.  The idle queued with the waiter, and the one 100 ms
 * late pass, both run while the hold is still there and park nothing.
 * lc_session_manager_retry_waiters() is what answers the waiter, well
 * inside the minute reap interval.  Without that call the waiter is
 * still waiting when the short pumps below return.
 */
static void
test_session_manager_limit_retry_waiters_answers_released_hold(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    LimitOrder o = { NULL, 0 };
    LcSession *held;
    gint64 start;
    gint elapsed_ms;

    o.order = g_string_new(NULL);
    mgr = create_test_manager(1);

    held = g_object_ref(lc_session_manager_get_or_create(mgr, "room-a"));
    g_assert_false(lc_session_is_busy(held));
    g_assert_null(lc_session_manager_get_or_create(mgr, "room-b"));
    lc_session_manager_wait_for_session(mgr, "room-b",
                                        on_limit_order_ready, &o, NULL);

    /* Early idle and the 100 ms late pass, both while still held */
    limit_pump(NULL, 300 * 1000);
    g_assert_cmpuint(o.answered, ==, 0);
    g_assert_cmpuint(lc_session_manager_get_waiting(mgr), ==, 1);

    g_object_unref(held);

    /* The release itself schedules nothing */
    limit_pump(NULL, 200 * 1000);
    g_assert_cmpuint(o.answered, ==, 0);

    start = g_get_monotonic_time();
    lc_session_manager_retry_waiters(mgr);
    limit_order_await(&o, 1);
    elapsed_ms = (gint)((g_get_monotonic_time() - start) / 1000);

    g_assert_cmpuint(o.answered, ==, 1);
    g_assert_cmpint(elapsed_ms, <, 1000);
    g_assert_cmpstr(o.order->str, ==, "room-b");
    g_assert_cmpuint(lc_session_manager_get_waiting(mgr), ==, 0);
    g_assert_nonnull(lc_session_manager_get(mgr, "room-b"));
    g_assert_null(lc_session_manager_get(mgr, "room-a"));
    g_string_free(o.order, TRUE);
}

/*
 * Removing a session frees its slot, and a waiter takes it.
 */
static void
test_session_manager_limit_remove_answers_waiter(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    LimitOrder o = { NULL, 0 };
    LcSession *held;

    o.order = g_string_new(NULL);
    mgr = create_test_manager(1);

    held = g_object_ref(lc_session_manager_get_or_create(mgr, "room-a"));
    g_assert_null(lc_session_manager_get_or_create(mgr, "room-b"));
    lc_session_manager_wait_for_session(mgr, "room-b",
                                        on_limit_order_ready, &o, NULL);
    limit_order_await(&o, 1);
    g_assert_cmpuint(o.answered, ==, 0);

    /* let go first: a session somebody holds is in use, and is not
     * removed (VENTURE #909) */
    g_object_unref(held);
    lc_session_manager_remove(mgr, "room-a");
    limit_order_await(&o, 1);

    g_assert_cmpstr(o.order->str, ==, "room-b");
    g_string_free(o.order, TRUE);
}

static void
count_removed(LcSessionManager *mgr, const gchar *key, gpointer user_data)
{
    (void)mgr;
    (void)key;
    (*(guint *)user_data)++;
}

/*
 * VENTURE #909 item 2: remove (podomation's session_reset) took a
 * session out mid-turn -- its turn finished outside the table while the
 * next message made a second session under the key -- and emitted no
 * ::session-removed, so the MCP provisioner never revoked its key.  A
 * session in use (here: held, as a drain holds it) is refused; a free
 * one is removed and announced.
 */
static void
test_session_manager_remove_refuses_in_use_and_announces(void)
{
    g_autoptr(LcSessionManager) mgr = create_test_manager(4);
    LcSession *held;
    guint removed = 0;

    g_signal_connect(mgr, "session-removed", G_CALLBACK(count_removed),
                     &removed);

    held = g_object_ref(lc_session_manager_get_or_create(mgr, "busy"));
    lc_session_manager_remove(mgr, "busy");
    g_assert_true(lc_session_manager_get(mgr, "busy") == held);
    g_assert_cmpuint(removed, ==, 0);

    g_object_unref(held);
    lc_session_manager_remove(mgr, "busy");
    g_assert_null(lc_session_manager_get(mgr, "busy"));
    g_assert_cmpuint(removed, ==, 1);

    /* nothing there: nothing announced */
    lc_session_manager_remove(mgr, "busy");
    g_assert_cmpuint(removed, ==, 1);
}

/*
 * Raising the limit makes room, and the waiters take it, oldest first.
 */
static void
test_session_manager_limit_raised_limit_answers_waiters_in_order(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    LimitOrder o = { NULL, 0 };
    LcSession *held;

    o.order = g_string_new(NULL);
    mgr = create_test_manager(1);

    held = g_object_ref(lc_session_manager_get_or_create(mgr, "room-a"));
    lc_session_manager_wait_for_session(mgr, "room-c",
                                        on_limit_order_ready, &o, NULL);
    lc_session_manager_wait_for_session(mgr, "room-b",
                                        on_limit_order_ready, &o, NULL);
    limit_order_await(&o, 2);
    g_assert_cmpuint(o.answered, ==, 0);
    g_assert_cmpuint(lc_session_manager_get_waiting(mgr), ==, 2);

    lc_session_manager_set_max_sessions(mgr, 3);
    limit_order_await(&o, 2);

    g_assert_cmpstr(o.order->str, ==, "room-c,room-b");
    g_assert_cmpuint(lc_session_manager_get_count(mgr), ==, 3);
    g_object_unref(held);
    g_string_free(o.order, TRUE);
}

/*
 * A parked conversation expires as a live one would.  Live, room-a
 * would have been reaped at timeout_minutes; parked, it must not
 * resume days later instead.
 */
static void
test_session_manager_limit_parked_session_expires(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    g_autofree gchar *before = NULL;
    g_autofree gchar *after = NULL;
    LcSession *s;

    mgr = create_test_manager(1);

    s = lc_session_manager_get_or_create(mgr, "room-a");
    lc_session_set_ai_session_id(s, "uuid-expiring-a");
    g_assert_nonnull(lc_session_manager_get_or_create(mgr, "room-b"));

    /* Within the timeout it stays parked */
    lc_session_manager_reap_expired(mgr);
    before = lc_session_manager_format_sessions(mgr);
    g_assert_nonnull(strstr(before, "uuid-expiring-a"));

    lc_session_manager_set_timeout_minutes(mgr, 0);
    g_usleep(1100 * 1000);
    lc_session_manager_reap_expired(mgr);

    after = lc_session_manager_format_sessions(mgr);
    g_assert_null(strstr(after, "uuid-expiring-a"));
    s = lc_session_manager_get_or_create(mgr, "room-a");
    g_assert_nonnull(s);
    g_assert_null(lc_session_get_ai_session_id(s));
}

/*
 * A saved entry with no conversation has nothing to resume, so loading
 * it past the limit parks nothing -- and the next save writes no
 * entry without an ai_session_id.
 */
static void
test_session_manager_limit_load_skips_empty_conversation(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *path = NULL;
    g_autofree gchar *listing = NULL;
    g_autofree gchar *saved = NULL;

    dir = create_temp_dir();
    path = g_build_filename(dir, "sessions.yaml", NULL);
    g_assert_true(g_file_set_contents(path,
        "sessions:\n"
        "  room-a:\n"
        "    ai_session_id: uuid-live-a\n"
        "  room-b:\n"
        "    sender: someone\n"
        "  room-c: \"\"\n",
        -1, NULL));

    mgr = create_test_manager(1);
    lc_session_manager_set_persist_dir(mgr, dir);
    g_assert_true(lc_session_manager_load_sessions(mgr, &error));
    g_assert_no_error(error);

    listing = lc_session_manager_format_sessions(mgr);
    g_assert_nonnull(strstr(listing, "room-a"));
    g_assert_null(strstr(listing, "room-b"));
    g_assert_null(strstr(listing, "room-c"));

    g_assert_true(lc_session_manager_save_sessions(mgr, &error));
    g_assert_no_error(error);
    g_assert_true(g_file_get_contents(path, &saved, NULL, NULL));
    g_assert_nonnull(strstr(saved, "room-a"));
    g_assert_null(strstr(saved, "room-b"));
    g_assert_null(strstr(saved, "room-c"));

    remove_temp_dir(dir);
}


/*
 * A channel message to a live session counts as using it.  room-a is
 * created first and keeps talking; room-b goes quiet.  The full table
 * makes room for room-c by parking room-b, the least recently used --
 * not room-a, the oldest.
 */
static void
test_session_manager_limit_message_counts_as_use(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;

    mgr = create_test_manager(2);

    g_assert_nonnull(lc_session_manager_get_for_message(mgr, "room-a"));
    g_assert_nonnull(lc_session_manager_get_for_message(mgr, "room-b"));
    g_assert_nonnull(lc_session_manager_get_for_message(mgr, "room-a"));

    g_assert_nonnull(lc_session_manager_get_for_message(mgr, "room-c"));
    g_assert_nonnull(lc_session_manager_get(mgr, "room-a"));
    g_assert_null(lc_session_manager_get(mgr, "room-b"));
}

/*
 * A message for a session that already has one waiting waits behind
 * it, even once the session is live -- else the later message runs
 * first.
 */
static void
test_session_manager_limit_message_waits_behind_its_own(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    LimitOrder o = { NULL, 0 };
    LcSession *held;

    o.order = g_string_new(NULL);
    mgr = create_test_manager(1);

    held = g_object_ref(lc_session_manager_get_or_create(mgr, "room-a"));
    lc_session_manager_wait_for_session(mgr, "room-k",
                                        on_limit_order_ready, &o, NULL);
    limit_order_await(&o, 1);
    g_assert_cmpuint(o.answered, ==, 0);

    /* Something else -- cron, say -- brings room-k live first */
    lc_session_manager_set_max_sessions(mgr, 2);
    g_assert_nonnull(lc_session_manager_get_or_create(mgr, "room-k"));

    g_assert_null(lc_session_manager_get_for_message(mgr, "room-k"));

    limit_order_await(&o, 1);
    g_assert_cmpstr(o.order->str, ==, "room-k");
    g_assert_nonnull(lc_session_manager_get_for_message(mgr, "room-k"));
    g_object_unref(held);
    g_string_free(o.order, TRUE);
}

/* Answer a waiter and keep its session in use, as its turn would */
static void
on_limit_hold_ready(
    LcSessionManager *manager,
    LcSession        *session,
    gpointer          user_data
){
    LimitOrder *o = (LimitOrder *)user_data;

    on_limit_order_ready(manager, session, user_data);
    g_object_set_data_full(G_OBJECT(manager),
                           o->answered == 1 ? "hold-1" : "hold-2",
                           g_object_ref(session), g_object_unref);
}

/*
 * A waiter that cannot be placed does not hold up one behind it whose
 * session is already live.  Queue: room-k, room-x, room-k.  The first
 * room-k takes the slot and keeps it in use, so room-x cannot be
 * placed -- and the second room-k, whose session is now live, is
 * answered in the same pass instead of waiting for room-x.
 */
static void
test_session_manager_limit_live_waiter_passes_a_blocked_one(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    LimitOrder o = { NULL, 0 };
    LcSession *held;

    o.order = g_string_new(NULL);
    mgr = create_test_manager(1);

    held = g_object_ref(lc_session_manager_get_or_create(mgr, "room-a"));
    lc_session_manager_wait_for_session(mgr, "room-k",
                                        on_limit_hold_ready, &o, NULL);
    lc_session_manager_wait_for_session(mgr, "room-x",
                                        on_limit_hold_ready, &o, NULL);
    lc_session_manager_wait_for_session(mgr, "room-k",
                                        on_limit_hold_ready, &o, NULL);
    limit_order_await(&o, 1);
    g_assert_cmpuint(o.answered, ==, 0);

    g_object_unref(held);
    lc_session_manager_reap_expired(mgr);
    limit_order_await(&o, 2);

    g_assert_cmpstr(o.order->str, ==, "room-k,room-k");
    g_assert_cmpuint(lc_session_manager_get_waiting(mgr), ==, 1);

    /* Dropping the holds frees room-k, and room-x is answered last */
    g_object_set_data(G_OBJECT(mgr), "hold-1", NULL);
    g_object_set_data(G_OBJECT(mgr), "hold-2", NULL);
    lc_session_manager_reap_expired(mgr);
    limit_order_await(&o, 3);
    g_assert_cmpstr(o.order->str, ==, "room-k,room-k,room-x");
    g_string_free(o.order, TRUE);
}


/*
 * A turn's worker thread can still hold the session for a moment after
 * turn-finished: the pass that signal starts finds it held and cannot
 * place the waiter.  Let go just after that pass, with no further event
 * at all, and the waiter is still answered -- by the one late pass.
 */
static void
test_session_manager_limit_late_release_answers_waiter(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    LimitOrder o = { NULL, 0 };
    LcSession *held;

    o.order = g_string_new(NULL);
    mgr = create_test_manager(1);

    held = g_object_ref(lc_session_manager_get_or_create(mgr, "room-a"));
    lc_session_manager_wait_for_session(mgr, "room-b",
                                        on_limit_order_ready, &o, NULL);
    while (g_main_context_iteration(NULL, FALSE))
        ;
    g_assert_cmpuint(o.answered, ==, 0);

    /* The turn ends, and its thread lets go only after the pass ran */
    g_signal_emit_by_name(held, "turn-finished");
    while (g_main_context_iteration(NULL, FALSE))
        ;
    g_assert_cmpuint(o.answered, ==, 0);
    g_object_unref(held);

    limit_order_await(&o, 1);
    g_assert_cmpstr(o.order->str, ==, "room-b");
    g_string_free(o.order, TRUE);
}


/*
 * What lc-app does when a waiting message is answered: route it again
 * with lc_session_manager_get_for_message().  That must hand over the
 * session -- the message answered is the head of its key's line -- and
 * not send it back to wait behind the next message for the same key.
 * Sent back, two messages for one room took turns re-queueing each
 * other inside one pass, forever.
 */
static void
on_limit_reroute_ready(
    LcSessionManager *manager,
    LcSession        *session,
    gpointer          user_data
){
    LcSession *routed;

    routed = lc_session_manager_get_for_message(manager,
        lc_session_get_session_key(session));
    g_assert_true(routed == session);
    on_limit_order_ready(manager, session, user_data);
}

static void
test_session_manager_limit_rerouted_waiters_for_one_key(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    LimitOrder o = { NULL, 0 };
    LcSession *held;

    o.order = g_string_new(NULL);
    mgr = create_test_manager(1);

    held = g_object_ref(lc_session_manager_get_or_create(mgr, "room-a"));
    lc_session_manager_wait_for_session(mgr, "room-k",
                                        on_limit_reroute_ready, &o, NULL);
    lc_session_manager_wait_for_session(mgr, "room-k",
                                        on_limit_reroute_ready, &o, NULL);
    while (g_main_context_iteration(NULL, FALSE))
        ;
    g_assert_cmpuint(o.answered, ==, 0);

    g_object_unref(held);
    lc_session_manager_reap_expired(mgr);
    limit_order_await(&o, 2);

    g_assert_cmpstr(o.order->str, ==, "room-k,room-k");
    g_assert_cmpuint(lc_session_manager_get_waiting(mgr), ==, 0);
    g_string_free(o.order, TRUE);
}


/* Counts destroy notifies, to see each waiter's data freed exactly once */
static void
limit_count_destroy(gpointer data)
{
    (*(guint *)data)++;
}

static void
on_limit_count_ready(
    LcSessionManager *manager,
    LcSession        *session,
    gpointer          user_data
){
    (void)manager;
    (void)session;
    (void)user_data;
}

/*
 * A waiter's data is freed once: after its callback when it is
 * answered, and by the manager going away when it never is.  lc-app's
 * held message lives exactly that long.
 */
static void
test_session_manager_limit_waiter_data_freed_once(void)
{
    LcSessionManager *mgr;
    LcSession *held;
    guint answered_freed = 0;
    guint dropped_freed = 0;

    mgr = create_test_manager(1);

    held = g_object_ref(lc_session_manager_get_or_create(mgr, "room-a"));
    lc_session_manager_wait_for_session(mgr, "room-b",
                                        on_limit_count_ready,
                                        &answered_freed,
                                        limit_count_destroy);
    while (g_main_context_iteration(NULL, FALSE))
        ;
    g_assert_cmpuint(answered_freed, ==, 0);

    g_object_unref(held);
    lc_session_manager_reap_expired(mgr);
    while (g_main_context_iteration(NULL, FALSE))
        ;
    g_assert_cmpuint(answered_freed, ==, 1);
    g_assert_cmpuint(lc_session_manager_get_waiting(mgr), ==, 0);

    /* room-b is new and idle but held, so room-c waits -- and is dropped */
    held = g_object_ref(lc_session_manager_get(mgr, "room-b"));
    lc_session_manager_wait_for_session(mgr, "room-c",
                                        on_limit_count_ready,
                                        &dropped_freed,
                                        limit_count_destroy);
    while (g_main_context_iteration(NULL, FALSE))
        ;
    g_assert_cmpuint(dropped_freed, ==, 0);
    g_test_expect_message("LibreClaw", G_LOG_LEVEL_WARNING,
                          "*still waiting for a session*");
    g_object_unref(mgr);
    g_test_assert_expected_messages();
    g_assert_cmpuint(dropped_freed, ==, 1);
    g_assert_cmpuint(answered_freed, ==, 1);
    g_object_unref(held);
}

/* A callback that waits again for its own key every time it is answered */
static void
on_limit_requeue_ready(
    LcSessionManager *manager,
    LcSession        *session,
    gpointer          user_data
){
    guint *calls = (guint *)user_data;

    (*calls)++;
    if (*calls < 1000)
        lc_session_manager_wait_for_session(manager,
            lc_session_get_session_key(session),
            on_limit_requeue_ready, user_data, NULL);
}

/*
 * One pass answers only the waiters queued when it began.  A callback
 * that queues again is answered by the next pass, from the main loop,
 * so it cannot keep one pass -- and the main loop -- running.
 */
static void
test_session_manager_limit_pass_is_bounded(void)
{
    LcSessionManager *mgr;
    guint calls = 0;

    mgr = create_test_manager(1);
    g_assert_nonnull(lc_session_manager_get_or_create(mgr, "room-k"));

    /* Two, so the first one's re-queue lands behind a link still due */
    lc_session_manager_wait_for_session(mgr, "room-k",
                                        on_limit_requeue_ready, &calls,
                                        NULL);
    lc_session_manager_wait_for_session(mgr, "room-k",
                                        on_limit_requeue_ready, &calls,
                                        NULL);
    g_main_context_iteration(NULL, FALSE);
    g_assert_cmpuint(calls, ==, 2);
    g_assert_cmpuint(lc_session_manager_get_waiting(mgr), ==, 2);

    g_main_context_iteration(NULL, FALSE);
    g_assert_cmpuint(calls, ==, 4);

    g_test_expect_message("LibreClaw", G_LOG_LEVEL_WARNING,
                          "*still waiting for a session*");
    g_object_unref(mgr);
    g_test_assert_expected_messages();
}


typedef struct {
    GString *order;
    GString *notices;
    guint    answered;
    guint    refused;
} QueueCap;

static void
queue_cap_init(QueueCap *q)
{
    q->order    = g_string_new(NULL);
    q->notices  = g_string_new(NULL);
    q->answered = 0;
    q->refused  = 0;
}

static void
queue_cap_clear(QueueCap *q)
{
    g_string_free(q->order, TRUE);
    g_string_free(q->notices, TRUE);
}

static void
on_queue_cap_ready(
    LcSessionManager *manager,
    LcSession        *session,
    gpointer          user_data
){
    QueueCap *q = (QueueCap *)user_data;

    (void)manager;
    if (q->order->len > 0)
        g_string_append_c(q->order, ',');
    g_string_append(q->order, lc_session_get_session_key(session));
    q->answered++;
}

static void
on_queue_cap_refused(
    LcSessionManager *manager,
    const gchar      *session_key,
    const gchar      *notice,
    gpointer          user_data
){
    QueueCap *q = (QueueCap *)user_data;

    (void)manager;
    if (q->notices->len > 0)
        g_string_append_c(q->notices, '|');
    g_string_append(q->notices, notice);
    g_string_append_c(q->notices, '@');
    g_string_append(q->notices, session_key);
    q->refused++;
}

static void
queue_cap_await(QueueCap *q, guint n)
{
    gint64 deadline = g_get_monotonic_time() + 2 * G_USEC_PER_SEC;

    while (q->answered < n && g_get_monotonic_time() < deadline) {
        if (!g_main_context_iteration(NULL, FALSE))
            g_usleep(1000);
    }
}

/*
 * Every session is busy.  depth+1 messages from new rooms: the newest
 * is refused with the notice, and the ones that fit are answered in
 * the order they waited once a slot frees.  The oldest is not the one
 * dropped.
 */
static void
test_session_manager_limit_queue_depth_refuses_newest(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    QueueCap q;
    LcSession *held;

    queue_cap_init(&q);
    mgr = create_test_manager(1);
    lc_session_manager_set_max_wait_queue_depth(mgr, 2);

    held = g_object_ref(lc_session_manager_get_or_create(mgr, "room-a"));
    lc_session_manager_wait_for_session_notified(
        mgr, "room-b", on_queue_cap_ready, on_queue_cap_refused, &q, NULL);
    lc_session_manager_wait_for_session_notified(
        mgr, "room-c", on_queue_cap_ready, on_queue_cap_refused, &q, NULL);
    lc_session_manager_wait_for_session_notified(
        mgr, "room-d", on_queue_cap_ready, on_queue_cap_refused, &q, NULL);

    g_assert_cmpuint(q.refused, ==, 1);
    g_assert_cmpuint(q.answered, ==, 0);
    g_assert_cmpuint(lc_session_manager_get_waiting(mgr), ==, 2);
    g_assert_cmpstr(q.notices->str, ==,
                    "Busy -- every session is in use. Please try again "
                    "in a moment.@room-d");

    g_object_unref(held);
    lc_session_manager_reap_expired(mgr);
    queue_cap_await(&q, 2);

    g_assert_cmpstr(q.order->str, ==, "room-b,room-c");
    g_assert_cmpuint(q.refused, ==, 1);
    g_assert_cmpuint(lc_session_manager_get_waiting(mgr), ==, 0);
    g_assert_null(lc_session_manager_get(mgr, "room-d"));
    queue_cap_clear(&q);
}

/*
 * A waiter older than the age limit is refused on the next pass, by
 * the retry pass and by the pass the reap timer schedules.  A younger
 * waiter queued behind it keeps its place.
 */
static void
queue_cap_pump(void)
{
    while (g_main_context_iteration(NULL, FALSE))
        ;
}

static void
test_session_manager_limit_queue_age_refuses_on_next_pass(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    QueueCap q;
    LcSession *held;
    g_autofree gchar *want = NULL;

    queue_cap_init(&q);
    mgr = create_test_manager(1);
    lc_session_manager_set_max_queue_wait_seconds(mgr, 1);

    held = g_object_ref(lc_session_manager_get_or_create(mgr, "room-a"));

    /* The reap pass: an old waiter, nobody younger sitting with it. */
    lc_session_manager_wait_for_session_notified(
        mgr, "room-reap", on_queue_cap_ready, on_queue_cap_refused, &q, NULL);
    g_usleep(1100 * 1000);
    g_assert_cmpuint(q.refused, ==, 0);
    lc_session_manager_reap_expired(mgr);
    queue_cap_pump();
    want = g_strdup_printf("%s@room-reap", lc_session_manager_busy_notice());
    g_assert_cmpuint(q.refused, ==, 1);
    g_assert_cmpuint(q.answered, ==, 0);
    g_assert_cmpstr(q.notices->str, ==, want);
    g_assert_cmpuint(lc_session_manager_get_waiting(mgr), ==, 0);

    /* The retry pass: the old one goes, the one just queued stays. */
    g_string_truncate(q.notices, 0);
    q.refused = 0;
    g_free(want);
    want = NULL;
    lc_session_manager_wait_for_session_notified(
        mgr, "room-old", on_queue_cap_ready, on_queue_cap_refused, &q, NULL);
    g_usleep(1100 * 1000);
    lc_session_manager_wait_for_session_notified(
        mgr, "room-young", on_queue_cap_ready, on_queue_cap_refused,
        &q, NULL);
    g_assert_cmpuint(q.refused, ==, 0);
    lc_session_manager_retry_waiters(mgr);
    queue_cap_pump();
    want = g_strdup_printf("%s@room-old", lc_session_manager_busy_notice());
    g_assert_cmpuint(q.answered, ==, 0);
    g_assert_cmpuint(q.refused, ==, 1);
    g_assert_cmpstr(q.notices->str, ==, want);
    g_assert_cmpuint(lc_session_manager_get_waiting(mgr), ==, 1);

    g_object_unref(held);
    lc_session_manager_reap_expired(mgr);
    queue_cap_await(&q, 1);
    g_assert_cmpstr(q.order->str, ==, "room-young");
    queue_cap_clear(&q);
}

/*
 * Depth 0 is the old drop: the message is not queued, and the room is
 * told.  A slot that frees later does not answer it.
 */
static void
test_session_manager_limit_queue_depth_zero_refuses_immediately(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    QueueCap q;
    LcSession *held;

    queue_cap_init(&q);
    mgr = create_test_manager(1);
    lc_session_manager_set_max_wait_queue_depth(mgr, 0);

    held = g_object_ref(lc_session_manager_get_or_create(mgr, "room-a"));
    lc_session_manager_wait_for_session_notified(
        mgr, "room-b", on_queue_cap_ready, on_queue_cap_refused, &q, NULL);

    g_assert_cmpuint(q.refused, ==, 1);
    g_assert_cmpuint(q.answered, ==, 0);
    g_assert_cmpuint(lc_session_manager_get_waiting(mgr), ==, 0);
    g_assert_cmpstr(q.notices->str, ==,
                    "Busy -- every session is in use. Please try again "
                    "in a moment.@room-b");

    g_object_unref(held);
    lc_session_manager_reap_expired(mgr);
    queue_cap_pump();
    g_assert_cmpuint(q.answered, ==, 0);
    g_assert_cmpuint(q.refused, ==, 1);
    queue_cap_clear(&q);
}

typedef struct {
    guint  freed;
    guint  refused;
} RefuseOnce;

static void
refuse_once_destroy(gpointer data)
{
    ((RefuseOnce *)data)->freed++;
}

static void
refuse_once_ready(
    LcSessionManager *manager,
    LcSession        *session,
    gpointer          user_data
){
    (void)manager;
    (void)session;
    (void)user_data;
}

static void
refuse_once_refused(
    LcSessionManager *manager,
    const gchar      *session_key,
    const gchar      *notice,
    gpointer          user_data
){
    RefuseOnce *once = (RefuseOnce *)user_data;

    (void)manager;
    (void)session_key;
    g_assert_cmpstr(notice, ==, lc_session_manager_busy_notice());
    /* Still alive: destroy has not run yet. */
    g_assert_cmpuint(once->freed, ==, 0);
    once->refused++;
}

/*
 * A refused waiter's data is freed exactly once, through the same
 * destroy notify an answered or shut-down waiter uses.  Removing that
 * destroy call leaves freed at 0 and this test fails.
 */
static void
test_session_manager_limit_refused_waiter_freed_once(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    LcSession *held;
    RefuseOnce once = { 0, 0 };

    mgr = create_test_manager(1);
    lc_session_manager_set_max_wait_queue_depth(mgr, 0);

    held = g_object_ref(lc_session_manager_get_or_create(mgr, "room-a"));
    lc_session_manager_wait_for_session_notified(
        mgr, "room-b",
        refuse_once_ready, refuse_once_refused,
        &once, refuse_once_destroy);

    g_assert_cmpuint(once.refused, ==, 1);
    g_assert_cmpuint(once.freed, ==, 1);
    g_assert_cmpuint(lc_session_manager_get_waiting(mgr), ==, 0);
    g_object_unref(held);
}

/*
 * session.max_parked forgets the oldest parked conversation.  0, the
 * default, keeps them.
 */
static void
test_session_manager_limit_max_parked_forgets_oldest(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    LcSession *s;

    mgr = create_test_manager(1);
    lc_session_manager_set_max_parked(mgr, 1);

    s = lc_session_manager_get_or_create(mgr, "room-a");
    lc_session_set_ai_session_id(s, "uuid-a");
    s = lc_session_manager_get_or_create(mgr, "room-b");
    lc_session_set_ai_session_id(s, "uuid-b");
    s = lc_session_manager_get_or_create(mgr, "room-c");
    lc_session_set_ai_session_id(s, "uuid-c");

    /* room-a was the oldest park and is gone.  room-b is the one kept. */
    s = lc_session_manager_get_or_create(mgr, "room-b");
    g_assert_cmpstr(lc_session_get_ai_session_id(s), ==, "uuid-b");

    s = lc_session_manager_get_or_create(mgr, "room-a");
    g_assert_null(lc_session_get_ai_session_id(s));
}

/*
 * A parked row whose stored last activity is already past
 * timeout_minutes is not reloaded.  Restarting must not start that
 * clock over.
 */
static void
test_session_manager_expired_activity_dropped_on_load(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *path = NULL;
    g_autofree gchar *saved = NULL;
    LcSession *s;

    dir = create_temp_dir();
    path = g_build_filename(dir, "sessions.yaml", NULL);
    g_assert_true(g_file_set_contents(path,
        "sessions:\n"
        "  room-old:\n"
        "    ai_session_id: uuid-old\n"
        "    last_activity: 1000\n"
        "  room-fresh:\n"
        "    ai_session_id: uuid-fresh\n"
        "    last_activity: 9000000000\n",
        -1, NULL));

    mgr = create_test_manager(10);
    lc_session_manager_set_persist_dir(mgr, dir);
    g_assert_true(lc_session_manager_load_sessions(mgr, &error));
    g_assert_no_error(error);

    s = lc_session_manager_get_or_create(mgr, "room-fresh");
    g_assert_nonnull(s);
    g_assert_cmpstr(lc_session_get_ai_session_id(s), ==, "uuid-fresh");

    s = lc_session_manager_get_or_create(mgr, "room-old");
    g_assert_nonnull(s);
    g_assert_null(lc_session_get_ai_session_id(s));

    g_assert_true(g_file_get_contents(path, &saved, NULL, NULL));
    g_assert_null(strstr(saved, "uuid-old"));
    g_assert_nonnull(strstr(saved, "uuid-fresh"));

    remove_temp_dir(dir);
}

/*
 * A row written before last_activity was stored has no clock.  It
 * loads.  It is not treated as epoch 0, which would expire every old
 * file at once.  created_at in the past is not that clock.
 */
static void
test_session_manager_missing_activity_loads(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *path = NULL;
    LcSession *s;

    dir = create_temp_dir();
    path = g_build_filename(dir, "sessions.yaml", NULL);
    g_assert_true(g_file_set_contents(path,
        "sessions:\n"
        "  room-legacy:\n"
        "    ai_session_id: uuid-legacy\n"
        "    created_at: 1000\n",
        -1, NULL));

    mgr = create_test_manager(10);
    lc_session_manager_set_persist_dir(mgr, dir);
    g_assert_true(lc_session_manager_load_sessions(mgr, &error));
    g_assert_no_error(error);

    s = lc_session_manager_get_or_create(mgr, "room-legacy");
    g_assert_nonnull(s);
    g_assert_cmpstr(lc_session_get_ai_session_id(s), ==, "uuid-legacy");
    g_assert_cmpint(lc_session_get_created_at(s), ==, 1000);

    remove_temp_dir(dir);
}

/*
 * Every saved row is parked on load, however many there are and
 * whatever the limit (libreclaw #2): none comes back live, so none
 * counts against max_sessions.  Each resumes with its own
 * conversation and clock.  Before 0.33.0 the newest max_sessions rows
 * came back live.
 */
static void
test_session_manager_load_parks_every_row(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *path = NULL;
    LcSession *s;

    dir = create_temp_dir();
    path = g_build_filename(dir, "sessions.yaml", NULL);
    g_assert_true(g_file_set_contents(path,
        "sessions:\n"
        "  room-old:\n"
        "    ai_session_id: uuid-old\n"
        "    last_activity: 1000\n"
        "  room-mid:\n"
        "    ai_session_id: uuid-mid\n"
        "    last_activity: 2000\n"
        "  room-new:\n"
        "    ai_session_id: uuid-new\n"
        "    last_activity: 3000\n",
        -1, NULL));

    /* -1: nothing is expired, so this is only about what is live */
    mgr = lc_session_manager_new(1, -1, "sonnet",
                                 "Test system prompt.", "/tmp");
    lc_session_manager_set_persist_dir(mgr, dir);
    g_assert_true(lc_session_manager_load_sessions(mgr, &error));
    g_assert_no_error(error);

    g_assert_cmpuint(lc_session_manager_get_count(mgr), ==, 0);
    g_assert_null(lc_session_manager_get(mgr, "room-new"));
    g_assert_null(lc_session_manager_get(mgr, "room-old"));
    g_assert_null(lc_session_manager_get(mgr, "room-mid"));

    s = lc_session_manager_get_or_create(mgr, "room-new");
    g_assert_cmpstr(lc_session_get_ai_session_id(s), ==, "uuid-new");
    g_assert_cmpint(lc_session_get_last_activity(s), ==, 3000);
    s = lc_session_manager_get_or_create(mgr, "room-old");
    g_assert_cmpstr(lc_session_get_ai_session_id(s), ==, "uuid-old");
    g_assert_cmpint(lc_session_get_last_activity(s), ==, 1000);
    s = lc_session_manager_get_or_create(mgr, "room-mid");
    g_assert_cmpstr(lc_session_get_ai_session_id(s), ==, "uuid-mid");
    g_assert_cmpint(lc_session_get_last_activity(s), ==, 2000);

    remove_temp_dir(dir);
}

/* One SQLite database shared by two managers.  Caller unrefs @db. */
static LcSqliteDatabase *
open_shared_session_db(
    LcSessionManager *mgr1,
    LcSessionManager *mgr2,
    const gchar      *dir
){
    g_autoptr(GError) error = NULL;
    g_autofree gchar *db_path = NULL;
    LcSqliteDatabase *db;

    db_path = g_build_filename(dir, "test.db", NULL);
    db = lc_sqlite_database_new();
    g_assert_true(lc_database_open(LC_DATABASE(db), db_path, &error));
    g_assert_no_error(error);
    lc_session_manager_set_database(mgr1, LC_DATABASE(db));
    if (mgr2 != NULL)
        lc_session_manager_set_database(mgr2, LC_DATABASE(db));
    return db;
}

/*
 * The save worker is paused after it has snapshotted and before it
 * writes.  Closing the snapshotted session on this thread has to win
 * when the worker is released.  No sleep: the pause is the seam.
 * Drains any worker a previous test left in flight first, or that
 * worker would take the one-shot pause.
 */
static void
stale_save_pause_and_close(LcSessionManager *mgr)
{
    LcSession *s;

    lc_session_manager_test_wait_save_worker_idle();
    lc_session_manager_test_pause_save_worker(TRUE);

    s = lc_session_manager_get_or_create(mgr, "room-a");
    g_assert_nonnull(s);
    lc_session_set_ai_session_id(s, "uuid-stale-save");
    g_assert_nonnull(lc_session_manager_get_or_create(mgr, "room-b"));
    g_assert_null(lc_session_manager_get(mgr, "room-a"));

    lc_session_manager_test_wait_save_worker_paused();
    lc_session_manager_archive_session(mgr, "room-a");
    lc_session_manager_test_release_save_worker();
    lc_session_manager_test_wait_save_worker_idle();
    lc_session_manager_test_pause_save_worker(FALSE);
}

/* load_sessions returns active rows only.  room-a must not be among them. */
static void
assert_room_a_inactive(LcDatabase *db)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) rows = NULL;
    guint i;

    rows = lc_database_load_sessions(db, &error);
    g_assert_no_error(error);
    g_assert_nonnull(rows);
    for (i = 0; i < rows->len; i++) {
        LcDbSession *row;

        row = (LcDbSession *)g_ptr_array_index(rows, i);
        g_assert_cmpstr(row->session_key, !=, "room-a");
    }
}

static void
test_session_manager_stale_async_save_does_not_revive_db(void)
{
    g_autoptr(LcSessionManager) mgr1 = create_test_manager(1);
    g_autoptr(LcSessionManager) mgr2 = create_test_manager(1);
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = create_temp_dir();
    LcSqliteDatabase *db;
    LcSession *s;

    db = open_shared_session_db(mgr1, mgr2, dir);
    stale_save_pause_and_close(mgr1);
    assert_room_a_inactive(LC_DATABASE(db));

    g_assert_true(lc_session_manager_load_sessions(mgr2, &error));
    g_assert_no_error(error);
    s = lc_session_manager_get_or_create(mgr2, "room-a");
    g_assert_nonnull(s);
    g_assert_null(lc_session_get_ai_session_id(s));

    g_object_unref(db);
    remove_temp_dir(dir);
}

static void
test_session_manager_stale_async_save_does_not_revive_file(void)
{
    g_autoptr(LcSessionManager) mgr1 = create_test_manager(1);
    g_autoptr(LcSessionManager) mgr2 = create_test_manager(1);
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = create_temp_dir();
    LcSession *s;

    lc_session_manager_set_persist_dir(mgr1, dir);
    lc_session_manager_set_persist_dir(mgr2, dir);
    stale_save_pause_and_close(mgr1);

    g_assert_true(lc_session_manager_load_sessions(mgr2, &error));
    g_assert_no_error(error);
    s = lc_session_manager_get_or_create(mgr2, "room-a");
    g_assert_nonnull(s);
    g_assert_null(lc_session_get_ai_session_id(s));

    remove_temp_dir(dir);
}

/* ---- round 2: connection lock, fallbacks, floor, schema ---- */

typedef struct {
    LcDatabase  *db;
    const gchar *key;
    gint64       generation;
} TombstoneJob;

static gpointer
tombstone_thread(gpointer data)
{
    TombstoneJob      *job = (TombstoneJob *)data;
    g_autoptr(GError)  error = NULL;

    g_assert_true(lc_database_deactivate_session_generation(
        job->db, job->key, job->generation, &error));
    g_assert_no_error(error);
    lc_sqlite_database_test_note_finished_outside();
    return NULL;
}

static gboolean
active_has(LcDatabase *db, const gchar *key, const gchar *ai_id)
{
    g_autoptr(GError)    error = NULL;
    g_autoptr(GPtrArray) rows = NULL;
    guint                i;

    rows = lc_database_load_sessions(db, &error);
    g_assert_no_error(error);
    g_assert_nonnull(rows);
    for (i = 0; i < rows->len; i++) {
        LcDbSession *row;

        row = (LcDbSession *)g_ptr_array_index(rows, i);
        if (g_strcmp0(row->session_key, key) != 0)
            continue;
        if (ai_id != NULL)
            g_assert_cmpstr(row->ai_session_id, ==, ai_id);
        return TRUE;
    }
    return FALSE;
}

static gboolean
archived_has(GPtrArray *rows, const gchar *key, const gchar *ai_id)
{
    guint i;

    g_assert_nonnull(rows);
    for (i = 0; i < rows->len; i++) {
        LcDbArchivedSession *row;

        row = (LcDbArchivedSession *)g_ptr_array_index(rows, i);
        if (g_strcmp0(row->key, key) == 0 &&
            (ai_id == NULL || g_strcmp0(row->ai_session_id, ai_id) == 0))
            return TRUE;
    }
    return FALSE;
}

/*
 * The worker holds the connection mutex inside the archive transaction.
 * Deactivating on this thread would deadlock on that mutex, so the
 * tombstone runs on a side thread.  With the lock it blocks until
 * ROLLBACK, and the tombstone commits after.  Without the lock the
 * tombstone joins the open transaction and the rollback undoes it.
 */
static void
test_tombstone_survives_archive_rollback(void)
{
    g_autoptr(LcSessionManager) mgr = create_test_manager(10);
    g_autoptr(GError)           error = NULL;
    g_autofree gchar           *dir = create_temp_dir();
    LcSqliteDatabase           *db;
    LcSession                  *s;
    TombstoneJob                job;
    GThread                    *thread;
    gint                        overlap;

    lc_sqlite_database_test_reset_overlap();
    db = open_shared_session_db(mgr, NULL, dir);

    s = lc_session_manager_get_or_create(mgr, "room-a");
    g_assert_nonnull(s);
    lc_session_set_ai_session_id(s, "uuid-1");
    g_assert_true(lc_session_manager_save_sessions(mgr, &error));
    g_assert_no_error(error);
    g_assert_true(active_has(LC_DATABASE(db), "room-a", "uuid-1"));

    lc_session_manager_test_wait_save_worker_idle();
    lc_session_manager_test_pause_save_worker(TRUE);
    lc_session_manager_save_sessions_async(mgr, NULL, NULL, NULL);
    lc_session_manager_test_wait_save_worker_paused();

    /* Newer sync save, lock still free.  The worker then takes the rollback path. */
    g_assert_true(lc_session_manager_save_sessions(mgr, &error));
    g_assert_no_error(error);

    lc_sqlite_database_test_pause_archive_txn(TRUE);
    lc_session_manager_test_release_save_worker();
    lc_sqlite_database_test_wait_archive_txn_paused();

    job.db = LC_DATABASE(db);
    job.key = "room-a";
    /*
     * A failed floor read seeds the counter from the wall clock, so a
     * small constant loses the compare and the row stays active.
     */
    job.generation = G_MAXINT64;
    thread = g_thread_new("tombstone", tombstone_thread, &job);
    overlap = lc_sqlite_database_test_wait_overlap();
    g_assert_cmpint(overlap, !=, 0);

    lc_sqlite_database_test_release_archive_txn();
    lc_sqlite_database_test_wait_outside_finished();
    g_thread_join(thread);
    lc_session_manager_test_wait_save_worker_idle();
    lc_session_manager_test_pause_save_worker(FALSE);
    lc_sqlite_database_test_pause_archive_txn(FALSE);

    g_assert_false(active_has(LC_DATABASE(db), "room-a", NULL));

    g_object_unref(db);
    remove_temp_dir(dir);
}

/*
 * Two async saves.  The worker is one queue, so the second save cannot
 * join the first transaction: overlap is not possible, and waiting for
 * it would time out.  The first save is paused before it writes.
 * Archiving then queues the newer archive behind it.  The connection
 * mutex that used to make an overlapped second save safe stays covered
 * by test_tombstone_survives_archive_rollback.
 */
static void
test_overlapping_saves_newer_archive_wins(void)
{
    g_autoptr(LcSessionManager) mgr = create_test_manager(10);
    g_autoptr(GError)           error = NULL;
    g_autoptr(GPtrArray)        archived = NULL;
    g_autofree gchar           *dir = create_temp_dir();
    LcSqliteDatabase           *db;
    LcSession                  *s;

    db = open_shared_session_db(mgr, NULL, dir);

    s = lc_session_manager_get_or_create(mgr, "room-a");
    g_assert_nonnull(s);
    lc_session_set_ai_session_id(s, "uuid-a");

    lc_session_manager_test_wait_save_worker_idle();
    lc_session_manager_test_pause_save_worker(TRUE);
    lc_session_manager_save_sessions_async(mgr, NULL, NULL, NULL);
    lc_session_manager_test_wait_save_worker_paused();

    lc_session_manager_archive_session(mgr, "room-a");
    lc_session_manager_save_sessions_async(mgr, NULL, NULL, NULL);

    lc_session_manager_test_release_save_worker();
    lc_session_manager_test_wait_save_worker_idle();
    lc_session_manager_test_pause_save_worker(FALSE);

    archived = lc_database_load_archived_sessions(LC_DATABASE(db), &error);
    g_assert_no_error(error);
    g_assert_true(archived_has(archived, "room-a", "uuid-a"));

    g_object_unref(db);
    remove_temp_dir(dir);
}

/* Out-of-tree backend: generation vfuncs stay NULL. */
typedef struct _FakeDbLegacy      FakeDbLegacy;
typedef struct _FakeDbLegacyClass FakeDbLegacyClass;

struct _FakeDbLegacy {
    GObject parent_instance;
    gint    save_calls;
    gint    activity_calls;
    gint64  last_activity;
    gint    remove_calls;
    gint    exec_calls;
    gint    archive_calls;
    gchar   last_sql[64];
};

struct _FakeDbLegacyClass {
    GObjectClass parent_class;
};

static void fake_db_legacy_iface_init(LcDatabaseInterface *iface);

G_DEFINE_TYPE_WITH_CODE(FakeDbLegacy, fake_db_legacy, G_TYPE_OBJECT,
                        G_IMPLEMENT_INTERFACE(LC_TYPE_DATABASE,
                                              fake_db_legacy_iface_init))

static void
fake_db_legacy_init(FakeDbLegacy *self)
{
    self->last_sql[0] = '\0';
}

static void
fake_db_legacy_class_init(FakeDbLegacyClass *klass)
{
    (void)klass;
}

static gboolean
fake_legacy_is_open(LcDatabase *base)
{
    (void)base;
    return TRUE;
}

static gboolean
fake_legacy_save(LcDatabase *base, const gchar *session_key,
                 const gchar *ai_session_id, const gchar *sender,
                 const gchar *channel, const gchar *room,
                 const gchar *prompt_preview, gint64 created_at,
                 GError **error)
{
    FakeDbLegacy *self = (FakeDbLegacy *)base;

    (void)session_key;
    (void)ai_session_id;
    (void)sender;
    (void)channel;
    (void)room;
    (void)prompt_preview;
    (void)created_at;
    (void)error;
    self->save_calls++;
    return TRUE;
}

static gboolean
fake_legacy_activity(LcDatabase *base, const gchar *session_key,
                     gint64 last_activity, GError **error)
{
    FakeDbLegacy *self = (FakeDbLegacy *)base;

    (void)session_key;
    (void)error;
    self->activity_calls++;
    self->last_activity = last_activity;
    return TRUE;
}

static gboolean
fake_legacy_remove(LcDatabase *base, const gchar *session_key, GError **error)
{
    FakeDbLegacy *self = (FakeDbLegacy *)base;

    (void)session_key;
    (void)error;
    self->remove_calls++;
    return TRUE;
}

static gboolean
fake_legacy_exec(LcDatabase *base, const gchar *sql, GError **error)
{
    FakeDbLegacy *self = (FakeDbLegacy *)base;

    (void)error;
    self->exec_calls++;
    g_strlcpy(self->last_sql, sql, sizeof(self->last_sql));
    return TRUE;
}

static gboolean
fake_legacy_save_archived(LcDatabase *base, const gchar *key,
                          const gchar *ai_session_id,
                          const gchar *prompt_preview,
                          gint64 created_at, gint64 closed_at,
                          GError **error)
{
    FakeDbLegacy *self = (FakeDbLegacy *)base;

    (void)key;
    (void)ai_session_id;
    (void)prompt_preview;
    (void)created_at;
    (void)closed_at;
    (void)error;
    self->archive_calls++;
    return TRUE;
}

static void
fake_db_legacy_iface_init(LcDatabaseInterface *iface)
{
    iface->is_open = fake_legacy_is_open;
    iface->exec = fake_legacy_exec;
    iface->save_session = fake_legacy_save;
    iface->remove_session = fake_legacy_remove;
    iface->set_session_last_activity = fake_legacy_activity;
    iface->save_archived_session = fake_legacy_save_archived;
}

static void
test_legacy_vfunc_fallback(void)
{
    FakeDbLegacy                *db;
    g_autoptr(LcSessionManager)  mgr = create_test_manager(10);
    g_autoptr(GError)            error = NULL;
    g_autoptr(GPtrArray)         rows = NULL;
    LcDbArchivedSession         *archived;
    LcSession                   *s;
    gint64                       floor = 99;

    db = g_object_new(fake_db_legacy_get_type(), NULL);
    rows = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_db_archived_session_free);

    g_assert_true(lc_database_save_session_generation(
        LC_DATABASE(db), "room-a", "uuid", NULL, NULL, NULL, NULL,
        1, 50, 3, &error));
    g_assert_no_error(error);
    g_assert_cmpint(db->save_calls, ==, 1);
    g_assert_cmpint(db->activity_calls, ==, 1);
    g_assert_cmpint(db->last_activity, ==, 50);

    g_assert_true(lc_database_save_session_generation(
        LC_DATABASE(db), "room-a", "uuid", NULL, NULL, NULL, NULL,
        1, 0, 4, &error));
    g_assert_no_error(error);
    g_assert_cmpint(db->activity_calls, ==, 1);

    g_assert_true(lc_database_deactivate_session_generation(
        LC_DATABASE(db), "room-a", 5, &error));
    g_assert_no_error(error);
    g_assert_cmpint(db->remove_calls, ==, 1);

    archived = lc_db_archived_session_new("room-a", "uuid", NULL, 1, 2);
    g_ptr_array_add(rows, archived);
    g_assert_true(lc_database_replace_archived_generation(
        LC_DATABASE(db), rows, 6, &error));
    g_assert_no_error(error);
    g_assert_cmpint(db->exec_calls, ==, 1);
    g_assert_cmpstr(db->last_sql, ==, "DELETE FROM archived_sessions");
    g_assert_cmpint(db->archive_calls, ==, 1);

    g_assert_true(lc_database_persist_generation_floor(
        LC_DATABASE(db), &floor, &error));
    g_assert_no_error(error);
    g_assert_cmpint(floor, ==, 0);

    lc_session_manager_set_database(mgr, LC_DATABASE(db));
    s = lc_session_manager_get_or_create(mgr, "room-legacy");
    g_assert_nonnull(s);
    lc_session_set_ai_session_id(s, "uuid-legacy");
    g_assert_true(lc_session_manager_save_sessions(mgr, &error));
    g_assert_no_error(error);
    g_assert_cmpint(db->save_calls, >=, 2);
    lc_session_manager_remove(mgr, "room-legacy");
    /* The deactivate is a job on the store worker, not this thread. */
    lc_session_manager_test_wait_save_worker_idle();
    g_assert_cmpint(db->remove_calls, ==, 2);

    g_object_unref(db);
}

typedef struct _FakeDbFloorFail      FakeDbFloorFail;
typedef struct _FakeDbFloorFailClass FakeDbFloorFailClass;

struct _FakeDbFloorFail {
    GObject parent_instance;
    gint64  deactivated_generation;
    gint    floor_calls;
};

struct _FakeDbFloorFailClass {
    GObjectClass parent_class;
};

static void fake_db_floor_fail_iface_init(LcDatabaseInterface *iface);

G_DEFINE_TYPE_WITH_CODE(FakeDbFloorFail, fake_db_floor_fail, G_TYPE_OBJECT,
                        G_IMPLEMENT_INTERFACE(LC_TYPE_DATABASE,
                                              fake_db_floor_fail_iface_init))

static void
fake_db_floor_fail_init(FakeDbFloorFail *self)
{
    self->deactivated_generation = 0;
    self->floor_calls = 0;
}

static void
fake_db_floor_fail_class_init(FakeDbFloorFailClass *klass)
{
    (void)klass;
}

static gboolean
fake_floor_is_open(LcDatabase *base)
{
    (void)base;
    return TRUE;
}

static GPtrArray *
fake_floor_load_sessions(LcDatabase *base, GError **error)
{
    (void)base;
    (void)error;
    return g_ptr_array_new_with_free_func((GDestroyNotify)lc_db_session_free);
}

static GPtrArray *
fake_floor_load_archived(LcDatabase *base, GError **error)
{
    (void)base;
    (void)error;
    return g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_db_archived_session_free);
}

static gboolean
fake_floor_read(LcDatabase *base, gint64 *generation, GError **error)
{
    FakeDbFloorFail *self = (FakeDbFloorFail *)base;

    (void)generation;
    self->floor_calls++;
    g_set_error_literal(error, LC_ERROR, LC_ERROR_CONFIG_IO, "floor failed");
    return FALSE;
}

static gboolean
fake_floor_deactivate(LcDatabase *base, const gchar *session_key,
                      gint64 generation, GError **error)
{
    FakeDbFloorFail *self = (FakeDbFloorFail *)base;

    (void)session_key;
    (void)error;
    self->deactivated_generation = generation;
    return TRUE;
}

static gboolean
fake_floor_save_gen(LcDatabase *base, const gchar *session_key,
                    const gchar *ai_session_id, const gchar *sender,
                    const gchar *channel, const gchar *room,
                    const gchar *prompt_preview, gint64 created_at,
                    gint64 last_activity, gint64 generation,
                    GError **error)
{
    (void)base;
    (void)session_key;
    (void)ai_session_id;
    (void)sender;
    (void)channel;
    (void)room;
    (void)prompt_preview;
    (void)created_at;
    (void)last_activity;
    (void)generation;
    (void)error;
    return TRUE;
}

static gboolean
fake_floor_replace(LcDatabase *base, GPtrArray *rows, gint64 generation,
                   GError **error)
{
    (void)base;
    (void)rows;
    (void)generation;
    (void)error;
    return TRUE;
}

static void
fake_db_floor_fail_iface_init(LcDatabaseInterface *iface)
{
    iface->is_open = fake_floor_is_open;
    iface->load_sessions = fake_floor_load_sessions;
    iface->load_archived_sessions = fake_floor_load_archived;
    iface->persist_generation_floor = fake_floor_read;
    iface->deactivate_session_generation = fake_floor_deactivate;
    iface->save_session_generation = fake_floor_save_gen;
    iface->replace_archived_generation = fake_floor_replace;
}

static void
test_floor_read_failure_stays_monotonic(void)
{
    FakeDbFloorFail             *db;
    g_autoptr(LcSessionManager)  mgr = create_test_manager(10);
    LcSession                   *s;
    gint64                       before;

    db = g_object_new(fake_db_floor_fail_get_type(), NULL);
    lc_session_manager_set_database(mgr, LC_DATABASE(db));
    before = g_get_real_time();

    /*
     * The floor read is the load, on the worker.  It warns once.
     * save and remove bump without another read and without another
     * warning.  An unexpected warning fails the suite.
     */
    g_test_expect_message("LibreClaw", G_LOG_LEVEL_WARNING,
                          "*Could not read the persist generation*");
    g_assert_true(lc_session_manager_load_sessions(mgr, NULL));
    g_test_assert_expected_messages();
    g_assert_cmpint(db->floor_calls, ==, 1);

    s = lc_session_manager_get_or_create(mgr, "room-a");
    g_assert_nonnull(s);
    lc_session_set_ai_session_id(s, "uuid-a");
    g_assert_true(lc_session_manager_save_sessions(mgr, NULL));

    lc_session_manager_remove(mgr, "room-a");
    lc_session_manager_test_wait_save_worker_idle();

    g_assert_cmpint(db->floor_calls, ==, 1);
    g_assert_true(db->deactivated_generation > before);

    g_object_unref(db);
}

static void
test_old_schema_save_and_deactivate(void)
{
    sqlite3              *raw = NULL;
    gchar                *errmsg = NULL;
    g_autofree gchar     *dir = create_temp_dir();
    g_autofree gchar     *path = NULL;
    g_autoptr(GError)     error = NULL;
    LcSqliteDatabase     *db;
    gint                  rc;

    path = g_build_filename(dir, "test.db", NULL);
    rc = sqlite3_open(path, &raw);
    g_assert_cmpint(rc, ==, SQLITE_OK);
    rc = sqlite3_exec(raw,
        "CREATE TABLE sessions ("
        " session_key TEXT PRIMARY KEY,"
        " ai_session_id TEXT,"
        " sender TEXT,"
        " channel TEXT,"
        " room TEXT,"
        " prompt_preview TEXT,"
        " created_at INTEGER,"
        " active INTEGER NOT NULL DEFAULT 1)",
        NULL, NULL, &errmsg);
    g_assert_cmpint(rc, ==, SQLITE_OK);
    g_assert_null(errmsg);
    sqlite3_close(raw);

    db = lc_sqlite_database_new();
    g_assert_true(lc_database_open(LC_DATABASE(db), path, &error));
    g_assert_no_error(error);

    g_assert_true(lc_database_save_session_generation(
        LC_DATABASE(db), "room-a", "uuid-1", NULL, NULL, NULL, NULL,
        1, 0, 1, &error));
    g_assert_no_error(error);
    g_assert_true(active_has(LC_DATABASE(db), "room-a", "uuid-1"));

    g_assert_true(lc_database_deactivate_session_generation(
        LC_DATABASE(db), "room-a", 2, &error));
    g_assert_no_error(error);
    g_assert_false(active_has(LC_DATABASE(db), "room-a", NULL));

    g_assert_true(lc_database_save_session_generation(
        LC_DATABASE(db), "room-a", "uuid-1", NULL, NULL, NULL, NULL,
        1, 0, 1, &error));
    g_assert_no_error(error);
    g_assert_false(active_has(LC_DATABASE(db), "room-a", NULL));

    g_assert_true(lc_database_save_session_generation(
        LC_DATABASE(db), "room-a", "uuid-3", NULL, NULL, NULL, NULL,
        1, 0, 3, &error));
    g_assert_no_error(error);
    g_assert_true(active_has(LC_DATABASE(db), "room-a", "uuid-3"));

    g_object_unref(db);
    remove_temp_dir(dir);
}

static void
test_older_archive_does_not_replace_newer(void)
{
    g_autoptr(LcSessionManager) mgr = create_test_manager(10);
    g_autoptr(GError)           error = NULL;
    g_autoptr(GPtrArray)        archived = NULL;
    g_autofree gchar           *dir = create_temp_dir();
    LcSqliteDatabase           *db;
    LcSession                  *s;

    db = open_shared_session_db(mgr, NULL, dir);
    s = lc_session_manager_get_or_create(mgr, "room-a");
    g_assert_nonnull(s);
    lc_session_set_ai_session_id(s, "uuid-old");
    lc_session_manager_archive_session(mgr, "room-a");
    g_assert_true(lc_session_manager_save_sessions(mgr, &error));
    g_assert_no_error(error);

    s = lc_session_manager_get_or_create(mgr, "room-a");
    g_assert_nonnull(s);
    lc_session_set_ai_session_id(s, "uuid-new");

    lc_session_manager_test_wait_save_worker_idle();
    lc_session_manager_test_pause_save_worker(TRUE);
    lc_session_manager_save_sessions_async(mgr, NULL, NULL, NULL);
    lc_session_manager_test_wait_save_worker_paused();

    lc_session_manager_archive_session(mgr, "room-a");
    g_assert_true(lc_session_manager_save_sessions(mgr, &error));
    g_assert_no_error(error);

    lc_session_manager_test_release_save_worker();
    lc_session_manager_test_wait_save_worker_idle();
    lc_session_manager_test_pause_save_worker(FALSE);

    archived = lc_database_load_archived_sessions(LC_DATABASE(db), &error);
    g_assert_no_error(error);
    g_assert_true(archived_has(archived, "room-a", "uuid-new"));

    g_object_unref(db);
    remove_temp_dir(dir);
}

static void
test_tombstone_for_missing_row(void)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = create_temp_dir();
    g_autofree gchar *path = NULL;
    LcSqliteDatabase *db;

    path = g_build_filename(dir, "test.db", NULL);
    db = lc_sqlite_database_new();
    g_assert_true(lc_database_open(LC_DATABASE(db), path, &error));
    g_assert_no_error(error);

    g_assert_true(lc_database_deactivate_session_generation(
        LC_DATABASE(db), "ghost", 5, &error));
    g_assert_no_error(error);
    g_assert_true(lc_database_save_session_generation(
        LC_DATABASE(db), "ghost", "uuid-old", NULL, NULL, NULL, NULL,
        1, 0, 3, &error));
    g_assert_no_error(error);
    g_assert_false(active_has(LC_DATABASE(db), "ghost", NULL));

    g_assert_true(lc_database_save_session_generation(
        LC_DATABASE(db), "ghost", "uuid-new", NULL, NULL, NULL, NULL,
        1, 0, 6, &error));
    g_assert_no_error(error);
    g_assert_true(active_has(LC_DATABASE(db), "ghost", "uuid-new"));

    g_object_unref(db);
    remove_temp_dir(dir);
}

static void
test_paused_snapshot_does_not_create_tombstoned_key(void)
{
    g_autoptr(LcSessionManager) mgr = create_test_manager(10);
    g_autofree gchar           *dir = create_temp_dir();
    LcSqliteDatabase           *db;
    LcSession                  *s;

    db = open_shared_session_db(mgr, NULL, dir);
    lc_session_manager_test_wait_save_worker_idle();
    lc_session_manager_test_pause_save_worker(TRUE);

    s = lc_session_manager_get_or_create(mgr, "room-ghost");
    g_assert_nonnull(s);
    lc_session_set_ai_session_id(s, "uuid-ghost");
    lc_session_manager_save_sessions_async(mgr, NULL, NULL, NULL);
    lc_session_manager_test_wait_save_worker_paused();

    lc_session_manager_remove(mgr, "room-ghost");
    lc_session_manager_test_release_save_worker();
    lc_session_manager_test_wait_save_worker_idle();
    lc_session_manager_test_pause_save_worker(FALSE);

    g_assert_false(active_has(LC_DATABASE(db), "room-ghost", NULL));

    g_object_unref(db);
    remove_temp_dir(dir);
}

static void
test_restart_newer_save_wins(void)
{
    g_autoptr(LcSessionManager) mgr1 = create_test_manager(10);
    g_autoptr(LcSessionManager) mgr2 = create_test_manager(10);
    g_autoptr(LcSessionManager) mgr3 = create_test_manager(10);
    g_autoptr(GError)           error = NULL;
    g_autofree gchar           *dir = create_temp_dir();
    LcSqliteDatabase           *db;
    LcSession                  *s;

    db = open_shared_session_db(mgr1, NULL, dir);
    s = lc_session_manager_get_or_create(mgr1, "room-a");
    g_assert_nonnull(s);
    lc_session_set_ai_session_id(s, "uuid-1");
    g_assert_true(lc_session_manager_save_sessions(mgr1, &error));
    g_assert_no_error(error);
    g_clear_object(&mgr1);

    lc_session_manager_set_database(mgr2, LC_DATABASE(db));
    s = lc_session_manager_get_or_create(mgr2, "room-a");
    g_assert_nonnull(s);
    lc_session_set_ai_session_id(s, "uuid-2");
    g_assert_true(lc_session_manager_save_sessions(mgr2, &error));
    g_assert_no_error(error);

    lc_session_manager_set_database(mgr3, LC_DATABASE(db));
    g_assert_true(lc_session_manager_load_sessions(mgr3, &error));
    g_assert_no_error(error);
    s = lc_session_manager_get_or_create(mgr3, "room-a");
    g_assert_nonnull(s);
    g_assert_cmpstr(lc_session_get_ai_session_id(s), ==, "uuid-2");

    g_object_unref(db);
    remove_temp_dir(dir);
}


/*
 * Removing a session deactivates its row.  The next load does not
 * bring the conversation back.  No second save: the remove itself
 * has to stick.
 */
static void
test_session_manager_removed_not_reloaded_db(void)
{
    g_autoptr(LcSessionManager) mgr1 = create_test_manager(10);
    g_autoptr(LcSessionManager) mgr2 = create_test_manager(10);
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = create_temp_dir();
    LcSqliteDatabase *db;
    LcSession *s;

    db = open_shared_session_db(mgr1, mgr2, dir);

    s = lc_session_manager_get_or_create(mgr1, "room-a");
    lc_session_set_ai_session_id(s, "uuid-removed-db");
    g_assert_true(lc_session_manager_save_sessions(mgr1, &error));
    g_assert_no_error(error);

    lc_session_manager_remove(mgr1, "room-a");

    g_assert_true(lc_session_manager_load_sessions(mgr2, &error));
    g_assert_no_error(error);
    s = lc_session_manager_get_or_create(mgr2, "room-a");
    g_assert_nonnull(s);
    g_assert_null(lc_session_get_ai_session_id(s));

    g_object_unref(db);
    remove_temp_dir(dir);
}

/*
 * Closing a session (live, or parked) archives it and deactivates
 * the row.  A reload starts fresh instead of resuming it.
 */
static void
test_session_manager_closed_not_reloaded_db(void)
{
    g_autoptr(LcSessionManager) mgr1 = create_test_manager(1);
    g_autoptr(LcSessionManager) mgr2 = create_test_manager(1);
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = create_temp_dir();
    LcSqliteDatabase *db;
    LcSession *s;

    db = open_shared_session_db(mgr1, mgr2, dir);

    s = lc_session_manager_get_or_create(mgr1, "room-a");
    lc_session_set_ai_session_id(s, "uuid-closed-db");
    g_assert_nonnull(lc_session_manager_get_or_create(mgr1, "room-b"));
    lc_session_set_ai_session_id(
        lc_session_manager_get(mgr1, "room-b"), "uuid-live-db");
    g_assert_true(lc_session_manager_save_sessions(mgr1, &error));
    g_assert_no_error(error);

    lc_session_manager_archive_session(mgr1, "room-a");

    g_assert_true(lc_session_manager_load_sessions(mgr2, &error));
    g_assert_no_error(error);
    s = lc_session_manager_get_or_create(mgr2, "room-a");
    g_assert_nonnull(s);
    g_assert_null(lc_session_get_ai_session_id(s));

    g_object_unref(db);
    remove_temp_dir(dir);
}

/*
 * File mode rewrites sessions.yaml when a session is removed or
 * closed.  A reload without a separate save does not bring it back.
 */
static void
test_session_manager_removed_not_reloaded_file(void)
{
    g_autoptr(LcSessionManager) mgr1 = create_test_manager(10);
    g_autoptr(LcSessionManager) mgr2 = create_test_manager(10);
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = create_temp_dir();
    LcSession *s;

    lc_session_manager_set_persist_dir(mgr1, dir);
    lc_session_manager_set_persist_dir(mgr2, dir);

    s = lc_session_manager_get_or_create(mgr1, "room-a");
    lc_session_set_ai_session_id(s, "uuid-removed-file");
    g_assert_true(lc_session_manager_save_sessions(mgr1, &error));
    g_assert_no_error(error);

    lc_session_manager_remove(mgr1, "room-a");

    g_assert_true(lc_session_manager_load_sessions(mgr2, &error));
    g_assert_no_error(error);
    s = lc_session_manager_get_or_create(mgr2, "room-a");
    g_assert_nonnull(s);
    g_assert_null(lc_session_get_ai_session_id(s));

    remove_temp_dir(dir);
}

static void
test_session_manager_closed_not_reloaded_file(void)
{
    g_autoptr(LcSessionManager) mgr1 = create_test_manager(10);
    g_autoptr(LcSessionManager) mgr2 = create_test_manager(10);
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = create_temp_dir();
    LcSession *s;

    lc_session_manager_set_persist_dir(mgr1, dir);
    lc_session_manager_set_persist_dir(mgr2, dir);

    s = lc_session_manager_get_or_create(mgr1, "room-a");
    lc_session_set_ai_session_id(s, "uuid-closed-file");
    g_assert_true(lc_session_manager_save_sessions(mgr1, &error));
    g_assert_no_error(error);

    lc_session_manager_archive_session(mgr1, "room-a");

    g_assert_true(lc_session_manager_load_sessions(mgr2, &error));
    g_assert_no_error(error);
    s = lc_session_manager_get_or_create(mgr2, "room-a");
    g_assert_nonnull(s);
    g_assert_null(lc_session_get_ai_session_id(s));

    remove_temp_dir(dir);
}

/*
 * Reaping a parked session deactivates its database row.  The next
 * load does not resume it.  timeout 0 is a zero-length timeout, the
 * same one the in-memory expire test uses; -1 is what disables it.
 */
static void
test_session_manager_reaped_parked_not_reloaded_db(void)
{
    g_autoptr(LcSessionManager) mgr1 = create_test_manager(1);
    g_autoptr(LcSessionManager) mgr2 = create_test_manager(1);
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = create_temp_dir();
    LcSqliteDatabase *db;
    LcSession *s;

    db = open_shared_session_db(mgr1, mgr2, dir);

    s = lc_session_manager_get_or_create(mgr1, "room-a");
    lc_session_set_ai_session_id(s, "uuid-reaped-db");
    g_assert_nonnull(lc_session_manager_get_or_create(mgr1, "room-b"));
    g_assert_true(lc_session_manager_save_sessions(mgr1, &error));
    g_assert_no_error(error);

    lc_session_manager_set_timeout_minutes(mgr1, 0);
    g_usleep(1100 * 1000);
    lc_session_manager_reap_expired(mgr1);

    g_assert_true(lc_session_manager_load_sessions(mgr2, &error));
    g_assert_no_error(error);
    s = lc_session_manager_get_or_create(mgr2, "room-a");
    g_assert_nonnull(s);
    g_assert_null(lc_session_get_ai_session_id(s));

    g_object_unref(db);
    remove_temp_dir(dir);
}

/*
 * A database row with no last_activity (the column is null, as every
 * row written before it existed) loads.  It is not expired.
 */
static void
test_session_manager_db_null_activity_loads(void)
{
    g_autoptr(LcSessionManager) mgr = create_test_manager(10);
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = create_temp_dir();
    LcSqliteDatabase *db;
    LcSession *s;

    db = open_shared_session_db(mgr, NULL, dir);
    g_assert_true(lc_database_save_session(LC_DATABASE(db),
        "room-legacy", "uuid-db-legacy", NULL, NULL, NULL, NULL,
        1000, &error));
    g_assert_no_error(error);

    g_assert_true(lc_session_manager_load_sessions(mgr, &error));
    g_assert_no_error(error);
    s = lc_session_manager_get_or_create(mgr, "room-legacy");
    g_assert_nonnull(s);
    g_assert_cmpstr(lc_session_get_ai_session_id(s), ==, "uuid-db-legacy");

    g_object_unref(db);
    remove_temp_dir(dir);
}

/*
 * The clock on the session is what the database stores.  With more
 * saved rows than max_sessions, the newest comes back live and keeps
 * that clock.  An older one stays parked and resumes with its own.
 */
static void
test_session_manager_db_parks_every_row(void)
{
    g_autoptr(LcSessionManager) mgr1 = NULL;
    g_autoptr(LcSessionManager) mgr2 = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = create_temp_dir();
    LcSqliteDatabase *db;
    LcSession *s;

    mgr1 = lc_session_manager_new(10, -1, "sonnet",
                                  "Test system prompt.", "/tmp");
    mgr2 = lc_session_manager_new(1, -1, "sonnet",
                                  "Test system prompt.", "/tmp");
    db = open_shared_session_db(mgr1, mgr2, dir);

    s = lc_session_manager_get_or_create(mgr1, "room-old");
    lc_session_set_ai_session_id(s, "uuid-old");
    lc_session_set_last_activity(s, 1000);
    s = lc_session_manager_get_or_create(mgr1, "room-mid");
    lc_session_set_ai_session_id(s, "uuid-mid");
    lc_session_set_last_activity(s, 2000);
    s = lc_session_manager_get_or_create(mgr1, "room-new");
    lc_session_set_ai_session_id(s, "uuid-new");
    lc_session_set_last_activity(s, 3000);

    g_assert_true(lc_session_manager_save_sessions(mgr1, &error));
    g_assert_no_error(error);

    g_assert_true(lc_session_manager_load_sessions(mgr2, &error));
    g_assert_no_error(error);

    g_assert_cmpuint(lc_session_manager_get_count(mgr2), ==, 0);
    g_assert_null(lc_session_manager_get(mgr2, "room-new"));
    g_assert_null(lc_session_manager_get(mgr2, "room-old"));

    s = lc_session_manager_get_or_create(mgr2, "room-new");
    g_assert_cmpstr(lc_session_get_ai_session_id(s), ==, "uuid-new");
    g_assert_cmpint(lc_session_get_last_activity(s), ==, 3000);

    s = lc_session_manager_get_or_create(mgr2, "room-old");
    g_assert_cmpstr(lc_session_get_ai_session_id(s), ==, "uuid-old");
    g_assert_cmpint(lc_session_get_last_activity(s), ==, 1000);

    g_object_unref(db);
    remove_temp_dir(dir);
}

/*
 * A parked session's clock is written by save.  Idle past the timeout,
 * a reload drops it.  Omitting the clock on save would load it as now
 * and keep it.
 */
static void
test_session_manager_saved_parked_activity_dropped(void)
{
    g_autoptr(LcSessionManager) mgr1 = create_test_manager(1);
    g_autoptr(LcSessionManager) mgr2 = create_test_manager(10);
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = create_temp_dir();
    LcSession *s;

    lc_session_manager_set_persist_dir(mgr1, dir);
    lc_session_manager_set_persist_dir(mgr2, dir);

    s = lc_session_manager_get_or_create(mgr1, "room-old");
    lc_session_set_ai_session_id(s, "uuid-written-old");
    lc_session_set_last_activity(s, 1000);
    s = lc_session_manager_get_or_create(mgr1, "room-live");
    lc_session_set_ai_session_id(s, "uuid-written-live");

    g_assert_true(lc_session_manager_save_sessions(mgr1, &error));
    g_assert_no_error(error);

    g_assert_true(lc_session_manager_load_sessions(mgr2, &error));
    g_assert_no_error(error);

    s = lc_session_manager_get_or_create(mgr2, "room-live");
    g_assert_nonnull(s);
    g_assert_cmpstr(lc_session_get_ai_session_id(s), ==, "uuid-written-live");

    s = lc_session_manager_get_or_create(mgr2, "room-old");
    g_assert_nonnull(s);
    g_assert_null(lc_session_get_ai_session_id(s));

    remove_temp_dir(dir);
}

/*
 * After the load: nothing is live, the newest two rows are parked, the
 * oldest is gone from storage.  Resuming proves which were parked.  Do
 * that after the storage check: a resume rewrites the file.
 */
static void
assert_load_park_cap_kept_newer(LcSessionManager *mgr)
{
    LcSession *s;

    g_assert_cmpuint(lc_session_manager_get_count(mgr), ==, 0);
    s = lc_session_manager_get_or_create(mgr, "room-new");
    g_assert_nonnull(s);
    g_assert_cmpstr(lc_session_get_ai_session_id(s), ==, "uuid-cap-new");

    s = lc_session_manager_get_or_create(mgr, "room-mid");
    g_assert_nonnull(s);
    g_assert_cmpstr(lc_session_get_ai_session_id(s), ==, "uuid-cap-mid");

    s = lc_session_manager_get_or_create(mgr, "room-old");
    g_assert_nonnull(s);
    g_assert_null(lc_session_get_ai_session_id(s));
}

/*
 * max_sessions 1 and max_parked 2.  Three clocks, all inside the
 * timeout: now-30s, now-20s, now-10s.  Every row is parked on load and
 * the cap forgets the lowest park_seq.  Parking newest-first would
 * give that seq to the newest row and keep the quietest one; oldest
 * first forgets the quietest.
 */
static void
test_session_manager_load_park_cap_keeps_newer_file(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *path = NULL;
    g_autofree gchar *body = NULL;
    g_autofree gchar *saved = NULL;
    gint64 now;

    now = g_get_real_time() / G_USEC_PER_SEC;
    dir = create_temp_dir();
    path = g_build_filename(dir, "sessions.yaml", NULL);
    body = g_strdup_printf(
        "sessions:\n"
        "  room-old:\n"
        "    ai_session_id: uuid-cap-old\n"
        "    last_activity: %" G_GINT64_FORMAT "\n"
        "  room-mid:\n"
        "    ai_session_id: uuid-cap-mid\n"
        "    last_activity: %" G_GINT64_FORMAT "\n"
        "  room-new:\n"
        "    ai_session_id: uuid-cap-new\n"
        "    last_activity: %" G_GINT64_FORMAT "\n",
        now - 30, now - 20, now - 10);
    g_assert_true(g_file_set_contents(path, body, -1, NULL));

    mgr = create_test_manager(1);
    /* Before persist_dir: the setter rewrites the file when one is set. */
    lc_session_manager_set_max_parked(mgr, 2);
    lc_session_manager_set_persist_dir(mgr, dir);
    g_assert_true(lc_session_manager_load_sessions(mgr, &error));
    g_assert_no_error(error);

    g_assert_true(g_file_get_contents(path, &saved, NULL, NULL));
    g_assert_nonnull(strstr(saved, "uuid-cap-new"));
    g_assert_nonnull(strstr(saved, "uuid-cap-mid"));
    g_assert_null(strstr(saved, "uuid-cap-old"));

    assert_load_park_cap_kept_newer(mgr);
    remove_temp_dir(dir);
}

static void
test_session_manager_load_park_cap_keeps_newer_db(void)
{
    g_autoptr(LcSessionManager) mgr1 = create_test_manager(10);
    g_autoptr(LcSessionManager) mgr2 = create_test_manager(1);
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = create_temp_dir();
    g_autoptr(GPtrArray) rows = NULL;
    LcSqliteDatabase *db;
    LcSession *s;
    gboolean saw_old = FALSE;
    gboolean saw_mid = FALSE;
    gboolean saw_new = FALSE;
    guint i;
    gint64 now;

    now = g_get_real_time() / G_USEC_PER_SEC;
    lc_session_manager_set_max_parked(mgr2, 2);
    db = open_shared_session_db(mgr1, mgr2, dir);

    s = lc_session_manager_get_or_create(mgr1, "room-old");
    lc_session_set_ai_session_id(s, "uuid-cap-old");
    lc_session_set_last_activity(s, now - 30);
    s = lc_session_manager_get_or_create(mgr1, "room-mid");
    lc_session_set_ai_session_id(s, "uuid-cap-mid");
    lc_session_set_last_activity(s, now - 20);
    s = lc_session_manager_get_or_create(mgr1, "room-new");
    lc_session_set_ai_session_id(s, "uuid-cap-new");
    lc_session_set_last_activity(s, now - 10);

    g_assert_true(lc_session_manager_save_sessions(mgr1, &error));
    g_assert_no_error(error);

    g_assert_true(lc_session_manager_load_sessions(mgr2, &error));
    g_assert_no_error(error);

    rows = lc_database_load_sessions(LC_DATABASE(db), &error);
    g_assert_no_error(error);
    g_assert_nonnull(rows);
    for (i = 0; i < rows->len; i++) {
        LcDbSession *row = (LcDbSession *)g_ptr_array_index(rows, i);

        if (g_strcmp0(row->session_key, "room-old") == 0)
            saw_old = TRUE;
        if (g_strcmp0(row->session_key, "room-mid") == 0)
            saw_mid = TRUE;
        if (g_strcmp0(row->session_key, "room-new") == 0)
            saw_new = TRUE;
    }
    g_assert_true(saw_new);
    g_assert_true(saw_mid);
    g_assert_false(saw_old);

    assert_load_park_cap_kept_newer(mgr2);
    g_object_unref(db);
    remove_temp_dir(dir);
}

/*
 * max_sessions 1, max_parked unlimited.  room-new and room-mid are
 * inside the timeout and are parked.  room-stale is older than both
 * and already idle past timeout_minutes.  It must not be parked, and
 * storage must drop it.  Check storage before get_or_create: a resume
 * rewrites the file.
 *
 * Three rows, so an expired row sits behind two live-eligible ones:
 * the expiry pass has to reach every row, not only the first few.
 */
static void
assert_overflow_expired_dropped(LcSessionManager *mgr)
{
    LcSession *s;

    g_assert_cmpuint(lc_session_manager_get_count(mgr), ==, 0);
    s = lc_session_manager_get_or_create(mgr, "room-new");
    g_assert_nonnull(s);
    g_assert_cmpstr(lc_session_get_ai_session_id(s), ==, "uuid-new");

    s = lc_session_manager_get_or_create(mgr, "room-mid");
    g_assert_nonnull(s);
    g_assert_cmpstr(lc_session_get_ai_session_id(s), ==, "uuid-mid");

    s = lc_session_manager_get_or_create(mgr, "room-stale");
    g_assert_nonnull(s);
    g_assert_null(lc_session_get_ai_session_id(s));
}

static void
test_session_manager_load_overflow_expired_file(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *path = NULL;
    g_autofree gchar *body = NULL;
    g_autofree gchar *saved = NULL;
    gint64 now;

    now = g_get_real_time() / G_USEC_PER_SEC;
    dir = create_temp_dir();
    path = g_build_filename(dir, "sessions.yaml", NULL);
    body = g_strdup_printf(
        "sessions:\n"
        "  room-new:\n"
        "    ai_session_id: uuid-new\n"
        "    last_activity: %" G_GINT64_FORMAT "\n"
        "  room-mid:\n"
        "    ai_session_id: uuid-mid\n"
        "    last_activity: %" G_GINT64_FORMAT "\n"
        "  room-stale:\n"
        "    ai_session_id: uuid-stale\n"
        "    last_activity: %" G_GINT64_FORMAT "\n",
        now - 10, now - 20, now - 2 * 3600);
    g_assert_true(g_file_set_contents(path, body, -1, NULL));

    mgr = create_test_manager(1);
    /* Before persist_dir: the setter rewrites the file when one is set. */
    lc_session_manager_set_max_parked(mgr, 0);
    lc_session_manager_set_persist_dir(mgr, dir);
    g_assert_true(lc_session_manager_load_sessions(mgr, &error));
    g_assert_no_error(error);

    g_assert_true(g_file_get_contents(path, &saved, NULL, NULL));
    g_assert_nonnull(strstr(saved, "uuid-new"));
    g_assert_nonnull(strstr(saved, "uuid-mid"));
    g_assert_null(strstr(saved, "uuid-stale"));

    assert_overflow_expired_dropped(mgr);
    remove_temp_dir(dir);
}

static void
test_session_manager_load_overflow_expired_db(void)
{
    g_autoptr(LcSessionManager) mgr1 = create_test_manager(10);
    g_autoptr(LcSessionManager) mgr2 = create_test_manager(1);
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = create_temp_dir();
    g_autoptr(GPtrArray) rows = NULL;
    LcSqliteDatabase *db;
    LcSession *s;
    gboolean saw_stale = FALSE;
    gboolean saw_mid = FALSE;
    gboolean saw_new = FALSE;
    guint i;
    gint64 now;

    now = g_get_real_time() / G_USEC_PER_SEC;
    lc_session_manager_set_max_parked(mgr2, 0);
    db = open_shared_session_db(mgr1, mgr2, dir);

    s = lc_session_manager_get_or_create(mgr1, "room-new");
    lc_session_set_ai_session_id(s, "uuid-new");
    lc_session_set_last_activity(s, now - 10);
    s = lc_session_manager_get_or_create(mgr1, "room-mid");
    lc_session_set_ai_session_id(s, "uuid-mid");
    lc_session_set_last_activity(s, now - 20);
    s = lc_session_manager_get_or_create(mgr1, "room-stale");
    lc_session_set_ai_session_id(s, "uuid-stale");
    lc_session_set_last_activity(s, now - 2 * 3600);

    g_assert_true(lc_session_manager_save_sessions(mgr1, &error));
    g_assert_no_error(error);

    g_assert_true(lc_session_manager_load_sessions(mgr2, &error));
    g_assert_no_error(error);

    rows = lc_database_load_sessions(LC_DATABASE(db), &error);
    g_assert_no_error(error);
    g_assert_nonnull(rows);
    for (i = 0; i < rows->len; i++) {
        LcDbSession *row = (LcDbSession *)g_ptr_array_index(rows, i);

        if (g_strcmp0(row->session_key, "room-stale") == 0)
            saw_stale = TRUE;
        if (g_strcmp0(row->session_key, "room-mid") == 0)
            saw_mid = TRUE;
        if (g_strcmp0(row->session_key, "room-new") == 0)
            saw_new = TRUE;
    }
    g_assert_true(saw_new);
    g_assert_true(saw_mid);
    g_assert_false(saw_stale);

    assert_overflow_expired_dropped(mgr2);
    g_object_unref(db);
    remove_temp_dir(dir);
}


/* ========================================================================= */
/* The session cap (libreclaw #2)                                            */
/* ========================================================================= */

/*
 * A restart does not fill the cap with yesterday's idle conversations.
 * Two rooms are saved by a manager with room for two; a second manager,
 * also with room for two, loads them.  Neither is live: both are
 * parked, so two new rooms get sessions without parking anything, and
 * a saved room's next message resumes its conversation.
 */
static void
test_session_manager_cap_restart_idle_not_counted(void)
{
    g_autoptr(LcSessionManager) mgr1 = NULL;
    g_autoptr(LcSessionManager) mgr2 = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = create_temp_dir();
    LcSqliteDatabase *db;
    LcSession *s;

    mgr1 = lc_session_manager_new(2, -1, "sonnet",
                                  "Test system prompt.", "/tmp");
    mgr2 = lc_session_manager_new(2, -1, "sonnet",
                                  "Test system prompt.", "/tmp");
    db = open_shared_session_db(mgr1, mgr2, dir);

    s = lc_session_manager_get_or_create(mgr1, "room-a");
    lc_session_set_ai_session_id(s, "uuid-a");
    lc_session_set_last_activity(s, 1000);
    s = lc_session_manager_get_or_create(mgr1, "room-b");
    lc_session_set_ai_session_id(s, "uuid-b");
    lc_session_set_last_activity(s, 2000);
    g_assert_true(lc_session_manager_save_sessions(mgr1, &error));
    g_assert_no_error(error);

    g_assert_true(lc_session_manager_load_sessions(mgr2, &error));
    g_assert_no_error(error);

    /* Nothing restored is live, so nothing counts against the cap */
    g_assert_cmpuint(lc_session_manager_get_count(mgr2), ==, 0);
    g_assert_null(lc_session_manager_get(mgr2, "room-a"));
    g_assert_null(lc_session_manager_get(mgr2, "room-b"));

    /* Two new rooms fit beside them */
    g_assert_nonnull(lc_session_manager_get_or_create(mgr2, "room-c"));
    g_assert_nonnull(lc_session_manager_get_or_create(mgr2, "room-d"));
    g_assert_cmpuint(lc_session_manager_get_count(mgr2), ==, 2);

    /* And a saved room comes back with its conversation */
    s = lc_session_manager_get_or_create(mgr2, "room-b");
    g_assert_nonnull(s);
    g_assert_cmpstr(lc_session_get_ai_session_id(s), ==, "uuid-b");
    g_assert_cmpint(lc_session_get_last_activity(s), ==, 2000);

    lc_session_manager_test_wait_save_worker_idle();
    g_object_unref(db);
    remove_temp_dir(dir);
}

/* The same through sessions.yaml */
static void
test_session_manager_cap_restart_idle_not_counted_file(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = create_temp_dir();
    g_autofree gchar *path = g_build_filename(dir, "sessions.yaml", NULL);
    LcSession *s;

    g_assert_true(g_file_set_contents(path,
        "sessions:\n"
        "  room-a:\n"
        "    ai_session_id: uuid-a\n"
        "    last_activity: 1000\n"
        "  room-b:\n"
        "    ai_session_id: uuid-b\n"
        "    last_activity: 2000\n",
        -1, NULL));

    mgr = lc_session_manager_new(2, -1, "sonnet",
                                 "Test system prompt.", "/tmp");
    lc_session_manager_set_persist_dir(mgr, dir);
    g_assert_true(lc_session_manager_load_sessions(mgr, &error));
    g_assert_no_error(error);

    g_assert_cmpuint(lc_session_manager_get_count(mgr), ==, 0);
    g_assert_nonnull(lc_session_manager_get_or_create(mgr, "room-c"));
    g_assert_nonnull(lc_session_manager_get_or_create(mgr, "room-d"));
    g_assert_cmpuint(lc_session_manager_get_count(mgr), ==, 2);

    s = lc_session_manager_get_or_create(mgr, "room-a");
    g_assert_cmpstr(lc_session_get_ai_session_id(s), ==, "uuid-a");

    lc_session_manager_test_wait_save_worker_idle();
    remove_temp_dir(dir);
}

/*
 * Cap 2, three conversations, the first two idle.  The third gets a
 * session; the least recently used of the two is parked, its row is
 * written by the save worker, and a restarted manager resumes it with
 * its conversation.
 */
static void
test_session_manager_cap_lru_evicted_persisted_resumes(void)
{
    g_autoptr(LcSessionManager) mgr1 = NULL;
    g_autoptr(LcSessionManager) mgr2 = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = create_temp_dir();
    LcSqliteDatabase *db;
    LcSession *s;

    mgr1 = lc_session_manager_new(2, -1, "sonnet",
                                  "Test system prompt.", "/tmp");
    mgr2 = lc_session_manager_new(2, -1, "sonnet",
                                  "Test system prompt.", "/tmp");
    db = open_shared_session_db(mgr1, mgr2, dir);

    s = lc_session_manager_get_or_create(mgr1, "room-a");
    lc_session_set_ai_session_id(s, "uuid-a");
    lc_session_set_sender(s, "@alice:example.com");
    lc_session_set_room(s, "!a:example.com");
    s = lc_session_manager_get_or_create(mgr1, "room-b");
    lc_session_set_ai_session_id(s, "uuid-b");

    /* room-a used again, so room-b is the least recently used */
    g_assert_nonnull(lc_session_manager_get_or_create(mgr1, "room-a"));

    s = lc_session_manager_get_or_create(mgr1, "room-c");
    g_assert_nonnull(s);
    g_assert_cmpuint(lc_session_manager_get_count(mgr1), ==, 2);
    g_assert_nonnull(lc_session_manager_get(mgr1, "room-a"));
    g_assert_null(lc_session_manager_get(mgr1, "room-b"));

    /* The park reached storage, from the worker */
    lc_session_manager_test_wait_save_worker_idle();
    g_assert_true(lc_session_manager_load_sessions(mgr2, &error));
    g_assert_no_error(error);
    s = lc_session_manager_get_or_create(mgr2, "room-b");
    g_assert_nonnull(s);
    g_assert_cmpstr(lc_session_get_ai_session_id(s), ==, "uuid-b");

    /* And in the first process too: room-b resumes, parking room-a */
    s = lc_session_manager_get_or_create(mgr1, "room-b");
    g_assert_nonnull(s);
    g_assert_cmpstr(lc_session_get_ai_session_id(s), ==, "uuid-b");
    g_assert_null(lc_session_manager_get(mgr1, "room-a"));

    lc_session_manager_test_wait_save_worker_idle();
    g_object_unref(db);
    remove_temp_dir(dir);
}

/*
 * A fake `claude` that answers only once @release exists.  Shared by
 * the process-when-free tests.  Returns the old CLAUDE_CODE_PATH.
 */
static gchar *
cap_fake_claude(const gchar *dir, const gchar *release)
{
    g_autofree gchar *script = g_build_filename(dir, "claude", NULL);
    g_autofree gchar *body = NULL;
    gchar *old_path = g_strdup(g_getenv("CLAUDE_CODE_PATH"));

    body = g_strdup_printf(
        "#!/bin/sh\ncat >/dev/null\n"
        "while [ ! -e '%s' ]; do sleep 0.02; done\n"
        "printf '%%s\\n' '{\"type\":\"result\",\"subtype\":\"success\","
        "\"is_error\":false,\"result\":\"done\",\"session_id\":\"uuid-cap\"}'\n",
        release);
    g_assert_true(g_file_set_contents(script, body, -1, NULL));
    g_assert_cmpint(g_chmod(script, 0700), ==, 0);
    g_setenv("CLAUDE_CODE_PATH", script, TRUE);
    return old_path;
}

static void
cap_fake_claude_done(const gchar *dir, const gchar *release,
                     const gchar *old_path)
{
    g_autofree gchar *script = g_build_filename(dir, "claude", NULL);

    if (old_path != NULL)
        g_setenv("CLAUDE_CODE_PATH", old_path, TRUE);
    else
        g_unsetenv("CLAUDE_CODE_PATH");
    g_unlink(release);
    g_unlink(script);
    g_rmdir(dir);
}

/* What a process-when-free caller saw */
typedef struct {
    guint             prepared;
    guint             refused;
    guint             destroyed;
    LimitTurnResult   turn;
    gchar            *notice;
} CapCaller;

static void
on_cap_prepare(LcSession *session, gpointer data)
{
    CapCaller *c = data;

    (void)session;
    c->prepared++;
}

static void
on_cap_refused(LcSessionManager *manager, const gchar *session_key,
               const gchar *notice, gpointer data)
{
    CapCaller *c = data;

    (void)manager;
    (void)session_key;
    c->refused++;
    g_free(c->notice);
    c->notice = g_strdup(notice);
}

static void
on_cap_finish(GObject *source, GAsyncResult *result, gpointer data)
{
    CapCaller *c = data;

    on_limit_turn_finish(source, result, &c->turn);
}

static void
on_cap_destroy(gpointer data)
{
    CapCaller *c = data;

    c->destroyed++;
}

/* Start room-a's turn on the fake CLI: the only slot is then busy */
static LcSession *
cap_start_busy_turn(LcSessionManager *mgr, LimitTurnResult *turn)
{
    LcInboundMessage *msg;
    LcSession *a;

    a = lc_session_manager_get_or_create(mgr, "room-a");
    g_assert_nonnull(a);
    msg = lc_inbound_message_new("test", "user", NULL, "room-a", NULL,
                                 "hello", 0);
    lc_session_process_message_async(a, msg, NULL,
                                     on_limit_turn_finish, turn);
    lc_inbound_message_free(msg);
    g_assert_true(lc_session_is_busy(a));
    return a;
}

/*
 * Every session mid-turn: a cron prompt is not dropped.  It waits, and
 * runs on its own session once room-a's turn frees the slot -- prepared
 * once, its callback handed the data, its destroy notify never called.
 */
static void
test_session_manager_cap_busy_cron_waits(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("lc-cap-XXXXXX", NULL);
    g_autofree gchar *release = g_build_filename(dir, "release", NULL);
    g_autofree gchar *old_path = NULL;
    g_autoptr(LcSessionManager) mgr = NULL;
    LimitTurnResult turn = { FALSE, NULL, NULL };
    CapCaller c;
    LcInboundMessage *cron;

    memset(&c, 0, sizeof(c));
    old_path = cap_fake_claude(dir, release);
    mgr = lc_session_manager_new(1, -1, "sonnet", "sys", dir);
    cap_start_busy_turn(mgr, &turn);

    cron = lc_inbound_message_new("cron", "cron", "Cron Job", NULL, NULL,
                                  "nightly report", 0);
    lc_session_manager_process_when_free(mgr, "cron::nightly", cron, NULL,
                                         on_cap_prepare, on_cap_refused,
                                         on_cap_finish, &c,
                                         on_cap_destroy);
    lc_inbound_message_free(cron);

    /* Queued, not dropped */
    g_assert_cmpuint(c.destroyed, ==, 0);
    g_assert_cmpuint(c.prepared, ==, 0);
    g_assert_cmpuint(lc_session_manager_get_waiting(mgr), ==, 1);
    limit_pump(NULL, 200 * 1000);
    g_assert_false(c.turn.done);

    /* room-a's turn ends; the cron prompt gets the slot and runs */
    g_assert_true(g_file_set_contents(release, "", -1, NULL));
    limit_pump(&turn.done, 10 * G_USEC_PER_SEC);
    g_assert_true(turn.done);
    limit_pump(&c.turn.done, 10 * G_USEC_PER_SEC);
    g_assert_true(c.turn.done);
    g_assert_no_error(c.turn.error);
    g_assert_nonnull(c.turn.out);
    g_assert_cmpstr(lc_outbound_message_get_body(c.turn.out), ==, "done");
    g_assert_cmpuint(c.prepared, ==, 1);
    g_assert_cmpuint(c.refused, ==, 0);
    g_assert_cmpuint(c.destroyed, ==, 0);
    g_assert_nonnull(lc_session_manager_get(mgr, "cron::nightly"));
    g_assert_cmpuint(lc_session_manager_get_waiting(mgr), ==, 0);

    g_clear_pointer(&turn.out, lc_outbound_message_free);
    g_clear_pointer(&c.turn.out, lc_outbound_message_free);
    g_clear_object(&mgr);
    cap_fake_claude_done(dir, release, old_path);
}

/*
 * Every session mid-turn and no room to wait (depth 0): the webhook
 * prompt is refused out loud -- @refused gets the busy notice, then the
 * destroy notify frees its data, once -- and never runs.
 */
static void
test_session_manager_cap_busy_refused_is_told(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("lc-cap-XXXXXX", NULL);
    g_autofree gchar *release = g_build_filename(dir, "release", NULL);
    g_autofree gchar *old_path = NULL;
    g_autoptr(LcSessionManager) mgr = NULL;
    LimitTurnResult turn = { FALSE, NULL, NULL };
    CapCaller c;
    LcInboundMessage *hook;

    memset(&c, 0, sizeof(c));
    old_path = cap_fake_claude(dir, release);
    mgr = lc_session_manager_new(1, -1, "sonnet", "sys", dir);
    lc_session_manager_set_max_wait_queue_depth(mgr, 0);
    cap_start_busy_turn(mgr, &turn);

    hook = lc_inbound_message_new("webhook", "webhook", "deploy", NULL,
                                  NULL, "a deploy finished", 0);
    lc_session_manager_process_when_free(mgr, "webhook::deploy", hook, NULL,
                                         on_cap_prepare, on_cap_refused,
                                         on_cap_finish, &c,
                                         on_cap_destroy);
    lc_inbound_message_free(hook);

    g_assert_cmpuint(c.refused, ==, 1);
    g_assert_cmpstr(c.notice, ==, lc_session_manager_busy_notice());
    g_assert_cmpuint(c.destroyed, ==, 1);
    g_assert_cmpuint(c.prepared, ==, 0);
    g_assert_cmpuint(lc_session_manager_get_waiting(mgr), ==, 0);

    g_assert_true(g_file_set_contents(release, "", -1, NULL));
    limit_pump(&turn.done, 10 * G_USEC_PER_SEC);
    limit_pump(NULL, 200 * 1000);
    g_assert_false(c.turn.done);
    g_assert_cmpuint(c.destroyed, ==, 1);

    g_clear_pointer(&turn.out, lc_outbound_message_free);
    g_free(c.notice);
    g_clear_object(&mgr);
    cap_fake_claude_done(dir, release, old_path);
}

/*
 * An idle session in the way is parked, not waited for: the resumed
 * turn after a restart runs at once, and the idle room's conversation
 * is kept.
 */
static void
test_session_manager_cap_idle_makes_room_for_resume(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("lc-cap-XXXXXX", NULL);
    g_autofree gchar *release = g_build_filename(dir, "release", NULL);
    g_autofree gchar *old_path = NULL;
    g_autoptr(LcSessionManager) mgr = NULL;
    CapCaller c;
    LcInboundMessage *resume;
    LcSession *s;

    memset(&c, 0, sizeof(c));
    old_path = cap_fake_claude(dir, release);
    g_assert_true(g_file_set_contents(release, "", -1, NULL));
    mgr = lc_session_manager_new(1, -1, "sonnet", "sys", dir);

    s = lc_session_manager_get_or_create(mgr, "room-idle");
    lc_session_set_ai_session_id(s, "uuid-idle");

    resume = lc_inbound_message_new("test", "resume", "Resume", "!r:x",
                                    NULL, "continue", 0);
    lc_session_manager_process_when_free(mgr, "room-r", resume, NULL,
                                         on_cap_prepare, on_cap_refused,
                                         on_cap_finish, &c,
                                         on_cap_destroy);
    lc_inbound_message_free(resume);

    g_assert_cmpuint(c.prepared, ==, 1);
    g_assert_cmpuint(lc_session_manager_get_waiting(mgr), ==, 0);
    g_assert_null(lc_session_manager_get(mgr, "room-idle"));
    limit_pump(&c.turn.done, 10 * G_USEC_PER_SEC);
    g_assert_true(c.turn.done);
    g_assert_cmpuint(c.destroyed, ==, 0);

    s = lc_session_manager_get_or_create(mgr, "room-idle");
    g_assert_nonnull(s);
    g_assert_cmpstr(lc_session_get_ai_session_id(s), ==, "uuid-idle");

    g_clear_pointer(&c.turn.out, lc_outbound_message_free);
    lc_session_manager_test_wait_save_worker_idle();
    g_clear_object(&mgr);
    cap_fake_claude_done(dir, release, old_path);
}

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

    g_test_add_func("/session-manager/limit/eleventh-room-is-not-dropped",
                    test_session_manager_limit_eleventh_room_is_not_dropped);
    g_test_add_func("/session-manager/limit/evicted-session-resumes",
                    test_session_manager_limit_evicted_session_resumes);
    g_test_add_func("/session-manager/limit/held-session-is-not-evicted",
                    test_session_manager_limit_held_session_is_not_evicted);
    g_test_add_func("/session-manager/limit/busy-session-waits",
                    test_session_manager_limit_busy_session_waits);
    g_test_add_func("/session-manager/limit/parked-survives-restart",
                    test_session_manager_limit_parked_survives_restart);
    g_test_add_func("/session-manager/limit/parked-survives-restart-db",
                    test_session_manager_limit_parked_survives_restart_db);
    g_test_add_func("/session-manager/limit/close-parked-session",
                    test_session_manager_limit_close_parked_session);
    g_test_add_func("/session-manager/limit/remove-parked-session",
                    test_session_manager_limit_remove_parked_session);
    g_test_add_func("/session-manager/limit/released-hold-answers-waiter",
                    test_session_manager_limit_released_hold_answers_waiter);
    g_test_add_func("/session-manager/limit/retry-waiters-answers-released-hold",
                    test_session_manager_limit_retry_waiters_answers_released_hold);
    g_test_add_func("/session-manager/limit/remove-answers-waiter",
                    test_session_manager_limit_remove_answers_waiter);
    g_test_add_func("/session-manager/remove-refuses-in-use-and-announces",
                    test_session_manager_remove_refuses_in_use_and_announces);
    g_test_add_func("/session-manager/limit/raised-limit-answers-waiters-in-order",
                    test_session_manager_limit_raised_limit_answers_waiters_in_order);
    g_test_add_func("/session-manager/limit/parked-session-expires",
                    test_session_manager_limit_parked_session_expires);
    g_test_add_func("/session-manager/limit/load-skips-empty-conversation",
                    test_session_manager_limit_load_skips_empty_conversation);
    g_test_add_func("/session-manager/limit/message-counts-as-use",
                    test_session_manager_limit_message_counts_as_use);
    g_test_add_func("/session-manager/limit/message-waits-behind-its-own",
                    test_session_manager_limit_message_waits_behind_its_own);
    g_test_add_func("/session-manager/limit/live-waiter-passes-a-blocked-one",
                    test_session_manager_limit_live_waiter_passes_a_blocked_one);
    g_test_add_func("/session-manager/limit/late-release-answers-waiter",
                    test_session_manager_limit_late_release_answers_waiter);
    g_test_add_func("/session-manager/limit/rerouted-waiters-for-one-key",
                    test_session_manager_limit_rerouted_waiters_for_one_key);
    g_test_add_func("/session-manager/limit/waiter-data-freed-once",
                    test_session_manager_limit_waiter_data_freed_once);
    g_test_add_func("/session-manager/limit/pass-is-bounded",
                    test_session_manager_limit_pass_is_bounded);
    g_test_add_func("/session-manager/limit/queue-depth-refuses-newest",
                    test_session_manager_limit_queue_depth_refuses_newest);
    g_test_add_func("/session-manager/limit/queue-age-refuses-on-next-pass",
                    test_session_manager_limit_queue_age_refuses_on_next_pass);
    g_test_add_func("/session-manager/limit/queue-depth-zero-refuses-immediately",
                    test_session_manager_limit_queue_depth_zero_refuses_immediately);
    g_test_add_func("/session-manager/limit/refused-waiter-freed-once",
                    test_session_manager_limit_refused_waiter_freed_once);
    g_test_add_func("/session-manager/limit/max-parked-forgets-oldest",
                    test_session_manager_limit_max_parked_forgets_oldest);
    g_test_add_func("/session-manager/limit/expired-activity-dropped-on-load",
                    test_session_manager_expired_activity_dropped_on_load);
    g_test_add_func("/session-manager/limit/missing-activity-loads",
                    test_session_manager_missing_activity_loads);
    g_test_add_func("/session-manager/limit/load-parks-every-row",
                    test_session_manager_load_parks_every_row);
    g_test_add_func("/session-manager/limit/stale-async-save-does-not-revive-db",
                    test_session_manager_stale_async_save_does_not_revive_db);
    g_test_add_func("/session-manager/limit/stale-async-save-does-not-revive-file",
                    test_session_manager_stale_async_save_does_not_revive_file);
    g_test_add_func("/session-manager/limit/tombstone-survives-archive-rollback",
                    test_tombstone_survives_archive_rollback);
    g_test_add_func("/session-manager/limit/overlapping-saves-newer-archive-wins",
                    test_overlapping_saves_newer_archive_wins);
    g_test_add_func("/session-manager/limit/legacy-vfunc-fallback",
                    test_legacy_vfunc_fallback);
    g_test_add_func("/session-manager/limit/floor-read-failure-stays-monotonic",
                    test_floor_read_failure_stays_monotonic);
    g_test_add_func("/session-manager/limit/old-schema-save-and-deactivate",
                    test_old_schema_save_and_deactivate);
    g_test_add_func("/session-manager/limit/older-archive-does-not-replace-newer",
                    test_older_archive_does_not_replace_newer);
    g_test_add_func("/session-manager/limit/tombstone-for-missing-row",
                    test_tombstone_for_missing_row);
    g_test_add_func("/session-manager/limit/paused-snapshot-does-not-create-tombstoned-key",
                    test_paused_snapshot_does_not_create_tombstoned_key);
    g_test_add_func("/session-manager/limit/restart-newer-save-wins",
                    test_restart_newer_save_wins);
    g_test_add_func("/session-manager/limit/removed-not-reloaded-db",
                    test_session_manager_removed_not_reloaded_db);
    g_test_add_func("/session-manager/limit/closed-not-reloaded-db",
                    test_session_manager_closed_not_reloaded_db);
    g_test_add_func("/session-manager/limit/removed-not-reloaded-file",
                    test_session_manager_removed_not_reloaded_file);
    g_test_add_func("/session-manager/limit/closed-not-reloaded-file",
                    test_session_manager_closed_not_reloaded_file);
    g_test_add_func("/session-manager/limit/reaped-parked-not-reloaded-db",
                    test_session_manager_reaped_parked_not_reloaded_db);
    g_test_add_func("/session-manager/limit/db-null-activity-loads",
                    test_session_manager_db_null_activity_loads);
    g_test_add_func("/session-manager/limit/db-parks-every-row",
                    test_session_manager_db_parks_every_row);
    g_test_add_func("/session-manager/limit/saved-parked-activity-dropped",
                    test_session_manager_saved_parked_activity_dropped);
    g_test_add_func("/session-manager/limit/load-park-cap-keeps-newer-file",
                    test_session_manager_load_park_cap_keeps_newer_file);
    g_test_add_func("/session-manager/limit/load-park-cap-keeps-newer-db",
                    test_session_manager_load_park_cap_keeps_newer_db);
    g_test_add_func("/session-manager/limit/load-overflow-expired-file",
                    test_session_manager_load_overflow_expired_file);
    g_test_add_func("/session-manager/limit/load-overflow-expired-db",
                    test_session_manager_load_overflow_expired_db);

    g_test_add_func("/session-manager/cap/restart-idle-not-counted",
                    test_session_manager_cap_restart_idle_not_counted);
    g_test_add_func("/session-manager/cap/restart-idle-not-counted-file",
                    test_session_manager_cap_restart_idle_not_counted_file);
    g_test_add_data_func("/session-manager/stored-id-is-checked/file",
                         GINT_TO_POINTER(FALSE),
                         test_session_manager_stored_id_is_checked);
    g_test_add_data_func("/session-manager/stored-id-is-checked/database",
                         GINT_TO_POINTER(TRUE),
                         test_session_manager_stored_id_is_checked);
    g_test_add_func("/session-manager/cap/lru-evicted-persisted-resumes",
                    test_session_manager_cap_lru_evicted_persisted_resumes);
    g_test_add_func("/session-manager/cap/busy-cron-waits",
                    test_session_manager_cap_busy_cron_waits);
    g_test_add_func("/session-manager/cap/busy-refused-is-told",
                    test_session_manager_cap_busy_refused_is_told);
    g_test_add_func("/session-manager/cap/idle-makes-room-for-resume",
                    test_session_manager_cap_idle_makes_room_for_resume);

    return g_test_run();
}
