/*
 * lc-session-manager.c - Session lifecycle manager
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

/* ========================================================================= */
/* LcSessionManager private structure                                        */
/* ========================================================================= */

struct _LcSessionManager
{
    GObject      parent_instance;

    GHashTable  *sessions;         /* gchar* -> LcSession* */
    gint         max_sessions;
    gint         timeout_minutes;
    gchar       *model;
    gchar       *system_prompt;
    gchar       *workspace;
    guint        reap_timer_id;
};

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
        g_source_remove(self->reap_timer_id);
        self->reap_timer_id = 0;
    }

    g_clear_pointer(&self->sessions, g_hash_table_destroy);

    G_OBJECT_CLASS(lc_session_manager_parent_class)->dispose(object);
}

static void
lc_session_manager_finalize(GObject *object)
{
    LcSessionManager *self = LC_SESSION_MANAGER(object);

    g_free(self->model);
    g_free(self->system_prompt);
    g_free(self->workspace);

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
}

static void
lc_session_manager_init(LcSessionManager *self)
{
    self->sessions       = NULL;
    self->max_sessions   = 0;
    self->timeout_minutes = 0;
    self->reap_timer_id  = 0;
}

/* ========================================================================= */
/* Constructor                                                               */
/* ========================================================================= */

/**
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
    g_return_val_if_fail(timeout_minutes > 0, NULL);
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

    /* Start the periodic reap timer (every 60 seconds) */
    self->reap_timer_id = g_timeout_add_seconds(60, reap_timer_cb, self);

    return self;
}

/* ========================================================================= */
/* Public API                                                                */
/* ========================================================================= */

/**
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

    g_hash_table_insert(self->sessions,
                        g_strdup(session_key),
                        session);

    return session;
}

/**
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

/**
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

    g_hash_table_remove(self->sessions, session_key);
}

/**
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

    g_return_if_fail(LC_IS_SESSION_MANAGER(self));

    g_hash_table_iter_init(&iter, self->sessions);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        LcSession *session = LC_SESSION(value);

        if (lc_session_is_expired(session, self->timeout_minutes)) {
            g_debug("Reaping expired session: %s", (const gchar *)key);
            g_hash_table_iter_remove(&iter);
        }
    }
}

/**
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

/**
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
