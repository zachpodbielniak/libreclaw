/*
 * lc-message.h - Inbound and outbound message boxed types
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

#define LC_TYPE_INBOUND_MESSAGE  (lc_inbound_message_get_type())
#define LC_TYPE_OUTBOUND_MESSAGE (lc_outbound_message_get_type())

GType lc_inbound_message_get_type(void) G_GNUC_CONST;
GType lc_outbound_message_get_type(void) G_GNUC_CONST;

/**
 * lc_inbound_message_new:
 * @channel_id: the source channel identifier
 * @sender_id: the sender's unique identifier
 * @sender_name: (nullable): the sender's display name
 * @room_id: (nullable): the room/group identifier
 * @thread_id: (nullable): the thread identifier within a room
 * @body: the message text body
 * @timestamp: unix timestamp of the message, or 0 for current time
 *
 * Creates a new inbound message representing a message received
 * from any channel.
 *
 * Returns: (transfer full): a new #LcInboundMessage
 */
LcInboundMessage *
lc_inbound_message_new(
    const gchar *channel_id,
    const gchar *sender_id,
    const gchar *sender_name,
    const gchar *room_id,
    const gchar *thread_id,
    const gchar *body,
    gint64       timestamp
);

LcInboundMessage * lc_inbound_message_copy(const LcInboundMessage *msg);
void               lc_inbound_message_free(LcInboundMessage *msg);

const gchar * lc_inbound_message_get_channel_id(const LcInboundMessage *msg);
const gchar * lc_inbound_message_get_sender_id(const LcInboundMessage *msg);
const gchar * lc_inbound_message_get_sender_name(const LcInboundMessage *msg);
const gchar * lc_inbound_message_get_room_id(const LcInboundMessage *msg);
const gchar * lc_inbound_message_get_thread_id(const LcInboundMessage *msg);
const gchar * lc_inbound_message_get_body(const LcInboundMessage *msg);
gint64        lc_inbound_message_get_timestamp(const LcInboundMessage *msg);

/**
 * lc_inbound_message_add_attachment:
 * @msg: an #LcInboundMessage
 * @attachment: (transfer none): an #LcAttachment to add (will be copied)
 *
 * Appends a copy of @attachment to the message's attachment list.
 */
void          lc_inbound_message_add_attachment(LcInboundMessage     *msg,
                                                const LcAttachment   *attachment);

/**
 * lc_inbound_message_get_attachments:
 * @msg: an #LcInboundMessage
 *
 * Returns the array of attachments on this message. Each element is
 * an #LcAttachment pointer owned by the message.
 *
 * Returns: (transfer none) (element-type LcAttachment): the attachments
 */
GPtrArray *   lc_inbound_message_get_attachments(const LcInboundMessage *msg);

/**
 * lc_inbound_message_with_body:
 * @msg: the message to derive from
 * @body: the replacement body
 *
 * Returns a copy of @msg carrying @body and everything else intact --
 * attachments, session_peer, the lot.  The body-rewrite stages between
 * a channel and the router (hooks, STT, skills, directive stripping)
 * each rebuilt the message through lc_inbound_message_new() and copied
 * the fields they remembered: three of six dropped the attachments,
 * and none could know about a field added later.  A derived message
 * goes through here so the next field survives every stage without
 * every stage learning about it.
 *
 * The stated reply-context length (where the sender's own text starts)
 * follows the rewrite and never moves forward into quote bytes (VENTURE
 * #711): kept when @body starts with the same head; grown by what was
 * prepended when @body ends with the whole old body; the whole of @body
 * when the old head held a quote and neither holds (nothing in @body is
 * known to be the sender's).  See
 * lc_inbound_message_set_reply_context_length().
 *
 * Returns: (transfer full): a new #LcInboundMessage
 */
LcInboundMessage * lc_inbound_message_with_body(const LcInboundMessage *msg,
                                                const gchar            *body);

/**
 * lc_inbound_message_set_session_peer:
 * @msg: an #LcInboundMessage
 * @session_peer: (nullable): the counterparty whose conversation this
 *   message belongs to, or %NULL for the sender's own
 *
 * Names the conversation a message is part of when that is not the
 * conversation with its sender.  The router then keys the session on
 * @session_peer instead of the sender, so a system notice about a
 * delegation resumes the conversation the delegation lives in rather
 * than opening a fresh session keyed on the system's own name -- which
 * is a context holding nothing but the notice.
 *
 * It affects routing only: the sender is still who the message says it
 * is from, and the transcript keeps that.
 */
