/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-session-login.c - Whose a stored conversation id is
 *
 * VENTURE #1030.  An id means something only to the CLI and login that
 * issued it.  The store kept none, so after a restart it went to whichever
 * CLI took the first turn: an agent moved to another provider failed every
 * turn on it, and one message to another CLI took it away from the agent's
 * own.  Each CLI here is a stand-in that logs its argv, refuses an id that
 * is not its own in words nobody knows, and answers as itself.
 */

#include "libreclaw.h"
#include "session/lc-session-private.h"
#include <ai-glib.h>
#include <glib/gstdio.h>
#include <string.h>

/* %1: the directory, %2: the CLI's name, %3 and %4: its answer around the
 * id.  A run with $d/broken fails whatever it is given; "$d/late" makes a
 * refused run say something first. */
#define FAKE_CLI \
    "#!/bin/sh\n" \
    "d='%s'; me=%s\n" \
    "echo \"$* \" | tr '\\n' ' ' >> \"$d/$me.log\"; echo >> \"$d/$me.log\"\n" \
    "cat > /dev/null\n" \
    "id=\n" \
    "for a in \"$@\"; do case \"$a\" in --resume=*) id=\"${a#--resume=}\" ;; esac; done\n" \
    "[ -e \"$d/broken\" ] && { echo 'the disk is on fire' >&2; exit 1; }\n" \
    "case \"$id\" in ''|$me-*) ;; *)\n" \
    "  [ -e \"$d/late\" ] && echo '{\"type\":\"assistant\",\"message\":" \
        "{\"content\":[{\"type\":\"text\",\"text\":\"working\"}]}}'\n" \
    "  echo 'words nobody has seen before' >&2; exit 1 ;;\n" \
    "esac\n" \
    "[ -n \"$id\" ] || id=$me-new\n" \
    "echo '%s'\"$id\"'%s'\n"

typedef struct {
    gchar     *dir;
    LcSession *session;
    gboolean   done;
    gboolean   answered;
    GLogLevelFlags fatal;
} Fx;

static void
fx_cli(Fx *fx, const gchar *name, const gchar *variable, const gchar *before,
       const gchar *after)
{
    g_autofree gchar *path = g_build_filename(fx->dir, name, NULL);
    g_autofree gchar *text = g_strdup_printf(FAKE_CLI, fx->dir, name, before,
                                             after);

    g_assert_true(g_file_set_contents(path, text, -1, NULL));
    g_assert_cmpint(g_chmod(path, 0700), ==, 0);
    g_setenv(variable, path, TRUE);
}

static LcSession *
fx_session(Fx *fx)
{
    return lc_session_new("room:peer", "sonnet", "sys", fx->dir);
}

static void
fx_open(Fx *fx, gconstpointer data)
{
    (void)data;
    fx->dir = g_dir_make_tmp("lc-session-login-XXXXXX", NULL);
    fx_cli(fx, "claude", "CLAUDE_CODE_PATH",
           "{\"type\":\"result\",\"subtype\":\"success\",\"is_error\":false,"
           "\"stop_reason\":\"end_turn\",\"result\":\"here\",\"session_id\":\"",
           "\"}");
    fx_cli(fx, "grok", "GROK_PATH",
           "{\"type\":\"result\",\"result\":\"here\",\"text\":\"here\","
           "\"stopReason\":\"EndTurn\",\"sessionId\":\"", "\"}");
    fx->session = fx_session(fx);
    /* A failed turn warns, on purpose. */
    fx->fatal = g_log_set_always_fatal(
        (GLogLevelFlags)(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL));
}

static void
fx_close(Fx *fx, gconstpointer data)
{
    gchar *argv[] = { (gchar *)"rm", (gchar *)"-rf", fx->dir, NULL };

    (void)data;
    g_log_set_always_fatal(fx->fatal);
    g_unsetenv("CLAUDE_CODE_PATH");
    g_unsetenv("GROK_PATH");
    g_clear_object(&fx->session);
    g_assert_true(g_spawn_sync(NULL, argv, NULL, G_SPAWN_SEARCH_PATH, NULL,
                               NULL, NULL, NULL, NULL, NULL));
    g_free(fx->dir);
}

