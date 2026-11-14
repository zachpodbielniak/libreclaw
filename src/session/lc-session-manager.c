/*
 * lc-session-manager.c - Session lifecycle manager
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include "util/lc-source.h"
#include <yaml-glib.h>

#define SESSION_PERSIST_FILENAME "sessions.yaml"

/* ========================================================================= */
/* LcSessionManager private structure                                        */
/* ========================================================================= */

/**
 * LcArchivedSession:
 *
 * A closed session preserved in the archive so it can be resumed
 * via !switch_session.
 */
typedef struct {
    gchar  *key;
    gchar  *ai_session_id;
    gchar  *prompt_preview;
    gint64  created_at;
    gint64  closed_at;
} LcArchivedSession;

static LcArchivedSession *
lc_archived_session_new(
    const gchar *key,
    const gchar *ai_session_id,
    const gchar *prompt_preview,
    gint64       created_at,
    gint64       closed_at
){
    LcArchivedSession *a;

    a = g_slice_new0(LcArchivedSession);
    a->key            = g_strdup(key);
    a->ai_session_id  = g_strdup(ai_session_id);
    a->prompt_preview = g_strdup(prompt_preview);
    a->created_at     = created_at;
    a->closed_at      = closed_at;

    return a;
}

static void
lc_archived_session_free(LcArchivedSession *a)
{
    if (a == NULL)
        return;

    g_free(a->key);
    g_free(a->ai_session_id);
    g_free(a->prompt_preview);
    g_slice_free(LcArchivedSession, a);
}

struct _LcSessionManager
{
    GObject      parent_instance;

    GHashTable  *sessions;         /* gchar* -> LcSession* */
    GPtrArray   *session_archive;  /* array of LcArchivedSession* */
    gint         max_sessions;
    gint         timeout_minutes;
    gchar       *model;
    gchar       *system_prompt;
    gchar       *workspace;
    gchar       *persist_dir;
    LcHooks     *hooks;
    GStrv        model_chain;      /* fallback model chain (deep copy) */
    LcFailover  *failover;         /* limit failover list, nullable */
    gchar       *prompt_suffix;    /* pushed to new sessions */
    gint         watchdog_timeout_s; /* pushed to new sessions; -1 = keep
                                      * the LcSession default */
    LcDatabase     *database;         /* optional SQLite backend */
    guint           reap_timer_id;
};

/*
 * Lifecycle signals (Since 0.25.0).
 *
 * Sessions are created from six call sites in lc-app.c and removed from
 * three more.  Anything that must track session lifetime -- MCP config
 * provisioning, for one -- hooks these rather than each call site, so
 * adding a seventh caller cannot silently skip it.
 */
enum {
    SIGNAL_SESSION_CREATED,
    SIGNAL_SESSION_REMOVED,
    N_SM_SIGNALS
};

static guint sm_signals[N_SM_SIGNALS];

G_DEFINE_FINAL_TYPE(LcSessionManager, lc_session_manager, G_TYPE_OBJECT)

/* ========================================================================= */
/* Reap timer callback                                                       */
/* ========================================================================= */

/*
 * Periodic callback invoked every 60 seconds to remove sessions
 * that have exceeded the inactivity timeout.
 */
static gboolean
reap_timer_cb(gpointer user_data)
{
    LcSessionManager *self = LC_SESSION_MANAGER(user_data);

    lc_session_manager_reap_expired(self);
    return G_SOURCE_CONTINUE;
}

/* ========================================================================= */
/* Dispose / finalize                                                        */
/* ========================================================================= */

static void
lc_session_manager_dispose(GObject *object)
{
    LcSessionManager *self = LC_SESSION_MANAGER(object);

    /* Remove the reap timer if it is still active */
    if (self->reap_timer_id > 0) {
        lc_source_remove(self->reap_timer_id);
        self->reap_timer_id = 0;
    }

    g_clear_pointer(&self->sessions, g_hash_table_destroy);
    if (self->session_archive != NULL) {
        g_ptr_array_unref(self->session_archive);
        self->session_archive = NULL;
    }
    g_clear_object(&self->database);

    G_OBJECT_CLASS(lc_session_manager_parent_class)->dispose(object);
}

static void
lc_session_manager_finalize(GObject *object)
{
    LcSessionManager *self = LC_SESSION_MANAGER(object);

    g_free(self->model);
    g_free(self->system_prompt);
    g_free(self->prompt_suffix);
    g_free(self->workspace);
    g_free(self->persist_dir);
    lc_hooks_free(self->hooks);
    g_strfreev(self->model_chain);
    g_clear_object(&self->failover);

    G_OBJECT_CLASS(lc_session_manager_parent_class)->finalize(object);
}

/* ========================================================================= */
/* Class / instance init                                                     */
/* ========================================================================= */

static void
lc_session_manager_class_init(LcSessionManagerClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose  = lc_session_manager_dispose;
    object_class->finalize = lc_session_manager_finalize;

    /**
     * LcSessionManager::session-created:
     * @self: the manager
     * @session_key: the new session's key
     * @session: the new #LcSession
     *
     * Since: 0.25.0
     */
    sm_signals[SIGNAL_SESSION_CREATED] = g_signal_new(
        "session-created", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL, G_TYPE_NONE, 2,
        G_TYPE_STRING, LC_TYPE_SESSION);

    /**
     * LcSessionManager::session-removed:
     * @self: the manager
     * @session_key: the removed session's key
     *
     * Emitted after the session is gone, so the #LcSession itself is not
     * passed -- it may already have been finalized.
     *
     * Since: 0.25.0
     */
    sm_signals[SIGNAL_SESSION_REMOVED] = g_signal_new(
        "session-removed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL, G_TYPE_NONE, 1,
        G_TYPE_STRING);
}

static void
lc_session_manager_init(LcSessionManager *self)
{
    self->sessions       = NULL;
    self->max_sessions   = 0;
    self->timeout_minutes = 0;
    self->reap_timer_id  = 0;
    self->watchdog_timeout_s = -1;
}

