/*
 * lc-command-tts.h - Local command-based TTS provider
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * Pipes text to a local command (e.g. piper, espeak) via stdin
 * and captures audio from stdout.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

#define LC_TYPE_COMMAND_TTS (lc_command_tts_get_type())
G_DECLARE_FINAL_TYPE(LcCommandTts, lc_command_tts,
                     LC, COMMAND_TTS, GObject)

/**
 * lc_command_tts_new:
 * @command: the command to execute (e.g. "piper --model /path/model.onnx
 *   --output-raw")
 * @output_mime_type: (nullable): MIME type of the output audio,
 *   defaults to "audio/wav"
 *
 * The command receives text on stdin and must produce audio on stdout.
 *
 * Returns: (transfer full): a new #LcCommandTts
 */
LcCommandTts *
lc_command_tts_new(const gchar *command,
                   const gchar *output_mime_type);

G_END_DECLS