static void
fx_touch(Fx *fx, const gchar *name, gboolean there)
{
    g_autofree gchar *path = g_build_filename(fx->dir, name, NULL);

    if (there)
        g_assert_true(g_file_set_contents(path, "", 0, NULL));
    else
        g_assert_cmpint(g_unlink(path), ==, 0);
}

static void
on_done(GObject *source, GAsyncResult *result, gpointer data)
{
    Fx *fx = data;
    g_autoptr(LcOutboundMessage) out = lc_session_process_message_finish(
        LC_SESSION(source), result, NULL);

    fx->answered = out != NULL;
    fx->done = TRUE;
}

/* A turn as the app starts one: the agent's own CLI, then the message's. */
typedef struct {
    const gchar *own;
    const gchar *asked;
} Backend;

static void
prepare(LcSession *session, gpointer data)
{
    const Backend *b = ((gpointer *)data)[1];

    lc_session_swap_cli_client(session, "m-own", b->own);
    lc_session_settle_restored(session);
    if (b->asked != NULL)
        lc_session_swap_cli_client(session, "m-asked", b->asked);
}

static void
on_prepared_done(GObject *source, GAsyncResult *result, gpointer data)
{
    on_done(source, result, ((gpointer *)data)[0]);
}

/* The turn's argv lines on @cli (transfer full), or NULL for none. */
static gchar *
turn(Fx *fx, const gchar *own, const gchar *asked, const gchar *cli,
     gboolean answered)
{
    g_autoptr(LcInboundMessage) msg = lc_inbound_message_new(
        "c", "peer", "peer", "room", NULL, "hello", 0);
    g_autofree gchar *name = g_strconcat(cli, ".log", NULL);
    g_autofree gchar *log = g_build_filename(fx->dir, name, NULL);
    Backend b = { own, asked };
    gpointer data[2] = { fx, &b };
    gchar *text = NULL;

    g_unlink(log);
    fx->done = FALSE;
    lc_session_process_message_prepared(fx->session, msg, NULL, prepare,
                                        on_prepared_done, data);
    while (!fx->done)
        g_main_context_iteration(NULL, TRUE);
    g_assert_cmpint(fx->answered, ==, answered);
    if (!g_file_get_contents(log, &text, NULL, NULL))
        return NULL;
    return text;
}

static guint
runs(const gchar *log)
{
    guint n = 0;

    for (; log != NULL && *log != '\0'; log++)
        n += *log == '\n';
    return n;
}

#define CLAUDE "claude-code"
#define GROK "grok-build"

/* The agent was moved to another provider while it was down. */
static void
test_provider_change(Fx *fx, gconstpointer data)
{
    g_autofree gchar *first = NULL;
    g_autofree gchar *second = NULL;
    g_autofree gchar *back = NULL;
    g_autofree gchar *logins = NULL;

    (void)data;
    lc_session_restore_ai_session_id(fx->session, "claude-1",
                                     "claude-1 claude-code\n");
    g_assert_cmpstr(lc_session_get_ai_session_id(fx->session), ==, "claude-1");
    first = turn(fx, GROK, NULL, "grok", TRUE);
    g_assert_cmpuint(runs(first), ==, 1);
    g_assert_null(strstr(first, "claude-1"));
    second = turn(fx, GROK, NULL, "grok", TRUE);
    g_assert_nonnull(strstr(second, "--resume=grok-new "));

    /* What the first provider has is still there, and stored. */
    logins = lc_session_dup_logins(fx->session);
    g_assert_cmpstr(logins, ==, "grok-new grok-build\nclaude-1 claude-code\n");
    back = turn(fx, CLAUDE, NULL, "claude", TRUE);
    g_assert_nonnull(strstr(back, "--resume=claude-1 "));
}

/*
 * The first message after a restart asks for another CLI, with a store that
 * knows the login (@data) and with an older one: the id is the agent's own
 * CLI's in both, also over a second restart.
 */
