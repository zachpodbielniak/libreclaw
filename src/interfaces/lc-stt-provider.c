/*
 * lc-stt-provider.c - Interface for speech-to-text providers
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

static void
lc_stt_provider_default_init(LcSttProviderInterface *iface)
{
    (void)iface;
}

G_DEFINE_INTERFACE(LcSttProvider, lc_stt_provider, G_TYPE_OBJECT)

/* ================================================================= */
/* Convenience wrappers                                               */
/* ================================================================= */

const gchar *
lc_stt_provider_get_name(LcSttProvider *self)
{
    LcSttProviderInterface *iface;

    g_return_val_if_fail(LC_IS_STT_PROVIDER(self), NULL);

    iface = LC_STT_PROVIDER_GET_IFACE(self);
    g_return_val_if_fail(iface->get_name != NULL, NULL);

    return iface->get_name(self);
}

const gchar * const *
lc_stt_provider_get_supported_formats(LcSttProvider *self)
{
    LcSttProviderInterface *iface;

    g_return_val_if_fail(LC_IS_STT_PROVIDER(self), NULL);

    iface = LC_STT_PROVIDER_GET_IFACE(self);
    if (iface->get_supported_formats == NULL)
        return NULL;

    return iface->get_supported_formats(self);
}

void
lc_stt_provider_transcribe_async(LcSttProvider       *self,
                                 GBytes              *audio_data,
                                 const gchar         *mime_type,
                                 GHashTable          *options,
                                 GCancellable        *cancellable,
                                 GAsyncReadyCallback  callback,
                                 gpointer             user_data)
{
    LcSttProviderInterface *iface;

    g_return_if_fail(LC_IS_STT_PROVIDER(self));
    g_return_if_fail(audio_data != NULL);

    iface = LC_STT_PROVIDER_GET_IFACE(self);
    g_return_if_fail(iface->transcribe_async != NULL);

    iface->transcribe_async(self, audio_data, mime_type, options,
                            cancellable, callback, user_data);
}

gchar *
lc_stt_provider_transcribe_finish(LcSttProvider  *self,
                                  GAsyncResult   *result,
                                  GError        **error)
{
    LcSttProviderInterface *iface;

    g_return_val_if_fail(LC_IS_STT_PROVIDER(self), NULL);
    g_return_val_if_fail(G_IS_ASYNC_RESULT(result), NULL);

    iface = LC_STT_PROVIDER_GET_IFACE(self);
    g_return_val_if_fail(iface->transcribe_finish != NULL, NULL);

    return iface->transcribe_finish(self, result, error);
}
