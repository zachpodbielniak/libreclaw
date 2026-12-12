/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-session-drop.c - Explicit session keys and dropping one session
 *
 * VENTURE #153.  clawtilla gives one agent any number of "session rooms",
 * each its own conversation even under agent routing, and resets one of
 * them without touching the rest.  libreclaw's half:
 *
 *   - a message may name its session outright (session_key), and two
 *     such sessions on one agent run their turns side by side, each in
 *     its own room;
 *   - lc_session_manager_drop() forgets one session -- memory, the
 *     session database, sessions.yaml, the archive -- and the key's next
 *     message starts a fresh CLI session rather than --resume-ing the old
 *     one, including after a restart.
 *
 * The turns run against a stand-in for claude (CLAUDE_CODE_PATH) that
 * appends its argv to a log, which is the only honest way to see whether
 * --resume was passed.
 */

#include "libreclaw.h"
#include "session/lc-session-manager-private.h"
#include <ai-glib.h>
#include <glib/gstdio.h>
#include <sqlite3.h>
#include <string.h>

/*
 * The stand-in.  Every run appends one argv line to $d/argv.log and
 * answers with a fresh session id (s-<pid>), the way a real CLI
 * names a new conversation.  In "barrier" mode it first records the room
 * it was started for and waits -- up to ten seconds -- until two runs
 * are in flight at once, so the test can see two turns mid-flight
 * together.
 */
#define FAKE_CLAUDE                                                            \
    "#!/bin/sh\n"                                                              \
    "d='%s'\n"                                                                 \
    "cat > /dev/null\n"                                                        \
    "echo \"$*\" >> \"$d/argv.log\"\n"                                         \
    "if [ -f \"$d/barrier\" ]; then\n"                                         \
    "  echo \"$CLAWTILLA_ROOM_ID\" > \"$d/started.$$\"\n"                      \
    "  i=0\n"                                                                  \
    "  while [ \"$(ls \"$d\" | grep -c '^started\\.')\" -lt 2 ] && [ $i -lt 1000 ]; do\n" \
    "    sleep 0.01; i=$((i + 1))\n"                                           \
    "  done\n"                                                                 \
    "  both=$(ls \"$d\" | grep -c '^started\\.')\n"                            \
    "else\n"                                                                   \
    "  both=0\n"                                                               \
    "fi\n"                                                                     \
    "sid=\"s-$$\"\n"                                                           \
    "echo \"{\\\"type\\\":\\\"system\\\",\\\"subtype\\\":\\\"init\\\",\\\"session_id\\\":\\\"$sid\\\"}\"\n" \
    "echo \"{\\\"type\\\":\\\"assistant\\\",\\\"message\\\":{\\\"content\\\":[{\\\"type\\\":\\\"text\\\",\\\"text\\\":\\\"room=$CLAWTILLA_ROOM_ID both=$both\\\"}]}}\"\n" \
    "echo \"{\\\"type\\\":\\\"result\\\",\\\"subtype\\\":\\\"success\\\",\\\"result\\\":\\\"room=$CLAWTILLA_ROOM_ID both=$both\\\",\\\"session_id\\\":\\\"$sid\\\",\\\"usage\\\":{\\\"input_tokens\\\":1,\\\"output_tokens\\\":1}}\"\n"

#define KEY_A    "clawtilla:session:chief:01a:operator"
#define KEY_B    "clawtilla:session:chief:01b:operator"
#define KEY_MAIN "clawtilla:agent"

/* ========================================================================= */
/* Fixture                                                                   */
/* ========================================================================= */

typedef struct {
    gchar            *dir;
    gchar            *old_path;
    gchar            *db_path;
    LcSessionManager *mgr;
    LcDatabase       *db;
} Fixture;

static void
fixture_setup(Fixture *fx, gconstpointer data)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *cli = NULL;
    g_autofree gchar *script = NULL;

    (void)data;

    memset(fx, 0, sizeof(*fx));
    fx->dir = g_dir_make_tmp("lc-session-drop-XXXXXX", &error);
    g_assert_no_error(error);

    cli = g_build_filename(fx->dir, "claude", NULL);
    script = g_strdup_printf(FAKE_CLAUDE, fx->dir);
    g_assert_true(g_file_set_contents(cli, script, -1, NULL));
    g_assert_cmpint(g_chmod(cli, 0700), ==, 0);

    fx->old_path = g_strdup(g_getenv("CLAUDE_CODE_PATH"));
    g_setenv("CLAUDE_CODE_PATH", cli, TRUE);

    fx->db_path = g_build_filename(fx->dir, "libreclaw.db", NULL);
    fx->mgr = lc_session_manager_new(10, -1, "sonnet", "sys", fx->dir);
}

/* Removes everything the fixture's directory gathered, files only. */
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

static void
fixture_teardown(Fixture *fx, gconstpointer data)
{
    (void)data;

    g_clear_object(&fx->mgr);
    if (fx->db != NULL)
        lc_database_close(fx->db);
    g_clear_object(&fx->db);

    remove_tree_files(fx->dir);
    g_rmdir(fx->dir);

    if (fx->old_path != NULL)
        g_setenv("CLAUDE_CODE_PATH", fx->old_path, TRUE);
    else
        g_unsetenv("CLAUDE_CODE_PATH");

    g_free(fx->old_path);
    g_free(fx->db_path);
    g_free(fx->dir);
}

/* Opens the fixture's SQLite database and gives it to @mgr. */
static void
use_sqlite(Fixture *fx, LcSessionManager *mgr)
{
    g_autoptr(GError) error = NULL;

    if (fx->db == NULL) {
        fx->db = LC_DATABASE(lc_sqlite_database_new());
        g_assert_true(lc_database_open(fx->db, fx->db_path, &error));
        g_assert_no_error(error);
    }
    lc_session_manager_set_database(mgr, fx->db);
}

/* A session that has reached its backend: it has an id to resume. */
static LcSession *
seed(LcSessionManager *mgr, const gchar *key, const gchar *sid,
     const gchar *room)
{
    LcSession *session;

    session = lc_session_manager_get_or_create(mgr, key);
    g_assert_nonnull(session);
    lc_session_set_ai_session_id(session, sid);
    lc_session_set_channel(session, "clawtilla");
    lc_session_set_room(session, room);
    lc_session_set_sender(session, "operator");
    lc_session_set_prompt_preview(session, room);
    lc_session_set_created_at(session, 1750000000);
    return session;
}