static void
test_first_message_elsewhere(Fx *fx, gconstpointer data)
{
    const gchar *logins = data;
    g_autofree gchar *asked = NULL;
    g_autofree gchar *own = NULL;
    g_autofree gchar *stored = NULL;
    g_autofree gchar *stored_id = NULL;

    lc_session_restore_ai_session_id(fx->session, "claude-1", logins);
    asked = turn(fx, CLAUDE, GROK, "grok", TRUE);
    g_assert_cmpuint(runs(asked), ==, 1);
    g_assert_null(strstr(asked, "claude-1"));

    stored_id = g_strdup(lc_session_get_persistent_session_id(fx->session));
    stored = lc_session_dup_logins(fx->session);
    g_object_unref(fx->session);
    fx->session = fx_session(fx);
    lc_session_restore_ai_session_id(fx->session, stored_id, stored);

    own = turn(fx, CLAUDE, NULL, "claude", TRUE);
    g_assert_cmpuint(runs(own), ==, 1);
    g_assert_nonnull(strstr(own, "--resume=claude-1 "));
}

/* An older store guessed wrong: the turn runs once more without the id. */
static void
test_wrong_guess(Fx *fx, gconstpointer data)
{
    g_autofree gchar *first = NULL;
    g_autofree gchar *second = NULL;

    (void)data;
    lc_session_restore_ai_session_id(fx->session, "claude-1", NULL);
    first = turn(fx, GROK, NULL, "grok", TRUE);
    g_assert_cmpuint(runs(first), ==, 2);
    g_assert_nonnull(strstr(first, "--resume=claude-1 "));
    second = turn(fx, GROK, NULL, "grok", TRUE);
    g_assert_cmpuint(runs(second), ==, 1);
    g_assert_nonnull(strstr(second, "--resume=grok-new "));
}

/* A CLI that fails with and without it: the conversation is kept. */
static void
test_not_the_id(Fx *fx, gconstpointer data)
{
    g_autofree gchar *failed = NULL;
    g_autofree gchar *after = NULL;

    (void)data;
    lc_session_restore_ai_session_id(fx->session, "claude-1", NULL);
    fx_touch(fx, "broken", TRUE);
    failed = turn(fx, CLAUDE, NULL, "claude", FALSE);
    g_assert_cmpuint(runs(failed), ==, 2);
    g_assert_cmpstr(lc_session_get_ai_session_id(fx->session), ==, "claude-1");

    fx_touch(fx, "broken", FALSE);
    after = turn(fx, CLAUDE, NULL, "claude", TRUE);
    g_assert_nonnull(strstr(after, "--resume=claude-1 "));

    /* It answered on it: from here on a failure is a failure. */
    fx_touch(fx, "broken", TRUE);
    g_free(failed);
    failed = turn(fx, CLAUDE, NULL, "claude", FALSE);
    g_assert_cmpuint(runs(failed), ==, 1);
}

/* It had begun its work: a second run would do that work twice. */
static void
test_after_output(Fx *fx, gconstpointer data)
{
    g_autofree gchar *log = NULL;

    (void)data;
    lc_session_set_steps_enabled(fx->session, TRUE);
    lc_session_restore_ai_session_id(fx->session, "grok-1", NULL);
    fx_touch(fx, "late", TRUE);
    log = turn(fx, CLAUDE, NULL, "claude", FALSE);
    g_assert_cmpuint(runs(log), ==, 1);
}

/* A closed conversation is closed on every CLI. */
static void
test_closed(Fx *fx, gconstpointer data)
{
    g_autofree gchar *asked = NULL;
    g_autofree gchar *own = NULL;

    (void)data;
    lc_session_restore_ai_session_id(fx->session, "claude-1", NULL);
    asked = turn(fx, CLAUDE, GROK, "grok", TRUE);
    lc_session_set_ai_session_id(fx->session, NULL);
    g_assert_null(lc_session_dup_logins(fx->session));
    own = turn(fx, CLAUDE, NULL, "claude", TRUE);
    g_assert_null(strstr(own, "--resume"));
}

/* An interrupted turn goes on in its conversation, on its own CLI. */
static void
test_resume(Fx *fx, gconstpointer data)
{
    g_autofree gchar *logins = NULL;

    (void)data;
    lc_session_restore_ai_session_id(fx->session, "claude-1",
        "claude-1 claude-code /a dir\ngrok-1 grok-build\n");
    lc_session_resume_ai_session_id(fx->session, "grok-1");
    g_assert_cmpstr(lc_session_get_ai_session_id(fx->session), ==, "claude-1");
    lc_session_resume_ai_session_id(fx->session, "claude-2");
    g_assert_cmpstr(lc_session_get_ai_session_id(fx->session), ==, "claude-2");
    logins = lc_session_dup_logins(fx->session);
    g_assert_nonnull(strstr(logins, "claude-1 claude-code /a dir\n"));
    g_assert_nonnull(strstr(logins, "grok-1 grok-build\n"));
}

