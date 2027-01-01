/*
 * lc-session-private.h - Library-internal LcSession API.
 *
 * Not installed and not part of the GIR.  Holds the test seams for the
 * asynchronous MCP grant (VENTURE #413): a test stalls the worker that
 * reads and writes the grant and watches the main loop keep running, and
 * a turn wait for the grant.  Include after libreclaw.h.
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LC_SESSION_PRIVATE_H
#define LC_SESSION_PRIVATE_H

#include <glib.h>

G_BEGIN_DECLS

#ifndef __GI_SCANNER__

/*
 * LcSessionMcpHook:
 * @user_data: as given to lc_session_test_set_mcp_hook()
 *
 * Called on the worker of every MCP grant round, before it reads a file.
 */
typedef void (*LcSessionMcpHook)(gpointer user_data);

/*
 * lc_session_test_set_mcp_hook:
 * @hook: (nullable): the hook, or %NULL to remove it
 * @user_data: data for @hook
 *
 * Process-wide.  Set it before starting the round it should see.
 */
void lc_session_test_set_mcp_hook(LcSessionMcpHook hook, gpointer user_data);

/*
 * lc_session_test_is_mcp_pending:
 * @self: an #LcSession
 *
 * Whether an MCP grant round is in flight, or a turn waits for one.
 * Main thread only.
 *
 * Returns: %TRUE until the client has the grant the session asked for
 *   and any turn that waited for it has started
 */
gboolean lc_session_test_is_mcp_pending(LcSession *self);

/*
 * lc_session_restore_ai_session_id:
 * @self: an #LcSession
 * @session_id: a CLI session id out of the store
 * @logins: (nullable): what lc_session_dup_logins() gave for it, or %NULL
 *   for one stored before logins were
 *
 * The conversation is @session_id's again.  An id means something only to
 * the CLI and login that issued it, and a session does not know its backend
 * before a turn: so it waits, and the first turn on its own login resumes
 * it.  Without @logins it is taken for the configured backend's.
 */
void lc_session_restore_ai_session_id(LcSession   *self,
                                      const gchar *session_id,
                                      const gchar *logins);

/*
 * lc_session_dup_logins:
 * @self: an #LcSession
 *
 * Returns: (transfer full) (nullable): which CLI and login has which id of
 *   this conversation, "ID CLI [DIRECTORY]" a line, for the store
 */
gchar *lc_session_dup_logins(LcSession *self);

/*
 * lc_session_resume_ai_session_id:
 * @self: an #LcSession, between turns
 * @session_id: (nullable): the id an interrupted turn ran on
 *
 * The next turn goes on in that conversation, unless the session knows it
 * for another CLI's.
 */
void lc_session_resume_ai_session_id(LcSession   *self,
                                     const gchar *session_id);

/*
 * lc_session_settle_restored:
 * @self: an #LcSession that is on its configured backend
 *
 * Says that a restored id the store gave no login is of the backend the
 * session is on now.  Called with the baseline applied and before what one
 * message asks for (a model of the room's, $OVERRIDE, smart routing), which
 * may be another CLI; a turn that has no such step does it itself.
 */
void lc_session_settle_restored(LcSession *self);

/*
 * lc_session_login_normalize:
 * @login: a login key as it was recorded
 *
 * A record from before 0.48.0 may spell a directory another way, the CLI's
 * own one included: lc_session_login_key() has one spelling for each.
 *
 * Returns: (transfer full): @login as lc_session_login_key() has it now
 */
gchar *lc_session_login_normalize(const gchar *login);

/*
 * LcSessionTurnGate:
 * @session: the session about to run a turn
 * @msg: the message of the turn
 * @user_data: as given to lc_session_set_turn_gate()
 * @error: set to why the turn must not run, or left alone to let it
 *
 * Called on the main thread as a message is taken off the queue.
 */
typedef void (*LcSessionTurnGate)(LcSession              *session,
                                  const LcInboundMessage *msg,
                                  gpointer                user_data,
                                  GError                **error);

/*
 * lc_session_set_turn_gate:
 * @self: an #LcSession
 * @gate: (nullable): asked before every turn, or %NULL for none
 * @user_data: data for @gate
 * @destroy: (nullable): frees @user_data with the session or the gate
 *
 * A turn the gate refuses does not run: it ends with the gate's error,
 * which reaches the message's own callback like any other failure.
 */
void lc_session_set_turn_gate(LcSession         *self,
                              LcSessionTurnGate  gate,
                              gpointer           user_data,
                              GDestroyNotify     destroy);

/*
 * LcSessionTurnPrepare:
 * @session: the session about to run a turn
 * @user_data: the data given for the message's callback
 *
 * Called on the main thread as the message it was given with is taken off
 * the queue, before a fallback is picked for its turn and after a return
 * from one: the place to set
 * what is this turn's, such as its model.  Set when the message arrived
 * instead, it would describe whichever turn ran next.
 */
typedef void (*LcSessionTurnPrepare)(LcSession *session, gpointer user_data);

/*
 * lc_session_process_message_prepared:
 *
 * lc_session_process_message_async() with @prepare called as the
 * message's turn starts.  Not called for a message that gets no turn of
 * its own (steered, dropped).  Called again when a failover reruns the turn
 * on the primary, and not when it reruns it on a fallback.
 */
