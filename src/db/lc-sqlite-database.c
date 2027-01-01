/*
 * lc-sqlite-database.c - SQLite backend for LcDatabase interface
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include "util/lc-guarded-file.h"
#include "lc-sqlite-database-private.h"
#include "lc-database-private.h"
#include <errno.h>
#include <fcntl.h>
#include <sqlite3.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* ================================================================= */
/* Schema                                                             */
/* ================================================================= */

static const gchar *SCHEMA_SQL =
    "CREATE TABLE IF NOT EXISTS sessions (\n"
    "    session_key    TEXT PRIMARY KEY,\n"
    "    ai_session_id  TEXT,\n"
    "    sender         TEXT,\n"
    "    channel        TEXT,\n"
    "    room           TEXT,\n"
    "    prompt_preview TEXT,\n"
    "    created_at     INTEGER,\n"
    "    active         INTEGER DEFAULT 1,\n"
    "    last_activity  INTEGER,\n"
    "    generation     INTEGER NOT NULL DEFAULT 0\n"
    ");\n"
    "\n"
    "CREATE TABLE IF NOT EXISTS archived_sessions (\n"
    "    id             INTEGER PRIMARY KEY AUTOINCREMENT,\n"
    "    key            TEXT NOT NULL,\n"
    "    ai_session_id  TEXT NOT NULL,\n"
    "    prompt_preview TEXT,\n"
    "    created_at     INTEGER,\n"
    "    closed_at      INTEGER\n"
    ");\n"
    "\n"
    "CREATE TABLE IF NOT EXISTS messages (\n"
    "    id             TEXT PRIMARY KEY,\n"
    "    session_key    TEXT NOT NULL,\n"
    "    ai_session_id  TEXT,\n"
    "    channel        TEXT,\n"
    "    room           TEXT,\n"
    "    sender         TEXT,\n"
    "    body_preview   TEXT,\n"
    "    received_at    INTEGER,\n"
    "    body           TEXT,\n"
    "    body_kept      INTEGER,\n"
    "    turn_started   INTEGER,\n"
    "    relayed        INTEGER,\n"
    "    message_id     TEXT,\n"
    "    thread_id      TEXT,\n"
    "    task_id        TEXT,\n"
    "    task_cgroup    TEXT,\n"
    "    session_dir    TEXT,\n"
    "    turn_facts     INTEGER\n"
    ");\n"
    "\n"
    "CREATE TABLE IF NOT EXISTS metadata (\n"
    "    key   TEXT PRIMARY KEY,\n"
    "    value TEXT\n"
    ");\n"
    "\n"
    "CREATE TABLE IF NOT EXISTS audit_log (\n"
    "    id          INTEGER PRIMARY KEY AUTOINCREMENT,\n"
    "    timestamp   INTEGER NOT NULL,\n"
    "    action      TEXT NOT NULL,\n"
    "    channel     TEXT,\n"
    "    room        TEXT,\n"
    "    sender      TEXT,\n"
    "    session_key TEXT,\n"
    "    detail      TEXT\n"
    ");\n"
    "\n"
    "CREATE INDEX IF NOT EXISTS idx_audit_timestamp ON audit_log(timestamp);\n"
    "CREATE INDEX IF NOT EXISTS idx_audit_action    ON audit_log(action);\n"
    "CREATE INDEX IF NOT EXISTS idx_audit_sender    ON audit_log(sender);\n"
    "\n"
    "CREATE TABLE IF NOT EXISTS skill_runs (\n"
    "    id              INTEGER PRIMARY KEY AUTOINCREMENT,\n"
    "    recorded_at     INTEGER NOT NULL,\n"
    "    skill_name      TEXT NOT NULL,\n"
    "    session_key     TEXT,\n"
    "    channel         TEXT,\n"
    "    room            TEXT,\n"
    "    sender          TEXT,\n"
    "    trigger_matched TEXT,\n"
    "    outcome         TEXT,\n"
    "    detail          TEXT\n"
    ");\n"
    "\n"
    "CREATE INDEX IF NOT EXISTS idx_skill_runs_time ON skill_runs(recorded_at);\n"
    "CREATE INDEX IF NOT EXISTS idx_skill_runs_name ON skill_runs(skill_name);\n"
    "\n"
    "CREATE TABLE IF NOT EXISTS token_usage (\n"
    "    id              INTEGER PRIMARY KEY AUTOINCREMENT,\n"
    "    recorded_at     INTEGER NOT NULL,\n"
    "    session_key     TEXT,\n"
    "    channel         TEXT,\n"
    "    room            TEXT,\n"
    "    provider        TEXT,\n"
    "    model           TEXT,\n"
    "    input_tokens    INTEGER NOT NULL DEFAULT 0,\n"
    "    output_tokens   INTEGER NOT NULL DEFAULT 0,\n"
    "    cost_usd_micros INTEGER NOT NULL DEFAULT 0,\n"
    "    provider_session      TEXT,\n"
    "    provider_total_micros INTEGER\n"
    ");\n"
    "\n"
    "CREATE INDEX IF NOT EXISTS idx_token_usage_time  ON token_usage(recorded_at);\n"
    "CREATE INDEX IF NOT EXISTS idx_token_usage_model ON token_usage(model);\n"
    "CREATE INDEX IF NOT EXISTS idx_token_usage_room  ON token_usage(channel, room);\n"
    "\n"
    "CREATE TABLE IF NOT EXISTS inbox_items (\n"
    "    id          INTEGER PRIMARY KEY AUTOINCREMENT,\n"
    "    created_at  INTEGER NOT NULL,\n"
    "    updated_at  INTEGER NOT NULL,\n"
    "    session_key TEXT,\n"
    "    agent       TEXT,\n"
    "    kind        TEXT NOT NULL,\n"
    "    title       TEXT NOT NULL,\n"
    "    body        TEXT,\n"
    "    state       TEXT NOT NULL,\n"
    "    priority    TEXT NOT NULL,\n"
    "    due_at      INTEGER NOT NULL DEFAULT 0,\n"
    "    links       TEXT,\n"
    "    answered_at INTEGER NOT NULL DEFAULT 0,\n"
    "    answer      TEXT\n"
    ");\n"
    "\n"
    "CREATE INDEX IF NOT EXISTS idx_inbox_state   ON inbox_items(state);\n"
    "CREATE INDEX IF NOT EXISTS idx_inbox_created ON inbox_items(created_at);\n"
    "CREATE INDEX IF NOT EXISTS idx_inbox_session ON inbox_items(session_key);\n"
    "\n"
    /*
     * One row per successful turn (Since 0.31.0): the CLI session id the
     * turn left, keyed by the message it answered, so a fork can resume
     * the conversation as it stood then.  id orders the rows: two turns
     * in the same second still have an order, and pruning keeps the
     * newest by it.
     */
    "CREATE TABLE IF NOT EXISTS session_turns (\n"
    "    id             INTEGER PRIMARY KEY AUTOINCREMENT,\n"
    "    session_key    TEXT NOT NULL,\n"
    "    login          TEXT NOT NULL,\n"
    "    message_id     TEXT NOT NULL,\n"
    "    cli_session_id TEXT NOT NULL,\n"
    "    recorded_at    INTEGER NOT NULL\n"
    ");\n"
    "\n"
    "CREATE UNIQUE INDEX IF NOT EXISTS idx_session_turns_message\n"
    "    ON session_turns(session_key, message_id);\n";

/* ================================================================= */
/* Private structure                                                  */
/* ================================================================= */

struct _LcSqliteDatabase
{
    GObject   parent_instance;
    sqlite3  *db;
    GMutex    lock;
    gboolean  created; /* this open created the file, or it is :memory: */
};

static void lc_sqlite_database_iface_init(LcDatabaseInterface *iface);


/*
 * One mutex for the whole connection.  SQLITE_OPEN_FULLMUTEX serialises
 * a single SQLite call.  A transaction belongs to the connection, so a
 * statement from another thread between BEGIN and COMMIT joins it, and
 * ROLLBACK undoes that statement too.  Hold this lock across every
 * vfunc and across the whole archive transaction.  It is not recursive:
 * a vfunc that calls another vfunc must call the unlocked body.
 * sqlite_exec() is that body.  The iface points at the locked wrapper.
 */
static gint     sqlite_lock_enabled = 1;
static gboolean sqlite_count_lock_waiters = FALSE;
static gint     sqlite_lock_waiters = 0;
static gboolean sqlite_overlap_finished = FALSE;
static gboolean sqlite_archive_txn_pause = FALSE;
static gboolean sqlite_archive_txn_paused = FALSE;
static gboolean sqlite_archive_txn_release = FALSE;
static GMutex   sqlite_seam_mu;
static GCond    sqlite_seam_cond;

/* lc_sqlite_database_test_set_write_hook(): called at a per-turn write. */
static void (*sqlite_write_hook)(const gchar *what) = NULL;

/* lc_sqlite_database_test_set_write_fail(): after the stall hook, before
 * the statement runs.  A TRUE return is a real write error, not a missing
 * row: the message must not contain "no message". */
static gboolean (*sqlite_write_fail)(const gchar *what) = NULL;

void
lc_sqlite_database_test_set_write_fail(gboolean (*fail)(const gchar *what))
{
    sqlite_write_fail = fail;
}

void
lc_sqlite_database_test_set_write_hook(void (*hook)(const gchar *what))
{
    sqlite_write_hook = hook;
}

static void
sqlite_write_hook_call(const gchar *what)
{
    if (sqlite_write_hook != NULL)
        sqlite_write_hook(what);
}

static void
sqlite_lock(LcSqliteDatabase *self)
{
    gboolean count;

    g_mutex_lock(&sqlite_seam_mu);
    count = sqlite_count_lock_waiters;
    if (count) {
        sqlite_lock_waiters++;
        g_cond_broadcast(&sqlite_seam_cond);
    }
    g_mutex_unlock(&sqlite_seam_mu);

    if (!g_atomic_int_get(&sqlite_lock_enabled))
        return;

    g_mutex_lock(&self->lock);
}

static void
sqlite_unlock(LcSqliteDatabase *self)
{
    if (!g_atomic_int_get(&sqlite_lock_enabled))
        return;

    g_mutex_unlock(&self->lock);
}

/*
 * Called from sqlite_replace_archived_generation() while the vfunc
 * wrapper holds the connection lock, after the stored generation is
 * known and before ROLLBACK or DELETE.  The one-shot is consumed on
 * entry so a second worker does not pause inside the same transaction.
 */
static void
sqlite_pause_inside_archive_txn(void)
{
    gint64 end;

    g_mutex_lock(&sqlite_seam_mu);
    if (!sqlite_archive_txn_pause) {
        g_mutex_unlock(&sqlite_seam_mu);
        return;
    }

    sqlite_archive_txn_pause = FALSE;
    sqlite_count_lock_waiters = TRUE;
    sqlite_lock_waiters = 0;
    sqlite_overlap_finished = FALSE;
    sqlite_archive_txn_paused = TRUE;
    sqlite_archive_txn_release = FALSE;
    g_cond_broadcast(&sqlite_seam_cond);

    end = g_get_monotonic_time() + 10 * G_TIME_SPAN_SECOND;
    while (!sqlite_archive_txn_release) {
        if (!g_cond_wait_until(&sqlite_seam_cond, &sqlite_seam_mu, end)) {
            sqlite_count_lock_waiters = FALSE;
            sqlite_archive_txn_paused = FALSE;
            g_mutex_unlock(&sqlite_seam_mu);
            g_error("SQLite archive transaction pause timed out");
        }
    }

    sqlite_count_lock_waiters = FALSE;
    sqlite_archive_txn_paused = FALSE;
    sqlite_archive_txn_release = FALSE;
    g_mutex_unlock(&sqlite_seam_mu);
}

#ifndef __GI_SCANNER__

void
lc_sqlite_database_test_pause_archive_txn(gboolean pause)
{
    g_mutex_lock(&sqlite_seam_mu);
    sqlite_archive_txn_pause = pause;
    if (!pause)
        sqlite_archive_txn_release = TRUE;
    else {
        sqlite_archive_txn_release = FALSE;
        sqlite_archive_txn_paused = FALSE;
    }
    g_cond_broadcast(&sqlite_seam_cond);
    g_mutex_unlock(&sqlite_seam_mu);
}

void
lc_sqlite_database_test_wait_archive_txn_paused(void)
{
    gint64 end;

    end = g_get_monotonic_time() + 10 * G_TIME_SPAN_SECOND;
    g_mutex_lock(&sqlite_seam_mu);
    while (!sqlite_archive_txn_paused) {
        if (!g_cond_wait_until(&sqlite_seam_cond, &sqlite_seam_mu, end)) {
            g_mutex_unlock(&sqlite_seam_mu);
            g_error("timed out waiting for the archive transaction pause");
        }
    }
    g_mutex_unlock(&sqlite_seam_mu);
}

void
lc_sqlite_database_test_release_archive_txn(void)
{
    g_mutex_lock(&sqlite_seam_mu);
    sqlite_archive_txn_release = TRUE;
    g_cond_broadcast(&sqlite_seam_cond);
    g_mutex_unlock(&sqlite_seam_mu);
}

gint
lc_sqlite_database_test_wait_overlap(void)
{
    gint64   end;
    gint     result = 0;
    gboolean enabled;

    end = g_get_monotonic_time() + 10 * G_TIME_SPAN_SECOND;
    g_mutex_lock(&sqlite_seam_mu);
    for (;;) {
        enabled = g_atomic_int_get(&sqlite_lock_enabled) ? TRUE : FALSE;
        if (!enabled && sqlite_overlap_finished) {
            result = 2;
            break;
        }
        if (enabled && sqlite_lock_waiters > 0) {
            result = 1;
            break;
        }
        if (!g_cond_wait_until(&sqlite_seam_cond, &sqlite_seam_mu, end))
            break;
    }
    g_mutex_unlock(&sqlite_seam_mu);
    return result;
}

void
lc_sqlite_database_test_wait_outside_finished(void)
{
    gint64 end;

    end = g_get_monotonic_time() + 10 * G_TIME_SPAN_SECOND;
    g_mutex_lock(&sqlite_seam_mu);
    while (!sqlite_overlap_finished) {
        if (!g_cond_wait_until(&sqlite_seam_cond, &sqlite_seam_mu, end)) {
            g_mutex_unlock(&sqlite_seam_mu);
            g_error("timed out waiting for the outside statement");
        }
    }
    g_mutex_unlock(&sqlite_seam_mu);
}

void
lc_sqlite_database_test_note_finished_outside(void)
{
    g_mutex_lock(&sqlite_seam_mu);
    sqlite_overlap_finished = TRUE;
    g_cond_broadcast(&sqlite_seam_cond);
    g_mutex_unlock(&sqlite_seam_mu);
}

void
lc_sqlite_database_test_reset_overlap(void)
{
    g_mutex_lock(&sqlite_seam_mu);
    sqlite_count_lock_waiters = FALSE;
    sqlite_lock_waiters = 0;
    sqlite_overlap_finished = FALSE;
    sqlite_archive_txn_pause = FALSE;
    sqlite_archive_txn_paused = FALSE;
    sqlite_archive_txn_release = FALSE;
    g_cond_broadcast(&sqlite_seam_cond);
    g_mutex_unlock(&sqlite_seam_mu);
}

void
lc_sqlite_database_test_set_connection_lock(gboolean enabled)
{
    g_atomic_int_set(&sqlite_lock_enabled, enabled ? 1 : 0);
}

gboolean
lc_sqlite_database_test_secure_delete(LcSqliteDatabase *self)
{
    sqlite3_stmt *stmt = NULL;
    gint value = 0;

    g_return_val_if_fail(LC_IS_SQLITE_DATABASE(self), FALSE);
    if (self->db == NULL)
        return FALSE;
    if (sqlite3_prepare_v2(self->db, "PRAGMA secure_delete;",
                           -1, &stmt, NULL) != SQLITE_OK)
        return FALSE;
    if (sqlite3_step(stmt) == SQLITE_ROW)
        value = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);
    return value != 0;
}

#endif /* __GI_SCANNER__ */


G_DEFINE_FINAL_TYPE_WITH_CODE(LcSqliteDatabase, lc_sqlite_database,
    G_TYPE_OBJECT,
    G_IMPLEMENT_INTERFACE(LC_TYPE_DATABASE, lc_sqlite_database_iface_init))

/* ================================================================= */
/* Helpers                                                            */
/* ================================================================= */

static gboolean
set_sqlite_error(GError **error, sqlite3 *db, const gchar *context)
{
    g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_IO,
                "%s: %s", context, sqlite3_errmsg(db));
    return FALSE;
}

static const gchar *
null_safe(const gchar *s)
{
    return s ? s : "";
}

/* Bind an optional text column: NULL stays SQL NULL rather than being
 * flattened to "", so a query can tell "not set" from "set to empty". */