/* ========================================================================= */
/* Constructor                                                               */
/* ========================================================================= */

/*
 * lc_session_manager_new:
 * @max_sessions: the maximum number of concurrent sessions allowed
 * @timeout_minutes: inactivity timeout in minutes before a session expires
 * @model: the AI model identifier to pass to new sessions
 * @system_prompt: the system prompt to prime new sessions with
 * @workspace: the filesystem path used as the working directory for sessions
 *
 * Creates a new #LcSessionManager. The manager maintains a hash table
 * of active sessions keyed by session key strings. It enforces the
 * maximum session limit and starts a periodic reap timer (every 60
 * seconds) to remove expired sessions.
 *
 * Returns: (transfer full): a new #LcSessionManager
 */
LcSessionManager *
lc_session_manager_new(
    gint         max_sessions,
    gint         timeout_minutes,
    const gchar *model,
    const gchar *system_prompt,
    const gchar *workspace
){
    LcSessionManager *self;

    g_return_val_if_fail(max_sessions > 0, NULL);
    g_return_val_if_fail(timeout_minutes > 0 || timeout_minutes == -1, NULL);
    g_return_val_if_fail(model != NULL, NULL);

    self = g_object_new(LC_TYPE_SESSION_MANAGER, NULL);

    self->sessions = g_hash_table_new_full(
        g_str_hash,
        g_str_equal,
        g_free,
        g_object_unref
    );

    self->max_sessions    = max_sessions;
    self->timeout_minutes = timeout_minutes;
    self->model           = g_strdup(model);
    self->system_prompt   = g_strdup(system_prompt);
    self->workspace       = g_strdup(workspace);

    self->session_archive = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_archived_session_free);

    /* Start the periodic reap timer (every 60 seconds) */
    self->reap_timer_id = lc_timeout_add_seconds(60, reap_timer_cb, self);

    return self;
}

/* ========================================================================= */
/* Public API                                                                */
/* ========================================================================= */

/*
 * lc_session_manager_get_or_create:
 * @self: an #LcSessionManager
 * @session_key: the unique session key to look up or create
 *
 * Retrieves an existing session for @session_key, or creates a new one
 * if none exists. If the maximum session count has been reached and no
 * existing session matches, returns %NULL.
 *
 * Returns: (transfer none) (nullable): the session, or %NULL if the
 *   session limit has been reached
 */
LcSession *
lc_session_manager_get_or_create(
    LcSessionManager *self,
    const gchar      *session_key
){
    LcSession *session;

    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), NULL);
    g_return_val_if_fail(session_key != NULL, NULL);

    /* Try to find an existing session first */
    session = (LcSession *)g_hash_table_lookup(self->sessions, session_key);
    if (session != NULL)
        return session;

    /* Check whether we have room for a new session */
    if ((gint)g_hash_table_size(self->sessions) >= self->max_sessions)
        return NULL;

    /* Create a new session and insert it into the table */
    session = lc_session_new(
        session_key,
        self->model,
        self->system_prompt,
        self->workspace
    );

    /* Pass lifecycle hooks to the session */
    if (self->hooks != NULL)
        lc_session_set_hooks(session, self->hooks);

    /* Pass model fallback chain to the session */
    if (self->model_chain != NULL)
        lc_session_set_model_chain(session, self->model_chain);

    /* And the failover list, which every session shares */
    if (self->failover != NULL)
        lc_session_set_failover(session, self->failover);

    /* Pass the per-turn prompt suffix to the session */
    if (self->prompt_suffix != NULL)
        lc_session_set_prompt_suffix(session, self->prompt_suffix);

    /* Pass the turn-watchdog budget to the session */
    if (self->watchdog_timeout_s >= 0)
        lc_session_set_watchdog_timeout(session,
                                        (guint)self->watchdog_timeout_s);

    g_hash_table_insert(self->sessions,
                        g_strdup(session_key),
                        session);

    g_info("Session created: '%s' (%u/%d active)",
           session_key,
           g_hash_table_size(self->sessions),
           self->max_sessions);

    g_signal_emit(self, sm_signals[SIGNAL_SESSION_CREATED], 0,
                  session_key, session);

    return session;
}

/*
 * lc_session_manager_get:
 * @self: an #LcSessionManager
 * @session_key: the unique session key to look up
 *
 * Retrieves an existing session for @session_key without creating one.
 *
 * Returns: (transfer none) (nullable): the session, or %NULL if not found
 */
LcSession *
lc_session_manager_get(
    LcSessionManager *self,
    const gchar      *session_key
){
    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), NULL);
    g_return_val_if_fail(session_key != NULL, NULL);

    return (LcSession *)g_hash_table_lookup(self->sessions, session_key);
}

/*
 * lc_session_manager_remove:
 * @self: an #LcSessionManager
 * @session_key: the unique session key to remove
 *
 * Removes and unrefs the session identified by @session_key. If no
 * session exists for the key, this function does nothing.
 */
void
lc_session_manager_remove(
    LcSessionManager *self,
    const gchar      *session_key
){
    g_return_if_fail(LC_IS_SESSION_MANAGER(self));
    g_return_if_fail(session_key != NULL);

    if (g_hash_table_remove(self->sessions, session_key)) {
        g_info("Session removed: '%s' (%u remaining)",
               session_key, g_hash_table_size(self->sessions));
    }
}

/*
 * lc_session_manager_reap_expired:
 * @self: an #LcSessionManager
 *
 * Iterates over all managed sessions and removes any that have
 * exceeded the inactivity timeout configured at construction time.
 * Uses g_hash_table_iter_remove() for safe in-place removal.
 */
