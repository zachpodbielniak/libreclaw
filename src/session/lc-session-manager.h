/*
 * lc-session-manager.h - Session lifecycle manager
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

#define LC_TYPE_SESSION_MANAGER (lc_session_manager_get_type())
G_DECLARE_FINAL_TYPE(LcSessionManager, lc_session_manager, LC, SESSION_MANAGER, GObject)

/**
 * lc_session_manager_new:
 * @max_sessions: the maximum number of concurrent sessions allowed
 * @timeout_minutes: inactivity timeout in minutes, or -1 for no expiration
 * @model: the AI model identifier to pass to new sessions
 * @system_prompt: the system prompt to prime new sessions with
 * @workspace: the filesystem path used as the working directory for sessions
 *
 * Creates a new #LcSessionManager. The manager maintains a hash table
 * of active sessions keyed by session key strings. It enforces the
 * maximum session limit and provides expiration reaping.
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
);

/**
 * lc_session_manager_get_or_create:
 * @self: an #LcSessionManager
 * @session_key: the unique session key to look up or create
 *
 * Retrieves an existing session for @session_key, or creates a new one
 * if none exists. If the maximum session count has been reached and no
 * expired sessions can be reaped, returns %NULL.
 *
 * Returns: (transfer none) (nullable): the session, or %NULL if the
 *   session limit has been reached
 */
LcSession *
lc_session_manager_get_or_create(
    LcSessionManager *self,
    const gchar      *session_key
);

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
);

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
);

/**
 * lc_session_manager_reap_expired:
 * @self: an #LcSessionManager
 *
 * Iterates over all managed sessions and removes any that have
 * exceeded the inactivity timeout configured at construction time.
 */
void
lc_session_manager_reap_expired(LcSessionManager *self);

/**
 * lc_session_manager_list_sessions:
 * @self: an #LcSessionManager
 *
 * Returns a list of all currently managed sessions.
 *
 * Returns: (transfer container) (element-type LcSession): a #GList of
 *   sessions. Free the list with g_list_free() when done.
 */
GList *
lc_session_manager_list_sessions(LcSessionManager *self);

/**
 * lc_session_manager_get_count:
 * @self: an #LcSessionManager
 *
 * Returns the number of currently active sessions.
 *
 * Returns: the session count
 */
guint
lc_session_manager_get_count(LcSessionManager *self);

/**
 * lc_session_manager_set_hooks:
 * @self: an #LcSessionManager
 * @hooks: (nullable): an #LcHooks to deep-copy, or %NULL to clear
 *
 * Sets the lifecycle hooks that will be passed to each newly created
 * session. The hooks object is deep-copied; the caller retains
 * ownership of @hooks.
 */
void
lc_session_manager_set_hooks(
    LcSessionManager *self,
    const LcHooks    *hooks
);

/**
 * lc_session_manager_set_persist_dir:
 * @self: an #LcSessionManager
 * @persist_dir: (nullable): directory to save/load session state,
 *   or %NULL to disable persistence
 *
 * Sets the directory for session persistence. When set, session
 * mappings (session key to AI session ID) can be saved and loaded
 * across process restarts.
 */
void
lc_session_manager_set_persist_dir(
    LcSessionManager *self,
    const gchar      *persist_dir
);

/**
 * lc_session_manager_save_sessions:
 * @self: an #LcSessionManager
 * @error: (nullable): return location for a #GError, or %NULL
 *
 * Persists the current session-key-to-AI-session-ID mapping to disk
 * as a YAML file in the configured persist_dir.
 *
 * Returns: %TRUE on success, %FALSE on error
 */
gboolean
lc_session_manager_save_sessions(
    LcSessionManager *self,
    GError          **error
);

/**
 * lc_session_manager_save_sessions_async:
 * @self: an #LcSessionManager
 * @cancellable: (nullable): a #GCancellable, or %NULL
 * @callback: (scope async) (closure user_data): callback to invoke when done
 * @user_data: user data for @callback
 *
 * Asynchronously persists sessions. When a database is configured
 * the SQLite writes run in a worker thread so the main loop is not
 * blocked. Falls back to synchronous YAML when no database is set.
 */
void
lc_session_manager_save_sessions_async(
    LcSessionManager    *self,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
);

/**
 * lc_session_manager_save_sessions_finish:
 * @self: an #LcSessionManager
 * @result: the #GAsyncResult from the callback
 * @error: (nullable): return location for a #GError, or %NULL
 *
 * Finishes an asynchronous save started with
 * lc_session_manager_save_sessions_async().
 *
 * Returns: %TRUE on success, %FALSE on error
 */
gboolean
lc_session_manager_save_sessions_finish(
    LcSessionManager *self,
    GAsyncResult     *result,
    GError          **error
);

/**
 * lc_session_manager_load_sessions:
 * @self: an #LcSessionManager
 * @error: (nullable): return location for a #GError, or %NULL
 *
 * Loads previously persisted session mappings from disk and restores
 * each session with its AI session ID for resume support.
 *
 * Returns: %TRUE on success, %FALSE on error
 */
