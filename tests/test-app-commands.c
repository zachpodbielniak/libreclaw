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
/* lc_app_parse_message_override tests                                       */
/* ========================================================================= */

/**
 * test_override_basic_model:
 *
 * Simple $OVERRIDE(model=opus) at start of plain body.
 */
static void
test_override_basic_model(void)
{
    g_autofree gchar *stripped = NULL;
    g_autoptr(GHashTable) tbl = NULL;

    tbl = lc_app_parse_message_override("$OVERRIDE(model=opus)\nhello", &stripped);
    g_assert_nonnull(tbl);
    g_assert_cmpstr(g_hash_table_lookup(tbl, "model"), ==, "opus");
    g_assert_cmpstr(stripped, ==, "hello");
}

/**
 * test_override_multiple_keys:
 *
 * Multiple key=value pairs separated by commas.
 */
static void
test_override_multiple_keys(void)
{
    g_autofree gchar *stripped = NULL;
    g_autoptr(GHashTable) tbl = NULL;

    tbl = lc_app_parse_message_override(
        "$OVERRIDE(model=sonnet,tts=off,voice=alloy)\ntest", &stripped);
    g_assert_nonnull(tbl);
    g_assert_cmpstr(g_hash_table_lookup(tbl, "model"), ==, "sonnet");
    g_assert_cmpstr(g_hash_table_lookup(tbl, "tts"),   ==, "off");
    g_assert_cmpstr(g_hash_table_lookup(tbl, "voice"), ==, "alloy");
    g_assert_cmpstr(stripped, ==, "test");
}

/**
 * test_override_whitespace_in_params:
 *
 * Spaces around = and between pairs are trimmed.
 */
static void
test_override_whitespace_in_params(void)
{
    g_autofree gchar *stripped = NULL;
    g_autoptr(GHashTable) tbl = NULL;

    tbl = lc_app_parse_message_override(
        "$OVERRIDE( model = opus , tts = on )\nhello", &stripped);
    g_assert_nonnull(tbl);
    g_assert_cmpstr(g_hash_table_lookup(tbl, "model"), ==, "opus");
    g_assert_cmpstr(g_hash_table_lookup(tbl, "tts"),   ==, "on");
}

/**
 * test_override_absent:
 *
 * No $OVERRIDE directive — returns NULL.
 */
static void
test_override_absent(void)
{
    gchar *stripped = NULL;
    GHashTable *tbl;

    tbl = lc_app_parse_message_override("just a normal message", &stripped);
    g_assert_null(tbl);
    g_assert_null(stripped);
}

/**
 * test_override_null_body:
 *
 * NULL body — returns NULL without crashing.
 */
static void
test_override_null_body(void)
{
    gchar *stripped = NULL;
    GHashTable *tbl;

    tbl = lc_app_parse_message_override(NULL, &stripped);
    g_assert_null(tbl);
}

/**
 * test_override_missing_close_paren:
 *
 * Malformed directive with no closing ) — returns NULL.
 */
static void
test_override_missing_close_paren(void)
{
    gchar *stripped = NULL;
    GHashTable *tbl;

    tbl = lc_app_parse_message_override("$OVERRIDE(model=opus hello", &stripped);
    g_assert_null(tbl);
    g_assert_null(stripped);
}

/**
 * test_override_empty_params:
 *
 * $OVERRIDE() with no params — returns NULL (zero-size table rejected).
 */
static void
test_override_empty_params(void)
{
    gchar *stripped = NULL;
    GHashTable *tbl;

    tbl = lc_app_parse_message_override("$OVERRIDE()\nhello", &stripped);
    g_assert_null(tbl);
}

/**
 * test_override_case_sensitive:
 *
 * Lowercase $override( is NOT matched — case sensitive.
 */
static void
test_override_case_sensitive(void)
{
    gchar *stripped = NULL;
    GHashTable *tbl;

    tbl = lc_app_parse_message_override("$override(model=opus)\nhello", &stripped);
    g_assert_null(tbl);
    g_assert_null(stripped);
}

/**
 * test_override_stripped_body_empty:
 *
 * $OVERRIDE with nothing after the closing paren — stripped body is "".
 */
static void
test_override_stripped_body_empty(void)
{
    g_autofree gchar *stripped = NULL;
    g_autoptr(GHashTable) tbl = NULL;

    tbl = lc_app_parse_message_override("$OVERRIDE(model=haiku)", &stripped);
    g_assert_nonnull(tbl);
    g_assert_cmpstr(stripped, ==, "");
}

/**
 * test_override_stripped_body_newline:
 *
 * Whitespace/newline between ) and body text is eaten.
 */
