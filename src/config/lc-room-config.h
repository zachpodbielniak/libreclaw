/*
 * lc-room-config.h - Boxed type for per-room configuration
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

#define LC_TYPE_ROOM_CONFIG (lc_room_config_get_type())

GType lc_room_config_get_type(void) G_GNUC_CONST;

/**
 * lc_room_config_new:
 * @room_id: the Matrix room ID (e.g. "!abc:server.com")
 * @model: (nullable): AI model override for this room, or %NULL
 *   to use the global model
 * @routing_profile: (nullable): routing profile override
 * @audio_override: (nullable): audio config override for this room
 *
 * Creates a new per-room configuration entry.
 *
 * Returns: (transfer full): a new #LcRoomConfig
 */
LcRoomConfig *
lc_room_config_new(
    const gchar *room_id,
    const gchar *model,
    const gchar *routing_profile,
    const LcAudioConfig *audio_override
);

/**
 * lc_room_config_copy:
 * @rc: an #LcRoomConfig
 *
 * Creates a deep copy of @rc.
 *
 * Returns: (transfer full): a copy of @rc
 */
LcRoomConfig *
lc_room_config_copy(const LcRoomConfig *rc);

/**
 * lc_room_config_free:
 * @rc: (nullable): an #LcRoomConfig, or %NULL
 *
 * Frees the memory associated with @rc. If @rc is %NULL, this
 * function does nothing.
 */
void
lc_room_config_free(LcRoomConfig *rc);

/**
 * lc_room_config_get_room_id:
 * @rc: an #LcRoomConfig
 *
 * Returns the Matrix room ID.
 *
 * Returns: (transfer none): the room ID
 */
const gchar *
lc_room_config_get_room_id(const LcRoomConfig *rc);

/**
 * lc_room_config_get_model:
 * @rc: an #LcRoomConfig
 *
 * Returns the per-room model override, or %NULL if the room should
 * use the global model configured in the AI section.
 *
 * Returns: (transfer none) (nullable): the model identifier
 */
const gchar *
lc_room_config_get_model(const LcRoomConfig *rc);

/**
 * lc_room_config_get_routing_profile:
 * @rc: an #LcRoomConfig
 *
 * Returns the per-room routing profile override, or %NULL if the room
 * should use the global default routing profile.
 *
 * Returns: (transfer none) (nullable): the profile string
 */
const gchar *
lc_room_config_get_routing_profile(const LcRoomConfig *rc);

/**
 * lc_room_config_get_audio_override:
 * @rc: an #LcRoomConfig
 *
 * Returns the per-room audio config override, or %NULL if the room
 * should inherit from the channel or global audio config.
 *
 * Returns: (transfer none) (nullable): the audio config override
 */
const LcAudioConfig *
lc_room_config_get_audio_override(const LcRoomConfig *rc);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LcRoomConfig, lc_room_config_free)

G_END_DECLS