static void
bind_text_or_null(sqlite3_stmt *stmt, gint idx, const gchar *value)
{
    if (value != NULL)
        sqlite3_bind_text(stmt, idx, value, -1, SQLITE_TRANSIENT);
    else
        sqlite3_bind_null(stmt, idx);
}

/* ================================================================= */
/* Interface implementation: lifecycle                                */
/* ================================================================= */

/* Closing any descriptor of a file drops every POSIX lock this process
 * holds on it, including the locks SQLite holds on the database and its
 * -shm (fcntl(2)).  These helpers never open those files.
 *
 * A failure is logged and the open continues: a mode we could not
 * narrow is still a database the caller asked to open. */

/* 0 created, 1 already there, -1 failed and already warned. */
static gint
sqlite_create_private_at(gint dirfd, const gchar *name, const gchar *display)
{
    gint fd;

    /*
     * O_EXCL: this name did not exist, so this process cannot already
     * hold a lock on it.  Closing the descriptor drops nothing SQLite
     * took.  The umask only clears bits, so mode 0600 needs no fchmod.
     * EEXIST means the file appeared: the caller narrows it.
     */
    fd = openat(dirfd, name,
                O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC | O_NOCTTY,
                0600);
    if (fd >= 0) {
        close(fd);
        return 0;
    }
    if (errno == EEXIST)
        return 1;
    g_warning("Failed to create '%s' mode 0600: %s",
              display, g_strerror(errno));
    return -1;
}

/* An existing regular file this uid owns, named beside @dirfd.
 * ENOENT is the journal that WAL has not created yet.  A symbolic
 * link is left alone. */
static void
sqlite_narrow_at(gint dirfd, const gchar *name, const gchar *display)
{
    struct stat st;

    if (name == NULL || name[0] == '\0')
        return;

    if (fstatat(dirfd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
        if (errno != ENOENT)
            g_warning("Failed to narrow '%s' to mode 0600: %s",
                      display, g_strerror(errno));
        return;
    }
    if (!S_ISREG(st.st_mode) || st.st_uid != geteuid())
        return;
    if ((st.st_mode & 0777 & ~0600) == 0)
        return;

    /*
     * fchmodat() with AT_SYMLINK_NOFOLLOW needs fchmodat2.  Where the
     * kernel cannot change the mode without following a link, this
     * warning is the record and the open continues.  There is no
     * second call that would follow one.
     */
    if (fchmodat(dirfd, name, 0600, AT_SYMLINK_NOFOLLOW) != 0)
        g_warning("Failed to narrow '%s' to mode 0600: %s",
                  display, g_strerror(errno));
}

/* @open_path is the name SQLite will open.  @display is the path the
 * caller passed, used only in warnings.  New -wal and -shm files copy
 * the database file's mode, so they are not opened here either. */
static void
sqlite_modes_before_open(const gchar *open_path,
                         const gchar *display,
                         gboolean     create)
{
    g_autofree gchar *parent = NULL;
    g_autofree gchar *base = NULL;
    g_autofree gchar *wal_name = NULL;
    g_autofree gchar *shm_name = NULL;
    g_autofree gchar *wal_display = NULL;
    g_autofree gchar *shm_display = NULL;
    gint dirfd;
    gint created;

    if (open_path == NULL || open_path[0] == '\0')
        return;

    parent = g_path_get_dirname(open_path);
    base = g_path_get_basename(open_path);
    dirfd = lc_guarded_dir_fd(parent);
    if (dirfd < 0) {
        g_warning("Failed to narrow '%s' to mode 0600: %s",
                  display != NULL ? display : open_path, g_strerror(errno));
        return;
    }

    created = 1;
    if (create)
        created = sqlite_create_private_at(dirfd, base, display);
    if (created == 1)
        sqlite_narrow_at(dirfd, base, display);

    wal_name = g_strconcat(base, "-wal", NULL);
    shm_name = g_strconcat(base, "-shm", NULL);
    wal_display = g_strconcat(display, "-wal", NULL);
    shm_display = g_strconcat(display, "-shm", NULL);
    sqlite_narrow_at(dirfd, wal_name, wal_display);
    sqlite_narrow_at(dirfd, shm_name, shm_display);
    close(dirfd);
}

static gboolean sqlite_add_column(sqlite3      *db,
                                  const gchar  *table,
                                  const gchar  *column,
                                  const gchar  *definition,
                                  GError      **error);
static gboolean sqlite_table_has_column(sqlite3     *db,
                                        const gchar *table,
                                        const gchar *column);
static gboolean sqlite_restate_token_usage_totals(sqlite3  *db,
                                                  GError  **error);
static void     sqlite_rollback(sqlite3 *db);

/*
 * @path with the links of its directory resolved.  SQLITE_OPEN_NOFOLLOW
 * refuses a link anywhere in the name, and /home is one on an ostree
 * system; only the database itself may not be a link.  NULL when the
 * directory cannot be resolved: then @path is opened as it is, and
 * SQLite says what is wrong.
 */
static gchar *
sqlite_resolve_directory(const gchar *path)
{
    g_autofree gchar *dir = g_path_get_dirname(path);
    g_autofree gchar *base = g_path_get_basename(path);
    gchar *real;
    gchar *resolved;

    real = realpath(dir, NULL);
    if (real == NULL)
        return NULL;
    resolved = g_build_filename(real, base, NULL);
    free(real);
    return resolved;
}

static gboolean
sqlite_open(LcDatabase *base, const gchar *path, GError **error)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    gint              rc;
    gchar            *errmsg = NULL;
    g_autofree gchar *name = NULL;
    gboolean          guarded = FALSE;
    int               open_flags;

    if (self->db != NULL) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                            "Database already open");
        return FALSE;
    }

    /*
     * In a directory the agent writes, no link leads out of it: the name
     * has none left, and SQLite refuses one that appears meanwhile.  Its
     * journals are opened beside the file, with O_NOFOLLOW, by SQLite.
     */
    if (g_strcmp0(path, ":memory:") != 0) {
        name = lc_guarded_name_for(path, &guarded);
        if (name == NULL) {
            g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_IO,
                        "Failed to open database '%s': it is not a regular "
                        "file inside the agent's own directory: %s",
                        path, g_strerror(errno));
            return FALSE;
        }
        /* A guarded name has no link left in it already. */
        if (!guarded) {
            gchar *resolved = sqlite_resolve_directory(path);

            if (resolved != NULL) {
                g_free(name);
                name = resolved;
            }
        }
        /*
         * Before the file is created.  An existing file is not new,
         * even when its messages table is empty.
         */
        {
            struct stat st;

            self->created = lstat(name, &st) != 0;
        }
        /* Before sqlite3_open_v2(), so new -wal and -shm copy 0600. */
        sqlite_modes_before_open(name, path, self->created);
    } else {
        self->created = TRUE;
    }
    /*
     * Not only a guarded path.  :memory: is not a file.  A build of
     * SQLite without the flag cannot refuse the link.
     */
    open_flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
                 SQLITE_OPEN_FULLMUTEX;
#ifdef SQLITE_OPEN_NOFOLLOW
    if (g_strcmp0(path, ":memory:") != 0)
        open_flags |= SQLITE_OPEN_NOFOLLOW;
#endif
    rc = sqlite3_open_v2(name != NULL ? name : path, &self->db,
                         open_flags, NULL);
    if (rc != SQLITE_OK) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_IO,
                    "Failed to open database '%s': %s",
                    path, sqlite3_errmsg(self->db));
        sqlite3_close(self->db);
        self->db = NULL;
        return FALSE;
    }

    /* Wait up to 5 seconds for another process, from the first statement */
    sqlite3_busy_timeout(self->db, 5000);

    /* Enable WAL mode for concurrent readers */
    rc = sqlite3_exec(self->db, "PRAGMA journal_mode=WAL;", NULL, NULL, &errmsg);
    if (rc != SQLITE_OK) {
        g_warning("Failed to set WAL mode: %s", errmsg);
        sqlite3_free(errmsg);
        errmsg = NULL;
    }

    /* NORMAL sync is safe with WAL (no fdatasync per frame write) */
    rc = sqlite3_exec(self->db, "PRAGMA synchronous=NORMAL;", NULL, NULL, &errmsg);
    if (rc != SQLITE_OK) {
        g_warning("Failed to set synchronous=NORMAL: %s", errmsg);
        sqlite3_free(errmsg);
        errmsg = NULL;
    }

    /* Per connection.  Not stored in the file.  Deleted pages are overwritten. */
    rc = sqlite3_exec(self->db, "PRAGMA secure_delete=ON;", NULL, NULL, &errmsg);
    if (rc != SQLITE_OK) {
        g_warning("Failed to set secure_delete: %s", errmsg);
        sqlite3_free(errmsg);
        errmsg = NULL;
    }

    /* Create schema */
    rc = sqlite3_exec(self->db, SCHEMA_SQL, NULL, NULL, &errmsg);
    if (rc != SQLITE_OK) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_IO,
                    "Failed to create schema: %s", errmsg);
        sqlite3_free(errmsg);
        sqlite3_close(self->db);
        self->db = NULL;
        return FALSE;
    }

    /*
     * last_activity arrived after the sessions table.  CREATE TABLE
     * IF NOT EXISTS does not add a column to a database that already
     * has the table, so an old file is altered here.  NULL loads as
     * "now", not as the epoch.
     */
    if (!sqlite_add_column(self->db, "sessions", "last_activity", "INTEGER",
                           error))
        goto fail;

    /*
     * generation is the persist counter a save or a deactivation
     * stamps on the row.  An older snapshot's upsert loses to it.
     * NULL is not a generation: the column is NOT NULL so a missing
     * value compares as 0, which is older than every real write.
     */
    if (!sqlite_add_column(self->db, "sessions", "generation",
                           "INTEGER NOT NULL DEFAULT 0", error))
        goto fail;

    /* Whose the ids are: NULL in a row stored before 0.48.0. */
    if (!sqlite_add_column(self->db, "sessions", "ai_logins", "TEXT", error) ||
        !sqlite_add_column(self->db, "archived_sessions", "ai_logins", "TEXT",
                           error))
        goto fail;

    /*
     * The text of a tracked message, and whether its turn reached the
     * CLI.  NULL is unknown: a row written before those columns existed.
     * INSERT OR REPLACE of the older columns would wipe these, so that
     * statement is an ON CONFLICT update of only the columns it names.
     */
    if (!sqlite_add_column(self->db, "messages", "body", "TEXT", error) ||
        !sqlite_add_column(self->db, "messages", "body_kept", "INTEGER",
                           error) ||
        !sqlite_add_column(self->db, "messages", "turn_started", "INTEGER",
                           error) ||
        !sqlite_add_column(self->db, "messages", "relayed", "INTEGER",
                           error) ||
        !sqlite_add_column(self->db, "messages", "message_id", "TEXT",
                           error) ||
        !sqlite_add_column(self->db, "messages", "thread_id", "TEXT",
                           error) ||
        !sqlite_add_column(self->db, "messages", "task_id", "TEXT",
                           error) ||
        !sqlite_add_column(self->db, "messages", "task_cgroup", "TEXT",
                           error) ||
        !sqlite_add_column(self->db, "messages", "session_dir", "TEXT",
                           error) ||
        !sqlite_add_column(self->db, "messages", "turn_facts", "INTEGER",
                           error))
        goto fail;

    if (!sqlite_table_has_column(self->db, "token_usage",
                                 "provider_total_micros") &&
        !sqlite_restate_token_usage_totals(self->db, error))
        goto fail;

    rc = sqlite3_exec(self->db,
        "CREATE INDEX IF NOT EXISTS idx_token_usage_provider_session "
        "ON token_usage(provider_session)",
        NULL, NULL, &errmsg);
    if (rc != SQLITE_OK) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_IO,
                    "Failed to index token_usage.provider_session: %s",
                    errmsg);
        sqlite3_free(errmsg);
        sqlite3_close(self->db);
        self->db = NULL;
        return FALSE;
    }

    g_info("SQLite database opened: %s", path);
    return TRUE;

fail:
    sqlite3_close(self->db);
    self->db = NULL;
    return FALSE;
}

static gboolean
sqlite_table_has_column(sqlite3 *db, const gchar *table, const gchar *column)
{
    sqlite3_stmt *stmt = NULL;
    gboolean      found;

    if (sqlite3_prepare_v2(db,
            "SELECT 1 FROM pragma_table_info(?1) WHERE name = ?2",
            -1, &stmt, NULL) != SQLITE_OK)
        return FALSE;

    sqlite3_bind_text(stmt, 1, table, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 2, column, -1, SQLITE_STATIC);
    found = sqlite3_step(stmt) == SQLITE_ROW;

    sqlite3_finalize(stmt);
    return found;
}

static GHashTable *
sqlite_read_cli_sessions(sqlite3 *db)
{
    GHashTable   *cli_sessions;
    sqlite3_stmt *stmt = NULL;

    cli_sessions = g_hash_table_new_full(g_str_hash, g_str_equal,
                                         g_free, g_free);

    if (sqlite3_prepare_v2(db,
            "SELECT session_key, ai_session_id FROM sessions "
            "WHERE ai_session_id IS NOT NULL",
            -1, &stmt, NULL) != SQLITE_OK) {
        g_hash_table_unref(cli_sessions);
        return NULL;
    }

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        g_hash_table_insert(cli_sessions,
            g_strdup((const gchar *)sqlite3_column_text(stmt, 0)),
            g_strdup((const gchar *)sqlite3_column_text(stmt, 1)));
    }

    if (sqlite3_finalize(stmt) != SQLITE_OK) {
        g_hash_table_unref(cli_sessions);
        return NULL;
    }

    return cli_sessions;
}

/*
 * A column a file made by an older version has not got.  Another process
 * may be opening the same file and add it first: then it is there, and
 * that is all that was wanted.
 */
static gboolean
sqlite_add_column(
    sqlite3     *db,
    const gchar *table,
    const gchar *column,
    const gchar *definition,
    GError     **error
){
    g_autofree gchar *sql = NULL;
    gchar *errmsg = NULL;

    if (sqlite_table_has_column(db, table, column))
        return TRUE;

    sql = g_strdup_printf("ALTER TABLE %s ADD COLUMN %s %s", table, column,
                          definition);
    if (sqlite3_exec(db, sql, NULL, NULL, &errmsg) == SQLITE_OK)
        return TRUE;

    if (sqlite_table_has_column(db, table, column)) {
        sqlite3_free(errmsg);
        return TRUE;
    }

    g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_IO,
                "Failed to add %s.%s: %s", table, column, errmsg);
    sqlite3_free(errmsg);
    return FALSE;
}

static gboolean
sqlite_restate_token_usage_totals(sqlite3 *db, GError **error)
{
    g_autoptr(GPtrArray)  rows = NULL;
    g_autoptr(GHashTable) cli_sessions = NULL;
    sqlite3_stmt         *stmt = NULL;
    guint                 i;

    if (sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK)
        return set_sqlite_error(error, db, "restate token usage begin");

    if (sqlite_table_has_column(db, "token_usage", "provider_total_micros"))
        goto commit;

    if (sqlite3_exec(db,
            "ALTER TABLE token_usage ADD COLUMN provider_session TEXT;"
            "ALTER TABLE token_usage ADD COLUMN provider_total_micros INTEGER",
            NULL, NULL, NULL) != SQLITE_OK)
        goto fail;

    if (sqlite3_prepare_v2(db,
            "SELECT id, recorded_at, session_key, channel, room, provider, "
            "       model, input_tokens, output_tokens, cost_usd_micros "
            "FROM token_usage ORDER BY id",
            -1, &stmt, NULL) != SQLITE_OK)
        goto fail;

    rows = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_db_token_usage_free);

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        g_ptr_array_add(rows, lc_db_token_usage_new(
            sqlite3_column_int64(stmt, 0),
            sqlite3_column_int64(stmt, 1),
            (const gchar *)sqlite3_column_text(stmt, 2),
            (const gchar *)sqlite3_column_text(stmt, 3),
            (const gchar *)sqlite3_column_text(stmt, 4),
            (const gchar *)sqlite3_column_text(stmt, 5),
            (const gchar *)sqlite3_column_text(stmt, 6),
            sqlite3_column_int64(stmt, 7),
            sqlite3_column_int64(stmt, 8),
            sqlite3_column_int64(stmt, 9)));
    }
    if (sqlite3_finalize(stmt) != SQLITE_OK)
        goto fail;

    cli_sessions = sqlite_read_cli_sessions(db);
    if (cli_sessions == NULL)
        goto fail;

    lc_db_token_usage_restate_totals(rows, cli_sessions);

    if (sqlite3_prepare_v2(db,
            "UPDATE token_usage SET cost_usd_micros = ?1, "
            "provider_session = ?2, provider_total_micros = ?3 "
            "WHERE id = ?4",
            -1, &stmt, NULL) != SQLITE_OK)
        goto fail;

    for (i = 0; i < rows->len; i++) {
        LcDbTokenUsage *row = g_ptr_array_index(rows, i);

        if (row->provider_total_micros < 0)
            continue;

        sqlite3_bind_int64(stmt, 1, row->cost_usd_micros);
        if (row->provider_session != NULL)
            sqlite3_bind_text(stmt, 2, row->provider_session, -1,
                              SQLITE_TRANSIENT);
        else
            sqlite3_bind_null(stmt, 2);
        sqlite3_bind_int64(stmt, 3, row->provider_total_micros);
        sqlite3_bind_int64(stmt, 4, row->id);

        if (sqlite3_step(stmt) != SQLITE_DONE) {
            sqlite3_finalize(stmt);
            goto fail;
        }
        sqlite3_reset(stmt);
        sqlite3_clear_bindings(stmt);
    }
    sqlite3_finalize(stmt);

