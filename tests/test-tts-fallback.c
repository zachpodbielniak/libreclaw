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

static void
test_mark_tts_failed_empty_reason_omits_cause(void)
{
    /* An empty-string reason must behave like NULL: the notice appears
     * but with no ": <reason>" cause tail. */
    LcOutboundMessage *msg;
    const gchar       *body;

    msg = lc_outbound_message_new(
        "matrix", "!room:example", NULL,
        "hello", NULL, NULL);

    lc_outbound_message_mark_tts_failed(msg, "");

    body = lc_outbound_message_get_body(msg);
    g_assert_nonnull(strstr(body, "hello"));
    g_assert_nonnull(strstr(body, "TTS generation failed"));
    /* No cause separator should have been appended. */
    g_assert_null(strstr(body, "failed:"));

    lc_outbound_message_free(msg);
}

static void
test_mark_tts_failed_empty_body_safe(void)
{
    /* A message with an empty original body must still gain the notice
     * cleanly — no "(null)" literal, the notice present.  (The public
     * constructor rejects a NULL body, so empty string is the reachable
     * edge; the function's internal NULL guard is belt-and-suspenders.) */
    LcOutboundMessage *msg;
    const gchar       *body;

    msg = lc_outbound_message_new(
        "matrix", "!room:example", NULL,
        "", NULL, NULL);

    lc_outbound_message_mark_tts_failed(msg, "boom");

    body = lc_outbound_message_get_body(msg);
    g_assert_nonnull(body);
    g_assert_nonnull(strstr(body, "TTS generation failed: boom"));
    g_assert_null(strstr(body, "(null)"));

    lc_outbound_message_free(msg);
}

static void
test_mark_tts_failed_plain_only_leaves_html_null(void)
{
    /* When no HTML body was set, the function must NOT fabricate one —
     * the channel derives HTML from the (now-annotated) plain body. */
    LcOutboundMessage *msg;

    msg = lc_outbound_message_new(
        "matrix", "!room:example", NULL,
        "hi", NULL, NULL);

    lc_outbound_message_mark_tts_failed(msg, "timed out");

    g_assert_null(lc_outbound_message_get_html_body(msg));

    lc_outbound_message_free(msg);
}

static void
test_mark_tts_failed_html_reason_present(void)
{
    /* HTML body + non-empty reason: the reason text must appear in the
     * HTML notice (the NULL-reason html test does not cover this). */
    LcOutboundMessage *msg;
    const gchar       *html;

    msg = lc_outbound_message_new(
        "matrix", "!room:example", NULL,
        "hi", "<p>hi</p>", NULL);

    lc_outbound_message_mark_tts_failed(msg, "elevenlabs 500");

    html = lc_outbound_message_get_html_body(msg);
    g_assert_nonnull(strstr(html, "<p>hi</p>"));
    g_assert_nonnull(strstr(html, "TTS generation failed"));
    g_assert_nonnull(strstr(html, "elevenlabs 500"));

    lc_outbound_message_free(msg);
}

static void
test_mark_tts_failed_html_escapes_reason(void)
{
    /* A reason containing HTML metacharacters must be escaped in the
     * HTML body so it cannot break the markup or inject elements — but
     * must remain literal/raw in the plain (markdown) body. */
    LcOutboundMessage *msg;
    const gchar       *html;
    const gchar       *body;

    msg = lc_outbound_message_new(
        "matrix", "!room:example", NULL,
        "hi", "<p>hi</p>", NULL);

    lc_outbound_message_mark_tts_failed(msg, "bad <tag> & \"quote\"");

    html = lc_outbound_message_get_html_body(msg);
    body = lc_outbound_message_get_body(msg);

    /* HTML must contain the escaped forms and NOT the raw "<tag>". */
    g_assert_nonnull(strstr(html, "&lt;tag&gt;"));
    g_assert_nonnull(strstr(html, "&amp;"));
    g_assert_null(strstr(html, "<tag>"));

    /* Plain body is markdown, not HTML — the raw reason stays verbatim. */
    g_assert_nonnull(strstr(body, "bad <tag> & \"quote\""));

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
    g_test_add_func("/tts-fallback/empty-reason-omits-cause",
                    test_mark_tts_failed_empty_reason_omits_cause);
    g_test_add_func("/tts-fallback/empty-body-safe",
                    test_mark_tts_failed_empty_body_safe);
    g_test_add_func("/tts-fallback/plain-only-leaves-html-null",
                    test_mark_tts_failed_plain_only_leaves_html_null);
    g_test_add_func("/tts-fallback/html-reason-present",
                    test_mark_tts_failed_html_reason_present);
    g_test_add_func("/tts-fallback/html-escapes-reason",
                    test_mark_tts_failed_html_escapes_reason);

    return g_test_run();
}