void
lc_session_manager_reap_expired(LcSessionManager *self)
{
    GHashTableIter  iter;
    gpointer        key;
    gpointer        value;
    guint           reaped = 0;

    g_return_if_fail(LC_IS_SESSION_MANAGER(self));

    g_hash_table_iter_init(&iter, self->sessions);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        LcSession *session = LC_SESSION(value);

        if (lc_session_is_expired(session, self->timeout_minutes)) {
            g_autofree gchar *reaped_key = g_strdup((const gchar *)key);

            g_info("Reaping expired session: '%s'", reaped_key);
            g_hash_table_iter_remove(&iter);
            reaped++;
            /* Emitted after removal, and on a copy of the key: the hash
             * table owns the original and has already freed it. */
            g_signal_emit(self, sm_signals[SIGNAL_SESSION_REMOVED], 0,
                          reaped_key);
        }
    }

    /* Persist removal of reaped sessions (async) */
    if (reaped > 0) {
        lc_session_manager_save_sessions_async(self, NULL, NULL, NULL);
    }
}

/*
 * lc_session_manager_list_sessions:
 * @self: an #LcSessionManager
 *
 * Returns a list of all currently managed sessions. The returned
 * list contains borrowed references to each #LcSession; free the
 * list itself with g_list_free() when done.
 *
 * Returns: (transfer container) (element-type LcSession): a #GList of
 *   sessions. Free the list with g_list_free() when done.
 */
GList *
lc_session_manager_list_sessions(LcSessionManager *self)
{
    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), NULL);

    return g_hash_table_get_values(self->sessions);
}

/*
 * lc_session_manager_get_count:
 * @self: an #LcSessionManager
 *
 * Returns the number of currently active sessions.
 *
 * Returns: the session count
 */
guint
lc_session_manager_get_count(LcSessionManager *self)
{
    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), 0);

    return g_hash_table_size(self->sessions);
}

/* ========================================================================= */
/* Session persistence                                                       */
/* ========================================================================= */

/*
 * lc_session_manager_set_persist_dir:
 * @self: an #LcSessionManager
 * @persist_dir: (nullable): the directory for session state files
 *
 * Sets the directory used for saving and loading session state.
 */
void
lc_session_manager_set_persist_dir(
    LcSessionManager *self,
    const gchar      *persist_dir
){
    g_return_if_fail(LC_IS_SESSION_MANAGER(self));

    g_free(self->persist_dir);
    self->persist_dir = g_strdup(persist_dir);
}

/*
 * lc_session_manager_set_hooks:
 * @self: an #LcSessionManager
 * @hooks: (nullable): an #LcHooks to deep-copy, or %NULL to clear
 *
 * Sets the lifecycle hooks that will be passed to each newly created
 * session. The hooks object is deep-copied.
 */
void
lc_session_manager_set_hooks(
    LcSessionManager *self,
    const LcHooks    *hooks
){
    g_return_if_fail(LC_IS_SESSION_MANAGER(self));

    lc_hooks_free(self->hooks);
    self->hooks = (hooks != NULL) ? lc_hooks_copy(hooks) : NULL;
}

/*
 * lc_session_manager_set_max_sessions:
 */
void
lc_session_manager_set_max_sessions(
    LcSessionManager *self,
    gint              max_sessions
){
    g_return_if_fail(LC_IS_SESSION_MANAGER(self));
    self->max_sessions = max_sessions;
}

/*
 * lc_session_manager_set_timeout_minutes:
 */
void
lc_session_manager_set_timeout_minutes(
    LcSessionManager *self,
    gint              timeout_minutes
){
    g_return_if_fail(LC_IS_SESSION_MANAGER(self));
    self->timeout_minutes = timeout_minutes;
}

/*
 * lc_session_manager_set_model_chain:
 * @self: an #LcSessionManager
 * @models: (nullable): fallback model chain, or %NULL
 *
 * Sets the model fallback chain. Deep-copied.
 */
void
lc_session_manager_set_model_chain(
    LcSessionManager *self,
    const GStrv       models
){
    g_return_if_fail(LC_IS_SESSION_MANAGER(self));

    g_strfreev(self->model_chain);
    self->model_chain = (models != NULL) ? g_strdupv(models) : NULL;
}

void
lc_session_manager_set_failover(
    LcSessionManager *self,
    LcFailover       *failover
){
    GHashTableIter iter;
    gpointer       value;

    g_return_if_fail(LC_IS_SESSION_MANAGER(self));
    g_return_if_fail(failover == NULL || LC_IS_FAILOVER(failover));

    g_set_object(&self->failover, failover);

    /*
     * Live sessions too.  A reload that dropped the list and left the
     * running conversations on the old one would keep failing over to
     * a backend the operator had just removed.
     */
    g_hash_table_iter_init(&iter, self->sessions);
    while (g_hash_table_iter_next(&iter, NULL, &value))
        lc_session_set_failover(LC_SESSION(value), failover);
}

/*
 * lc_session_manager_set_prompt_suffix:
 * @self: an #LcSessionManager
 * @suffix: (nullable): text appended to every turn, or %NULL to clear
 *
 * Sets the per-turn suffix pushed to every session this manager creates
 * (see lc_session_set_prompt_suffix()).  Sessions that already exist are
 * updated too: the suffix carries a policy that has to hold everywhere,
 * and leaving live sessions on the old one is exactly the drift it is
 * there to prevent.
 *
 * Since: 0.25.10
 */
void
lc_session_manager_set_prompt_suffix(
    LcSessionManager *self,
    const gchar      *suffix
){
    GHashTableIter iter;
    gpointer       value;

    g_return_if_fail(LC_IS_SESSION_MANAGER(self));

    g_free(self->prompt_suffix);
    self->prompt_suffix = (suffix != NULL && suffix[0] != '\0')
        ? g_strdup(suffix)
        : NULL;

    g_hash_table_iter_init(&iter, self->sessions);
    while (g_hash_table_iter_next(&iter, NULL, &value))
        lc_session_set_prompt_suffix(LC_SESSION(value), self->prompt_suffix);
}

