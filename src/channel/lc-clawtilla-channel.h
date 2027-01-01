/*
 * lc-clawtilla-channel.h - Channel that dials out to a clawtilla daemon
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * #LcClawtillaChannel connects this agent to a clawtilla daemon, which
 * orchestrates a fleet of libreclaw agents: it routes messages between
 * them, holds each one's mailbox, and serves them the tools they use to
 * delegate work to each other.
 *
 * It dials OUT rather than listening.  #LcBridgeServer already handles the
 * other direction, and inbound would be the wrong way round here: an agent
 * running inside a container, a VM, or on another host has no reachable
 * port, and giving every agent one means allocating and tracking a port per
 * agent for no benefit.  Dialling out needs nothing but the socket path.
 *
 * The wire format is the existing bridge protocol -- the same envelopes,
 * the same control/chat/mcp planes -- so this is a transport, not a second
 * protocol to keep in step.
 *
 * Configuration:
 *
 *   channels:
 *     clawtilla:
 *       enabled: true
 *       socket: "/run/user/1000/clawtilla/agents.sock"
 *       agent_id: "chief-of-staff"
 *       token_file: "~/.clawtilla/agents/chief-of-staff/token"
 *       reconnect_backoff_seconds: 5
 *       connect_timeout_seconds: 10
 *       send_queue_max_bytes: 67108864
 *
 * Since: 0.26.0
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>
#include <gio/gio.h>
#include <json-glib/json-glib.h>

#include "channel/lc-device-verifier.h"
#include "channel/lc-matrix-tools.h"
#include "channel/lc-call-carrier.h"

G_BEGIN_DECLS

#define LC_TYPE_CLAWTILLA_CHANNEL (lc_clawtilla_channel_get_type())

G_DECLARE_FINAL_TYPE(LcClawtillaChannel, lc_clawtilla_channel,
                     LC, CLAWTILLA_CHANNEL, GObject)

/**
 * lc_clawtilla_channel_new:
 * @socket_path: path to the clawtilla daemon's agent socket
 * @agent_id: this agent's id, as clawtilla knows it
 *
 * Creates a channel that will connect to a clawtilla daemon.
 *
 * Nothing is contacted until lc_channel_connect_async() runs.
 *
 * Returns: (transfer full): a new #LcClawtillaChannel
 *
 * Since: 0.26.0
 */
LcClawtillaChannel *
lc_clawtilla_channel_new(const gchar *socket_path,
                         const gchar *agent_id);

/**
 * lc_clawtilla_channel_set_token:
 * @self: an #LcClawtillaChannel
 * @token: (nullable): shared secret presented in the handshake
 *
 * Sets the token proving this agent is the one it says it is.
 *
 * The socket is already restricted by file permissions, so the token is a
 * second line rather than the only one: it stops one agent on the same
 * machine claiming another's identity and reading its mail.
 *
 * Since: 0.26.0
 */
void
lc_clawtilla_channel_set_token(LcClawtillaChannel *self,
                               const gchar        *token);

/**
 * lc_clawtilla_channel_set_token_file:
 * @self: an #LcClawtillaChannel
 * @path: (nullable) (type filename): a file holding the token, or %NULL
 *   for none
 *
 * Names a file to read the handshake token from.  The file is read on a
 * worker thread at the start of every connect, the reconnects included,
 * never on the calling thread, so a file on a slow or hung filesystem
 * cannot stall the main loop; the connect's deadline
 * (lc_clawtilla_channel_set_connect_timeout()) covers the read.
 * Surrounding whitespace is stripped and the result replaces any token
 * set before.  A file that cannot be read is a warning, once per run of
 * failures, and the connect goes ahead with the previous token (if any).
 *
 * Since: 0.39.0
 */
void
lc_clawtilla_channel_set_token_file(LcClawtillaChannel *self,
                                    const gchar        *path);

/**
 * lc_clawtilla_channel_set_agent_name:
 * @self: an #LcClawtillaChannel
 * @agent_name: (nullable): the friendly name from `agent.name`
 *
 * Sets the display name used for outbound messages, so replies show a real
 * name rather than an id.
 *
 * Since: 0.26.0
 */
