/*
 * lc-webhook-channel.h - HTTP webhook channel implementation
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

#define LC_TYPE_WEBHOOK_CHANNEL (lc_webhook_channel_get_type())

G_DECLARE_FINAL_TYPE(LcWebhookChannel, lc_webhook_channel,
                     LC, WEBHOOK_CHANNEL, GObject)

/**
 * lc_webhook_channel_new:
 * @port: the TCP port to listen on
 *
 * Creates a new webhook channel that listens for HTTP POST requests.
 * The channel implements the #LcChannel interface but is input-only:
 * send_message_async is a no-op.
 *
 * Connect to the "request-received" signal to handle incoming webhook
 * requests. The signal provides the matched #LcWebhookEndpoint, the
 * request body, and the name of the token used for authentication.
 *
 * Returns: (transfer full): a new #LcWebhookChannel
 */
LcWebhookChannel *
lc_webhook_channel_new(guint port);

/**
 * lc_webhook_channel_set_credentials_file:
 * @self: an #LcWebhookChannel
 * @path: path to a YAML file containing bearer tokens
 *
 * Sets the default credentials file. Tokens are loaded from this
 * file during connect_async.
 */
void
lc_webhook_channel_set_credentials_file(
    LcWebhookChannel *self,
    const gchar      *path
);

/**
 * lc_webhook_channel_add_endpoint:
 * @self: an #LcWebhookChannel
 * @ep: the endpoint definition (copied internally)
 *
 * Registers a webhook endpoint. Each endpoint maps an HTTP path to
 * a processing mode and output target.
 */
void
lc_webhook_channel_add_endpoint(
    LcWebhookChannel  *self,
    LcWebhookEndpoint *ep
);

G_END_DECLS
