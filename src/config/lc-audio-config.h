/*
 * lc-audio-config.h - Boxed type for audio (STT/TTS) configuration
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * LcAudioConfig holds the settings for speech-to-text (STT) and
 * text-to-speech (TTS) processing.  Fields use tri-state integers
 * (-1 = inherit, 0 = disabled, 1 = enabled) so that per-channel and
 * per-room overrides can selectively replace individual settings
 * while inheriting the rest from a parent configuration.
 *
 * Use lc_audio_config_merge() to combine a base config with an
 * override: non-default fields in the override replace the base.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

#define LC_TYPE_AUDIO_CONFIG (lc_audio_config_get_type())

/**
 * LC_AUDIO_CONFIG_INHERIT:
 *
 * Sentinel value for tri-state enabled fields meaning "inherit from
 * the parent configuration level".
 */
#define LC_AUDIO_CONFIG_INHERIT (-1)

GType lc_audio_config_get_type(void) G_GNUC_CONST;

/**
 * lc_audio_config_new:
 * @stt_enabled: tri-state (-1 = inherit, 0 = disabled, 1 = enabled)
 * @stt_provider_name: (nullable): STT provider name (e.g. "whisper")
 * @tts_enabled: tri-state (-1 = inherit, 0 = disabled, 1 = enabled)
 * @tts_provider_name: (nullable): TTS provider name (e.g. "elevenlabs")
 * @tts_voice: (nullable): default TTS voice name
 * @stt_options: (nullable): provider-specific STT options (string->string)
 * @tts_options: (nullable): provider-specific TTS options (string->string)
 *
 * Creates a new #LcAudioConfig.  All strings and hash tables are
 * deep-copied.
 *
 * Returns: (transfer full): a new #LcAudioConfig
 */
LcAudioConfig *
lc_audio_config_new(
    gint         stt_enabled,
    const gchar *stt_provider_name,
    gint         tts_enabled,
    const gchar *tts_provider_name,
    const gchar *tts_voice,
    GHashTable  *stt_options,
    GHashTable  *tts_options
);

LcAudioConfig * lc_audio_config_copy(const LcAudioConfig *ac);
void            lc_audio_config_free(LcAudioConfig *ac);

/**
 * lc_audio_config_merge:
 * @base: (nullable): the base configuration
 * @override: (nullable): the override configuration
 *
 * Merges two configurations.  Fields in @override that are non-NULL
 * or not equal to %LC_AUDIO_CONFIG_INHERIT replace the corresponding
 * fields from @base.  If either argument is %NULL the other is
 * returned as a copy.  If both are %NULL, returns %NULL.
 *
 * Returns: (transfer full) (nullable): a new merged #LcAudioConfig
 */
LcAudioConfig *
lc_audio_config_merge(const LcAudioConfig *base,
                      const LcAudioConfig *override);

gint         lc_audio_config_get_stt_enabled(const LcAudioConfig *ac);
const gchar *lc_audio_config_get_stt_provider_name(const LcAudioConfig *ac);
gint         lc_audio_config_get_tts_enabled(const LcAudioConfig *ac);
const gchar *lc_audio_config_get_tts_provider_name(const LcAudioConfig *ac);
const gchar *lc_audio_config_get_tts_voice(const LcAudioConfig *ac);
/**
 * lc_audio_config_get_stt_options:
 * @ac: the instance to query
 *
 * Returns: (transfer none) (element-type utf8 utf8): the borrowed value; valid while the instance is unchanged
 */
GHashTable  *lc_audio_config_get_stt_options(const LcAudioConfig *ac);
/**
 * lc_audio_config_get_tts_options:
 * @ac: the instance to query
 *
 * Returns: (transfer none) (element-type utf8 utf8): the borrowed value; valid while the instance is unchanged
 */
GHashTable  *lc_audio_config_get_tts_options(const LcAudioConfig *ac);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LcAudioConfig, lc_audio_config_free)

G_END_DECLS