commit:
    if (sqlite3_exec(db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK)
        goto fail;

    return TRUE;

fail:
    set_sqlite_error(error, db, "restate token usage");
    sqlite_rollback(db);
    return FALSE;
}

static void
sqlite_close(LcDatabase *base)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);

    if (self->db != NULL) {
        sqlite3_close(self->db);
        self->db = NULL;
    }
}

static gboolean
sqlite_is_open(LcDatabase *base)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    return self->db != NULL;
}

/*
 * sqlite_exec — execute a compile-time constant SQL statement.
 *
 * Security: this function MUST only ever be called with a compile-time
 * constant SQL literal (schema DDL, PRAGMA, etc.).  It passes the
 * string directly to sqlite3_exec() without parameter binding, so any
 * call that constructs the SQL from runtime data would introduce SQL
 * injection.  For queries that include runtime values use
 * sqlite3_prepare_v2() + sqlite3_bind_*() instead, as is done for every
 * other statement in this file.
 */
static gboolean
sqlite_exec(LcDatabase *base, const gchar *sql, GError **error)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    gchar            *errmsg = NULL;
    gint              rc;

    g_return_val_if_fail(self->db != NULL, FALSE);

    rc = sqlite3_exec(self->db, sql, NULL, NULL, &errmsg);
    if (rc != SQLITE_OK) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_IO,
                    "SQL exec failed: %s", errmsg);
        sqlite3_free(errmsg);
        return FALSE;
    }

    return TRUE;
}

/* ================================================================= */
/* Interface implementation: sessions                                 */
/* ================================================================= */

static gboolean
sqlite_save_session(
    LcDatabase  *base,
    const gchar *session_key,
    const gchar *ai_session_id,
    const gchar *sender,
    const gchar *channel,
    const gchar *room,
    const gchar *prompt_preview,
    gint64       created_at,
    GError     **error
){
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    sqlite3_stmt     *stmt = NULL;
    gint              rc;

    g_return_val_if_fail(self->db != NULL, FALSE);

    /*
     * ON CONFLICT updates the row in place.  INSERT OR REPLACE would
     * delete it first and clear last_activity, which is written by a
     * following statement.
     */
    rc = sqlite3_prepare_v2(self->db,
        "INSERT INTO sessions "
        "(session_key, ai_session_id, sender, channel, room, "
        " prompt_preview, created_at, active) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, 1) "
        "ON CONFLICT(session_key) DO UPDATE SET "
        "  ai_session_id  = excluded.ai_session_id, "
        "  ai_logins      = CASE "
        "      WHEN sessions.ai_session_id IS excluded.ai_session_id "
        "      THEN sessions.ai_logins ELSE NULL END, "
        "  sender         = excluded.sender, "
        "  channel        = excluded.channel, "
        "  room           = excluded.room, "
        "  prompt_preview = excluded.prompt_preview, "
        "  created_at     = excluded.created_at, "
        "  active         = 1",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK)
        return set_sqlite_error(error, self->db, "save_session prepare");

    sqlite3_bind_text(stmt, 1, null_safe(session_key), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, null_safe(ai_session_id), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, null_safe(sender), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, null_safe(channel), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, null_safe(room), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 6, null_safe(prompt_preview), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 7, created_at);

    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE)
        return set_sqlite_error(error, self->db, "save_session step");

    return TRUE;
}

static GPtrArray *
sqlite_load_sessions(LcDatabase *base, GError **error)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    sqlite3_stmt     *stmt = NULL;
    GPtrArray        *rows;
    gint              rc;

    g_return_val_if_fail(self->db != NULL, NULL);

    rc = sqlite3_prepare_v2(self->db,
        "SELECT session_key, ai_session_id, sender, channel, room, "
        "       prompt_preview, created_at, last_activity, ai_logins "
        "FROM sessions WHERE active = 1",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        set_sqlite_error(error, self->db, "load_sessions prepare");
        return NULL;
    }

    rows = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_db_session_free);

    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        LcDbSession *row;

        row = lc_db_session_new(
            (const gchar *)sqlite3_column_text(stmt, 0),
            (const gchar *)sqlite3_column_text(stmt, 1),
            (const gchar *)sqlite3_column_text(stmt, 2),
            (const gchar *)sqlite3_column_text(stmt, 3),
            (const gchar *)sqlite3_column_text(stmt, 4),
            (const gchar *)sqlite3_column_text(stmt, 5),
            sqlite3_column_int64(stmt, 6));
        /* NULL is 0 from sqlite3_column_int64: no clock stored. */
        if (sqlite3_column_type(stmt, 7) != SQLITE_NULL)
            row->last_activity = sqlite3_column_int64(stmt, 7);
        row->ai_logins = g_strdup((const gchar *)sqlite3_column_text(stmt, 8));
        g_ptr_array_add(rows, row);
    }

    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE) {
        set_sqlite_error(error, self->db, "load_sessions step");
        g_ptr_array_unref(rows);
        return NULL;
    }

    return rows;
}

static gboolean
sqlite_remove_session(
    LcDatabase  *base,
    const gchar *session_key,
    GError     **error
){
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    sqlite3_stmt     *stmt = NULL;
    gint              rc;

    g_return_val_if_fail(self->db != NULL, FALSE);

    /* Mark inactive instead of deleting to preserve history */
    rc = sqlite3_prepare_v2(self->db,
        "UPDATE sessions SET active = 0 WHERE session_key = ?",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK)
        return set_sqlite_error(error, self->db, "remove_session prepare");

    sqlite3_bind_text(stmt, 1, session_key, -1, SQLITE_TRANSIENT);

    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE)
        return set_sqlite_error(error, self->db, "remove_session step");

    return TRUE;
}

static gboolean
sqlite_set_session_last_activity(
    LcDatabase  *base,
    const gchar *session_key,
    gint64       last_activity,
    GError     **error
){
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    sqlite3_stmt     *stmt = NULL;
    gint              rc;

    g_return_val_if_fail(self->db != NULL, FALSE);

    rc = sqlite3_prepare_v2(self->db,
        "UPDATE sessions SET last_activity = ? WHERE session_key = ?",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK)
        return set_sqlite_error(error, self->db,
                                "set_session_last_activity prepare");

    sqlite3_bind_int64(stmt, 1, last_activity);
    sqlite3_bind_text(stmt, 2, session_key, -1, SQLITE_TRANSIENT);

    rc = sqlite3_step(stmt);
    if (rc == SQLITE_DONE && sqlite3_changes(self->db) == 0) {
        sqlite3_finalize(stmt);
        g_set_error(error, LC_ERROR, LC_ERROR_API_NOT_FOUND,
                    "No session with key '%s'", session_key);
        return FALSE;
    }
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE)
        return set_sqlite_error(error, self->db,
                                "set_session_last_activity step");

    return TRUE;
}

/* ================================================================= */
/* Interface implementation: archived sessions                        */
/* ================================================================= */

static gboolean
sqlite_save_archived_session(
    LcDatabase  *base,
    const gchar *key,
    const gchar *ai_session_id,
    const gchar *prompt_preview,
    gint64       created_at,
    gint64       closed_at,
    GError     **error
){
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    sqlite3_stmt     *stmt = NULL;
    gint              rc;

    g_return_val_if_fail(self->db != NULL, FALSE);

    rc = sqlite3_prepare_v2(self->db,
        "INSERT INTO archived_sessions "
        "(key, ai_session_id, prompt_preview, created_at, closed_at) "
        "VALUES (?, ?, ?, ?, ?)",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK)
        return set_sqlite_error(error, self->db,
                                "save_archived_session prepare");

    sqlite3_bind_text(stmt, 1, null_safe(key), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, null_safe(ai_session_id), -1,
                      SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, null_safe(prompt_preview), -1,
                      SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 4, created_at);
    sqlite3_bind_int64(stmt, 5, closed_at);

    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE)
        return set_sqlite_error(error, self->db,
                                "save_archived_session step");

    return TRUE;
}

static GPtrArray *
sqlite_load_archived_sessions(LcDatabase *base, GError **error)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    sqlite3_stmt     *stmt = NULL;
    GPtrArray        *rows;
    gint              rc;

    g_return_val_if_fail(self->db != NULL, NULL);

    rc = sqlite3_prepare_v2(self->db,
        "SELECT key, ai_session_id, prompt_preview, created_at, closed_at, "
        "       ai_logins FROM archived_sessions ORDER BY closed_at DESC",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        set_sqlite_error(error, self->db,
                         "load_archived_sessions prepare");
        return NULL;
    }

    rows = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_db_archived_session_free);

    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        LcDbArchivedSession *row = lc_db_archived_session_new(
            (const gchar *)sqlite3_column_text(stmt, 0),
            (const gchar *)sqlite3_column_text(stmt, 1),
            (const gchar *)sqlite3_column_text(stmt, 2),
            sqlite3_column_int64(stmt, 3),
            sqlite3_column_int64(stmt, 4));

        row->ai_logins = g_strdup((const gchar *)sqlite3_column_text(stmt, 5));
        g_ptr_array_add(rows, row);
    }

    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE) {
        set_sqlite_error(error, self->db,
                         "load_archived_sessions step");
        g_ptr_array_unref(rows);
        return NULL;
    }

    return rows;
}

static gboolean
sqlite_remove_archived_session(
    LcDatabase  *base,
    const gchar *ai_session_id,
    GError     **error
){
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    sqlite3_stmt     *stmt = NULL;
    gint              rc;

    g_return_val_if_fail(self->db != NULL, FALSE);

    rc = sqlite3_prepare_v2(self->db,
        "DELETE FROM archived_sessions WHERE ai_session_id = ?",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK)
        return set_sqlite_error(error, self->db,
                                "remove_archived_session prepare");

    sqlite3_bind_text(stmt, 1, ai_session_id, -1, SQLITE_TRANSIENT);

    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE)
        return set_sqlite_error(error, self->db,
                                "remove_archived_session step");

    return TRUE;
}

/* ================================================================= */
/* Interface implementation: messages                                 */
/* ================================================================= */

static gboolean
sqlite_save_message(
    LcDatabase  *base,
    const gchar *id,
    const gchar *session_key,
    const gchar *ai_session_id,
    const gchar *channel,
    const gchar *room,
    const gchar *sender,
    const gchar *body_preview,
    gint64       received_at,
    GError     **error
){
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    sqlite3_stmt     *stmt = NULL;
    gint              rc;

    g_return_val_if_fail(self->db != NULL, FALSE);

    /*
     * Not INSERT OR REPLACE: that deletes the row and inserts again, and
     * a row's body and flags, which this statement does not name, would
     * be gone.  A new id still leaves those columns NULL (unknown).
     */
    rc = sqlite3_prepare_v2(self->db,
        "INSERT INTO messages "
        "(id, session_key, ai_session_id, channel, room, sender, "
        " body_preview, received_at) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?) "
        "ON CONFLICT(id) DO UPDATE SET "
        "  session_key   = excluded.session_key, "
        "  ai_session_id = excluded.ai_session_id, "
        "  channel       = excluded.channel, "
        "  room          = excluded.room, "
        "  sender        = excluded.sender, "
        "  body_preview  = excluded.body_preview, "
        "  received_at   = excluded.received_at",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK)
        return set_sqlite_error(error, self->db, "save_message prepare");

    sqlite3_bind_text(stmt, 1, null_safe(id), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, null_safe(session_key), -1,
                      SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, null_safe(ai_session_id), -1,
                      SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, null_safe(channel), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, null_safe(room), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 6, null_safe(sender), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 7, null_safe(body_preview), -1,
                      SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 8, received_at);

    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE)
        return set_sqlite_error(error, self->db, "save_message step");

    return TRUE;
}

static void
sqlite_bind_flag(sqlite3_stmt *stmt, gint idx, gint flag)
{
    if (flag < 0)
        sqlite3_bind_null(stmt, idx);
    else
        sqlite3_bind_int(stmt, idx, flag);
}

/* Only an integer 0 or 1 is a stored flag.  Text, NULL and any other
 * number are unknown. */
static gint
sqlite_flag_01(sqlite3_stmt *stmt, gint idx)
{
    sqlite3_int64 value;

    if (sqlite3_column_type(stmt, idx) != SQLITE_INTEGER)
        return -1;
    /* All 64 bits: the low 32 of 1 << 32 are a 0 that nobody stored. */
    value = sqlite3_column_int64(stmt, idx);
    if (value != 0 && value != 1)
        return -1;
    return (gint)value;
}

/* NULL stays unknown.  An empty string is a fact that is absent. */
static gchar *
sqlite_dup_text(sqlite3_stmt *stmt, gint idx)
{
    const gchar *text;

    if (sqlite3_column_type(stmt, idx) == SQLITE_NULL)
        return NULL;

    text = (const gchar *)sqlite3_column_text(stmt, idx);
    return g_strdup(text);
}

static gboolean
sqlite_save_message_resume(
    LcDatabase  *base,
    const gchar *id,
    const gchar *session_key,
    const gchar *ai_session_id,
    const gchar *channel,
    const gchar *room,
    const gchar *sender,
    const gchar *body_preview,
    gint64       received_at,
    const gchar *body,
    gint         body_kept,
    gint         turn_started,
    GError     **error
){
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    sqlite3_stmt     *stmt = NULL;
    gint              rc;

    g_return_val_if_fail(self->db != NULL, FALSE);

    rc = sqlite3_prepare_v2(self->db,
        "INSERT INTO messages "
        "(id, session_key, ai_session_id, channel, room, sender, "
        " body_preview, received_at, body, body_kept, turn_started) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?) "
        "ON CONFLICT(id) DO UPDATE SET "
        "  session_key   = excluded.session_key, "
        "  ai_session_id = excluded.ai_session_id, "
        "  channel       = excluded.channel, "
        "  room          = excluded.room, "
        "  sender        = excluded.sender, "
        "  body_preview  = excluded.body_preview, "
        "  received_at   = excluded.received_at, "
        "  body          = excluded.body, "
        "  body_kept     = excluded.body_kept, "
        "  turn_started  = CASE WHEN messages.turn_started = 1 "
        "    THEN 1 ELSE excluded.turn_started END",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK)
        return set_sqlite_error(error, self->db,
                                "save_message_resume prepare");

    sqlite3_bind_text(stmt, 1, null_safe(id), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, null_safe(session_key), -1,
                      SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, null_safe(ai_session_id), -1,
                      SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, null_safe(channel), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, null_safe(room), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 6, null_safe(sender), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 7, null_safe(body_preview), -1,
                      SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 8, received_at);
    if (body_kept == 1 && body != NULL)
        sqlite3_bind_text(stmt, 9, body, -1, SQLITE_TRANSIENT);
    else
        sqlite3_bind_null(stmt, 9);
    sqlite_bind_flag(stmt, 10, body_kept);
    sqlite_bind_flag(stmt, 11, turn_started);

    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE)
        return set_sqlite_error(error, self->db,
                                "save_message_resume step");

    return TRUE;
}

