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
 * if none exists.
 *
 * At the session limit, the least recently used session that nothing
 * is using -- no turn running or queued, and held by nobody but the
 * manager -- is parked to make room: its conversation is kept, saved
 * with the others, and resumed when its key is asked for again.  %NULL
 * means every session is in use; wait for one with
 * lc_session_manager_wait_for_session() rather than dropping whatever
 * wanted it.
 *
 * Returns: (transfer none) (nullable): the session, or %NULL if every
 *   session is in use
 */
LcSession *
lc_session_manager_get_or_create(
    LcSessionManager *self,
    const gchar      *session_key
);

/**
 * LcSessionReadyFunc:
 * @manager: the #LcSessionManager
 * @session: (transfer none): the session that was waited for, now live
 * @user_data: the data passed to lc_session_manager_wait_for_session()
 *
 * Called when a session waited for has room.
 *
 * Since: 0.30.13
 */
typedef void (*LcSessionReadyFunc)(LcSessionManager *manager,
                                   LcSession        *session,
                                   gpointer          user_data);

/**
 * LcSessionRefusedFunc:
 * @manager: the #LcSessionManager
 * @session_key: the session that was wanted
 * @notice: (transfer none): the text to send back to the waiting room
 * @user_data: the data passed to lc_session_manager_wait_for_session_notified()
 *
 * Called when a waiter is refused, before its #GDestroyNotify.  @user_data
 * is still valid here; this function does not free it.
 *
 * Since: 0.30.14
 */
typedef void (*LcSessionRefusedFunc)(LcSessionManager *manager,
                                     const gchar      *session_key,
                                     const gchar      *notice,
                                     gpointer          user_data);

/**
 * lc_session_manager_busy_notice:
 *
 * The text a refused waiter is told.  One sentence, the same for a queue
 * that is full and a waiter that has waited too long.
 *
 * Returns: (transfer none): the notice
 *
 * Since: 0.30.14
 */
const gchar *
lc_session_manager_busy_notice(void);

/**
 * lc_session_manager_wait_for_session:
 * @self: an #LcSessionManager
 * @session_key: the session wanted
 * @func: (scope notified) (closure user_data) (destroy destroy): called
 *   with the session once there is room for it
 * @user_data: data for @func
 * @destroy: (nullable): frees @user_data after @func has run, or when
 *   the manager is disposed before it could
 *
 * Waits for @session_key's session, for a caller that got %NULL from
 * lc_session_manager_get_or_create() or
 * lc_session_manager_get_for_message().  Waiters are answered from the
 * main loop whenever a slot may have freed -- never from inside this
 * call -- oldest first; a waiter whose session is already live needs
 * no slot and is answered without waiting for older ones that do.
 * Waiters for one key are always answered in the order they asked.
 *
 * Since 0.30.14 the queue is bounded (see
 * lc_session_manager_set_max_wait_queue_depth()).  A waiter that does
 * not fit, and one older than the age limit, is not answered: @func is
 * not called, @destroy runs, and no notice is delivered.  Use
 * lc_session_manager_wait_for_session_notified() when the room must be
 * told.
 *
 * Since: 0.30.13
 */
void
lc_session_manager_wait_for_session(
    LcSessionManager   *self,
    const gchar        *session_key,
    LcSessionReadyFunc  func,
    gpointer            user_data,
    GDestroyNotify      destroy
);

/**
 * lc_session_manager_wait_for_session_notified:
 * @self: an #LcSessionManager
 * @session_key: the session wanted
 * @func: (scope notified) (closure user_data) (destroy destroy): called
 *   with the session once there is room for it
 * @refused: (scope notified) (nullable) (closure user_data): called when
 *   this waiter is refused, before @destroy
 * @user_data: data for @func and @refused
 * @destroy: (nullable): frees @user_data after @func or @refused, or when
 *   the manager is disposed with neither called
 *
 * The same queue as lc_session_manager_wait_for_session(), and the one
 * that can tell the caller it was refused.  The newest waiter is the one
 * refused when the queue is already at its depth: the oldest has waited
 * longest and keeps its place.  A depth of 0 refuses this call
 * immediately.  A waiter older than the age limit is refused on the next
 * reap or retry pass.  @refused is passed
 * lc_session_manager_busy_notice().  @destroy is the same free either
 * way, and it runs once.
 *
 * Since: 0.30.14
 */
