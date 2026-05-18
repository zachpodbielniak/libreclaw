/*
 * lc-bridge-tool-info.h - Boxed type for an MCP tool exposed via a bridge
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * Each connected bridge exposes 0..N MCP endpoints, and each endpoint
 * exposes 0..M tools.  #LcBridgeToolInfo is the lightweight metadata
 * record for one such tool — the result of fanning out a `tools/list`
 * over all bridges and flattening the responses for the REST API
 * surface (`GET /api/v1/bridge/tools`) and for the bridge-mcp shim.
 *
 * Tool names are presented to consumers in a fully-qualified form
 * (`<bridge-id>__<endpoint-id>__<tool-name>`) so two bridges that
 * each expose a tool literally named `save` don't collide.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>
#include <json-glib/json-glib.h>

G_BEGIN_DECLS

#define LC_TYPE_BRIDGE_TOOL_INFO (lc_bridge_tool_info_get_type ())

typedef struct _LcBridgeToolInfo LcBridgeToolInfo;

GType lc_bridge_tool_info_get_type (void) G_GNUC_CONST;

/**
 * lc_bridge_tool_info_new:
 * @bridge_id: bridge id (e.g. `"bridge:cmacs-zach:1"`)
 * @endpoint_id: endpoint id within the bridge (e.g. `"cmacs"`)
 * @tool_name: the tool's local name as the remote registered it
 *   (e.g. `"cmacs-eval"`)
 * @description: (nullable): human-readable description
 * @input_schema: (nullable) (transfer none): JSON Schema of the tool's
 *   arguments object, as returned by the remote `tools/list`.  Deep-copied.
 *
 * Allocates a new tool-info record.  All strings and the schema are
 * deep-copied so the caller can free its references immediately.
 *
 * Since: 0.21.0
 * Returns: (transfer full): a new #LcBridgeToolInfo
 */
LcBridgeToolInfo *
lc_bridge_tool_info_new (const gchar *bridge_id,
                         const gchar *endpoint_id,
                         const gchar *tool_name,
                         const gchar *description,
                         JsonObject  *input_schema);

LcBridgeToolInfo *
lc_bridge_tool_info_copy (const LcBridgeToolInfo *info);

void
lc_bridge_tool_info_free (LcBridgeToolInfo *info);

/* ── getters ──────────────────────────────────────────────────────── */

/**
 * lc_bridge_tool_info_get_bridge_id:
 * @info: an #LcBridgeToolInfo
 *
 * Returns: (transfer none): the bridge id
 */
const gchar *
lc_bridge_tool_info_get_bridge_id   (const LcBridgeToolInfo *info);

/**
 * lc_bridge_tool_info_get_endpoint_id:
 * @info: an #LcBridgeToolInfo
 *
 * Returns: (transfer none): the endpoint id within the bridge
 */
const gchar *
lc_bridge_tool_info_get_endpoint_id (const LcBridgeToolInfo *info);

/**
 * lc_bridge_tool_info_get_tool_name:
 * @info: an #LcBridgeToolInfo
 *
 * Returns the tool's local name (as the remote registered it,
 * without bridge/endpoint namespacing).
 *
 * Returns: (transfer none): the local tool name
 */
const gchar *
lc_bridge_tool_info_get_tool_name   (const LcBridgeToolInfo *info);

/**
 * lc_bridge_tool_info_get_description:
 * @info: an #LcBridgeToolInfo
 *
 * Returns: (transfer none) (nullable): the description, or %NULL
 */
const gchar *
lc_bridge_tool_info_get_description (const LcBridgeToolInfo *info);

/**
 * lc_bridge_tool_info_get_input_schema:
 * @info: an #LcBridgeToolInfo
 *
 * Returns: (transfer none) (nullable): the JSON Schema #JsonObject
 *   for the tool's arguments, or %NULL if the remote didn't supply one
 */
JsonObject *
lc_bridge_tool_info_get_input_schema (const LcBridgeToolInfo *info);

/**
 * lc_bridge_tool_info_get_qualified_name:
 * @info: an #LcBridgeToolInfo
 *
 * Returns the fully-qualified tool name
 * (`"<bridge-id>__<endpoint-id>__<tool-name>"`) suitable for use in
 * the REST API surface and in MCP tool registration.  Computed on
 * demand from the components.
 *
 * Caller owns the returned string.
 *
 * Returns: (transfer full): the qualified name
 */
gchar *
lc_bridge_tool_info_get_qualified_name (const LcBridgeToolInfo *info);

G_DEFINE_AUTOPTR_CLEANUP_FUNC (LcBridgeToolInfo, lc_bridge_tool_info_free)

G_END_DECLS