gboolean
lc_session_manager_load_sessions(
    LcSessionManager *self,
    GError          **error
);

/* ---- Session archive & listing ---- */

/**
 * lc_session_manager_archive_session:
 * @self: an #LcSessionManager
 * @session_key: the session key to archive
 *
 * Moves the current session's AI session ID into the archive and
 * clears it from the active session. The next message on this
 * session key will start a fresh AI conversation.
 */
void
lc_session_manager_archive_session(
    LcSessionManager *self,
    const gchar      *session_key
);

/**
 * lc_session_manager_restore_archived:
 * @self: an #LcSessionManager
 * @session_key: the session key to restore into
 * @ai_session_id: the archived AI session UUID to restore
 *
 * Swaps the current session's AI session ID with the specified
 * archived one. The previously active ID is archived.
 *
 * Returns: %TRUE if the UUID was found and restored
 */
gboolean
lc_session_manager_restore_archived(
    LcSessionManager *self,
    const gchar      *session_key,
    const gchar      *ai_session_id
);

/**
 * lc_session_manager_remove_archived:
 * @self: an #LcSessionManager
 * @ai_session_id: the archived AI session UUID to remove
 *
 * Removes an archived session by its AI session UUID.
 *
 * Returns: %TRUE if found and removed
 */
gboolean
lc_session_manager_remove_archived(
    LcSessionManager *self,
    const gchar      *ai_session_id
);

/**
 * lc_session_manager_format_sessions:
 * @self: an #LcSessionManager
 *
 * Builds a human-readable listing of all active sessions and
 * archived sessions.
 *
 * Returns: (transfer full): a formatted string. Free with g_free().
 */
gchar *
lc_session_manager_format_sessions(LcSessionManager *self);

/**
 * lc_session_manager_set_max_sessions:
 * @self: an #LcSessionManager
 * @max_sessions: the new maximum session count, or -1 for unlimited
 *
 * Updates the maximum number of concurrent sessions allowed.
 * Takes effect on the next session creation attempt.
 */
void
lc_session_manager_set_max_sessions(
    LcSessionManager *self,
    gint              max_sessions
);

/**
 * lc_session_manager_set_timeout_minutes:
 * @self: an #LcSessionManager
 * @timeout_minutes: the new timeout in minutes, or -1 for no expiration
 *
 * Updates the session inactivity timeout. Takes effect on the
 * next reap cycle.
 */
void
lc_session_manager_set_timeout_minutes(
    LcSessionManager *self,
    gint              timeout_minutes
);

/**
 * lc_session_manager_set_model_chain:
 * @self: an #LcSessionManager
 * @models: (nullable): a %NULL-terminated array of model identifiers,
 *   or %NULL to disable fallback
 *
 * Sets the model fallback chain. When set, newly created sessions
 * receive this chain so they can fall back to secondary models on
 * transient errors. The array is deep-copied.
 */
void
lc_session_manager_set_model_chain(
    LcSessionManager *self,
    const GStrv       models
);

/**
 * lc_session_manager_set_failover:
 * @self: an #LcSessionManager
 * @failover: (nullable): the failover list, or %NULL for none
 *
 * Hands @failover to every session, the ones that exist and the ones
 * created later (see lc_session_set_failover()).  One list for all of
 * them, because a usage limit is the account's: when one conversation
 * meets it, every other would too.
 *
 * Since: 0.29.0
 */
void
lc_session_manager_set_failover(
    LcSessionManager *self,
    LcFailover       *failover
);

/**
 * lc_session_manager_set_prompt_suffix:
 * @self: an #LcSessionManager
 * @suffix: (nullable): text appended to every turn, or %NULL to clear
 *
 * Sets the per-turn suffix pushed to every session this manager creates,
 * and to every session it already holds.
 *
 * Since: 0.25.10
 */
void
lc_session_manager_set_prompt_suffix(
    LcSessionManager *self,
    const gchar      *suffix
);

/**
 * lc_session_manager_set_watchdog_timeout:
 * @self: an #LcSessionManager
 * @timeout_seconds: turn-watchdog budget in seconds (0 disables)
 *
 * Sets the turn-watchdog budget pushed to every session this manager
 * creates (see lc_session_set_watchdog_timeout()).
 *
 * Since: 0.23.3
 */
void
lc_session_manager_set_watchdog_timeout(
    LcSessionManager *self,
    guint             timeout_seconds
);

/**
 * lc_session_manager_set_database:
 * @self: an #LcSessionManager
 * @db: (nullable): an #LcDatabase for persistence, or %NULL to
 *   fall back to YAML
 *
 * Sets the database backend used for session persistence.  When
 * set, save and load operations use the database instead of YAML
 * files.  The manager takes a reference on @db.
 */
void
lc_session_manager_set_database(
    LcSessionManager *self,
    LcDatabase       *db
);

G_END_DECLS