void
lc_session_manager_wait_for_session_notified(
    LcSessionManager     *self,
    const gchar          *session_key,
    LcSessionReadyFunc    func,
    LcSessionRefusedFunc  refused,
    gpointer              user_data,
    GDestroyNotify        destroy
);

/**
 * lc_session_manager_get_for_message:
 * @self: an #LcSessionManager
 * @session_key: the session a channel message is routed to
 *
 * The session for a channel message, under the rule that keeps waiting
 * messages in order: a live session takes the message, and counts as
 * used; a new one is created only when nobody is waiting, so a room
 * that has been waiting is not overtaken by one that has not.  A
 * message for a key that already has a message waiting waits behind
 * it -- except the waiting message itself, routed again from its
 * #LcSessionReadyFunc, which is handed the session.
 *
 * Returns: (transfer none) (nullable): the session, or %NULL when the
 *   caller must lc_session_manager_wait_for_session()
 *
 * Since: 0.30.13
 */
LcSession *
lc_session_manager_get_for_message(
    LcSessionManager *self,
    const gchar      *session_key
);

/**
 * lc_session_manager_get_waiting:
 * @self: an #LcSessionManager
 *
 * How many callers are queued in lc_session_manager_wait_for_session()
 * and not yet answered.
 *
 * Returns: how many callers are waiting for a session
 *
 * Since: 0.30.13
 */
guint
lc_session_manager_get_waiting(LcSessionManager *self);

/**
 * lc_session_manager_retry_waiters:
 * @self: an #LcSessionManager
 *
 * Answers waiting messages on the next main-loop turn.  A caller that
 * held a session and dropped it without running a turn -- a guardian
 * BLOCK does exactly that -- emits nothing else, so the waiters would
 * otherwise sit until the minute reap pass.  The session reference must
 * already have been dropped: an idle session is parked only when nobody
 * but the manager holds it.
 *
 * Since: 0.30.13
 */
void
lc_session_manager_retry_waiters(LcSessionManager *self);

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
 * Removes and unrefs the session identified by @session_key, and
 * forgets its conversation if it was parked. The freed slot is offered
 * to the callers waiting in lc_session_manager_wait_for_session(), and
 * #LcSessionManager::session-removed is emitted.  If no session exists
 * for the key, this function does nothing; if its turn is running or
 * about to, nothing is removed and a message says so (since 0.45.2).
 */
void
lc_session_manager_remove(
    LcSessionManager *self,
    const gchar      *session_key
);

/**
 * LC_SESSION_DROP_ABSENT:
 *
 * The reason lc_session_manager_drop() gives when there was no session
 * under the key: nothing live, parked, archived or stored.  Not a
 * failure -- the key is in the state a drop would have left it in.
 *
 * Since: 0.30.18
 */
#define LC_SESSION_DROP_ABSENT "absent"

/**
 * LC_SESSION_DROP_BUSY:
 *
 * The reason lc_session_manager_drop() gives for a session that is in
 * use: a turn running or queued, or the session held by a caller that
 * is about to queue one.  Ask again after the turn.
 *
 * Since: 0.30.18
 */
#define LC_SESSION_DROP_BUSY "busy"

/**
 * LC_SESSION_DROP_FAILED:
 *
 * The reason lc_session_manager_drop() gives when storage failed; the
 * #GError says how.
 *
 * Since: 0.30.18
 */
#define LC_SESSION_DROP_FAILED "failed"

