/*
 * lc-bridge-mcp-endpoint.h - Boxed metadata for a tunneled MCP endpoint
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * A bridge client may expose multiple MCP servers behind a single
 * carrier (e.g. cmacs's own MCP socket plus a sub-process MCP server
 * for another tool host).  LcBridgeMcpEndpointInfo carries the
 * lightweight metadata the server side needs to enumerate them for
 * humans without having to hold the live McpClient.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

#define LC_TYPE_BRIDGE_MCP_ENDPOINT_INFO \
    (lc_bridge_mcp_endpoint_info_get_type ())

typedef struct _LcBridgeMcpEndpointInfo LcBridgeMcpEndpointInfo;

GType lc_bridge_mcp_endpoint_info_get_type (void) G_GNUC_CONST;

/**
 * lc_bridge_mcp_endpoint_info_new:
 * @endpoint_id: stable id used to address the endpoint on the wire
 * @display_name: (nullable): human-readable name; defaults to @endpoint_id
 * @tool_count: number of tools the endpoint exposes (-1 if unknown)
 * @resource_count: number of resources (-1 if unknown)
 * @prompt_count: number of prompts (-1 if unknown)
 *
 * Allocates a new endpoint metadata record.  All strings are copied.
 * The @last_seen field is initialised to the current monotonic time.
 *
 * Returns: (transfer full): a new #LcBridgeMcpEndpointInfo
 */
LcBridgeMcpEndpointInfo *
lc_bridge_mcp_endpoint_info_new (const gchar *endpoint_id,
                                 const gchar *display_name,
                                 gint         tool_count,
                                 gint         resource_count,
                                 gint         prompt_count);

LcBridgeMcpEndpointInfo *
lc_bridge_mcp_endpoint_info_copy (const LcBridgeMcpEndpointInfo *info);

void
lc_bridge_mcp_endpoint_info_free (LcBridgeMcpEndpointInfo *info);

const gchar *
lc_bridge_mcp_endpoint_info_get_endpoint_id   (const LcBridgeMcpEndpointInfo *info);

const gchar *
lc_bridge_mcp_endpoint_info_get_display_name  (const LcBridgeMcpEndpointInfo *info);

gint
lc_bridge_mcp_endpoint_info_get_tool_count    (const LcBridgeMcpEndpointInfo *info);

gint
lc_bridge_mcp_endpoint_info_get_resource_count(const LcBridgeMcpEndpointInfo *info);

gint
lc_bridge_mcp_endpoint_info_get_prompt_count  (const LcBridgeMcpEndpointInfo *info);

gint64
lc_bridge_mcp_endpoint_info_get_last_seen     (const LcBridgeMcpEndpointInfo *info);

/**
 * lc_bridge_mcp_endpoint_info_touch:
 * @info: the endpoint info to refresh
 *
 * Updates @info's last-seen timestamp to the current monotonic time.
 * Called when a frame is observed on the endpoint.
 */
void
lc_bridge_mcp_endpoint_info_touch (LcBridgeMcpEndpointInfo *info);

G_DEFINE_AUTOPTR_CLEANUP_FUNC (LcBridgeMcpEndpointInfo,
                               lc_bridge_mcp_endpoint_info_free)

G_END_DECLS