/* Pumps the default context until *flag or fifteen seconds. */
static void
pump_until(gboolean *flag)
{
    gint64 start = g_get_monotonic_time();

    while (!*flag && g_get_monotonic_time() - start < 15 * G_USEC_PER_SEC) {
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

/* Starts one turn on @session for a message in @room; does not wait. */
static void
start_turn(LcSession *session, const gchar *room, Turn *turn)
{
    g_autoptr(LcInboundMessage) msg = NULL;

    msg = lc_inbound_message_new("clawtilla", "operator", "operator", room,
                                 NULL, "go on", 0);
    lc_session_process_message_async(session, msg, NULL, on_turn_finish,
                                     turn);
}

/* One whole turn; returns the argv line the CLI was started with. */
static gchar *
run_turn(Fixture *fx, LcSession *session, const gchar *room)
{
    Turn turn = { 0 };
    g_autofree gchar *log_path = NULL;
    g_autofree gchar *log = NULL;
    g_auto(GStrv) lines = NULL;
    guint n;

    start_turn(session, room, &turn);
    pump_until(&turn.done);
    g_assert_no_error(turn.error);
    g_assert_nonnull(turn.out);
    lc_outbound_message_free(turn.out);

    log_path = g_build_filename(fx->dir, "argv.log", NULL);
    g_assert_true(g_file_get_contents(log_path, &log, NULL, NULL));
    lines = g_strsplit(g_strchomp(log), "\n", -1);
    n = g_strv_length(lines);
    g_assert_cmpuint(n, >, 0);

    return g_strdup(lines[n - 1]);
}

/* ========================================================================= */
/* Two explicit sessions, mid-turn at once                                   */
/* ========================================================================= */

typedef struct {
    LcSession *session;
    gchar     *room;
} Started;

static void
on_turn_started(LcSession *session, LcInboundMessage *msg, gpointer data)
{
    GPtrArray *started = data;
    Started   *s = g_new0(Started, 1);

    s->session = session;
    s->room = g_strdup(lc_inbound_message_get_room_id(msg));
    g_ptr_array_add(started, s);
}

static void
started_free(gpointer data)
{
    Started *s = data;

    g_free(s->room);
    g_free(s);
}

/*
 * Two session rooms on one agent in agent mode: the router gives two
 * keys, the manager two sessions, and with both turns in flight at once
 * each turn reports its own room -- through turn-started (what drives
 * typing frames) and through CLAWTILLA_ROOM_ID inside the CLI.  The
 * shared-scalar trap would be one room, last writer wins, read by both.
 */
static void
test_two_sessions_mid_turn(Fixture *fx, gconstpointer data)
{
    g_autoptr(LcRouter) router = lc_router_new(LC_ROUTING_MODE_AGENT);
    g_autoptr(LcInboundMessage) msg_a = NULL;
    g_autoptr(LcInboundMessage) msg_b = NULL;
    g_autoptr(GPtrArray) started = NULL;
    g_autofree gchar *key_a = NULL;
    g_autofree gchar *key_b = NULL;
    g_autofree gchar *barrier = NULL;
    LcSession *a;
    LcSession *b;
    Turn turn_a = { 0 };
    Turn turn_b = { 0 };
    guint i;

    (void)data;

    barrier = g_build_filename(fx->dir, "barrier", NULL);
    g_assert_true(g_file_set_contents(barrier, "", 0, NULL));

    msg_a = lc_inbound_message_new("clawtilla", "operator", NULL,
                                   "session:chief:01a", NULL, "a", 0);
    lc_inbound_message_set_session_key(msg_a, KEY_A);
    msg_b = lc_inbound_message_new("clawtilla", "operator", NULL,
                                   "session:chief:01b", NULL, "b", 0);
    lc_inbound_message_set_session_key(msg_b, KEY_B);

    key_a = lc_router_resolve_session_key(router, msg_a);
    key_b = lc_router_resolve_session_key(router, msg_b);
    g_assert_cmpstr(key_a, ==, KEY_A);
    g_assert_cmpstr(key_b, ==, KEY_B);

    a = lc_session_manager_get_for_message(fx->mgr, key_a);
    b = lc_session_manager_get_for_message(fx->mgr, key_b);
    g_assert_nonnull(a);
    g_assert_nonnull(b);
    g_assert_true(a != b);

    started = g_ptr_array_new_with_free_func(started_free);
    g_signal_connect(a, "turn-started", G_CALLBACK(on_turn_started), started);
    g_signal_connect(b, "turn-started", G_CALLBACK(on_turn_started), started);

    lc_session_process_message_async(a, msg_a, NULL, on_turn_finish, &turn_a);
    lc_session_process_message_async(b, msg_b, NULL, on_turn_finish, &turn_b);
    pump_until(&turn_a.done);
    pump_until(&turn_b.done);

    g_assert_no_error(turn_a.error);
    g_assert_no_error(turn_b.error);

    /* Each saw the other in flight (both=2), and named its own room */
    g_assert_cmpstr(lc_outbound_message_get_body(turn_a.out), ==,
                    "room=session:chief:01a both=2");
    g_assert_cmpstr(lc_outbound_message_get_body(turn_b.out), ==,
                    "room=session:chief:01b both=2");

    /* turn-started: one per session, each with its own room */
    g_assert_cmpuint(started->len, ==, 2);
    for (i = 0; i < started->len; i++) {
        Started *s = g_ptr_array_index(started, i);

        g_assert_cmpstr(s->room, ==,
                        s->session == a ? "session:chief:01a"
                                        : "session:chief:01b");
    }

    lc_outbound_message_free(turn_a.out);
    lc_outbound_message_free(turn_b.out);
    g_signal_handlers_disconnect_by_data(a, started);
    g_signal_handlers_disconnect_by_data(b, started);
}

/* ========================================================================= */
/* Dropping                                                                  */
/* ========================================================================= */

/* The stored row for @key, read straight from the SQLite file. */
static void
sqlite_row(const gchar *db_path, const gchar *key, gboolean *present,
           gint *active, gchar **ai_session_id, gchar **room)
{
    sqlite3 *db = NULL;
    sqlite3_stmt *stmt = NULL;

    *present = FALSE;
    *active = -1;
    *ai_session_id = NULL;
    *room = NULL;

    g_assert_cmpint(sqlite3_open_v2(db_path, &db, SQLITE_OPEN_READONLY, NULL),
                    ==, SQLITE_OK);
    g_assert_cmpint(sqlite3_prepare_v2(db,
        "SELECT active, ai_session_id, room FROM sessions "
        "WHERE session_key = ?", -1, &stmt, NULL), ==, SQLITE_OK);
    sqlite3_bind_text(stmt, 1, key, -1, SQLITE_TRANSIENT);
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        *present = TRUE;
        *active = sqlite3_column_int(stmt, 0);
        *ai_session_id = g_strdup((const gchar *)sqlite3_column_text(stmt, 1));
        *room = g_strdup((const gchar *)sqlite3_column_text(stmt, 2));
    }
    sqlite3_finalize(stmt);
    sqlite3_close(db);
}

static guint
sqlite_archived_count(const gchar *db_path, const gchar *key)
{
    sqlite3 *db = NULL;
    sqlite3_stmt *stmt = NULL;
    guint n = 0;

    g_assert_cmpint(sqlite3_open_v2(db_path, &db, SQLITE_OPEN_READONLY, NULL),
                    ==, SQLITE_OK);
    g_assert_cmpint(sqlite3_prepare_v2(db,
        "SELECT COUNT(*) FROM archived_sessions WHERE key = ?",
        -1, &stmt, NULL), ==, SQLITE_OK);
    sqlite3_bind_text(stmt, 1, key, -1, SQLITE_TRANSIENT);
    if (sqlite3_step(stmt) == SQLITE_ROW)
        n = (guint)sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);
    sqlite3_close(db);

    return n;
}

