/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-session-fork.c - Per-turn CLI session records and native forks
 *
 * VENTURE #155.  clawtilla starts a conversation from another one at a
 * chosen message.  libreclaw's half:
 *
 *   - after every answered turn, the CLI session id the turn left is
 *     recorded under the message it answered (R1), bounded per session
 *     by session.fork_history and removed by a drop (R4);
 *   - lc_session_manager_fork() starts a new session whose first turn
 *     resumes that recorded id with the CLI's own fork flag, and whose
 *     later turns resume the copy without it (R2);
 *   - every reason a fork cannot be native is reachable, as its own
 *     string (R3);
 *   - the source session is never written to: messaged after the fork,
 *     it resumes its own id.
 *
 * Every test runs on SQLite and on PostgreSQL.  PostgreSQL needs
 * LIBRECLAW_TEST_PG_CONNSTR, as test-postgres-database does; without it
 * those cases skip, and a skip is not a pass.
 *
 * The turns run against a stand-in for claude (CLAUDE_CODE_PATH) that
 * appends its argv to a log -- the only honest way to see what --resume
 * and --fork-session it was given -- and answers with a fresh session id
 * each run, s-<pid>, or f-<pid> for a run asked to fork.
 */

#include "libreclaw.h"
#include <ai-glib.h>
#include <glib/gstdio.h>
#include <string.h>

/*
 * The stand-in.  "$d/fail" makes a run fail (exit 1, no answer).
 * "$d/limited" makes a run on the default login (no CLAUDE_CONFIG_DIR)
 * fail on a usage limit, so a failover list moves the turn to a
 * fallback on another login.
 */
#define FAKE_CLAUDE                                                            \
    "#!/bin/sh\n"                                                              \
    "d='%s'\n"                                                                 \
    "cat > /dev/null\n"                                                        \
    "echo \"$*\" >> \"$d/argv.log\"\n"                                         \
    "if [ -f \"$d/fail\" ]; then\n"                                            \
    "  echo 'API Error: something broke' >&2\n"                                \
    "  exit 1\n"                                                               \
    "fi\n"                                                                     \
    "if [ -f \"$d/limited\" ] && [ -z \"$CLAUDE_CONFIG_DIR\" ]; then\n"        \
    "  echo 'API Error: Claude usage limit reached, try again in 2 "          \
    "hours' >&2\n"                                                             \
    "  exit 1\n"                                                               \
    "fi\n"                                                                     \
    "case \" $* \" in *' --fork-session '*) sid=\"f-$$\" ;; *) sid=\"s-$$\" ;; esac\n" \
    "echo \"{\\\"type\\\":\\\"system\\\",\\\"subtype\\\":\\\"init\\\",\\\"session_id\\\":\\\"$sid\\\"}\"\n" \
    "echo \"{\\\"type\\\":\\\"assistant\\\",\\\"message\\\":{\\\"content\\\":[{\\\"type\\\":\\\"text\\\",\\\"text\\\":\\\"ok $sid\\\"}]}}\"\n" \
    "echo \"{\\\"type\\\":\\\"result\\\",\\\"subtype\\\":\\\"success\\\",\\\"result\\\":\\\"ok $sid\\\",\\\"session_id\\\":\\\"$sid\\\",\\\"usage\\\":{\\\"input_tokens\\\":1,\\\"output_tokens\\\":1}}\"\n"

#define KEY_A  "clawtilla:session:chief:01a:operator"
#define KEY_F1 "clawtilla:session:chief:01f1:operator"
#define KEY_F2 "clawtilla:session:chief:01f2:operator"
#define ROOM_A "session:chief:01a"

/* ========================================================================= */
/* Fixture                                                                   */
/* ========================================================================= */

typedef struct {
    gchar            *dir;
    gchar            *old_path;
    LcSessionManager *mgr;
    LcDatabase       *db;
    gchar            *default_login;   /* claude-code, its default login */
} Fixture;

/* Removes everything the fixture's directory gathered */
static void
remove_tree_files(const gchar *dir)
{
    g_autoptr(GDir) handle = g_dir_open(dir, 0, NULL);
    const gchar *name;

    if (handle == NULL)
        return;

    while ((name = g_dir_read_name(handle)) != NULL) {
        g_autofree gchar *path = g_build_filename(dir, name, NULL);

        if (g_file_test(path, G_FILE_TEST_IS_DIR)) {
            remove_tree_files(path);
            g_rmdir(path);
        } else {
            g_unlink(path);
        }
    }
}

/*
 * @data names the backend: "sqlite" or "postgres".  Returns FALSE when
 * the backend is not available here (the case has been skipped).
 */