void          lc_inbound_message_set_session_peer(LcInboundMessage *msg,
                                                  const gchar      *session_peer);

/**
 * lc_inbound_message_get_session_peer:
 * @msg: an #LcInboundMessage
 *
 * Returns: (transfer none) (nullable): the conversation counterparty
 *   set with lc_inbound_message_set_session_peer(), or %NULL
 */
const gchar * lc_inbound_message_get_session_peer(const LcInboundMessage *msg);

/**
 * lc_inbound_message_set_session_room:
 * @msg: an #LcInboundMessage
 * @session_room: (nullable): the room id the conversation is keyed by, or
 *   %NULL for the message's own room
 *
 * Keeps a conversation in one session when its room was replaced.  A
 * Matrix room upgrade moves the people to a new room id; the channel
 * sets this to the room the conversation started in, and
 * lc_router_resolve_session_key() puts it in the key where the room id
 * would go, so the session that was talking in the old room carries on
 * in the new one.  The room id itself is unchanged: the reply, typing
 * and reactions still go to the room the message came from.
 *
 * It affects routing only, like session_peer.  Set by a channel from
 * state the homeserver vouches for (an m.room.tombstone), never from
 * anything a sender typed -- with one bounded exception: under
 * `channels.matrix.thread_sessions` (Since 0.44.0) the matrix-glib
 * channel appends a thread's root, `ROOM/$ROOT`, to the room it would
 * otherwise set.  The sender chooses the thread, but the room part is
 * still the channel's own, so a sender can reach only a session in a
 * room the message came from.
 *
 * Since: 0.43.0
 */
void          lc_inbound_message_set_session_room(LcInboundMessage *msg,
                                                  const gchar      *session_room);

/**
 * lc_inbound_message_get_session_room:
 * @msg: an #LcInboundMessage
 *
 * Returns: (transfer none) (nullable): the room set with
 *   lc_inbound_message_set_session_room(), or %NULL
 *
 * Since: 0.43.0
 */
const gchar * lc_inbound_message_get_session_room(const LcInboundMessage *msg);

/**
 * lc_inbound_message_set_thread_root:
 * @msg: an #LcInboundMessage
 * @thread_root: (nullable): the event id of the thread's root, or %NULL
 *   for a message that is not in a thread
 *
 * Records the thread a message was written in, separately from the
 * thread id (the event a reply is anchored to).  A Matrix event whose
 * `m.relates_to` has `rel_type: m.thread` names its thread's root in
 * `m.relates_to.event_id`; the matrix-glib channel sets it here, and
 * answers a message that has one inside the same thread.
 *
 * It does not affect routing: a thread shares its room's session unless
 * the channel is configured otherwise (`channels.matrix.thread_sessions`,
 * which keys the session on the thread through
 * lc_inbound_message_set_session_room()).
 *
 * Since: 0.44.0
 */
void          lc_inbound_message_set_thread_root(LcInboundMessage *msg,
                                                 const gchar      *thread_root);

/**
 * lc_inbound_message_get_thread_root:
 * @msg: an #LcInboundMessage
 *
 * Returns: (transfer none) (nullable): the root set with
 *   lc_inbound_message_set_thread_root(), or %NULL
 *
 * Since: 0.44.0
 */
const gchar * lc_inbound_message_get_thread_root(const LcInboundMessage *msg);

/**
 * lc_inbound_message_set_session_key:
 * @msg: an #LcInboundMessage
 * @session_key: (nullable): the session this message belongs to, in
 *   lc_session_key_parse() form (`channel:room:sender`), or %NULL to let
 *   the router derive one
 *
 * Names the session outright.  lc_router_resolve_session_key() returns
 * it verbatim, before any routing mode is consulted -- agent mode
 * included -- so one agent can hold any number of separate
 * conversations a daemon keeps apart (clawtilla's session rooms).
 *
 * Only the clawtilla channel's own messages may carry one: the router
 * ignores it, with a warning naming the channel, on a message from any
 * other channel, so a Matrix user cannot choose a session.  A key that
 * does not parse is likewise warned about and ignored.
 *
 * Like session_peer it affects routing only.
 *
 * Since: 0.30.18
 */
void          lc_inbound_message_set_session_key(LcInboundMessage *msg,
                                                 const gchar      *session_key);

/**
 * lc_inbound_message_get_session_key:
 * @msg: an #LcInboundMessage
 *
 * Returns: (transfer none) (nullable): the key set with
 *   lc_inbound_message_set_session_key(), or %NULL
 *
 * Since: 0.30.18
 */