/* Is @key among the rows lc_database_load_sessions() would restore? */
static gboolean
db_restores(LcDatabase *db, const gchar *key)
{
    g_autoptr(GError) error = NULL;
    GPtrArray *rows;
    gboolean found = FALSE;
    guint i;

    rows = lc_database_load_sessions(db, &error);
    g_assert_no_error(error);
    for (i = 0; i < rows->len; i++) {
        LcDbSession *row = g_ptr_array_index(rows, i);

        if (g_strcmp0(row->session_key, key) == 0)
            found = TRUE;
    }
    g_ptr_array_unref(rows);
    return found;
}

static gboolean
db_archives(LcDatabase *db, const gchar *key)
{
    g_autoptr(GError) error = NULL;
    GPtrArray *rows;
    gboolean found = FALSE;
    guint i;

    rows = lc_database_load_archived_sessions(db, &error);
    g_assert_no_error(error);
    for (i = 0; i < rows->len; i++) {
        LcDbArchivedSession *row = g_ptr_array_index(rows, i);

        if (g_strcmp0(row->key, key) == 0)
            found = TRUE;
    }
    g_ptr_array_unref(rows);
    return found;
}

static void
on_removed(LcSessionManager *mgr, const gchar *key, gpointer data)
{
    GPtrArray *removed = data;

    (void)mgr;
    g_ptr_array_add(removed, g_strdup(key));
}

/*
 * R3 against any database: A (live, with an archived conversation too)
 * is dropped from memory and storage; B and the agent-mode main session
 * are untouched, in memory and after a reload.
 */
static void
check_drop_in_database(Fixture *fx, LcDatabase *db)
{
    g_autoptr(LcSessionManager) reloaded = NULL;
    g_autoptr(GPtrArray) removed = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GError) error = NULL;
    const gchar *reason = "unset";
    LcSession *a;

    lc_session_manager_set_database(fx->mgr, db);

    /* A has an earlier conversation in the archive, then a current one */
    a = seed(fx->mgr, KEY_A, "sid-a-old", "session:chief:01a");
    lc_session_manager_archive_session(fx->mgr, KEY_A);
    lc_session_set_ai_session_id(a, "sid-a");
    seed(fx->mgr, KEY_B, "sid-b", "session:chief:01b");
    seed(fx->mgr, KEY_MAIN, "sid-main", "dm:chief:operator");

    g_assert_true(lc_session_manager_save_sessions(fx->mgr, &error));
    g_assert_no_error(error);
    g_assert_true(db_restores(db, KEY_A));
    g_assert_true(db_archives(db, KEY_A));

    g_signal_connect(fx->mgr, "session-removed", G_CALLBACK(on_removed),
                     removed);

    g_assert_true(lc_session_manager_drop(fx->mgr, KEY_A, &reason, &error));
    g_assert_no_error(error);
    g_assert_null(reason);

    /* Memory */
    g_assert_null(lc_session_manager_get(fx->mgr, KEY_A));
    g_assert_cmpstr(lc_session_get_ai_session_id(
                        lc_session_manager_get(fx->mgr, KEY_B)), ==, "sid-b");
    g_assert_cmpstr(lc_session_get_ai_session_id(
                        lc_session_manager_get(fx->mgr, KEY_MAIN)), ==,
                    "sid-main");
    g_assert_cmpuint(removed->len, ==, 1);
    g_assert_cmpstr(g_ptr_array_index(removed, 0), ==, KEY_A);

    /* Storage: A neither restored nor archived; the others are */
    g_assert_false(db_restores(db, KEY_A));
    g_assert_false(db_archives(db, KEY_A));
    g_assert_true(db_restores(db, KEY_B));
    g_assert_true(db_restores(db, KEY_MAIN));

    /*
     * The in-memory archive too: a later save writes the archive from
     * memory, at a newer generation, so an entry left there would come
     * back in storage on the very next save.
     */
    {
        gchar *list = lc_session_manager_format_sessions(fx->mgr);

        g_assert_null(strstr(list, "sid-a-old"));
        g_free(list);
    }
    g_assert_true(lc_session_manager_save_sessions(fx->mgr, &error));
    g_assert_no_error(error);
    g_assert_false(db_archives(db, KEY_A));
    g_assert_false(db_restores(db, KEY_A));

    /* A fresh manager on the same database agrees */
    reloaded = lc_session_manager_new(10, -1, "sonnet", "sys", fx->dir);
    lc_session_manager_set_database(reloaded, db);
    g_assert_true(lc_session_manager_load_sessions(reloaded, &error));
    g_assert_no_error(error);
    /*
     * A load restores every row parked (0.33.0), so what a key holds
     * shows when its next message resumes it: the dropped key starts
     * fresh, the others come back with their conversations.
     */
    g_assert_null(lc_session_get_ai_session_id(
                      lc_session_manager_get_or_create(reloaded, KEY_A)));
    g_assert_cmpstr(lc_session_get_ai_session_id(
                        lc_session_manager_get_or_create(reloaded, KEY_B)),
                    ==, "sid-b");
    g_assert_cmpstr(lc_session_get_ai_session_id(
                        lc_session_manager_get_or_create(reloaded,
                                                         KEY_MAIN)),
                    ==, "sid-main");

    /* Again: there is nothing left, which is "absent", not a failure */
    reason = NULL;
    g_assert_false(lc_session_manager_drop(fx->mgr, KEY_A, &reason, &error));
    g_assert_no_error(error);
    g_assert_cmpstr(reason, ==, LC_SESSION_DROP_ABSENT);
    g_assert_cmpuint(removed->len, ==, 1);

    g_signal_handlers_disconnect_by_data(fx->mgr, removed);
}

