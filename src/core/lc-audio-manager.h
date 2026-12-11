/*
 * lc-audio-manager.h - Audio pipeline manager for STT/TTS
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * LcAudioManager coordinates STT and TTS providers, maintains the
 * provider registry, runs the audio filter chain, and provides
 * high-level convenience methods for inbound transcription and
 * outbound synthesis.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>
#include <gio/gio.h>

G_BEGIN_DECLS

#define LC_TYPE_AUDIO_MANAGER (lc_audio_manager_get_type())
G_DECLARE_FINAL_TYPE(LcAudioManager, lc_audio_manager,
                     LC, AUDIO_MANAGER, GObject)

/**
 * lc_audio_manager_new:
 * @config: (nullable): the audio configuration; may be %NULL to
 *   create a disabled manager
 *
 * Creates a new #LcAudioManager with the given resolved config.
 *
 * Returns: (transfer full): a new #LcAudioManager
 */
LcAudioManager * lc_audio_manager_new(const LcAudioConfig *config);

/* ---- Provider registration ---- */

void lc_audio_manager_register_stt(LcAudioManager *self,
                                   LcSttProvider  *provider);
void lc_audio_manager_register_tts(LcAudioManager *self,
                                   LcTtsProvider  *provider);

/* ---- Provider lookup ---- */

/**
 * lc_audio_manager_get_stt:
 * @self: the instance to query
 * @name: the provider name
 *
 * Returns: (transfer none) (nullable): the borrowed value; valid while the instance is unchanged
 */
LcSttProvider * lc_audio_manager_get_stt(LcAudioManager *self,
                                         const gchar    *name);
/**
 * lc_audio_manager_get_tts:
 * @self: the instance to query
 * @name: the provider name
 *
 * Returns: (transfer none) (nullable): the borrowed value; valid while the instance is unchanged
 */
LcTtsProvider * lc_audio_manager_get_tts(LcAudioManager *self,
                                         const gchar    *name);

/**
 * lc_audio_manager_get_default_stt:
 * @self: the instance to query
 *
 * Returns: (transfer none) (nullable): the borrowed value; valid while the instance is unchanged
 */
LcSttProvider * lc_audio_manager_get_default_stt(LcAudioManager *self);
/**
 * lc_audio_manager_get_default_tts:
 * @self: the instance to query
 *
 * Returns: (transfer none) (nullable): the borrowed value; valid while the instance is unchanged
 */
LcTtsProvider * lc_audio_manager_get_default_tts(LcAudioManager *self);

/* ---- Audio filter chain ---- */

void lc_audio_manager_add_filter(LcAudioManager *self,
                                 LcAudioFilter  *filter);

/* ---- High-level operations ---- */

/**
 * lc_audio_manager_transcribe_sync:
 * @self: an #LcAudioManager
 * @audio_data: raw audio bytes
 * @mime_type: MIME type of the audio (e.g. "audio/ogg")
 * @channel_id: (nullable): channel for filter context
 * @room_id: (nullable): room for filter context
 * @sender_id: (nullable): sender for filter context
 * @stt_override: (nullable): provider name override from $OVERRIDE
 * @error: return location for a #GError, or %NULL
 *
 * Synchronous transcription: runs the audio filter chain, calls the
 * STT provider, runs post-transcription filters and hooks.
 *
 * Returns: (transfer full) (nullable): the transcribed text, or
 *   %NULL on error or if blocked by a filter
 */
gchar *
lc_audio_manager_transcribe_sync(LcAudioManager  *self,
                                 GBytes          *audio_data,
                                 const gchar     *mime_type,
                                 const gchar     *channel_id,
                                 const gchar     *room_id,
                                 const gchar     *sender_id,
                                 const gchar     *stt_override,
                                 GError         **error);

/**
 * lc_audio_manager_synthesize_sync:
 * @self: an #LcAudioManager
 * @text: the text to synthesize
 * @channel_id: (nullable): channel for filter context
 * @room_id: (nullable): room for filter context
 * @tts_override: (nullable): provider name override from $OVERRIDE
 * @voice_override: (nullable): voice override from $OVERRIDE
 * @out_mime_type: (out) (transfer full) (nullable): the MIME type
 *   of the returned audio data
 * @error: return location for a #GError, or %NULL
 *
 * Synchronous synthesis: runs the audio filter chain, calls the
 * TTS provider, runs post-synthesis filters and hooks.
 *
 * This blocks for as long as the provider takes (up to the sync
 * timeout) and then runs ffmpeg, so call it from a worker thread,
 * never the main loop.  It waits on a #GMainContext of its own, pushed
 * as the calling thread's default, and is safe to call from several
 * threads at once.
 *
 * Returns: (transfer full) (nullable): the synthesized audio bytes,
 *   or %NULL on error or if blocked by a filter
 */
GBytes *
lc_audio_manager_synthesize_sync(LcAudioManager  *self,
                                 const gchar     *text,
                                 const gchar     *channel_id,
                                 const gchar     *room_id,
                                 const gchar     *tts_override,
                                 const gchar     *voice_override,
                                 gchar          **out_mime_type,
                                 GError         **error);

/* ---- Sync deadline ---- */

/**
 * lc_audio_manager_set_sync_timeout_ms:
 * @self: an #LcAudioManager
 * @timeout_ms: the deadline in milliseconds (must be > 0)
 *
 * Sets the maximum time the synchronous transcribe/synthesize calls
 * will wait for the underlying provider before cancelling the request
 * and returning with %LC_ERROR_TTS_FAILED / %LC_ERROR_STT_FAILED.
 *
 * The default is 30000 ms (30 s).  Prevents the response thread from
 * stalling indefinitely when the TTS/STT server is unreachable.
 */
void lc_audio_manager_set_sync_timeout_ms(LcAudioManager *self,
                                          gint            timeout_ms);

/**
 * lc_audio_manager_get_sync_timeout_ms:
 * @self: an #LcAudioManager
 *
 * Returns: the current sync deadline in milliseconds.
 */
gint lc_audio_manager_get_sync_timeout_ms(LcAudioManager *self);

/* ---- Query state ---- */

gboolean lc_audio_manager_is_stt_enabled(LcAudioManager *self);
gboolean lc_audio_manager_is_tts_enabled(LcAudioManager *self);

G_END_DECLS