const gchar * lc_inbound_message_get_session_key(const LcInboundMessage *msg);

/**
 * lc_inbound_message_set_model:
 * @msg: an #LcInboundMessage
 * @model: (nullable): the model the turn this message starts runs on, or
 *   %NULL (or "") for the session's own
 *
 * A model for one turn: applied by the session when the turn for this
 * message is taken off its queue, and put back when that turn ends --
 * unless something else changed the model in the meantime, in which
 * case that change stands.  Applied at the drain rather than when the
 * message arrives, because a session queues messages and runs one turn
 * per message: a model set on arrival describes whichever turn runs
 * next, which for a busy session is somebody else's.
 *
 * A model name, not a provider: it is handed to the session's current
 * CLI client as it is.  The caller checks that the provider can run it.
 *
 * Since: 0.28.0
 */
void          lc_inbound_message_set_model(LcInboundMessage *msg,
                                           const gchar      *model);

/**
 * lc_inbound_message_get_model:
 * @msg: an #LcInboundMessage
 *
 * Returns: (transfer none) (nullable): the per-turn model set with
 *   lc_inbound_message_set_model(), or %NULL
 *
 * Since: 0.28.0
 */
const gchar * lc_inbound_message_get_model(const LcInboundMessage *msg);

/**
 * lc_inbound_message_set_overrides_allowed:
 * @msg: an #LcInboundMessage
 * @allowed: whether a `$OVERRIDE(...)` directive in the body is honoured
 *
 * Whether the body may carry a `$OVERRIDE(...)` directive.  Allowed by
 * default, so every channel behaves as before; a channel that relays
 * text written by somebody other than the person it is acting for --
 * clawtilla delivering one agent's message to another -- refuses it,
 * since otherwise the relayed text chooses the recipient's model.  A
 * refused directive is left in the body as text and has no effect.
 *
 * Since: 0.28.0
 */
void          lc_inbound_message_set_overrides_allowed(LcInboundMessage *msg,
                                                       gboolean          allowed);

/**
 * lc_inbound_message_get_overrides_allowed:
 * @msg: an #LcInboundMessage
 *
 * Returns: whether a `$OVERRIDE(...)` directive in the body is honoured
 *
 * Since: 0.28.0
 */
gboolean      lc_inbound_message_get_overrides_allowed(const LcInboundMessage *msg);

/**
 * lc_inbound_message_set_message_id:
 * @msg: an #LcInboundMessage
 * @message_id: (nullable): the sender's own id for this message
 *
 * The id the channel's far end gave the message, so anything libreclaw
 * reports about it later -- that it was steered into a running turn,
 * for one -- names the message the sender knows.  Unset for channels
 * that have no such id.
 *
 * Since: 0.30.0
 */
void          lc_inbound_message_set_message_id(LcInboundMessage *msg,
                                                const gchar      *message_id);

/**
 * lc_inbound_message_get_message_id:
 * @msg: an #LcInboundMessage
 *
 * Returns: (transfer none) (nullable): the id set with
 *   lc_inbound_message_set_message_id(), or %NULL
 *
 * Since: 0.30.0
 */
const gchar * lc_inbound_message_get_message_id(const LcInboundMessage *msg);

/**
 * lc_inbound_message_set_deltas:
 * @msg: an #LcInboundMessage
 * @deltas: whether to report the reply as it is written
 *
 * Asks for #LcSession::reply-delta during the turn this message starts,
 * whatever the session's steps setting is.  The turn is then streamed, and
 * Claude Code sends its words a few at a time instead of a message at a
 * time.  A backend that cannot stream sends none, and its reply arrives
 * whole as always.
 *
 * Since: 0.49.0
 */
void          lc_inbound_message_set_deltas(LcInboundMessage *msg,
                                            gboolean          deltas);

/**
 * lc_inbound_message_get_deltas:
 * @msg: an #LcInboundMessage
 *
 * Returns: whether the reply is to be reported as it is written
 *
 * Since: 0.49.0
 */
gboolean      lc_inbound_message_get_deltas(const LcInboundMessage *msg);

/**
 * lc_inbound_message_set_reply_parts:
 * @msg: an #LcInboundMessage
 * @parts: when the channel sends the parts of the reply
 *
 * The turn this message starts sends its parts this way.  Set when the
 * message is handed to the session, from the channel's `reply_parts`,
 * so a later message cannot change the turn that is already queued.
 * %LC_REPLY_PARTS_END is what every turn did before this existed.
 *
 * Since: 0.53.0
 */