static void
test_override_stripped_body_newline(void)
{
    g_autofree gchar *stripped = NULL;
    g_autoptr(GHashTable) tbl = NULL;

    tbl = lc_app_parse_message_override(
        "$OVERRIDE(model=opus)\n\nsome prompt", &stripped);
    g_assert_nonnull(tbl);
    g_assert_cmpstr(stripped, ==, "some prompt");
}

/**
 * test_override_not_at_start:
 *
 * $OVERRIDE not at the very start of the body — not matched.
 * (The reply prefix must be stripped first by skip_reply_context.)
 */
static void
test_override_not_at_start(void)
{
    gchar *stripped = NULL;
    GHashTable *tbl;

    tbl = lc_app_parse_message_override(
        "hello $OVERRIDE(model=opus) world", &stripped);
    g_assert_null(tbl);
}

/**
 * test_override_reply_context_integration:
 *
 * End-to-end: skip_reply_context + parse_message_override correctly
 * handles $OVERRIDE inside a Matrix reply message.  This is the exact
 * bug scenario — the raw body starts with "[reply to ...]" so a
 * direct parse_message_override call on the raw body would return NULL.
 */
static void
test_override_reply_context_integration(void)
{
    const gchar  *raw    = "[reply to zach: previous message]\n\n"
                           "$OVERRIDE(model=opus)\nactual prompt";
    const gchar  *eff;
    gsize         prefix_len;
    g_autofree gchar      *stripped  = NULL;
    g_autofree gchar      *final_body = NULL;
    g_autoptr(GHashTable)  tbl       = NULL;

    /* Step 1: raw body fails without stripping */
    {
        gchar *s = NULL;
        GHashTable *t = lc_app_parse_message_override(raw, &s);
        g_assert_null(t);
    }

    /* Step 2: strip reply prefix first */
    eff        = lc_app_skip_reply_context(raw);
    prefix_len = (gsize)(eff - raw);
    g_assert_cmpuint(prefix_len, >, 0);

    /* Step 3: parse on effective body succeeds */
    tbl = lc_app_parse_message_override(eff, &stripped);
    g_assert_nonnull(tbl);
    g_assert_cmpstr(g_hash_table_lookup(tbl, "model"), ==, "opus");

    /* Step 4: reconstruct final body (reply prefix + post-override text) */
    final_body = g_strdup_printf("%.*s%s", (int)prefix_len, raw, stripped);
    g_assert_cmpstr(final_body, ==,
                    "[reply to zach: previous message]\n\nactual prompt");
}

/**
 * test_override_reply_context_no_prefix:
 *
 * $OVERRIDE on a plain (non-reply) body still works after the
 * skip_reply_context no-op pass — regression guard.
 */
static void
test_override_reply_context_no_prefix(void)
{
    const gchar  *raw = "$OVERRIDE(model=sonnet)\nmy prompt";
    const gchar  *eff;
    g_autofree gchar     *stripped = NULL;
    g_autoptr(GHashTable) tbl      = NULL;

    eff = lc_app_skip_reply_context(raw);
    g_assert_true(eff == raw); /* no prefix — pointer unchanged */

    tbl = lc_app_parse_message_override(eff, &stripped);
    g_assert_nonnull(tbl);
    g_assert_cmpstr(g_hash_table_lookup(tbl, "model"), ==, "sonnet");
    g_assert_cmpstr(stripped, ==, "my prompt");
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

    g_test_add_func("/app/parse-override/basic-model",
                    test_override_basic_model);
    g_test_add_func("/app/parse-override/multiple-keys",
                    test_override_multiple_keys);
    g_test_add_func("/app/parse-override/whitespace-in-params",
                    test_override_whitespace_in_params);
    g_test_add_func("/app/parse-override/absent",
                    test_override_absent);
    g_test_add_func("/app/parse-override/null-body",
                    test_override_null_body);
    g_test_add_func("/app/parse-override/missing-close-paren",
                    test_override_missing_close_paren);
    g_test_add_func("/app/parse-override/empty-params",
                    test_override_empty_params);
    g_test_add_func("/app/parse-override/case-sensitive",
                    test_override_case_sensitive);
    g_test_add_func("/app/parse-override/stripped-body-empty",
                    test_override_stripped_body_empty);
    g_test_add_func("/app/parse-override/stripped-body-newline",
                    test_override_stripped_body_newline);
    g_test_add_func("/app/parse-override/not-at-start",
                    test_override_not_at_start);
    g_test_add_func("/app/parse-override/reply-context-integration",
                    test_override_reply_context_integration);
    g_test_add_func("/app/parse-override/reply-context-no-prefix",
                    test_override_reply_context_no_prefix);

    return g_test_run();
}