static gboolean
fixture_open(Fixture *fx, gconstpointer data)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *cli = NULL;
    g_autofree gchar *script = NULL;
    const gchar *backend = data;

    memset(fx, 0, sizeof(*fx));

    if (g_strcmp0(backend, "postgres") == 0) {
        const gchar *connstr = g_getenv("LIBRECLAW_TEST_PG_CONNSTR");

        if (connstr == NULL || connstr[0] == '\0') {
            g_test_skip("LIBRECLAW_TEST_PG_CONNSTR not set");
            return FALSE;
        }
        fx->db = LC_DATABASE(lc_postgres_database_new());
        g_assert_true(lc_database_open(fx->db, connstr, &error));
        g_assert_no_error(error);

        /* The session tables start empty, as test-postgres-database's do */
        g_assert_true(lc_database_exec(fx->db,
            "DELETE FROM sessions; DELETE FROM archived_sessions; "
            "DELETE FROM session_turns; "
            "DELETE FROM metadata WHERE key = 'session_archive_generation'",
            &error));
        g_assert_no_error(error);
    }

    fx->dir = g_dir_make_tmp("lc-session-fork-XXXXXX", &error);
    g_assert_no_error(error);

    cli = g_build_filename(fx->dir, "claude", NULL);
    script = g_strdup_printf(FAKE_CLAUDE, fx->dir);
    g_assert_true(g_file_set_contents(cli, script, -1, NULL));
    g_assert_cmpint(g_chmod(cli, 0700), ==, 0);

    fx->old_path = g_strdup(g_getenv("CLAUDE_CODE_PATH"));
    g_setenv("CLAUDE_CODE_PATH", cli, TRUE);

    if (fx->db == NULL) {
        g_autofree gchar *db_path = g_build_filename(fx->dir, "libreclaw.db",
                                                     NULL);

        fx->db = LC_DATABASE(lc_sqlite_database_new());
        g_assert_true(lc_database_open(fx->db, db_path, &error));
        g_assert_no_error(error);
    }

    fx->mgr = lc_session_manager_new(10, -1, "sonnet", "sys", fx->dir);
    lc_session_manager_set_database(fx->mgr, fx->db);
    fx->default_login = lc_session_login_key("claude-code", NULL);

    return TRUE;
}

static void
fixture_close(Fixture *fx)
{
    g_clear_object(&fx->mgr);
    if (fx->db != NULL)
        lc_database_close(fx->db);
    g_clear_object(&fx->db);

    if (fx->dir != NULL) {
        remove_tree_files(fx->dir);
        g_rmdir(fx->dir);
    }

    if (fx->old_path != NULL)
        g_setenv("CLAUDE_CODE_PATH", fx->old_path, TRUE);
    else
        g_unsetenv("CLAUDE_CODE_PATH");

    g_free(fx->old_path);
    g_free(fx->dir);
    g_free(fx->default_login);
}

/* Creates or removes the flag file @name in the fixture's directory */
static void
set_flag(Fixture *fx, const gchar *name, gboolean on)
{
    g_autofree gchar *path = g_build_filename(fx->dir, name, NULL);

    if (on)
        g_assert_true(g_file_set_contents(path, "", -1, NULL));
    else
        g_unlink(path);
}

/* Pumps the default context until *flag or twenty seconds */
static void
pump_until(gboolean *flag)
{
    gint64 start = g_get_monotonic_time();

    while (!*flag && g_get_monotonic_time() - start < 20 * G_USEC_PER_SEC) {
        g_main_context_iteration(NULL, FALSE);
        g_usleep(1000);
    }
    g_assert_true(*flag);
}

/* ========================================================================= */
/* Running a turn                                                            */
/* ========================================================================= */

typedef struct {
    gboolean           done;
    LcOutboundMessage *out;
    GError            *error;
} Turn;

static void
on_turn_finish(GObject *source, GAsyncResult *result, gpointer data)
{
    Turn *turn = data;

    turn->out = lc_session_process_message_finish(LC_SESSION(source), result,
                                                  &turn->error);
    turn->done = TRUE;
}

/* The last argv line the stand-in logged */
static gchar *
last_argv(Fixture *fx)
{
    g_autofree gchar *log_path = g_build_filename(fx->dir, "argv.log", NULL);
    g_autofree gchar *log = NULL;
    g_auto(GStrv) lines = NULL;
    guint n;

    g_assert_true(g_file_get_contents(log_path, &log, NULL, NULL));
    lines = g_strsplit(g_strchomp(log), "\n", -1);
    n = g_strv_length(lines);
    g_assert_cmpuint(n, >, 0);

    return g_strdup(lines[n - 1]);
}

/*
 * One whole turn on @session for message @message_id (NULL: a message
 * without an id).  Returns the argv line the CLI was started with; sets
 * *answered to whether the turn was answered.  A failed turn logs
 * warnings, which are not fatal here.
 */
