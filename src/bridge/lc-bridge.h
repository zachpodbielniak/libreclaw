/*
 * lc-bridge.h - Generic interface for remote tool-host bridges
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * #LcBridge is the abstract surface a libreclaw server uses to talk to
 * a remote agent that hosts one or more MCP servers.  The concrete
 * implementation #LcBridgeChannel also implements #LcChannel, so each
 * connected bridge appears as a first-class chat channel in the
 * channel registry.  The split lets future bridge variants (e.g. a
 * non-chat tool-only bridge) be added without disturbing the channel
 * model.
 *
 * Servers consult bridges through this interface when they need to
 * enumerate or invoke MCP tools belonging to a remote agent.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>
#include <gio/gio.h>
#include <json-glib/json-glib.h>

#include "lc-bridge-mcp-endpoint.h"

G_BEGIN_DECLS

#define LC_TYPE_BRIDGE (lc_bridge_get_type ())
G_DECLARE_INTERFACE (LcBridge, lc_bridge, LC, BRIDGE, GObject)

/**
 * LcBridgeInterface:
 * @parent_iface: parent interface
 * @get_id: returns the bridge's unique id (matches the LcChannel id
 *   on concrete impls that are also channels)
 * @list_mcp_endpoints: returns a fresh GList of
 *   #LcBridgeMcpEndpointInfo* describing the MCP endpoints the
 *   remote agent currently exposes.  Caller owns the list and elements.
 * @call_mcp_async: dispatches a single MCP JSON-RPC frame to a named
 *   endpoint.  The callback fires when the remote returns a response
 *   (or the request fails).
 * @call_mcp_finish: completes the async call; returns the response
 *   JsonNode (transfer full, object) on success.
 * @disconnect_async: tears down the bridge connection cleanly
 * @disconnect_finish: completes disconnect_async
 *
 * Signals:
 *   - "mcp-endpoints-changed": fired after the remote agent re-broadcasts
 *     its endpoint roster.  Handlers should refresh their tool registries.
 *   - "disconnected": fired once when the bridge transitions to a
 *     terminal disconnected state.  No further methods will succeed.
 *   - "error" (GError): non-fatal protocol errors observed on the wire.
 */
struct _LcBridgeInterface
{
    GTypeInterface parent_iface;

    const gchar * (*get_id)             (LcBridge *self);
    GList *       (*list_mcp_endpoints) (LcBridge *self);

    void          (*call_mcp_async)     (LcBridge            *self,
                                         const gchar         *endpoint_id,
                                         JsonNode            *request,
                                         GCancellable        *cancellable,
                                         GAsyncReadyCallback  callback,
                                         gpointer             user_data);
    JsonNode *    (*call_mcp_finish)    (LcBridge      *self,
                                         GAsyncResult  *result,
                                         GError       **error);

    void          (*disconnect_async)   (LcBridge            *self,
                                         GCancellable        *cancellable,
                                         GAsyncReadyCallback  callback,
                                         gpointer             user_data);
    gboolean      (*disconnect_finish)  (LcBridge      *self,
                                         GAsyncResult  *result,
                                         GError       **error);

    /*< private >*/
    gpointer _reserved[6];
};

const gchar * lc_bridge_get_id             (LcBridge *self);

/**
 * lc_bridge_list_mcp_endpoints:
 * @self: an #LcBridge
 *
 * Returns the bridge's current view of the remote agent's MCP
 * endpoints.  Each element is owned by the caller and must be freed
 * with lc_bridge_mcp_endpoint_info_free().
 *
 * Returns: (transfer full) (element-type LcBridgeMcpEndpointInfo):
 *   a fresh list (possibly empty)
 */
GList *       lc_bridge_list_mcp_endpoints (LcBridge *self);

/**
 * lc_bridge_call_mcp_async:
 * @self: an #LcBridge
 * @endpoint_id: target endpoint
 * @request: (transfer none): MCP JSON-RPC request frame
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async) (closure user_data): completion callback
 * @user_data: user data
 *
 * Dispatches @request to the remote agent's named MCP endpoint.  The
 * callback fires when the remote responds, the request times out, or
 * the bridge errors.
 */
void          lc_bridge_call_mcp_async  (LcBridge            *self,
                                         const gchar         *endpoint_id,
                                         JsonNode            *request,
                                         GCancellable        *cancellable,
                                         GAsyncReadyCallback  callback,
                                         gpointer             user_data);

/**
 * lc_bridge_call_mcp_finish:
 * @self: an #LcBridge
 * @result: the #GAsyncResult
 * @error: (nullable): return location for a #GError
 *
 * Completes a call started by lc_bridge_call_mcp_async().
 *
 * Returns: (transfer full) (nullable): the response #JsonNode, or
 *   %NULL on error
 */
JsonNode *    lc_bridge_call_mcp_finish (LcBridge      *self,
                                         GAsyncResult  *result,
                                         GError       **error);

void          lc_bridge_disconnect_async  (LcBridge            *self,
                                           GCancellable        *cancellable,
                                           GAsyncReadyCallback  callback,
                                           gpointer             user_data);

gboolean      lc_bridge_disconnect_finish (LcBridge      *self,
                                           GAsyncResult  *result,
                                           GError       **error);

/* ── helpers for implementations ───────────────────────────────────── */

/**
 * lc_bridge_emit_mcp_endpoints_changed:
 * @self: an #LcBridge implementation
 *
 * Emits the "mcp-endpoints-changed" signal.  For use by
 * implementations only.
 */
void lc_bridge_emit_mcp_endpoints_changed (LcBridge *self);

/**
 * lc_bridge_emit_disconnected:
 * @self: an #LcBridge implementation
 *
 * Emits the "disconnected" signal.  For use by implementations only.
 */
void lc_bridge_emit_disconnected (LcBridge *self);

/**
 * lc_bridge_emit_error:
 * @self: an #LcBridge implementation
 * @error: (transfer none): the error to surface
 *
 * Emits the "error" signal.  For use by implementations only.
 */
void lc_bridge_emit_error (LcBridge *self, GError *error);

G_END_DECLS