void
lc_clawtilla_channel_set_agent_name(LcClawtillaChannel *self,
                                    const gchar        *agent_name);

/**
 * lc_clawtilla_channel_set_reconnect_backoff:
 * @self: an #LcClawtillaChannel
 * @seconds: base delay before reconnecting, or 0 to not reconnect
 *
 * Sets the base delay before a dropped connection is retried, doubling on
 * each consecutive failure up to a cap.
 *
 * Reconnection matters more here than for most channels: the daemon is
 * restarted whenever its config changes, and an agent that gave up on the
 * first drop would sit idle until somebody noticed.
 *
 * Since: 0.26.0
 */
void
lc_clawtilla_channel_set_reconnect_backoff(LcClawtillaChannel *self,
                                           guint               seconds);

/**
 * lc_clawtilla_channel_set_connect_timeout:
 * @self: an #LcClawtillaChannel
 * @milliseconds: how long one connect may take, or 0 for the default
 *   (10000)
 *
 * Bounds each connect to the daemon's socket.  A connect never runs on
 * the calling thread: it is started with g_socket_client_connect_async()
 * and finishes on the main context.  One that has not finished by this
 * deadline is cancelled and counts as a failed connect -- retried on the
 * reconnect backoff, or the connect_async error when reconnection is off
 * -- with %G_IO_ERROR_TIMED_OUT.
 *
 * Since: 0.35.1
 */
void
lc_clawtilla_channel_set_connect_timeout(LcClawtillaChannel *self,
                                         guint               milliseconds);

/**
 * lc_clawtilla_channel_set_max_queued_bytes:
 * @self: an #LcClawtillaChannel
 * @bytes: the most a connection's outbound queue may hold, or 0 for the
 *   default (64 MiB)
 *
 * Bounds the frames waiting for the daemon to read them.  A send that
 * leaves more than @bytes queued gives the connection up exactly as a
 * write error does: every queued frame fails, in order, with
 * %G_IO_ERROR_NO_SPACE, one warning names the queued size, and the
 * channel goes down and reconnects on its backoff.  A send never waits
 * for room.  Applies to the current connection's queue too.
 *
 * Since: 0.35.1
 */
void
lc_clawtilla_channel_set_max_queued_bytes(LcClawtillaChannel *self,
                                          guint64             bytes);

/**
 * lc_clawtilla_channel_get_agent_id:
 * @self: an #LcClawtillaChannel
 *
 * Returns: (transfer none): the agent id this channel presents
 *
 * Since: 0.26.0
 */
const gchar *
lc_clawtilla_channel_get_agent_id(LcClawtillaChannel *self);

/**
 * lc_clawtilla_channel_send_failover:
 * @self: an #LcClawtillaChannel
 * @payload: the state, from lc_failover_to_json()
 *
 * Tells clawtilla that the agent moved to a fallback backend, or came
 * back to its own, as an `agent.failover` frame.  While the agent is on
 * a fallback the payload is kept and sent again on every reconnect, so
 * a restarted daemon still learns where the agent is.
 *
 * Since: 0.29.0
 */
void
lc_clawtilla_channel_send_failover(LcClawtillaChannel *self,
                                   JsonObject         *payload);

/**
 * lc_clawtilla_channel_begin_channel_turn:
 * @self: an #LcClawtillaChannel
 * @turn_id: a name for the turn, this agent's own
 * @room_id: the room it answers in, as its channel names it
 * @channel_id: that channel, never this one
 * @sender: (nullable): who wrote the message it answers
 *
 * Tells clawtilla, with a `chat.turn` frame, that somebody on another
 * channel started a turn.  The daemon sees nothing of a Matrix
 * conversation, so it judged what such a turn sends by whichever other
 * turn the agent had (clawtilla's VENTURE #1017).  Repeated after every
 * reconnect until lc_clawtilla_channel_end_channel_turn().
 *
 * Since: 0.51.0
 */
void
lc_clawtilla_channel_begin_channel_turn(LcClawtillaChannel *self,
                                        const gchar        *turn_id,
                                        const gchar        *room_id,
                                        const gchar        *channel_id,
                                        const gchar        *sender);

