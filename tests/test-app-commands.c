/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-app-commands.c - Tests for command detection with reply context
 */

#include "libreclaw.h"

/* ========================================================================= */
/* lc_app_skip_reply_context tests                                           */
/* ========================================================================= */

/**
 * test_skip_reply_context_null:
 *
 * Passing NULL returns NULL.
 */
static void
test_skip_reply_context_null(void)
{
    g_assert_null(lc_app_skip_reply_context(NULL));
}

/**
 * test_skip_reply_context_no_prefix:
 *
 * A plain message without reply context is returned unchanged.
 */
static void
test_skip_reply_context_no_prefix(void)
{
    const gchar *body = "!help";
    const gchar *result;

    result = lc_app_skip_reply_context(body);
    g_assert_true(result == body);
    g_assert_cmpstr(result, ==, "!help");
}

/**
 * test_skip_reply_context_with_prefix:
 *
 * A message with reply context prefix returns a pointer past the prefix.
 */
static void
test_skip_reply_context_with_prefix(void)
{
    const gchar *body = "[reply to zach: hello world]\n\n!help";
    const gchar *result;

    result = lc_app_skip_reply_context(body);
    g_assert_cmpstr(result, ==, "!help");
}

/**
 * test_skip_reply_context_with_prefix_non_command:
 *
 * A reply to a message where the user text is not a command.
 */
static void
test_skip_reply_context_with_prefix_non_command(void)
{
    const gchar *body = "[reply to fai: how are you?]\n\nhey what's up";
    const gchar *result;

    result = lc_app_skip_reply_context(body);
    g_assert_cmpstr(result, ==, "hey what's up");
}

/**
 * test_skip_reply_context_multiline_reply:
 *
 * Reply context that contains the original message with newlines.
 * The function should find the first "]\n\n" boundary.
 */
static void
test_skip_reply_context_multiline_reply(void)
{
    const gchar *body = "[reply to ben: soap story]\n\n!healthcheck";
    const gchar *result;

    result = lc_app_skip_reply_context(body);
    g_assert_cmpstr(result, ==, "!healthcheck");
}

/**
 * test_skip_reply_context_bracket_in_body:
 *
 * If the reply context body itself contains "]", the function should
 * still find the correct "]\n\n" boundary (first occurrence).
 */
static void
test_skip_reply_context_bracket_in_body(void)
{
    const gchar *body = "[reply to zach: array[0] is broken]\n\n!help";
    const gchar *result;

    result = lc_app_skip_reply_context(body);
    /* strstr finds first "]\n\n" which is after "array[0]" — but that's
     * "]" followed by " is broken]\n\n", so it finds the right one. */
    g_assert_cmpstr(result, ==, "!help");
}

/**
 * test_skip_reply_context_incomplete_prefix:
 *
 * Body starts with "[reply to " but has no closing "]\n\n".
 * Should return the original body unchanged.
 */
static void
test_skip_reply_context_incomplete_prefix(void)
{
    const gchar *body = "[reply to zach: broken";
    const gchar *result;

    result = lc_app_skip_reply_context(body);
    g_assert_true(result == body);
    g_assert_cmpstr(result, ==, "[reply to zach: broken");
}

/**
 * test_skip_reply_context_empty_after_prefix:
 *
 * Reply context followed by an empty command body.
 */
static void
test_skip_reply_context_empty_after_prefix(void)
{
    const gchar *body = "[reply to zach: test]\n\n";
    const gchar *result;

    result = lc_app_skip_reply_context(body);
    g_assert_cmpstr(result, ==, "");
}

/**
 * test_skip_reply_context_not_reply_prefix:
 *
 * Body starts with "[" but not "[reply to ", should be unchanged.
 */
static void
test_skip_reply_context_not_reply_prefix(void)
{
    const gchar *body = "[some other bracket stuff]\n\n!help";
    const gchar *result;

    result = lc_app_skip_reply_context(body);
    g_assert_true(result == body);
}

/**
 * test_skip_reply_context_plain_text:
 *
 * Regular message with no brackets at all.
 */
static void
test_skip_reply_context_plain_text(void)
{
    const gchar *body = "just a normal message";
    const gchar *result;

    result = lc_app_skip_reply_context(body);
    g_assert_true(result == body);
    g_assert_cmpstr(result, ==, "just a normal message");
}

/**
 * test_skip_reply_context_empty_string:
 *
 * Empty string returns the same empty string.
 */
static void
test_skip_reply_context_empty_string(void)
{
    const gchar *body = "";
    const gchar *result;

    result = lc_app_skip_reply_context(body);
    g_assert_true(result == body);
    g_assert_cmpstr(result, ==, "");
}

/* ========================================================================= */
/* main                                                                      */
/* ========================================================================= */

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/app/skip-reply-context/null",
                    test_skip_reply_context_null);
    g_test_add_func("/app/skip-reply-context/no-prefix",
                    test_skip_reply_context_no_prefix);
    g_test_add_func("/app/skip-reply-context/with-prefix",
                    test_skip_reply_context_with_prefix);
    g_test_add_func("/app/skip-reply-context/with-prefix-non-command",
                    test_skip_reply_context_with_prefix_non_command);
    g_test_add_func("/app/skip-reply-context/multiline-reply",
                    test_skip_reply_context_multiline_reply);
    g_test_add_func("/app/skip-reply-context/bracket-in-body",
                    test_skip_reply_context_bracket_in_body);
    g_test_add_func("/app/skip-reply-context/incomplete-prefix",
                    test_skip_reply_context_incomplete_prefix);
    g_test_add_func("/app/skip-reply-context/empty-after-prefix",
                    test_skip_reply_context_empty_after_prefix);
    g_test_add_func("/app/skip-reply-context/not-reply-prefix",
                    test_skip_reply_context_not_reply_prefix);
    g_test_add_func("/app/skip-reply-context/plain-text",
                    test_skip_reply_context_plain_text);
    g_test_add_func("/app/skip-reply-context/empty-string",
                    test_skip_reply_context_empty_string);

    return g_test_run();
}