void          lc_inbound_message_set_reply_parts(LcInboundMessage *msg,
                                                 LcReplyParts      parts);

/**
 * lc_inbound_message_get_reply_parts:
 * @msg: an #LcInboundMessage
 *
 * Returns: the value set with lc_inbound_message_set_reply_parts(), or
 *   %LC_REPLY_PARTS_END
 *
 * Since: 0.53.0
 */
LcReplyParts  lc_inbound_message_get_reply_parts(const LcInboundMessage *msg);

/**
 * lc_inbound_message_set_keep_process:
 * @msg: an #LcInboundMessage
 * @keep: whether another message is expected soon
 *
 * Asks for the CLI's process to be kept for the session's next turn, which
 * then starts without the wait for a new one: a voice call's turns follow
 * each other closely.  Honoured by a streamed turn on Claude Code
 * (#AiClaudeCodeClient:keep-process) and ignored by every other backend.
 * The next turn whose message does not ask ends the process.
 *
 * Since: 0.49.0
 */
void          lc_inbound_message_set_keep_process(LcInboundMessage *msg,
                                                  gboolean          keep);

/**
 * lc_inbound_message_get_keep_process:
 * @msg: an #LcInboundMessage
 *
 * Returns: whether the CLI's process is to be kept for the next turn
 *
 * Since: 0.49.0
 */
gboolean      lc_inbound_message_get_keep_process(const LcInboundMessage *msg);

/**
 * lc_inbound_message_set_effort:
 * @msg: an #LcInboundMessage
 * @effort: (nullable): a reasoning effort, or %NULL
 *
 * The reasoning effort of the turn this message starts, and only of that
 * one.  It goes over the room's and the configuration's; a
 * `$OVERRIDE(effort=...)` in the body goes over it.
 *
 * Since: 0.49.0
 */
void          lc_inbound_message_set_effort(LcInboundMessage *msg,
                                            const gchar      *effort);

/**
 * lc_inbound_message_get_effort:
 * @msg: an #LcInboundMessage
 *
 * Returns: (transfer none) (nullable): the effort set with
 *   lc_inbound_message_set_effort(), or %NULL
 *
 * Since: 0.49.0
 */
const gchar * lc_inbound_message_get_effort(const LcInboundMessage *msg);

/**
 * lc_inbound_message_set_steer:
 * @msg: an #LcInboundMessage
 * @steer: whether the sender asked for the message to steer
 *
 * Asks for the message to be handed to the turn its session is already
 * running, at the next point the engine accepts input, instead of
 * waiting in the queue to become a turn of its own.  Only a request:
 * the session steers when a turn is running on a client that can take
 * it, and queues the message as before otherwise.  See
 * lc_session_process_message_async().
 *
 * Since: 0.30.0
 */
void          lc_inbound_message_set_steer(LcInboundMessage *msg,
                                           gboolean          steer);

/**
 * lc_inbound_message_get_steer:
 * @msg: an #LcInboundMessage
 *
 * Returns: whether the message asked to steer a running turn
 *
 * Since: 0.30.0
 */
gboolean      lc_inbound_message_get_steer(const LcInboundMessage *msg);

/**
 * lc_inbound_message_set_reactions:
 * @msg: an #LcInboundMessage
 * @reactions: whether the reply to this message may be a reaction
 *
 * Marks a message whose answer may be a reaction rather than a message:
 * it came from a person, on a channel that shows reactions (and has
 * them switched on), and carries a message id a reaction can point at.
 * #LcApp sets it for channels that declare
 * %LC_CHANNEL_CAPABILITY_REACTIONS; the clawtilla channel takes it from
 * the daemon, which knows whether the conversation is with a person.
 *
 * A marked turn is sent %LC_REACTION_TURN_SUFFIX as its turn suffix, and
 * an emoji-only reply to it is posted as a reaction (see
 * lc_channel_react()).
 *
 * Since: 0.32.0
 */
void          lc_inbound_message_set_reactions(LcInboundMessage *msg,
                                               gboolean          reactions);

/**
 * lc_inbound_message_get_reactions:
 * @msg: an #LcInboundMessage
 *
 * Returns: %TRUE when the reply to @msg may be a reaction
 *
 * Since: 0.32.0
 */
gboolean      lc_inbound_message_get_reactions(const LcInboundMessage *msg);