/**
 * lc_clawtilla_channel_wait_channel_turn:
 * @self: an #LcClawtillaChannel
 * @turn_id: a name for the message, which its turn will have too
 * @room_id: (nullable): the room it came from, as its channel names it
 * @channel_id: that channel, never this one
 * @sender: (nullable): who wrote it
 *
 * Tells clawtilla, with a `chat.turn` frame that says `waiting`, that a
 * message from another channel is in this agent and its turn has not
 * begun.  clawtilla drops an agent's old session between turns, and
 * could not see that one was about to start: the message was lost with
 * the process (clawtilla's VENTURE #1125).
 * lc_clawtilla_channel_begin_channel_turn() with the same @turn_id says
 * that the turn began, lc_clawtilla_channel_end_channel_turn() that the
 * message is dealt with, whether or not it ever had one.  Repeated after
 * every reconnect until then.
 *
 * Since: 0.52.0
 */
void
lc_clawtilla_channel_wait_channel_turn(LcClawtillaChannel *self,
                                       const gchar        *turn_id,
                                       const gchar        *room_id,
                                       const gchar        *channel_id,
                                       const gchar        *sender);

/**
 * lc_clawtilla_channel_end_channel_turn:
 * @self: an #LcClawtillaChannel
 * @turn_id: the name given to lc_clawtilla_channel_begin_channel_turn()
 *   or lc_clawtilla_channel_wait_channel_turn()
 *
 * Tells clawtilla that the turn is over.  Does nothing for one it was
 * never told of.
 *
 * Since: 0.51.0
 */
void
lc_clawtilla_channel_end_channel_turn(LcClawtillaChannel *self,
                                      const gchar        *turn_id);

/**
 * LcClawtillaSessionDrop:
 *
 * One `chat.session_drop` request waiting for its answer (Since
 * 0.36.0).  The channel makes one per request it hands to the
 * #LcClawtillaSessionDropFunc, and the request is answered -- one
 * `chat.session_dropped` echoing the request's envelope id -- when
 * lc_clawtilla_session_drop_return() is called, which may be long after
 * the function returned.
 *
 * Ownership is explicit across that gap.  The request holds the channel
 * only weakly, and the connection it arrived on strongly: a channel
 * finalized, or a connection that dropped, while the drop is still
 * running is not touched, and the answer is logged and discarded rather
 * than sent on a different connection whose daemon never asked.  A
 * request released without an answer is answered %LC_SESSION_DROP_FAILED
 * as it is finalized, so the daemon is never left waiting.
 *
 * Since: 0.36.0
 */
#define LC_TYPE_CLAWTILLA_SESSION_DROP (lc_clawtilla_session_drop_get_type())
G_DECLARE_FINAL_TYPE(LcClawtillaSessionDrop, lc_clawtilla_session_drop,
                     LC, CLAWTILLA_SESSION_DROP, GObject)

/**
 * lc_clawtilla_session_drop_get_session_key:
 * @self: an #LcClawtillaSessionDrop
 *
 * The session the daemon asked to drop.  Already checked: one of the
 * channel's own (`clawtilla:` and something).
 *
 * Returns: (transfer none): the session key
 *
 * Since: 0.36.0
 */
const gchar *
lc_clawtilla_session_drop_get_session_key(LcClawtillaSessionDrop *self);

/**
 * lc_clawtilla_session_drop_get_request_id:
 * @self: an #LcClawtillaSessionDrop
 *
 * The request's envelope id, which the answer echoes.
 *
 * Returns: (transfer none) (nullable): the envelope id, or %NULL when
 *   the request had none
 *
 * Since: 0.36.0
 */
const gchar *
lc_clawtilla_session_drop_get_request_id(LcClawtillaSessionDrop *self);

/**
 * lc_clawtilla_session_drop_dup_channel:
 * @self: an #LcClawtillaSessionDrop
 *
 * The channel the request arrived on, if it is still alive.
 *
 * Returns: (transfer full) (nullable): the channel, or %NULL once it
 *   has been finalized
 *
 * Since: 0.36.0
 */
LcClawtillaChannel *
lc_clawtilla_session_drop_dup_channel(LcClawtillaSessionDrop *self);