/* R3, SQLite, and what is left of the row: a scrubbed tombstone */
static void
test_drop_sqlite(Fixture *fx, gconstpointer data)
{
    gboolean present;
    gint active;
    g_autofree gchar *sid = NULL;
    g_autofree gchar *room = NULL;

    (void)data;

    use_sqlite(fx, fx->mgr);
    check_drop_in_database(fx, fx->db);

    sqlite_row(fx->db_path, KEY_A, &present, &active, &sid, &room);
    g_assert_true(present);
    g_assert_cmpint(active, ==, 0);
    g_assert_cmpstr(sid, ==, "");
    g_assert_null(room);
    g_assert_cmpuint(sqlite_archived_count(fx->db_path, KEY_A), ==, 0);
}

/*
 * R3, PostgreSQL.  Needs LIBRECLAW_TEST_PG_CONNSTR, like
 * test-postgres-database; skipped without it.  The session tables are
 * emptied first, as that suite does.
 */
static void
test_drop_postgres(Fixture *fx, gconstpointer data)
{
    const gchar *connstr = g_getenv("LIBRECLAW_TEST_PG_CONNSTR");
    g_autoptr(GError) error = NULL;

    (void)data;

    if (connstr == NULL || connstr[0] == '\0') {
        g_test_skip("LIBRECLAW_TEST_PG_CONNSTR not set");
        return;
    }

    fx->db = LC_DATABASE(lc_postgres_database_new());
    g_assert_true(lc_database_open(fx->db, connstr, &error));
    g_assert_no_error(error);
    g_assert_true(lc_database_exec(fx->db,
        "DELETE FROM sessions; DELETE FROM archived_sessions; "
        "DELETE FROM metadata WHERE key = 'session_archive_generation'",
        &error));
    g_assert_no_error(error);

    check_drop_in_database(fx, fx->db);
}

/* R3, file mode: sessions.yaml loses A and keeps B */
static void
test_drop_file(Fixture *fx, gconstpointer data)
{
    g_autoptr(LcSessionManager) reloaded = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *yaml_path = NULL;
    g_autofree gchar *yaml = NULL;
    const gchar *reason = NULL;
    LcSession *a;

    (void)data;

    lc_session_manager_set_persist_dir(fx->mgr, fx->dir);
    a = seed(fx->mgr, KEY_A, "sid-a-old", "session:chief:01a");
    lc_session_manager_archive_session(fx->mgr, KEY_A);
    lc_session_set_ai_session_id(a, "sid-a");
    seed(fx->mgr, KEY_B, "sid-b", "session:chief:01b");
    g_assert_true(lc_session_manager_save_sessions(fx->mgr, &error));
    g_assert_no_error(error);

    yaml_path = g_build_filename(fx->dir, "sessions.yaml", NULL);
    g_assert_true(g_file_get_contents(yaml_path, &yaml, NULL, NULL));
    g_assert_nonnull(strstr(yaml, "sid-a"));
    g_clear_pointer(&yaml, g_free);

    g_assert_true(lc_session_manager_drop(fx->mgr, KEY_A, &reason, &error));
    g_assert_no_error(error);

    g_assert_true(g_file_get_contents(yaml_path, &yaml, NULL, NULL));
    g_assert_null(strstr(yaml, "01a"));
    g_assert_null(strstr(yaml, "sid-a"));
    g_assert_nonnull(strstr(yaml, "sid-b"));

    reloaded = lc_session_manager_new(10, -1, "sonnet", "sys", fx->dir);
    lc_session_manager_set_persist_dir(reloaded, fx->dir);
    g_assert_true(lc_session_manager_load_sessions(reloaded, &error));
    g_assert_no_error(error);
    /* Restored rows are parked: resuming shows what each key holds */
    g_assert_null(lc_session_get_ai_session_id(
                      lc_session_manager_get_or_create(reloaded, KEY_A)));
    g_assert_nonnull(lc_session_get_ai_session_id(
                         lc_session_manager_get_or_create(reloaded, KEY_B)));
}

/* A parked conversation is dropped too, not left to resume */
static void
test_drop_parked(Fixture *fx, gconstpointer data)
{
    g_autoptr(GError) error = NULL;
    const gchar *reason = NULL;
    gchar *list;

    (void)data;

    g_clear_object(&fx->mgr);
    fx->mgr = lc_session_manager_new(1, -1, "sonnet", "sys", fx->dir);

    seed(fx->mgr, KEY_A, "sid-a", "session:chief:01a");
    /* The table holds one: B's arrival parks A */
    seed(fx->mgr, KEY_B, "sid-b", "session:chief:01b");
    g_assert_null(lc_session_manager_get(fx->mgr, KEY_A));
    list = lc_session_manager_format_sessions(fx->mgr);
    g_assert_nonnull(strstr(list, "sid-a"));
    g_free(list);

    g_assert_true(lc_session_manager_drop(fx->mgr, KEY_A, &reason, &error));
    g_assert_no_error(error);

    list = lc_session_manager_format_sessions(fx->mgr);
    g_assert_null(strstr(list, "sid-a"));
    g_free(list);
    g_assert_nonnull(lc_session_manager_get(fx->mgr, KEY_B));
}