static gchar *
run_turn(Fixture     *fx,
         LcSession   *session,
         const gchar *message_id,
         gboolean    *answered)
{
    g_autoptr(LcInboundMessage) msg = NULL;
    GLogLevelFlags old_fatal;
    Turn turn = { 0 };

    msg = lc_inbound_message_new("clawtilla", "operator", "operator", ROOM_A,
                                 NULL, "go on", 0);
    if (message_id != NULL)
        lc_inbound_message_set_message_id(msg, message_id);

    old_fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
    lc_session_process_message_async(session, msg, NULL, on_turn_finish,
                                     &turn);
    pump_until(&turn.done);
    g_log_set_always_fatal(old_fatal);

    if (answered != NULL)
        *answered = turn.error == NULL && turn.out != NULL &&
                    lc_session_get_last_turn_answered(session);
    g_clear_error(&turn.error);
    if (turn.out != NULL)
        lc_outbound_message_free(turn.out);

    return last_argv(fx);
}

/* A turn that must be answered */
static gchar *
run_ok(Fixture *fx, LcSession *session, const gchar *message_id)
{
    gboolean answered = FALSE;
    gchar *argv = run_turn(fx, session, message_id, &answered);

    g_assert_true(answered);
    return argv;
}

/* The record of @message_id in @key: its CLI id, or NULL for none */
static gchar *
record_of(Fixture *fx, const gchar *key, const gchar *message_id,
          gchar **login)
{
    g_autoptr(GError) error = NULL;
    gboolean found = FALSE;
    gchar *sid = NULL;
    gchar *got_login = NULL;
    gint64 at = 0;

    g_assert_true(lc_database_get_turn_record(fx->db, key, message_id,
                                              &found, &got_login, &sid, &at,
                                              &error));
    g_assert_no_error(error);
    if (!found) {
        g_assert_null(sid);
        g_assert_null(got_login);
        return NULL;
    }

    g_assert_cmpint(at, >, 0);
    if (login != NULL)
        *login = got_login;
    else
        g_free(got_login);
    return sid;
}

/* "--resume <sid>" as the stand-in logs it */
static gchar *
resume_of(const gchar *sid)
{
    return g_strdup_printf("--resume %s ", sid);
}

/* Does @argv resume exactly @sid (followed by a space or the end)? */
static gboolean
resumes(const gchar *argv, const gchar *sid)
{
    g_autofree gchar *padded = g_strdup_printf("%s ", argv);
    g_autofree gchar *want = resume_of(sid);

    return strstr(padded, want) != NULL;
}

static gboolean
forks(const gchar *argv)
{
    g_autofree gchar *padded = g_strdup_printf(" %s ", argv);

    return strstr(padded, " --fork-session ") != NULL;
}

/* ========================================================================= */
/* R1: one record per answered turn                                          */
/* ========================================================================= */

/*
 * One record per answered turn, keyed by the message it answered, with
 * the login that ran it and the id it left.  None for a failed turn,
 * none for a message without an id.  A turn a failover moved to a
 * fallback on another login records under the fallback's login.
 */
static void
test_records(gconstpointer data)
{
    Fixture fx;
    g_autofree gchar *sid1 = NULL;
    g_autofree gchar *sid3 = NULL;
    g_autofree gchar *login1 = NULL;
    g_autofree gchar *rec1 = NULL;
    g_autofree gchar *rec3 = NULL;
    g_autofree gchar *rec2 = NULL;
    g_autofree gchar *argv = NULL;
    gboolean answered = TRUE;
    LcSession *a;

    if (!fixture_open(&fx, data))
        return;

    a = lc_session_manager_get_or_create(fx.mgr, KEY_A);
    g_free(run_ok(&fx, a, "m-1"));
    sid1 = g_strdup(lc_session_get_ai_session_id(a));
    rec1 = record_of(&fx, KEY_A, "m-1", &login1);
    g_assert_cmpstr(rec1, ==, sid1);
    g_assert_cmpstr(login1, ==, fx.default_login);

    /* A failed turn: nothing recorded, the earlier record untouched */
    set_flag(&fx, "fail", TRUE);
    argv = run_turn(&fx, a, "m-2", &answered);
    g_assert_false(answered);
    set_flag(&fx, "fail", FALSE);
    rec2 = record_of(&fx, KEY_A, "m-2", NULL);
    g_assert_null(rec2);

    /* A message without an id: answered, nothing to key a record by */
    g_free(run_ok(&fx, a, NULL));

    g_free(run_ok(&fx, a, "m-3"));
    sid3 = g_strdup(lc_session_get_ai_session_id(a));
    g_assert_cmpstr(sid3, !=, sid1);
    rec3 = record_of(&fx, KEY_A, "m-3", NULL);
    g_assert_cmpstr(rec3, ==, sid3);

    g_clear_pointer(&rec1, g_free);
    rec1 = record_of(&fx, KEY_A, "m-1", NULL);
    g_assert_cmpstr(rec1, ==, sid1);

    fixture_close(&fx);
}

/*
 * A failover turn records under the login that ran it: the primary
 * (claude-code's default login) is on a usage limit, the fallback is
 * claude-code on a login of its own (a config directory, pay-per-use).
 */
