/*
 * lc-room-config.c - Boxed type for per-room configuration
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

/**
 * _LcRoomConfig:
 *
 * Private structure holding per-room configuration. This is a simple
 * boxed type -- no GObject overhead.
 */
struct _LcRoomConfig {
    gchar         *room_id;
    gchar         *model;             /* nullable: per-room model override     */
    gchar         *routing_profile;   /* nullable: per-room routing profile    */
    gchar         *effort_level;      /* nullable: per-room effort override    */
    LcAudioConfig *audio_override;    /* nullable: per-room audio override     */
    gboolean       progress_enabled;  /* send "still working" messages         */
    guint          progress_interval; /* seconds between progress messages     */
};

G_DEFINE_BOXED_TYPE(LcRoomConfig, lc_room_config,
                    lc_room_config_copy,
                    lc_room_config_free)

/**
 * lc_room_config_new:
 * @room_id: the Matrix room ID
 * @model: (nullable): AI model override, or %NULL for global model
 *
 * Creates a new per-room configuration entry. All string parameters
 * are copied internally.
 *
 * Returns: (transfer full): a newly allocated #LcRoomConfig
 */
LcRoomConfig *
lc_room_config_new(
    const gchar *room_id,
    const gchar *model,
    const gchar *routing_profile,
    const gchar *effort_level,
    const LcAudioConfig *audio_override,
    gboolean     progress_enabled,
    guint        progress_interval
){
    LcRoomConfig *rc;

    g_return_val_if_fail(room_id != NULL, NULL);

    rc = g_slice_new0(LcRoomConfig);
    rc->room_id           = g_strdup(room_id);
    rc->model             = g_strdup(model);
    rc->routing_profile   = g_strdup(routing_profile);
    rc->effort_level      = g_strdup(effort_level);
    rc->audio_override    = audio_override != NULL
                              ? lc_audio_config_copy(audio_override) : NULL;
    rc->progress_enabled  = progress_enabled;
    rc->progress_interval = progress_interval > 0 ? progress_interval : 300;

    return rc;
}

/**
 * lc_room_config_copy:
 * @rc: an #LcRoomConfig
 *
 * Creates a deep copy of @rc.
 *
 * Returns: (transfer full): a new #LcRoomConfig identical to @rc
 */
LcRoomConfig *
lc_room_config_copy(const LcRoomConfig *rc)
{
    g_return_val_if_fail(rc != NULL, NULL);
    return lc_room_config_new(rc->room_id, rc->model, rc->routing_profile,
                              rc->effort_level, rc->audio_override,
                              rc->progress_enabled, rc->progress_interval);
}

/**
 * lc_room_config_free:
 * @rc: (nullable): an #LcRoomConfig, or %NULL
 *
 * Frees all memory associated with @rc. Safe to call with %NULL.
 */
void
lc_room_config_free(LcRoomConfig *rc)
{
    if (rc == NULL)
        return;

    g_free(rc->room_id);
    g_free(rc->model);
    g_free(rc->routing_profile);
    g_free(rc->effort_level);
    if (rc->audio_override != NULL)
        lc_audio_config_free(rc->audio_override);
    g_slice_free(LcRoomConfig, rc);
}

/**
 * lc_room_config_get_room_id:
 * @rc: an #LcRoomConfig
 *
 * Returns the Matrix room ID.
 *
 * Returns: (transfer none): the room ID
 */
const gchar *
lc_room_config_get_room_id(const LcRoomConfig *rc)
{
    g_return_val_if_fail(rc != NULL, NULL);
    return rc->room_id;
}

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
lc_room_config_get_model(const LcRoomConfig *rc)
{
    g_return_val_if_fail(rc != NULL, NULL);
    return rc->model;
}

const gchar *
lc_room_config_get_effort_level(const LcRoomConfig *rc)
{
    g_return_val_if_fail(rc != NULL, NULL);
    return rc->effort_level;
}

const gchar *
lc_room_config_get_routing_profile(const LcRoomConfig *rc)
{
    g_return_val_if_fail(rc != NULL, NULL);
    return rc->routing_profile;
}

const LcAudioConfig *
lc_room_config_get_audio_override(const LcRoomConfig *rc)
{
    g_return_val_if_fail(rc != NULL, NULL);
    return rc->audio_override;
}

gboolean
lc_room_config_get_progress_enabled(const LcRoomConfig *rc)
{
    g_return_val_if_fail(rc != NULL, TRUE);
    return rc->progress_enabled;
}

guint
lc_room_config_get_progress_interval(const LcRoomConfig *rc)
{
    g_return_val_if_fail(rc != NULL, 300);
    return rc->progress_interval;
}
