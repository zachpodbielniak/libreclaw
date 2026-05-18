/*
 * lc-bridge-tool-info.c - Bridge tool metadata boxed type
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "libreclaw.h"

struct _LcBridgeToolInfo
{
    gchar      *bridge_id;
    gchar      *endpoint_id;
    gchar      *tool_name;
    gchar      *description;
    JsonObject *input_schema;  /* nullable; ref-counted */
};

G_DEFINE_BOXED_TYPE (LcBridgeToolInfo, lc_bridge_tool_info,
                     lc_bridge_tool_info_copy,
                     lc_bridge_tool_info_free)

LcBridgeToolInfo *
lc_bridge_tool_info_new (const gchar *bridge_id,
                         const gchar *endpoint_id,
                         const gchar *tool_name,
                         const gchar *description,
                         JsonObject  *input_schema)
{
    LcBridgeToolInfo *info;

    g_return_val_if_fail (bridge_id   != NULL, NULL);
    g_return_val_if_fail (endpoint_id != NULL, NULL);
    g_return_val_if_fail (tool_name   != NULL, NULL);

    info = g_new0 (LcBridgeToolInfo, 1);
    info->bridge_id    = g_strdup (bridge_id);
    info->endpoint_id  = g_strdup (endpoint_id);
    info->tool_name    = g_strdup (tool_name);
    info->description  = g_strdup (description);
    info->input_schema = (input_schema != NULL)
                            ? json_object_ref (input_schema)
                            : NULL;
    return info;
}

LcBridgeToolInfo *
lc_bridge_tool_info_copy (const LcBridgeToolInfo *info)
{
    if (info == NULL)
        return NULL;
    return lc_bridge_tool_info_new (info->bridge_id,
                                     info->endpoint_id,
                                     info->tool_name,
                                     info->description,
                                     info->input_schema);
}

void
lc_bridge_tool_info_free (LcBridgeToolInfo *info)
{
    if (info == NULL)
        return;
    g_free (info->bridge_id);
    g_free (info->endpoint_id);
    g_free (info->tool_name);
    g_free (info->description);
    g_clear_pointer (&info->input_schema, json_object_unref);
    g_free (info);
}

#define GETTER_STR(field)                                              \
    const gchar *                                                       \
    lc_bridge_tool_info_get_##field (const LcBridgeToolInfo *info)      \
    {                                                                   \
        g_return_val_if_fail (info != NULL, NULL);                      \
        return info->field;                                             \
    }

GETTER_STR (bridge_id)
GETTER_STR (endpoint_id)
GETTER_STR (tool_name)
GETTER_STR (description)

#undef GETTER_STR

JsonObject *
lc_bridge_tool_info_get_input_schema (const LcBridgeToolInfo *info)
{
    g_return_val_if_fail (info != NULL, NULL);
    return info->input_schema;
}

gchar *
lc_bridge_tool_info_get_qualified_name (const LcBridgeToolInfo *info)
{
    g_return_val_if_fail (info != NULL, NULL);
    return g_strdup_printf ("%s__%s__%s",
                            info->bridge_id,
                            info->endpoint_id,
                            info->tool_name);
}