/* Mid-turn (or held for one) is refused, and nothing changes */
static void
test_drop_busy(Fixture *fx, gconstpointer data)
{
    g_autoptr(GError) error = NULL;
    const gchar *reason = NULL;
    LcSession *a;

    (void)data;

    use_sqlite(fx, fx->mgr);
    a = seed(fx->mgr, KEY_A, "sid-a", "session:chief:01a");
    g_assert_true(lc_session_manager_save_sessions(fx->mgr, &error));

    /* lc-app holds the session while the guardian judges a message */
    g_object_ref(a);
    g_assert_false(lc_session_manager_drop(fx->mgr, KEY_A, &reason, &error));
    g_assert_no_error(error);
    g_assert_cmpstr(reason, ==, LC_SESSION_DROP_BUSY);
    g_assert_true(lc_session_manager_get(fx->mgr, KEY_A) == a);
    g_assert_true(db_restores(fx->db, KEY_A));
    g_object_unref(a);

    /* Released, it drops */
    g_assert_true(lc_session_manager_drop(fx->mgr, KEY_A, &reason, &error));
    g_assert_no_error(error);
}

/*
 * A save snapshotted before the drop and written after it must not put
 * the conversation back -- the reason the row is a tombstone rather
 * than deleted.  The save worker is held after its snapshot, the drop
 * runs, then the worker writes.
 */
static void
test_drop_beats_a_save_in_flight(Fixture *fx, gconstpointer data)
{
    g_autoptr(LcSessionManager) reloaded = NULL;
    g_autoptr(GError) error = NULL;
    const gchar *reason = NULL;

    (void)data;

    use_sqlite(fx, fx->mgr);
    seed(fx->mgr, KEY_A, "sid-a", "session:chief:01a");
    seed(fx->mgr, KEY_B, "sid-b", "session:chief:01b");

    lc_session_manager_test_pause_save_worker(TRUE);
    lc_session_manager_save_sessions_async(fx->mgr, NULL, NULL, NULL);
    lc_session_manager_test_wait_save_worker_paused();

    g_assert_true(lc_session_manager_drop(fx->mgr, KEY_A, &reason, &error));
    g_assert_no_error(error);

    lc_session_manager_test_release_save_worker();
    lc_session_manager_test_wait_save_worker_idle();

    g_assert_false(db_restores(fx->db, KEY_A));
    g_assert_true(db_restores(fx->db, KEY_B));

    reloaded = lc_session_manager_new(10, -1, "sonnet", "sys", fx->dir);
    lc_session_manager_set_database(reloaded, fx->db);
    g_assert_true(lc_session_manager_load_sessions(reloaded, &error));
    g_assert_no_error(error);
    /* Restored rows are parked: resuming shows the dropped key is empty */
    g_assert_null(lc_session_get_ai_session_id(
                      lc_session_manager_get_or_create(reloaded, KEY_A)));
}

/*
 * R4.  The CLI the next message starts is a new conversation: no
 * --resume of the dropped id.  The control turn shows the stand-in does
 * resume when nothing was dropped, so a pass is not a CLI that never
 * resumes.  Checked live and across a restart on the same database.
 */
static void
test_drop_starts_fresh(Fixture *fx, gconstpointer data)
{
    g_autoptr(LcSessionManager) restarted = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *first = NULL;
    g_autofree gchar *second = NULL;
    g_autofree gchar *third = NULL;
    g_autofree gchar *fourth = NULL;
    g_autofree gchar *resume_of = NULL;
    const gchar *reason = NULL;
    LcSession *session;

    (void)data;

    use_sqlite(fx, fx->mgr);

    session = lc_session_manager_get_or_create(fx->mgr, KEY_A);
    first = run_turn(fx, session, "session:chief:01a");
    g_assert_null(strstr(first, "--resume"));

    /* Control: the same session resumes its own conversation */
    resume_of = g_strdup_printf("--resume %s",
                                lc_session_get_ai_session_id(session));
    second = run_turn(fx, session, "session:chief:01a");
    g_assert_nonnull(strstr(second, resume_of));
    g_assert_true(lc_session_manager_save_sessions(fx->mgr, &error));
    g_assert_no_error(error);

    g_assert_true(lc_session_manager_drop(fx->mgr, KEY_A, &reason, &error));
    g_assert_no_error(error);

    /* Live: the next message's session starts fresh */
    session = lc_session_manager_get_or_create(fx->mgr, KEY_A);
    g_assert_null(lc_session_get_ai_session_id(session));
    third = run_turn(fx, session, "session:chief:01a");
    g_assert_null(strstr(third, "--resume"));

    /* Drop that one too, then restart on the same database */
    g_assert_true(lc_session_manager_save_sessions(fx->mgr, &error));
    g_assert_true(lc_session_manager_drop(fx->mgr, KEY_A, &reason, &error));
    g_assert_no_error(error);
    g_clear_object(&fx->mgr);

    restarted = lc_session_manager_new(10, -1, "sonnet", "sys", fx->dir);
    lc_session_manager_set_database(restarted, fx->db);
    g_assert_true(lc_session_manager_load_sessions(restarted, &error));
    g_assert_no_error(error);
    g_assert_null(lc_session_manager_get(restarted, KEY_A));

    session = lc_session_manager_get_or_create(restarted, KEY_A);
    fourth = run_turn(fx, session, "session:chief:01a");
    g_assert_null(strstr(fourth, "--resume"));
}

/* ========================================================================= */
/* Dropping without blocking the main loop (VENTURE #337)                   */
/* ========================================================================= */

/* One lc_session_manager_drop_async() and what it answered */
typedef struct {
    gboolean     done;
    gboolean     dropped;
    const gchar *reason;
    GError      *error;
    guint        ticks_at_done;
    guint       *ticks;
    guint        order;      /* when it finished, from a shared counter */
    guint       *counter;
} AsyncDrop;

