/*
 * lc-http-tts.h - Generic HTTP TTS provider
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * Calls any HTTP endpoint that accepts a JSON body with a text field
 * and returns raw audio bytes. Works with Qwen-TTS, Coqui, Bark,
 * Piper, or any compatible TTS daemon.
 *
 * Config example:
 *   audio:
 *     tts:
 *       enabled: true
 *       provider: http
 *       options:
 *         url: "http://apogee:8080/synthesize"
 *         method: "POST"              # optional, default POST
 *         text_field: "text"          # optional, default "text"
 *         output_mime_type: "audio/wav"
 *         api_key_env: "TTS_API_KEY"  # optional
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

#define LC_TYPE_HTTP_TTS (lc_http_tts_get_type())
G_DECLARE_FINAL_TYPE(LcHttpTts, lc_http_tts, LC, HTTP_TTS, GObject)

/**
 * lc_http_tts_new:
 * @url: the HTTP endpoint to POST to (required)
 * @method: (nullable): HTTP method, defaults to "POST"
 * @text_field: (nullable): JSON field name for the text, defaults to "text"
 * @output_mime_type: (nullable): MIME type of returned audio, defaults to
 *   "audio/wav"
 * @api_key_env: (nullable): environment variable holding the API key; if set,
 *   its value is sent as a Bearer token in the Authorization header
 *
 * Creates a new generic HTTP TTS provider. The provider POSTs
 * @c {"<text_field>": "<text>"} to @url and returns the raw response
 * bytes as synthesized audio.
 *
 * Returns: (transfer full): a new #LcHttpTts
 */
LcHttpTts *
lc_http_tts_new(const gchar *url,
                const gchar *method,
                const gchar *text_field,
                const gchar *output_mime_type,
                const gchar *api_key_env);

G_END_DECLS