/**
 * lc_clawtilla_session_drop_is_answered:
 * @self: an #LcClawtillaSessionDrop
 *
 * Whether lc_clawtilla_session_drop_return() has been called.
 *
 * Returns: %TRUE once the request has its answer
 *
 * Since: 0.36.0
 */
gboolean
lc_clawtilla_session_drop_is_answered(LcClawtillaSessionDrop *self);

/**
 * lc_clawtilla_session_drop_return:
 * @self: an #LcClawtillaSessionDrop
 * @dropped: whether a session was dropped
 * @reason: (nullable): when nothing was dropped, why -- one of the
 *   LC_SESSION_DROP_* reasons, or "unsupported"; %NULL picks
 *   %LC_SESSION_DROP_FAILED when @error is set and
 *   %LC_SESSION_DROP_ABSENT otherwise.  Ignored when @dropped
 * @error: (nullable): what failed, with reason %LC_SESSION_DROP_FAILED.
 *   Copied; ignored when @dropped
 *
 * Answers the request: one `chat.session_dropped` with `{session_key,
 * dropped, reason?, error?}`, echoing its envelope id, on the connection
 * the request arrived on.  Only the first call answers; a second is a
 * programming error and is ignored with a critical.  Call it on the
 * thread that runs the channel's main context.  When the channel has
 * been finalized, or that connection is gone, nothing is sent and the
 * answer is logged.
 *
 * Since: 0.36.0
 */
void
lc_clawtilla_session_drop_return(LcClawtillaSessionDrop *self,
                                 gboolean                dropped,
                                 const gchar            *reason,
                                 const GError           *error);

/**
 * LcClawtillaSessionDropFunc:
 * @channel: the channel the request arrived on
 * @session_key: the session the daemon asked to drop
 * @drop: (transfer none): the request; answer it with
 *   lc_clawtilla_session_drop_return(), now or -- holding a reference
 *   with g_object_ref() -- later
 * @user_data: (closure): the data given with the function
 *
 * Starts dropping one session for a `chat.session_drop` request (the
 * shape changed in 0.36.0: it used to answer by returning, which made
 * the storage write run on the main loop).  The function must not block:
 * the app installs one that starts lc_session_manager_drop_async() and
 * answers @drop from its callback.  A @drop released without an answer
 * is answered %LC_SESSION_DROP_FAILED.
 *
 * Since: 0.30.18
 */
typedef void (*LcClawtillaSessionDropFunc)(LcClawtillaChannel     *channel,
                                           const gchar            *session_key,
                                           LcClawtillaSessionDrop *drop,
                                           gpointer                user_data);

/**
 * lc_clawtilla_channel_set_session_drop_func:
 * @self: an #LcClawtillaChannel
 * @func: (nullable) (scope notified) (closure user_data) (destroy notify):
 *   what answers a `chat.session_drop`, or %NULL for none
 * @user_data: data for @func
 * @notify: (nullable): frees @user_data when @func is replaced or the
 *   channel is finalized
 *
 * Every `chat.session_drop` the daemon sends is answered with one
 * `chat.session_dropped` echoing its envelope id: `{session_key,
 * dropped, reason?, error?}`.  Without a function the answer is
 * `dropped: false, reason: "unsupported"`, so a daemon is never left
 * waiting.  Since 0.36.0 @func answers through the
 * #LcClawtillaSessionDrop it is given, so the answer may come after
 * @func has returned and the main loop is never held while storage is
 * written.  A request without a usable key -- missing, not a string, or
 * not one of this channel's own sessions (`clawtilla:...`) -- is answered
 * `reason: "invalid"` without calling @func.
 *
 * Since: 0.30.18
 */
void
lc_clawtilla_channel_set_session_drop_func(LcClawtillaChannel         *self,
                                           LcClawtillaSessionDropFunc  func,
                                           gpointer                    user_data,
                                           GDestroyNotify              notify);

/**
 * LC_CLAWTILLA_CANCEL_CANCELLED:
 *
 * A `chat.cancelled` outcome: the turn was running and is being ended.
 *
 * Since: 0.49.0
 */
#define LC_CLAWTILLA_CANCEL_CANCELLED "cancelled"

/**
 * LC_CLAWTILLA_CANCEL_DROPPED:
 *
 * A `chat.cancelled` outcome: the message was waiting, and its turn ends as
 * soon as it starts, without running its CLI.
 *
 * Since: 0.49.0
 */
