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
 * @timeout_minutes: inactivity timeout in minutes before a session expires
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
 * lc_session_manager_set_on_new_commands:
 * @self: an #LcSessionManager
 * @commands: (nullable): a %NULL-terminated array of shell commands
 *   to execute when a new AI session starts
 *
 * Sets the list of shell commands that will be passed to each newly
 * created session. Their stdout is appended to the system prompt
 * before the first AI call. The array is copied.
 */
void
lc_session_manager_set_on_new_commands(
    LcSessionManager *self,
    GStrv             commands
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

G_END_DECLS