/*
 * lc_session_manager_set_watchdog_timeout:
 * @self: an #LcSessionManager
 * @timeout_seconds: turn-watchdog budget in seconds (0 disables)
 *
 * Sets the turn-watchdog budget pushed to every session this manager
 * creates from now on (see lc_session_set_watchdog_timeout()).
 * Existing sessions are not retroactively updated.
 *
 * Since: 0.23.3
 */
void
lc_session_manager_set_watchdog_timeout(
    LcSessionManager *self,
    guint             timeout_seconds
){
    g_return_if_fail(LC_IS_SESSION_MANAGER(self));

    self->watchdog_timeout_s = (gint)timeout_seconds;
}

/*
 * lc_session_manager_set_database:
 * @self: an #LcSessionManager
 * @db: (nullable): an #LcDatabase for persistence, or %NULL
 *
 * Sets the database backend. When set, save/load use the DB
 * instead of YAML.
 */
void
lc_session_manager_set_database(
    LcSessionManager *self,
    LcDatabase       *db
){
    g_return_if_fail(LC_IS_SESSION_MANAGER(self));

    g_clear_object(&self->database);
    if (db != NULL)
        self->database = g_object_ref(db);
}

/* ========================================================================= */
/* Database-backed persistence                                               */
/* ========================================================================= */

static gboolean
save_sessions_to_db(LcSessionManager *self, GError **error)
{
    GHashTableIter iter;
    gpointer       key;
    gpointer       value;
    guint          ai;

    g_hash_table_iter_init(&iter, self->sessions);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        LcSession   *session = LC_SESSION(value);
        const gchar *sid;

        sid = lc_session_get_persistent_session_id(session);
        if (sid == NULL || sid[0] == '\0')
            continue;

        if (!lc_database_save_session(self->database,
                (const gchar *)key, sid,
                lc_session_get_sender(session),
                lc_session_get_channel(session),
                lc_session_get_room(session),
                lc_session_get_prompt_preview(session),
                lc_session_get_created_at(session),
                error))
            return FALSE;
    }

    /* Clear stale archived rows before re-inserting the full set.
     * Without this, every save cycle duplicates all entries. */
    if (!lc_database_exec(self->database,
                          "DELETE FROM archived_sessions", error))
        return FALSE;

    for (ai = 0; ai < self->session_archive->len; ai++) {
        LcArchivedSession *a;

        a = (LcArchivedSession *)g_ptr_array_index(
            self->session_archive, ai);

        if (!lc_database_save_archived_session(self->database,
                a->key, a->ai_session_id, a->prompt_preview,
                a->created_at, a->closed_at, error))
            return FALSE;
    }

    return TRUE;
}

static gboolean
load_sessions_from_db(LcSessionManager *self, GError **error)
{
    GPtrArray *rows;
    guint      i;

    rows = lc_database_load_sessions(self->database, error);
    if (rows == NULL)
        return FALSE;

    for (i = 0; i < rows->len; i++) {
        LcDbSession *row;
        LcSession   *session;

        row = (LcDbSession *)g_ptr_array_index(rows, i);
        session = lc_session_manager_get_or_create(self, row->session_key);
        if (session == NULL)
            continue;

        if (row->ai_session_id != NULL && row->ai_session_id[0] != '\0')
            lc_session_set_ai_session_id(session, row->ai_session_id);
        if (row->sender != NULL && row->sender[0] != '\0')
            lc_session_set_sender(session, row->sender);
        if (row->channel != NULL && row->channel[0] != '\0')
            lc_session_set_channel(session, row->channel);
        if (row->room != NULL && row->room[0] != '\0')
            lc_session_set_room(session, row->room);
        if (row->prompt_preview != NULL && row->prompt_preview[0] != '\0')
            lc_session_set_prompt_preview(session, row->prompt_preview);
        if (row->created_at > 0)
            lc_session_set_created_at(session, row->created_at);
    }

    g_info("Restored %u session(s) from database", rows->len);
    g_ptr_array_unref(rows);

    /* Load archived sessions */
    {
        GPtrArray *archived;

        archived = lc_database_load_archived_sessions(self->database, error);
        if (archived == NULL)
            return FALSE;

        for (i = 0; i < archived->len; i++) {
            LcDbArchivedSession *a;

            a = (LcDbArchivedSession *)g_ptr_array_index(archived, i);
            g_ptr_array_add(self->session_archive,
                lc_archived_session_new(
                    a->key, a->ai_session_id, a->prompt_preview,
                    a->created_at, a->closed_at));
        }

        g_info("Restored %u archived session(s) from database",
               archived->len);
        g_ptr_array_unref(archived);
    }

    return TRUE;
}

/* ========================================================================= */
/* Async save snapshot                                                       */
/* ========================================================================= */

/**
 * LcSaveSnapshot:
 *
 * Deep copy of all session state captured on the main thread.
 * Consumed by the worker thread to write to SQLite without
 * touching any main-thread-only objects.
 */
typedef struct {
    LcDatabase  *database;    /* ref-counted */
    GPtrArray   *sessions;    /* LcDbSession* (owned) */
    GPtrArray   *archived;    /* LcDbArchivedSession* (owned) */
} LcSaveSnapshot;

static void
lc_save_snapshot_free(LcSaveSnapshot *snap)
{
    if (snap == NULL)
        return;

    g_clear_object(&snap->database);
    if (snap->sessions != NULL)
        g_ptr_array_unref(snap->sessions);
    if (snap->archived != NULL)
        g_ptr_array_unref(snap->archived);
    g_slice_free(LcSaveSnapshot, snap);
}