/**
 * lc_session_manager_drop:
 * @self: an #LcSessionManager
 * @session_key: the session to forget
 * @reason: (out) (optional) (transfer none): when nothing was dropped,
 *   why: %LC_SESSION_DROP_ABSENT, %LC_SESSION_DROP_BUSY, or
 *   %LC_SESSION_DROP_FAILED with @error set; %NULL when the session was dropped
 * @error: (nullable): return location for a storage #GError
 *
 * Forgets one session entirely, so the key's next message starts a new
 * conversation: the live #LcSession (and with it the CLI session id of
 * every login it used), a parked conversation, every archived one under
 * the key, the stored row in the session database -- SQLite or
 * PostgreSQL -- with (Since 0.31.0) its per-turn records, and the entry
 * in sessions.yaml.  Every other session is
 * left as it was.
 *
 * lc_session_manager_remove() is not this: it keeps the stored row (the
 * history) and the archive, and is what the session lifecycle uses.
 *
 * A session in use is refused with %LC_SESSION_DROP_BUSY and nothing is
 * changed.  A storage failure is reported through @error after the
 * session has left memory; the stored copy may then still be there.
 *
 * Emits #LcSessionManager::session-removed when something was dropped.
 *
 * The storage half -- the database statements or the sessions.yaml
 * rewrite -- runs on the calling thread and blocks it.  Never call this
 * from a main loop: use lc_session_manager_drop_async() there.
 *
 * Returns: %TRUE if a session was dropped
 *
 * Since: 0.30.18
 */
gboolean
lc_session_manager_drop(
    LcSessionManager  *self,
    const gchar       *session_key,
    const gchar      **reason,
    GError           **error
);

/**
 * lc_session_manager_drop_async:
 * @self: an #LcSessionManager
 * @session_key: the session to forget
 * @cancellable: (nullable): a #GCancellable, or %NULL.  Checked once,
 *   before anything changes; a drop that has started is never cancelled
 * @callback: (scope async) (closure user_data): called on the calling
 *   thread's thread-default main context when the drop has finished
 * @user_data: user data for @callback
 *
 * Forgets one session as lc_session_manager_drop() does, without
 * blocking the caller on storage.  Call it on the thread that owns
 * @self.
 *
 * Before this returns, on the calling thread and touching only memory:
 * a session in use is refused (%LC_SESSION_DROP_BUSY, nothing changed);
 * otherwise the live session, a parked conversation, a pending fork and
 * every archived conversation under the key leave memory, and
 * #LcSessionManager::session-removed is emitted if any of them was
 * there.
 *
 * The storage half is then queued on the one serial session-store
 * worker that writes parks, archives, closes and saves: the database
 * tombstone at a generation taken now, or -- in file mode, when memory
 * held the key -- a sessions.yaml rewrite from what memory now holds.
 * A park or save queued before this call is written before the drop; a
 * save queued after it is written after it and does not see the
 * dropped session.  A key that only storage still held is announced
 * with #LcSessionManager::session-removed when the worker answers.
 *
 * When the storage half fails, the session stays out of memory and the
 * drop finishes with %LC_SESSION_DROP_FAILED and the error.  Memory is
 * not put back: the live #LcSession, and the CLI session ids it held,
 * have been freed, and a message for the key may already have started a
 * new session in its place, which a restore would overwrite.  The
 * stored copy may still be there.  In database mode another drop of
 * the key removes it, and in file mode the next save rewrites
 * sessions.yaml from memory without it.
 *
 * Since: 0.36.0
 */
void
lc_session_manager_drop_async(
    LcSessionManager    *self,
    const gchar         *session_key,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
);

/**
 * lc_session_manager_drop_finish:
 * @self: an #LcSessionManager
 * @result: the #GAsyncResult given to the callback
 * @reason: (out) (optional) (transfer none): when nothing was dropped,
 *   why: %LC_SESSION_DROP_ABSENT, %LC_SESSION_DROP_BUSY, or
 *   %LC_SESSION_DROP_FAILED with @error set; %NULL when the session was
 *   dropped
 * @error: (nullable): return location for a storage #GError
 *
 * Finishes a drop started with lc_session_manager_drop_async().  The
 * reasons are the ones lc_session_manager_drop() gives.  A cancellable
 * cancelled before the drop started answers %LC_SESSION_DROP_FAILED
 * with %G_IO_ERROR_CANCELLED.
 *
 * Returns: %TRUE if a session was dropped
 *
 * Since: 0.36.0
 */
gboolean
lc_session_manager_drop_finish(
    LcSessionManager  *self,
    GAsyncResult      *result,
    const gchar      **reason,
    GError           **error
);

/**
 * LC_SESSION_FORK_HISTORY_DEFAULT:
 *
 * How many per-turn records a session keeps when session.fork_history
 * is not set.
 *
 * Since: 0.31.0
 */
#define LC_SESSION_FORK_HISTORY_DEFAULT (200)

