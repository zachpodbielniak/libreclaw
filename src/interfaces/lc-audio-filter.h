/*
 * lc-audio-filter.h - Interface for audio processing plugin hooks
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * LcAudioFilter is a GObject interface that allows plugins to
 * intercept audio at each stage of the STT/TTS pipeline.  All
 * virtual methods are optional; a %NULL vfunc is treated as a
 * pass-through (no modification).
 *
 * Filters run in priority order (lower values first), matching
 * the convention used by #LcMessageFilter.
 *
 * Threads: every vfunc is called on a worker thread, never the main
 * loop -- transcription has always run on one, and synthesis does
 * since VENTURE #285 -- and two calls may run at once when two rooms
 * are answered together.  A filter must not touch main-thread-only
 * state (GTK, an object owned by the main loop) from a vfunc; hand
 * such work back with g_main_context_invoke().
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

#define LC_TYPE_AUDIO_FILTER (lc_audio_filter_get_type())
G_DECLARE_INTERFACE(LcAudioFilter, lc_audio_filter, LC, AUDIO_FILTER, GObject)

/**
 * LcAudioFilterInterface:
 * @parent_iface: the parent interface
 * @before_transcribe: intercept audio before STT. Return replacement
 *   #GBytes, or %NULL to skip STT entirely for this message.
 * @after_transcribe: intercept text after STT. Return replacement
 *   string, or %NULL to discard the transcription.
 * @before_synthesize: intercept text before TTS. Return replacement
 *   string, or %NULL to skip TTS for this response.
 * @after_synthesize: intercept audio after TTS. Return replacement
 *   #GBytes, or %NULL to suppress sending audio.
 * @get_priority: return the filter priority (lower = runs first).
 *   Default is 100.
 *
 * The virtual table for the #LcAudioFilter interface.
 */
struct _LcAudioFilterInterface {
    GTypeInterface parent_iface;

    GBytes * (*before_transcribe) (LcAudioFilter *self,
                                   GBytes        *audio_data,
                                   const gchar   *mime_type,
                                   const gchar   *channel_id,
                                   const gchar   *room_id,
                                   const gchar   *sender_id);

    gchar *  (*after_transcribe)  (LcAudioFilter *self,
                                   const gchar   *transcribed_text,
                                   const gchar   *channel_id,
                                   const gchar   *room_id,
                                   const gchar   *sender_id);

    gchar *  (*before_synthesize) (LcAudioFilter *self,
                                   const gchar   *text,
                                   const gchar   *voice,
                                   const gchar   *channel_id,
                                   const gchar   *room_id);

    GBytes * (*after_synthesize)  (LcAudioFilter *self,
                                   GBytes        *audio_data,
                                   const gchar   *mime_type,
                                   const gchar   *channel_id,
                                   const gchar   *room_id);

    gint     (*get_priority)      (LcAudioFilter *self);

    /*< private >*/
    gpointer _reserved[8];
};

/* ---- Convenience wrappers ---- */

GBytes * lc_audio_filter_before_transcribe(LcAudioFilter *self,
                                           GBytes        *audio_data,
                                           const gchar   *mime_type,
                                           const gchar   *channel_id,
                                           const gchar   *room_id,
                                           const gchar   *sender_id);

gchar *  lc_audio_filter_after_transcribe(LcAudioFilter *self,
                                          const gchar   *transcribed_text,
                                          const gchar   *channel_id,
                                          const gchar   *room_id,
                                          const gchar   *sender_id);

gchar *  lc_audio_filter_before_synthesize(LcAudioFilter *self,
                                           const gchar   *text,
                                           const gchar   *voice,
                                           const gchar   *channel_id,
                                           const gchar   *room_id);

GBytes * lc_audio_filter_after_synthesize(LcAudioFilter *self,
                                          GBytes        *audio_data,
                                          const gchar   *mime_type,
                                          const gchar   *channel_id,
                                          const gchar   *room_id);

gint     lc_audio_filter_get_priority(LcAudioFilter *self);

G_END_DECLS
