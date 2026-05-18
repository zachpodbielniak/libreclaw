/*
 * lc-bridge-client.h - Outbound bridge client (tool host side)
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * #LcBridgeClient is the counterpart to #LcBridgeChannel: it dials
 * out to a remote libreclaw server's bridge endpoint, hosts one
 * #McpServer (or proxies one) per advertised endpoint, and surfaces
 * inbound chat frames as signals.
 *
 * Generic, NOT cmacs-specific — cmacs is just the first consumer.
 * Anything that wants to expose MCP tools to a remote libreclaw can
 * link this and feed it McpServer / McpClient instances.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>
#include <gio/gio.h>

#include <mcp-server.h>

#include "core/lc-message.h"

G_BEGIN_DECLS

#define LC_TYPE_BRIDGE_CLIENT (lc_bridge_client_get_type ())
G_DECLARE_FINAL_TYPE (LcBridgeClient, lc_bridge_client,
                      LC, BRIDGE_CLIENT, GObject)

/**
 * lc_bridge_client_new:
 * @context: (nullable): a #GMainContext, or %NULL for the thread-default
 *
 * Returns: (transfer full): a new #LcBridgeClient
 */
LcBridgeClient * lc_bridge_client_new (GMainContext *context);

void lc_bridge_client_set_url           (LcBridgeClient *self,
                                         const gchar    *url);
void lc_bridge_client_set_bearer_token  (LcBridgeClient *self,
                                         const gchar    *token);
void lc_bridge_client_set_display_name  (LcBridgeClient *self,
                                         const gchar    *name);

/**
 * lc_bridge_client_set_local_user_id:
 * @self: an #LcBridgeClient
 * @user_id: (nullable): stable identifier for the local user
 *
 * Sets the @code{sender_id} that will be attached to every outbound
 * @code{chat.message_out} frame.  When unset, the server-side bridge
 * channel falls back to the bridge id (e.g. @code{bridge:<key>:<seq>})
 * as the sender, which changes per connection — making
 * @code{session.command_allowed_users} entries fragile.
 *
 * Set this to a stable string (e.g. your matrix handle or shell user
 * name) so the same identity can be referenced in server-side
 * command-permission lists across reconnects.
 *
 * Since: 0.21.0
 */
void lc_bridge_client_set_local_user_id (LcBridgeClient *self,
                                         const gchar    *user_id);

/**
 * lc_bridge_client_add_mcp_endpoint:
 * @self: an #LcBridgeClient
 * @endpoint_id: stable id of the endpoint as advertised to the server
 * @display_name: (nullable): human-readable name
 * @server: (transfer none): an already-configured #McpServer whose
 *   tools/resources/prompts should be tunneled through the bridge
 *
 * Registers a local MCP server with the bridge.  The bridge wires up
 * an internal #McpMuxTransport so the server's frames flow over the
 * bridge connection.  Safe to call before or after
 * lc_bridge_client_connect_async().
 */
void lc_bridge_client_add_mcp_endpoint    (LcBridgeClient *self,
                                           const gchar    *endpoint_id,
                                           const gchar    *display_name,
                                           McpServer      *server);

/**
 * lc_bridge_client_remove_mcp_endpoint:
 * @self: an #LcBridgeClient
 * @endpoint_id: the endpoint to drop
 */
void lc_bridge_client_remove_mcp_endpoint (LcBridgeClient *self,
                                           const gchar    *endpoint_id);

void lc_bridge_client_connect_async       (LcBridgeClient      *self,
                                           GCancellable        *cancellable,
                                           GAsyncReadyCallback  callback,
                                           gpointer             user_data);
gboolean lc_bridge_client_connect_finish  (LcBridgeClient *self,
                                           GAsyncResult   *result,
                                           GError        **error);

void lc_bridge_client_disconnect_async    (LcBridgeClient      *self,
                                           GCancellable        *cancellable,
                                           GAsyncReadyCallback  callback,
                                           gpointer             user_data);
gboolean lc_bridge_client_disconnect_finish (LcBridgeClient *self,
                                             GAsyncResult   *result,
                                             GError        **error);

gboolean lc_bridge_client_is_connected    (LcBridgeClient *self);

/**
 * lc_bridge_client_get_remote_agent_name:
 * @self: an #LcBridgeClient
 *
 * Returns the agent display name the remote libreclaw advertised
 * in @code{control.welcome} (sourced from @code{agent.name} in the
 * server's config.yaml).  Useful for rendering the AI's friendly
 * name in chat UIs.  %NULL until the handshake completes or if the
 * server didn't include one.
 *
 * Since: 0.21.0
 * Returns: (transfer none) (nullable): the remote agent name
 */
const gchar * lc_bridge_client_get_remote_agent_name (LcBridgeClient *self);

/**
 * lc_bridge_client_send_message:
 * @self: an #LcBridgeClient
 * @msg: (transfer none): a chat message to publish to the remote room
 * @error: (nullable): return location for a #GError
 *
 * Sends a chat.message_out frame to the server.  Returns %FALSE on
 * error.  Fire-and-forget for delivery; the actual delivery to the
 * remote room is async on the server side.
 *
 * Returns: %TRUE on success
 */
gboolean lc_bridge_client_send_message    (LcBridgeClient    *self,
                                           LcOutboundMessage *msg,
                                           GError           **error);

G_END_DECLS
