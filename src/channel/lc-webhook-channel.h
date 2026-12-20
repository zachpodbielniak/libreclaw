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
 * lc_webhook_channel_set_bind_address:
 * @self: a #LcWebhookChannel
 * @address: (nullable): an IP address to listen on, or %NULL for every
 *   interface
 *
 * Says where the listener binds.
 *
 * The default is every interface, which is what this has always done --
 * but bearer tokens were the only thing between the open internet and an
 * endpoint that can run a shell command, and a deployment behind a
 * reverse proxy or on a private interface had no way to say so.
 *
 * An address that is not an IP address is an error at connect time
 * rather than a fall back to every interface: a listener that ignored
 * where it was told to bind and started anyway is running somewhere
 * nobody knows about.
 */
void
lc_webhook_channel_set_bind_address(
    LcWebhookChannel *self,
    const gchar      *address
);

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

/**
 * LC_WEBHOOK_BODY_MAX_DEFAULT:
 *
 * The default request body cap of an #LcWebhookChannel, in bytes.
 *
 * Since: 0.45.0
 */
#define LC_WEBHOOK_BODY_MAX_DEFAULT (1024 * 1024)

/**
 * lc_webhook_channel_set_max_body:
 * @self: an #LcWebhookChannel
 * @max_body: the largest request body accepted, in bytes; 0 for no cap
 *
 * Sets the request body cap.  A body declared larger is answered 413
 * before it is read and before authentication.
 *
 * Since: 0.45.0
 */
void
lc_webhook_channel_set_max_body(
    LcWebhookChannel *self,
    gsize             max_body
);

G_END_DECLS