static LcSaveSnapshot *
lc_save_snapshot_new(LcSessionManager *self)
{
    LcSaveSnapshot *snap;
    GHashTableIter  iter;
    gpointer        key;
    gpointer        value;
    guint           ai;

    snap = g_slice_new0(LcSaveSnapshot);
    snap->database = g_object_ref(self->database);

    snap->sessions = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_db_session_free);
    snap->archived = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_db_archived_session_free);

    /* Snapshot active sessions */
    g_hash_table_iter_init(&iter, self->sessions);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        LcSession   *session = LC_SESSION(value);
        const gchar *sid;

        sid = lc_session_get_persistent_session_id(session);
        if (sid == NULL || sid[0] == '\0')
            continue;

        g_ptr_array_add(snap->sessions,
            lc_db_session_new(
                (const gchar *)key, sid,
                lc_session_get_sender(session),
                lc_session_get_channel(session),
                lc_session_get_room(session),
                lc_session_get_prompt_preview(session),
                lc_session_get_created_at(session)));
    }

    /* Snapshot archived sessions */
    for (ai = 0; ai < self->session_archive->len; ai++) {
        LcArchivedSession *a;

        a = (LcArchivedSession *)g_ptr_array_index(
            self->session_archive, ai);

        g_ptr_array_add(snap->archived,
            lc_db_archived_session_new(
                a->key, a->ai_session_id, a->prompt_preview,
                a->created_at, a->closed_at));
    }

    return snap;
}

static void
save_snapshot_thread_func(
    GTask        *task,
    gpointer      source_object,
    gpointer      task_data,
    GCancellable *cancellable
){
    LcSaveSnapshot *snap = (LcSaveSnapshot *)task_data;
    guint           i;

    (void)source_object;
    (void)cancellable;

    for (i = 0; i < snap->sessions->len; i++) {
        LcDbSession *row;
        GError      *error = NULL;

        row = (LcDbSession *)g_ptr_array_index(snap->sessions, i);

        if (!lc_database_save_session(snap->database,
                row->session_key, row->ai_session_id,
                row->sender, row->channel, row->room,
                row->prompt_preview, row->created_at, &error))
        {
            g_task_return_error(task, error);
            return;
        }
    }

    /* Clear stale archived rows before re-inserting the full set.
     * Without this, every save cycle duplicates all entries. */
    {
        GError *error = NULL;

        if (!lc_database_exec(snap->database,
                              "DELETE FROM archived_sessions", &error))
        {
            g_task_return_error(task, error);
            return;
        }
    }

    for (i = 0; i < snap->archived->len; i++) {
        LcDbArchivedSession *row;
        GError              *error = NULL;

        row = (LcDbArchivedSession *)g_ptr_array_index(snap->archived, i);

        if (!lc_database_save_archived_session(snap->database,
                row->key, row->ai_session_id, row->prompt_preview,
                row->created_at, row->closed_at, &error))
        {
            g_task_return_error(task, error);
            return;
        }
    }

    g_task_return_boolean(task, TRUE);
}

/*
 * lc_session_manager_save_sessions:
 * @self: an #LcSessionManager
 * @error: (nullable): return location for a #GError
 *
 * Saves active sessions and the session archive. When a database
 * is configured, uses it; otherwise falls back to YAML.
 *
 * Returns: %TRUE on success
 */
gboolean
lc_session_manager_save_sessions(
    LcSessionManager *self,
    GError          **error
){
    GHashTableIter  iter;
    gpointer        key;
    gpointer        value;
    YamlMapping    *root;
    YamlMapping    *sessions_map;
    YamlDocument   *doc;
    YamlGenerator  *gen;
    YamlNode       *root_node;
    g_autofree gchar *filepath = NULL;
    gboolean         ret;

    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), FALSE);

    /* Database path: use SQLite when available */
    if (self->database != NULL && lc_database_is_open(self->database))
        return save_sessions_to_db(self, error);

    /* YAML fallback */
    if (self->persist_dir == NULL) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                            "No persist_dir configured");
        return FALSE;
    }

    /* Ensure the directory exists */
    if (g_mkdir_with_parents(self->persist_dir, 0755) != 0) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_IO,
                    "Failed to create persist directory: %s",
                    self->persist_dir);
        return FALSE;
    }

    /* Build the YAML structure */
    root = yaml_mapping_new();
    sessions_map = yaml_mapping_new();

    g_hash_table_iter_init(&iter, self->sessions);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        LcSession   *session    = LC_SESSION(value);
        const gchar *session_id;
        YamlMapping *entry;

        session_id = lc_session_get_persistent_session_id(session);
        if (session_id == NULL || session_id[0] == '\0')
            continue;

        entry = yaml_mapping_new();
        yaml_mapping_set_string_member(entry, "ai_session_id", session_id);

        if (lc_session_get_sender(session) != NULL)
            yaml_mapping_set_string_member(entry, "sender",
                lc_session_get_sender(session));
        if (lc_session_get_channel(session) != NULL)
            yaml_mapping_set_string_member(entry, "channel",
                lc_session_get_channel(session));
        if (lc_session_get_room(session) != NULL)
            yaml_mapping_set_string_member(entry, "room",
                lc_session_get_room(session));
        if (lc_session_get_prompt_preview(session) != NULL)
            yaml_mapping_set_string_member(entry, "prompt_preview",
                lc_session_get_prompt_preview(session));
        if (lc_session_get_created_at(session) > 0)
            yaml_mapping_set_int_member(entry, "created_at",
                lc_session_get_created_at(session));

        yaml_mapping_set_mapping_member(sessions_map,
                                         (const gchar *)key, entry);
        yaml_mapping_unref(entry);
    }

    yaml_mapping_set_mapping_member(root, "sessions", sessions_map);
    yaml_mapping_unref(sessions_map);

    /* Save session archive */
    if (self->session_archive->len > 0) {
        YamlSequence *archive_seq;
        guint         ai;

        archive_seq = yaml_sequence_new();
        for (ai = 0; ai < self->session_archive->len; ai++) {
            LcArchivedSession *a;
            YamlMapping       *ae;
            YamlNode          *ae_node;

            a = (LcArchivedSession *)g_ptr_array_index(
                self->session_archive, ai);

            ae = yaml_mapping_new();
            yaml_mapping_set_string_member(ae, "key", a->key);
            yaml_mapping_set_string_member(ae, "ai_session_id",
                                            a->ai_session_id);
            if (a->prompt_preview != NULL)
                yaml_mapping_set_string_member(ae, "prompt_preview",
                                                a->prompt_preview);
            if (a->created_at > 0)
                yaml_mapping_set_int_member(ae, "created_at",
                                             a->created_at);
            if (a->closed_at > 0)
                yaml_mapping_set_int_member(ae, "closed_at",
                                             a->closed_at);

            ae_node = yaml_node_new_mapping(ae);
            yaml_sequence_add_element(archive_seq, ae_node);
            yaml_node_unref(ae_node);
            yaml_mapping_unref(ae);
        }

        yaml_mapping_set_sequence_member(root, "session_archive",
                                          archive_seq);
        yaml_sequence_unref(archive_seq);
    }

    /* Write to file */
    root_node = yaml_node_new_mapping(root);
    doc = yaml_document_new_with_root(root_node);
    yaml_node_unref(root_node);
    yaml_mapping_unref(root);

    gen = yaml_generator_new();
    yaml_generator_set_document(gen, doc);

    filepath = g_build_filename(self->persist_dir,
                                SESSION_PERSIST_FILENAME, NULL);
    ret = yaml_generator_to_file(gen, filepath, error);

    g_object_unref(gen);
    g_object_unref(doc);

    if (ret)
        g_info("Persisted %u session(s) + %u archived to %s",
               g_hash_table_size(self->sessions),
               self->session_archive->len, filepath);

    return ret;
}