static void
test_records_failover_login(gconstpointer data)
{
    Fixture fx;
    g_autoptr(LcFailoverEntry) primary = NULL;
    g_autoptr(LcFailoverEntry) fallback = NULL;
    g_autoptr(LcFailover) failover = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *alt = NULL;
    g_autofree gchar *alt_login = NULL;
    g_autofree gchar *login = NULL;
    g_autofree gchar *rec = NULL;
    LcSession *a;

    if (!fixture_open(&fx, data))
        return;

    alt = g_build_filename(fx.dir, "alt", NULL);
    g_assert_cmpint(g_mkdir(alt, 0700), ==, 0);
    alt_login = lc_session_login_key("claude-code", alt);

    primary = lc_failover_entry_new("claude-code", "sonnet", NULL, FALSE);
    /* A pay-per-use key: another sign-in to the same plan is refused */
    fallback = lc_failover_entry_new("claude-code", "sonnet", alt, TRUE);
    failover = lc_failover_new(primary);
    g_assert_true(lc_failover_add_fallback(failover, fallback, &error));
    g_assert_no_error(error);
    lc_session_manager_set_failover(fx.mgr, failover);

    set_flag(&fx, "limited", TRUE);
    a = lc_session_manager_get_or_create(fx.mgr, KEY_A);
    g_free(run_ok(&fx, a, "m-1"));
    g_assert_cmpint(lc_session_get_failover_index(a), ==, 1);

    rec = record_of(&fx, KEY_A, "m-1", &login);
    g_assert_cmpstr(rec, ==, lc_session_get_ai_session_id(a));
    g_assert_cmpstr(login, ==, alt_login);
    g_assert_cmpstr(login, !=, fx.default_login);

    fixture_close(&fx);
}

/* ========================================================================= */
/* R2: a fork resumes the recorded id with the fork flag, once               */
/* ========================================================================= */

/*
 * A fork at the latest message and one at an earlier message each
 * resume the recorded id with --fork-session; each forked session's
 * second turn resumes its own copy without the flag.  The source,
 * messaged after both forks, resumes its own id, without the flag, and
 * its records are what they were: a fork never writes to the source.
 */
static void
test_fork_native(gconstpointer data)
{
    Fixture fx;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *sid1 = NULL;
    g_autofree gchar *sid2 = NULL;
    g_autofree gchar *argv = NULL;
    g_autofree gchar *f1_copy = NULL;
    g_autofree gchar *f2_copy = NULL;
    g_autofree gchar *rec = NULL;
    const gchar *reason = "unset";
    LcSession *a;
    LcSession *f1;
    LcSession *f2;

    if (!fixture_open(&fx, data))
        return;

    a = lc_session_manager_get_or_create(fx.mgr, KEY_A);
    g_free(run_ok(&fx, a, "m-1"));
    sid1 = g_strdup(lc_session_get_ai_session_id(a));
    g_free(run_ok(&fx, a, "m-2"));
    sid2 = g_strdup(lc_session_get_ai_session_id(a));
    g_assert_cmpstr(sid1, !=, sid2);

    /* ---- At the latest message ---- */
    g_assert_true(lc_session_manager_fork(fx.mgr, KEY_A, "m-2", KEY_F1,
                                          NULL, NULL, &reason, &error));
    g_assert_no_error(error);
    g_assert_null(reason);

    f1 = lc_session_manager_get(fx.mgr, KEY_F1);
    g_assert_nonnull(f1);
    g_assert_true(lc_session_has_fork_seed(f1));
    /* Nothing of its own yet: the source's id is not this session's */
    g_assert_null(lc_session_get_ai_session_id(f1));

    argv = run_ok(&fx, f1, "f1-m-1");
    g_assert_true(resumes(argv, sid2));
    g_assert_true(forks(argv));
    g_clear_pointer(&argv, g_free);
    g_assert_false(lc_session_has_fork_seed(f1));
    f1_copy = g_strdup(lc_session_get_ai_session_id(f1));
    g_assert_true(g_str_has_prefix(f1_copy, "f-"));

    /* Its second turn resumes the copy, without the flag */
    argv = run_ok(&fx, f1, "f1-m-2");
    g_assert_true(resumes(argv, f1_copy));
    g_assert_false(forks(argv));
    g_clear_pointer(&argv, g_free);

    /* ---- At an earlier message ---- */
    reason = "unset";
    g_assert_true(lc_session_manager_fork(fx.mgr, KEY_A, "m-1", KEY_F2,
                                          NULL, NULL, &reason, &error));
    g_assert_no_error(error);
    g_assert_null(reason);
    f2 = lc_session_manager_get(fx.mgr, KEY_F2);
    g_assert_nonnull(f2);

    argv = run_ok(&fx, f2, "f2-m-1");
    g_assert_true(resumes(argv, sid1));
    g_assert_true(forks(argv));
    g_clear_pointer(&argv, g_free);
    f2_copy = g_strdup(lc_session_get_ai_session_id(f2));
    g_assert_true(g_str_has_prefix(f2_copy, "f-"));

    argv = run_ok(&fx, f2, "f2-m-2");
    g_assert_true(resumes(argv, f2_copy));
    g_assert_false(forks(argv));
    g_clear_pointer(&argv, g_free);

    /* ---- The source: its own id, no flag, its records unchanged ---- */
    argv = run_ok(&fx, a, "m-3");
    g_assert_true(resumes(argv, sid2));
    g_assert_false(forks(argv));
    g_clear_pointer(&argv, g_free);

    rec = record_of(&fx, KEY_A, "m-1", NULL);
    g_assert_cmpstr(rec, ==, sid1);
    g_clear_pointer(&rec, g_free);
    rec = record_of(&fx, KEY_A, "m-2", NULL);
    g_assert_cmpstr(rec, ==, sid2);
    g_clear_pointer(&rec, g_free);

    /* The forks' own turns are recorded under their own keys */
    g_assert_null(record_of(&fx, KEY_A, "f1-m-1", NULL));
    rec = record_of(&fx, KEY_F1, "f1-m-1", NULL);
    g_assert_cmpstr(rec, ==, f1_copy);
    g_clear_pointer(&rec, g_free);

    fixture_close(&fx);
}

