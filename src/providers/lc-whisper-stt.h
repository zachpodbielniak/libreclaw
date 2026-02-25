/*
 * lc-whisper-stt.h - OpenAI Whisper STT provider
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * LcWhisperStt is a concrete implementation of #LcSttProvider that
 * sends audio to the OpenAI Whisper API (or any compatible endpoint)
 * for speech-to-text transcription.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

#define LC_TYPE_WHISPER_STT (lc_whisper_stt_get_type())
G_DECLARE_FINAL_TYPE(LcWhisperStt, lc_whisper_stt,
                     LC, WHISPER_STT, GObject)

/**
 * lc_whisper_stt_new:
 * @api_key_env: (nullable): environment variable holding the API key,
 *   defaults to "OPENAI_API_KEY"
 * @model: (nullable): Whisper model name, defaults to "whisper-1"
 * @base_url: (nullable): API base URL, defaults to
 *   "https://api.openai.com/v1"
 *
 * Creates a new #LcWhisperStt provider.
 *
 * Returns: (transfer full): a new #LcWhisperStt
 */
LcWhisperStt *
lc_whisper_stt_new(const gchar *api_key_env,
                   const gchar *model,
                   const gchar *base_url);

G_END_DECLS