/*
 * lc_session_manager_save_sessions_async:
 * @self: an #LcSessionManager
 * @cancellable: (nullable): a #GCancellable, or %NULL
 * @callback: (scope async): callback to invoke when done
 * @user_data: (closure): user data for @callback
 *
 * Asynchronously saves sessions. When a database is configured the
 * SQLite writes run in a worker thread. YAML saves are performed
 * synchronously (rare fallback path).
 */
void
lc_session_manager_save_sessions_async(
    LcSessionManager    *self,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    GTask *task;

    g_return_if_fail(LC_IS_SESSION_MANAGER(self));

    task = g_task_new(self, cancellable, callback, user_data);

    /* Fast path: database available -> snapshot + thread */
    if (self->database != NULL && lc_database_is_open(self->database)) {
        LcSaveSnapshot *snap;

        snap = lc_save_snapshot_new(self);
        g_task_set_task_data(task, snap,
                             (GDestroyNotify)lc_save_snapshot_free);
        g_task_run_in_thread(task, save_snapshot_thread_func);
        g_object_unref(task);
        return;
    }

    /* Slow path: YAML fallback (synchronous, one-shot) */
    {
        GError   *error = NULL;
        gboolean  ok;

        ok = lc_session_manager_save_sessions(self, &error);
        if (ok)
            g_task_return_boolean(task, TRUE);
        else
            g_task_return_error(task, error);
    }

    g_object_unref(task);
}

/*
 * lc_session_manager_save_sessions_finish:
 * @self: an #LcSessionManager
 * @result: the #GAsyncResult from the callback
 * @error: (nullable): return location for a #GError
 *
 * Finishes an asynchronous save started with
 * lc_session_manager_save_sessions_async().
 *
 * Returns: %TRUE on success
 */
gboolean
lc_session_manager_save_sessions_finish(
    LcSessionManager *self,
    GAsyncResult     *result,
    GError          **error
){
    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), FALSE);
    g_return_val_if_fail(g_task_is_valid(result, self), FALSE);

    return g_task_propagate_boolean(G_TASK(result), error);
}

/*
 * lc_session_manager_load_sessions:
 * @self: an #LcSessionManager
 * @error: (nullable): return location for a #GError
 *
 * Loads session mappings from the persist_dir. Handles both the old
 * format (session_key -> "uuid" string) and the new enriched format
 * (session_key -> mapping with metadata). Also loads the session
 * archive if present.
 *
 * Returns: %TRUE on success (including when the file doesn't exist)
 */
