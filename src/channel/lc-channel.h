/*
 * lc-channel.h - Interface for messaging channels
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
#include <gio/gio.h>

G_BEGIN_DECLS

#define LC_TYPE_CHANNEL (lc_channel_get_type())
G_DECLARE_INTERFACE(LcChannel, lc_channel, LC, CHANNEL, GObject)

/**
 * LcChannelInterface:
 * @parent_iface: the parent interface
 * @get_id: returns the unique channel identifier
 * @get_display_name: returns the human-readable channel name
 * @is_connected: checks whether the channel is currently connected
 * @connect_async: initiates an asynchronous connection
 * @connect_finish: completes the asynchronous connection
 * @disconnect_async: initiates an asynchronous disconnection
 * @disconnect_finish: completes the asynchronous disconnection
 * @send_message_async: initiates an asynchronous message send
 * @send_message_finish: completes the asynchronous message send
 * @set_typing: sends a typing indicator (optional, may be %NULL)
 * @send_step: reports one step of the running turn (optional, may be
 *   %NULL).  Best-effort telemetry rather than a message: a channel
 *   that does not implement it simply says nothing, which is the right
 *   answer for every channel whose far end would have to render a step
 *   as a post somebody then has to read past.
 * @send_steered: reports what became of a message that asked to steer
 *   a running turn (optional, may be %NULL; Since 0.30.0).  Best-effort
 *   like @send_step: a channel whose far end cannot ask to steer has
 *   nobody to tell.
 * @get_capabilities: returns the #LcChannelCapability flags declaring
 *   what optional features this channel supports (optional, defaults
 *   to %LC_CHANNEL_CAPABILITY_NONE)
 *
 * The virtual table for the #LcChannel interface. Implementations must
 * provide all required methods. The @set_typing and @get_capabilities
 * vfuncs are optional -- channels that do not override them get
 * sensible defaults.
 *
 * The interface also defines the following signals:
 *
 * - "message-received": emitted when a message arrives, with an
 *   #LcInboundMessage parameter.
 * - "connection-changed": emitted when the connection state changes,
 *   with a #gboolean parameter indicating the new connected state.
 * - "error": emitted when an error occurs, with a #GError parameter.
 * - "reaction-received" (Since 0.32.0): emitted when someone puts a
 *   reaction on a message or takes one back, with an
 *   #LcInboundReaction parameter.  Only channels that declare
 *   %LC_CHANNEL_CAPABILITY_REACTIONS emit it.
 */
struct _LcChannelInterface {
    GTypeInterface parent_iface;

    const gchar *  (*get_id)              (LcChannel *self);
    const gchar *  (*get_display_name)    (LcChannel *self);
    gboolean       (*is_connected)        (LcChannel *self);

    void           (*connect_async)       (LcChannel          *self,
                                           GCancellable       *cancellable,
                                           GAsyncReadyCallback cb,
                                           gpointer            data);
    gboolean       (*connect_finish)      (LcChannel    *self,
                                           GAsyncResult *res,
                                           GError      **err);

    void           (*disconnect_async)    (LcChannel          *self,
                                           GCancellable       *cancellable,
                                           GAsyncReadyCallback cb,
                                           gpointer            data);
    gboolean       (*disconnect_finish)   (LcChannel    *self,
                                           GAsyncResult *res,
                                           GError      **err);

    void           (*send_message_async)  (LcChannel          *self,
                                           LcOutboundMessage  *msg,
                                           GCancellable       *cancellable,
                                           GAsyncReadyCallback cb,
                                           gpointer            data);
    gboolean       (*send_message_finish) (LcChannel    *self,
                                           GAsyncResult *res,
                                           GError      **err);

    void           (*set_typing)          (LcChannel   *self,
                                           const gchar *room_id,
                                           gboolean     typing);

    LcChannelCapability (*get_capabilities) (LcChannel *self);

    void           (*send_step)           (LcChannel      *self,
                                           const gchar    *room_id,
                                           const LcTurnStep *step);

    void           (*send_steered)        (LcChannel   *self,
                                           const gchar *room_id,
                                           const gchar *message_id,
                                           const gchar *outcome,
                                           const gchar *reason,
                                           gboolean     asked);

    void           (*send_reaction)       (LcChannel   *self,
                                           const gchar *room_id,
                                           const gchar *message_id,
                                           const gchar *key,
                                           gboolean     add);

    void           (*send_reply_delta)    (LcChannel          *self,
                                           const gchar        *room_id,
                                           const gchar        *message_id,
                                           const LcReplyDelta *delta);

    /*< private >*/
    gpointer _reserved[2];
};

/**
 * lc_channel_get_id:
 * @self: an object implementing #LcChannel
 *
 * Returns the unique identifier for this channel (e.g. "matrix",
 * "local", "irc").
 *
 * Returns: (transfer none): the channel identifier
 */
const gchar * lc_channel_get_id(LcChannel *self);

/**
 * lc_channel_get_display_name:
 * @self: an object implementing #LcChannel
 *
 * Returns a human-readable display name for this channel.
 *
 * Returns: (transfer none): the display name
 */
const gchar * lc_channel_get_display_name(LcChannel *self);

