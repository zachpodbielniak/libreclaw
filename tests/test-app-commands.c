/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-app-commands.c - Tests for command detection with reply context
 */

#include "libreclaw.h"
#include <string.h>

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
 * test_override_anywhere_in_body:
 *
 * $OVERRIDE anywhere in the body is matched.  The directive no longer
 * needs to appear at position 0.  Covers the common real-world case
 * where a Matrix client prepends the bot mention before the user's text.
 */
static void
test_override_anywhere_in_body(void)
{
    g_autofree gchar     *stripped = NULL;
    g_autoptr(GHashTable) tbl      = NULL;

    /* mention prefix before $OVERRIDE */
    tbl = lc_app_parse_message_override(
        "@clawdbot $OVERRIDE(model=opus) my prompt", &stripped);
    g_assert_nonnull(tbl);
    g_assert_cmpstr(g_hash_table_lookup(tbl, "model"), ==, "opus");
    /* stripped body should contain mention + actual text, without directive */
    g_assert_cmpstr(stripped, ==, "@clawdbot my prompt");
}

/**
 * test_override_at_end:
 *
 * $OVERRIDE at the very end of the body (no text after it).
 */
static void
test_override_at_end(void)
{
    g_autofree gchar     *stripped = NULL;
    g_autoptr(GHashTable) tbl      = NULL;

    tbl = lc_app_parse_message_override(
        "my prompt $OVERRIDE(model=haiku)", &stripped);
    g_assert_nonnull(tbl);
    g_assert_cmpstr(g_hash_table_lookup(tbl, "model"), ==, "haiku");
    g_assert_cmpstr(stripped, ==, "my prompt");
}

/**
 * test_override_middle_of_body:
 *
 * $OVERRIDE in the middle; text before AND after are preserved in
 * stripped_body joined by a single space.
 */
static void
test_override_middle_of_body(void)
{
    g_autofree gchar     *stripped = NULL;
    g_autoptr(GHashTable) tbl      = NULL;

    tbl = lc_app_parse_message_override(
        "hello $OVERRIDE(model=sonnet) world", &stripped);
    g_assert_nonnull(tbl);
    g_assert_cmpstr(g_hash_table_lookup(tbl, "model"), ==, "sonnet");
    g_assert_cmpstr(stripped, ==, "hello world");
}

/**
 * test_override_reply_context_integration:
 *
 * End-to-end: skip_reply_context MUST be applied before
 * parse_message_override when handling replies whose quoted text
 * might itself contain a $OVERRIDE directive.  Without stripping,
 * the scanner picks up the directive from the quoted (old) message
 * rather than from the user's new text.
 */