/**
 * lc_inbound_message_set_relayed:
 * @msg: an #LcInboundMessage
 * @relayed: whether the clawtilla link delivered it for another channel
 *
 * Marks a message that runs in a channel's conversation though nobody
 * wrote it there: the daemon put it in (see `inject_channels`).  The turn
 * it starts is the daemon's, and not one a person on that channel started.
 *
 * Since: 0.51.0
 */
void          lc_inbound_message_set_relayed(LcInboundMessage *msg,
                                             gboolean          relayed);

/**
 * lc_inbound_message_get_relayed:
 * @msg: an #LcInboundMessage
 *
 * Returns: %TRUE when the clawtilla link delivered @msg for another channel
 *
 * Since: 0.51.0
 */
gboolean      lc_inbound_message_get_relayed(const LcInboundMessage *msg);

/**
 * lc_inbound_message_set_task:
 * @msg: an #LcInboundMessage
 * @task_id: (nullable): the id of the task this message is a turn of
 * @cgroup_dir: (nullable): the cgroup v2 directory the task's CLI runs in
 *
 * Marks @msg as a turn of the sender's task @task_id.  The session puts
 * the id in the CLI's environment as `CLAWTILLA_TASK_ID`, and starts the
 * CLI in @cgroup_dir when there is one, so whatever the CLI starts stays
 * in the task's cgroup and the sender can end it all when the task ends
 * (see ai_cli_client_set_cgroup()).  A turn of a message with no task
 * has neither.  @cgroup_dir without @task_id is ignored.
 *
 * Applied when the turn is taken off the session's queue, for the reason
 * lc_inbound_message_set_model() is.
 *
 * Since: 0.32.3
 */
void          lc_inbound_message_set_task(LcInboundMessage *msg,
                                          const gchar      *task_id,
                                          const gchar      *cgroup_dir);

/**
 * lc_inbound_message_get_task_id:
 * @msg: an #LcInboundMessage
 *
 * Returns: (transfer none) (nullable): the task id set with
 *   lc_inbound_message_set_task(), or %NULL
 *
 * Since: 0.32.3
 */
const gchar * lc_inbound_message_get_task_id(const LcInboundMessage *msg);

/**
 * LC_TASK_CGROUP_ENDED_XATTR:
 *
 * The extended attribute a daemon sets on a task's cgroup directory
 * before it ends the cgroup.  A turn whose cgroup carries it, or whose
 * cgroup is gone, belongs to a task that has ended: it does not run,
 * and one that was running when the cgroup ended fails with
 * %LC_ERROR_TASK_ENDED rather than as a failed turn.
 *
 * Since: 0.32.3
 */
#define LC_TASK_CGROUP_ENDED_XATTR "user.clawtilla.ended"

/**
 * lc_inbound_message_get_task_cgroup:
 * @msg: an #LcInboundMessage
 *
 * Returns: (transfer none) (nullable): the task's cgroup directory set
 *   with lc_inbound_message_set_task(), or %NULL
 *
 * Since: 0.32.3
 */
const gchar * lc_inbound_message_get_task_cgroup(const LcInboundMessage *msg);

/**
 * lc_inbound_message_set_session_dir:
 * @msg: an #LcInboundMessage
 * @session_dir: (nullable): the directory the daemon made for this
 *   message's room alone, or %NULL (or "") for none
 *
 * The room's own directory, which the turn this message starts exports
 * to its CLI as `CLAWT_SESSION_DIR`.  clawtilla makes one per room so
 * that two sessions of one agent running at once -- a trigger's room
 * and a task's, say -- do not build in each other's trees (its VENTURE
 * #213).  Set per message, and applied when the turn is taken off the
 * queue, for the reason the room id is: under routing mode `agent` one
 * session serves every room.
 *
 * Since: 0.34.0
 */
void lc_inbound_message_set_session_dir(LcInboundMessage *msg,
                                        const gchar      *session_dir);

/**
 * lc_inbound_message_get_session_dir:
 * @msg: an #LcInboundMessage
 *
 * Returns: (transfer none) (nullable): the directory set with
 *   lc_inbound_message_set_session_dir(), or %NULL
 *
 * Since: 0.34.0
 */
const gchar * lc_inbound_message_get_session_dir(const LcInboundMessage *msg);

/**
 * lc_inbound_message_set_restored:
 * @msg: an #LcInboundMessage
 * @restored: whether this message was rebuilt from the tracker
 *
 * A message taken back off the tracker after a restart.  Its task
 * cgroup and session directory were stored, and the turn's worker
 * checks them before the CLI is started.  A message the daemon just
 * handed in is not restored, and those paths are used as the daemon
 * sent them.
 *
 * Since: 0.53.0
 */