#define LC_CLAWTILLA_CANCEL_DROPPED "dropped"

/**
 * LC_CLAWTILLA_CANCEL_ABSENT:
 *
 * A `chat.cancelled` outcome: there is no such turn -- it is over, or the
 * message has not reached a session yet.
 *
 * Since: 0.49.0
 */
#define LC_CLAWTILLA_CANCEL_ABSENT "absent"

/**
 * LcClawtillaTurnCancelFunc:
 * @channel: the channel the request arrived on
 * @room_id: the room whose turn is to end
 * @message_id: (nullable): the message whose turn it is, or %NULL for
 *   whichever is running in the room
 * @user_data: the data given with the function
 *
 * Ends one turn, for lc_clawtilla_channel_set_turn_cancel_func().
 *
 * Returns: (transfer none): one of the LC_CLAWTILLA_CANCEL_* outcomes
 *
 * Since: 0.49.0
 */
typedef const gchar * (*LcClawtillaTurnCancelFunc)(
    LcClawtillaChannel *channel,
    const gchar        *room_id,
    const gchar        *message_id,
    gpointer            user_data);

/**
 * lc_clawtilla_channel_set_turn_cancel_func:
 * @self: an #LcClawtillaChannel
 * @func: (nullable) (scope notified) (closure user_data) (destroy notify):
 *   what answers a `chat.cancel`, or %NULL for none
 * @user_data: data for @func
 * @notify: (nullable): frees @user_data when @func is replaced or the
 *   channel is finalized
 *
 * Every `chat.cancel` the daemon sends is answered with one
 * `chat.cancelled` echoing its envelope id: `{room_id, message_id?,
 * outcome}`.  Without a function the outcome is "unsupported"; a request
 * that names no room is "invalid", and @func is not called.
 *
 * Since: 0.49.0
 */
void
lc_clawtilla_channel_set_turn_cancel_func(LcClawtillaChannel        *self,
                                          LcClawtillaTurnCancelFunc  func,
                                          gpointer                   user_data,
                                          GDestroyNotify             notify);

/**
 * LcClawtillaSessionForkFunc:
 * @channel: the channel the request arrived on
 * @from_key: the session to fork
 * @at_message: the message whose turn to fork at
 * @new_key: the new session's key
 * @reason: (out) (transfer none): when nothing was forked, why -- one of
 *   the LC_SESSION_FORK_* reasons
 * @error: (nullable): return location for a #GError, set with reasons
 *   %LC_SESSION_FORK_INVALID and %LC_SESSION_FORK_FAILED
 * @user_data: (closure): the data given with the function
 *
 * Forks one session for a `chat.session_fork` request.  The app
 * installs one that calls lc_session_manager_fork().
 *
 * Returns: %TRUE if the fork was set up (answered `mode: "native"`)
 *
 * Since: 0.31.0
 */
typedef gboolean (*LcClawtillaSessionForkFunc)(LcClawtillaChannel  *channel,
                                               const gchar         *from_key,
                                               const gchar         *at_message,
                                               const gchar         *new_key,
                                               const gchar        **reason,
                                               GError             **error,
                                               gpointer             user_data);

/**
 * lc_clawtilla_channel_set_session_fork_func:
 * @self: an #LcClawtillaChannel
 * @func: (nullable) (scope notified) (closure user_data) (destroy notify):
 *   what answers a `chat.session_fork`, or %NULL for none
 * @user_data: data for @func
 * @notify: (nullable): frees @user_data when @func is replaced or the
 *   channel is finalized
 *
 * Every `chat.session_fork {from_key, at_message, new_key}` the daemon
 * sends is answered with one `chat.session_forked` echoing its envelope
 * id: `{from_key, at_message, new_key, mode, reason?, error?}`, `mode`
 * being "native" or "unavailable".  A request whose keys are not both
 * this channel's own sessions (`clawtilla:...`), or without an
 * `at_message`, is answered `reason: "invalid"` with an `error` and
 * @func is not called.  Without a function the answer is
 * `reason: "unsupported"`.
 *
 * Since: 0.31.0
 */
