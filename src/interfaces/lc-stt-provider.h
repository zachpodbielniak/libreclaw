/*
 * lc-stt-provider.h - Interface for speech-to-text providers
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * LcSttProvider is a GObject interface that defines the contract for
 * speech-to-text transcription.  Concrete backends (e.g. OpenAI
 * Whisper, whisper.cpp, whisper-cli) implement this interface so
 * the audio pipeline remains provider-agnostic.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>
#include <gio/gio.h>

G_BEGIN_DECLS

#define LC_TYPE_STT_PROVIDER (lc_stt_provider_get_type())
G_DECLARE_INTERFACE(LcSttProvider, lc_stt_provider, LC, STT_PROVIDER, GObject)

/**
 * LcSttProviderInterface:
 * @parent_iface: the parent interface
 * @get_name: returns the provider identifier (e.g. "whisper")
 * @get_supported_formats: returns a %NULL-terminated array of MIME types
 * @transcribe_async: begins an asynchronous transcription
 * @transcribe_finish: completes the transcription, returning text
 *
 * The virtual table for the #LcSttProvider interface.
 */
struct _LcSttProviderInterface {
    GTypeInterface parent_iface;

    const gchar *         (*get_name)              (LcSttProvider *self);
    const gchar * const * (*get_supported_formats) (LcSttProvider *self);

    void    (*transcribe_async)  (LcSttProvider       *self,
                                  GBytes              *audio_data,
                                  const gchar         *mime_type,
                                  GHashTable          *options,
                                  GCancellable        *cancellable,
                                  GAsyncReadyCallback  callback,
                                  gpointer             user_data);
    gchar * (*transcribe_finish) (LcSttProvider  *self,
                                  GAsyncResult   *result,
                                  GError        **error);

    /*< private >*/
    gpointer _reserved[8];
};

/* ---- Convenience wrappers ---- */

const gchar *         lc_stt_provider_get_name(LcSttProvider *self);
const gchar * const * lc_stt_provider_get_supported_formats(LcSttProvider *self);

void    lc_stt_provider_transcribe_async(LcSttProvider       *self,
                                         GBytes              *audio_data,
                                         const gchar         *mime_type,
                                         GHashTable          *options,
                                         GCancellable        *cancellable,
                                         GAsyncReadyCallback  callback,
                                         gpointer             user_data);
gchar * lc_stt_provider_transcribe_finish(LcSttProvider  *self,
                                          GAsyncResult   *result,
                                          GError        **error);

G_END_DECLS