void lc_inbound_message_set_restored(LcInboundMessage *msg,
                                     gboolean          restored);

/**
 * lc_inbound_message_get_restored:
 * @msg: an #LcInboundMessage
 *
 * Returns: whether lc_inbound_message_set_restored() marked @msg
 *
 * Since: 0.53.0
 */
gboolean lc_inbound_message_get_restored(const LcInboundMessage *msg);

/**
 * lc_inbound_message_set_sender_trusted:
 * @msg: an #LcInboundMessage
 * @trusted: whether the channel vouches that the sender is who the
 *   sender id says
 *
 * Whether the sender id may be believed for authority: the
 * `*_command_allowed_users` lists, the guardian whitelist, config and
 * plugin commands, `$OVERRIDE(...)` directives.  Trusted by
 * default, so every channel behaves as before; a channel that can tell
 * an authenticated sender from a claimed one clears it for the latter.
 * The matrix-glib channel clears it for a message in an encrypted room
 * that did not come from a verified device (accepted only under
 * `channels.matrix.encryption_accept: unverified`): there the sender is
 * whatever the homeserver says, and the homeserver must not grant
 * authority.  An untrusted message is still answered; it never passes a
 * permission check.
 *
 * Since: 0.41.0
 */
void          lc_inbound_message_set_sender_trusted(LcInboundMessage *msg,
                                                    gboolean          trusted);

/**
 * lc_inbound_message_get_sender_trusted:
 * @msg: an #LcInboundMessage
 *
 * Returns: whether the sender id may be believed for authority; see
 *   lc_inbound_message_set_sender_trusted()
 *
 * Since: 0.41.0
 */
gboolean      lc_inbound_message_get_sender_trusted(const LcInboundMessage *msg);

/**
 * lc_inbound_message_set_reply_context_length:
 * @msg: an #LcInboundMessage
 * @length: how many bytes at the head of the body are the channel's
 *   reply quote ("[reply to NAME: TEXT]\n\n"), 0 for none; at most the
 *   body's length
 *
 * States where the quote a channel put in front of a reply ends, so
 * nothing has to search the body for it (VENTURE #707).  The quoted text
 * is somebody else's words: found by content, a quoted "]\n\n!restart"
 * would end the quote early and turn the rest into a command from the
 * person who replied.  A channel that builds such a prefix must call
 * this -- with 0 when it built none -- and lc_app_skip_reply_context_of()
 * then never parses the body.  Copies keep it.  After
 * lc_inbound_message_with_body() it is the length of everything in front
 * of the sender's own text -- the quote plus whatever a hook, a skill or
 * the guardian prepended -- and a rewrite that hides where that text is
 * makes it the whole body, never 0 (VENTURE #711).
 *
 * Since: 0.43.0
 */
void          lc_inbound_message_set_reply_context_length(
    LcInboundMessage *msg,
    gsize             length
);

/**
 * lc_inbound_message_get_reply_context_length:
 * @msg: an #LcInboundMessage
 *
 * Returns: the length set with
 *   lc_inbound_message_set_reply_context_length(), or -1 when the
 *   channel stated none
 *
 * Since: 0.43.0
 */
gssize        lc_inbound_message_get_reply_context_length(
    const LcInboundMessage *msg
);

/**
 * lc_reply_context_format:
 * @name: (nullable): who wrote the quoted message, as shown
 * @body: the quoted text, already cut to the channel's limit
 * @truncated: whether @body was cut (adds "...")
 *
 * The reply quote "[reply to NAME: BODY]\n\n" both Matrix channels put
 * in front of a reply.  Inside NAME and BODY, '[' and ']' become '(' and
 * ')' and every line break a space, so the quote can never look as if it
 * ended early -- a second line of defence behind
 * lc_inbound_message_set_reply_context_length(), which is what says
 * where it ends.  Invalid UTF-8 is repaired.
 *
 * Returns: (transfer full): the prefix
 *
 * Since: 0.43.0
 */
gchar *       lc_reply_context_format(
    const gchar *name,
    const gchar *body,
    gboolean     truncated
);