void
lc_clawtilla_channel_set_session_fork_func(LcClawtillaChannel         *self,
                                           LcClawtillaSessionForkFunc  func,
                                           gpointer                    user_data,
                                           GDestroyNotify              notify);

void
lc_clawtilla_channel_set_typing_with_session(LcClawtillaChannel *self,
                                             const gchar        *room_id,
                                             gboolean            typing,
                                             const gchar        *cli_session);

void
lc_clawtilla_channel_end_typing(LcClawtillaChannel *self,
                                const gchar        *room_id,
                                const gchar        *ended);

/**
 * LC_CLAWTILLA_ENDED_STOP_HOOK_CAPPED:
 *
 * The `ended` of a chat.typing frame whose turn has no answer because a
 * Stop hook refused every draft.
 *
 * Since: 0.46.2
 */
#define LC_CLAWTILLA_ENDED_STOP_HOOK_CAPPED "stop_hook_capped"

/**
 * LcClawtillaVerify:
 *
 * One `matrix.verify` request from the daemon, waiting for its answer
 * (Since 0.42.0, VENTURE #595): the operator listing, starting or
 * answering a Matrix device verification, or bootstrapping the agent's
 * cross-signing.  Like #LcClawtillaSessionDrop it holds the channel
 * weakly and the connection it arrived on strongly, and is answered --
 * one `matrix.verify_result` echoing the request's envelope id -- by
 * lc_clawtilla_verify_return(), now or later, only on that connection.
 * A request released without an answer is answered `failed`.
 *
 * A bootstrap's password is taken out of the payload as the frame is
 * read: lc_clawtilla_verify_get_password() hands it out, and it is
 * wiped when the request is answered or released.
 *
 * Since: 0.42.0
 */
#define LC_TYPE_CLAWTILLA_VERIFY (lc_clawtilla_verify_get_type())
G_DECLARE_FINAL_TYPE(LcClawtillaVerify, lc_clawtilla_verify,
                     LC, CLAWTILLA_VERIFY, GObject)

/**
 * lc_clawtilla_verify_get_action:
 * @self: an #LcClawtillaVerify
 *
 * Returns: (transfer none): `list`, `start`, `decide` or `bootstrap`
 *
 * Since: 0.42.0
 */
const gchar *
lc_clawtilla_verify_get_action(LcClawtillaVerify *self);

/**
 * lc_clawtilla_verify_get_request_id:
 * @self: an #LcClawtillaVerify
 *
 * Returns: (transfer none) (nullable): the request's envelope id
 *
 * Since: 0.42.0
 */
const gchar *
lc_clawtilla_verify_get_request_id(LcClawtillaVerify *self);

/**
 * lc_clawtilla_verify_get_string:
 * @self: an #LcClawtillaVerify
 * @name: a payload member: `user`, `device`, `id`, `decision`
 *
 * Returns: (transfer none) (nullable): the member when it is a string
 *
 * Since: 0.42.0
 */
const gchar *
lc_clawtilla_verify_get_string(LcClawtillaVerify *self,
                               const gchar       *name);

/**
 * lc_clawtilla_verify_get_boolean:
 * @self: an #LcClawtillaVerify
 * @name: a payload member: `reset`
 *
 * Returns: the member when it is a boolean, else %FALSE
 *
 * Since: 0.42.0
 */
gboolean
lc_clawtilla_verify_get_boolean(LcClawtillaVerify *self,
                                const gchar       *name);

/**
 * lc_clawtilla_verify_get_password:
 * @self: an #LcClawtillaVerify
 *
 * A bootstrap's password.  Never logged, never stored; wiped when the
 * request is answered or released.
 *
 * Returns: (transfer none) (nullable): the password, or %NULL
 *
 * Since: 0.42.0
 */
const gchar *
lc_clawtilla_verify_get_password(LcClawtillaVerify *self);

/**
 * lc_clawtilla_verify_is_answered:
 * @self: an #LcClawtillaVerify
 *
 * Returns: %TRUE once lc_clawtilla_verify_return() was called
 *
 * Since: 0.42.0
 */
gboolean
lc_clawtilla_verify_is_answered(LcClawtillaVerify *self);

