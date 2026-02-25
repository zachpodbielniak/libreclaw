/*
 * lc-tts-provider.c - Interface for text-to-speech providers
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

static void
lc_tts_provider_default_init(LcTtsProviderInterface *iface)
{
    (void)iface;
}

G_DEFINE_INTERFACE(LcTtsProvider, lc_tts_provider, G_TYPE_OBJECT)

/* ================================================================= */
/* Convenience wrappers                                               */
/* ================================================================= */

const gchar *
lc_tts_provider_get_name(LcTtsProvider *self)
{
    LcTtsProviderInterface *iface;

    g_return_val_if_fail(LC_IS_TTS_PROVIDER(self), NULL);

    iface = LC_TTS_PROVIDER_GET_IFACE(self);
    g_return_val_if_fail(iface->get_name != NULL, NULL);

    return iface->get_name(self);
}

const gchar * const *
lc_tts_provider_get_supported_voices(LcTtsProvider *self)
{
    LcTtsProviderInterface *iface;

    g_return_val_if_fail(LC_IS_TTS_PROVIDER(self), NULL);

    iface = LC_TTS_PROVIDER_GET_IFACE(self);
    if (iface->get_supported_voices == NULL)
        return NULL;

    return iface->get_supported_voices(self);
}

const gchar *
lc_tts_provider_get_output_mime_type(LcTtsProvider *self)
{
    LcTtsProviderInterface *iface;

    g_return_val_if_fail(LC_IS_TTS_PROVIDER(self), NULL);

    iface = LC_TTS_PROVIDER_GET_IFACE(self);
    if (iface->get_output_mime_type == NULL)
        return "audio/mpeg";

    return iface->get_output_mime_type(self);
}

void
lc_tts_provider_synthesize_async(LcTtsProvider       *self,
                                 const gchar         *text,
                                 const gchar         *voice,
                                 GHashTable          *options,
                                 GCancellable        *cancellable,
                                 GAsyncReadyCallback  callback,
                                 gpointer             user_data)
{
    LcTtsProviderInterface *iface;

    g_return_if_fail(LC_IS_TTS_PROVIDER(self));
    g_return_if_fail(text != NULL);

    iface = LC_TTS_PROVIDER_GET_IFACE(self);
    g_return_if_fail(iface->synthesize_async != NULL);

    iface->synthesize_async(self, text, voice, options,
                            cancellable, callback, user_data);
}

GBytes *
lc_tts_provider_synthesize_finish(LcTtsProvider  *self,
                                  GAsyncResult   *result,
                                  GError        **error)
{
    LcTtsProviderInterface *iface;

    g_return_val_if_fail(LC_IS_TTS_PROVIDER(self), NULL);
    g_return_val_if_fail(G_IS_ASYNC_RESULT(result), NULL);

    iface = LC_TTS_PROVIDER_GET_IFACE(self);
    g_return_val_if_fail(iface->synthesize_finish != NULL, NULL);

    return iface->synthesize_finish(self, result, error);
}