static gboolean
sqlite_save_message_turn(
    LcDatabase  *base,
    const gchar *id,
    const gchar *session_key,
    const gchar *ai_session_id,
    const gchar *channel,
    const gchar *room,
    const gchar *sender,
    const gchar *body_preview,
    gint64       received_at,
    const gchar *body,
    gint         body_kept,
    gint         turn_started,
    gint         relayed,
    const gchar *message_id,
    const gchar *thread_id,
    const gchar *task_id,
    const gchar *task_cgroup,
    const gchar *session_dir,
    gint         turn_facts,
    GError     **error
){
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    sqlite3_stmt     *stmt = NULL;
    gint              rc;
    gboolean          known;

    g_return_val_if_fail(self->db != NULL, FALSE);

    /*
     * A row whose facts are already known does not go back to unknown.
     * The resume statement does not name these columns, so it cannot
     * clear them either.
     */
    known = (turn_facts == 1);
    rc = sqlite3_prepare_v2(self->db,
        "INSERT INTO messages "
        "(id, session_key, ai_session_id, channel, room, sender, "
        " body_preview, received_at, body, body_kept, turn_started, "
        " relayed, message_id, thread_id, task_id, task_cgroup, "
        " session_dir, turn_facts) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?) "
        "ON CONFLICT(id) DO UPDATE SET "
        "  session_key   = excluded.session_key, "
        "  ai_session_id = excluded.ai_session_id, "
        "  channel       = excluded.channel, "
        "  room          = excluded.room, "
        "  sender        = excluded.sender, "
        "  body_preview  = excluded.body_preview, "
        "  received_at   = excluded.received_at, "
        "  body          = excluded.body, "
        "  body_kept     = excluded.body_kept, "
        "  turn_started  = CASE WHEN messages.turn_started = 1 "
        "    THEN 1 ELSE excluded.turn_started END, "
        "  relayed       = CASE WHEN messages.turn_facts = 1 "
        "    AND (excluded.turn_facts IS NULL OR excluded.turn_facts != 1) "
        "    THEN messages.relayed ELSE excluded.relayed END, "
        "  message_id    = CASE WHEN messages.turn_facts = 1 "
        "    AND (excluded.turn_facts IS NULL OR excluded.turn_facts != 1) "
        "    THEN messages.message_id ELSE excluded.message_id END, "
        "  thread_id     = CASE WHEN messages.turn_facts = 1 "
        "    AND (excluded.turn_facts IS NULL OR excluded.turn_facts != 1) "
        "    THEN messages.thread_id ELSE excluded.thread_id END, "
        "  task_id       = CASE WHEN messages.turn_facts = 1 "
        "    AND (excluded.turn_facts IS NULL OR excluded.turn_facts != 1) "
        "    THEN messages.task_id ELSE excluded.task_id END, "
        "  task_cgroup   = CASE WHEN messages.turn_facts = 1 "
        "    AND (excluded.turn_facts IS NULL OR excluded.turn_facts != 1) "
        "    THEN messages.task_cgroup ELSE excluded.task_cgroup END, "
        "  session_dir   = CASE WHEN messages.turn_facts = 1 "
        "    AND (excluded.turn_facts IS NULL OR excluded.turn_facts != 1) "
        "    THEN messages.session_dir ELSE excluded.session_dir END, "
        "  turn_facts    = CASE WHEN messages.turn_facts = 1 THEN 1 "
        "    WHEN excluded.turn_facts = 1 THEN 1 "
        "    ELSE excluded.turn_facts END",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK)
        return set_sqlite_error(error, self->db,
                                "save_message_turn prepare");

    sqlite3_bind_text(stmt, 1, null_safe(id), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, null_safe(session_key), -1,
                      SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, null_safe(ai_session_id), -1,
                      SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, null_safe(channel), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, null_safe(room), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 6, null_safe(sender), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 7, null_safe(body_preview), -1,
                      SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 8, received_at);
    if (body_kept == 1 && body != NULL)
        sqlite3_bind_text(stmt, 9, body, -1, SQLITE_TRANSIENT);
    else
        sqlite3_bind_null(stmt, 9);
    sqlite_bind_flag(stmt, 10, body_kept);
    sqlite_bind_flag(stmt, 11, turn_started);
    if (!known) {
        sqlite3_bind_null(stmt, 12);
        sqlite3_bind_null(stmt, 13);
        sqlite3_bind_null(stmt, 14);
        sqlite3_bind_null(stmt, 15);
        sqlite3_bind_null(stmt, 16);
        sqlite3_bind_null(stmt, 17);
        sqlite3_bind_null(stmt, 18);
    } else {
        sqlite_bind_flag(stmt, 12, relayed);
        /* NULL stays unknown.  "" is a fact the caller knows is absent. */
        if (message_id != NULL)
            sqlite3_bind_text(stmt, 13, message_id, -1, SQLITE_TRANSIENT);
        else
            sqlite3_bind_null(stmt, 13);
        if (thread_id != NULL)
            sqlite3_bind_text(stmt, 14, thread_id, -1, SQLITE_TRANSIENT);
        else
            sqlite3_bind_null(stmt, 14);
        if (task_id != NULL)
            sqlite3_bind_text(stmt, 15, task_id, -1, SQLITE_TRANSIENT);
        else
            sqlite3_bind_null(stmt, 15);
        if (task_cgroup != NULL)
            sqlite3_bind_text(stmt, 16, task_cgroup, -1, SQLITE_TRANSIENT);
        else
            sqlite3_bind_null(stmt, 16);
        if (session_dir != NULL)
            sqlite3_bind_text(stmt, 17, session_dir, -1, SQLITE_TRANSIENT);
        else
            sqlite3_bind_null(stmt, 17);
        sqlite3_bind_int(stmt, 18, 1);
    }

    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE)
        return set_sqlite_error(error, self->db,
                                "save_message_turn step");

    return TRUE;
}

static gboolean
sqlite_mark_message_started(
    LcDatabase  *base,
    const gchar *id,
    GError     **error
){
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    sqlite3_stmt     *stmt = NULL;
    gint              rc;
    gint              changed;

    g_return_val_if_fail(self->db != NULL, FALSE);

    rc = sqlite3_prepare_v2(self->db,
        "UPDATE messages SET turn_started = 1 WHERE id = ?",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK)
        return set_sqlite_error(error, self->db,
                                "mark_message_started prepare");

    sqlite3_bind_text(stmt, 1, id, -1, SQLITE_TRANSIENT);

    /*
     * Before the step, so a stall here is a write that has not committed
     * and the CLI has not been given the text.  The ordinary save does
     * not call this: startup would stall the thread that loads.
     */
    sqlite_write_hook_call("message_started");

    if (sqlite_write_fail != NULL && sqlite_write_fail("message_started")) {
        sqlite3_finalize(stmt);
        g_set_error_literal(error, LC_ERROR, LC_ERROR_DATABASE,
                            "mark_message_started: injected failure");
        return FALSE;
    }

    rc = sqlite3_step(stmt);
    if (rc != SQLITE_DONE) {
        sqlite3_finalize(stmt);
        return set_sqlite_error(error, self->db,
                                "mark_message_started step");
    }

    changed = sqlite3_changes(self->db);
    sqlite3_finalize(stmt);

    if (changed == 0) {
        g_set_error(error, LC_ERROR, LC_ERROR_DATABASE,
                    "mark_message_started: no message '%s'", id);
        return FALSE;
    }

    return TRUE;
}

/* See LC_DB_MESSAGE_ROWS_MAX.  Bytes, not characters. */
#define BOUNDED(col, max) \
    "CASE WHEN length(CAST(" col " AS BLOB)) > " max \
    " THEN hex(zeroblob(" max " / 2 + 1)) ELSE " col " END"

static GPtrArray *
sqlite_load_messages(LcDatabase *base, GError **error)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    sqlite3_stmt     *stmt = NULL;
    GPtrArray        *rows;
    gsize             kept_bytes = 0;
    guint             left_out = 0;
    guint             seen = 0;
    gint              rc;

    g_return_val_if_fail(self->db != NULL, NULL);

    rc = sqlite3_prepare_v2(self->db,
        "SELECT CASE WHEN length(CAST(id AS BLOB)) <= "
        LC_DB_MESSAGE_ID_READ " THEN id END, "
        BOUNDED("session_key", LC_DB_MESSAGE_WORD_READ) ", "
        BOUNDED("ai_session_id", LC_DB_MESSAGE_WORD_READ) ", "
        BOUNDED("channel", LC_DB_MESSAGE_WORD_READ) ", "
        BOUNDED("room", LC_DB_MESSAGE_WORD_READ) ", "
        BOUNDED("sender", LC_DB_MESSAGE_WORD_READ) ", "
        BOUNDED("body_preview", LC_DB_MESSAGE_BODY_READ) ", "
        "received_at, "
        BOUNDED("body", LC_DB_MESSAGE_BODY_READ) ", "
        "body_kept, turn_started, relayed, "
        BOUNDED("message_id", LC_DB_MESSAGE_WORD_READ) ", "
        BOUNDED("thread_id", LC_DB_MESSAGE_WORD_READ) ", "
        BOUNDED("task_id", LC_DB_MESSAGE_WORD_READ) ", "
        BOUNDED("task_cgroup", LC_DB_MESSAGE_PATH_READ) ", "
        BOUNDED("session_dir", LC_DB_MESSAGE_PATH_READ) ", "
        "turn_facts "
        "FROM messages ORDER BY received_at ASC "
        "LIMIT " LC_DB_MESSAGE_ROWS_LIMIT,
        -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        set_sqlite_error(error, self->db, "load_messages prepare");
        return NULL;
    }

    rows = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_db_message_free);

    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        LcDbMessage *row;
        gint kept;

        if (++seen > LC_DB_MESSAGE_ROWS_MAX ||
            sqlite3_column_type(stmt, 0) == SQLITE_NULL) {
            left_out++;
            continue;
        }

        row = lc_db_message_new(
            (const gchar *)sqlite3_column_text(stmt, 0),
            (const gchar *)sqlite3_column_text(stmt, 1),
            (const gchar *)sqlite3_column_text(stmt, 2),
            (const gchar *)sqlite3_column_text(stmt, 3),
            (const gchar *)sqlite3_column_text(stmt, 4),
            (const gchar *)sqlite3_column_text(stmt, 5),
            (const gchar *)sqlite3_column_text(stmt, 6),
            sqlite3_column_int64(stmt, 7));
        kept = sqlite_flag_01(stmt, 9);
        row->turn_started = sqlite_flag_01(stmt, 10);
        row->body_kept = kept;
        row->turn_facts = sqlite_flag_01(stmt, 17);
        if (row->turn_facts == 1) {
            row->relayed = sqlite_flag_01(stmt, 11);
            row->message_id = sqlite_dup_text(stmt, 12);
            row->thread_id = sqlite_dup_text(stmt, 13);
            row->task_id = sqlite_dup_text(stmt, 14);
            row->task_cgroup = sqlite_dup_text(stmt, 15);
            row->session_dir = sqlite_dup_text(stmt, 16);
        } else {
            row->turn_facts = -1;
            row->relayed = -1;
        }
        if (kept == 1) {
            const gchar *body;

            body = (const gchar *)sqlite3_column_text(stmt, 8);
            if (body == NULL)
                row->body_kept = 0;
            else if ((kept_bytes += strlen(body)) >
                     LC_MESSAGE_TRACKER_KEPT_MAX)
                row->body_kept = -1;
            else
                row->body = g_strdup(body);
        }
        g_ptr_array_add(rows, row);
    }

    sqlite3_finalize(stmt);
    if (left_out > 0)
        g_warning("Tracked messages: some rows were not read: the table has "
                  "more than %d, or an id is too long",
                  LC_DB_MESSAGE_ROWS_MAX);

    if (rc != SQLITE_DONE) {
        set_sqlite_error(error, self->db, "load_messages step");
        g_ptr_array_unref(rows);
        return NULL;
    }

    return rows;
}

static gboolean
sqlite_remove_message(
    LcDatabase  *base,
    const gchar *id,
    GError     **error
){
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    sqlite3_stmt     *stmt = NULL;
    gint              rc;

    g_return_val_if_fail(self->db != NULL, FALSE);

    rc = sqlite3_prepare_v2(self->db,
        "DELETE FROM messages WHERE id = ?",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK)
        return set_sqlite_error(error, self->db, "remove_message prepare");

    sqlite3_bind_text(stmt, 1, id, -1, SQLITE_TRANSIENT);

    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE)
        return set_sqlite_error(error, self->db, "remove_message step");

    return TRUE;
}

static guint
sqlite_load_next_seq(LcDatabase *base)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    sqlite3_stmt     *stmt = NULL;
    guint             val = 1;
    gint              rc;

    if (self->db == NULL)
        return 1;

    rc = sqlite3_prepare_v2(self->db,
        "SELECT value FROM metadata WHERE key = 'next_seq'",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK)
        return 1;

    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        const gchar *text;

        text = (const gchar *)sqlite3_column_text(stmt, 0);
        if (text != NULL) {
            gint64 v;

            v = g_ascii_strtoll(text, NULL, 10);
            if (v > 0)
                val = (guint)v;
        }
    }

    sqlite3_finalize(stmt);
    return val;
}

static gboolean
sqlite_save_next_seq(LcDatabase *base, guint seq, GError **error)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    sqlite3_stmt     *stmt = NULL;
    gint              rc;
    g_autofree gchar *val = NULL;

    g_return_val_if_fail(self->db != NULL, FALSE);

    rc = sqlite3_prepare_v2(self->db,
        "INSERT OR REPLACE INTO metadata (key, value) VALUES ('next_seq', ?)",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK)
        return set_sqlite_error(error, self->db, "save_next_seq prepare");

    val = g_strdup_printf("%u", seq);
    sqlite3_bind_text(stmt, 1, val, -1, SQLITE_TRANSIENT);

    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE)
        return set_sqlite_error(error, self->db, "save_next_seq step");

    return TRUE;
}

/* ================================================================= */
/* Interface implementation: audit                                    */
/* ================================================================= */

static gboolean
sqlite_add_audit_entry(
    LcDatabase  *base,
    const gchar *action,
    const gchar *channel,
    const gchar *room,
    const gchar *sender,
    const gchar *session_key,
    const gchar *detail,
    GError     **error
){
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    sqlite3_stmt     *stmt = NULL;
    gint              rc;
    gint64            now;

    g_return_val_if_fail(self->db != NULL, FALSE);

    now = g_get_real_time() / G_USEC_PER_SEC;

    rc = sqlite3_prepare_v2(self->db,
        "INSERT INTO audit_log "
        "(timestamp, action, channel, room, sender, session_key, detail) "
        "VALUES (?, ?, ?, ?, ?, ?, ?)",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK)
        return set_sqlite_error(error, self->db,
                                "add_audit_entry prepare");

    sqlite3_bind_int64(stmt, 1, now);
    sqlite3_bind_text(stmt, 2, null_safe(action), -1, SQLITE_TRANSIENT);

    if (channel != NULL)
        sqlite3_bind_text(stmt, 3, channel, -1, SQLITE_TRANSIENT);
    else
        sqlite3_bind_null(stmt, 3);

    if (room != NULL)
        sqlite3_bind_text(stmt, 4, room, -1, SQLITE_TRANSIENT);
    else
        sqlite3_bind_null(stmt, 4);

    if (sender != NULL)
        sqlite3_bind_text(stmt, 5, sender, -1, SQLITE_TRANSIENT);
    else
        sqlite3_bind_null(stmt, 5);

    if (session_key != NULL)
        sqlite3_bind_text(stmt, 6, session_key, -1, SQLITE_TRANSIENT);
    else
        sqlite3_bind_null(stmt, 6);

    if (detail != NULL)
        sqlite3_bind_text(stmt, 7, detail, -1, SQLITE_TRANSIENT);
    else
        sqlite3_bind_null(stmt, 7);

    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE)
        return set_sqlite_error(error, self->db, "add_audit_entry step");

    return TRUE;
}

static GPtrArray *
sqlite_query_audit(
    LcDatabase  *base,
    const gchar *action,
    const gchar *channel,
    const gchar *sender,
    gint64       since,
    gint         limit,
    GError     **error
){
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    GString          *sql;
    GPtrArray        *params;
    sqlite3_stmt     *stmt = NULL;
    GPtrArray        *rows;
    gint              rc;
    gint              bind_idx;
    guint             pi;

    g_return_val_if_fail(self->db != NULL, NULL);

    sql = g_string_new(
        "SELECT id, timestamp, action, channel, room, sender, "
        "       session_key, detail "
        "FROM audit_log WHERE 1=1");
    params = g_ptr_array_new();

    if (action != NULL) {
        g_string_append(sql, " AND action = ?");
        g_ptr_array_add(params, (gpointer)action);
    }
    if (channel != NULL) {
        g_string_append(sql, " AND channel = ?");
        g_ptr_array_add(params, (gpointer)channel);
    }
    if (sender != NULL) {
        g_string_append(sql, " AND sender = ?");
        g_ptr_array_add(params, (gpointer)sender);
    }
    if (since > 0) {
        g_string_append(sql, " AND timestamp >= ?");
        /* handled specially below */
    }

    g_string_append(sql, " ORDER BY timestamp DESC");

    if (limit > 0)
        g_string_append_printf(sql, " LIMIT %d", limit);

    rc = sqlite3_prepare_v2(self->db, sql->str, -1, &stmt, NULL);
    g_string_free(sql, TRUE);

    if (rc != SQLITE_OK) {
        g_ptr_array_unref(params);
        set_sqlite_error(error, self->db, "query_audit prepare");
        return NULL;
    }

    bind_idx = 1;
    for (pi = 0; pi < params->len; pi++) {
        sqlite3_bind_text(stmt, bind_idx++,
                          (const gchar *)g_ptr_array_index(params, pi),
                          -1, SQLITE_TRANSIENT);
    }
    if (since > 0)
        sqlite3_bind_int64(stmt, bind_idx++, since);

    g_ptr_array_unref(params);

    rows = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_db_audit_entry_free);

    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        g_ptr_array_add(rows, lc_db_audit_entry_new(
            sqlite3_column_int64(stmt, 0),
            sqlite3_column_int64(stmt, 1),
            (const gchar *)sqlite3_column_text(stmt, 2),
            (const gchar *)sqlite3_column_text(stmt, 3),
            (const gchar *)sqlite3_column_text(stmt, 4),
            (const gchar *)sqlite3_column_text(stmt, 5),
            (const gchar *)sqlite3_column_text(stmt, 6),
            (const gchar *)sqlite3_column_text(stmt, 7)));
    }

    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE) {
        set_sqlite_error(error, self->db, "query_audit step");
        g_ptr_array_unref(rows);
        return NULL;
    }

    return rows;
}