/*
 * The fork's first turn fails: nothing is recorded, the forked session
 * still has no id of its own (a save could not put the source's under
 * its key), and the next turn tries the same fork again.
 */
static void
test_fork_retried_after_failure(gconstpointer data)
{
    Fixture fx;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *sid1 = NULL;
    g_autofree gchar *argv = NULL;
    g_autofree gchar *rec = NULL;
    const gchar *reason = NULL;
    gboolean answered = TRUE;
    LcSession *a;
    LcSession *f1;

    if (!fixture_open(&fx, data))
        return;

    a = lc_session_manager_get_or_create(fx.mgr, KEY_A);
    g_free(run_ok(&fx, a, "m-1"));
    sid1 = g_strdup(lc_session_get_ai_session_id(a));

    g_assert_true(lc_session_manager_fork(fx.mgr, KEY_A, "m-1", KEY_F1,
                                          NULL, NULL, &reason, &error));
    f1 = lc_session_manager_get(fx.mgr, KEY_F1);

    set_flag(&fx, "fail", TRUE);
    argv = run_turn(&fx, f1, "f1-m-1", &answered);
    set_flag(&fx, "fail", FALSE);
    g_assert_false(answered);
    g_assert_true(resumes(argv, sid1));
    g_assert_true(forks(argv));
    g_clear_pointer(&argv, g_free);
    g_assert_null(lc_session_get_ai_session_id(f1));
    g_assert_null(lc_session_get_persistent_session_id(f1));
    g_assert_true(lc_session_has_fork_seed(f1));
    rec = record_of(&fx, KEY_F1, "f1-m-1", NULL);
    g_assert_null(rec);

    argv = run_ok(&fx, f1, "f1-m-2");
    g_assert_true(resumes(argv, sid1));
    g_assert_true(forks(argv));
    g_assert_true(g_str_has_prefix(lc_session_get_ai_session_id(f1), "f-"));

    fixture_close(&fx);
}

/*
 * The fork's first turn is refused on a usage limit and a fallback on
 * another login answers it.  The source's id does not become the fork's:
 * the seed is still there, and back on the primary the next turn forks.
 * It used to resume the source without the flag, so the two conversations
 * were one.  Nor does a model change between the two turns lose the flag.
 */
static void
test_fork_after_failover(gconstpointer data)
{
    Fixture fx;
    g_autoptr(LcFailoverEntry) primary = NULL;
    g_autoptr(LcFailoverEntry) fallback = NULL;
    g_autoptr(LcFailover) failover = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *alt = NULL;
    g_autofree gchar *sid1 = NULL;
    g_autofree gchar *argv = NULL;
    const gchar *reason = NULL;
    LcSession *a;
    LcSession *f1;

    if (!fixture_open(&fx, data))
        return;

    a = lc_session_manager_get_or_create(fx.mgr, KEY_A);
    g_free(run_ok(&fx, a, "m-1"));
    sid1 = g_strdup(lc_session_get_ai_session_id(a));

    alt = g_build_filename(fx.dir, "alt", NULL);
    g_assert_cmpint(g_mkdir(alt, 0700), ==, 0);
    primary = lc_failover_entry_new("claude-code", "sonnet", NULL, FALSE);
    fallback = lc_failover_entry_new("claude-code", "sonnet", alt, TRUE);
    failover = lc_failover_new(primary);
    g_assert_true(lc_failover_add_fallback(failover, fallback, &error));
    g_assert_no_error(error);
    lc_session_manager_set_failover(fx.mgr, failover);

    g_assert_true(lc_session_manager_fork(fx.mgr, KEY_A, "m-1", KEY_F1,
                                          NULL, NULL, &reason, &error));
    f1 = lc_session_manager_get(fx.mgr, KEY_F1);

    set_flag(&fx, "limited", TRUE);
    g_free(run_ok(&fx, f1, "f1-m-1"));
    set_flag(&fx, "limited", FALSE);
    g_assert_cmpint(lc_session_get_failover_index(f1), ==, 1);
    g_assert_true(lc_session_has_fork_seed(f1));
    g_assert_null(lc_session_get_persistent_session_id(f1));

    /* The hold ends: the primary takes the next turn. */
    lc_failover_note_success(failover, 0);
    argv = run_ok(&fx, f1, "f1-m-2");
    g_assert_cmpint(lc_session_get_failover_index(f1), ==, 0);
    g_assert_true(resumes(argv, sid1));
    g_assert_true(forks(argv));
    g_assert_true(g_str_has_prefix(lc_session_get_ai_session_id(f1), "f-"));

    fixture_close(&fx);
}