static void
on_async_dropped(GObject *source, GAsyncResult *result, gpointer data)
{
    AsyncDrop *ad = data;

    ad->dropped = lc_session_manager_drop_finish(LC_SESSION_MANAGER(source),
                                                 result, &ad->reason,
                                                 &ad->error);
    if (ad->ticks != NULL)
        ad->ticks_at_done = *ad->ticks;
    if (ad->counter != NULL)
        ad->order = ++(*ad->counter);
    ad->done = TRUE;
}

/* A 10 ms timer on the default context: counts how often it ran */
static gboolean
on_tick(gpointer data)
{
    guint *ticks = data;

    (*ticks)++;
    return G_SOURCE_CONTINUE;
}

static guint
start_ticker(guint *ticks)
{
    *ticks = 0;
    return g_timeout_add(10, on_tick, ticks);
}

/*
 * Starts a drop with the store worker slowed by @delay_ms and checks the
 * main loop's side of it: the call returns at once, memory has already
 * changed by then, the answer is not there yet, and the 10 ms timer keeps
 * firing until it is.
 */
static void
drop_while_ticking(Fixture *fx, const gchar *key, guint delay_ms,
                   AsyncDrop *ad)
{
    guint  ticks = 0;
    guint  ticker;
    gint64 start;
    gint64 took;

    memset(ad, 0, sizeof(*ad));
    ad->ticks = &ticks;

    lc_session_manager_test_set_store_delay_ms(delay_ms);
    ticker = start_ticker(&ticks);

    start = g_get_monotonic_time();
    lc_session_manager_drop_async(fx->mgr, key, NULL, on_async_dropped, ad);
    took = g_get_monotonic_time() - start;

    /* The storage half is the worker's: the call does not wait for it */
    g_assert_cmpint(took, <, (gint64)(delay_ms / 2) * 1000);
    g_assert_false(ad->done);
    g_assert_null(lc_session_manager_get(fx->mgr, key));

    pump_until(&ad->done);
    g_source_remove(ticker);
    lc_session_manager_test_set_store_delay_ms(0);

    /* The loop ran its timer while the answer was on its way */
    g_assert_cmpuint(ad->ticks_at_done, >=, 5);
    ad->ticks = NULL;
}

/*
 * Dropped, from the database, with the store slowed: the timer keeps
 * firing, ::session-removed is emitted before the call returns, and the
 * stored row is gone once the answer arrives.
 */
static void
test_async_dropped_keeps_loop_running(Fixture *fx, gconstpointer data)
{
    g_autoptr(GPtrArray) removed = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GError) error = NULL;
    AsyncDrop ad;

    (void)data;

    use_sqlite(fx, fx->mgr);
    seed(fx->mgr, KEY_A, "sid-a", "session:chief:01a");
    seed(fx->mgr, KEY_B, "sid-b", "session:chief:01b");
    g_assert_true(lc_session_manager_save_sessions(fx->mgr, &error));
    g_assert_no_error(error);
    g_assert_true(db_restores(fx->db, KEY_A));

    g_signal_connect(fx->mgr, "session-removed", G_CALLBACK(on_removed),
                     removed);
    drop_while_ticking(fx, KEY_A, 300, &ad);
    g_signal_handlers_disconnect_by_data(fx->mgr, removed);

    g_assert_no_error(ad.error);
    g_assert_true(ad.dropped);
    g_assert_null(ad.reason);
    g_assert_cmpuint(removed->len, ==, 1);
    g_assert_cmpstr(g_ptr_array_index(removed, 0), ==, KEY_A);

    g_assert_false(db_restores(fx->db, KEY_A));
    g_assert_true(db_restores(fx->db, KEY_B));
    g_assert_nonnull(lc_session_manager_get(fx->mgr, KEY_B));
}

/* Absent: nothing in memory or the database; still answered off the loop */
static void
test_async_absent(Fixture *fx, gconstpointer data)
{
    g_autoptr(GPtrArray) removed = g_ptr_array_new_with_free_func(g_free);
    AsyncDrop ad;

    (void)data;

    use_sqlite(fx, fx->mgr);
    g_signal_connect(fx->mgr, "session-removed", G_CALLBACK(on_removed),
                     removed);
    drop_while_ticking(fx, KEY_A, 300, &ad);
    g_signal_handlers_disconnect_by_data(fx->mgr, removed);

    g_assert_no_error(ad.error);
    g_assert_false(ad.dropped);
    g_assert_cmpstr(ad.reason, ==, LC_SESSION_DROP_ABSENT);
    g_assert_cmpuint(removed->len, ==, 0);
}

/*
 * Only the database still holds the key (a restart's row, never
 * restored): dropped, and announced when the worker answers.
 */
static void
test_async_stored_only(Fixture *fx, gconstpointer data)
{
    g_autoptr(LcSessionManager) writer = NULL;
    g_autoptr(GPtrArray) removed = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GError) error = NULL;
    AsyncDrop ad;

    (void)data;

    use_sqlite(fx, fx->mgr);
    writer = lc_session_manager_new(10, -1, "sonnet", "sys", fx->dir);
    lc_session_manager_set_database(writer, fx->db);
    seed(writer, KEY_A, "sid-a", "session:chief:01a");
    g_assert_true(lc_session_manager_save_sessions(writer, &error));
    g_assert_no_error(error);

    g_signal_connect(fx->mgr, "session-removed", G_CALLBACK(on_removed),
                     removed);
    drop_while_ticking(fx, KEY_A, 200, &ad);
    g_signal_handlers_disconnect_by_data(fx->mgr, removed);

    g_assert_no_error(ad.error);
    g_assert_true(ad.dropped);
    g_assert_cmpuint(removed->len, ==, 1);
    g_assert_false(db_restores(fx->db, KEY_A));
}

/*
 * A storage failure answers "failed" with the database's error.  The
 * session table is dropped behind the manager's back, so the tombstone
 * cannot be written.  Memory stays as the drop left it: the session is
 * not put back.
 */