void lc_session_process_message_prepared(LcSession            *self,
                                         LcInboundMessage     *msg,
                                         GCancellable         *cancellable,
                                         LcSessionTurnPrepare  prepare,
                                         GAsyncReadyCallback   cb,
                                         gpointer              data);

/*
 * lc_session_set_chosen_model:
 * @self: an #LcSession
 * @name: (nullable): the provider or model somebody chose for this
 *   session with !swap_model, or %NULL for none
 *
 * Remembered only: LcApp applies it over the configured default as each
 * turn starts.
 */
void lc_session_set_chosen_model(LcSession *self, const gchar *name);

/*
 * lc_session_get_chosen_model:
 * @self: an #LcSession
 *
 * Returns: (nullable) (transfer none): what lc_session_set_chosen_model()
 *   was last given
 */
const gchar *lc_session_get_chosen_model(LcSession *self);

/* A turn's end, held back by a LcSession::turn-usage handler. */
typedef struct _LcTurnHold LcTurnHold;

/*
 * LC_TURN_HOLD_MAX_MS:
 *
 * How long a hold keeps an answer back at the most: a database that does
 * not answer costs the order below, never the reply.
 */
#define LC_TURN_HOLD_MAX_MS (5000)

/*
 * lc_session_hold_turn:
 * @self: an #LcSession that is emitting ::turn-usage
 *
 * Keeps the rest of the turn's end -- its caller's answer, the next
 * message, ::turn-finished -- until lc_turn_hold_release(), so whoever
 * gets the answer finds what the turn spent already written.  Without it
 * a host that reads the usage when the reply arrives could be told of the
 * spend with the next turn's.  Main thread.
 *
 * Returns: (transfer full) (nullable): the hold, or %NULL when there is no
 *   turn to hold, it is held already or the session is closed
 */
LcTurnHold *lc_session_hold_turn(LcSession *self);

/*
 * lc_turn_hold_release:
 * @hold: (transfer full): the hold
 *
 * Lets the turn end, on the main context it was held on.  Any thread.
 */
void lc_turn_hold_release(LcTurnHold *hold);

/*
 * lc_session_test_set_worker_hook:
 * @hook: (nullable): run by every turn's worker as the last thing it does
 *
 * Test seam: a worker that takes its time to end.
 */
void lc_session_test_set_worker_hook(void (*hook)(void));

/*
 * lc_session_test_set_outbound_hook:
 * @hook: (nullable): called on the worker with the reply, just before
 *   it is handed back
 * @data: passed to @hook
 *
 * A test hangs an attachment or a failure mark on a reply the CLI
 * cannot produce.  Process-global, like the worker hook.
 */
void lc_session_test_set_outbound_hook(void (*hook)(LcOutboundMessage *msg,
                                                   gpointer data),
                                       gpointer data);

/*
 * LcSessionBeforeCli:
 * @session: the session whose turn is on a worker
 * @msg: the message about to be given to the CLI
 * @data: what lc_session_set_before_cli() was given
 *
 * Called on the turn's worker, once, immediately before the first chat.
 * %FALSE and the text is not given to the CLI.
 */
typedef gboolean (*LcSessionBeforeCli)(LcSession *session,
                                       LcInboundMessage *msg,
                                       gpointer data);

/*
 * lc_session_set_before_cli:
 * @self: the session whose turns call @fn
 * @fn: (nullable): called before the first chat of every turn
 * @data: (nullable): passed to @fn, owned by @destroy when that is set
 * @destroy: (nullable): frees @data when the hook is replaced or the
 *   session is disposed.  A %NULL @fn still runs @destroy on @data, so
 *   a second set does not leak it.
 *
 * Per session.  The worker refs the hook before calling it, so dispose
 * can drop it while a turn is between the check and the call.  Cleared
 * before the data it closes over is freed.
 */
void lc_session_set_before_cli(LcSession         *self,
                               LcSessionBeforeCli fn,
                               gpointer           data,
                               GDestroyNotify     destroy);

/*
 * lc_session_test_call_before_cli:
 *
 * The same call the turn's worker makes.  For a test with two sessions
 * in one process.
 */
gboolean lc_session_test_call_before_cli(LcSession        *self,
                                         LcInboundMessage *msg);

/*
 * lc_session_close:
 *
 * For a host that is stopping, before it cancels anything: a held turn is
 * finished here and now, so its answer goes out while the channels are
 * still up, and no other turn starts.  A turn that is running goes on; a
 * message that waited stays where it is, and one that comes later is
 * answered with %G_IO_ERROR_CANCELLED.  For good.  Main thread, with the
 * turns' main context pushed or default.
 */
void lc_session_close(LcSession *self);

/*
 * lc_session_stop_turns:
 *
 * lc_session_close(), and then cancels the running turn, which kills its
 * CLI and what that started, and answers every queued message, and any
 * that comes later, with %G_IO_ERROR_CANCELLED.  For good.  Main thread;
 * does not wait.
 */
void lc_session_stop_turns(LcSession *self);

/*
 * lc_session_wait_worker:
 * @end_time: a g_get_monotonic_time() deadline
 *
 * Blocks until no turn's worker is running.
 *
 * Returns: %FALSE when one still was at @end_time
 */
gboolean lc_session_wait_worker(LcSession *self, gint64 end_time);

#endif /* __GI_SCANNER__ */

G_END_DECLS

#endif /* LC_SESSION_PRIVATE_H */
