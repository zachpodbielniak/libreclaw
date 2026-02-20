/*
 * lc-channel-info.h - Boxed type for channel metadata
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

#define LC_TYPE_CHANNEL_INFO (lc_channel_info_get_type())

GType lc_channel_info_get_type(void) G_GNUC_CONST;

/**
 * lc_channel_info_new:
 * @id: the unique channel identifier
 * @display_name: the human-readable channel name
 * @connected: whether the channel is currently connected
 * @capabilities: bitmask of #LcChannelCapability flags
 *
 * Creates a new #LcChannelInfo snapshot capturing the current metadata
 * of a channel. This is a lightweight, immutable boxed type suitable
 * for passing channel state across API boundaries.
 *
 * Returns: (transfer full): a new #LcChannelInfo
 */
LcChannelInfo *
lc_channel_info_new(
    const gchar        *id,
    const gchar        *display_name,
    gboolean            connected,
    LcChannelCapability capabilities
);

/**
 * lc_channel_info_copy:
 * @info: an #LcChannelInfo
 *
 * Creates a deep copy of the given channel info.
 *
 * Returns: (transfer full): a copy of @info
 */
LcChannelInfo * lc_channel_info_copy(const LcChannelInfo *info);

/**
 * lc_channel_info_free:
 * @info: (nullable): an #LcChannelInfo
 *
 * Frees the memory associated with a channel info. If @info is %NULL,
 * this function does nothing.
 */
void            lc_channel_info_free(LcChannelInfo *info);

/**
 * lc_channel_info_get_id:
 * @info: an #LcChannelInfo
 *
 * Retrieves the unique identifier of the channel.
 *
 * Returns: (transfer none): the channel identifier
 */
const gchar *   lc_channel_info_get_id(const LcChannelInfo *info);

/**
 * lc_channel_info_get_display_name:
 * @info: an #LcChannelInfo
 *
 * Retrieves the human-readable display name of the channel.
 *
 * Returns: (transfer none): the display name
 */
const gchar *   lc_channel_info_get_display_name(const LcChannelInfo *info);

/**
 * lc_channel_info_get_connected:
 * @info: an #LcChannelInfo
 *
 * Returns whether the channel was connected at the time this info
 * snapshot was created.
 *
 * Returns: %TRUE if the channel was connected
 */
gboolean        lc_channel_info_get_connected(const LcChannelInfo *info);

/**
 * lc_channel_info_get_capabilities:
 * @info: an #LcChannelInfo
 *
 * Returns the capability flags that were captured when this info
 * snapshot was created.
 *
 * Returns: a bitmask of #LcChannelCapability flags
 */
LcChannelCapability lc_channel_info_get_capabilities(const LcChannelInfo *info);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LcChannelInfo, lc_channel_info_free)

G_END_DECLS
