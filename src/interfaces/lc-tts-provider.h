/*
 * lc-tts-provider.h - Interface for text-to-speech providers
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * LcTtsProvider is a GObject interface that defines the contract for
 * text-to-speech synthesis.  Concrete backends (e.g. ElevenLabs,
 * piper via command pipe) implement this interface so the audio
 * pipeline remains provider-agnostic.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>
#include <gio/gio.h>

G_BEGIN_DECLS

#define LC_TYPE_TTS_PROVIDER (lc_tts_provider_get_type())
G_DECLARE_INTERFACE(LcTtsProvider, lc_tts_provider, LC, TTS_PROVIDER, GObject)

/**
 * LcTtsProviderInterface:
 * @parent_iface: the parent interface
 * @get_name: returns the provider identifier (e.g. "elevenlabs")
 * @get_supported_voices: returns a %NULL-terminated array of voice names
 * @get_output_mime_type: returns the MIME type of produced audio
 * @synthesize_async: begins an asynchronous synthesis
 * @synthesize_finish: completes the synthesis, returning audio bytes
 *
 * The virtual table for the #LcTtsProvider interface.
 */
struct _LcTtsProviderInterface {
    GTypeInterface parent_iface;

    const gchar *         (*get_name)             (LcTtsProvider *self);
    const gchar * const * (*get_supported_voices) (LcTtsProvider *self);
    const gchar *         (*get_output_mime_type)  (LcTtsProvider *self);

    void     (*synthesize_async)  (LcTtsProvider       *self,
                                   const gchar         *text,
                                   const gchar         *voice,
                                   GHashTable          *options,
                                   GCancellable        *cancellable,
                                   GAsyncReadyCallback  callback,
                                   gpointer             user_data);
    GBytes * (*synthesize_finish) (LcTtsProvider  *self,
                                   GAsyncResult   *result,
                                   GError        **error);

    /*< private >*/
    gpointer _reserved[8];
};

/* ---- Convenience wrappers ---- */

const gchar *         lc_tts_provider_get_name(LcTtsProvider *self);
const gchar * const * lc_tts_provider_get_supported_voices(LcTtsProvider *self);
const gchar *         lc_tts_provider_get_output_mime_type(LcTtsProvider *self);

void     lc_tts_provider_synthesize_async(LcTtsProvider       *self,
                                          const gchar         *text,
                                          const gchar         *voice,
                                          GHashTable          *options,
                                          GCancellable        *cancellable,
                                          GAsyncReadyCallback  callback,
                                          gpointer             user_data);
GBytes * lc_tts_provider_synthesize_finish(LcTtsProvider  *self,
                                           GAsyncResult   *result,
                                           GError        **error);

G_END_DECLS
