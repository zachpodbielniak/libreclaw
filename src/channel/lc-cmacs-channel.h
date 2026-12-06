/*
 * lc-cmacs-channel.h - Emacs-native channel implementation
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * LcCmacsChannel is an #LcChannel implementation designed for
 * libreclaw embedded inside Emacs (via the cmacs integration).
 * Unlike LcLocalChannel — which reads stdin / writes stdout —
 * LcCmacsChannel is *purely in-process*: the Emacs host injects
 * inbound messages by calling lc_cmacs_channel_inject_message(),
 * and outbound messages flow through a caller-registered response
 * callback so the host can render them into Emacs buffers.
 *
 * A single LcCmacsChannel instance supports multiple rooms.  A
 * "room" here is any stable identifier the host wants to use to
 * group a conversation — typically the absolute path of a project
 * workspace directory.  When a new room first appears in either an
 * injected inbound message or an explicit lc_cmacs_channel_register_room()
 * call, the channel re-broadcasts it via the standard LcChannel
 * "message-received" path so #LcSessionManager spawns an AI session
 * keyed on "cmacs:<room>:<sender>", the same way Matrix rooms work.
 *
 * Config:
 *
 *     channels:
 *       cmacs:
 *         enabled: true
 *
 * That's it — no credentials, no ports, no hostnames.  The Emacs
 * host wires up rooms dynamically at runtime.
 *
 * Since: 0.18.0
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>
#include <gio/gio.h>

G_BEGIN_DECLS

#define LC_TYPE_CMACS_CHANNEL (lc_cmacs_channel_get_type())

G_DECLARE_FINAL_TYPE(LcCmacsChannel, lc_cmacs_channel,
                     LC, CMACS_CHANNEL, GObject)

/**
 * LcCmacsChannelResponseFunc:
 * @channel: the #LcCmacsChannel that produced the response
 * @msg: (transfer none): the outbound message libreclaw is sending
 *   to the Emacs host
 * @user_data: (closure): user data registered via
 *   lc_cmacs_channel_set_response_callback()
 *
 * Invoked on libreclaw's GMainContext (the same context cmacs
 * drives via cmacs_glib_dispatch) whenever libreclaw has an
 * outbound message to deliver through the cmacs channel.  The
 * callback should dispatch the message into the appropriate Emacs
 * buffer via the safe Lisp-eval helper in cmacs-libreclaw.
 *
 * The @msg pointer is borrowed; do not free it or hold a reference
 * past the callback's return.  Copy any fields the host needs to
 * persist.
 *
 * Since: 0.18.0
 */
typedef void (*LcCmacsChannelResponseFunc)(LcCmacsChannel          *channel,
                                           const LcOutboundMessage *msg,
                                           gpointer                 user_data);

/**
 * LcCmacsChannelReactionFunc:
 * @channel: the #LcCmacsChannel
 * @room_id: (nullable): the room the message is in
 * @message_id: the message to react to, as the host identified it
 * @key: the reaction, normally one emoji
 * @add: %TRUE to show it, %FALSE to take it away
 * @user_data: user data from lc_cmacs_channel_set_reaction_callback()
 *
 * Invoked when libreclaw reacts to a message in a cmacs buffer.  All
 * strings are borrowed for the call.
 *
 * Since: 0.32.0
 */
typedef void (*LcCmacsChannelReactionFunc)(LcCmacsChannel *channel,
                                           const gchar    *room_id,
                                           const gchar    *message_id,
                                           const gchar    *key,
                                           gboolean        add,
                                           gpointer        user_data);

/**
 * lc_cmacs_channel_new:
 *
 * Creates a new in-process cmacs channel with the fixed id
 * "cmacs".  Returns it as a plain #GObject — cast with
 * LC_CHANNEL() to register with an #LcChannelManager.
 *
 * Returns: (transfer full): a new #LcCmacsChannel
 *
 * Since: 0.18.0
 */
LcCmacsChannel *
lc_cmacs_channel_new(void);

/**
 * lc_cmacs_channel_set_response_callback:
 * @self: an #LcCmacsChannel
 * @cb: (nullable) (scope notified) (closure user_data) (destroy destroy): the response callback, or %NULL
 *   to clear
 * @user_data: (nullable): user data passed to @cb
 * @destroy: (nullable): GDestroyNotify for
 *   @user_data
 *
 * Registers the callback the channel invokes for every outbound
 * message.  Only one callback may be registered at a time —
 * setting a new callback replaces any previous one (and calls its
 * GDestroyNotify, if any, with the old user_data).
 *
 * Since: 0.18.0
 */
void
lc_cmacs_channel_set_response_callback(LcCmacsChannel             *self,
                                       LcCmacsChannelResponseFunc  cb,
                                       gpointer                    user_data,
                                       GDestroyNotify              destroy);