/**
 * lc_outbound_message_new:
 * @channel_id: the target channel identifier
 * @target_room: (nullable): the target room identifier
 * @target_user: (nullable): the target user identifier
 * @body: the plain text message body
 * @html_body: (nullable): optional HTML-formatted body
 * @thread_id: (nullable): the thread to reply in
 *
 * Creates a new outbound message for sending through a channel.
 *
 * Returns: (transfer full): a new #LcOutboundMessage
 */
LcOutboundMessage *
lc_outbound_message_new(
    const gchar *channel_id,
    const gchar *target_room,
    const gchar *target_user,
    const gchar *body,
    const gchar *html_body,
    const gchar *thread_id
);

LcOutboundMessage * lc_outbound_message_copy(const LcOutboundMessage *msg);
void                lc_outbound_message_free(LcOutboundMessage *msg);

const gchar * lc_outbound_message_get_channel_id(const LcOutboundMessage *msg);
const gchar * lc_outbound_message_get_target_room(const LcOutboundMessage *msg);
const gchar * lc_outbound_message_get_target_user(const LcOutboundMessage *msg);
const gchar * lc_outbound_message_get_body(const LcOutboundMessage *msg);
const gchar * lc_outbound_message_get_html_body(const LcOutboundMessage *msg);
const gchar * lc_outbound_message_get_thread_id(const LcOutboundMessage *msg);

/**
 * lc_outbound_message_set_failure:
 * @msg: an #LcOutboundMessage
 * @failure: (nullable): why the turn failed; %NULL for none
 *
 * Marks the reply as the account of a failed turn rather than an answer:
 * the CLI ended the turn with an error (Claude Code's `"is_error": true`,
 * an expired login, a rate limit), or processing failed.  The text is
 * still delivered; a channel that can say so (the clawtilla bridge's
 * `failed` and `failure` members) does, so a task is not settled as
 * done on it.
 *
 * Only the first line of @failure is kept, at most 300 characters, cut
 * on a UTF-8 character boundary (since 0.33.0): an error message can
 * carry a CLI's stderr after its first line, and a reason is a label,
 * not the account.  Pass the whole error; the cut is made here.
 *
 * Since: 0.32.1
 */
void          lc_outbound_message_set_failure(LcOutboundMessage *msg,
                                              const gchar       *failure);

/**
 * lc_outbound_message_get_failure:
 * @msg: an #LcOutboundMessage
 *
 * Returns: (nullable): why the turn failed, or %NULL for an ordinary reply
 *
 * Since: 0.32.1
 */
const gchar * lc_outbound_message_get_failure(const LcOutboundMessage *msg);

void          lc_outbound_message_add_mention(LcOutboundMessage *msg, const gchar *user_id);
/**
 * lc_outbound_message_get_mentions:
 * @msg: the instance to query
 *
 * Returns: (transfer none) (element-type utf8): the borrowed value; valid while the instance is unchanged
 */
GPtrArray *   lc_outbound_message_get_mentions(const LcOutboundMessage *msg);

/**
 * lc_outbound_message_add_attachment:
 * @msg: an #LcOutboundMessage
 * @attachment: (transfer none): an #LcAttachment to add (will be copied)
 *
 * Appends a copy of @attachment to the message's attachment list.
 */
void          lc_outbound_message_add_attachment(LcOutboundMessage    *msg,
                                                 const LcAttachment   *attachment);

/**
 * lc_outbound_message_get_attachments:
 * @msg: an #LcOutboundMessage
 *
 * Returns the array of attachments on this message. Each element is
 * an #LcAttachment pointer owned by the message.
 *
 * Returns: (transfer none) (element-type LcAttachment): the attachments
 */
GPtrArray *   lc_outbound_message_get_attachments(const LcOutboundMessage *msg);

/**
 * lc_outbound_message_add_segment:
 * @msg: an #LcOutboundMessage
 * @body: one part of the reply, as plain text
 * @html_body: (nullable): that part rendered
 *
 * Records that this reply is made of more than one thing the model
 * wrote.
 *
 * An AI turn can carry text, then tool calls, then more text, and those
 * two stretches of text are two replies rather than one paragraph.  The
 * message's own @body stays the whole thing joined, so everything that
 * reads it is unchanged; a channel, where a reply *is* a message, sends
 * one per segment instead.
 *
 * A message with no segments is the ordinary case and behaves exactly
 * as it always has.
 */
void          lc_outbound_message_add_segment(LcOutboundMessage *msg,
                                              const gchar       *body,
                                              const gchar       *html_body);

/**
 * lc_outbound_message_get_segments:
 * @msg: an #LcOutboundMessage
 *
 * Returns: (transfer none) (nullable) (element-type utf8): the parts, or
 *   %NULL when this reply is a single one
 */