/*
 * The same for a client replaced within one login, by a change of model
 * after a fork turn that failed.
 */
static void
test_fork_after_model_change(gconstpointer data)
{
    Fixture fx;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *sid1 = NULL;
    g_autofree gchar *argv = NULL;
    const gchar *reason = NULL;
    gboolean answered = TRUE;
    LcSession *a;
    LcSession *f1;

    if (!fixture_open(&fx, data))
        return;

    a = lc_session_manager_get_or_create(fx.mgr, KEY_A);
    g_free(run_ok(&fx, a, "m-1"));
    sid1 = g_strdup(lc_session_get_ai_session_id(a));
    g_assert_true(lc_session_manager_fork(fx.mgr, KEY_A, "m-1", KEY_F1,
                                          NULL, NULL, &reason, &error));
    f1 = lc_session_manager_get(fx.mgr, KEY_F1);

    set_flag(&fx, "fail", TRUE);
    g_free(run_turn(&fx, f1, "f1-m-1", &answered));
    set_flag(&fx, "fail", FALSE);
    g_assert_false(answered);

    lc_session_swap_cli_client(f1, "opus", "claude-code");
    argv = run_ok(&fx, f1, "f1-m-2");
    g_assert_true(resumes(argv, sid1));
    g_assert_true(forks(argv));

    fixture_close(&fx);
}

/*
 * A fork made while the new key's session is parked before its first
 * turn keeps the seed: the key comes back and its first turn forks.
 */
static void
test_fork_survives_parking(gconstpointer data)
{
    Fixture fx;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *sid1 = NULL;
    g_autofree gchar *argv = NULL;
    const gchar *reason = NULL;
    LcSession *a;
    LcSession *f1;

    if (!fixture_open(&fx, data))
        return;

    /* Two slots: A and the fork; a third key parks the fork */
    g_clear_object(&fx.mgr);
    fx.mgr = lc_session_manager_new(2, -1, "sonnet", "sys", fx.dir);
    lc_session_manager_set_database(fx.mgr, fx.db);

    a = lc_session_manager_get_or_create(fx.mgr, KEY_A);
    g_free(run_ok(&fx, a, "m-1"));
    sid1 = g_strdup(lc_session_get_ai_session_id(a));

    g_assert_true(lc_session_manager_fork(fx.mgr, KEY_A, "m-1", KEY_F1,
                                          NULL, NULL, &reason, &error));
    g_assert_nonnull(lc_session_manager_get(fx.mgr, KEY_F1));

    /* A is used after the fork, so the fork is the least recently used */
    g_assert_true(lc_session_manager_get_or_create(fx.mgr, KEY_A) == a);
    g_assert_nonnull(lc_session_manager_get_or_create(fx.mgr, KEY_F2));
    g_assert_null(lc_session_manager_get(fx.mgr, KEY_F1));

    /* Back: drop F2 to make room, and the seed comes with the key */
    g_assert_true(lc_session_manager_drop(fx.mgr, KEY_F2, &reason, &error));
    f1 = lc_session_manager_get_or_create(fx.mgr, KEY_F1);
    g_assert_nonnull(f1);
    g_assert_true(lc_session_has_fork_seed(f1));

    argv = run_ok(&fx, f1, "f1-m-1");
    g_assert_true(resumes(argv, sid1));
    g_assert_true(forks(argv));

    fixture_close(&fx);
}

/* ========================================================================= */
/* R3: every reason a fork is not native                                     */
/* ========================================================================= */

/* What the login judge in the test answers */
static const gchar *
judge_login(LcSessionManager *manager, const gchar *login, gpointer data)
{
    (void)manager;
    (void)login;

    return (const gchar *)data;
}

/*
 * Each reason reachable, as its own string: no_record (no such message,
 * a failed turn, and no database at all), busy (the source mid-turn),
 * login_gone and cli_cannot_fork (from the login judge), and an
 * existing new_key, which is "invalid" with an error.  None of them
 * creates the new session.
 */
