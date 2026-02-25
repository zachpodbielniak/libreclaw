/*
 * lc-elevenlabs-tts.h - ElevenLabs TTS provider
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

#define LC_TYPE_ELEVENLABS_TTS (lc_elevenlabs_tts_get_type())
G_DECLARE_FINAL_TYPE(LcElevenlabsTts, lc_elevenlabs_tts,
                     LC, ELEVENLABS_TTS, GObject)

/**
 * lc_elevenlabs_tts_new:
 * @api_key_env: (nullable): env var holding API key, defaults to
 *   "ELEVENLABS_API_KEY"
 * @default_voice_id: (nullable): default voice ID
 * @model_id: (nullable): model ID, defaults to "eleven_monolingual_v1"
 *
 * Returns: (transfer full): a new #LcElevenlabsTts
 */
LcElevenlabsTts *
lc_elevenlabs_tts_new(const gchar *api_key_env,
                      const gchar *default_voice_id,
                      const gchar *model_id);

G_END_DECLS