/* ================================================================= */
/* GObject boilerplate                                                */
/* ================================================================= */

static void
lc_sqlite_database_dispose(GObject *object)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(object);

    sqlite_lock(self);
    if (self->db != NULL) {
        sqlite3_close(self->db);
        self->db = NULL;
    }
    sqlite_unlock(self);

    G_OBJECT_CLASS(lc_sqlite_database_parent_class)->dispose(object);
}

/* ------------------------------------------------------------------ */
/* Skill runs (Since 0.24.0)                                           */
/* ------------------------------------------------------------------ */

static gboolean
sqlite_add_skill_run(
    LcDatabase  *base,
    const gchar *skill_name,
    const gchar *session_key,
    const gchar *channel,
    const gchar *room,
    const gchar *sender,
    const gchar *trigger_matched,
    const gchar *outcome,
    const gchar *detail,
    gint64       recorded_at,
    GError     **error
){
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    sqlite3_stmt     *stmt = NULL;
    gint              rc;
    const gchar      *opt[7];
    gint              i;

    g_return_val_if_fail(self->db != NULL, FALSE);

    if (recorded_at <= 0)
        recorded_at = g_get_real_time() / G_USEC_PER_SEC;

    rc = sqlite3_prepare_v2(self->db,
        "INSERT INTO skill_runs "
        "(recorded_at, skill_name, session_key, channel, room, sender, "
        " trigger_matched, outcome, detail) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK)
        return set_sqlite_error(error, self->db, "add_skill_run prepare");

    sqlite3_bind_int64(stmt, 1, recorded_at);
    sqlite3_bind_text(stmt, 2, null_safe(skill_name), -1, SQLITE_TRANSIENT);

    opt[0] = session_key;
    opt[1] = channel;
    opt[2] = room;
    opt[3] = sender;
    opt[4] = trigger_matched;
    opt[5] = outcome;
    opt[6] = detail;

    for (i = 0; i < 7; i++) {
        if (opt[i] != NULL)
            sqlite3_bind_text(stmt, 3 + i, opt[i], -1, SQLITE_TRANSIENT);
        else
            sqlite3_bind_null(stmt, 3 + i);
    }

    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE)
        return set_sqlite_error(error, self->db, "add_skill_run step");

    return TRUE;
}

static GPtrArray *
sqlite_query_skill_runs(
    LcDatabase  *base,
    const gchar *skill_name,
    const gchar *outcome,
    gint64       since,
    gint         limit,
    GError     **error
){
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    GString          *sql;
    GPtrArray        *params;
    sqlite3_stmt     *stmt = NULL;
    GPtrArray        *rows;
    gint              rc;
    gint              bind_idx;
    guint             pi;

    g_return_val_if_fail(self->db != NULL, NULL);

    sql = g_string_new(
        "SELECT id, recorded_at, skill_name, session_key, channel, room, "
        "       sender, trigger_matched, outcome, detail "
        "FROM skill_runs WHERE 1=1");
    params = g_ptr_array_new();

    if (skill_name != NULL) {
        g_string_append(sql, " AND skill_name = ?");
        g_ptr_array_add(params, (gpointer)skill_name);
    }
    if (outcome != NULL) {
        g_string_append(sql, " AND outcome = ?");
        g_ptr_array_add(params, (gpointer)outcome);
    }
    if (since > 0)
        g_string_append(sql, " AND recorded_at >= ?");

    g_string_append(sql, " ORDER BY recorded_at DESC");

    if (limit > 0)
        g_string_append_printf(sql, " LIMIT %d", limit);

    rc = sqlite3_prepare_v2(self->db, sql->str, -1, &stmt, NULL);
    g_string_free(sql, TRUE);

    if (rc != SQLITE_OK) {
        g_ptr_array_unref(params);
        set_sqlite_error(error, self->db, "query_skill_runs prepare");
        return NULL;
    }

    bind_idx = 1;
    for (pi = 0; pi < params->len; pi++) {
        sqlite3_bind_text(stmt, bind_idx++,
                          (const gchar *)g_ptr_array_index(params, pi),
                          -1, SQLITE_TRANSIENT);
    }
    /* Bound last because the placeholder was appended last. */
    if (since > 0)
        sqlite3_bind_int64(stmt, bind_idx++, since);

    g_ptr_array_unref(params);

    rows = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_db_skill_run_free);

    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        g_ptr_array_add(rows, lc_db_skill_run_new(
            sqlite3_column_int64(stmt, 0),
            sqlite3_column_int64(stmt, 1),
            (const gchar *)sqlite3_column_text(stmt, 2),
            (const gchar *)sqlite3_column_text(stmt, 3),
            (const gchar *)sqlite3_column_text(stmt, 4),
            (const gchar *)sqlite3_column_text(stmt, 5),
            (const gchar *)sqlite3_column_text(stmt, 6),
            (const gchar *)sqlite3_column_text(stmt, 7),
            (const gchar *)sqlite3_column_text(stmt, 8),
            (const gchar *)sqlite3_column_text(stmt, 9)));
    }

    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE) {
        set_sqlite_error(error, self->db, "query_skill_runs step");
        g_ptr_array_unref(rows);
        return NULL;
    }

    return rows;
}

/* ------------------------------------------------------------------ */
/* Token usage (Since 0.24.0)                                          */
/* ------------------------------------------------------------------ */

static gboolean
sqlite_insert_token_usage(
    sqlite3     *db,
    const gchar *session_key,
    const gchar *channel,
    const gchar *room,
    const gchar *provider,
    const gchar *model,
    gint64       input_tokens,
    gint64       output_tokens,
    gint64       cost_usd_micros,
    const gchar *provider_session,
    gint64       provider_total_micros,
    gint64       recorded_at,
    GError     **error
){
    sqlite3_stmt     *stmt = NULL;
    gint              rc;
    const gchar      *opt[6];
    gint              i;

    /* Unlike audit_log, the caller supplies the timestamp so that
     * migrating between backends preserves cost history. */
    if (recorded_at <= 0)
        recorded_at = g_get_real_time() / G_USEC_PER_SEC;

    rc = sqlite3_prepare_v2(db,
        "INSERT INTO token_usage "
        "(recorded_at, session_key, channel, room, provider, model, "
        " provider_session, input_tokens, output_tokens, cost_usd_micros, "
        " provider_total_micros) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK)
        return set_sqlite_error(error, db, "add_token_usage prepare");

    sqlite3_bind_int64(stmt, 1, recorded_at);

    opt[0] = session_key;
    opt[1] = channel;
    opt[2] = room;
    opt[3] = provider;
    opt[4] = model;
    opt[5] = provider_session;

    for (i = 0; i < 6; i++) {
        if (opt[i] != NULL)
            sqlite3_bind_text(stmt, 2 + i, opt[i], -1, SQLITE_TRANSIENT);
        else
            sqlite3_bind_null(stmt, 2 + i);
    }

    sqlite3_bind_int64(stmt, 8, input_tokens);
    sqlite3_bind_int64(stmt, 9, output_tokens);
    sqlite3_bind_int64(stmt, 10, cost_usd_micros);
    if (provider_total_micros >= 0)
        sqlite3_bind_int64(stmt, 11, provider_total_micros);
    else
        sqlite3_bind_null(stmt, 11);

    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE)
        return set_sqlite_error(error, db, "add_token_usage step");

    return TRUE;
}

static gboolean
sqlite_add_token_usage(
    LcDatabase  *base,
    const gchar *session_key,
    const gchar *channel,
    const gchar *room,
    const gchar *provider,
    const gchar *model,
    gint64       input_tokens,
    gint64       output_tokens,
    gint64       cost_usd_micros,
    gint64       recorded_at,
    GError     **error
){
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);

    g_return_val_if_fail(self->db != NULL, FALSE);

    return sqlite_insert_token_usage(self->db, session_key, channel, room,
                                     provider, model, input_tokens,
                                     output_tokens, cost_usd_micros, NULL,
                                     -1, recorded_at, error);
}

static gboolean
sqlite_add_token_usage_total(
    LcDatabase  *base,
    const gchar *session_key,
    const gchar *channel,
    const gchar *room,
    const gchar *provider,
    const gchar *model,
    gint64       input_tokens,
    gint64       output_tokens,
    const gchar *provider_session,
    gint64       provider_total_micros,
    gint64       recorded_at,
    GError     **error
){
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    sqlite3_stmt     *stmt = NULL;
    gint64            previous = -1;
    gint              rc;

    g_return_val_if_fail(self->db != NULL, FALSE);

    if (!sqlite_exec(base, "BEGIN IMMEDIATE", error))
        return FALSE;

    if (provider_session != NULL) {
        rc = sqlite3_prepare_v2(self->db,
            "SELECT provider_total_micros FROM token_usage "
            "WHERE provider_session = ?1 "
            "AND provider_total_micros IS NOT NULL "
            "ORDER BY id DESC LIMIT 1",
            -1, &stmt, NULL);
        if (rc != SQLITE_OK)
            goto fail;

        sqlite3_bind_text(stmt, 1, provider_session, -1, SQLITE_TRANSIENT);
        rc = sqlite3_step(stmt);
        if (rc == SQLITE_ROW)
            previous = sqlite3_column_int64(stmt, 0);
        sqlite3_finalize(stmt);
        if (rc != SQLITE_ROW && rc != SQLITE_DONE)
            goto fail;
    }

    if (!sqlite_insert_token_usage(self->db, session_key, channel, room,
                                   provider, model, input_tokens,
                                   output_tokens,
                                   lc_db_token_usage_step(
                                       previous, provider_total_micros),
                                   provider_session, provider_total_micros,
                                   recorded_at, error)) {
        sqlite_rollback(self->db);
        return FALSE;
    }

    if (!sqlite_exec(base, "COMMIT", error)) {
        sqlite_rollback(self->db);
        return FALSE;
    }

    return TRUE;

fail:
    set_sqlite_error(error, self->db, "add_token_usage_total");
    sqlite_rollback(self->db);
    return FALSE;
}

static GPtrArray *
sqlite_query_token_usage(
    LcDatabase  *base,
    const gchar *model,
    const gchar *channel,
    gint64       since,
    gint         limit,
    GError     **error
){
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    GString          *sql;
    GPtrArray        *params;
    sqlite3_stmt     *stmt = NULL;
    GPtrArray        *rows;
    gint              rc;
    gint              bind_idx;
    guint             pi;

    g_return_val_if_fail(self->db != NULL, NULL);

    sql = g_string_new(
        "SELECT id, recorded_at, session_key, channel, room, provider, "
        "       model, input_tokens, output_tokens, cost_usd_micros, "
        "       provider_session, provider_total_micros "
        "FROM token_usage WHERE 1=1");
    params = g_ptr_array_new();

    if (model != NULL) {
        g_string_append(sql, " AND model = ?");
        g_ptr_array_add(params, (gpointer)model);
    }
    if (channel != NULL) {
        g_string_append(sql, " AND channel = ?");
        g_ptr_array_add(params, (gpointer)channel);
    }
    if (since > 0)
        g_string_append(sql, " AND recorded_at >= ?");

    g_string_append(sql, " ORDER BY recorded_at DESC, id DESC");

    if (limit > 0)
        g_string_append_printf(sql, " LIMIT %d", limit);

    rc = sqlite3_prepare_v2(self->db, sql->str, -1, &stmt, NULL);
    g_string_free(sql, TRUE);

    if (rc != SQLITE_OK) {
        g_ptr_array_unref(params);
        set_sqlite_error(error, self->db, "query_token_usage prepare");
        return NULL;
    }

    bind_idx = 1;
    for (pi = 0; pi < params->len; pi++) {
        sqlite3_bind_text(stmt, bind_idx++,
                          (const gchar *)g_ptr_array_index(params, pi),
                          -1, SQLITE_TRANSIENT);
    }
    if (since > 0)
        sqlite3_bind_int64(stmt, bind_idx++, since);

    g_ptr_array_unref(params);

    rows = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_db_token_usage_free);

    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        LcDbTokenUsage *row;

        row = lc_db_token_usage_new(
            sqlite3_column_int64(stmt, 0),
            sqlite3_column_int64(stmt, 1),
            (const gchar *)sqlite3_column_text(stmt, 2),
            (const gchar *)sqlite3_column_text(stmt, 3),
            (const gchar *)sqlite3_column_text(stmt, 4),
            (const gchar *)sqlite3_column_text(stmt, 5),
            (const gchar *)sqlite3_column_text(stmt, 6),
            sqlite3_column_int64(stmt, 7),
            sqlite3_column_int64(stmt, 8),
            sqlite3_column_int64(stmt, 9));
        row->provider_session =
            g_strdup((const gchar *)sqlite3_column_text(stmt, 10));
        if (sqlite3_column_type(stmt, 11) != SQLITE_NULL)
            row->provider_total_micros = sqlite3_column_int64(stmt, 11);
        g_ptr_array_add(rows, row);
    }

    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE) {
        set_sqlite_error(error, self->db, "query_token_usage step");
        g_ptr_array_unref(rows);
        return NULL;
    }

    return rows;
}

/* ------------------------------------------------------------------ */
/* Inbox (Since 0.25.0)                                                */
/* ------------------------------------------------------------------ */

/* Column order shared by every SELECT below, so the row builder can be
 * written once. */
#define INBOX_COLS \
    "id, created_at, updated_at, session_key, agent, kind, title, body, " \
    "state, priority, due_at, links, answered_at, answer"

static LcDbInboxItem *
inbox_row_from_stmt(sqlite3_stmt *stmt)
{
    return lc_db_inbox_item_new(
        sqlite3_column_int64(stmt, 0),
        sqlite3_column_int64(stmt, 1),
        sqlite3_column_int64(stmt, 2),
        (const gchar *)sqlite3_column_text(stmt, 3),
        (const gchar *)sqlite3_column_text(stmt, 4),
        (const gchar *)sqlite3_column_text(stmt, 5),
        (const gchar *)sqlite3_column_text(stmt, 6),
        (const gchar *)sqlite3_column_text(stmt, 7),
        (const gchar *)sqlite3_column_text(stmt, 8),
        (const gchar *)sqlite3_column_text(stmt, 9),
        sqlite3_column_int64(stmt, 10),
        (const gchar *)sqlite3_column_text(stmt, 11),
        sqlite3_column_int64(stmt, 12),
        (const gchar *)sqlite3_column_text(stmt, 13));
}

static gint64
sqlite_add_inbox_item(
    LcDatabase  *base,
    const gchar *session_key,
    const gchar *agent,
    const gchar *kind,
    const gchar *title,
    const gchar *body,
    const gchar *priority,
    gint64       due_at,
    const gchar *links,
    gint64       created_at,
    GError     **error
){
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    sqlite3_stmt     *stmt = NULL;
    gint              rc;
    gint64            new_id;

    g_return_val_if_fail(self->db != NULL, 0);

    if (created_at <= 0)
        created_at = g_get_real_time() / G_USEC_PER_SEC;
    if (kind == NULL)
        kind = LC_INBOX_KIND_NOTE;
    if (priority == NULL)
        priority = LC_INBOX_PRIORITY_NORMAL;

    rc = sqlite3_prepare_v2(self->db,
        "INSERT INTO inbox_items "
        "(created_at, updated_at, session_key, agent, kind, title, body, "
        " state, priority, due_at, links, answered_at, answer) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 0, NULL)",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        set_sqlite_error(error, self->db, "add_inbox_item prepare");
        return 0;
    }

    sqlite3_bind_int64(stmt, 1, created_at);
    sqlite3_bind_int64(stmt, 2, created_at);
    bind_text_or_null(stmt, 3, session_key);
    bind_text_or_null(stmt, 4, agent);
    sqlite3_bind_text(stmt, 5, kind, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 6, null_safe(title), -1, SQLITE_TRANSIENT);
    bind_text_or_null(stmt, 7, body);
    sqlite3_bind_text(stmt, 8, LC_INBOX_STATE_NEW, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 9, priority, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 10, due_at > 0 ? due_at : 0);
    bind_text_or_null(stmt, 11, links);

    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE) {
        set_sqlite_error(error, self->db, "add_inbox_item step");
        return 0;
    }

    /* The caller needs the id to address the item afterwards; returning
     * only TRUE would force a follow-up query that could race. */
    new_id = sqlite3_last_insert_rowid(self->db);
    return new_id;
}

