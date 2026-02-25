/*
 * lc-audio-config.c - Boxed type for audio (STT/TTS) configuration
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

struct _LcAudioConfig {
    gint         stt_enabled;        /* -1=inherit, 0=false, 1=true */
    gchar       *stt_provider_name;  /* e.g. "whisper", "whisper-cpp" */
    gint         tts_enabled;        /* -1=inherit, 0=false, 1=true */
    gchar       *tts_provider_name;  /* e.g. "elevenlabs", "command" */
    gchar       *tts_voice;          /* e.g. "rachel", nullable */
    GHashTable  *stt_options;        /* string->string, nullable */
    GHashTable  *tts_options;        /* string->string, nullable */
};

G_DEFINE_BOXED_TYPE(LcAudioConfig, lc_audio_config,
                    lc_audio_config_copy,
                    lc_audio_config_free)

static GHashTable *
copy_string_hash(GHashTable *src)
{
    GHashTable     *dst;
    GHashTableIter  iter;
    gpointer        k, v;

    if (src == NULL)
        return NULL;

    dst = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    g_hash_table_iter_init(&iter, src);
    while (g_hash_table_iter_next(&iter, &k, &v))
        g_hash_table_insert(dst, g_strdup((gchar *)k), g_strdup((gchar *)v));

    return dst;
}

LcAudioConfig *
lc_audio_config_new(
    gint         stt_enabled,
    const gchar *stt_provider_name,
    gint         tts_enabled,
    const gchar *tts_provider_name,
    const gchar *tts_voice,
    GHashTable  *stt_options,
    GHashTable  *tts_options
){
    LcAudioConfig *ac;

    ac = g_slice_new0(LcAudioConfig);
    ac->stt_enabled       = stt_enabled;
    ac->stt_provider_name = g_strdup(stt_provider_name);
    ac->tts_enabled       = tts_enabled;
    ac->tts_provider_name = g_strdup(tts_provider_name);
    ac->tts_voice         = g_strdup(tts_voice);
    ac->stt_options       = copy_string_hash(stt_options);
    ac->tts_options       = copy_string_hash(tts_options);

    return ac;
}

LcAudioConfig *
lc_audio_config_copy(const LcAudioConfig *ac)
{
    if (ac == NULL)
        return NULL;

    return lc_audio_config_new(
        ac->stt_enabled,
        ac->stt_provider_name,
        ac->tts_enabled,
        ac->tts_provider_name,
        ac->tts_voice,
        ac->stt_options,
        ac->tts_options
    );
}

void
lc_audio_config_free(LcAudioConfig *ac)
{
    if (ac == NULL)
        return;

    g_free(ac->stt_provider_name);
    g_free(ac->tts_provider_name);
    g_free(ac->tts_voice);
    if (ac->stt_options != NULL)
        g_hash_table_unref(ac->stt_options);
    if (ac->tts_options != NULL)
        g_hash_table_unref(ac->tts_options);
    g_slice_free(LcAudioConfig, ac);
}

/**
 * merge_options:
 *
 * Merge two option hash tables.  Keys from @override replace keys
 * from @base.  If both are %NULL returns %NULL.
 */
static GHashTable *
merge_options(GHashTable *base, GHashTable *override)
{
    GHashTable     *merged;
    GHashTableIter  iter;
    gpointer        k, v;

    if (base == NULL && override == NULL)
        return NULL;

    merged = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);

    if (base != NULL) {
        g_hash_table_iter_init(&iter, base);
        while (g_hash_table_iter_next(&iter, &k, &v))
            g_hash_table_insert(merged, g_strdup((gchar *)k),
                                g_strdup((gchar *)v));
    }
    if (override != NULL) {
        g_hash_table_iter_init(&iter, override);
        while (g_hash_table_iter_next(&iter, &k, &v))
            g_hash_table_insert(merged, g_strdup((gchar *)k),
                                g_strdup((gchar *)v));
    }

    return merged;
}

LcAudioConfig *
lc_audio_config_merge(const LcAudioConfig *base,
                      const LcAudioConfig *override)
{
    LcAudioConfig *merged;

    if (base == NULL && override == NULL)
        return NULL;
    if (base == NULL)
        return lc_audio_config_copy(override);
    if (override == NULL)
        return lc_audio_config_copy(base);

    merged = g_slice_new0(LcAudioConfig);

    merged->stt_enabled = (override->stt_enabled != LC_AUDIO_CONFIG_INHERIT)
                            ? override->stt_enabled
                            : base->stt_enabled;

    merged->stt_provider_name = g_strdup(
        override->stt_provider_name != NULL
            ? override->stt_provider_name
            : base->stt_provider_name);

    merged->tts_enabled = (override->tts_enabled != LC_AUDIO_CONFIG_INHERIT)
                            ? override->tts_enabled
                            : base->tts_enabled;

    merged->tts_provider_name = g_strdup(
        override->tts_provider_name != NULL
            ? override->tts_provider_name
            : base->tts_provider_name);

    merged->tts_voice = g_strdup(
        override->tts_voice != NULL
            ? override->tts_voice
            : base->tts_voice);

    merged->stt_options = merge_options(base->stt_options,
                                        override->stt_options);
    merged->tts_options = merge_options(base->tts_options,
                                        override->tts_options);

    return merged;
}

/* ---- getters ---- */

gint
lc_audio_config_get_stt_enabled(const LcAudioConfig *ac)
{
    g_return_val_if_fail(ac != NULL, LC_AUDIO_CONFIG_INHERIT);
    return ac->stt_enabled;
}

const gchar *
lc_audio_config_get_stt_provider_name(const LcAudioConfig *ac)
{
    g_return_val_if_fail(ac != NULL, NULL);
    return ac->stt_provider_name;
}

gint
lc_audio_config_get_tts_enabled(const LcAudioConfig *ac)
{
    g_return_val_if_fail(ac != NULL, LC_AUDIO_CONFIG_INHERIT);
    return ac->tts_enabled;
}

const gchar *
lc_audio_config_get_tts_provider_name(const LcAudioConfig *ac)
{
    g_return_val_if_fail(ac != NULL, NULL);
    return ac->tts_provider_name;
}

const gchar *
lc_audio_config_get_tts_voice(const LcAudioConfig *ac)
{
    g_return_val_if_fail(ac != NULL, NULL);
    return ac->tts_voice;
}

GHashTable *
lc_audio_config_get_stt_options(const LcAudioConfig *ac)
{
    g_return_val_if_fail(ac != NULL, NULL);
    return ac->stt_options;
}

GHashTable *
lc_audio_config_get_tts_options(const LcAudioConfig *ac)
{
    g_return_val_if_fail(ac != NULL, NULL);
    return ac->tts_options;
}
