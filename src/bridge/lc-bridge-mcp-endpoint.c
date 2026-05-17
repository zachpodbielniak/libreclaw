/*
 * lc-bridge-mcp-endpoint.c - Endpoint metadata boxed type impl
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "libreclaw.h"

#include <string.h>

struct _LcBridgeMcpEndpointInfo
{
    gchar *endpoint_id;
    gchar *display_name;
    gint   tool_count;
    gint   resource_count;
    gint   prompt_count;
    gint64 last_seen;        /* g_get_monotonic_time () */
};

G_DEFINE_BOXED_TYPE (LcBridgeMcpEndpointInfo, lc_bridge_mcp_endpoint_info,
                     lc_bridge_mcp_endpoint_info_copy,
                     lc_bridge_mcp_endpoint_info_free)

LcBridgeMcpEndpointInfo *
lc_bridge_mcp_endpoint_info_new (const gchar *endpoint_id,
                                 const gchar *display_name,
                                 gint         tool_count,
                                 gint         resource_count,
                                 gint         prompt_count)
{
    LcBridgeMcpEndpointInfo *info;

    g_return_val_if_fail (endpoint_id != NULL, NULL);

    info = g_new0 (LcBridgeMcpEndpointInfo, 1);
    info->endpoint_id    = g_strdup (endpoint_id);
    info->display_name   = g_strdup (display_name != NULL ? display_name
                                                          : endpoint_id);
    info->tool_count     = tool_count;
    info->resource_count = resource_count;
    info->prompt_count   = prompt_count;
    info->last_seen      = g_get_monotonic_time ();
    return info;
}

LcBridgeMcpEndpointInfo *
lc_bridge_mcp_endpoint_info_copy (const LcBridgeMcpEndpointInfo *info)
{
    LcBridgeMcpEndpointInfo *copy;

    if (info == NULL)
        return NULL;
    copy = g_new0 (LcBridgeMcpEndpointInfo, 1);
    copy->endpoint_id    = g_strdup (info->endpoint_id);
    copy->display_name   = g_strdup (info->display_name);
    copy->tool_count     = info->tool_count;
    copy->resource_count = info->resource_count;
    copy->prompt_count   = info->prompt_count;
    copy->last_seen      = info->last_seen;
    return copy;
}

void
lc_bridge_mcp_endpoint_info_free (LcBridgeMcpEndpointInfo *info)
{
    if (info == NULL)
        return;
    g_free (info->endpoint_id);
    g_free (info->display_name);
    g_free (info);
}

#define GETTER_STR(field) \
    const gchar *                                                            \
    lc_bridge_mcp_endpoint_info_get_##field                                  \
        (const LcBridgeMcpEndpointInfo *info)                                \
    {                                                                        \
        g_return_val_if_fail (info != NULL, NULL);                           \
        return info->field;                                                  \
    }

#define GETTER_INT(field, type) \
    type                                                                     \
    lc_bridge_mcp_endpoint_info_get_##field                                  \
        (const LcBridgeMcpEndpointInfo *info)                                \
    {                                                                        \
        g_return_val_if_fail (info != NULL, (type) -1);                      \
        return info->field;                                                  \
    }

GETTER_STR (endpoint_id)
GETTER_STR (display_name)
GETTER_INT (tool_count,     gint)
GETTER_INT (resource_count, gint)
GETTER_INT (prompt_count,   gint)
GETTER_INT (last_seen,      gint64)

#undef GETTER_STR
#undef GETTER_INT

void
lc_bridge_mcp_endpoint_info_touch (LcBridgeMcpEndpointInfo *info)
{
    g_return_if_fail (info != NULL);
    info->last_seen = g_get_monotonic_time ();
}