static void
test_async_database_failure(Fixture *fx, gconstpointer data)
{
    g_autoptr(GError) error = NULL;
    sqlite3 *raw = NULL;
    AsyncDrop ad;

    (void)data;

    use_sqlite(fx, fx->mgr);
    seed(fx->mgr, KEY_A, "sid-a", "session:chief:01a");
    g_assert_true(lc_session_manager_save_sessions(fx->mgr, &error));
    g_assert_no_error(error);

    g_assert_cmpint(sqlite3_open(fx->db_path, &raw), ==, SQLITE_OK);
    g_assert_cmpint(sqlite3_exec(raw, "DROP TABLE sessions", NULL, NULL,
                                 NULL), ==, SQLITE_OK);
    sqlite3_close(raw);

    /* The memory half announces first (g_info), then storage fails */
    g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_INFO,
                          "*Session dropped*");
    g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                          "*dropped from memory, but storage failed*");
    drop_while_ticking(fx, KEY_A, 200, &ad);
    g_test_assert_expected_messages();

    g_assert_false(ad.dropped);
    g_assert_cmpstr(ad.reason, ==, LC_SESSION_DROP_FAILED);
    g_assert_nonnull(ad.error);
    g_assert_cmpstr(ad.error->message, !=, "");
    g_clear_error(&ad.error);

    /* Not put back: the key's next message starts a new session */
    g_assert_null(lc_session_manager_get(fx->mgr, KEY_A));
}

/*
 * File mode: sessions.yaml is rewritten on the worker, and a write that
 * cannot happen answers "failed".  The persist directory is a regular
 * file, which no user -- root included -- can create sessions.yaml in.
 */
static void
test_async_file(Fixture *fx, gconstpointer data)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *yaml_path = NULL;
    g_autofree gchar *yaml = NULL;
    g_autofree gchar *blocker = NULL;
    g_autofree gchar *bad_dir = NULL;
    AsyncDrop ad;

    (void)data;

    lc_session_manager_set_persist_dir(fx->mgr, fx->dir);
    seed(fx->mgr, KEY_A, "sid-a", "session:chief:01a");
    seed(fx->mgr, KEY_B, "sid-b", "session:chief:01b");
    g_assert_true(lc_session_manager_save_sessions(fx->mgr, &error));
    g_assert_no_error(error);

    drop_while_ticking(fx, KEY_A, 200, &ad);
    g_assert_no_error(ad.error);
    g_assert_true(ad.dropped);

    yaml_path = g_build_filename(fx->dir, "sessions.yaml", NULL);
    g_assert_true(g_file_get_contents(yaml_path, &yaml, NULL, NULL));
    g_assert_null(strstr(yaml, "sid-a"));
    g_assert_nonnull(strstr(yaml, "sid-b"));

    /* Now one that cannot be written */
    blocker = g_build_filename(fx->dir, "not-a-dir", NULL);
    g_assert_true(g_file_set_contents(blocker, "x", -1, NULL));
    bad_dir = g_build_filename(blocker, "persist", NULL);
    lc_session_manager_set_persist_dir(fx->mgr, bad_dir);

    /* The memory half announces first (g_info), then storage fails */
    g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_INFO,
                          "*Session dropped*");
    g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                          "*dropped from memory, but storage failed*");
    drop_while_ticking(fx, KEY_B, 200, &ad);
    g_test_assert_expected_messages();

    g_assert_false(ad.dropped);
    g_assert_cmpstr(ad.reason, ==, LC_SESSION_DROP_FAILED);
    g_assert_nonnull(ad.error);
    g_clear_error(&ad.error);
    g_assert_null(lc_session_manager_get(fx->mgr, KEY_B));
}

/* Busy is refused before anything changes, and nothing is queued */
static void
test_async_busy(Fixture *fx, gconstpointer data)
{
    g_autoptr(GError) error = NULL;
    AsyncDrop ad = { 0 };
    LcSession *a;

    (void)data;

    use_sqlite(fx, fx->mgr);
    a = seed(fx->mgr, KEY_A, "sid-a", "session:chief:01a");
    g_assert_true(lc_session_manager_save_sessions(fx->mgr, &error));
    g_assert_no_error(error);

    g_object_ref(a);
    lc_session_manager_drop_async(fx->mgr, KEY_A, NULL, on_async_dropped,
                                  &ad);
    pump_until(&ad.done);
    g_assert_no_error(ad.error);
    g_assert_false(ad.dropped);
    g_assert_cmpstr(ad.reason, ==, LC_SESSION_DROP_BUSY);
    g_assert_true(lc_session_manager_get(fx->mgr, KEY_A) == a);
    g_assert_true(db_restores(fx->db, KEY_A));
    g_object_unref(a);
}

/* Where a save's callback records when it ran */
typedef struct {
    guint    *counter;
    guint    *order;
    gboolean *done;
} SaveMark;

static void
on_ordered_save(GObject *source, GAsyncResult *result, gpointer data)
{
    SaveMark *s = data;
    GError *error = NULL;

    g_assert_true(lc_session_manager_save_sessions_finish(
                      LC_SESSION_MANAGER(source), result, &error));
    g_assert_no_error(error);
    *s->order = ++(*s->counter);
    *s->done = TRUE;
}

/*
 * The storage half shares the serial store worker with parks and saves,
 * in the order the main thread queued them.  The worker is held on a
 * park queued first; the drop and then a save are queued behind it.
 * Released, the park is written before the drop and the save after it:
 * the save's snapshot was taken after the drop and does not hold A, and
 * the tombstone is what the row says at the end.
 */
