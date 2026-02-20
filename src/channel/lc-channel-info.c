/*
 * lc-channel-info.c - Boxed type for channel metadata
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

/**
 * LcChannelInfo:
 *
 * An immutable snapshot of a channel's metadata, containing its unique
 * identifier, human-readable display name, and connection state at the
 * time the snapshot was taken. This is a lightweight boxed type suitable
 * for passing across API boundaries.
 */
struct _LcChannelInfo
{
    gchar              *id;
    gchar              *display_name;
    gboolean            connected;
    LcChannelCapability capabilities;
};

G_DEFINE_BOXED_TYPE(LcChannelInfo, lc_channel_info,
                    lc_channel_info_copy, lc_channel_info_free)

/**
 * lc_channel_info_new:
 * @id: the unique channel identifier
 * @display_name: the human-readable channel name
 * @connected: whether the channel is currently connected
 * @capabilities: bitmask of #LcChannelCapability flags
 *
 * Creates a new #LcChannelInfo snapshot. All string arguments are
 * copied internally so the caller retains ownership of the originals.
 *
 * Returns: (transfer full): a new #LcChannelInfo
 */
LcChannelInfo *
lc_channel_info_new(
    const gchar        *id,
    const gchar        *display_name,
    gboolean            connected,
    LcChannelCapability capabilities
){
    LcChannelInfo *info;

    g_return_val_if_fail(id != NULL, NULL);
    g_return_val_if_fail(display_name != NULL, NULL);

    info = g_new0(LcChannelInfo, 1);
    info->id           = g_strdup(id);
    info->display_name = g_strdup(display_name);
    info->connected    = connected;
    info->capabilities = capabilities;

    return info;
}

/**
 * lc_channel_info_copy:
 * @info: an #LcChannelInfo
 *
 * Creates a deep copy of the given channel info.
 *
 * Returns: (transfer full): a copy of @info
 */
LcChannelInfo *
lc_channel_info_copy(const LcChannelInfo *info)
{
    g_return_val_if_fail(info != NULL, NULL);

    return lc_channel_info_new(info->id, info->display_name, info->connected,
                               info->capabilities);
}

/**
 * lc_channel_info_free:
 * @info: (nullable): an #LcChannelInfo
 *
 * Frees the memory associated with a channel info. If @info is %NULL,
 * this function does nothing.
 */
void
lc_channel_info_free(LcChannelInfo *info)
{
    if (info == NULL)
        return;

    g_free(info->id);
    g_free(info->display_name);
    g_free(info);
}

/**
 * lc_channel_info_get_id:
 * @info: an #LcChannelInfo
 *
 * Retrieves the unique identifier of the channel.
 *
 * Returns: (transfer none): the channel identifier
 */
const gchar *
lc_channel_info_get_id(const LcChannelInfo *info)
{
    g_return_val_if_fail(info != NULL, NULL);
    return info->id;
}

/**
 * lc_channel_info_get_display_name:
 * @info: an #LcChannelInfo
 *
 * Retrieves the human-readable display name of the channel.
 *
 * Returns: (transfer none): the display name
 */
const gchar *
lc_channel_info_get_display_name(const LcChannelInfo *info)
{
    g_return_val_if_fail(info != NULL, NULL);
    return info->display_name;
}

/**
 * lc_channel_info_get_connected:
 * @info: an #LcChannelInfo
 *
 * Returns whether the channel was connected at the time this info
 * snapshot was created.
 *
 * Returns: %TRUE if the channel was connected
 */
gboolean
lc_channel_info_get_connected(const LcChannelInfo *info)
{
    g_return_val_if_fail(info != NULL, FALSE);
    return info->connected;
}

/**
 * lc_channel_info_get_capabilities:
 * @info: an #LcChannelInfo
 *
 * Returns the capability flags that were captured when this info
 * snapshot was created.
 *
 * Returns: a bitmask of #LcChannelCapability flags
 */
LcChannelCapability
lc_channel_info_get_capabilities(const LcChannelInfo *info)
{
    g_return_val_if_fail(info != NULL, LC_CHANNEL_CAPABILITY_NONE);
    return info->capabilities;
}
