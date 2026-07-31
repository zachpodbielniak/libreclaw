/*
 * lc-session-mcp.h - Per-session MCP config provisioning
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * Gives a spawned AI session a way to call back into the libreclaw
 * instance that spawned it: mint a session-bound API key, write an MCP
 * config naming libreclaw-mcp-server with that key, and hand the path to
 * the session's CLI client.
 *
 * Since: 0.25.0
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>

/* LcApiServer and LcSession come from the umbrella header, which
 * includes this file after both.  Including api/lc-api-server.h here
 * directly would pull it in ahead of agent/lc-subagent.h, which it
 * references. */

G_BEGIN_DECLS

/**
 * LcSessionMcpProvisioner:
 *
 * Owns the lifecycle of per-session MCP configs: the minted keys, the
 * files on disk, and their removal.
 *
 * Since: 0.25.0
 */
#define LC_TYPE_SESSION_MCP_PROVISIONER \
    (lc_session_mcp_provisioner_get_type())
G_DECLARE_FINAL_TYPE(LcSessionMcpProvisioner,
                     lc_session_mcp_provisioner,
                     LC, SESSION_MCP_PROVISIONER, GObject)

/**
 * lc_session_mcp_provisioner_new:
 * @api_server: (transfer none): the server that mints and holds keys
 *
 * Returns: (transfer full): a new provisioner
 *
 * Since: 0.25.0
 */
LcSessionMcpProvisioner *
lc_session_mcp_provisioner_new(LcApiServer *api_server);

/**
 * lc_session_mcp_provisioner_set_server_command:
 * @self: an #LcSessionMcpProvisioner
 * @command: (nullable): the libreclaw-mcp-server executable, or %NULL
 *   for the default `libreclaw-mcp-server` (resolved via PATH)
 *
 * Since: 0.25.0
 */
void
lc_session_mcp_provisioner_set_server_command(
    LcSessionMcpProvisioner *self,
    const gchar             *command);

/**
 * lc_session_mcp_provisioner_set_api_url:
 * @self: an #LcSessionMcpProvisioner
 * @url: (nullable): the REST base URL the spawned server should call,
 *   or %NULL for `http://127.0.0.1:8081`
 *
 * Since: 0.25.0
 */
void
lc_session_mcp_provisioner_set_api_url(LcSessionMcpProvisioner *self,
                                       const gchar             *url);

/**
 * lc_session_mcp_provisioner_set_allow:
 * @self: an #LcSessionMcpProvisioner
 * @allow_csv: (nullable): value for the server's `--allow` flag, or
 *   %NULL to leave the server on its default read-only policy
 *
 * Since: 0.25.0
 */
void
lc_session_mcp_provisioner_set_allow(LcSessionMcpProvisioner *self,
                                     const gchar             *allow_csv);

/**
 * lc_session_mcp_provisioner_set_scopes:
 * @self: an #LcSessionMcpProvisioner
 * @scopes: (nullable) (array zero-terminated=1): scopes for minted keys,
 *   or %NULL for the default set
 *
 * Since: 0.25.0
 */
void
lc_session_mcp_provisioner_set_scopes(LcSessionMcpProvisioner *self,
                                      const gchar * const     *scopes);

/**
 * lc_session_mcp_provisioner_set_ttl:
 * @self: an #LcSessionMcpProvisioner
 * @ttl_seconds: lifetime of minted keys, or 0 for no expiry
 *
 * Since: 0.25.0
 */
void
lc_session_mcp_provisioner_set_ttl(LcSessionMcpProvisioner *self,
                                   gint64                   ttl_seconds);

/**
 * lc_session_mcp_provision:
 * @self: an #LcSessionMcpProvisioner
 * @session: (transfer none): the session to provision
 * @error: (nullable): return location for a #GError
 *
 * Mints a key bound to @session, writes an MCP config for it, and points
 * @session's CLI client at that file.  Calling this again for the same
 * session replaces both, invalidating the previous key.
 *
 * The config is written under `$XDG_RUNTIME_DIR/libreclaw/` (directory
 * 0700, file 0600), *not* into the agent workspace: a workspace
 * `.mcp.json` is user-authored, usually git-tracked, and shared by every
 * session, so concurrent sessions would race on it.
 *
 * Returns: %TRUE on success
 *
 * Since: 0.25.0
 */
gboolean
lc_session_mcp_provision(LcSessionMcpProvisioner *self,
                         LcSession               *session,
                         GError                 **error);

/**
 * lc_session_mcp_revoke:
 * @self: an #LcSessionMcpProvisioner
 * @session_key: the session whose provisioning should be torn down
 *
 * Revokes the minted key and unlinks the config file.  Safe to call for
 * a session that was never provisioned.
 *
 * Returns: %TRUE if something was revoked
 *
 * Since: 0.25.0
 */
gboolean
lc_session_mcp_revoke(LcSessionMcpProvisioner *self,
                      const gchar             *session_key);

/**
 * lc_session_mcp_provisioner_get_count:
 * @self: an #LcSessionMcpProvisioner
 *
 * Returns: how many sessions are currently provisioned
 *
 * Since: 0.25.0
 */
guint
lc_session_mcp_provisioner_get_count(LcSessionMcpProvisioner *self);

G_END_DECLS