static GPtrArray *
sqlite_query_inbox_items(
    LcDatabase  *base,
    const gchar *state,
    const gchar *kind,
    const gchar *session_key,
    gint64       since,
    gint         limit,
    GError     **error
){
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    GString          *sql;
    GPtrArray        *params;
    sqlite3_stmt     *stmt = NULL;
    GPtrArray        *rows;
    gint              rc;
    gint              bind_idx;
    guint             pi;

    g_return_val_if_fail(self->db != NULL, NULL);

    sql = g_string_new("SELECT " INBOX_COLS
                       " FROM inbox_items WHERE 1=1");
    params = g_ptr_array_new();

    if (state != NULL) {
        g_string_append(sql, " AND state = ?");
        g_ptr_array_add(params, (gpointer)state);
    }
    if (kind != NULL) {
        g_string_append(sql, " AND kind = ?");
        g_ptr_array_add(params, (gpointer)kind);
    }
    if (session_key != NULL) {
        g_string_append(sql, " AND session_key = ?");
        g_ptr_array_add(params, (gpointer)session_key);
    }
    if (since > 0)
        g_string_append(sql, " AND created_at >= ?");

    g_string_append(sql, " ORDER BY created_at DESC, id DESC");

    if (limit > 0)
        g_string_append_printf(sql, " LIMIT %d", limit);

    rc = sqlite3_prepare_v2(self->db, sql->str, -1, &stmt, NULL);
    g_string_free(sql, TRUE);

    if (rc != SQLITE_OK) {
        g_ptr_array_unref(params);
        set_sqlite_error(error, self->db, "query_inbox_items prepare");
        return NULL;
    }

    bind_idx = 1;
    for (pi = 0; pi < params->len; pi++) {
        sqlite3_bind_text(stmt, bind_idx++,
                          (const gchar *)g_ptr_array_index(params, pi),
                          -1, SQLITE_TRANSIENT);
    }
    /* Bound last because the placeholder was appended last. */
    if (since > 0)
        sqlite3_bind_int64(stmt, bind_idx++, since);

    g_ptr_array_unref(params);

    rows = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_db_inbox_item_free);

    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW)
        g_ptr_array_add(rows, inbox_row_from_stmt(stmt));

    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE) {
        set_sqlite_error(error, self->db, "query_inbox_items step");
        g_ptr_array_unref(rows);
        return NULL;
    }

    return rows;
}

static LcDbInboxItem *
sqlite_get_inbox_item(LcDatabase *base, gint64 id, GError **error)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    sqlite3_stmt     *stmt = NULL;
    LcDbInboxItem    *row  = NULL;
    gint              rc;

    g_return_val_if_fail(self->db != NULL, NULL);

    rc = sqlite3_prepare_v2(self->db,
        "SELECT " INBOX_COLS " FROM inbox_items WHERE id = ?",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        set_sqlite_error(error, self->db, "get_inbox_item prepare");
        return NULL;
    }

    sqlite3_bind_int64(stmt, 1, id);

    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW)
        row = inbox_row_from_stmt(stmt);

    sqlite3_finalize(stmt);

    /* A missing id is a NULL return with no error set: "no such item"
     * is a normal answer here, not a database failure. */
    if (rc != SQLITE_ROW && rc != SQLITE_DONE) {
        set_sqlite_error(error, self->db, "get_inbox_item step");
        return NULL;
    }

    return row;
}

static gboolean
sqlite_update_inbox_item(
    LcDatabase  *base,
    gint64       id,
    const gchar *state,
    const gchar *answer,
    gint64       answered_at,
    GError     **error
){
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    GString          *sql;
    sqlite3_stmt     *stmt = NULL;
    gint              rc;
    gint              bind_idx = 1;
    gint64            now;

    g_return_val_if_fail(self->db != NULL, FALSE);

    if (state == NULL && answer == NULL) {
        g_set_error(error, LC_ERROR, LC_ERROR_API_BAD_REQUEST,
                    "update_inbox_item: nothing to update");
        return FALSE;
    }

    now = g_get_real_time() / G_USEC_PER_SEC;

    sql = g_string_new("UPDATE inbox_items SET updated_at = ?");
    if (state != NULL)
        g_string_append(sql, ", state = ?");
    if (answer != NULL)
        g_string_append(sql, ", answer = ?, answered_at = ?");
    g_string_append(sql, " WHERE id = ?");

    rc = sqlite3_prepare_v2(self->db, sql->str, -1, &stmt, NULL);
    g_string_free(sql, TRUE);

    if (rc != SQLITE_OK)
        return set_sqlite_error(error, self->db, "update_inbox_item prepare");

    sqlite3_bind_int64(stmt, bind_idx++, now);
    if (state != NULL)
        sqlite3_bind_text(stmt, bind_idx++, state, -1, SQLITE_TRANSIENT);
    if (answer != NULL) {
        sqlite3_bind_text(stmt, bind_idx++, answer, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, bind_idx++,
                           answered_at > 0 ? answered_at : now);
    }
    sqlite3_bind_int64(stmt, bind_idx++, id);

    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE)
        return set_sqlite_error(error, self->db, "update_inbox_item step");

    /* UPDATE against a missing id succeeds silently in SQL.  Report it,
     * so a caller can distinguish it from a no-op without re-querying. */
    if (sqlite3_changes(self->db) == 0) {
        g_set_error(error, LC_ERROR, LC_ERROR_API_NOT_FOUND,
                    "No inbox item with id %" G_GINT64_FORMAT, id);
        return FALSE;
    }

    return TRUE;
}

static gboolean
sqlite_delete_inbox_item(LcDatabase *base, gint64 id, GError **error)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    sqlite3_stmt     *stmt = NULL;
    gint              rc;

    g_return_val_if_fail(self->db != NULL, FALSE);

    rc = sqlite3_prepare_v2(self->db,
        "DELETE FROM inbox_items WHERE id = ?", -1, &stmt, NULL);
    if (rc != SQLITE_OK)
        return set_sqlite_error(error, self->db, "delete_inbox_item prepare");

    sqlite3_bind_int64(stmt, 1, id);
    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE)
        return set_sqlite_error(error, self->db, "delete_inbox_item step");

    /* Same contract as update: a DELETE against a missing id succeeds
     * silently in SQL, and reporting that as success would make the UI
     * claim it removed something that never existed. */
    if (sqlite3_changes(self->db) == 0) {
        g_set_error(error, LC_ERROR, LC_ERROR_API_NOT_FOUND,
                    "No inbox item with id %" G_GINT64_FORMAT, id);
        return FALSE;
    }

    return TRUE;
}

#define ARCHIVE_GENERATION_KEY "session_archive_generation"

static const gchar *PERSIST_GENERATION_FLOOR_SQL =
    "SELECT MAX(v) FROM ("
    "  SELECT COALESCE(MAX(generation), 0) AS v FROM sessions"
    "  UNION ALL"
    "  SELECT COALESCE(MAX(CAST(value AS INTEGER)), 0) AS v"
    "  FROM metadata WHERE key = '" ARCHIVE_GENERATION_KEY "'"
    ")";

static void
sqlite_rollback(sqlite3 *db)
{
    sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
}

static gboolean
sqlite_read_archive_generation(sqlite3 *db, gint64 *generation, GError **error)
{
    sqlite3_stmt *stmt = NULL;
    gint          rc;

    rc = sqlite3_prepare_v2(db,
        "SELECT CAST(value AS INTEGER) FROM metadata WHERE key = ?",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK)
        return set_sqlite_error(error, db, "archive generation prepare");

    sqlite3_bind_text(stmt, 1, ARCHIVE_GENERATION_KEY, -1, SQLITE_STATIC);

    *generation = 0;
    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW)
        *generation = sqlite3_column_int64(stmt, 0);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_ROW && rc != SQLITE_DONE)
        return set_sqlite_error(error, db, "archive generation step");

    return TRUE;
}

static gboolean
sqlite_write_archive_generation(sqlite3 *db, gint64 generation, GError **error)
{
    sqlite3_stmt *stmt = NULL;
    gint          rc;
    gchar         text[32];

    g_snprintf(text, sizeof(text), "%" G_GINT64_FORMAT, generation);

    rc = sqlite3_prepare_v2(db,
        "INSERT INTO metadata (key, value) VALUES (?, ?) "
        "ON CONFLICT(key) DO UPDATE SET value = excluded.value "
        "WHERE CAST(metadata.value AS INTEGER) < CAST(excluded.value AS INTEGER)",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK)
        return set_sqlite_error(error, db, "archive generation write prepare");

    sqlite3_bind_text(stmt, 1, ARCHIVE_GENERATION_KEY, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 2, text, -1, SQLITE_TRANSIENT);

    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE)
        return set_sqlite_error(error, db, "archive generation write step");

    return TRUE;
}

/*
 * Applies only when generation is newer than the stored row.  A lost
 * comparison is success: the newer row stays, including one a
 * deactivation has already marked inactive.
 */
static gboolean
sqlite_save_session_generation(
    LcDatabase  *base,
    const gchar *session_key,
    const gchar *ai_session_id,
    const gchar *sender,
    const gchar *channel,
    const gchar *room,
    const gchar *prompt_preview,
    gint64       created_at,
    gint64       last_activity,
    gint64       generation,
    GError     **error
){
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    sqlite3_stmt     *stmt = NULL;
    gint              rc;

    g_return_val_if_fail(self->db != NULL, FALSE);

    rc = sqlite3_prepare_v2(self->db,
        "INSERT INTO sessions "
        "(session_key, ai_session_id, sender, channel, room, "
        " prompt_preview, created_at, active, generation, last_activity) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, 1, ?, ?) "
        "ON CONFLICT(session_key) DO UPDATE SET "
        "  ai_session_id  = excluded.ai_session_id, "
        "  ai_logins      = CASE "
        "      WHEN sessions.ai_session_id IS excluded.ai_session_id "
        "      THEN sessions.ai_logins ELSE NULL END, "
        "  sender         = excluded.sender, "
        "  channel        = excluded.channel, "
        "  room           = excluded.room, "
        "  prompt_preview = excluded.prompt_preview, "
        "  created_at     = excluded.created_at, "
        "  active         = 1, "
        "  generation     = excluded.generation, "
        "  last_activity  = CASE "
        "      WHEN excluded.last_activity IS NULL THEN sessions.last_activity "
        "      ELSE excluded.last_activity "
        "  END "
        "WHERE COALESCE(sessions.generation, 0) < excluded.generation",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK)
        return set_sqlite_error(error, self->db,
                                "save_session_generation prepare");

    sqlite3_bind_text(stmt, 1, null_safe(session_key), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, null_safe(ai_session_id), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, null_safe(sender), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, null_safe(channel), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, null_safe(room), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 6, null_safe(prompt_preview), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 7, created_at);
    sqlite3_bind_int64(stmt, 8, generation);
    if (last_activity > 0)
        sqlite3_bind_int64(stmt, 9, last_activity);
    else
        sqlite3_bind_null(stmt, 9);

    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE)
        return set_sqlite_error(error, self->db,
                                "save_session_generation step");

    return TRUE;
}

/*
 * Inactive tombstone at this generation.  The INSERT covers a key that
 * has never been written: a later snapshot must not be the statement
 * that creates the row as active.
 */
static gboolean
sqlite_deactivate_session_generation(
    LcDatabase  *base,
    const gchar *session_key,
    gint64       generation,
    GError     **error
){
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    sqlite3_stmt     *stmt = NULL;
    gint              rc;

    g_return_val_if_fail(self->db != NULL, FALSE);

    rc = sqlite3_prepare_v2(self->db,
        "INSERT INTO sessions "
        "(session_key, ai_session_id, active, generation) "
        "VALUES (?, '', 0, ?) "
        "ON CONFLICT(session_key) DO UPDATE SET "
        "  active     = 0, "
        "  generation = excluded.generation "
        "WHERE COALESCE(sessions.generation, 0) < excluded.generation",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK)
        return set_sqlite_error(error, self->db,
                                "deactivate_session_generation prepare");

    sqlite3_bind_text(stmt, 1, session_key, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, generation);

    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE)
        return set_sqlite_error(error, self->db,
                                "deactivate_session_generation step");

    return TRUE;
}

/*
 * One prepared statement with the key bound at ?1 and, when @generation
 * is above zero, the generation at ?2.  Run inside the drop's
 * transaction; the caller rolls back on failure.
 */
static gboolean
sqlite_drop_step(sqlite3 *db, const gchar *sql, const gchar *session_key,
                 gint64 generation, const gchar *context, GError **error)
{
    sqlite3_stmt *stmt = NULL;
    gint          rc;

    rc = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK)
        return set_sqlite_error(error, db, context);

    sqlite3_bind_text(stmt, 1, session_key, -1, SQLITE_TRANSIENT);
    if (generation > 0)
        sqlite3_bind_int64(stmt, 2, generation);

    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE)
        return set_sqlite_error(error, db, context);

    return TRUE;
}

/*
 * Drop one session (Since 0.30.18).  See lc_database_drop_session_generation()
 * for why the row is scrubbed to a tombstone rather than deleted.  One
 * IMMEDIATE transaction: whether the row was active, the scrub, the
 * archived rows and the archive generation move together.  The vfunc
 * wrapper holds the connection mutex; sqlite_exec() is the unlocked body.
 */
static gboolean
sqlite_drop_session_generation(
    LcDatabase  *base,
    const gchar *session_key,
    gint64       generation,
    gboolean    *existed,
    GError     **error
){
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    sqlite3_stmt     *stmt = NULL;
    gint              rc;

    g_return_val_if_fail(self->db != NULL, FALSE);

    *existed = FALSE;

    if (!sqlite_exec(base, "BEGIN IMMEDIATE", error))
        return FALSE;

    /* Was there a conversation to drop?  Read before the scrub. */
    rc = sqlite3_prepare_v2(self->db,
        "SELECT active FROM sessions WHERE session_key = ?",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        set_sqlite_error(error, self->db, "drop_session read prepare");
        sqlite_rollback(self->db);
        return FALSE;
    }
    sqlite3_bind_text(stmt, 1, session_key, -1, SQLITE_TRANSIENT);
    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW)
        *existed = sqlite3_column_int(stmt, 0) != 0;
    sqlite3_finalize(stmt);
    if (rc != SQLITE_ROW && rc != SQLITE_DONE) {
        set_sqlite_error(error, self->db, "drop_session read step");
        sqlite_rollback(self->db);
        return FALSE;
    }

    /* The tombstone: the key and the generation, nothing else. */
    if (!sqlite_drop_step(self->db,
            "INSERT INTO sessions "
            "(session_key, ai_session_id, active, generation) "
            "VALUES (?1, '', 0, ?2) "
            "ON CONFLICT(session_key) DO UPDATE SET "
            "  ai_session_id  = '', "
            "  sender         = NULL, "
            "  channel        = NULL, "
            "  room           = NULL, "
            "  prompt_preview = NULL, "
            "  created_at     = NULL, "
            "  last_activity  = NULL, "
            "  active         = 0, "
            "  generation     = excluded.generation "
            "WHERE COALESCE(sessions.generation, 0) < excluded.generation",
            session_key, generation, "drop_session scrub", error) ||
        !sqlite_drop_step(self->db,
            "DELETE FROM archived_sessions WHERE key = ?1",
            session_key, 0, "drop_session archive", error) ||
        !sqlite_drop_step(self->db,
            "DELETE FROM session_turns WHERE session_key = ?1",
            session_key, 0, "drop_session turns", error) ||
        !sqlite_write_archive_generation(self->db, generation, error))
    {
        sqlite_rollback(self->db);
        *existed = FALSE;
        return FALSE;
    }

    if (!sqlite_exec(base, "COMMIT", error)) {
        sqlite_rollback(self->db);
        *existed = FALSE;
        return FALSE;
    }

    return TRUE;
}