gboolean
lc_session_manager_load_sessions(
    LcSessionManager *self,
    GError          **error
){
    g_autofree gchar *filepath = NULL;
    YamlParser       *parser;
    YamlNode         *root_node;
    YamlMapping      *root;
    YamlNode         *sessions_node;
    YamlMapping      *sessions_map;
    GError           *local_error = NULL;
    guint             i;
    guint             count;

    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), FALSE);

    /* Database path: use SQLite when available */
    if (self->database != NULL && lc_database_is_open(self->database))
        return load_sessions_from_db(self, error);

    /* YAML fallback */
    if (self->persist_dir == NULL)
        return TRUE;  /* no persistence configured, nothing to load */

    filepath = g_build_filename(self->persist_dir,
                                SESSION_PERSIST_FILENAME, NULL);

    /* If the file doesn't exist, that's fine -- first run */
    if (!g_file_test(filepath, G_FILE_TEST_EXISTS))
        return TRUE;

    /* Parse the YAML file */
    parser = yaml_parser_new();
    if (!yaml_parser_load_from_file(parser, filepath, &local_error)) {
        g_object_unref(parser);
        g_propagate_error(error, local_error);
        return FALSE;
    }

    /* Get the root node from the first (and only) document */
    root_node = yaml_parser_get_root(parser);
    if (root_node == NULL || yaml_node_get_node_type(root_node) != YAML_NODE_MAPPING) {
        g_object_unref(parser);
        return TRUE;  /* empty or invalid doc, skip */
    }

    root = yaml_node_get_mapping(root_node);

    /* Load sessions with backwards-compatible format detection */
    sessions_node = yaml_mapping_get_member(root, "sessions");
    if (sessions_node != NULL &&
        yaml_node_get_node_type(sessions_node) == YAML_NODE_MAPPING)
    {
        sessions_map = yaml_node_get_mapping(sessions_node);
        count = yaml_mapping_get_size(sessions_map);

        for (i = 0; i < count; i++) {
            const gchar *session_key;
            YamlNode    *value_node;
            LcSession   *session;

            session_key = yaml_mapping_get_key(sessions_map, i);
            value_node  = yaml_mapping_get_member(sessions_map,
                                                   session_key);

            if (session_key == NULL || value_node == NULL)
                continue;

            session = lc_session_manager_get_or_create(self, session_key);
            if (session == NULL)
                continue;

            if (yaml_node_get_node_type(value_node) == YAML_NODE_SCALAR) {
                /* Old format: plain string = ai_session_id */
                const gchar *session_id;

                session_id = yaml_node_get_string(value_node);
                if (session_id != NULL)
                    lc_session_set_ai_session_id(session, session_id);
            } else if (yaml_node_get_node_type(value_node) == YAML_NODE_MAPPING) {
                /* New format: mapping with metadata */
                YamlMapping *entry;
                const gchar *val;

                entry = yaml_node_get_mapping(value_node);

                val = yaml_mapping_get_string_member(entry, "ai_session_id");
                if (val != NULL)
                    lc_session_set_ai_session_id(session, val);

                val = yaml_mapping_get_string_member(entry, "sender");
                if (val != NULL)
                    lc_session_set_sender(session, val);

                val = yaml_mapping_get_string_member(entry, "channel");
                if (val != NULL)
                    lc_session_set_channel(session, val);

                val = yaml_mapping_get_string_member(entry, "room");
                if (val != NULL)
                    lc_session_set_room(session, val);

                val = yaml_mapping_get_string_member(entry, "prompt_preview");
                if (val != NULL)
                    lc_session_set_prompt_preview(session, val);

                if (yaml_mapping_has_member(entry, "created_at"))
                    lc_session_set_created_at(session,
                        yaml_mapping_get_int_member(entry, "created_at"));
            }
        }

        g_info("Restored %u session(s) from %s", count, filepath);
    }

    /* Load session archive */
    {
        YamlNode *archive_node;

        archive_node = yaml_mapping_get_member(root, "session_archive");
        if (archive_node != NULL &&
            yaml_node_get_node_type(archive_node) == YAML_NODE_SEQUENCE)
        {
            YamlSequence *archive_seq;
            guint         ac;
            guint         acount;

            archive_seq = yaml_node_get_sequence(archive_node);
            acount = yaml_sequence_get_length(archive_seq);

            for (ac = 0; ac < acount; ac++) {
                YamlNode    *elem;
                YamlMapping *ae;
                const gchar *akey;
                const gchar *asid;

                elem = yaml_sequence_get_element(archive_seq, ac);
                if (elem == NULL ||
                    yaml_node_get_node_type(elem) != YAML_NODE_MAPPING)
                    continue;

                ae   = yaml_node_get_mapping(elem);
                akey = yaml_mapping_get_string_member(ae, "key");
                asid = yaml_mapping_get_string_member(ae, "ai_session_id");

                if (akey == NULL || asid == NULL)
                    continue;

                g_ptr_array_add(self->session_archive,
                    lc_archived_session_new(
                        akey, asid,
                        yaml_mapping_get_string_member(ae, "prompt_preview"),
                        yaml_mapping_has_member(ae, "created_at")
                            ? yaml_mapping_get_int_member(ae, "created_at")
                            : 0,
                        yaml_mapping_has_member(ae, "closed_at")
                            ? yaml_mapping_get_int_member(ae, "closed_at")
                            : 0));
            }

            g_info("Restored %u archived session(s) from %s",
                   self->session_archive->len, filepath);
        }
    }

    g_object_unref(parser);

    return TRUE;
}

/* ========================================================================= */
/* Session archive & listing                                                 */
/* ========================================================================= */

/*
 * lc_session_manager_archive_session:
 *
 * Moves the current session's AI ID to the archive, clears it
 * from the active session. Next message will start fresh.
 */
void
lc_session_manager_archive_session(
    LcSessionManager *self,
    const gchar      *session_key
){
    LcSession   *session;
    const gchar *sid;

    g_return_if_fail(LC_IS_SESSION_MANAGER(self));
    g_return_if_fail(session_key != NULL);

    session = lc_session_manager_get(self, session_key);
    if (session == NULL)
        return;

    sid = lc_session_get_ai_session_id(session);
    if (sid == NULL || sid[0] == '\0')
        return;

    g_ptr_array_add(self->session_archive,
        lc_archived_session_new(
            session_key, sid,
            lc_session_get_prompt_preview(session),
            lc_session_get_created_at(session),
            g_get_real_time() / G_USEC_PER_SEC));

    lc_session_set_ai_session_id(session, NULL);

    g_info("Session '%s': archived AI session '%s'", session_key, sid);
}

/*
 * lc_session_manager_restore_archived:
 *
 * Swaps the active session's AI ID with one from the archive.
 * The previously active ID goes to archive (if non-NULL).
 */
