/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-webhook-channel.c - Unit tests for LcWebhookChannel
 */

#include "libreclaw.h"

/**
 * test_webhook_channel_new:
 *
 * Creates a webhook channel and verifies basic properties.
 */
static void
test_webhook_channel_new(void)
{
    LcWebhookChannel *ch;

    ch = lc_webhook_channel_new(9100);
    g_assert_nonnull(ch);
    g_assert_true(LC_IS_WEBHOOK_CHANNEL(ch));

    /* Implements LcChannel interface */
    g_assert_true(LC_IS_CHANNEL(ch));

    /* Not connected until connect_async */
    g_assert_false(lc_channel_is_connected(LC_CHANNEL(ch)));

    /* Channel ID and display name */
    g_assert_cmpstr(lc_channel_get_id(LC_CHANNEL(ch)), ==, "webhook");
    g_assert_cmpstr(lc_channel_get_display_name(LC_CHANNEL(ch)), ==, "Webhook");

    g_object_unref(ch);
}

/**
 * test_webhook_channel_add_endpoint:
 *
 * Tests adding endpoints to a webhook channel.
 */
static void
test_webhook_channel_add_endpoint(void)
{
    LcWebhookChannel *ch;
    LcWebhookEndpoint *ep;
    GPtrArray *rooms;
    GPtrArray *targets;

    ch = lc_webhook_channel_new(9100);

    rooms = g_ptr_array_new_with_free_func(g_free);
    g_ptr_array_add(rooms, g_strdup("!room:ex.com"));

    targets = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_webhook_target_free);
    g_ptr_array_add(targets, lc_webhook_target_new("matrix", rooms, NULL));

    ep = lc_webhook_endpoint_new(
        "test-ep", "/webhook/test", targets,
        "raw", NULL, NULL, NULL
    );

    /* Should not crash */
    lc_webhook_channel_add_endpoint(ch, ep);

    g_ptr_array_unref(rooms);
    g_ptr_array_unref(targets);
    lc_webhook_endpoint_free(ep);
    g_object_unref(ch);
}

/**
 * test_webhook_channel_set_credentials:
 *
 * Tests setting the credentials file path.
 */
static void
test_webhook_channel_set_credentials(void)
{
    LcWebhookChannel *ch;

    ch = lc_webhook_channel_new(9100);

    /* Should not crash */
    lc_webhook_channel_set_credentials_file(ch, "/path/to/creds.yaml");
    lc_webhook_channel_set_credentials_file(ch, NULL);

    g_object_unref(ch);
}

/**
 * test_webhook_channel_send_noop:
 *
 * Tests that send_message_async succeeds immediately (input-only channel).
 */
static void
test_webhook_channel_send_noop_cb(
    GObject      *source,
    GAsyncResult *res,
    gpointer      user_data
){
    LcChannel *ch = LC_CHANNEL(source);
    gboolean  *done = (gboolean *)user_data;
    GError    *error = NULL;
    gboolean   ok;

    ok = lc_channel_send_message_finish(ch, res, &error);
    g_assert_no_error(error);
    g_assert_true(ok);

    *done = TRUE;
}

static void
test_webhook_channel_send_noop(void)
{
    LcWebhookChannel *ch;
    LcOutboundMessage *msg;
    gboolean done = FALSE;

    ch = lc_webhook_channel_new(9100);

    msg = lc_outbound_message_new("webhook", NULL, NULL,
                                   "test body", NULL, NULL);

    lc_channel_send_message_async(LC_CHANNEL(ch), msg, NULL,
                                   test_webhook_channel_send_noop_cb, &done);

    /* Process pending main loop events so the GTask completes */
    while (!done)
        g_main_context_iteration(NULL, FALSE);

    lc_outbound_message_free(msg);
    g_object_unref(ch);
}

/* ========================================================================= */
/* main                                                                      */
/* ========================================================================= */

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/webhook-channel/new",
                    test_webhook_channel_new);
    g_test_add_func("/webhook-channel/add-endpoint",
                    test_webhook_channel_add_endpoint);
    g_test_add_func("/webhook-channel/set-credentials",
                    test_webhook_channel_set_credentials);
    g_test_add_func("/webhook-channel/send-noop",
                    test_webhook_channel_send_noop);

    return g_test_run();
}