/**
 * lc_cmacs_channel_inject_message:
 * @self: an #LcCmacsChannel
 * @room_id: (not nullable): the room identifier — typically the
 *   absolute path of the Emacs host's project workspace directory
 * @sender_id: (not nullable): identifier for the user/agent sending
 *   this message (typically the Emacs user-login-name)
 * @sender_name: (nullable): human-readable display name; falls
 *   back to @sender_id when %NULL
 * @body: (not nullable): the message body
 * @thread_id: (nullable): reply-thread identifier for later
 *   conversation threading
 *
 * Injects an inbound message as if it had arrived over an external
 * messaging protocol.  Emits the #LcChannel "message-received"
 * signal on @self with a freshly-built #LcInboundMessage.
 * #LcChannelManager picks it up, routes it through the session
 * manager, and the AI provider response flows back through the
 * registered response callback.
 *
 * Safe to call from any code reached by the Emacs GMainContext
 * dispatch (for example, a DEFUN invoked from Elisp).
 *
 * The room is implicitly registered if this is the first time it
 * has been seen.
 *
 * Since: 0.18.0
 */
void
lc_cmacs_channel_inject_message(LcCmacsChannel *self,
                                const gchar    *room_id,
                                const gchar    *sender_id,
                                const gchar    *sender_name,
                                const gchar    *body,
                                const gchar    *thread_id);

/**
 * lc_cmacs_channel_register_room:
 * @self: an #LcCmacsChannel
 * @room_id: (not nullable): the new room identifier
 *
 * Records @room_id as a known room without emitting any message.
 * Useful when the Emacs host opens a fresh buffer for a project
 * directory — the host can register the room up front so that
 * subsequent messages are routed correctly.
 *
 * Since: 0.18.0
 */
void
lc_cmacs_channel_register_room(LcCmacsChannel *self, const gchar *room_id);

/**
 * lc_cmacs_channel_unregister_room:
 * @self: an #LcCmacsChannel
 * @room_id: (not nullable): the room identifier to remove
 *
 * Removes @room_id from the known-rooms set.  Does not cancel any
 * in-flight requests on that room — those will continue and their
 * responses will still be routed through the callback.
 *
 * Since: 0.18.0
 */
void
lc_cmacs_channel_unregister_room(LcCmacsChannel *self, const gchar *room_id);

/**
 * lc_cmacs_channel_list_rooms:
 * @self: an #LcCmacsChannel
 *
 * Returns the list of currently known room identifiers.
 *
 * Returns: (transfer full) (element-type utf8): a newly-allocated
 *   list of room-id strings; free with g_list_free_full(list, g_free).
 *
 * Since: 0.18.0
 */
GList *
lc_cmacs_channel_list_rooms(LcCmacsChannel *self);

/**
 * lc_cmacs_channel_has_room:
 * @self: an #LcCmacsChannel
 * @room_id: (not nullable): a room identifier
 *
 * Returns: %TRUE if @room_id has been previously registered or
 *   injected on this channel.
 *
 * Since: 0.18.0
 */
gboolean
lc_cmacs_channel_has_room(LcCmacsChannel *self, const gchar *room_id);

/**
 * lc_cmacs_channel_set_reaction_callback:
 * @self: an #LcCmacsChannel
 * @cb: (nullable) (scope notified) (closure user_data) (destroy destroy):
 *   the reaction callback, or %NULL to clear
 * @user_data: (nullable): user data passed to @cb
 * @destroy: (nullable): GDestroyNotify for @user_data
 *
 * Registers how the host shows a reaction.  The channel declares
 * %LC_CHANNEL_CAPABILITY_REACTIONS only while a callback is set; without
 * one, lc_channel_react() sends the emoji as a text message through the
 * response callback instead, so nothing is lost.
 *
 * Since: 0.32.0
 */
void
lc_cmacs_channel_set_reaction_callback(LcCmacsChannel             *self,
                                       LcCmacsChannelReactionFunc  cb,
                                       gpointer                    user_data,
                                       GDestroyNotify              destroy);

/**
 * lc_cmacs_channel_inject_message_with_id:
 * @self: an #LcCmacsChannel
 * @room_id: (not nullable): the room identifier
 * @sender_id: (not nullable): who sent it
 * @sender_name: (nullable): display name; @sender_id when %NULL
 * @body: (not nullable): the message body
 * @thread_id: (nullable): reply-thread identifier
 * @message_id: (nullable): the host's own id for this message
 *
 * As lc_cmacs_channel_inject_message(), with the host's id for the
 * message, which a reaction to it names.
 *
 * Since: 0.32.0
 */
void
lc_cmacs_channel_inject_message_with_id(LcCmacsChannel *self,
                                        const gchar    *room_id,
                                        const gchar    *sender_id,
                                        const gchar    *sender_name,
                                        const gchar    *body,
                                        const gchar    *thread_id,
                                        const gchar    *message_id);

/**
 * lc_cmacs_channel_inject_reaction:
 * @self: an #LcCmacsChannel
 * @room_id: (not nullable): the room identifier
 * @sender_id: (not nullable): who reacted
 * @sender_name: (nullable): display name
 * @message_id: (not nullable): the message reacted to
 * @key: (not nullable): the reaction, normally one emoji
 * @added: %TRUE when put on, %FALSE when taken back
 *
 * Reports a reaction made in the Emacs host: emits
 * #LcChannel::reaction-received.
 *
 * Since: 0.32.0
 */
void
lc_cmacs_channel_inject_reaction(LcCmacsChannel *self,
                                 const gchar    *room_id,
                                 const gchar    *sender_id,
                                 const gchar    *sender_name,
                                 const gchar    *message_id,
                                 const gchar    *key,
                                 gboolean        added);

G_END_DECLS
