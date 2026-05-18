/*
 * lc-bridge-server.h - Listener that accepts bridge connections
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * Plugs into an existing #LcApiServer to accept WebSocket upgrades
 * at "/api/v1/bridge".  Each accepted connection becomes an
 * #LcBridgeChannel registered with the channel manager and the
 * shared #LcBridgeToolRegistry.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>

#include "lc-bridge-tool-registry.h"

G_BEGIN_DECLS

typedef struct _LcChannelManager LcChannelManager;
typedef struct _LcApiServer      LcApiServer;

#define LC_TYPE_BRIDGE_SERVER (lc_bridge_server_get_type ())
G_DECLARE_FINAL_TYPE (LcBridgeServer, lc_bridge_server,
                      LC, BRIDGE_SERVER, GObject)

/**
 * lc_bridge_server_new:
 * @channel_manager: (transfer none): channel manager to register
 *   accepted bridges with
 * @registry: (transfer none): tool registry to advertise bridges to
 *
 * Constructs a new bridge server.  The server starts inert; call
 * lc_bridge_server_attach() to bind it to an #LcApiServer.
 *
 * Returns: (transfer full): a new #LcBridgeServer
 */
LcBridgeServer *
lc_bridge_server_new (LcChannelManager     *channel_manager,
                      LcBridgeToolRegistry *registry);

/**
 * lc_bridge_server_attach:
 * @self: an #LcBridgeServer
 * @api_server: (transfer none): the running api server
 * @path: (nullable): URL path to register; defaults to "/api/v1/bridge"
 *
 * Installs the WebSocket-upgrade handler on @api_server.  Authentication
 * is delegated to LcApiServer's existing bearer-token machinery using
 * the "bridge" scope.
 */
void lc_bridge_server_attach (LcBridgeServer *self,
                              LcApiServer    *api_server,
                              const gchar    *path);

/**
 * lc_bridge_server_set_max_connections:
 * @self: an #LcBridgeServer
 * @max_connections: hard cap on concurrently accepted bridges (0 = unlimited)
 */
void lc_bridge_server_set_max_connections (LcBridgeServer *self,
                                           guint           max_connections);

/**
 * lc_bridge_server_set_api_keys:
 * @self: an #LcBridgeServer
 * @keys: (transfer none) (element-type LcApiKey): keys to accept
 *
 * Replaces the bridge's API key set.  Keys whose scope set includes
 * "bridge" may authenticate a bridge connection.  Deep-copies @keys.
 */
void lc_bridge_server_set_api_keys (LcBridgeServer *self,
                                    GPtrArray      *keys);

/**
 * lc_bridge_server_start:
 * @self: an #LcBridgeServer
 * @bind_address: address to bind, e.g. "127.0.0.1" or "0.0.0.0"
 * @port: TCP port (0 = pick an ephemeral one)
 * @error: (nullable): return location
 *
 * Returns: %TRUE on success
 */
gboolean lc_bridge_server_start (LcBridgeServer *self,
                                 const gchar    *bind_address,
                                 guint           port,
                                 GError        **error);

/**
 * lc_bridge_server_stop:
 * @self: an #LcBridgeServer
 *
 * Stops the underlying #SoupServer and releases its listening sockets.
 * Safe to call when not started.
 */
void lc_bridge_server_stop (LcBridgeServer *self);

/**
 * lc_bridge_server_get_port:
 * @self: an #LcBridgeServer
 *
 * Returns: the TCP port the bridge is listening on, or 0 if not
 *   currently started.  Useful with port 0 (ephemeral binding).
 *
 * Since: 0.21.0
 */
guint lc_bridge_server_get_port (LcBridgeServer *self);

/**
 * lc_bridge_server_set_agent_name:
 * @self: an #LcBridgeServer
 * @agent_name: (nullable): the agent display name (typically
 *   @code{agent.name} from config.yaml)
 *
 * Sets the agent name that will be propagated to every newly
 * accepted #LcBridgeChannel.  The channel uses it as
 * @code{sender_name} on @code{chat.message_in} frames and
 * advertises it in the @code{control.welcome} reply so the remote
 * tool host can render replies with a real display name instead of
 * an empty sender.
 *
 * Has no effect on already-accepted channels — call
 * lc_bridge_channel_set_agent_name() on those directly if you need
 * to update them mid-flight.
 *
 * Since: 0.21.0
 */
void lc_bridge_server_set_agent_name (LcBridgeServer *self,
                                      const gchar    *agent_name);

/**
 * lc_bridge_server_load_credentials:
 * @self: an #LcBridgeServer
 * @path: path to a YAML file with a top-level @code{keys:} sequence
 * @error: (nullable): return location for a #GError
 *
 * Loads bridge API keys from a YAML file in the same shape the REST
 * API server uses (top-level @code{keys:} sequence of
 * @code{{name, key, scopes, rate_limit?, allowed_ips?}} entries).
 * Tilde expansion is applied to @path.  Replaces any previously
 * loaded key set.  Keys that don't include @code{"bridge"} (or
 * @code{"*"}) in their scope set will be rejected at upgrade time
 * by the WSS handler.
 *
 * Returns: %TRUE on success, %FALSE on parse / I/O error
 */
gboolean lc_bridge_server_load_credentials (LcBridgeServer *self,
                                            const gchar    *path,
                                            GError        **error);

G_END_DECLS
