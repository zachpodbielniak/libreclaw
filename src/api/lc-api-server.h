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

/* Forward decl — LcBridgeToolRegistry's full definition lives in
 * bridge/lc-bridge-tool-registry.h, which appears AFTER this header
 * in the umbrella include order (because the bridge subsystem
 * attaches to LcApiServer, not the other way around).  Forward-
 * declaring keeps the include order undisturbed. */
typedef struct _LcBridgeToolRegistry LcBridgeToolRegistry;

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
 * lc_api_server_set_bridge_registry:
 * @self: an #LcApiServer
 * @registry: (nullable) (transfer none): the bridge tool registry
 *
 * Attaches the bridge tool registry that backs the
 * `GET /api/v1/bridge/tools` and `POST /api/v1/bridge/tools/call`
 * REST endpoints.  Pass %NULL to detach (the endpoints will then
 * return 503 Service Unavailable).
 *
 * Call this before lc_api_server_start() or any time after — the
 * server takes a reference (boxed type) so the registry's lifetime
 * is independent of any caller-held copy.
 *
 * The matching key scope is `bridge.read` for the list endpoint
 * and `bridge.invoke` for the call endpoint.  Keys with `"*"` work
 * for both.
 *
 * Since: 0.21.0
 */
void
lc_api_server_set_bridge_registry(LcApiServer          *self,
                                  LcBridgeToolRegistry *registry);

/**
 * lc_api_server_set_subagent:
 * @self: an #LcApiServer
 * @subagent: (nullable) (transfer none): the subagent registry
 *
 * Attaches the subagent registry that backs the subagent REST
 * endpoints under `/api/v1/subagent`.  Pass %NULL to detach (the
 * endpoints then return 503 Service Unavailable).  The reference is
 * borrowed — the caller must outlive the server, which #LcApp does.
 *
 * Scopes: `subagent.read` for list/status/result, `subagent.dispatch`
 * for creating and reaping jobs.  Keys with `"*"` work for both.
 *
 * `subagent.dispatch` grants arbitrary command execution as the user
 * running libreclaw — see lc_subagent_dispatch_full().  Issue it as
 * deliberately as you would a shell account.
 *
 * Since: 0.24.0
 */
void
lc_api_server_set_subagent(LcApiServer *self,
                           LcSubagent  *subagent);

/**
 * lc_api_server_set_skill_manager:
 * @self: an #LcApiServer
 * @skills: (nullable) (transfer none): the skill manager
 *
 * Attaches the skill manager backing the skills REST endpoints under
 * `/api/v1/skills`.  Borrowed — #LcApp owns it.
 *
 * Scopes: `read` for listing, `skills.run` for executing a payload.
 *
 * Since: 0.24.0
 */
void
lc_api_server_set_skill_manager(LcApiServer    *self,
                                LcSkillManager *skills);

/**
 * lc_api_server_set_router:
 * @self: an #LcApiServer
 * @router: (nullable) (transfer none): the app's router
 *
 * Attaches the router whose rules say which session a room created
 * through `POST /api/v1/rooms` routes to; the answer lists those
 * session keys.  Without one the list is empty.  A reference is kept.
 *
 * Scope: `rooms.create` for `POST /api/v1/rooms` (VENTURE #478).  It is
 * an outward action -- it invites people -- and no other scope implies
 * it; a `"*"` key has it, as it has every scope.
 *
 * Since: 0.43.0
 */
void
lc_api_server_set_router(LcApiServer *self,
                         LcRouter    *router);

/**
 * lc_api_server_add_key:
 * @self: an #LcApiServer
 * @key: (transfer none): the key to register; copied
 *
 * Registers an ephemeral API key.  Ephemeral keys are kept apart from
 * the ones lc_api_server_load_credentials() reads, so a config reload
 * does not revoke live sessions' tokens.
 *
 * A key whose name matches an existing ephemeral key replaces it, so
 * re-minting a session's token invalidates the previous one rather than
 * leaving two valid credentials for one session.
 *
 * Since: 0.25.0
 */
void
lc_api_server_add_key(LcApiServer *self, const LcApiKey *key);

/**
 * lc_api_server_remove_key:
 * @self: an #LcApiServer
 * @name: the ephemeral key's name
 *
 * Returns: %TRUE if a key was removed
 *
 * Since: 0.25.0
 */
gboolean
lc_api_server_remove_key(LcApiServer *self, const gchar *name);

/**
 * lc_api_server_prune_expired_keys:
 * @self: an #LcApiServer
 *
 * Drops every ephemeral key whose expiry has passed.  Authentication
 * already refuses expired keys, so this is housekeeping rather than a
 * security boundary -- call it from the session reap loop.
 *
 * Returns: the number of keys removed
 *
 * Since: 0.25.0
 */
guint
lc_api_server_prune_expired_keys(LcApiServer *self);

/**
 * lc_api_server_get_ephemeral_key_count:
 * @self: an #LcApiServer
 *
 * Returns: how many ephemeral keys are currently registered
 *
 * Since: 0.25.0
 */
guint
lc_api_server_get_ephemeral_key_count(LcApiServer *self);

/**
 * lc_api_server_mint_session_key:
 * @self: an #LcApiServer
 * @session_key: the session to bind the new credential to
 * @scopes: (nullable) (array zero-terminated=1): scopes to grant, or
 *   %NULL for the default read-only-plus-inbox set
 * @ttl_seconds: lifetime in seconds, or 0 for no expiry
 *
 * Mints a random credential bound to @session_key and registers it as an
 * ephemeral key.  The returned key carries the secret, which is the only
 * time it is available in plaintext from this API -- write it into the
 * session's MCP config and do not persist it.
 *
 * Returns: (transfer full): the newly minted key
 *
 * Since: 0.25.0
 */
LcApiKey *
lc_api_server_mint_session_key(LcApiServer         *self,
                               const gchar         *session_key,
                               const gchar * const *scopes,
                               gint64               ttl_seconds);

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
