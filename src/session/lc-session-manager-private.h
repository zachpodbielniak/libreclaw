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
void lc_session_manager_test_release_save_worker(void);
void lc_session_manager_test_wait_save_worker_idle(void);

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
    LcSessionPrepareFunc   prepare,
    LcSessionRefusedFunc   refused,
    GAsyncReadyCallback    callback,
    gpointer               user_data,
    GDestroyNotify         destroy
);

#endif /* __GI_SCANNER__ */

G_END_DECLS

#endif /* LC_SESSION_MANAGER_PRIVATE_H */