/**
 * lc_channel_is_connected:
 * @self: an object implementing #LcChannel
 *
 * Checks whether the channel is currently connected and ready
 * to send and receive messages.
 *
 * Returns: %TRUE if the channel is connected
 */
gboolean      lc_channel_is_connected(LcChannel *self);

/**
 * lc_channel_connect_async:
 * @self: an object implementing #LcChannel
 * @cancellable: (nullable): a #GCancellable, or %NULL
 * @cb: (scope async) (closure data): the callback to invoke on completion
 * @data: user data for @cb
 *
 * Asynchronously connects the channel to its backing service.
 * Complete the operation with lc_channel_connect_finish().
 */
void          lc_channel_connect_async(LcChannel          *self,
                                       GCancellable       *cancellable,
                                       GAsyncReadyCallback cb,
                                       gpointer            data);

/**
 * lc_channel_connect_finish:
 * @self: an object implementing #LcChannel
 * @res: the #GAsyncResult from the callback
 * @err: (nullable): return location for a #GError, or %NULL
 *
 * Completes an asynchronous connect operation started with
 * lc_channel_connect_async().
 *
 * Returns: %TRUE on success, %FALSE on error
 */
gboolean      lc_channel_connect_finish(LcChannel    *self,
                                        GAsyncResult *res,
                                        GError      **err);

/**
 * lc_channel_disconnect_async:
 * @self: an object implementing #LcChannel
 * @cancellable: (nullable): a #GCancellable, or %NULL
 * @cb: (scope async) (closure data): the callback to invoke on completion
 * @data: user data for @cb
 *
 * Asynchronously disconnects the channel from its backing service.
 * Complete the operation with lc_channel_disconnect_finish().
 */
void          lc_channel_disconnect_async(LcChannel          *self,
                                          GCancellable       *cancellable,
                                          GAsyncReadyCallback cb,
                                          gpointer            data);

/**
 * lc_channel_disconnect_finish:
 * @self: an object implementing #LcChannel
 * @res: the #GAsyncResult from the callback
 * @err: (nullable): return location for a #GError, or %NULL
 *
 * Completes an asynchronous disconnect operation started with
 * lc_channel_disconnect_async().
 *
 * Returns: %TRUE on success, %FALSE on error
 */
gboolean      lc_channel_disconnect_finish(LcChannel    *self,
                                           GAsyncResult *res,
                                           GError      **err);

/**
 * lc_channel_send_message_async:
 * @self: an object implementing #LcChannel
 * @msg: the outbound message to send
 * @cancellable: (nullable): a #GCancellable, or %NULL
 * @cb: (scope async) (closure data): the callback to invoke on completion
 * @data: user data for @cb
 *
 * Asynchronously sends a message through the channel. Complete the
 * operation with lc_channel_send_message_finish().  Every send's outcome
 * is also reported as #LcChannel::message-sent or
 * #LcChannel::message-failed (since 0.45.0), whether or not @cb is set.
 */
void          lc_channel_send_message_async(LcChannel          *self,
                                            LcOutboundMessage  *msg,
                                            GCancellable       *cancellable,
                                            GAsyncReadyCallback cb,
                                            gpointer            data);

/**
 * LcChannelLastPartFunc:
 * @user_data: the data given to lc_channel_send_reply()
 *
 * Called by lc_channel_send_reply() immediately before it sends the
 * message that completes a reply.
 *
 * Since: 0.33.0
 */
typedef void (*LcChannelLastPartFunc)(gpointer user_data);

/**
 * lc_channel_send_reply:
 * @self: an object implementing #LcChannel
 * @reply: the whole reply to a turn
 * @before_last: (nullable) (scope call) (closure user_data): called once,
 *   immediately before the last part is sent, or before @reply when it is
 *   sent whole; the place to stop a typing indicator
 * @user_data: data for @before_last
 *
 * Sends a reply, as one message per segment when it is made of more than
 * one thing the model wrote and the segments still add up to its body,
 * and as the single message @reply otherwise.  Each part carries its
 * position (lc_outbound_message_set_segment_position()); @reply sent
 * whole carries none.  Attachments, mentions and a failed turn's mark
 * ride with the last part.  Fire and forget, like
 * lc_channel_send_message_async() with no callback.
 *
 * Since: 0.33.0
 */
void          lc_channel_send_reply(LcChannel            *self,
                                    LcOutboundMessage    *reply,
                                    LcChannelLastPartFunc before_last,
                                    gpointer              user_data);

/**
 * lc_channel_send_message_finish:
 * @self: an object implementing #LcChannel
 * @res: the #GAsyncResult from the callback
 * @err: (nullable): return location for a #GError, or %NULL
 *
 * Completes an asynchronous send operation started with
 * lc_channel_send_message_async().
 *
 * Returns: %TRUE on success, %FALSE on error
 */
gboolean      lc_channel_send_message_finish(LcChannel    *self,
                                             GAsyncResult *res,
                                             GError      **err);

