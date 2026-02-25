/*
 * lc-whisper-cpp-stt.h - whisper.cpp HTTP server STT provider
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

#define LC_TYPE_WHISPER_CPP_STT (lc_whisper_cpp_stt_get_type())
G_DECLARE_FINAL_TYPE(LcWhisperCppStt, lc_whisper_cpp_stt,
                     LC, WHISPER_CPP_STT, GObject)

/**
 * lc_whisper_cpp_stt_new:
 * @host: (nullable): server hostname, defaults to "localhost"
 * @port: server port, 0 defaults to 8080
 * @language: (nullable): language code for transcription
 * @translate: whether to translate to English
 *
 * Returns: (transfer full): a new #LcWhisperCppStt
 */
LcWhisperCppStt *
lc_whisper_cpp_stt_new(const gchar *host,
                       guint        port,
                       const gchar *language,
                       gboolean     translate);

G_END_DECLS