/**
 * LC_SESSION_FORK_CLI_CANNOT_FORK:
 *
 * The reason lc_session_manager_fork() gives when the CLI that ran the
 * recorded turn cannot resume a session as a copy
 * (ai_cli_client_supports_fork() is %FALSE).
 *
 * Since: 0.31.0
 */
#define LC_SESSION_FORK_CLI_CANNOT_FORK "cli_cannot_fork"

/**
 * LC_SESSION_FORK_NO_RECORD:
 *
 * The reason lc_session_manager_fork() gives when there is no record of
 * a turn that answered the message: no such message, a turn that
 * failed, one pruned past session.fork_history, or no session database.
 *
 * Since: 0.31.0
 */
#define LC_SESSION_FORK_NO_RECORD "no_record"

/**
 * LC_SESSION_FORK_LOGIN_GONE:
 *
 * The reason lc_session_manager_fork() gives when the login that ran
 * the recorded turn is no longer one this agent runs.
 *
 * Since: 0.31.0
 */
#define LC_SESSION_FORK_LOGIN_GONE "login_gone"

/**
 * LC_SESSION_FORK_BUSY:
 *
 * The reason lc_session_manager_fork() gives when the source session is
 * mid-turn.  Ask again after the turn.
 *
 * Since: 0.31.0
 */
#define LC_SESSION_FORK_BUSY "busy"

/**
 * LC_SESSION_FORK_INVALID:
 *
 * The reason lc_session_manager_fork() gives when the new key is not
 * free -- a session of any kind (live, parked, archived, or a fork not
 * yet made) already has it, or it is the source's own key.  @error says
 * which.  The same word chat.session_drop uses for a key it cannot use.
 *
 * Since: 0.31.0
 */
#define LC_SESSION_FORK_INVALID "invalid"

/**
 * LC_SESSION_FORK_FAILED:
 *
 * The reason lc_session_manager_fork() gives when reading the record
 * failed; the #GError says how.
 *
 * Since: 0.31.0
 */
#define LC_SESSION_FORK_FAILED "failed"

/**
 * LcSessionForkLoginFunc:
 * @manager: the session manager
 * @login: the login that ran the recorded turn (lc_session_login_key())
 * @user_data: (closure): the data given with the function
 *
 * Judges whether a recorded login can still be forked from: this agent
 * still runs it, and its CLI can fork.
 *
 * Returns: (nullable): %NULL when it can, else %LC_SESSION_FORK_LOGIN_GONE
 *   or %LC_SESSION_FORK_CLI_CANNOT_FORK
 *
 * Since: 0.31.0
 */
typedef const gchar *(*LcSessionForkLoginFunc)(LcSessionManager *manager,
                                               const gchar      *login,
                                               gpointer          user_data);

/**
 * lc_session_manager_fork:
 * @self: an #LcSessionManager
 * @from_key: the session to fork
 * @at_message: the inbound message id whose turn to fork at
 * @new_key: the key of the new session; must not be in use
 * @login_func: (nullable) (scope call) (closure user_data): judges the
 *   recorded login, or %NULL to accept any
 * @user_data: data for @login_func
 * @reason: (out) (optional) (transfer none): when nothing was forked,
 *   why: one of the LC_SESSION_FORK_* reasons
 * @error: (nullable): return location for a #GError, set with
 *   %LC_SESSION_FORK_INVALID and %LC_SESSION_FORK_FAILED
 *
 * Starts @new_key as a copy of @from_key's conversation as the turn
 * that answered @at_message left it.  The record of that turn (see
 * #LcSession::turn-answered) names the CLI session and login; the new
 * session gets them as its fork seed (lc_session_set_fork_seed()), so
 * its first turn on that login resumes the recorded session with
 * #AiCliClient:fork-session on and every turn after resumes the copy.
 * The source is never written to: no record, row or id of it changes.
 *
 * Checked in this order: @new_key free (%LC_SESSION_FORK_INVALID), the
 * source not mid-turn (%LC_SESSION_FORK_BUSY), a record
 * (%LC_SESSION_FORK_NO_RECORD, or %LC_SESSION_FORK_FAILED on a storage
 * error), then @login_func.
 *
 * The new session is created at once when a slot is free.  The seed
 * lives in memory: a restart before the new session's first turn loses
 * it, and the key then starts fresh.
 *
 * Returns: %TRUE if the fork was set up
 *
 * Since: 0.31.0
 */
