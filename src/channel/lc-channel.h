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

    /*< private >*/
    gpointer _reserved[5];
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
 * operation with lc_channel_send_message_finish().
 */
void          lc_channel_send_message_async(LcChannel          *self,
                                            LcOutboundMessage  *msg,
                                            GCancellable       *cancellable,
                                            GAsyncReadyCallback cb,
                                            gpointer            data);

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

G_END_DECLS
