/*
 * lc-bridge.c - LcBridge interface implementation
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "libreclaw.h"

G_DEFINE_INTERFACE (LcBridge, lc_bridge, G_TYPE_OBJECT)

enum {
    SIG_MCP_ENDPOINTS_CHANGED,
    SIG_DISCONNECTED,
    SIG_ERROR,
    N_SIGNALS
};

static guint signals[N_SIGNALS];

static void
lc_bridge_default_init (LcBridgeInterface *iface)
{
    /**
     * LcBridge::mcp-endpoints-changed:
     * @self: the #LcBridge
     *
     * Emitted when the remote agent re-broadcasts its endpoint list.
     * Handlers should refresh any cached tool/resource registries
     * derived from the bridge.
     */
    signals[SIG_MCP_ENDPOINTS_CHANGED] =
        g_signal_new ("mcp-endpoints-changed",
                      G_TYPE_FROM_INTERFACE (iface),
                      G_SIGNAL_RUN_LAST,
                      0, NULL, NULL, NULL,
                      G_TYPE_NONE, 0);

    /**
     * LcBridge::disconnected:
     * @self: the #LcBridge
     *
     * Emitted exactly once when the bridge enters a terminal
     * disconnected state.  After this, lc_bridge_call_mcp_async()
     * fails and lc_bridge_list_mcp_endpoints() returns an empty list.
     */
    signals[SIG_DISCONNECTED] =
        g_signal_new ("disconnected",
                      G_TYPE_FROM_INTERFACE (iface),
                      G_SIGNAL_RUN_LAST,
                      0, NULL, NULL, NULL,
                      G_TYPE_NONE, 0);

    /**
     * LcBridge::error:
     * @self: the #LcBridge
     * @error: (transfer none): the error observed on the wire
     *
     * Fired for non-fatal protocol errors.  Fatal failures emit
     * "disconnected" after this.
     */
    signals[SIG_ERROR] =
        g_signal_new ("error",
                      G_TYPE_FROM_INTERFACE (iface),
                      G_SIGNAL_RUN_LAST,
                      0, NULL, NULL, NULL,
                      G_TYPE_NONE, 1, G_TYPE_ERROR);
}

/* ── shim getters ──────────────────────────────────────────────────── */

const gchar *
lc_bridge_get_id (LcBridge *self)
{
    LcBridgeInterface *iface;

    g_return_val_if_fail (LC_IS_BRIDGE (self), NULL);
    iface = LC_BRIDGE_GET_IFACE (self);
    g_return_val_if_fail (iface->get_id != NULL, NULL);
    return iface->get_id (self);
}

GList *
lc_bridge_list_mcp_endpoints (LcBridge *self)
{
    LcBridgeInterface *iface;

    g_return_val_if_fail (LC_IS_BRIDGE (self), NULL);
    iface = LC_BRIDGE_GET_IFACE (self);
    g_return_val_if_fail (iface->list_mcp_endpoints != NULL, NULL);
    return iface->list_mcp_endpoints (self);
}

void
lc_bridge_call_mcp_async (LcBridge            *self,
                          const gchar         *endpoint_id,
                          JsonNode            *request,
                          GCancellable        *cancellable,
                          GAsyncReadyCallback  callback,
                          gpointer             user_data)
{
    LcBridgeInterface *iface;

    g_return_if_fail (LC_IS_BRIDGE (self));
    g_return_if_fail (endpoint_id != NULL);
    g_return_if_fail (request != NULL);
    iface = LC_BRIDGE_GET_IFACE (self);
    g_return_if_fail (iface->call_mcp_async != NULL);
    iface->call_mcp_async (self, endpoint_id, request,
                           cancellable, callback, user_data);
}

JsonNode *
lc_bridge_call_mcp_finish (LcBridge      *self,
                           GAsyncResult  *result,
                           GError       **error)
{
    LcBridgeInterface *iface;

    g_return_val_if_fail (LC_IS_BRIDGE (self), NULL);
    g_return_val_if_fail (G_IS_ASYNC_RESULT (result), NULL);
    iface = LC_BRIDGE_GET_IFACE (self);
    g_return_val_if_fail (iface->call_mcp_finish != NULL, NULL);
    return iface->call_mcp_finish (self, result, error);
}

void
lc_bridge_disconnect_async (LcBridge            *self,
                            GCancellable        *cancellable,
                            GAsyncReadyCallback  callback,
                            gpointer             user_data)
{
    LcBridgeInterface *iface;

    g_return_if_fail (LC_IS_BRIDGE (self));
    iface = LC_BRIDGE_GET_IFACE (self);
    g_return_if_fail (iface->disconnect_async != NULL);
    iface->disconnect_async (self, cancellable, callback, user_data);
}

gboolean
lc_bridge_disconnect_finish (LcBridge      *self,
                             GAsyncResult  *result,
                             GError       **error)
{
    LcBridgeInterface *iface;

    g_return_val_if_fail (LC_IS_BRIDGE (self), FALSE);
    g_return_val_if_fail (G_IS_ASYNC_RESULT (result), FALSE);
    iface = LC_BRIDGE_GET_IFACE (self);
    g_return_val_if_fail (iface->disconnect_finish != NULL, FALSE);
    return iface->disconnect_finish (self, result, error);
}

/* ── helpers usable by implementations to emit signals ─────────────── */

void
lc_bridge_emit_mcp_endpoints_changed (LcBridge *self)
{
    g_return_if_fail (LC_IS_BRIDGE (self));
    g_signal_emit (self, signals[SIG_MCP_ENDPOINTS_CHANGED], 0);
}

void
lc_bridge_emit_disconnected (LcBridge *self)
{
    g_return_if_fail (LC_IS_BRIDGE (self));
    g_signal_emit (self, signals[SIG_DISCONNECTED], 0);
}

void
lc_bridge_emit_error (LcBridge *self, GError *error)
{
    g_return_if_fail (LC_IS_BRIDGE (self));
    g_return_if_fail (error != NULL);
    g_signal_emit (self, signals[SIG_ERROR], 0, error);
}