static gboolean
sqlite_set_session_logins(
    LcDatabase  *base,
    const gchar *session_key,
    const gchar *ai_session_id,
    const gchar *ai_logins,
    GError     **error
){
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    sqlite3_stmt     *stmt = NULL;
    gint              rc;
    gboolean          ok = FALSE;

    sqlite_lock(self);
    if (self->db == NULL) {
        sqlite_unlock(self);
        g_return_val_if_reached(FALSE);
    }
    rc = sqlite3_prepare_v2(self->db,
        "UPDATE sessions SET ai_logins = ? "
        "WHERE session_key = ? AND ai_session_id = ?",
        -1, &stmt, NULL);
    if (rc == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, ai_logins, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, session_key, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 3, ai_session_id, -1, SQLITE_TRANSIENT);
        rc = sqlite3_step(stmt);
        ok = rc == SQLITE_DONE;
    }
    if (!ok)
        set_sqlite_error(error, self->db, "set_session_logins");
    sqlite3_finalize(stmt);
    sqlite_unlock(self);
    return ok;
}

static gboolean
sqlite_persist_generation_floor(
    LcDatabase *base,
    gint64     *generation,
    GError    **error
){
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    sqlite3_stmt     *stmt = NULL;
    gint              rc;

    g_return_val_if_fail(self->db != NULL, FALSE);
    g_return_val_if_fail(generation != NULL, FALSE);

    rc = sqlite3_prepare_v2(self->db, PERSIST_GENERATION_FLOOR_SQL,
                            -1, &stmt, NULL);
    if (rc != SQLITE_OK)
        return set_sqlite_error(error, self->db,
                                "persist_generation_floor prepare");

    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW)
        *generation = sqlite3_column_int64(stmt, 0);
    else
        *generation = 0;
    sqlite3_finalize(stmt);

    if (rc != SQLITE_ROW && rc != SQLITE_DONE)
        return set_sqlite_error(error, self->db,
                                "persist_generation_floor step");

    return TRUE;
}

static gboolean
sqlite_insert_archived_row(LcSqliteDatabase *self, LcDbArchivedSession *row,
                           GError **error)
{
    sqlite3_stmt *stmt = NULL;
    gint          rc;

    rc = sqlite3_prepare_v2(self->db,
        "INSERT INTO archived_sessions "
        "(key, ai_session_id, prompt_preview, created_at, closed_at, "
        " ai_logins) VALUES (?, ?, ?, ?, ?, ?)",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK)
        return set_sqlite_error(error, self->db,
                                "replace_archived insert prepare");

    sqlite3_bind_text(stmt, 1, null_safe(row->key), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, null_safe(row->ai_session_id), -1,
                      SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, null_safe(row->prompt_preview), -1,
                      SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 4, row->created_at);
    sqlite3_bind_int64(stmt, 5, row->closed_at);
    sqlite3_bind_text(stmt, 6, row->ai_logins, -1, SQLITE_TRANSIENT);

    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE)
        return set_sqlite_error(error, self->db,
                                "replace_archived insert step");

    return TRUE;
}

/*
 * BEGIN IMMEDIATE so a newer save cannot delete between the generation
 * check and the replace.  The vfunc wrapper holds the connection mutex
 * across this whole transaction, including ROLLBACK.  sqlite_exec() here
 * is the unlocked body: the locked vfunc would deadlock.
 */
static gboolean
sqlite_replace_archived_generation(
    LcDatabase *base,
    GPtrArray  *rows,
    gint64      generation,
    GError    **error
){
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    gint64            stored = 0;
    guint             i;

    g_return_val_if_fail(self->db != NULL, FALSE);

    if (!sqlite_exec(base, "BEGIN IMMEDIATE", error))
        return FALSE;

    if (!sqlite_read_archive_generation(self->db, &stored, error)) {
        sqlite_rollback(self->db);
        return FALSE;
    }

    /*
     * Test seam.  The connection mutex is already held.  Another
     * thread's deactivation blocks on it and runs after COMMIT or
     * ROLLBACK, so this rollback cannot undo the tombstone.
     */
    sqlite_pause_inside_archive_txn();

    /* A later save or a later snapshot already published the archive. */
    if (stored >= generation) {
        sqlite_rollback(self->db);
        return TRUE;
    }

    if (!sqlite_exec(base, "DELETE FROM archived_sessions", error)) {
        sqlite_rollback(self->db);
        return FALSE;
    }

    if (rows != NULL) {
        for (i = 0; i < rows->len; i++) {
            LcDbArchivedSession *row;

            row = (LcDbArchivedSession *)g_ptr_array_index(rows, i);
            if (!sqlite_insert_archived_row(self, row, error)) {
                sqlite_rollback(self->db);
                return FALSE;
            }
        }
    }

    if (!sqlite_write_archive_generation(self->db, generation, error)) {
        sqlite_rollback(self->db);
        return FALSE;
    }

    if (!sqlite_exec(base, "COMMIT", error)) {
        sqlite_rollback(self->db);
        return FALSE;
    }

    return TRUE;
}

static void
lc_sqlite_database_finalize(GObject *object)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(object);

    g_mutex_clear(&self->lock);

    G_OBJECT_CLASS(lc_sqlite_database_parent_class)->finalize(object);
}

static void
lc_sqlite_database_class_init(LcSqliteDatabaseClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose = lc_sqlite_database_dispose;
    object_class->finalize = lc_sqlite_database_finalize;
}

static void
lc_sqlite_database_init(LcSqliteDatabase *self)
{
    self->db = NULL;
    g_mutex_init(&self->lock);
}

/* Locked iface entries.  The bodies above stay unlocked. */

static gboolean
sqlite_replace_archived_generation_locked(
    LcDatabase *base,
    GPtrArray  *rows,
    gint64      generation,
    GError    **error
)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    gboolean result = FALSE;

    sqlite_lock(self);
    result = sqlite_replace_archived_generation(base, rows, generation, error);
    sqlite_unlock(self);
    g_mutex_lock(&sqlite_seam_mu);
    if (sqlite_count_lock_waiters &&
        !g_atomic_int_get(&sqlite_lock_enabled)) {
        sqlite_overlap_finished = TRUE;
        g_cond_broadcast(&sqlite_seam_cond);
    }
    g_mutex_unlock(&sqlite_seam_mu);
    return result;
}


static gboolean
sqlite_deactivate_session_generation_locked(
    LcDatabase  *base,
    const gchar *session_key,
    gint64       generation,
    GError     **error
)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    gboolean result = FALSE;

    sqlite_lock(self);
    result = sqlite_deactivate_session_generation(base, session_key, generation, error);
    sqlite_unlock(self);
    return result;
}


static gboolean
sqlite_drop_session_generation_locked(
    LcDatabase  *base,
    const gchar *session_key,
    gint64       generation,
    gboolean    *existed,
    GError     **error
)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    gboolean result = FALSE;

    sqlite_lock(self);
    result = sqlite_drop_session_generation(base, session_key, generation,
                                            existed, error);
    sqlite_unlock(self);
    return result;
}


static gboolean
sqlite_save_session_generation_locked(
    LcDatabase  *base,
    const gchar *session_key,
    const gchar *ai_session_id,
    const gchar *sender,
    const gchar *channel,
    const gchar *room,
    const gchar *prompt_preview,
    gint64       created_at,
    gint64       last_activity,
    gint64       generation,
    GError     **error
)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    gboolean result = FALSE;

    sqlite_lock(self);
    result = sqlite_save_session_generation(base, session_key, ai_session_id, sender, channel, room, prompt_preview, created_at, last_activity, generation, error);
    sqlite_unlock(self);
    return result;
}


static gboolean
sqlite_persist_generation_floor_locked(
    LcDatabase *base,
    gint64     *generation,
    GError    **error
)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    gboolean result = FALSE;

    sqlite_lock(self);
    result = sqlite_persist_generation_floor(base, generation, error);
    sqlite_unlock(self);
    return result;
}


static gboolean
sqlite_set_session_last_activity_locked(
    LcDatabase  *base,
    const gchar *session_key,
    gint64       last_activity,
    GError     **error
)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    gboolean result = FALSE;

    sqlite_lock(self);
    result = sqlite_set_session_last_activity(base, session_key, last_activity, error);
    sqlite_unlock(self);
    return result;
}


static gboolean
sqlite_save_archived_session_locked(
    LcDatabase  *base,
    const gchar *key,
    const gchar *ai_session_id,
    const gchar *prompt_preview,
    gint64       created_at,
    gint64       closed_at,
    GError     **error
)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    gboolean result = FALSE;

    sqlite_lock(self);
    result = sqlite_save_archived_session(base, key, ai_session_id, prompt_preview, created_at, closed_at, error);
    sqlite_unlock(self);
    return result;
}


static GPtrArray *
sqlite_load_archived_sessions_locked(LcDatabase *base, GError **error)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    GPtrArray * result = NULL;

    sqlite_lock(self);
    result = sqlite_load_archived_sessions(base, error);
    sqlite_unlock(self);
    return result;
}


static gboolean
sqlite_remove_archived_session_locked(
    LcDatabase  *base,
    const gchar *ai_session_id,
    GError     **error
)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    gboolean result = FALSE;

    sqlite_lock(self);
    result = sqlite_remove_archived_session(base, ai_session_id, error);
    sqlite_unlock(self);
    return result;
}


static GPtrArray *
sqlite_query_inbox_items_locked(
    LcDatabase  *base,
    const gchar *state,
    const gchar *kind,
    const gchar *session_key,
    gint64       since,
    gint         limit,
    GError     **error
)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    GPtrArray * result = NULL;

    sqlite_lock(self);
    result = sqlite_query_inbox_items(base, state, kind, session_key, since, limit, error);
    sqlite_unlock(self);
    return result;
}


static gboolean
sqlite_update_inbox_item_locked(
    LcDatabase  *base,
    gint64       id,
    const gchar *state,
    const gchar *answer,
    gint64       answered_at,
    GError     **error
)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    gboolean result = FALSE;

    sqlite_lock(self);
    result = sqlite_update_inbox_item(base, id, state, answer, answered_at, error);
    sqlite_unlock(self);
    return result;
}


static gboolean
sqlite_delete_inbox_item_locked(LcDatabase *base, gint64 id, GError **error)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    gboolean result = FALSE;

    sqlite_lock(self);
    result = sqlite_delete_inbox_item(base, id, error);
    sqlite_unlock(self);
    return result;
}


static gint64
sqlite_add_inbox_item_locked(
    LcDatabase  *base,
    const gchar *session_key,
    const gchar *agent,
    const gchar *kind,
    const gchar *title,
    const gchar *body,
    const gchar *priority,
    gint64       due_at,
    const gchar *links,
    gint64       created_at,
    GError     **error
)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    gint64 result = 0;

    sqlite_lock(self);
    result = sqlite_add_inbox_item(base, session_key, agent, kind, title, body, priority, due_at, links, created_at, error);
    sqlite_unlock(self);
    return result;
}


static LcDbInboxItem *
sqlite_get_inbox_item_locked(LcDatabase *base, gint64 id, GError **error)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    LcDbInboxItem * result = NULL;

    sqlite_lock(self);
    result = sqlite_get_inbox_item(base, id, error);
    sqlite_unlock(self);
    return result;
}


static GPtrArray *
sqlite_query_skill_runs_locked(
    LcDatabase  *base,
    const gchar *skill_name,
    const gchar *outcome,
    gint64       since,
    gint         limit,
    GError     **error
)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    GPtrArray * result = NULL;

    sqlite_lock(self);
    result = sqlite_query_skill_runs(base, skill_name, outcome, since, limit, error);
    sqlite_unlock(self);
    return result;
}


static gboolean
sqlite_add_skill_run_locked(
    LcDatabase  *base,
    const gchar *skill_name,
    const gchar *session_key,
    const gchar *channel,
    const gchar *room,
    const gchar *sender,
    const gchar *trigger_matched,
    const gchar *outcome,
    const gchar *detail,
    gint64       recorded_at,
    GError     **error
)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    gboolean result = FALSE;

    sqlite_write_hook_call("skill_run");
    sqlite_lock(self);
    result = sqlite_add_skill_run(base, skill_name, session_key, channel, room, sender, trigger_matched, outcome, detail, recorded_at, error);
    sqlite_unlock(self);
    return result;
}


static gboolean
sqlite_count_rows(
    LcDatabase  *base,
    gint64      *messages,
    gint64      *audit_entries,
    GError     **error
)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    sqlite3_stmt     *stmt = NULL;
    gboolean          ok = FALSE;

    g_return_val_if_fail(self->db != NULL, FALSE);

    sqlite_lock(self);
    if (sqlite3_prepare_v2(self->db,
                           "SELECT (SELECT COUNT(*) FROM messages), "
                           "       (SELECT COUNT(*) FROM audit_log)",
                           -1, &stmt, NULL) == SQLITE_OK &&
        sqlite3_step(stmt) == SQLITE_ROW) {
        *messages = sqlite3_column_int64(stmt, 0);
        *audit_entries = sqlite3_column_int64(stmt, 1);
        ok = TRUE;
    } else {
        set_sqlite_error(error, self->db, "count_rows");
    }
    sqlite3_finalize(stmt);
    sqlite_unlock(self);
    return ok;
}


static GPtrArray *
sqlite_sum_token_usage(
    LcDatabase  *base,
    GError     **error
)
{
    LcSqliteDatabase     *self = LC_SQLITE_DATABASE(base);
    sqlite3_stmt         *stmt = NULL;
    g_autoptr(GPtrArray)  rows = NULL;
    gint                  rc;

    g_return_val_if_fail(self->db != NULL, NULL);

    rows = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_db_token_usage_free);

    sqlite_lock(self);
    rc = sqlite3_prepare_v2(self->db,
        "SELECT COUNT(*), MAX(recorded_at), model, SUM(input_tokens), "
        "       SUM(output_tokens), SUM(cost_usd_micros) "
        "FROM token_usage GROUP BY model ORDER BY model",
        -1, &stmt, NULL);
    if (rc == SQLITE_OK) {
        while ((rc = sqlite3_step(stmt)) == SQLITE_ROW)
            g_ptr_array_add(rows, lc_db_token_usage_new(
                sqlite3_column_int64(stmt, 0),
                sqlite3_column_int64(stmt, 1),
                NULL, NULL, NULL, NULL,
                (const gchar *)sqlite3_column_text(stmt, 2),
                sqlite3_column_int64(stmt, 3),
                sqlite3_column_int64(stmt, 4),
                sqlite3_column_int64(stmt, 5)));
    }
    if (rc != SQLITE_DONE) {
        set_sqlite_error(error, self->db, "sum_token_usage");
        g_clear_pointer(&rows, g_ptr_array_unref);
    }
    sqlite3_finalize(stmt);
    sqlite_unlock(self);
    return g_steal_pointer(&rows);
}


static GPtrArray *
sqlite_query_token_usage_locked(
    LcDatabase  *base,
    const gchar *model,
    const gchar *channel,
    gint64       since,
    gint         limit,
    GError     **error
)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    GPtrArray * result = NULL;

    sqlite_lock(self);
    result = sqlite_query_token_usage(base, model, channel, since, limit, error);
    sqlite_unlock(self);
    return result;
}


static gboolean
sqlite_add_token_usage_total_locked(
    LcDatabase  *base,
    const gchar *session_key,
    const gchar *channel,
    const gchar *room,
    const gchar *provider,
    const gchar *model,
    gint64       input_tokens,
    gint64       output_tokens,
    const gchar *provider_session,
    gint64       provider_total_micros,
    gint64       recorded_at,
    GError     **error
)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    gboolean result = FALSE;

    sqlite_write_hook_call("token_usage");
    sqlite_lock(self);
    result = sqlite_add_token_usage_total(base, session_key, channel, room, provider, model, input_tokens, output_tokens, provider_session, provider_total_micros, recorded_at, error);
    sqlite_unlock(self);
    return result;
}


static gboolean
sqlite_add_token_usage_locked(
    LcDatabase  *base,
    const gchar *session_key,
    const gchar *channel,
    const gchar *room,
    const gchar *provider,
    const gchar *model,
    gint64       input_tokens,
    gint64       output_tokens,
    gint64       cost_usd_micros,
    gint64       recorded_at,
    GError     **error
)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    gboolean result = FALSE;

    sqlite_write_hook_call("token_usage");
    sqlite_lock(self);
    result = sqlite_add_token_usage(base, session_key, channel, room, provider, model, input_tokens, output_tokens, cost_usd_micros, recorded_at, error);
    sqlite_unlock(self);
    return result;
}


static gboolean
sqlite_add_audit_entry_locked(
    LcDatabase  *base,
    const gchar *action,
    const gchar *channel,
    const gchar *room,
    const gchar *sender,
    const gchar *session_key,
    const gchar *detail,
    GError     **error
)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    gboolean result = FALSE;

    sqlite_lock(self);
    result = sqlite_add_audit_entry(base, action, channel, room, sender, session_key, detail, error);
    sqlite_unlock(self);
    return result;
}


