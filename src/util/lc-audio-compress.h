/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * lc-audio-compress.h - ffmpeg-based post-synthesis audio compressor.
 *
 * Chatterbox TTS emits 16-bit PCM WAV at ~2.5 MB per response.  This
 * helper re-encodes the audio through ffmpeg using the Opus codec inside
 * an OGG container, targeting 24 kbps, which brings the per-response
 * footprint down to a few KB.
 *
 * The caller receives a new GBytes containing the compressed audio and
 * must free it with g_bytes_unref().
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

/**
 * lc_audio_compress_to_opus:
 * @wav_audio: (nullable): PCM WAV audio to compress.
 * @error: (nullable): location to store a #GError on failure.
 *
 * Compresses @wav_audio to Opus/OGG via ffmpeg at 24 kbps.  The
 * function writes the input to a temporary file, spawns ffmpeg, reads
 * the result back, and removes the temp files before returning.
 *
 * Returns: (transfer full) (nullable): a newly-allocated #GBytes
 * containing the compressed OGG/Opus audio, or %NULL on error or when
 * @wav_audio is %NULL.
 */
GBytes *lc_audio_compress_to_opus(GBytes *wav_audio, GError **error);

G_END_DECLS