static void
test_override_reply_context_integration(void)
{
    /* Quoted text contains an old $OVERRIDE; user's new message does not */
    const gchar  *raw_misleading =
        "[reply to zach: $OVERRIDE(model=opus)]\n\nwhat did you mean?";
    const gchar  *eff;
    gsize         prefix_len;
    g_autofree gchar     *stripped_bad  = NULL;
    g_autofree gchar     *stripped_good = NULL;
    g_autoptr(GHashTable) tbl_misleading = NULL;
    g_autoptr(GHashTable) tbl_correct    = NULL;

    /* Without stripping: scanner finds the $OVERRIDE in the quoted text —
     * this is the WRONG directive (from the old message). */
    tbl_misleading = lc_app_parse_message_override(
                         raw_misleading, &stripped_bad);
    g_assert_nonnull(tbl_misleading); /* found, but from wrong place */

    /* With stripping: reply prefix is removed first so the scanner only
     * sees the user's actual new text, which has no $OVERRIDE. */
    eff        = lc_app_skip_reply_context(raw_misleading);
    prefix_len = (gsize)(eff - raw_misleading);
    g_assert_cmpuint(prefix_len, >, 0);

    tbl_correct = lc_app_parse_message_override(eff, &stripped_good);
    g_assert_null(tbl_correct); /* no directive in the new text */
    (void)prefix_len;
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
/* lc_app_skip_mention_prefix tests                                          */
/* ========================================================================= */

/**
 * test_skip_mention_null_body:
 *
 * NULL body returns NULL.
 */
static void
test_skip_mention_null_body(void)
{
    g_assert_null(lc_app_skip_mention_prefix("@bot:server.com", NULL));
}

/**
 * test_skip_mention_null_user_id:
 *
 * NULL user_id returns body unchanged.
 */
static void
test_skip_mention_null_user_id(void)
{
    const gchar *body   = "$OVERRIDE(model=opus) hello";
    const gchar *result = lc_app_skip_mention_prefix(NULL, body);

    g_assert_true(result == body);
}

/**
 * test_skip_mention_no_mention:
 *
 * Body that doesn't start with the bot mention is unchanged.
 */
static void
test_skip_mention_no_mention(void)
{
    const gchar *body   = "$OVERRIDE(model=opus) hello";
    const gchar *result = lc_app_skip_mention_prefix(
                              "@bot:server.com", body);

    g_assert_true(result == body);
}

/**
 * test_skip_mention_full_user_id:
 *
 * Full "@bot:server.com " prefix is stripped.
 */
static void
test_skip_mention_full_user_id(void)
{
    const gchar *body   = "@bot:server.com $OVERRIDE(model=opus) hello";
    const gchar *result = lc_app_skip_mention_prefix(
                              "@bot:server.com", body);

    g_assert_cmpstr(result, ==, "$OVERRIDE(model=opus) hello");
}

/**
 * test_skip_mention_localpart_only:
 *
 * "@localpart " prefix (without server) is stripped.
 */
static void
test_skip_mention_localpart_only(void)
{
    const gchar *body   = "@bot $OVERRIDE(model=opus) hello";
    const gchar *result = lc_app_skip_mention_prefix(
                              "@bot:server.com", body);

    g_assert_cmpstr(result, ==, "$OVERRIDE(model=opus) hello");
}

/**
 * test_skip_mention_with_colon_separator:
 *
 * "@bot: " prefix (colon after name, IRC-style) is stripped.
 */
static void
test_skip_mention_with_colon_separator(void)
{
    const gchar *body   = "@bot: $OVERRIDE(model=opus) hello";
    const gchar *result = lc_app_skip_mention_prefix(
                              "@bot:server.com", body);

    g_assert_cmpstr(result, ==, "$OVERRIDE(model=opus) hello");
}

/**
 * test_skip_mention_partial_name_no_boundary:
 *
 * "@botother" must NOT be stripped — the boundary check prevents
 * false-positive prefix matches.
 */
static void
test_skip_mention_partial_name_no_boundary(void)
{
    const gchar *body   = "@botother $OVERRIDE(model=opus) hello";
    const gchar *result = lc_app_skip_mention_prefix(
                              "@bot:server.com", body);

    /* No strip — "@botother" != "@bot" at the boundary */
    g_assert_true(result == body);
}

/**
 * test_skip_mention_mention_only:
 *
 * Body that is just the mention with nothing after returns an empty string.
 */
static void
test_skip_mention_mention_only(void)
{
    const gchar *body   = "@bot:server.com";
    const gchar *result = lc_app_skip_mention_prefix(
                              "@bot:server.com", body);

    g_assert_cmpstr(result, ==, "");
}

/**
 * test_skip_mention_mixed_case_at_localpart:
 *
 * "@Fai !stop" must be stripped even though user_id is "@fai:server.com".
 * Matrix users often type display names with mixed case.
 */
static void
test_skip_mention_mixed_case_at_localpart(void)
{
    const gchar *body   = "@Fai !stop";
    const gchar *result = lc_app_skip_mention_prefix(
                              "@fai:matrix.mcgoaty.com", body);

    g_assert_cmpstr(result, ==, "!stop");
}

/**
 * test_skip_mention_mixed_case_full_user_id:
 *
 * "@FAI:matrix.mcgoaty.com !stop" matches case-insensitively.
 */
static void
test_skip_mention_mixed_case_full_user_id(void)
{
    const gchar *body   = "@FAI:matrix.mcgoaty.com !stop";
    const gchar *result = lc_app_skip_mention_prefix(
                              "@fai:matrix.mcgoaty.com", body);

    g_assert_cmpstr(result, ==, "!stop");
}

/**
 * test_skip_mention_mixed_case_bare_name:
 *
 * "Fai !messages" (capital F, no @) is stripped.
 * This was the exact real-world failure case.
 */
static void
test_skip_mention_mixed_case_bare_name(void)
{
    const gchar *body   = "Fai !messages";
    const gchar *result = lc_app_skip_mention_prefix(
                              "@fai:matrix.mcgoaty.com", body);

    g_assert_cmpstr(result, ==, "!messages");
}

/**
 * test_skip_mention_bare_name:
 *
 * "clawdbot " (bare name without '@') is stripped.
 * This is the common pattern: "clawdbot !messages"
 */
static void
test_skip_mention_bare_name(void)
{
    const gchar *body   = "clawdbot !messages";
    const gchar *result = lc_app_skip_mention_prefix(
                              "@clawdbot:matrix.example.com", body);

    g_assert_cmpstr(result, ==, "!messages");
}

/**
 * test_skip_mention_bare_name_with_colon:
 *
 * "clawdbot: " (bare name with IRC-style colon) is stripped.
 */
static void
test_skip_mention_bare_name_with_colon(void)
{
    const gchar *body   = "clawdbot: !stop";
    const gchar *result = lc_app_skip_mention_prefix(
                              "@clawdbot:matrix.example.com", body);

    g_assert_cmpstr(result, ==, "!stop");
}

/**
 * test_skip_mention_bare_name_no_boundary:
 *
 * "clawdbots" must NOT be stripped — boundary check prevents false match.
 */
static void
test_skip_mention_bare_name_no_boundary(void)
{
    const gchar *body   = "clawdbots are cool";
    const gchar *result = lc_app_skip_mention_prefix(
                              "@clawdbot:matrix.example.com", body);

    g_assert_true(result == body);
}

/**
 * test_skip_mention_bare_name_command_integration:
 *
 * End-to-end: "clawdbot !messages" is correctly handled by
 * skip_mention_prefix so the bang command handler sees "!messages".
 */
static void
test_skip_mention_bare_name_command_integration(void)
{
    const gchar *raw         = "clawdbot !messages";
    const gchar *after_reply;
    const gchar *after_mention;

    after_reply   = lc_app_skip_reply_context(raw);
    g_assert_true(after_reply == raw);

    after_mention = lc_app_skip_mention_prefix(
                        "@clawdbot:matrix.notsuspicious.net", after_reply);
    g_assert_cmpstr(after_mention, ==, "!messages");
    g_assert_true(after_mention[0] == '!');
}

/**
 * test_skip_mention_override_integration:
 *
 * End-to-end: skip_reply_context + skip_mention_prefix + parse_message_override
 * correctly handles "$OVERRIDE(model=opus)" when the user prefixed the
 * message with their bot's mention — the exact real-world bug scenario.
 */
static void
test_skip_mention_override_integration(void)
{
    const gchar  *raw    = "@clawdbot:matrix.example.com "
                           "$OVERRIDE(model=opus)\nmy actual prompt";
    const gchar  *after_reply;
    const gchar  *after_mention;
    g_autofree gchar     *stripped = NULL;
    g_autoptr(GHashTable) tbl      = NULL;

    /* Step 1: skip_reply_context is a no-op (no reply prefix) */
    after_reply = lc_app_skip_reply_context(raw);
    g_assert_true(after_reply == raw);

    /* Step 2: skip_mention_prefix strips "@clawdbot:matrix.example.com " */
    after_mention = lc_app_skip_mention_prefix(
                        "@clawdbot:matrix.example.com", after_reply);
    g_assert_cmpstr(after_mention, ==, "$OVERRIDE(model=opus)\nmy actual prompt");

    /* Step 3: $OVERRIDE is now at position 0 and parses correctly */
    tbl = lc_app_parse_message_override(after_mention, &stripped);
    g_assert_nonnull(tbl);
    g_assert_cmpstr(g_hash_table_lookup(tbl, "model"), ==, "opus");
    g_assert_cmpstr(stripped, ==, "my actual prompt");
}

/**
 * test_skip_mention_override_localpart_integration:
 *
 * Same as above but using only the @localpart (no server suffix) —
 * the pattern common in Matrix mobile clients.
 */
static void
test_skip_mention_override_localpart_integration(void)
{
    const gchar  *raw    = "@clawdbot $OVERRIDE(model=haiku) quick question";
    const gchar  *after_mention;
    g_autofree gchar     *stripped = NULL;
    g_autoptr(GHashTable) tbl      = NULL;

    after_mention = lc_app_skip_mention_prefix(
                        "@clawdbot:matrix.example.com", raw);
    g_assert_cmpstr(after_mention, ==,
                    "$OVERRIDE(model=haiku) quick question");

    tbl = lc_app_parse_message_override(after_mention, &stripped);
    g_assert_nonnull(tbl);
    g_assert_cmpstr(g_hash_table_lookup(tbl, "model"), ==, "haiku");
    g_assert_cmpstr(stripped, ==, "quick question");
}

/* ========================================================================= */
/* lc_app_error_to_user_message tests                                        */
/* ========================================================================= */

/**
 * test_error_msg_null:
 *
 * A NULL error has nothing to report -> NULL.
 */
static void
test_error_msg_null(void)
{
    g_assert_null(lc_app_error_to_user_message(NULL));
}

/**
 * test_error_msg_cancelled:
 *
 * Intentional cancellation (!stop / !kill) is dropped silently -> NULL.
 */
static void
test_error_msg_cancelled(void)
{
    g_autoptr(GError) error = g_error_new_literal(
        G_IO_ERROR, G_IO_ERROR_CANCELLED, "Operation was cancelled");

    g_assert_null(lc_app_error_to_user_message(error));
}

static void
test_error_msg_task_ended(void)
{
    g_autoptr(GError) error = g_error_new_literal(
        LC_ERROR, LC_ERROR_TASK_ENDED, "task task-01a has ended");

    g_assert_null(lc_app_error_to_user_message(error));
}

/**
 * test_error_msg_context_length:
 *
 * Context-window overflow gets the tailored, actionable message --
 * not the generic passthrough.
 */
static void
test_error_msg_context_length(void)
{
    g_autoptr(GError) error = g_error_new_literal(
        AI_ERROR, AI_ERROR_CONTEXT_LENGTH_EXCEEDED,
        "prompt is too long: 250000 tokens");
    g_autofree gchar *msg = lc_app_error_to_user_message(error);

    g_assert_nonnull(msg);
    g_assert_cmpstr(msg, ==,
                    "My context window is full. I need to start a fresh "
                    "conversation. Use !new to create a new session when "
                    "ready.");
}

/**
 * test_error_msg_generic_ai_error:
 *
 * A non-context AI error passes its detail through as "Error: <msg>".
 */
static void
test_error_msg_generic_ai_error(void)
{
    g_autoptr(GError) error = g_error_new_literal(
        AI_ERROR, AI_ERROR_CLI_EXECUTION,
        "claude exited 1: authentication required");
    g_autofree gchar *msg = lc_app_error_to_user_message(error);

    g_assert_cmpstr(msg, ==,
                    "Error: claude exited 1: authentication required");
}

/**
 * test_error_msg_io_error_not_cancelled:
 *
 * An error in the SAME domain as cancellation but a different code
 * must NOT be dropped -- only G_IO_ERROR_CANCELLED is silent.
 */
static void
test_error_msg_io_error_not_cancelled(void)
{
    g_autoptr(GError) error = g_error_new_literal(
        G_IO_ERROR, G_IO_ERROR_FAILED, "broken pipe");
    g_autofree gchar *msg = lc_app_error_to_user_message(error);

    g_assert_cmpstr(msg, ==, "Error: broken pipe");
}

/**
 * test_error_msg_other_domain:
 *
 * An error from an unrelated domain still passes through verbatim.
 */
static void
test_error_msg_other_domain(void)
{
    g_autoptr(GError) error = g_error_new_literal(
        G_FILE_ERROR, G_FILE_ERROR_NOENT, "no such file or directory");
    g_autofree gchar *msg = lc_app_error_to_user_message(error);

    g_assert_cmpstr(msg, ==, "Error: no such file or directory");
}

/**
 * test_error_msg_percent_in_message:
 *
 * The error message is passed as a printf ARGUMENT, not a format
 * string -- literal '%', '%s', '%d' sequences must survive verbatim.
 */
static void
test_error_msg_percent_in_message(void)
{
    g_autoptr(GError) error = g_error_new_literal(
        AI_ERROR, AI_ERROR_INVALID_REQUEST,
        "rate limit: 100% used, retry %s in %d s");
    g_autofree gchar *msg = lc_app_error_to_user_message(error);

    g_assert_cmpstr(msg, ==,
                    "Error: rate limit: 100% used, retry %s in %d s");
}

/**
 * test_error_msg_empty_message:
 *
 * An error carrying an empty message still produces a well-formed
 * "Error: " prefix rather than crashing or emitting "(null)".
 */
static void
test_error_msg_empty_message(void)
{
    g_autoptr(GError) error = g_error_new_literal(
        AI_ERROR, AI_ERROR_NETWORK_ERROR, "");
    g_autofree gchar *msg = lc_app_error_to_user_message(error);

    g_assert_cmpstr(msg, ==, "Error: ");
}

/**
 * test_error_msg_stderr_is_cut:
 *
 * A CLI error that carries its stderr after the first line -- ai-glib
 * 0.20.0 appends "(exit N; stderr: ...)", up to 4 KiB -- reaches the
 * room as "Error: " and the first line only: no newline, and no more
 * than "Error: " plus 300 bytes for an ASCII message.
 */
static void
test_error_msg_stderr_is_cut(void)
{
    g_autoptr(GString) text = g_string_new("CLI error: x\n(exit 1; stderr: ");
    g_autoptr(GError) error = NULL;
    g_autoptr(GString) long_line = g_string_new(NULL);
    g_autoptr(GError) long_error = NULL;
    g_autofree gchar *msg = NULL;
    g_autofree gchar *long_msg = NULL;
    guint i;

    for (i = 0; i < 5000; i++)
        g_string_append_c(text, 'e');
    g_string_append_c(text, ')');
    error = g_error_new_literal(AI_ERROR, AI_ERROR_CLI_EXECUTION,
                                text->str);

    msg = lc_app_error_to_user_message(error);
    g_assert_cmpstr(msg, ==, "Error: CLI error: x");
    g_assert_null(strchr(msg, '\n'));
    g_assert_cmpuint(strlen(msg), <=, 307);

    /* One long ASCII line: "Error: " and 300 of it. */
    for (i = 0; i < 5000; i++)
        g_string_append_c(long_line, 'w');
    long_error = g_error_new_literal(AI_ERROR, AI_ERROR_CLI_EXECUTION,
                                     long_line->str);
    long_msg = lc_app_error_to_user_message(long_error);
    g_assert_cmpuint(strlen(long_msg), ==, 307);
    g_assert_true(g_str_has_prefix(long_msg, "Error: www"));
}

/* ========================================================================= */
/* main                                                                      */
/* ========================================================================= */

/* ========================================================================= */
/* !subagent verb list (Since 0.25.3)                                        */
/* ========================================================================= */

/*
 * `!help` and the bare `!subagent` reply used to be two hardcoded lists.
 * They drifted immediately: 0.25.2 added `prompt` to one and not the
 * other, so the feature existed but was undiscoverable from !help.
 *
 * Both now render from one table, and these assert that every verb shows
 * up in BOTH renderings -- which is the property that was broken.
 */

static const gchar * const expected_verbs[] = {
    "list", "status", "result", "reap", "prompt", "dispatch", NULL
};

static void
test_subagent_verbs_help_form(void)
{
    g_autofree gchar *text = lc_app_subagent_verbs_text(FALSE);
    gsize i;

    g_assert_nonnull(text);

    for (i = 0; expected_verbs[i] != NULL; i++) {
        g_autofree gchar *needle =
            g_strdup_printf("!subagent %s", expected_verbs[i]);

        if (strstr(text, needle) == NULL)
            g_error("!help list is missing '%s'", needle);
    }

    /* Plain indented form, not markdown: !help output is not rendered. */
    g_assert_true(g_str_has_prefix(text, "  !subagent"));
    g_assert_null(strstr(text, "`"));
}

static void
test_subagent_verbs_markdown_form(void)
{
    g_autofree gchar *text = lc_app_subagent_verbs_text(TRUE);
    gsize i;

    for (i = 0; expected_verbs[i] != NULL; i++) {
        g_autofree gchar *needle =
            g_strdup_printf("`!subagent %s", expected_verbs[i]);

        if (strstr(text, needle) == NULL)
            g_error("!subagent usage reply is missing '%s'",
                    expected_verbs[i]);
    }

    /* Markdown bullets with backticks: this path goes through cmark. */
    g_assert_true(g_str_has_prefix(text, "- `!subagent"));
}

static void
test_subagent_verbs_both_forms_agree(void)
{
    g_autofree gchar *help = lc_app_subagent_verbs_text(FALSE);
    g_autofree gchar *md   = lc_app_subagent_verbs_text(TRUE);
    g_auto(GStrv)     help_lines = g_strsplit(help, "\n", -1);
    g_auto(GStrv)     md_lines   = g_strsplit(md, "\n", -1);

    /* Same number of verbs in both, or one of them has drifted again --
     * which is the exact bug this replaced. */
    g_assert_cmpuint(g_strv_length(help_lines), ==,
                     g_strv_length(md_lines));
    g_assert_cmpuint(g_strv_length(help_lines), >, 1);
}

static void
test_subagent_verbs_documented_args(void)
{
    g_autofree gchar *text = lc_app_subagent_verbs_text(FALSE);

    /* Verbs that take arguments must advertise them, or the list tells
     * the user a verb exists without telling them how to call it. */
    g_assert_nonnull(strstr(text, "!subagent status <id>"));
    g_assert_nonnull(strstr(text, "!subagent dispatch <shell command>"));
    g_assert_nonnull(strstr(text,
        "!subagent prompt [--ephemeral] [--model <name>] <text>"));

    /* And a verb that takes none must not invent any. */
    g_assert_nonnull(strstr(text, "!subagent list --"));
}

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
    g_test_add_func("/app/parse-override/anywhere-in-body",
                    test_override_anywhere_in_body);
    g_test_add_func("/app/parse-override/at-end",
                    test_override_at_end);
    g_test_add_func("/app/parse-override/middle-of-body",
                    test_override_middle_of_body);
    g_test_add_func("/app/parse-override/reply-context-integration",
                    test_override_reply_context_integration);
    g_test_add_func("/app/parse-override/reply-context-no-prefix",
                    test_override_reply_context_no_prefix);

    g_test_add_func("/app/skip-mention-prefix/null-body",
                    test_skip_mention_null_body);
    g_test_add_func("/app/skip-mention-prefix/null-user-id",
                    test_skip_mention_null_user_id);
    g_test_add_func("/app/skip-mention-prefix/no-mention",
                    test_skip_mention_no_mention);
    g_test_add_func("/app/skip-mention-prefix/full-user-id",
                    test_skip_mention_full_user_id);
    g_test_add_func("/app/skip-mention-prefix/localpart-only",
                    test_skip_mention_localpart_only);
    g_test_add_func("/app/skip-mention-prefix/with-colon-separator",
                    test_skip_mention_with_colon_separator);
    g_test_add_func("/app/skip-mention-prefix/partial-name-no-boundary",
                    test_skip_mention_partial_name_no_boundary);
    g_test_add_func("/app/skip-mention-prefix/mention-only",
                    test_skip_mention_mention_only);
    g_test_add_func("/app/skip-mention-prefix/mixed-case-at-localpart",
                    test_skip_mention_mixed_case_at_localpart);
    g_test_add_func("/app/skip-mention-prefix/mixed-case-full-user-id",
                    test_skip_mention_mixed_case_full_user_id);
    g_test_add_func("/app/skip-mention-prefix/mixed-case-bare-name",
                    test_skip_mention_mixed_case_bare_name);
    g_test_add_func("/app/skip-mention-prefix/bare-name",
                    test_skip_mention_bare_name);
    g_test_add_func("/app/skip-mention-prefix/bare-name-with-colon",
                    test_skip_mention_bare_name_with_colon);
    g_test_add_func("/app/skip-mention-prefix/bare-name-no-boundary",
                    test_skip_mention_bare_name_no_boundary);
    g_test_add_func("/app/skip-mention-prefix/bare-name-command-integration",
                    test_skip_mention_bare_name_command_integration);
    g_test_add_func("/app/skip-mention-prefix/override-integration",
                    test_skip_mention_override_integration);
    g_test_add_func("/app/skip-mention-prefix/override-localpart-integration",
                    test_skip_mention_override_localpart_integration);

    g_test_add_func("/app/error-to-user-message/null",
                    test_error_msg_null);
    g_test_add_func("/app/error-to-user-message/cancelled",
                    test_error_msg_cancelled);
    g_test_add_func("/app/error-to-user-message/task-ended",
                    test_error_msg_task_ended);
    g_test_add_func("/app/error-to-user-message/context-length",
                    test_error_msg_context_length);
    g_test_add_func("/app/error-to-user-message/generic-ai-error",
                    test_error_msg_generic_ai_error);
    g_test_add_func("/app/error-to-user-message/io-error-not-cancelled",
                    test_error_msg_io_error_not_cancelled);
    g_test_add_func("/app/error-to-user-message/other-domain",
                    test_error_msg_other_domain);
    g_test_add_func("/app/error-to-user-message/percent-in-message",
                    test_error_msg_percent_in_message);
    g_test_add_func("/app/error-to-user-message/empty-message",
                    test_error_msg_empty_message);
    g_test_add_func("/app/error-to-user-message/stderr-is-cut",
                    test_error_msg_stderr_is_cut);

    g_test_add_func("/app/subagent-verbs/help-form",
                    test_subagent_verbs_help_form);
    g_test_add_func("/app/subagent-verbs/markdown-form",
                    test_subagent_verbs_markdown_form);
    g_test_add_func("/app/subagent-verbs/forms-agree",
                    test_subagent_verbs_both_forms_agree);
    g_test_add_func("/app/subagent-verbs/documented-args",
                    test_subagent_verbs_documented_args);


    return g_test_run();
}
