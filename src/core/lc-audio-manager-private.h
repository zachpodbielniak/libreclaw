/*
 * lc-audio-manager-private.h - A transcription that can be stopped
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Private to liblc: not installed, not in the GIR.
 */

#pragma once

#include "core/lc-audio-manager.h"

G_BEGIN_DECLS

/*
 * lc_audio_manager_transcribe_cancellable:
 * @cancellable: (nullable): ends the wait for the provider
 *
 * lc_audio_manager_transcribe_sync(), which @cancellable ends before the
 * time limit does, from any thread.  As that limit it tells the provider to
 * stop and returns when it has: one that does not listen keeps its worker.
 *
 * Returns: (transfer full) (nullable): the text
 */
gchar *lc_audio_manager_transcribe_cancellable(LcAudioManager  *self,
                                               GBytes          *audio_data,
                                               const gchar     *mime_type,
                                               const gchar     *channel_id,
                                               const gchar     *room_id,
                                               const gchar     *sender_id,
                                               const gchar     *stt_override,
                                               GCancellable    *cancellable,
                                               GError         **error);

G_END_DECLS