static void
test_async_ordered_with_park_and_save(Fixture *fx, gconstpointer data)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *sid = NULL;
    g_autofree gchar *room = NULL;
    AsyncDrop ad = { 0 };
    SaveMark  mark;
    guint     counter = 0;
    guint     save_order = 0;
    gboolean  save_done = FALSE;
    gboolean  present;
    gint      active;

    (void)data;

    /* A table of one: B's arrival parks A, and the park is a store job */
    g_clear_object(&fx->mgr);
    fx->mgr = lc_session_manager_new(1, -1, "sonnet", "sys", fx->dir);
    use_sqlite(fx, fx->mgr);
    seed(fx->mgr, KEY_A, "sid-a", "session:chief:01a");
    g_assert_true(lc_session_manager_save_sessions(fx->mgr, &error));
    g_assert_no_error(error);

    lc_session_manager_test_pause_save_worker(TRUE);
    seed(fx->mgr, KEY_B, "sid-b", "session:chief:01b");
    g_assert_null(lc_session_manager_get(fx->mgr, KEY_A));
    lc_session_manager_test_wait_save_worker_paused();

    /* Queued behind the held park: the drop, then a save */
    ad.counter = &counter;
    lc_session_manager_drop_async(fx->mgr, KEY_A, NULL, on_async_dropped,
                                  &ad);
    mark.counter = &counter;
    mark.order = &save_order;
    mark.done = &save_done;
    lc_session_manager_save_sessions_async(fx->mgr, NULL, on_ordered_save,
                                           &mark);

    /* Nothing written yet: A's row is still active in the database */
    g_assert_true(db_restores(fx->db, KEY_A));

    lc_session_manager_test_release_save_worker();
    pump_until(&ad.done);
    pump_until(&save_done);

    g_assert_no_error(ad.error);
    g_assert_true(ad.dropped);
    g_assert_cmpuint(ad.order, ==, 1);
    g_assert_cmpuint(save_order, ==, 2);

    /* The drop's tombstone is what is left: inactive and scrubbed */
    sqlite_row(fx->db_path, KEY_A, &present, &active, &sid, &room);
    g_assert_true(present);
    g_assert_cmpint(active, ==, 0);
    g_assert_cmpstr(sid, ==, "");
    g_assert_false(db_restores(fx->db, KEY_A));
    g_assert_true(db_restores(fx->db, KEY_B));
}

/*
 * The storage write waits on a lock in the database itself: another
 * connection holds an exclusive transaction, released by a main-loop
 * timer 300 ms later.  A drop that wrote on the main thread would sit in
 * SQLite's busy wait with the loop stopped -- the release could never
 * run, and the drop would fail after the busy timeout.  Off the loop,
 * the timer runs, the lock goes, and the drop succeeds.
 */
typedef struct {
    sqlite3  *raw;
    gboolean  released;
} Locker;

static gboolean
release_lock(gpointer data)
{
    Locker *locker = data;

    g_assert_cmpint(sqlite3_exec(locker->raw, "COMMIT", NULL, NULL, NULL),
                    ==, SQLITE_OK);
    locker->released = TRUE;
    return G_SOURCE_REMOVE;
}

static void
test_async_locked_database_keeps_loop_running(Fixture *fx,
                                              gconstpointer data)
{
    g_autoptr(GError) error = NULL;
    Locker    locker = { NULL, FALSE };
    AsyncDrop ad = { 0 };
    guint     ticks = 0;
    guint     ticker;
    gint64    start;
    gint64    took;

    (void)data;

    use_sqlite(fx, fx->mgr);
    seed(fx->mgr, KEY_A, "sid-a", "session:chief:01a");
    g_assert_true(lc_session_manager_save_sessions(fx->mgr, &error));
    g_assert_no_error(error);

    g_assert_cmpint(sqlite3_open(fx->db_path, &locker.raw), ==, SQLITE_OK);
    g_assert_cmpint(sqlite3_exec(locker.raw, "BEGIN EXCLUSIVE", NULL, NULL,
                                 NULL), ==, SQLITE_OK);
    g_timeout_add(300, release_lock, &locker);
    ticker = start_ticker(&ticks);
    ad.ticks = &ticks;

    start = g_get_monotonic_time();
    lc_session_manager_drop_async(fx->mgr, KEY_A, NULL, on_async_dropped,
                                  &ad);
    took = g_get_monotonic_time() - start;
    g_assert_cmpint(took, <, 150 * 1000);
    g_assert_false(ad.done);

    pump_until(&ad.done);
    g_source_remove(ticker);
    sqlite3_close(locker.raw);

    g_assert_true(locker.released);
    g_assert_cmpuint(ad.ticks_at_done, >=, 10);
    g_assert_no_error(ad.error);
    g_assert_true(ad.dropped);
    g_assert_false(db_restores(fx->db, KEY_A));
}

/* ========================================================================= */
/* main                                                                      */
/* ========================================================================= */

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add("/session-drop/two-sessions-mid-turn", Fixture, NULL,
               fixture_setup, test_two_sessions_mid_turn, fixture_teardown);
    g_test_add("/session-drop/sqlite", Fixture, NULL,
               fixture_setup, test_drop_sqlite, fixture_teardown);
    g_test_add("/session-drop/postgres", Fixture, NULL,
               fixture_setup, test_drop_postgres, fixture_teardown);
    g_test_add("/session-drop/file", Fixture, NULL,
               fixture_setup, test_drop_file, fixture_teardown);
    g_test_add("/session-drop/parked", Fixture, NULL,
               fixture_setup, test_drop_parked, fixture_teardown);
    g_test_add("/session-drop/busy", Fixture, NULL,
               fixture_setup, test_drop_busy, fixture_teardown);
    g_test_add("/session-drop/beats-a-save-in-flight", Fixture, NULL,
               fixture_setup, test_drop_beats_a_save_in_flight,
               fixture_teardown);
    g_test_add("/session-drop/starts-fresh", Fixture, NULL,
               fixture_setup, test_drop_starts_fresh, fixture_teardown);
    g_test_add("/session-drop/async/dropped-keeps-loop-running", Fixture,
               NULL, fixture_setup, test_async_dropped_keeps_loop_running,
               fixture_teardown);
    g_test_add("/session-drop/async/absent", Fixture, NULL,
               fixture_setup, test_async_absent, fixture_teardown);
    g_test_add("/session-drop/async/stored-only", Fixture, NULL,
               fixture_setup, test_async_stored_only, fixture_teardown);
    g_test_add("/session-drop/async/database-failure", Fixture, NULL,
               fixture_setup, test_async_database_failure, fixture_teardown);
    g_test_add("/session-drop/async/file", Fixture, NULL,
               fixture_setup, test_async_file, fixture_teardown);
    g_test_add("/session-drop/async/busy", Fixture, NULL,
               fixture_setup, test_async_busy, fixture_teardown);
    g_test_add("/session-drop/async/ordered-with-park-and-save", Fixture,
               NULL, fixture_setup, test_async_ordered_with_park_and_save,
               fixture_teardown);
    g_test_add("/session-drop/async/locked-database-keeps-loop-running",
               Fixture, NULL, fixture_setup,
               test_async_locked_database_keeps_loop_running,
               fixture_teardown);

    return g_test_run();
}