static void
test_fork_unavailable(gconstpointer data)
{
    Fixture fx;
    g_autoptr(LcSessionManager) bare = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(LcInboundMessage) msg = NULL;
    g_autofree gchar *argv = NULL;
    const gchar *reason = NULL;
    gboolean answered = TRUE;
    Turn turn = { 0 };
    GLogLevelFlags old_fatal;
    LcSession *a;

    if (!fixture_open(&fx, data))
        return;

    a = lc_session_manager_get_or_create(fx.mgr, KEY_A);
    g_free(run_ok(&fx, a, "m-1"));

    /* no_record: a message nobody answered */
    g_assert_false(lc_session_manager_fork(fx.mgr, KEY_A, "m-none", KEY_F1,
                                           NULL, NULL, &reason, &error));
    g_assert_no_error(error);
    g_assert_cmpstr(reason, ==, "no_record");
    g_assert_cmpstr(reason, ==, LC_SESSION_FORK_NO_RECORD);

    /* no_record: a turn that failed */
    set_flag(&fx, "fail", TRUE);
    argv = run_turn(&fx, a, "m-2", &answered);
    set_flag(&fx, "fail", FALSE);
    g_assert_false(answered);
    g_assert_false(lc_session_manager_fork(fx.mgr, KEY_A, "m-2", KEY_F1,
                                           NULL, NULL, &reason, &error));
    g_assert_cmpstr(reason, ==, "no_record");

    /* login_gone and cli_cannot_fork: the judge's word, passed on */
    g_assert_false(lc_session_manager_fork(fx.mgr, KEY_A, "m-1", KEY_F1,
                                           judge_login,
                                           (gpointer)LC_SESSION_FORK_LOGIN_GONE,
                                           &reason, &error));
    g_assert_cmpstr(reason, ==, "login_gone");
    g_assert_false(lc_session_manager_fork(fx.mgr, KEY_A, "m-1", KEY_F1,
                                           judge_login,
                                           (gpointer)LC_SESSION_FORK_CLI_CANNOT_FORK,
                                           &reason, &error));
    g_assert_cmpstr(reason, ==, "cli_cannot_fork");

    /* invalid: the new key is the source's, or already a session */
    g_assert_false(lc_session_manager_fork(fx.mgr, KEY_A, "m-1", KEY_A,
                                           NULL, NULL, &reason, &error));
    g_assert_cmpstr(reason, ==, "invalid");
    g_assert_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID);
    g_clear_error(&error);
    g_assert_nonnull(lc_session_manager_get_or_create(fx.mgr, KEY_F2));
    g_assert_false(lc_session_manager_fork(fx.mgr, KEY_A, "m-1", KEY_F2,
                                           NULL, NULL, &reason, &error));
    g_assert_cmpstr(reason, ==, "invalid");
    g_assert_nonnull(strstr(error->message, "already exists"));
    g_clear_error(&error);

    /* None of the refusals made the session */
    g_assert_null(lc_session_manager_get(fx.mgr, KEY_F1));

    /* busy: the source mid-turn.  A turn is started and not waited for. */
    msg = lc_inbound_message_new("clawtilla", "operator", "operator", ROOM_A,
                                 NULL, "go on", 0);
    lc_inbound_message_set_message_id(msg, "m-3");
    old_fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
    lc_session_process_message_async(a, msg, NULL, on_turn_finish, &turn);
    g_assert_true(lc_session_is_busy(a));
    g_assert_false(lc_session_manager_fork(fx.mgr, KEY_A, "m-1", KEY_F1,
                                           NULL, NULL, &reason, &error));
    g_assert_no_error(error);
    g_assert_cmpstr(reason, ==, "busy");
    pump_until(&turn.done);
    g_log_set_always_fatal(old_fatal);
    g_clear_error(&turn.error);
    if (turn.out != NULL)
        lc_outbound_message_free(turn.out);

    /* Idle again, the same fork is native */
    g_assert_true(lc_session_manager_fork(fx.mgr, KEY_A, "m-1", KEY_F1,
                                          NULL, NULL, &reason, &error));
    g_assert_no_error(error);

    /* no_record: a manager without a session database has no records */
    bare = lc_session_manager_new(10, -1, "sonnet", "sys", fx.dir);
    g_assert_false(lc_session_manager_fork(bare, KEY_A, "m-1", KEY_F1,
                                           NULL, NULL, &reason, &error));
    g_assert_no_error(error);
    g_assert_cmpstr(reason, ==, "no_record");

    fixture_close(&fx);
}

/* ========================================================================= */
/* R4: the bound and the drop                                                */
/* ========================================================================= */

/*
 * session.fork_history keeps the newest N records of a session and
 * prunes the oldest in the same write; another session's records are
 * its own.  A drop removes every record of the dropped session and none
 * of another's.  0 records nothing.
 */
