/*
 * lc-audio-filter.c - Interface for audio processing plugin hooks
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

static gint
default_get_priority(LcAudioFilter *self)
{
    (void)self;
    return 100;
}

static void
lc_audio_filter_default_init(LcAudioFilterInterface *iface)
{
    iface->get_priority = default_get_priority;
}

G_DEFINE_INTERFACE(LcAudioFilter, lc_audio_filter, G_TYPE_OBJECT)

/* ================================================================= */
/* Convenience wrappers                                               */
/* ================================================================= */

GBytes *
lc_audio_filter_before_transcribe(LcAudioFilter *self,
                                  GBytes        *audio_data,
                                  const gchar   *mime_type,
                                  const gchar   *channel_id,
                                  const gchar   *room_id,
                                  const gchar   *sender_id)
{
    LcAudioFilterInterface *iface;

    g_return_val_if_fail(LC_IS_AUDIO_FILTER(self), NULL);

    iface = LC_AUDIO_FILTER_GET_IFACE(self);
    if (iface->before_transcribe == NULL)
        return g_bytes_ref(audio_data);

    return iface->before_transcribe(self, audio_data, mime_type,
                                    channel_id, room_id, sender_id);
}

gchar *
lc_audio_filter_after_transcribe(LcAudioFilter *self,
                                 const gchar   *transcribed_text,
                                 const gchar   *channel_id,
                                 const gchar   *room_id,
                                 const gchar   *sender_id)
{
    LcAudioFilterInterface *iface;

    g_return_val_if_fail(LC_IS_AUDIO_FILTER(self), NULL);

    iface = LC_AUDIO_FILTER_GET_IFACE(self);
    if (iface->after_transcribe == NULL)
        return g_strdup(transcribed_text);

    return iface->after_transcribe(self, transcribed_text,
                                   channel_id, room_id, sender_id);
}

gchar *
lc_audio_filter_before_synthesize(LcAudioFilter *self,
                                  const gchar   *text,
                                  const gchar   *voice,
                                  const gchar   *channel_id,
                                  const gchar   *room_id)
{
    LcAudioFilterInterface *iface;

    g_return_val_if_fail(LC_IS_AUDIO_FILTER(self), NULL);

    iface = LC_AUDIO_FILTER_GET_IFACE(self);
    if (iface->before_synthesize == NULL)
        return g_strdup(text);

    return iface->before_synthesize(self, text, voice, channel_id, room_id);
}

GBytes *
lc_audio_filter_after_synthesize(LcAudioFilter *self,
                                 GBytes        *audio_data,
                                 const gchar   *mime_type,
                                 const gchar   *channel_id,
                                 const gchar   *room_id)
{
    LcAudioFilterInterface *iface;

    g_return_val_if_fail(LC_IS_AUDIO_FILTER(self), NULL);

    iface = LC_AUDIO_FILTER_GET_IFACE(self);
    if (iface->after_synthesize == NULL)
        return g_bytes_ref(audio_data);

    return iface->after_synthesize(self, audio_data, mime_type,
                                   channel_id, room_id);
}

gint
lc_audio_filter_get_priority(LcAudioFilter *self)
{
    LcAudioFilterInterface *iface;

    g_return_val_if_fail(LC_IS_AUDIO_FILTER(self), 100);

    iface = LC_AUDIO_FILTER_GET_IFACE(self);
    g_return_val_if_fail(iface->get_priority != NULL, 100);

    return iface->get_priority(self);
}