static GPtrArray *
sqlite_query_audit_locked(
    LcDatabase  *base,
    const gchar *action,
    const gchar *channel,
    const gchar *sender,
    gint64       since,
    gint         limit,
    GError     **error
)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    GPtrArray * result = NULL;

    sqlite_lock(self);
    result = sqlite_query_audit(base, action, channel, sender, since, limit, error);
    sqlite_unlock(self);
    return result;
}


static GPtrArray *
sqlite_load_sessions_locked(LcDatabase *base, GError **error)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    GPtrArray * result = NULL;

    sqlite_lock(self);
    result = sqlite_load_sessions(base, error);
    sqlite_unlock(self);
    return result;
}


static gboolean
sqlite_save_session_locked(
    LcDatabase  *base,
    const gchar *session_key,
    const gchar *ai_session_id,
    const gchar *sender,
    const gchar *channel,
    const gchar *room,
    const gchar *prompt_preview,
    gint64       created_at,
    GError     **error
)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    gboolean result = FALSE;

    sqlite_lock(self);
    result = sqlite_save_session(base, session_key, ai_session_id, sender, channel, room, prompt_preview, created_at, error);
    sqlite_unlock(self);
    return result;
}


static gboolean
sqlite_remove_session_locked(
    LcDatabase  *base,
    const gchar *session_key,
    GError     **error
)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    gboolean result = FALSE;

    sqlite_lock(self);
    result = sqlite_remove_session(base, session_key, error);
    sqlite_unlock(self);
    return result;
}


static GPtrArray *
sqlite_load_messages_locked(LcDatabase *base, GError **error)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    GPtrArray * result = NULL;

    sqlite_lock(self);
    result = sqlite_load_messages(base, error);
    sqlite_unlock(self);
    return result;
}


static gboolean
sqlite_save_message_locked(
    LcDatabase  *base,
    const gchar *id,
    const gchar *session_key,
    const gchar *ai_session_id,
    const gchar *channel,
    const gchar *room,
    const gchar *sender,
    const gchar *body_preview,
    gint64       received_at,
    GError     **error
)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    gboolean result = FALSE;

    sqlite_lock(self);
    result = sqlite_save_message(base, id, session_key, ai_session_id, channel, room, sender, body_preview, received_at, error);
    sqlite_unlock(self);
    return result;
}


static gboolean
sqlite_save_message_resume_locked(
    LcDatabase  *base,
    const gchar *id,
    const gchar *session_key,
    const gchar *ai_session_id,
    const gchar *channel,
    const gchar *room,
    const gchar *sender,
    const gchar *body_preview,
    gint64       received_at,
    const gchar *body,
    gint         body_kept,
    gint         turn_started,
    GError     **error
)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    gboolean result = FALSE;

    sqlite_lock(self);
    result = sqlite_save_message_resume(base, id, session_key, ai_session_id,
                                        channel, room, sender, body_preview,
                                        received_at, body, body_kept,
                                        turn_started, error);
    sqlite_unlock(self);
    return result;
}

static gboolean
sqlite_save_message_turn_locked(
    LcDatabase  *base,
    const gchar *id,
    const gchar *session_key,
    const gchar *ai_session_id,
    const gchar *channel,
    const gchar *room,
    const gchar *sender,
    const gchar *body_preview,
    gint64       received_at,
    const gchar *body,
    gint         body_kept,
    gint         turn_started,
    gint         relayed,
    const gchar *message_id,
    const gchar *thread_id,
    const gchar *task_id,
    const gchar *task_cgroup,
    const gchar *session_dir,
    gint         turn_facts,
    GError     **error
){
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    gboolean result = FALSE;

    sqlite_lock(self);
    result = sqlite_save_message_turn(base, id, session_key, ai_session_id,
                                      channel, room, sender, body_preview,
                                      received_at, body, body_kept,
                                      turn_started, relayed, message_id,
                                      thread_id, task_id, task_cgroup,
                                      session_dir, turn_facts, error);
    sqlite_unlock(self);
    return result;
}


static gboolean
sqlite_mark_message_started_locked(
    LcDatabase  *base,
    const gchar *id,
    GError     **error
)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    gboolean result = FALSE;

    sqlite_lock(self);
    result = sqlite_mark_message_started(base, id, error);
    sqlite_unlock(self);
    return result;
}


static gboolean
sqlite_remove_message_locked(
    LcDatabase  *base,
    const gchar *id,
    GError     **error
)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    gboolean result = FALSE;

    sqlite_lock(self);
    result = sqlite_remove_message(base, id, error);
    sqlite_unlock(self);
    return result;
}


static guint
sqlite_load_next_seq_locked(LcDatabase *base)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    guint result = 0;

    sqlite_lock(self);
    result = sqlite_load_next_seq(base);
    sqlite_unlock(self);
    return result;
}


static gboolean
sqlite_save_next_seq_locked(LcDatabase *base, guint seq, GError **error)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    gboolean result = FALSE;

    sqlite_lock(self);
    result = sqlite_save_next_seq(base, seq, error);
    sqlite_unlock(self);
    return result;
}


/*
 * No connection lock.  is_open reads the pointer and runs no statement.
 * save_sessions_async checks it on the calling thread while it builds
 * the snapshot, before the worker is queued.  Taking the lock there
 * waits out an archive transaction another thread already holds, and
 * the second save is never started.
 */
static gboolean
sqlite_is_open_locked(LcDatabase *base)
{
    return sqlite_is_open(base);
}


static gboolean
sqlite_open_locked(LcDatabase *base, const gchar *path, GError **error)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    gboolean result = FALSE;

    sqlite_lock(self);
    result = sqlite_open(base, path, error);
    sqlite_unlock(self);
    return result;
}


static void
sqlite_close_locked(LcDatabase *base)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    sqlite_lock(self);
    sqlite_close(base);
    sqlite_unlock(self);
}


static gboolean
sqlite_exec_locked(LcDatabase *base, const gchar *sql, GError **error)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    gboolean result = FALSE;

    sqlite_lock(self);
    result = sqlite_exec(base, sql, error);
    sqlite_unlock(self);
    return result;
}


/* ================================================================= */
/* Per-turn CLI session records (Since 0.31.0)                        */
/* ================================================================= */

/*
 * Record one successful turn and prune the session's oldest records past
 * @keep, in one IMMEDIATE transaction: a reader never sees the session
 * over its bound, and a failed prune does not leave the insert behind.
 * The DELETE first makes a second record for one message replace the
 * first as the newest, rather than keep its old place in the order.
 * The vfunc wrapper holds the connection mutex.
 */
static gboolean
sqlite_add_turn_record(
    LcDatabase  *base,
    const gchar *session_key,
    const gchar *login,
    const gchar *message_id,
    const gchar *cli_session_id,
    gint64       recorded_at,
    guint        keep,
    GError     **error
){
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    sqlite3_stmt     *stmt = NULL;
    gint              rc;

    g_return_val_if_fail(self->db != NULL, FALSE);

    if (!sqlite_exec(base, "BEGIN IMMEDIATE", error))
        return FALSE;

    /* ---- A record for this message already: it is replaced ---- */
    rc = sqlite3_prepare_v2(self->db,
        "DELETE FROM session_turns WHERE session_key = ?1 "
        "AND message_id = ?2",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK)
        goto fail;
    sqlite3_bind_text(stmt, 1, session_key, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, message_id, -1, SQLITE_TRANSIENT);
    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    stmt = NULL;
    if (rc != SQLITE_DONE)
        goto fail;

    /* ---- The record ---- */
    rc = sqlite3_prepare_v2(self->db,
        "INSERT INTO session_turns "
        "(session_key, login, message_id, cli_session_id, recorded_at) "
        "VALUES (?1, ?2, ?3, ?4, ?5)",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK)
        goto fail;
    sqlite3_bind_text(stmt, 1, session_key, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, login, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, message_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, cli_session_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 5, recorded_at);
    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    stmt = NULL;
    if (rc != SQLITE_DONE)
        goto fail;

    /* ---- The bound: everything older than the newest @keep goes ---- */
    rc = sqlite3_prepare_v2(self->db,
        "DELETE FROM session_turns WHERE session_key = ?1 AND id NOT IN "
        "(SELECT id FROM session_turns WHERE session_key = ?1 "
        " ORDER BY id DESC LIMIT ?2)",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK)
        goto fail;
    sqlite3_bind_text(stmt, 1, session_key, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, (sqlite3_int64)keep);
    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    stmt = NULL;
    if (rc != SQLITE_DONE)
        goto fail;

    if (!sqlite_exec(base, "COMMIT", error)) {
        sqlite_rollback(self->db);
        return FALSE;
    }
    return TRUE;

fail:
    set_sqlite_error(error, self->db, "add_turn_record");
    sqlite_rollback(self->db);
    return FALSE;
}

/* Look up one turn's record.  None is not an error. */
static gboolean
sqlite_get_turn_record(
    LcDatabase  *base,
    const gchar *session_key,
    const gchar *message_id,
    gboolean    *found,
    gchar      **login,
    gchar      **cli_session_id,
    gint64      *recorded_at,
    GError     **error
){
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    sqlite3_stmt     *stmt = NULL;
    gint              rc;

    g_return_val_if_fail(self->db != NULL, FALSE);

    *found = FALSE;

    rc = sqlite3_prepare_v2(self->db,
        "SELECT login, cli_session_id, recorded_at FROM session_turns "
        "WHERE session_key = ?1 AND message_id = ?2",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK)
        return set_sqlite_error(error, self->db, "get_turn_record prepare");

    sqlite3_bind_text(stmt, 1, session_key, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, message_id, -1, SQLITE_TRANSIENT);

    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        *found = TRUE;
        *login = g_strdup((const gchar *)sqlite3_column_text(stmt, 0));
        *cli_session_id = g_strdup(
            (const gchar *)sqlite3_column_text(stmt, 1));
        *recorded_at = sqlite3_column_int64(stmt, 2);
    }
    sqlite3_finalize(stmt);

    if (rc != SQLITE_ROW && rc != SQLITE_DONE)
        return set_sqlite_error(error, self->db, "get_turn_record step");

    return TRUE;
}

static gboolean
sqlite_add_turn_record_locked(
    LcDatabase  *base,
    const gchar *session_key,
    const gchar *login,
    const gchar *message_id,
    const gchar *cli_session_id,
    gint64       recorded_at,
    guint        keep,
    GError     **error
){
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    gboolean result;

    sqlite_lock(self);
    result = sqlite_add_turn_record(base, session_key, login, message_id,
                                    cli_session_id, recorded_at, keep,
                                    error);
    sqlite_unlock(self);
    return result;
}

static gboolean
sqlite_get_turn_record_locked(
    LcDatabase  *base,
    const gchar *session_key,
    const gchar *message_id,
    gboolean    *found,
    gchar      **login,
    gchar      **cli_session_id,
    gint64      *recorded_at,
    GError     **error
){
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    gboolean result;

    sqlite_lock(self);
    result = sqlite_get_turn_record(base, session_key, message_id, found,
                                    login, cli_session_id, recorded_at,
                                    error);
    sqlite_unlock(self);
    return result;
}

static gchar *
sqlite_meta_get(LcDatabase *base, const gchar *key, GError **error)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    sqlite3_stmt     *stmt = NULL;
    gchar            *value = NULL;
    gint              rc;

    g_return_val_if_fail(key != NULL, NULL);
    if (self->db == NULL) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_DATABASE,
                            "meta_get: database is closed");
        return NULL;
    }

    rc = sqlite3_prepare_v2(self->db,
        "SELECT value FROM metadata WHERE key = ?",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        set_sqlite_error(error, self->db, "meta_get prepare");
        return NULL;
    }
    sqlite3_bind_text(stmt, 1, key, -1, SQLITE_TRANSIENT);
    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW &&
        sqlite3_column_type(stmt, 0) != SQLITE_NULL)
        value = g_strdup((const gchar *)sqlite3_column_text(stmt, 0));
    else if (rc != SQLITE_ROW && rc != SQLITE_DONE) {
        set_sqlite_error(error, self->db, "meta_get step");
        sqlite3_finalize(stmt);
        return NULL;
    }
    sqlite3_finalize(stmt);
    return value;
}

static gboolean
sqlite_meta_set(
    LcDatabase  *base,
    const gchar *key,
    const gchar *value,
    GError     **error
){
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    sqlite3_stmt     *stmt = NULL;
    gint              rc;

    g_return_val_if_fail(key != NULL && value != NULL, FALSE);
    if (self->db == NULL) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_DATABASE,
                            "meta_set: database is closed");
        return FALSE;
    }

    rc = sqlite3_prepare_v2(self->db,
        "INSERT OR REPLACE INTO metadata (key, value) VALUES (?, ?)",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK)
        return set_sqlite_error(error, self->db, "meta_set prepare");

    sqlite3_bind_text(stmt, 1, key, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, value, -1, SQLITE_TRANSIENT);
    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE)
        return set_sqlite_error(error, self->db, "meta_set step");
    return TRUE;
}

static gchar *
sqlite_meta_get_locked(LcDatabase *base, const gchar *key, GError **error)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    gchar *value;

    sqlite_lock(self);
    value = sqlite_meta_get(base, key, error);
    sqlite_unlock(self);
    return value;
}

static gboolean
sqlite_meta_set_locked(
    LcDatabase  *base,
    const gchar *key,
    const gchar *value,
    GError     **error
){
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    gboolean ok;

    sqlite_lock(self);
    ok = sqlite_meta_set(base, key, value, error);
    sqlite_unlock(self);
    return ok;
}

static gboolean
sqlite_was_created_locked(LcDatabase *base)
{
    LcSqliteDatabase *self = LC_SQLITE_DATABASE(base);
    gboolean created;

    sqlite_lock(self);
    created = self->created;
    sqlite_unlock(self);
    return created;
}

static void
lc_sqlite_database_iface_init(LcDatabaseInterface *iface)
{
    iface->open     = sqlite_open_locked;
    iface->close    = sqlite_close_locked;
    iface->is_open  = sqlite_is_open_locked;
    iface->exec     = sqlite_exec_locked;

    iface->save_session    = sqlite_save_session_locked;
    iface->load_sessions   = sqlite_load_sessions_locked;
    iface->remove_session  = sqlite_remove_session_locked;
    iface->set_session_last_activity = sqlite_set_session_last_activity_locked;
    iface->save_session_generation = sqlite_save_session_generation_locked;
    iface->deactivate_session_generation =
        sqlite_deactivate_session_generation_locked;
    iface->set_session_logins = sqlite_set_session_logins;
    iface->persist_generation_floor = sqlite_persist_generation_floor_locked;
    iface->replace_archived_generation =
        sqlite_replace_archived_generation_locked;
    iface->drop_session_generation =
        sqlite_drop_session_generation_locked;
    iface->add_turn_record = sqlite_add_turn_record_locked;
    iface->get_turn_record = sqlite_get_turn_record_locked;

    iface->save_archived_session    = sqlite_save_archived_session_locked;
    iface->load_archived_sessions   = sqlite_load_archived_sessions_locked;
    iface->remove_archived_session  = sqlite_remove_archived_session_locked;

    iface->save_message    = sqlite_save_message_locked;
    iface->save_message_resume = sqlite_save_message_resume_locked;
    iface->mark_message_started = sqlite_mark_message_started_locked;
    iface->load_messages   = sqlite_load_messages_locked;
    iface->remove_message  = sqlite_remove_message_locked;
    iface->load_next_seq   = sqlite_load_next_seq_locked;
    iface->save_next_seq   = sqlite_save_next_seq_locked;

    iface->add_audit_entry = sqlite_add_audit_entry_locked;
    iface->add_skill_run      = sqlite_add_skill_run_locked;
    iface->query_skill_runs   = sqlite_query_skill_runs_locked;
    iface->add_token_usage    = sqlite_add_token_usage_locked;
    iface->add_token_usage_total = sqlite_add_token_usage_total_locked;
    iface->query_token_usage  = sqlite_query_token_usage_locked;
    iface->sum_token_usage    = sqlite_sum_token_usage;
    iface->count_rows         = sqlite_count_rows;

    iface->add_inbox_item     = sqlite_add_inbox_item_locked;
    iface->query_inbox_items  = sqlite_query_inbox_items_locked;
    iface->get_inbox_item     = sqlite_get_inbox_item_locked;
    iface->update_inbox_item  = sqlite_update_inbox_item_locked;
    iface->delete_inbox_item  = sqlite_delete_inbox_item_locked;
    iface->query_audit     = sqlite_query_audit_locked;

    iface->meta_get     = sqlite_meta_get_locked;
    iface->meta_set     = sqlite_meta_set_locked;
    iface->was_created  = sqlite_was_created_locked;
    iface->save_message_turn = sqlite_save_message_turn_locked;
}

LcSqliteDatabase *
lc_sqlite_database_new(void)
{
    return g_object_new(LC_TYPE_SQLITE_DATABASE, NULL);
}