/* What each store keeps, the archive and an old database included. */
static void
test_stores(Fx *fx, gconstpointer data)
{
    gboolean use_db = data != NULL;
    const gchar *logins = "grok-1 grok-build /a dir\nclaude-1 claude-code\n";
    g_autofree gchar *path = g_build_filename(fx->dir, "s.db", NULL);
    g_autoptr(GError) error = NULL;
    guint round;

    for (round = 0; round < 3; round++) {
        g_autoptr(LcSessionManager) mgr = lc_session_manager_new(
            10, 30, "sonnet", "sys", fx->dir);
        g_autoptr(LcSqliteDatabase) db = NULL;
        g_autofree gchar *got = NULL;
        LcSession *session;

        if (use_db) {
            db = lc_sqlite_database_new();
            g_assert_true(lc_database_open(LC_DATABASE(db), path, &error));
            if (round == 0) {
                /* A file from before the column */
                g_assert_true(lc_database_exec(LC_DATABASE(db),
                    "ALTER TABLE sessions DROP COLUMN ai_logins;"
                    "ALTER TABLE archived_sessions DROP COLUMN ai_logins",
                    &error));
                lc_database_close(LC_DATABASE(db));
                g_assert_true(lc_database_open(LC_DATABASE(db), path, &error));
            }
            lc_session_manager_set_database(mgr, LC_DATABASE(db));
        } else {
            lc_session_manager_set_persist_dir(mgr, fx->dir);
        }
        g_assert_true(lc_session_manager_load_sessions(mgr, &error));
        g_assert_no_error(error);

        session = lc_session_manager_get_or_create(mgr, "k");
        if (round == 0) {
            lc_session_restore_ai_session_id(session, "grok-1", logins);
        } else if (round == 1) {
            got = lc_session_dup_logins(session);
            g_assert_cmpstr(got, ==, logins);
            lc_session_manager_archive_session(mgr, "k");
        } else {
            g_assert_null(lc_session_get_ai_session_id(session));
            g_assert_true(lc_session_manager_restore_archived(mgr, "k",
                                                              "grok-1"));
            got = lc_session_dup_logins(session);
            g_assert_cmpstr(got, ==, logins);
        }
        g_assert_true(lc_session_manager_save_sessions(mgr, &error));
        g_assert_no_error(error);
        if (db != NULL && round == 0) {
            /* The login is the id's: another id has another. */
            g_assert_true(lc_database_save_session_generation(
                LC_DATABASE(db), "k", "other", NULL, NULL, NULL, NULL, 1, 1,
                G_MAXINT64 - 1, &error));
            {
                g_autoptr(GPtrArray) rows = lc_database_load_sessions(
                    LC_DATABASE(db), &error);

                g_assert_cmpuint(rows->len, ==, 1);
                g_assert_null(((LcDbSession *)rows->pdata[0])->ai_logins);
            }
            g_assert_true(lc_database_exec(LC_DATABASE(db),
                "DELETE FROM sessions", &error));
            g_assert_true(lc_session_manager_save_sessions(mgr, &error));
        }
    }
}

gint
main(gint argc, gchar *argv[])
{
    g_test_init(&argc, &argv, NULL);
#define ADD(name, data, func) \
    g_test_add("/session-login/" name, Fx, data, fx_open, func, fx_close)
    ADD("provider-change", NULL, test_provider_change);
    ADD("first-message-elsewhere/known", "claude-1 claude-code\n",
        test_first_message_elsewhere);
    ADD("first-message-elsewhere/older-store", NULL,
        test_first_message_elsewhere);
    ADD("wrong-guess", NULL, test_wrong_guess);
    ADD("not-the-id", NULL, test_not_the_id);
    ADD("after-output", NULL, test_after_output);
    ADD("closed", NULL, test_closed);
    ADD("resume", NULL, test_resume);
    ADD("stores/file", NULL, test_stores);
    ADD("stores/database", GINT_TO_POINTER(1), test_stores);
#undef ADD
    return g_test_run();
}