gboolean
lc_session_manager_fork(
    LcSessionManager       *self,
    const gchar            *from_key,
    const gchar            *at_message,
    const gchar            *new_key,
    LcSessionForkLoginFunc  login_func,
    gpointer                user_data,
    const gchar           **reason,
    GError                **error
);

/**
 * lc_session_manager_set_fork_history:
 * @self: an #LcSessionManager
 * @keep: how many per-turn records each session keeps; 0 records none
 *
 * Bounds the per-turn records (session.fork_history).  Applies from the
 * next record written; a lowered bound prunes a session on its next turn.
 *
 * Since: 0.31.0
 */
void
lc_session_manager_set_fork_history(LcSessionManager *self,
                                    guint             keep);

/**
 * lc_session_manager_get_fork_history:
 * @self: an #LcSessionManager
 *
 * Returns: the per-turn record bound
 *
 * Since: 0.31.0
 */
guint
lc_session_manager_get_fork_history(LcSessionManager *self);

/**
 * lc_session_manager_reap_expired:
 * @self: an #LcSessionManager
 *
 * Iterates over all managed sessions and removes any that have
 * exceeded the inactivity timeout configured at construction time.
 * Parked conversations expire on the same timeout.  Then retries any
 * caller waiting in lc_session_manager_wait_for_session(), so a slot
 * freed without a turn finishing is still handed on.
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
 * Persists the current session-key-to-AI-session-ID mapping. When a
 * database is set, the rows go there; otherwise they go to a YAML file
 * in the configured persist_dir. The write carries a new persist
 * generation. A snapshot taken before a session was closed, removed or
 * reaped does not mark that session active again.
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
 * Snapshots sessions on the calling thread, then writes them from the
 * one serial session-store worker. A park, archive or close queued
 * before this call is written first; this snapshot cannot pass it.
 * The database and the sessions.yaml file both take that path, so the
 * caller is not blocked on the write. A deactivation that runs after
 * the snapshot has a newer persist generation, and the worker's write
 * does not put that session back. With neither a database nor a
 * persist directory, the call reports the configuration error through
 * @callback. #GTask dispatches that callback on the thread's main
 * context, so it does not run before this function returns.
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
 * Loads previously persisted session mappings and restores each
 * session with its AI session ID for resume support.  The read runs
 * on the session store worker.  This call blocks until that read has
 * been applied and any follow-up park write it queued has landed.
 * Each of those waits is 10 seconds.  Past that this returns %FALSE
 * with %LC_ERROR_CONFIG_IO and does not abort.  The daemon does not
 * use it: see lc_session_manager_load_sessions_async().  The CLI does.
 *
 * Returns: %TRUE on success, %FALSE on error
 */
gboolean
lc_session_manager_load_sessions(
    LcSessionManager *self,
    GError          **error
);

/**
 * lc_session_manager_load_sessions_async:
 * @self: an #LcSessionManager
 * @cancellable: (nullable): a #GCancellable, or %NULL
 * @callback: (scope async) (closure user_data): called on the calling
 *   thread's main context when the load has been read
 * @user_data: user data for @callback
 *
 * Reads the database, or sessions.yaml when there is no database, on
 * the session store worker.  The worker returns copies of the rows.
 * lc_session_manager_load_sessions_finish() applies those copies on
 * the thread that runs @callback, which is the thread that owns
 * @self.  Nothing is restored before @callback runs.  With neither a
 * database nor a persist directory the call reports success and
 * restores nothing.
 *
 * Since: 0.34.0
 */
void
lc_session_manager_load_sessions_async(
    LcSessionManager    *self,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
);

/**
 * lc_session_manager_load_sessions_finish:
 * @self: an #LcSessionManager
 * @result: the #GAsyncResult from the callback
 * @error: (nullable): return location for a #GError, or %NULL
 *
 * Applies a load started with lc_session_manager_load_sessions_async().
 * Call it from @callback, on the thread that owns @self.
 *
 * Returns: %TRUE on success, %FALSE on error
 *
 * Since: 0.34.0
 */
gboolean
lc_session_manager_load_sessions_finish(
    LcSessionManager *self,
    GAsyncResult     *result,
    GError          **error
);

