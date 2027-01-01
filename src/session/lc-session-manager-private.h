/*
 * lc-session-manager-private.h - Library-internal session manager API.
 *
 * Not installed and not part of the GIR.  Two things live here: the
 * test seam for the session save worker (it pauses after the main
 * thread has taken its snapshot and before it writes, so a test can
 * deactivate a session and then let that snapshot run), and
 * lc_session_manager_process_when_free(), which lc-app uses for the
 * messages nobody types.  Include after libreclaw.h.
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LC_SESSION_MANAGER_PRIVATE_H
#define LC_SESSION_MANAGER_PRIVATE_H

#include <glib.h>

G_BEGIN_DECLS

#ifndef __GI_SCANNER__

void lc_session_manager_test_pause_save_worker(gboolean pause);
void lc_session_manager_test_wait_save_worker_paused(void);
gboolean lc_session_manager_test_wait_save_worker_paused_for(guint timeout_ms);
void lc_session_manager_test_release_save_worker(void);
void lc_session_manager_test_wait_save_worker_idle(void);

/*
 * Sleep this many milliseconds at the start of each real store job,
 * on the worker, after the pause seam.  0 is the default.  Barriers
 * do not sleep.  The heartbeat tests stall the store this way.
 */
void lc_session_manager_test_set_store_delay_ms(guint delay_ms);

/*
 * Next shutdown barrier waits this many milliseconds instead of the
 * default.  0 restores the default.  The synchronous load keeps its
 * own bound and does not read this.
 */
void lc_session_manager_test_set_shutdown_bound_ms(guint bound_ms);

/* Jobs queued and not yet finished, including a barrier. */
guint lc_session_manager_test_store_inflight(void);

/*
 * Block until every store job queued so far has finished.
 * Shutdown and dispose use this.  It is a wait, so a main-loop
 * callback that is not shutting down must not call it.
 */
void lc_session_manager_flush_store(LcSessionManager *self);

/*
 * Startup load.  @database may be open and not yet attached to
 * @self: the worker reads that object, and the callback attaches
 * it before or after apply depending on whether the rows came
 * from sessions.yaml.  @allow_yaml_migrate: an empty database
 * whose persist directory still has sessions.yaml is parsed as
 * that file and reported through @from_yaml.  The callback applies
 * with lc_session_manager_startup_load_apply(); finish does not.
 */
void lc_session_manager_startup_load_async(
    LcSessionManager    *self,
    LcDatabase          *database,
    const gchar         *persist_dir,
    gboolean             allow_yaml_migrate,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
);

gboolean lc_session_manager_startup_load_finish(
    LcSessionManager *self,
    GAsyncResult     *result,
    gboolean         *from_yaml,
    gboolean         *migrate_failed,
    GError          **error
);

void lc_session_manager_startup_load_apply(
    LcSessionManager *self,
    GAsyncResult     *result
);

/* g_rename on the store worker, so a migration backup is not a main-thread syscall. */
void lc_session_manager_rename_file_async(
    LcSessionManager    *self,
    const gchar         *from_path,
    const gchar         *to_path,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
);

gboolean lc_session_manager_rename_file_finish(
    LcSessionManager *self,
    GAsyncResult     *result,
    GError          **error
);

/*
 * lc_session_manager_is_loading:
 *
 * Whether the stored sessions are still being read at start.  A channel
 * message and lc_session_manager_process_when_free() wait for it by
 * themselves; a caller that makes a session directly asks first, or the
 * conversation the key already has is replaced by a new one.
 *
 * Since: 0.51.0
 */
gboolean lc_session_manager_is_loading(LcSessionManager *self);

/**
 * LcSessionPrepareFunc:
 * @session: (transfer none): the session about to take the message
 * @user_data: the data passed to lc_session_manager_process_when_free()
 *
 * Adjusts @session just before the message is handed to it: a model
 * override, a cleared prompt suffix, a restored conversation id.  Runs
 * at most once, on the thread that owns the manager.
 *
 * Since: 0.33.0
 */
typedef void (*LcSessionPrepareFunc)(LcSession *session,
                                     gpointer   user_data);

/**
 * lc_session_manager_process_when_free:
 * @self: an #LcSessionManager
 * @session_key: the session the message is for
 * @message: (transfer none): the message; copied if it has to wait
 * @cancellable: (nullable): the turn's cancellable, or %NULL
 * @prepare: (nullable): adjusts the session before the message runs
 * @refused: (nullable): told when the message will never run
 * @callback: finishes lc_session_process_message_async()
 * @user_data: data for @prepare, @refused and @callback
 * @destroy: (nullable): frees @user_data if @callback never gets it
 *
 * Runs @message on @session_key's session now if there is room, or as
 * soon as there is.  This is the path for messages nobody types: cron
 * prompts, webhook prompts, the heartbeat and the restart's resumed
 * turns.  They used to skip at the session limit with a warning on
 * stderr; now they queue exactly as a channel message does (see
 * lc_session_manager_wait_for_session_notified()).
 *
 * When the message runs, @callback owns @user_data -- the same contract
 * as lc_session_process_message_async() -- and @destroy is not called.
 * When it never runs (the wait queue is full, it waited too long, or
 * the manager is finalized first) a g_message() names the sender, the
 * room and the reason, @refused is called if the queue refused it, and
 * then @destroy frees @user_data.
 *
 * Since: 0.33.0
 */
void
lc_session_manager_process_when_free(
    LcSessionManager      *self,
    const gchar           *session_key,
    LcInboundMessage      *message,
    GCancellable          *cancellable,
    LcSessionPrepareFunc   prepare,
    LcSessionRefusedFunc   refused,
    GAsyncReadyCallback    callback,
    gpointer               user_data,
    GDestroyNotify         destroy
);

/*
 * lc_session_manager_close:
 *
 * lc_session_close() for every session, those made later included.
 */
void lc_session_manager_close(LcSessionManager *self);

/*
 * lc_session_manager_wait_turns:
 * @sessions: (element-type LcSession): what
 *   lc_session_manager_dup_sessions() gave
 * @end_time: monotonic time to give up at
 *
 * Waits for the workers of @sessions.  Any thread.
 *
 * Returns: %FALSE when one was still running at @end_time
 */
gboolean lc_session_manager_wait_turns(GPtrArray *sessions,
                                       gint64     end_time);

/* Every session there is now, each with a reference. */
GPtrArray *lc_session_manager_dup_sessions(LcSessionManager *self);

/*
 * lc_session_manager_stop_turns:
 * @timeout_ms: how long to wait for all of them together
 *
 * lc_session_stop_turns() for every session, those made later included,
 * and a bounded wait for the turns that were running.
 *
 * Returns: %FALSE when a turn was still running at the bound
 */
gboolean lc_session_manager_stop_turns(LcSessionManager *self,
                                       guint             timeout_ms);

#endif /* __GI_SCANNER__ */

G_END_DECLS

#endif /* LC_SESSION_MANAGER_PRIVATE_H */
