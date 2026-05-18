/*
 * lc-bridge-channel.h - Server-side bridge channel
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * #LcBridgeChannel is the server-side concrete that lives behind one
 * accepted WSS connection at /api/v1/bridge.  It implements both
 * #LcChannel (so the connected bridge participates as a normal
 * channel in LcChannelManager / routing / chat UX) and #LcBridge
 * (so the rest of libreclaw can enumerate and call the remote
 * agent's MCP endpoints).
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>
#include <gio/gio.h>
#include <libsoup/soup.h>

#include "lc-bridge.h"

G_BEGIN_DECLS

#define LC_TYPE_BRIDGE_CHANNEL (lc_bridge_channel_get_type ())
G_DECLARE_FINAL_TYPE (LcBridgeChannel, lc_bridge_channel,
                      LC, BRIDGE_CHANNEL, GObject)

/**
 * lc_bridge_channel_new_for_connection:
 * @bridge_id: a unique id (e.g. "bridge:<key-name>:<sequence>")
 * @connection: (transfer none): a connected #SoupWebsocketConnection
 *
 * Wraps @connection in a fresh bridge channel.  The returned object
 * starts in CONNECTING state; the caller should register it with the
 * channel manager and call lc_bridge_channel_start() once the hello
 * handshake is expected.
 *
 * Returns: (transfer full): a new #LcBridgeChannel
 */
LcBridgeChannel *
lc_bridge_channel_new_for_connection (const gchar             *bridge_id,
                                      SoupWebsocketConnection *connection);

/**
 * lc_bridge_channel_start:
 * @self: an #LcBridgeChannel
 *
 * Begins listening for inbound frames.  Must be called exactly once
 * after construction.  Until then, frames received on the connection
 * are buffered by libsoup.
 */
void lc_bridge_channel_start (LcBridgeChannel *self);

/**
 * lc_bridge_channel_set_agent_name:
 * @self: an #LcBridgeChannel
 * @agent_name: (nullable): the agent display name from
 *   @code{agent.name} in config.yaml
 *
 * Sets the friendly name the bridge channel uses for outbound
 * chat.message_in frames (as @code{sender_name}) and that it
 * advertises to the remote client in @code{control.welcome}.
 * The remote client uses this to render replies with a real
 * display name instead of an empty sender.  Safe to call after
 * lc_bridge_channel_start() — subsequent frames pick up the new
 * value, but already-emitted welcome won't be retransmitted.
 *
 * Since: 0.21.0
 */
void lc_bridge_channel_set_agent_name (LcBridgeChannel *self,
                                       const gchar     *agent_name);

G_END_DECLS