/**
 * lc_channel_set_typing:
 * @self: an object implementing #LcChannel
 * @room_id: (nullable): the room identifier to set typing state in
 * @typing: %TRUE to indicate the bot is typing, %FALSE to stop
 *
 * Sends a typing indicator to the channel. This is a best-effort,
 * fire-and-forget operation -- failures are logged but not propagated.
 * Channel implementations that do not support typing indicators may
 * leave the vfunc %NULL, in which case this function is a no-op.
 */
/**
 * lc_channel_send_reply_delta:
 * @self: an object implementing #LcChannel
 * @room_id: (nullable): the room the running turn belongs to
 * @message_id: (nullable): the id of the message the turn answers
 * @delta: the piece
 *
 * Reports a piece of the reply the running turn is writing.  A no-op on a
 * channel that does not implement it: only one whose far end asked
 * (lc_inbound_message_set_deltas()) has any use for it.
 *
 * Since: 0.49.0
 */
void          lc_channel_send_reply_delta(LcChannel          *self,
                                          const gchar        *room_id,
                                          const gchar        *message_id,
                                          const LcReplyDelta *delta);

/**
 * lc_channel_send_step:
 * @self: an object implementing #LcChannel
 * @room_id: (nullable): the room the running turn belongs to
 * @step: the step
 *
 * Reports one step of a running turn.  Best-effort; a no-op on a
 * channel that does not implement it.
 */
void          lc_channel_send_step(LcChannel        *self,
                                   const gchar      *room_id,
                                   const LcTurnStep *step);

void          lc_channel_set_typing(LcChannel   *self,
                                    const gchar *room_id,
                                    gboolean     typing);

/**
 * lc_channel_send_steered:
 * @self: an object implementing #LcChannel
 * @room_id: (nullable): the room the message was for
 * @message_id: the sender's id for the message
 *   (lc_inbound_message_get_message_id())
 * @outcome: "delivered", "indeterminate" or "refused" --
 *   ai_steer_result_to_string() of what the turn said
 * @reason: (nullable): why it was refused, when it was
 * @asked: whether the running turn's engine was asked.  %FALSE for a
 *   refusal decided before asking (no turn running, another room's
 *   turn, a backend that cannot steer): such a message was queued the
 *   moment it arrived, in arrival order.  %TRUE for the engine's own
 *   answer, after which a refused message joins the queue's tail.
 *
 * Tells the far end what became of a message that asked to steer a
 * running turn.  "delivered" and "indeterminate" mean the running turn
 * took the words (or may have) and the message will start no turn of
 * its own; "refused" means it was queued as an ordinary message.
 * A no-op on a channel that leaves the vfunc %NULL.
 *
 * Since: 0.30.0
 */
void          lc_channel_send_steered(LcChannel   *self,
                                      const gchar *room_id,
                                      const gchar *message_id,
                                      const gchar *outcome,
                                      const gchar *reason,
                                      gboolean     asked);

/**
 * lc_channel_get_capabilities:
 * @self: an object implementing #LcChannel
 *
 * Returns the set of optional features supported by this channel.
 * Callers can test individual capability bits to decide whether
 * to attempt operations like sending attachments or reactions.
 *
 * Channel implementations that do not override this vfunc return
 * %LC_CHANNEL_CAPABILITY_NONE.
 *
 * Returns: a bitmask of #LcChannelCapability flags
 */
LcChannelCapability lc_channel_get_capabilities(LcChannel *self);

/**
 * lc_channel_react:
 * @self: an object implementing #LcChannel
 * @room_id: (nullable): the room the message is in
 * @message_id: the message to react to, as the channel identifies it
 * @key: the reaction, normally one emoji
 * @add: %TRUE to put the reaction on, %FALSE to take it back
 *
 * Reacts to a message.  On a channel that declares
 * %LC_CHANNEL_CAPABILITY_REACTIONS and implements the send_reaction
 * vfunc the reaction is sent as one (a Matrix m.reaction, a clawtilla
 * chat.reaction frame).  On any other channel -- email, a terminal -- a
 * reaction is *sent as a text message* holding the emoji, so it is never
 * silently dropped; taking a reaction back there does nothing, since a
 * sent message cannot be unsent.
 *
 * Fire-and-forget, like lc_channel_set_typing(): a failure is logged by
 * the channel.
 *
 * Returns: %TRUE when it went as a reaction, %FALSE when it went as
 *   text (or, for a removal, nowhere)
 *
 * Since: 0.32.0
 */
gboolean      lc_channel_react(LcChannel   *self,
                               const gchar *room_id,
                               const gchar *message_id,
                               const gchar *key,
                               gboolean     add);

/**
 * lc_channel_emit_reaction:
 * @self: an object implementing #LcChannel
 * @reaction: the reaction that arrived
 *
 * Emits #LcChannel::reaction-received.  For channel implementations.
 *
 * Since: 0.32.0
 */
void          lc_channel_emit_reaction(LcChannel               *self,
                                       const LcInboundReaction *reaction);

/* The emoji-only rule; documented in lc-reaction.c.  Since: 0.32.0 */
gchar **      lc_reaction_keys_for_reply(LcChannel               *channel,
                                         const LcInboundMessage  *inbound,
                                         const LcOutboundMessage *outbound);

G_END_DECLS
