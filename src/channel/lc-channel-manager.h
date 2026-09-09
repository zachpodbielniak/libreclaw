/*
 * lc-channel-manager.h - Channel registry and message router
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

#define LC_TYPE_CHANNEL_MANAGER (lc_channel_manager_get_type())
G_DECLARE_FINAL_TYPE(LcChannelManager, lc_channel_manager, LC, CHANNEL_MANAGER, GObject)

/**
 * lc_channel_manager_new:
 *
 * Creates a new #LcChannelManager. The manager maintains a registry
 * of #LcChannel implementations and re-emits their "message-received"
 * signals so that a single connection point can observe all channels.
 *
 * Signals emitted by #LcChannelManager:
 * - "message-received": re-emitted when any registered channel
 *   receives a message. Parameters: #LcChannel (the source channel)
 *   and #LcInboundMessage (the received message).
 * - "channel-registered": emitted when a channel is successfully
 *   registered. Parameter: #LcChannel (the newly registered channel).
 *
 * Returns: (transfer full): a new #LcChannelManager
 */
LcChannelManager * lc_channel_manager_new(void);

/**
 * lc_channel_manager_register:
 * @self: an #LcChannelManager
 * @channel: the #LcChannel implementation to register
 *
 * Registers a channel with the manager. The manager connects to the
 * channel's "message-received" signal and re-emits it. Each channel
 * identifier must be unique; registering a duplicate returns %FALSE.
 *
 * Returns: %TRUE if the channel was registered, %FALSE if a channel
 *   with the same identifier is already registered
 */
gboolean
lc_channel_manager_register(
    LcChannelManager *self,
    LcChannel        *channel
);

/**
 * lc_channel_manager_unregister:
 * @self: an #LcChannelManager
 * @id: the identifier of the channel to remove
 *
 * Removes a previously registered channel. The manager disconnects
 * its signal handlers from the channel before removing it.
 *
 * Returns: %TRUE if the channel was found and removed
 */
gboolean
lc_channel_manager_unregister(
    LcChannelManager *self,
    const gchar      *id
);

/**
 * lc_channel_manager_get_channel:
 * @self: an #LcChannelManager
 * @id: the identifier of the channel to retrieve
 *
 * Looks up a registered channel by its identifier.
 *
 * Returns: (transfer none) (nullable): the channel, or %NULL if not found
 */
LcChannel *
lc_channel_manager_get_channel(
    LcChannelManager *self,
    const gchar      *id
);

/**
 * lc_channel_manager_list_channels:
 * @self: an #LcChannelManager
 *
 * Returns a list of all registered channels.
 *
 * Returns: (transfer container) (element-type LcChannel): a #GList of
 *   channels. Free the list with g_list_free() when done.
 */
GList *
lc_channel_manager_list_channels(LcChannelManager *self);

/**
 * lc_channel_manager_connect_all_async:
 * @self: an #LcChannelManager
 * @cancellable: (nullable): a #GCancellable, or %NULL
 * @cb: (scope async) (closure data): the callback to invoke when all channels have
 *   attempted to connect
 * @data: user data for @cb
 *
 * Asynchronously connects all registered channels. Each channel's
 * connect operation runs concurrently. Complete the operation with
 * lc_channel_manager_connect_all_finish().
 */
void
lc_channel_manager_connect_all_async(
    LcChannelManager   *self,
    GCancellable       *cancellable,
    GAsyncReadyCallback cb,
    gpointer            data
);

/**
 * lc_channel_manager_connect_all_finish:
 * @self: an #LcChannelManager
 * @res: the #GAsyncResult from the callback
 * @err: (nullable): return location for a #GError, or %NULL
 *
 * Completes the asynchronous connect-all operation. Returns %FALSE if
 * any channel failed to connect; the error from the first failure is
 * propagated.
 *
 * Returns: %TRUE if all channels connected successfully
 */
gboolean
lc_channel_manager_connect_all_finish(
    LcChannelManager *self,
    GAsyncResult     *res,
    GError          **err
);

/**
 * lc_channel_manager_disconnect_all_async:
 * @self: an #LcChannelManager
 * @cancellable: (nullable): a #GCancellable, or %NULL
 * @cb: (scope async) (closure data): the callback to invoke when all channels have
 *   attempted to disconnect
 * @data: user data for @cb
 *
 * Asynchronously disconnects all registered channels. Each channel's
 * disconnect operation runs concurrently. Complete the operation with
 * lc_channel_manager_disconnect_all_finish().
 */
void
lc_channel_manager_disconnect_all_async(
    LcChannelManager   *self,
    GCancellable       *cancellable,
    GAsyncReadyCallback cb,
    gpointer            data
);

/**
 * lc_channel_manager_disconnect_all_finish:
 * @self: an #LcChannelManager
 * @res: the #GAsyncResult from the callback
 * @err: (nullable): return location for a #GError, or %NULL
 *
 * Completes the asynchronous disconnect-all operation. Returns %FALSE
 * if any channel failed to disconnect; the error from the first
 * failure is propagated.
 *
 * Returns: %TRUE if all channels disconnected successfully
 */
gboolean
lc_channel_manager_disconnect_all_finish(
    LcChannelManager *self,
    GAsyncResult     *res,
    GError          **err
);

G_END_DECLS
