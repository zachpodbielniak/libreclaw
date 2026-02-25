/*
 * lc-whisper-cli-stt.h - whisper-cli subprocess STT provider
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

#define LC_TYPE_WHISPER_CLI_STT (lc_whisper_cli_stt_get_type())
G_DECLARE_FINAL_TYPE(LcWhisperCliStt, lc_whisper_cli_stt,
                     LC, WHISPER_CLI_STT, GObject)

/**
 * lc_whisper_cli_stt_new:
 * @binary: (nullable): path to whisper-cli binary, defaults to "whisper-cli"
 * @model: path to the .bin model file (required)
 * @language: (nullable): language code for transcription
 * @translate: whether to translate to English
 * @threads: number of threads (0 = whisper-cli default)
 *
 * Returns: (transfer full): a new #LcWhisperCliStt
 */
LcWhisperCliStt *
lc_whisper_cli_stt_new(const gchar *binary,
                       const gchar *model,
                       const gchar *language,
                       gboolean     translate,
                       guint        threads);

G_END_DECLS