GPtrArray *   lc_outbound_message_get_segments(const LcOutboundMessage *msg);

/**
 * lc_outbound_message_get_segment_html:
 * @msg: an #LcOutboundMessage
 * @index: which segment
 *
 * Returns: (transfer none) (nullable): that segment's rendered form, or
 *   %NULL when it has none
 */
const gchar * lc_outbound_message_get_segment_html(
                  const LcOutboundMessage *msg,
                  guint                    index);

/**
 * lc_outbound_message_set_body:
 * @msg: an #LcOutboundMessage
 * @body: the plain text that is sent
 * @html_body: (nullable): that text rendered, or %NULL
 *
 * Replaces the body.  The segments are left as they are: a caller that
 * has just cut the body down to one part clears them with
 * lc_outbound_message_clear_segments().
 *
 * Since: 0.53.0
 */
void          lc_outbound_message_set_body(LcOutboundMessage *msg,
                                           const gchar       *body,
                                           const gchar       *html_body);

/**
 * lc_outbound_message_clear_segments:
 * @msg: an #LcOutboundMessage
 *
 * Forgets the parts, so the message is sent as one.  The body is not
 * changed.
 *
 * Since: 0.53.0
 */
void          lc_outbound_message_clear_segments(LcOutboundMessage *msg);

/**
 * lc_outbound_message_set_run_parts:
 * @msg: an #LcOutboundMessage
 * @run_parts: whether the segments are the last live run's parts
 *
 * Set only by the session, when it installed those parts itself.  A
 * caller that sends the reply drops that many leading segments, by
 * count.  Clearing the segments clears this too.
 *
 * Since: 0.53.0
 */
void          lc_outbound_message_set_run_parts(LcOutboundMessage *msg,
                                                gboolean           run_parts);

/**
 * lc_outbound_message_get_run_parts:
 * @msg: an #LcOutboundMessage
 *
 * Returns: whether the segments are the last live run's parts
 *
 * Since: 0.53.0
 */
gboolean      lc_outbound_message_get_run_parts(const LcOutboundMessage *msg);

/**
 * lc_outbound_message_set_segment_position:
 * @msg: an #LcOutboundMessage
 * @segment: which part of the reply this message is, counting from 1;
 *   0 when it is the whole reply
 * @segments: how many parts the reply is sent in; 0 when it is the whole
 *   reply
 *
 * Marks the message as one part of a reply sent in several, so a channel
 * that can say so (the clawtilla bridge's `segment` and `segments`
 * members) tells the far end which part ends the turn.  Set by
 * lc_channel_send_reply().  An early part leaves both at 0: the total
 * is not known yet.
 *
 * Since: 0.33.0
 */
void          lc_outbound_message_set_segment_position(
                  LcOutboundMessage *msg,
                  guint              segment,
                  guint              segments);

/**
 * lc_outbound_message_get_segment_index:
 * @msg: an #LcOutboundMessage
 *
 * Returns: which part of the reply this is, counting from 1, or 0 when
 *   the message is the whole reply
 *
 * Since: 0.33.0
 */
guint         lc_outbound_message_get_segment_index(
                  const LcOutboundMessage *msg);

/**
 * lc_outbound_message_get_segment_count:
 * @msg: an #LcOutboundMessage
 *
 * Returns: how many parts the reply is sent in, or 0 when the message is
 *   the whole reply
 *
 * Since: 0.33.0
 */
guint         lc_outbound_message_get_segment_count(
                  const LcOutboundMessage *msg);

/**
 * lc_outbound_message_mark_tts_failed:
 * @msg: an #LcOutboundMessage
 * @reason: (nullable): short human-readable cause (e.g. "timed out"),
 *          or %NULL to omit the cause.
 *
 * Appends a visible notice ("⚠️ TTS generation failed[: REASON]") to the
 * message's plain body so the user knows audio synthesis was dropped and
 * that the text is the entire response.  When the message also carries
 * an HTML body, an equivalent inline notice is appended there.  Other
 * fields (mentions, attachments, target) are untouched.  Safe to call
 * with @reason == %NULL.
 */
void          lc_outbound_message_mark_tts_failed(LcOutboundMessage *msg,
                                                  const gchar       *reason);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LcInboundMessage, lc_inbound_message_free)
G_DEFINE_AUTOPTR_CLEANUP_FUNC(LcOutboundMessage, lc_outbound_message_free)

G_END_DECLS