/* ---- Session archive & listing ---- */

/**
 * lc_session_manager_archive_session:
 * @self: an #LcSessionManager
 * @session_key: the session key to archive
 *
 * Moves the current session's AI session ID into the archive and
 * clears it from the active session -- or, for a parked session, moves
 * the parked conversation there. The next message on this session key
 * will start a fresh AI conversation.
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
 * @max_sessions: the new maximum session count; must be greater than zero
 *
 * Updates the maximum number of concurrent sessions allowed.
 * The limit must be positive.  Zero or a negative value is not
 * unlimited: the make-room loop would park every idle session and
 * every message would wait forever.  Takes effect on the next session
 * creation attempt; a raised limit also answers callers waiting for a
 * session.
 */
void
lc_session_manager_set_max_sessions(
    LcSessionManager *self,
    gint              max_sessions
);

/**
 * lc_session_manager_set_max_wait_queue_depth:
 * @self: an #LcSessionManager
 * @depth: how many callers may wait for a session; 0 refuses every new one
 *
 * The cap checked when a caller waits.  The newest waiter past @depth is
 * refused.  The ones already waiting keep their place.  Default 32.
 *
 * Since: 0.30.14
 */
void
lc_session_manager_set_max_wait_queue_depth(
    LcSessionManager *self,
    guint             depth
);

/**
 * lc_session_manager_get_max_wait_queue_depth:
 * @self: an #LcSessionManager
 *
 * Returns: the waiter-queue cap; 0 refuses every new waiter
 *
 * Since: 0.30.14
 */
guint
lc_session_manager_get_max_wait_queue_depth(LcSessionManager *self);

/**
 * lc_session_manager_set_max_queue_wait_seconds:
 * @self: an #LcSessionManager
 * @seconds: how long a waiter may sit; 0 is no age limit
 *
 * A waiter older than @seconds is refused on the next reap pass and on
 * every retry pass.  Default 300.
 *
 * Since: 0.30.14
 */
void
lc_session_manager_set_max_queue_wait_seconds(
    LcSessionManager *self,
    guint             seconds
);

/**
 * lc_session_manager_get_max_queue_wait_seconds:
 * @self: an #LcSessionManager
 *
 * Returns: the age limit in seconds; 0 is no age limit
 *
 * Since: 0.30.14
 */
guint
lc_session_manager_get_max_queue_wait_seconds(LcSessionManager *self);

/**
 * lc_session_manager_set_max_parked:
 * @self: an #LcSessionManager
 * @max_parked: how many parked conversations to keep; 0 keeps all of them
 *
 * When a park would pass @max_parked, the oldest parked row is forgotten.
 * Default 0.
 *
 * Since: 0.30.14
 */
void
lc_session_manager_set_max_parked(
    LcSessionManager *self,
    guint             max_parked
);

/**
 * lc_session_manager_get_max_parked:
 * @self: an #LcSessionManager
 *
 * Returns: the parked-conversation cap; 0 means unlimited
 *
 * Since: 0.30.14
 */
guint
lc_session_manager_get_max_parked(LcSessionManager *self);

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

/**
 * lc_session_manager_get_hold:
 * @self: a #LcSessionManager
 * @reset_out: (out) (optional): when the hold says it lifts, or 0
 * @message_out: (out) (optional) (transfer none) (nullable): the last
 *   refusal's own words
 *
 * Whether this agent's turns are being refused for a reason that holds
 * its whole account: the last turn to end, in any session, failed with
 * lc_session_get_last_refusal() saying why, and none has been answered
 * since.  The first answered turn ends it.
 *
 * Since: 0.30.16
 *
 * Returns: the reason, or %LC_FAILOVER_REASON_NONE when not held
 */
LcFailoverReason lc_session_manager_get_hold(LcSessionManager *self,
                                             gint64           *reset_out,
                                             const gchar     **message_out);

/**
 * lc_session_manager_hold_to_json:
 * @self: a #LcSessionManager
 *
 * The hold as lc_failover_held_to_json() puts it.
 *
 * Since: 0.30.16
 *
 * Returns: (transfer full): the `agent.failover` payload
 */
JsonObject *lc_session_manager_hold_to_json(LcSessionManager *self);

G_END_DECLS
