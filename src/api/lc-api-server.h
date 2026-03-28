/*
 * lc-api-server.h - REST API server for programmatic access
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * LcApiServer provides an HTTP REST API for external integrations
 * (Home Assistant, monitoring, automation scripts).  It runs on its
 * own port with bearer-token authentication and scoped permissions.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

#define LC_TYPE_API_SERVER (lc_api_server_get_type())
G_DECLARE_FINAL_TYPE(LcApiServer, lc_api_server, LC, API_SERVER, GObject)

/**
 * lc_api_server_new:
 * @database: (nullable): the #LcDatabase for queries (borrowed)
 * @session_manager: (nullable): the #LcSessionManager (borrowed)
 * @channel_manager: (nullable): the #LcChannelManager (borrowed)
 * @message_tracker: (nullable): the #LcMessageTracker (borrowed)
 * @cron_scheduler: (nullable): the #LcCronScheduler (borrowed)
 * @audit_log: (nullable): the #LcAuditLog (borrowed)
 * @config: (nullable): the #LcConfig (borrowed)
 *
 * Creates a new API server instance.  All subsystem references are
 * borrowed (not owned).
 *
 * Returns: (transfer full): a new #LcApiServer
 */
LcApiServer *
lc_api_server_new(
    gpointer     database,
    gpointer     session_manager,
    gpointer     channel_manager,
    gpointer     message_tracker,
    gpointer     cron_scheduler,
    gpointer     audit_log,
    gpointer     config
);

/**
 * lc_api_server_start:
 * @self: an #LcApiServer
 * @bind_address: the address to bind to (e.g. "127.0.0.1")
 * @port: the port to listen on
 * @error: (nullable): return location for a #GError
 *
 * Starts the HTTP server.  Returns %FALSE on failure.
 *
 * Returns: %TRUE on success
 */
gboolean
lc_api_server_start(LcApiServer *self,
                    const gchar *bind_address,
                    guint        port,
                    GError     **error);

/**
 * lc_api_server_stop:
 * @self: an #LcApiServer
 *
 * Stops the HTTP server and cleans up resources.
 */
void
lc_api_server_stop(LcApiServer *self);

/**
 * lc_api_server_is_running:
 * @self: an #LcApiServer
 *
 * Returns: %TRUE if the server is currently listening
 */
gboolean
lc_api_server_is_running(LcApiServer *self);

/**
 * lc_api_server_load_credentials:
 * @self: an #LcApiServer
 * @path: path to YAML credentials file
 * @error: (nullable): return location for a #GError
 *
 * Loads API keys from the credentials YAML file.  Can be called
 * again to reload credentials on config change.
 *
 * Returns: %TRUE on success
 */
gboolean
lc_api_server_load_credentials(LcApiServer *self,
                                const gchar *path,
                                GError     **error);

/**
 * lc_api_server_set_aliases:
 * @self: an #LcApiServer
 * @aliases: (element-type LcApiAlias): array of aliases to install
 *
 * Sets the alias table from config.  Deep-copies the array.
 */
void
lc_api_server_set_aliases(LcApiServer *self,
                          GPtrArray   *aliases);

/**
 * lc_api_server_get_port:
 * @self: an #LcApiServer
 *
 * Returns the TCP port the server is currently listening on, or 0 if
 * the server is not running.  Useful for tests that bind to port 0.
 *
 * Returns: the bound port number, or 0
 */
guint
lc_api_server_get_port(LcApiServer *self);

/**
 * lc_api_server_broadcast_event:
 * @self: an #LcApiServer
 * @event_type: SSE event name (e.g. "guardian_verdict", "session_start")
 * @json_data: JSON-encoded event payload
 *
 * Broadcasts an SSE event to all connected /api/v1/events clients.
 * Safe to call when no clients are connected (no-op).
 */
void
lc_api_server_broadcast_event(LcApiServer *self,
                               const gchar *event_type,
                               const gchar *json_data);

G_END_DECLS
