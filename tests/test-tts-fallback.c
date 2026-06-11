/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-tts-fallback.c - Regression test for TTS-failure text fallback.
 *
 * When TTS synthesis fails, the outbound text response must still be
 * delivered and clearly annotated so the user knows audio was dropped.
 * lc_outbound_message_mark_tts_failed() appends a visible notice to the
 * plain body and (if set) the HTML body without otherwise mutating the
 * message.
 */

#include "libreclaw.h"
#include <string.h>

static void
test_mark_tts_failed_appends_to_body(void)
{
    LcOutboundMessage *msg;
    const gchar       *body;

    msg = lc_outbound_message_new(
        "matrix", "!room:example", NULL,
        "hello world", NULL, NULL);

    lc_outbound_message_mark_tts_failed(msg, "timed out");

    body = lc_outbound_message_get_body(msg);
    g_assert_nonnull(body);
    g_assert_nonnull(strstr(body, "hello world"));
    g_assert_nonnull(strstr(body, "TTS"));
    g_assert_nonnull(strstr(body, "failed"));
    g_assert_nonnull(strstr(body, "timed out"));

    lc_outbound_message_free(msg);
}

static void
test_mark_tts_failed_appends_to_html_body(void)
{
    LcOutboundMessage *msg;
    const gchar       *html;

    msg = lc_outbound_message_new(
        "matrix", "!room:example", NULL,
        "hi", "<p>hi</p>", NULL);

    lc_outbound_message_mark_tts_failed(msg, NULL);

    html = lc_outbound_message_get_html_body(msg);
    g_assert_nonnull(html);
    g_assert_nonnull(strstr(html, "<p>hi</p>"));
    g_assert_nonnull(strstr(html, "TTS"));

    lc_outbound_message_free(msg);
}

static void
test_mark_tts_failed_null_reason_ok(void)
{
    LcOutboundMessage *msg;

    msg = lc_outbound_message_new(
        "matrix", "!room:example", NULL,
        "x", NULL, NULL);

    /* Must not crash when reason is NULL. */
    lc_outbound_message_mark_tts_failed(msg, NULL);

    g_assert_nonnull(strstr(lc_outbound_message_get_body(msg), "TTS"));

    lc_outbound_message_free(msg);
}

int
main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/tts-fallback/body",
                    test_mark_tts_failed_appends_to_body);
    g_test_add_func("/tts-fallback/html-body",
                    test_mark_tts_failed_appends_to_html_body);
    g_test_add_func("/tts-fallback/null-reason",
                    test_mark_tts_failed_null_reason_ok);

    return g_test_run();
}