/**
 * lc_clawtilla_verify_return:
 * @self: an #LcClawtillaVerify
 * @result: (nullable): members of the answer (`verification`,
 *   `verifications`, `cross_signing`, `recovery_key`, ...), copied in
 * @error: (nullable): what failed; its reason is
 *   lc_verification_error_reason()
 *
 * Answers the request: one `matrix.verify_result` with `action`, `ok`
 * (%TRUE without @error) and @result's members, or `reason` and `error`,
 * echoing the envelope id, on the connection the request came on.  Only
 * the first call answers.  The password is wiped either way.
 *
 * Since: 0.42.0
 */
void
lc_clawtilla_verify_return(LcClawtillaVerify *self,
                           JsonObject        *result,
                           const GError      *error);

/**
 * LcClawtillaVerifyFunc:
 * @channel: the channel the request arrived on
 * @verify: (transfer none): the request; answer it with
 *   lc_clawtilla_verify_return(), now or -- holding a reference -- later
 * @user_data: the data given with the function
 *
 * Handles one `matrix.verify`.  Must not block.
 *
 * Since: 0.42.0
 */
typedef void (*LcClawtillaVerifyFunc)(LcClawtillaChannel *channel,
                                      LcClawtillaVerify  *verify,
                                      gpointer            user_data);

/**
 * lc_clawtilla_channel_set_verify_func:
 * @self: an #LcClawtillaChannel
 * @func: (nullable) (scope notified) (closure user_data) (destroy notify):
 *   what answers `matrix.verify`, or %NULL for none
 * @user_data: data for @func
 * @notify: (nullable): frees @user_data when @func is replaced or the
 *   channel is finalized
 *
 * Installs what answers `matrix.verify`.  With a function set the
 * `control.hello` lists the "matrix_verify" feature; without one every
 * request is answered `unsupported`.  Set it before connecting.
 *
 * Since: 0.42.0
 */
void
lc_clawtilla_channel_set_verify_func(LcClawtillaChannel    *self,
                                     LcClawtillaVerifyFunc  func,
                                     gpointer               user_data,
                                     GDestroyNotify         notify);

/**
 * lc_clawtilla_channel_set_matrix_tools:
 * @self: an #LcClawtillaChannel
 * @tools: (nullable): the Matrix channel that answers `matrix.tool`, or
 *   %NULL for none
 *
 * Installs what answers `matrix.tool` (VENTURE #735), held weakly.
 * With one set the `control.hello` lists the "matrix_tools" feature;
 * without one every request is answered `unsupported`.  Each request is
 * answered with one `matrix.tool_result` echoing its envelope id, on the
 * connection it came on (docs/bridge.org, "Matrix tools").  Set it
 * before connecting.
 *
 * Since: 0.44.0
 */
void
lc_clawtilla_channel_set_matrix_tools(LcClawtillaChannel *self,
                                      LcMatrixTools      *tools);

/**
 * lc_clawtilla_channel_set_call_carrier:
 * @self: an #LcClawtillaChannel
 * @carrier: (nullable): the channel the agent can be called through, or
 *   %NULL for none
 *
 * Installs what carries calls (VENTURE #1050), held weakly.  With one set
 * the `control.hello` lists the "calls" feature, its rings and states go to
 * the daemon as `call.ring` and `call.state`, and the daemon's `call.join`,
 * `call.place`, `call.refuse` and `call.leave` go to it (docs/bridge.org,
 * "Calls").  Set it before connecting.
 *
 * Since: 0.50.0
 */
void
lc_clawtilla_channel_set_call_carrier(LcClawtillaChannel *self,
                                      LcCallCarrier      *carrier);

/**
 * lc_clawtilla_channel_send_verification:
 * @self: an #LcClawtillaChannel
 * @verification: a flow's snapshot
 *
 * Tells the daemon a verification opened, moved on or ended, as a
 * `matrix.verification` frame (lc_verification_to_json()).  The last
 * snapshot of every open flow is kept and sent again after each
 * `control.hello`, so a restarted daemon still shows it; an ended flow is
 * forgotten once sent.
 *
 * Since: 0.42.0
 */
void
lc_clawtilla_channel_send_verification(LcClawtillaChannel *self,
                                       LcVerification     *verification);

G_END_DECLS