static void
test_prune_and_drop(gconstpointer data)
{
    Fixture fx;
    g_autoptr(GError) error = NULL;
    const gchar *reason = NULL;
    LcSession *a;
    LcSession *b;
    guint i;

    if (!fixture_open(&fx, data))
        return;

    lc_session_manager_set_fork_history(fx.mgr, 3);
    g_assert_cmpuint(lc_session_manager_get_fork_history(fx.mgr), ==, 3);

    a = lc_session_manager_get_or_create(fx.mgr, KEY_A);
    b = lc_session_manager_get_or_create(fx.mgr, KEY_F2);
    g_free(run_ok(&fx, b, "b-1"));

    for (i = 1; i <= 5; i++) {
        g_autofree gchar *id = g_strdup_printf("m-%u", i);

        g_free(run_ok(&fx, a, id));
    }

    /* The newest three are kept, the two oldest pruned */
    for (i = 1; i <= 5; i++) {
        g_autofree gchar *id = g_strdup_printf("m-%u", i);
        g_autofree gchar *rec = record_of(&fx, KEY_A, id, NULL);

        if (i <= 2)
            g_assert_null(rec);
        else
            g_assert_nonnull(rec);
    }
    {
        g_autofree gchar *rec = record_of(&fx, KEY_F2, "b-1", NULL);

        g_assert_nonnull(rec);
    }

    /* The direct write honours the bound too: keep 1 leaves one */
    g_assert_true(lc_database_add_turn_record(fx.db, KEY_A, fx.default_login,
                                              "m-6", "s-direct",
                                              1750000000, 1, &error));
    g_assert_no_error(error);
    for (i = 3; i <= 5; i++) {
        g_autofree gchar *id = g_strdup_printf("m-%u", i);
        g_autofree gchar *rec = record_of(&fx, KEY_A, id, NULL);

        g_assert_null(rec);
    }
    {
        g_autofree gchar *rec = record_of(&fx, KEY_A, "m-6", NULL);

        g_assert_cmpstr(rec, ==, "s-direct");
    }

    /* The drop takes every record of A, and none of B's */
    g_free(run_ok(&fx, a, "m-7"));
    g_assert_true(lc_session_manager_drop(fx.mgr, KEY_A, &reason, &error));
    g_assert_no_error(error);
    {
        g_autofree gchar *r6 = record_of(&fx, KEY_A, "m-6", NULL);
        g_autofree gchar *r7 = record_of(&fx, KEY_A, "m-7", NULL);
        g_autofree gchar *rb = record_of(&fx, KEY_F2, "b-1", NULL);

        g_assert_null(r6);
        g_assert_null(r7);
        g_assert_nonnull(rb);
    }

    /* fork_history 0: nothing recorded */
    lc_session_manager_set_fork_history(fx.mgr, 0);
    g_free(run_ok(&fx, b, "b-2"));
    {
        g_autofree gchar *rec = record_of(&fx, KEY_F2, "b-2", NULL);

        g_assert_null(rec);
    }

    fixture_close(&fx);
}

/* ========================================================================= */
/* main                                                                      */
/* ========================================================================= */

int
main(int argc, char *argv[])
{
    static const gchar * const backends[] = { "sqlite", "postgres", NULL };
    guint i;

    g_test_init(&argc, &argv, NULL);

    for (i = 0; backends[i] != NULL; i++) {
        g_autofree gchar *records = NULL;
        g_autofree gchar *failover = NULL;
        g_autofree gchar *native = NULL;
        g_autofree gchar *retried = NULL;
        g_autofree gchar *parked = NULL;
        g_autofree gchar *unavailable = NULL;
        g_autofree gchar *prune = NULL;

        records = g_strdup_printf("/session-fork/%s/records", backends[i]);
        failover = g_strdup_printf("/session-fork/%s/records-failover-login",
                                   backends[i]);
        native = g_strdup_printf("/session-fork/%s/native", backends[i]);
        retried = g_strdup_printf("/session-fork/%s/retried-after-failure",
                                  backends[i]);
        parked = g_strdup_printf("/session-fork/%s/survives-parking",
                                 backends[i]);
        unavailable = g_strdup_printf("/session-fork/%s/unavailable",
                                      backends[i]);
        prune = g_strdup_printf("/session-fork/%s/prune-and-drop",
                                backends[i]);

        g_test_add_data_func(records, backends[i], test_records);
        g_test_add_data_func(failover, backends[i],
                             test_records_failover_login);
        g_test_add_data_func(native, backends[i], test_fork_native);
        g_test_add_data_func(retried, backends[i],
                             test_fork_retried_after_failure);
        g_test_add_data_func(parked, backends[i], test_fork_survives_parking);
        {
            g_autofree gchar *over = g_strdup_printf(
                "/session-fork/%s/after-failover", backends[i]);
            g_autofree gchar *model = g_strdup_printf(
                "/session-fork/%s/after-model-change", backends[i]);

            g_test_add_data_func(over, backends[i], test_fork_after_failover);
            g_test_add_data_func(model, backends[i],
                                 test_fork_after_model_change);
        }
        g_test_add_data_func(unavailable, backends[i], test_fork_unavailable);
        g_test_add_data_func(prune, backends[i], test_prune_and_drop);
    }

    return g_test_run();
}
