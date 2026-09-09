/*
 * lc-bridge-tool-registry.h - Aggregator for tools exposed by bridges
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * The registry holds the "global" view of every tool reachable
 * through every connected #LcBridge.  Tool names are namespaced as
 * "<bridge-id>__<endpoint>__<tool>" so two bridges that each expose
 * a tool literally called "save" don't collide.  LcSession consults
 * the registry when building the tool list it hands to ai-glib.
 *
 * The registry is a boxed type rather than a GObject because it has
 * no GObject-specific behaviour and we want to be able to copy a
 * snapshot cheaply for read-only consumers.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>
#include <gio/gio.h>
#include <json-glib/json-glib.h>

#include "lc-bridge.h"
#include "lc-bridge-tool-info.h"

G_BEGIN_DECLS

#define LC_TYPE_BRIDGE_TOOL_REGISTRY (lc_bridge_tool_registry_get_type ())

typedef struct _LcBridgeToolRegistry LcBridgeToolRegistry;

GType lc_bridge_tool_registry_get_type (void) G_GNUC_CONST;

LcBridgeToolRegistry * lc_bridge_tool_registry_new   (void);
LcBridgeToolRegistry * lc_bridge_tool_registry_ref   (LcBridgeToolRegistry *self);
void                   lc_bridge_tool_registry_unref (LcBridgeToolRegistry *self);

/**
 * lc_bridge_tool_registry_register_bridge:
 * @self: the registry
 * @bridge: (transfer none): an #LcBridge that has just connected
 *
 * Connects internal signal handlers so the registry tracks
 * endpoint-list changes and disconnect events for @bridge.  Safe to
 * call once per bridge instance.  Does not take a reference; the
 * caller (typically LcBridgeServer) keeps the bridge alive.
 */
void lc_bridge_tool_registry_register_bridge   (LcBridgeToolRegistry *self,
                                                LcBridge             *bridge);

/**
 * lc_bridge_tool_registry_unregister_bridge:
 * @self: the registry
 * @bridge: (transfer none): a previously registered bridge
 *
 * Forgets @bridge and removes any tools it had registered.
 */
void lc_bridge_tool_registry_unregister_bridge (LcBridgeToolRegistry *self,
                                                LcBridge             *bridge);

/**
 * lc_bridge_tool_registry_list_tools:
 * @self: the registry
 *
 * Returns the current aggregate tool list as a JSON array suitable
 * for handing to an AI provider.  Each element is an object with
 * "name", "description", "input_schema", and the bridge-id /
 * endpoint-id of origin.
 *
 * Returns: (transfer full): a freshly allocated JsonNode of array type
 */
JsonNode * lc_bridge_tool_registry_list_tools  (LcBridgeToolRegistry *self);

/**
 * lc_bridge_tool_registry_lookup_route:
 * @self: the registry
 * @namespaced_tool_name: the tool name as returned by
 *   lc_bridge_tool_registry_list_tools()
 * @out_endpoint_id: (out) (transfer none) (nullable): receives a
 *   borrowed pointer to the endpoint id within the bridge
 *
 * Routes a namespaced tool name back to the bridge + endpoint that
 * registered it.  Returns %NULL when no registered tool matches.
 *
 * Returns: (transfer none) (nullable): the responsible bridge
 */
LcBridge * lc_bridge_tool_registry_lookup_route (LcBridgeToolRegistry  *self,
                                                 const gchar           *namespaced_tool_name,
                                                 const gchar          **out_endpoint_id);

/**
 * LcBridgeToolRegistryChangedFn:
 * @registry: the registry that changed
 * @user_data: (closure): user data
 *
 * Notification fired when the registry's aggregate tool list changes.
 * Listeners may call lc_bridge_tool_registry_list_tools() to fetch
 * the new view.
 */
typedef void (*LcBridgeToolRegistryChangedFn) (LcBridgeToolRegistry *registry,
                                               gpointer              user_data);

/**
 * lc_bridge_tool_registry_add_listener:
 * @self: the registry
 * @fn: (scope forever) (closure user_data): a notification function
 * @user_data: user data
 *
 * Subscribes to "tools changed" notifications.  Returns a token used
 * by lc_bridge_tool_registry_remove_listener().  The boxed-type model
 * doesn't carry signals natively; this lightweight callback shim is
 * sufficient because the registry has exactly one consumer per
 * libreclaw process (LcSessionManager) and the registry is single-
 * threaded by virtue of running on LcApp's main context.
 *
 * Bindings retain the callback for process lifetime because this legacy
 * API has no destroy notification. C callers manage its lifetime explicitly.
 *
 * Returns: a non-zero opaque token
 */
gulong lc_bridge_tool_registry_add_listener (LcBridgeToolRegistry          *self,
                                             LcBridgeToolRegistryChangedFn  fn,
                                             gpointer                       user_data);

/**
 * lc_bridge_tool_registry_remove_listener:
 * @self: the registry
 * @token: the token returned by lc_bridge_tool_registry_add_listener()
 *
 * Removes a previously installed listener.  Silently ignored when
 * @token is unknown.
 */
void   lc_bridge_tool_registry_remove_listener (LcBridgeToolRegistry *self,
                                                gulong                token);

/**
 * lc_bridge_tool_registry_list_tools_live_async:
 * @self: the registry
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async) (closure user_data): completion callback
 * @user_data: callback user data
 *
 * Asynchronously fans out a `tools/list` JSON-RPC call to every
 * MCP endpoint on every currently-connected bridge, then aggregates
 * the responses into a flat list of #LcBridgeToolInfo records.
 * Each tool is qualified with its bridge id and endpoint id, so
 * two bridges that each expose a tool literally named `save` don't
 * collide in the consumer's view.
 *
 * Bridges that fail to respond (timeout, transport error,
 * `tools/list` not implemented) are skipped silently and contribute
 * nothing to the aggregate — one bridge erroring shouldn't take
 * down the whole REST endpoint.
 *
 * This is the function backing
 * `GET /api/v1/bridge/tools` and the bridge-mcp shim's startup
 * tool-list fetch.
 *
 * Since: 0.21.0
 */
void
lc_bridge_tool_registry_list_tools_live_async (
    LcBridgeToolRegistry *self,
    GCancellable         *cancellable,
    GAsyncReadyCallback   callback,
    gpointer              user_data);

/**
 * lc_bridge_tool_registry_list_tools_live_finish:
 * @self: the registry
 * @result: the #GAsyncResult
 * @error: (nullable): return location for a #GError
 *
 * Completes the async fan-out started by
 * lc_bridge_tool_registry_list_tools_live_async().  Returns a
 * freshly allocated #GList of #LcBridgeToolInfo (caller owns both
 * the list and the elements).
 *
 * Since: 0.21.0
 * Returns: (transfer full) (element-type LcBridgeToolInfo)
 *   (nullable): the aggregated tool list, or %NULL on error
 */
GList *
lc_bridge_tool_registry_list_tools_live_finish (
    LcBridgeToolRegistry *self,
    GAsyncResult         *result,
    GError              **error);

G_DEFINE_AUTOPTR_CLEANUP_FUNC (LcBridgeToolRegistry,
                               lc_bridge_tool_registry_unref)

G_END_DECLS