gboolean
lc_session_manager_restore_archived(
    LcSessionManager *self,
    const gchar      *session_key,
    const gchar      *ai_session_id
){
    LcSession *session;
    guint      i;

    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), FALSE);
    g_return_val_if_fail(session_key != NULL, FALSE);
    g_return_val_if_fail(ai_session_id != NULL, FALSE);

    /* Find the archived entry */
    for (i = 0; i < self->session_archive->len; i++) {
        LcArchivedSession *a;

        a = (LcArchivedSession *)g_ptr_array_index(
            self->session_archive, i);

        if (g_strcmp0(a->ai_session_id, ai_session_id) == 0) {
            /* Archive the current active session first */
            session = lc_session_manager_get(self, session_key);
            if (session == NULL)
                session = lc_session_manager_get_or_create(self,
                                                            session_key);
            if (session == NULL)
                return FALSE;

            {
                const gchar *current_sid;

                current_sid = lc_session_get_ai_session_id(session);
                if (current_sid != NULL && current_sid[0] != '\0') {
                    g_ptr_array_add(self->session_archive,
                        lc_archived_session_new(
                            session_key, current_sid,
                            lc_session_get_prompt_preview(session),
                            lc_session_get_created_at(session),
                            g_get_real_time() / G_USEC_PER_SEC));
                }
            }

            /* Restore archived into active */
            lc_session_set_ai_session_id(session, a->ai_session_id);
            lc_session_set_prompt_preview(session, a->prompt_preview);
            lc_session_set_created_at(session, a->created_at);

            /* Remove from archive */
            g_ptr_array_remove_index(self->session_archive, i);

            g_info("Session '%s': restored archived AI session '%s'",
                   session_key, ai_session_id);
            return TRUE;
        }
    }

    return FALSE;
}

/*
 * lc_session_manager_remove_archived:
 *
 * Removes an archived session by UUID. If the UUID belongs to an
 * active session, clears it (same as archive + remove).
 */
gboolean
lc_session_manager_remove_archived(
    LcSessionManager *self,
    const gchar      *ai_session_id
){
    guint i;

    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), FALSE);
    g_return_val_if_fail(ai_session_id != NULL, FALSE);

    /* Check active sessions */
    {
        GHashTableIter  iter;
        gpointer        key;
        gpointer        value;

        g_hash_table_iter_init(&iter, self->sessions);
        while (g_hash_table_iter_next(&iter, &key, &value)) {
            LcSession   *session = LC_SESSION(value);
            const gchar *sid;

            sid = lc_session_get_ai_session_id(session);
            if (g_strcmp0(sid, ai_session_id) == 0) {
                lc_session_set_ai_session_id(session, NULL);
                g_info("Cleared active session '%s' (UUID '%s')",
                       (const gchar *)key, ai_session_id);
                return TRUE;
            }
        }
    }

    /* Check archive */
    for (i = 0; i < self->session_archive->len; i++) {
        LcArchivedSession *a;

        a = (LcArchivedSession *)g_ptr_array_index(
            self->session_archive, i);

        if (g_strcmp0(a->ai_session_id, ai_session_id) == 0) {
            g_info("Removed archived session '%s' (UUID '%s')",
                   a->key, ai_session_id);
            g_ptr_array_remove_index(self->session_archive, i);
            return TRUE;
        }
    }

    return FALSE;
}

/*
 * lc_session_manager_format_sessions:
 *
 * Builds a human-readable listing of all active and archived sessions.
 */
gchar *
lc_session_manager_format_sessions(LcSessionManager *self)
{
    GHashTableIter  iter;
    gpointer        key;
    gpointer        value;
    GString        *buf;
    guint           i;

    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), NULL);

    buf = g_string_new(NULL);
    g_string_append_printf(buf, "Active sessions (%u):\n",
                            g_hash_table_size(self->sessions));

    g_hash_table_iter_init(&iter, self->sessions);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        LcSession   *session = LC_SESSION(value);
        const gchar *sid;
        const gchar *sender;
        const gchar *channel;
        const gchar *preview;
        gint64       created;

        sid     = lc_session_get_ai_session_id(session);
        sender  = lc_session_get_sender(session);
        channel = lc_session_get_channel(session);
        preview = lc_session_get_prompt_preview(session);
        created = lc_session_get_created_at(session);

        g_string_append_printf(buf,
            "\n  %s\n"
            "    Session:  %s\n"
            "    Sender:   %s\n"
            "    Channel:  %s\n"
            "    Prompt:   %s\n",
            (const gchar *)key,
            sid     ? sid     : "(pending)",
            sender  ? sender  : "(unknown)",
            channel ? channel : "(unknown)",
            preview ? preview : "(no prompt yet)");

        if (created > 0) {
            g_autoptr(GDateTime) dt = NULL;
            g_autofree gchar    *ts = NULL;

            dt = g_date_time_new_from_unix_utc(created);
            if (dt != NULL) {
                ts = g_date_time_format_iso8601(dt);
                g_string_append_printf(buf,
                    "    Created:  %s\n", ts);
            }
        }

        g_string_append_printf(buf,
            "    State:    %s\n",
            lc_session_get_state(session) == LC_SESSION_STATE_PROCESSING
                ? "processing"
                : lc_session_get_state(session) == LC_SESSION_STATE_ERROR
                    ? "error" : "idle");
    }

    if (self->session_archive->len > 0) {
        g_string_append_printf(buf, "\nArchived sessions (%u):\n",
                                self->session_archive->len);

        for (i = 0; i < self->session_archive->len; i++) {
            LcArchivedSession *a;

            a = (LcArchivedSession *)g_ptr_array_index(
                self->session_archive, i);

            g_string_append_printf(buf,
                "\n  %s\n"
                "    Session:  %s\n"
                "    Prompt:   %s\n",
                a->key,
                a->ai_session_id,
                a->prompt_preview ? a->prompt_preview : "(unknown)");

            if (a->created_at > 0) {
                g_autoptr(GDateTime) dt = NULL;
                g_autofree gchar    *ts = NULL;

                dt = g_date_time_new_from_unix_utc(a->created_at);
                if (dt != NULL) {
                    ts = g_date_time_format_iso8601(dt);
                    g_string_append_printf(buf,
                        "    Created:  %s\n", ts);
                }
            }

            if (a->closed_at > 0) {
                g_autoptr(GDateTime) dt = NULL;
                g_autofree gchar    *ts = NULL;

                dt = g_date_time_new_from_unix_utc(a->closed_at);
                if (dt != NULL) {
                    ts = g_date_time_format_iso8601(dt);
                    g_string_append_printf(buf,
                        "    Closed:   %s\n", ts);
                }
            }
        }
    }

    return g_string_free(buf, FALSE);
}
