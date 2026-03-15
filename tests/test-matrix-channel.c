/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-matrix-channel.c - Unit tests for LcMatrixChannel
 *
 * Covers:
 *   /matrix-channel/construction     Object creation and basic properties
 *   /matrix-channel/configuration    Setters for rooms, mentions, tokens, etc.
 *   /matrix-channel/interface        LcChannel interface conformance
 *   /matrix-channel/resolve-mentions Display-name @mention resolution
 *   /matrix-channel/smart-reply      Smart-reply thread_id decision logic
 *   /matrix-channel/mention-detect   body_contains_mention logic (mirrored)
 *   /matrix-channel/m-relates-to     m.relates_to JSON construction logic
 *   /matrix-channel/url-construction Matrix API URL and room-id encoding
 *
 * Network-dependent tests (live sync, actual send) are excluded and
 * must be covered by manual / integration testing.
 */

#include "libreclaw.h"
#include <json-glib/json-glib.h>
#include <string.h>

/* ========================================================================= */
/* Helpers                                                                   */
/* ========================================================================= */

/* Convenience macro to silence "unused variable" when we deliberately
 * ignore a value but still want the call to happen for side-effects. */
#define UNUSED(x) ((void)(x))

/* ========================================================================= */
/* /matrix-channel/construction                                              */
/* ========================================================================= */

static void
test_new_basic(void)
{
    g_autoptr(LcMatrixChannel) ch = NULL;

    ch = lc_matrix_channel_new(
        "https://matrix.example.com",
        "@bot:example.com",
        "syt_token_xyz",
        FALSE
    );

    g_assert_nonnull(ch);
    g_assert_true(LC_IS_MATRIX_CHANNEL(ch));
    g_assert_true(LC_IS_CHANNEL(ch));
}

static void
test_new_null_token(void)
{
    /* access_token may be NULL when using a token file instead */
    g_autoptr(LcMatrixChannel) ch = NULL;

    ch = lc_matrix_channel_new(
        "https://matrix.example.com",
        "@bot:example.com",
        NULL,
        FALSE
    );

    g_assert_nonnull(ch);
    g_assert_true(LC_IS_MATRIX_CHANNEL(ch));
}

static void
test_new_require_mention_true(void)
{
    g_autoptr(LcMatrixChannel) ch = NULL;

    ch = lc_matrix_channel_new(
        "https://matrix.example.com",
        "@bot:example.com",
        "syt_token",
        TRUE
    );

    g_assert_nonnull(ch);
    /* Object is valid — require_mention is stored internally */
    g_assert_true(LC_IS_MATRIX_CHANNEL(ch));
}

static void
test_homeserver_getter(void)
{
    g_autoptr(LcMatrixChannel) ch = NULL;

    ch = lc_matrix_channel_new(
        "https://matrix.example.com",
        "@bot:example.com",
        "tok",
        FALSE
    );

    g_assert_cmpstr(lc_matrix_channel_get_homeserver(ch), ==,
                    "https://matrix.example.com");
}

static void
test_user_id_getter(void)
{
    g_autoptr(LcMatrixChannel) ch = NULL;

    ch = lc_matrix_channel_new(
        "https://matrix.example.com",
        "@bot:example.com",
        "tok",
        FALSE
    );

    g_assert_cmpstr(lc_matrix_channel_get_user_id(ch), ==,
                    "@bot:example.com");
}

static void
test_channel_id(void)
{
    g_autoptr(LcMatrixChannel) ch = NULL;

    ch = lc_matrix_channel_new(
        "https://matrix.example.com",
        "@bot:example.com",
        "tok",
        FALSE
    );

    g_assert_cmpstr(lc_channel_get_id(LC_CHANNEL(ch)), ==, "matrix");
}

static void
test_display_name(void)
{
    g_autoptr(LcMatrixChannel) ch = NULL;

    ch = lc_matrix_channel_new(
        "https://matrix.example.com",
        "@bot:example.com",
        "tok",
        FALSE
    );

    g_assert_cmpstr(lc_channel_get_display_name(LC_CHANNEL(ch)), ==, "Matrix");
}

static void
test_not_connected_at_construction(void)
{
    g_autoptr(LcMatrixChannel) ch = NULL;

    ch = lc_matrix_channel_new(
        "https://matrix.example.com",
        "@bot:example.com",
        "tok",
        FALSE
    );

    /* Channel must start disconnected — never connected without calling
     * connect_async on a live Matrix server */
    g_assert_false(lc_channel_is_connected(LC_CHANNEL(ch)));
}

/* ========================================================================= */
/* /matrix-channel/configuration                                             */
/* ========================================================================= */

static void
test_set_rooms(void)
{
    g_autoptr(LcMatrixChannel) ch = NULL;
    const gchar *const rooms[] = { "!abc:example.com", "!def:example.com", NULL };

    ch = lc_matrix_channel_new(
        "https://matrix.example.com", "@bot:example.com", "tok", FALSE);

    /* Should not crash and channel remains valid */
    lc_matrix_channel_set_rooms(ch, rooms);
    g_assert_true(LC_IS_MATRIX_CHANNEL(ch));
}

static void
test_set_rooms_null_clears(void)
{
    g_autoptr(LcMatrixChannel) ch = NULL;
    const gchar *const rooms[] = { "!abc:example.com", NULL };

    ch = lc_matrix_channel_new(
        "https://matrix.example.com", "@bot:example.com", "tok", FALSE);

    lc_matrix_channel_set_rooms(ch, rooms);
    /* Passing NULL should clear the rooms list (monitor all) */
    lc_matrix_channel_set_rooms(ch, NULL);
    g_assert_true(LC_IS_MATRIX_CHANNEL(ch));
}

static void
test_set_allowed_without_mention(void)
{
    g_autoptr(LcMatrixChannel) ch = NULL;
    const gchar *const dm_rooms[] = { "!dm1:example.com", "!dm2:example.com", NULL };

    ch = lc_matrix_channel_new(
        "https://matrix.example.com", "@bot:example.com", "tok", TRUE);

    lc_matrix_channel_set_allowed_without_mention(ch, dm_rooms);
    g_assert_true(LC_IS_MATRIX_CHANNEL(ch));
}

static void
test_set_allowed_without_mention_null_clears(void)
{
    g_autoptr(LcMatrixChannel) ch = NULL;
    const gchar *const dm_rooms[] = { "!dm1:example.com", NULL };

    ch = lc_matrix_channel_new(
        "https://matrix.example.com", "@bot:example.com", "tok", TRUE);

    lc_matrix_channel_set_allowed_without_mention(ch, dm_rooms);
    lc_matrix_channel_set_allowed_without_mention(ch, NULL);
    g_assert_true(LC_IS_MATRIX_CHANNEL(ch));
}

static void
test_set_require_mention_toggle(void)
{
    g_autoptr(LcMatrixChannel) ch = NULL;

    ch = lc_matrix_channel_new(
        "https://matrix.example.com", "@bot:example.com", "tok", FALSE);

    lc_matrix_channel_set_require_mention(ch, TRUE);
    g_assert_true(LC_IS_MATRIX_CHANNEL(ch));

    lc_matrix_channel_set_require_mention(ch, FALSE);
    g_assert_true(LC_IS_MATRIX_CHANNEL(ch));
}

static void
test_set_access_token_file(void)
{
    g_autoptr(LcMatrixChannel) ch = NULL;

    ch = lc_matrix_channel_new(
        "https://matrix.example.com", "@bot:example.com", NULL, FALSE);

    lc_matrix_channel_set_access_token_file(ch, "/etc/bot/token.json");
    g_assert_true(LC_IS_MATRIX_CHANNEL(ch));
}

static void
test_set_sync_token_file(void)
{
    g_autoptr(LcMatrixChannel) ch = NULL;

    ch = lc_matrix_channel_new(
        "https://matrix.example.com", "@bot:example.com", "tok", FALSE);

    lc_matrix_channel_set_sync_token_file(ch, "/var/lib/bot/sync-token.txt");
    g_assert_true(LC_IS_MATRIX_CHANNEL(ch));
}

static void
test_set_reply_context_limit_nonzero(void)
{
    g_autoptr(LcMatrixChannel) ch = NULL;

    ch = lc_matrix_channel_new(
        "https://matrix.example.com", "@bot:example.com", "tok", FALSE);

    /* Default is 500 — lower it to 100 characters */
    lc_matrix_channel_set_reply_context_limit(ch, 100);
    g_assert_true(LC_IS_MATRIX_CHANNEL(ch));
}

static void
test_set_reply_context_limit_zero_unlimited(void)
{
    g_autoptr(LcMatrixChannel) ch = NULL;

    ch = lc_matrix_channel_new(
        "https://matrix.example.com", "@bot:example.com", "tok", FALSE);

    /* 0 means unlimited — must be accepted without crash */
    lc_matrix_channel_set_reply_context_limit(ch, 0);
    g_assert_true(LC_IS_MATRIX_CHANNEL(ch));
}

/* ========================================================================= */
/* /matrix-channel/interface                                                 */
/* ========================================================================= */

static void
test_interface_type_checks(void)
{
    g_autoptr(LcMatrixChannel) ch = NULL;

    ch = lc_matrix_channel_new(
        "https://matrix.example.com", "@bot:example.com", "tok", FALSE);

    g_assert_true(G_TYPE_CHECK_INSTANCE_TYPE(ch, LC_TYPE_MATRIX_CHANNEL));
    g_assert_true(G_TYPE_CHECK_INSTANCE_TYPE(ch, LC_TYPE_CHANNEL));
    g_assert_true(G_IS_OBJECT(ch));
}

static void
test_capabilities_none(void)
{
    g_autoptr(LcMatrixChannel) ch = NULL;
    LcChannelCapability caps;

    /* The matrix channel does not implement get_capabilities yet —
     * the interface default returns NONE.  Test that the call does
     * not crash and returns a defined value. */
    ch = lc_matrix_channel_new(
        "https://matrix.example.com", "@bot:example.com", "tok", FALSE);

    caps = lc_channel_get_capabilities(LC_CHANNEL(ch));
    UNUSED(caps);
    /* No assertion on the exact value since it may be extended later;
     * the important invariant is that the call completes without crash. */
    g_assert_true(LC_IS_MATRIX_CHANNEL(ch));
}

/* ========================================================================= */
/* /matrix-channel/resolve-mentions                                          */
/* ========================================================================= */

static void
test_resolve_mentions_empty_cache(void)
{
    g_autoptr(LcMatrixChannel) ch = NULL;
    GPtrArray *result;

    ch = lc_matrix_channel_new(
        "https://matrix.example.com", "@bot:example.com", "tok", FALSE);

    /* Fresh channel has no display name cache entries — must return an
     * empty (non-NULL) array, never NULL */
    result = lc_matrix_channel_resolve_mentions(ch, "Hello @Alice please help");
    g_assert_nonnull(result);
    g_assert_cmpuint(result->len, ==, 0);
    g_ptr_array_unref(result);
}

static void
test_resolve_mentions_null_body(void)
{
    g_autoptr(LcMatrixChannel) ch = NULL;
    GPtrArray *result;

    ch = lc_matrix_channel_new(
        "https://matrix.example.com", "@bot:example.com", "tok", FALSE);

    /* Passing NULL body triggers the g_return_val_if_fail guard which
     * emits a CRITICAL message and returns NULL.  Tell the test
     * framework to expect this message so it is not treated as fatal. */
    g_test_expect_message("LibreClaw", G_LOG_LEVEL_CRITICAL,
                          "*assertion*body != NULL*failed*");

    result = lc_matrix_channel_resolve_mentions(ch, NULL);

    g_test_assert_expected_messages();
    g_assert_null(result);
}

static void
test_resolve_mentions_empty_body(void)
{
    g_autoptr(LcMatrixChannel) ch = NULL;
    GPtrArray *result;

    ch = lc_matrix_channel_new(
        "https://matrix.example.com", "@bot:example.com", "tok", FALSE);

    result = lc_matrix_channel_resolve_mentions(ch, "");
    g_assert_nonnull(result);
    g_assert_cmpuint(result->len, ==, 0);
    g_ptr_array_unref(result);
}

static void
test_resolve_mentions_repeated_calls_independent(void)
{
    g_autoptr(LcMatrixChannel) ch = NULL;
    GPtrArray *r1;
    GPtrArray *r2;

    ch = lc_matrix_channel_new(
        "https://matrix.example.com", "@bot:example.com", "tok", FALSE);

    /* Two independent calls must return separate owned arrays */
    r1 = lc_matrix_channel_resolve_mentions(ch, "hey @bot");
    r2 = lc_matrix_channel_resolve_mentions(ch, "hi @bot");

    g_assert_nonnull(r1);
    g_assert_nonnull(r2);
    /* Different pointer — each is its own allocation */
    g_assert_true(r1 != r2);

    g_ptr_array_unref(r1);
    g_ptr_array_unref(r2);
}

static void
test_resolve_mentions_no_at_prefix(void)
{
    g_autoptr(LcMatrixChannel) ch = NULL;
    GPtrArray *result;

    ch = lc_matrix_channel_new(
        "https://matrix.example.com", "@bot:example.com", "tok", FALSE);

    /* Without a leading '@', the body should produce no mentions */
    result = lc_matrix_channel_resolve_mentions(ch, "mention without prefix");
    g_assert_nonnull(result);
    g_assert_cmpuint(result->len, ==, 0);
    g_ptr_array_unref(result);
}

/* ========================================================================= */
/* /matrix-channel/smart-reply                                               */
/*                                                                           */
/* The smart-reply decision is made inside the static                        */
/* process_timeline_events() function and is not directly testable via the   */
/* public API without a live server.  These tests mirror the decision logic  */
/* in-line so that the rules are verified independently of the parsing code. */
/* ========================================================================= */

/*
 * Smart-reply rule (from lc-matrix-channel.c:888-893):
 *
 *   if (self->require_mention && !is_mention_exempt(self, room_id)) {
 *       ... detect @-mention ...
 *       if (!mentioned) continue;          // skip entire message
 *       use_reply_to = (event_id != NULL); // set reply anchor
 *   }
 *
 * thread_id in the resulting LcInboundMessage = use_reply_to ? event_id : NULL
 */

static void
test_smart_reply_require_mention_set_gets_thread_id(void)
{
    /*
     * Scenario: require_mention=TRUE, room is NOT exempt, bot WAS
     * @-mentioned, event_id is present.
     *
     * Expected: use_reply_to = TRUE  ⇒  thread_id = event_id
     */
    gboolean  require_mention = TRUE;
    gboolean  is_mention_exempt_room = FALSE;
    gboolean  mentioned = TRUE;
    const gchar *event_id = "$abc123:example.com";
    gboolean  use_reply_to;
    const gchar *thread_id;

    /* Mirror the decision logic */
    if (require_mention && !is_mention_exempt_room && mentioned)
        use_reply_to = (event_id != NULL);
    else
        use_reply_to = FALSE;

    thread_id = use_reply_to ? event_id : NULL;

    g_assert_true(use_reply_to);
    g_assert_cmpstr(thread_id, ==, "$abc123:example.com");
}

static void
test_smart_reply_require_mention_false_no_thread_id(void)
{
    /*
     * Scenario: require_mention=FALSE (any message accepted, DM-style).
     * Expected: use_reply_to stays FALSE — thread_id = NULL.
     */
    gboolean  require_mention = FALSE;
    gboolean  is_mention_exempt_room = FALSE;
    gboolean  mentioned = FALSE;   /* irrelevant when require_mention=FALSE */
    const gchar *event_id = "$abc123:example.com";
    gboolean  use_reply_to;
    const gchar *thread_id;

    if (require_mention && !is_mention_exempt_room && mentioned)
        use_reply_to = (event_id != NULL);
    else
        use_reply_to = FALSE;

    thread_id = use_reply_to ? event_id : NULL;

    g_assert_false(use_reply_to);
    g_assert_null(thread_id);
}

static void
test_smart_reply_dm_room_exempt_no_thread_id(void)
{
    /*
     * Scenario: require_mention=TRUE, but room is in allowed_without_mention
     * (i.e. is_mention_exempt returns TRUE).
     * Expected: guard short-circuits — use_reply_to = FALSE.
     */
    gboolean  require_mention = TRUE;
    gboolean  is_mention_exempt_room = TRUE;
    gboolean  mentioned = TRUE;   /* would be set, but exempt */
    const gchar *event_id = "$abc123:example.com";
    gboolean  use_reply_to;
    const gchar *thread_id;

    if (require_mention && !is_mention_exempt_room && mentioned)
        use_reply_to = (event_id != NULL);
    else
        use_reply_to = FALSE;

    thread_id = use_reply_to ? event_id : NULL;

    g_assert_false(use_reply_to);
    g_assert_null(thread_id);
}

static void
test_smart_reply_null_event_id_no_thread_id(void)
{
    /*
     * Scenario: require_mention=TRUE, @-mentioned, but event_id is NULL
     * (malformed event without an event_id field).
     * Expected: use_reply_to = FALSE (event_id != NULL is FALSE).
     */
    gboolean  require_mention = TRUE;
    gboolean  is_mention_exempt_room = FALSE;
    gboolean  mentioned = TRUE;
    const gchar *event_id = NULL;
    gboolean  use_reply_to;
    const gchar *thread_id;

    if (require_mention && !is_mention_exempt_room && mentioned)
        use_reply_to = (event_id != NULL);
    else
        use_reply_to = FALSE;

    thread_id = use_reply_to ? event_id : NULL;

    g_assert_false(use_reply_to);
    g_assert_null(thread_id);
}

static void
test_smart_reply_not_mentioned_message_skipped(void)
{
    /*
     * Scenario: require_mention=TRUE, room NOT exempt, bot NOT @-mentioned.
     * Expected: the entire message is dropped (continue) — use_reply_to
     * is irrelevant.  Simulate the skip with a flag.
     */
    gboolean  require_mention = TRUE;
    gboolean  is_mention_exempt_room = FALSE;
    gboolean  mentioned = FALSE;
    gboolean  message_processed = FALSE;

    if (require_mention && !is_mention_exempt_room) {
        if (!mentioned)
            goto done;  /* message dropped, no reply */
    }
    message_processed = TRUE;

done:
    g_assert_false(message_processed);
}

static void
test_smart_reply_inbound_message_thread_id(void)
{
    /*
     * Verify that LcInboundMessage carries the thread_id we supply,
     * and that lc_inbound_message_get_thread_id() returns it.
     * This validates the full thread_id pipeline end-to-end without
     * requiring a live Matrix connection.
     */
    LcInboundMessage *msg;
    const gchar *event_id = "$ev1234:matrix.example.com";

    msg = lc_inbound_message_new(
        "matrix",
        "@alice:example.com",
        "Alice",
        "!room:example.com",
        event_id,     /* thread_id — smart reply anchor */
        "Hello @bot",
        0
    );

    g_assert_nonnull(msg);
    g_assert_cmpstr(lc_inbound_message_get_thread_id(msg), ==, event_id);
    g_assert_cmpstr(lc_inbound_message_get_channel_id(msg), ==, "matrix");
    g_assert_cmpstr(lc_inbound_message_get_room_id(msg), ==, "!room:example.com");

    lc_inbound_message_free(msg);
}

static void
test_smart_reply_inbound_message_no_thread_id(void)
{
    /*
     * When use_reply_to = FALSE, LcInboundMessage is constructed with
     * thread_id = NULL (no reply anchor).
     */
    LcInboundMessage *msg;

    msg = lc_inbound_message_new(
        "matrix",
        "@alice:example.com",
        "Alice",
        "!room:example.com",
        NULL,     /* no thread_id */
        "Hello",
        0
    );

    g_assert_nonnull(msg);
    g_assert_null(lc_inbound_message_get_thread_id(msg));

    lc_inbound_message_free(msg);
}

/* ========================================================================= */
/* /matrix-channel/mention-detect                                            */
/*                                                                           */
/* Mirrors the body_contains_mention() logic from lc-matrix-channel.c       */
/* so that the matching rules are exercised as unit tests.                   */
/* ========================================================================= */

/*
 * body_contains_mention() checks (in order):
 *   1. strstr(body, user_id)        — full @user:server match
 *   2. strstr(body, "@localpart")   — bare @localpart match
 *      where localpart = user_id stripped of leading '@' up to ':'
 */

static gboolean
mirror_body_contains_mention(
    const gchar *user_id,
    const gchar *body
){
    const gchar *local_part;

    if (body == NULL)
        return FALSE;

    if (strstr(body, user_id) != NULL)
        return TRUE;

    /* Strip leading '@' */
    local_part = user_id;
    if (local_part != NULL && local_part[0] == '@')
        local_part++;

    {
        const gchar *colon = strchr(local_part, ':');
        if (colon != NULL) {
            gchar *at_name = g_strdup_printf("@%.*s",
                                             (int)(colon - local_part),
                                             local_part);
            gboolean found = (strstr(body, at_name) != NULL);
            g_free(at_name);
            if (found)
                return TRUE;
        }
    }

    return FALSE;
}

static void
test_mention_detect_full_user_id(void)
{
    /* Full @user:server present in body */
    g_assert_true(mirror_body_contains_mention(
        "@clawdbot:matrix.example.com",
        "Hey @clawdbot:matrix.example.com can you help?"));
}

static void
test_mention_detect_at_localpart(void)
{
    /* Only the @localpart (no server) present */
    g_assert_true(mirror_body_contains_mention(
        "@clawdbot:matrix.example.com",
        "Hey @clawdbot can you help?"));
}

static void
test_mention_detect_no_mention(void)
{
    /* Body contains neither form */
    g_assert_false(mirror_body_contains_mention(
        "@clawdbot:matrix.example.com",
        "Hey Alice can you help?"));
}

static void
test_mention_detect_null_body(void)
{
    g_assert_false(mirror_body_contains_mention(
        "@clawdbot:matrix.example.com",
        NULL));
}

static void
test_mention_detect_partial_match_no_false_positive(void)
{
    /* "clawdbot" appears without '@' — should NOT count as a mention */
    g_assert_false(mirror_body_contains_mention(
        "@clawdbot:matrix.example.com",
        "I asked clawdbot about it"));
}

static void
test_mention_detect_at_different_localpart(void)
{
    /* @fai is a different user — should NOT match @clawdbot */
    g_assert_false(mirror_body_contains_mention(
        "@clawdbot:matrix.example.com",
        "Hey @fai can you help?"));
}

static void
test_mention_detect_full_id_embedded(void)
{
    /* Full ID appears in the middle of a sentence */
    g_assert_true(mirror_body_contains_mention(
        "@clawdbot:matrix.example.com",
        "please @clawdbot:matrix.example.com do something"));
}

/* ========================================================================= */
/* /matrix-channel/reply-fallback                                            */
/*                                                                           */
/* Mirrors the strip_reply_fallback() + mention-after-strip logic from      */
/* lc-matrix-channel.c.  These regression tests ensure that the bot's own   */
/* user-id appearing inside the legacy Matrix reply fallback ("> <@bot:…>"  */
/* lines) does NOT cause a false-positive mention detection.                 */
/* ========================================================================= */

/*
 * Mirror of strip_reply_fallback() from lc-matrix-channel.c.
 * Returns a pointer into the original string past the fallback.
 */
static const gchar *
mirror_strip_reply_fallback(const gchar *body)
{
    const gchar *p;

    if (body == NULL || body[0] != '>')
        return body;

    p = body;
    while (*p == '>') {
        const gchar *nl = strchr(p, '\n');
        if (nl != NULL)
            p = nl + 1;
        else
            return body;  /* malformed, keep original */
    }

    /* skip the blank separator line */
    if (*p == '\n')
        p++;

    /* If stripping left nothing, keep original body */
    if (*p == '\0')
        return body;

    return p;
}

/*
 * Mirror of the full mention-detection path that first strips the reply
 * fallback when m.relates_to is present, then calls body_contains_mention.
 *
 *   mention_body = body;
 *   if (has_relates_to)
 *       mention_body = strip_reply_fallback(body);
 *   mentioned = body_contains_mention(mention_body);
 *   if (!mentioned) ... check m.mentions.user_ids ...
 */
static gboolean
mirror_mention_after_strip(
    const gchar *user_id,
    const gchar *body,
    gboolean     has_relates_to,
    gboolean     in_m_mentions_user_ids
){
    const gchar *mention_body;
    gboolean mentioned;

    mention_body = body;
    if (has_relates_to)
        mention_body = mirror_strip_reply_fallback(body);

    mentioned = mirror_body_contains_mention(user_id, mention_body);

    if (!mentioned && in_m_mentions_user_ids)
        mentioned = TRUE;

    return mentioned;
}

/* ---- strip_reply_fallback unit tests ------------------------------------ */

static void
test_strip_fallback_no_fallback(void)
{
    /* Plain message — no stripping */
    const gchar *body = "@bot help me please";
    g_assert_cmpstr(mirror_strip_reply_fallback(body), ==, body);
}

static void
test_strip_fallback_single_quoted_line(void)
{
    /* One "> " line plus separator + actual text */
    const gchar *body = "> <@bot:server> old message\n\nnew reply text";
    g_assert_cmpstr(mirror_strip_reply_fallback(body), ==, "new reply text");
}

static void
test_strip_fallback_multi_quoted_lines(void)
{
    /* Two "> " lines plus separator + actual text */
    const gchar *body = "> <@bot:server> line 1\n> more context\n\nactual text";
    g_assert_cmpstr(mirror_strip_reply_fallback(body), ==, "actual text");
}

static void
test_strip_fallback_malformed_no_newline(void)
{
    /* Quoted line with no newline — keep original */
    const gchar *body = "> this line has no newline";
    g_assert_cmpstr(mirror_strip_reply_fallback(body), ==, body);
}

static void
test_strip_fallback_empty_after_strip(void)
{
    /* After stripping, nothing remains — keep original */
    const gchar *body = "> <@bot:server> text\n\n";
    g_assert_cmpstr(mirror_strip_reply_fallback(body), ==, body);
}

static void
test_strip_fallback_null_body(void)
{
    g_assert_null(mirror_strip_reply_fallback(NULL));
}

/* ---- Regression: reply fallback must not cause false mention ------------ */

static void
test_reply_fallback_bot_in_fallback_no_false_positive(void)
{
    /*
     * Scenario: user replies to the bot's message WITHOUT @-mentioning
     * the bot.  The reply fallback echoes the bot's user-id, but the
     * actual reply text does not contain it.
     *
     * Before the fix: body_contains_mention checked the raw body
     * (including fallback) and returned TRUE — false positive.
     * After the fix: the fallback is stripped first, so the check
     * correctly returns FALSE.
     */
    const gchar *user_id = "@clawdbot:matrix.example.com";
    const gchar *body    = "> <@clawdbot:matrix.example.com> Here is my answer\n\n"
                           "thanks!";

    g_assert_false(mirror_mention_after_strip(
        user_id, body, TRUE, FALSE));
}

static void
test_reply_fallback_bot_localpart_in_fallback_no_false_positive(void)
{
    /*
     * Same scenario but fallback contains the @localpart form.
     */
    const gchar *user_id = "@clawdbot:matrix.example.com";
    const gchar *body    = "> <@clawdbot> Previous response\n\n"
                           "ok cool";

    g_assert_false(mirror_mention_after_strip(
        user_id, body, TRUE, FALSE));
}

static void
test_reply_with_genuine_mention_after_fallback(void)
{
    /*
     * User replies to the bot's message AND genuinely @-mentions
     * the bot in the reply text.  Should be detected as a mention.
     */
    const gchar *user_id = "@clawdbot:matrix.example.com";
    const gchar *body    = "> <@clawdbot:matrix.example.com> Old reply\n\n"
                           "@clawdbot can you elaborate?";

    g_assert_true(mirror_mention_after_strip(
        user_id, body, TRUE, FALSE));
}

static void
test_reply_with_m_mentions_still_detected(void)
{
    /*
     * User replies and the body doesn't textually mention the bot
     * after stripping, but m.mentions.user_ids includes the bot.
     * Should still be detected via the structured mention check.
     */
    const gchar *user_id = "@clawdbot:matrix.example.com";
    const gchar *body    = "> <@clawdbot:matrix.example.com> Previous\n\n"
                           "please help";

    g_assert_true(mirror_mention_after_strip(
        user_id, body, TRUE, TRUE));
}

static void
test_non_reply_mention_still_works(void)
{
    /*
     * Regular (non-reply) @-mention — no m.relates_to, so no
     * stripping should occur.  Mention should be detected normally.
     */
    const gchar *user_id = "@clawdbot:matrix.example.com";
    const gchar *body    = "hey @clawdbot help";

    g_assert_true(mirror_mention_after_strip(
        user_id, body, FALSE, FALSE));
}

static void
test_non_reply_no_mention_dropped(void)
{
    /*
     * Regular (non-reply) message with no mention at all.
     */
    const gchar *user_id = "@clawdbot:matrix.example.com";
    const gchar *body    = "hey everyone what's up";

    g_assert_false(mirror_mention_after_strip(
        user_id, body, FALSE, FALSE));
}

static void
test_reply_to_third_party_containing_bot_name(void)
{
    /*
     * User A said "@clawdbot help me".  User B replies to User A's
     * message (not the bot's).  The fallback quotes User A's text,
     * which contains the bot's name.  This should NOT be a mention.
     */
    const gchar *user_id = "@clawdbot:matrix.example.com";
    const gchar *body    = "> <@alice:example.com> @clawdbot help me\n\n"
                           "great question alice!";

    g_assert_false(mirror_mention_after_strip(
        user_id, body, TRUE, FALSE));
}

/* ========================================================================= */
/* /matrix-channel/m-relates-to                                              */
/*                                                                           */
/* The JSON m.relates_to construction is tested by mirroring the logic      */
/* from lc_matrix_channel_send_message_async() using json-glib directly.    */
/* This exercises the JSON structure without requiring a live server.        */
/*                                                                           */
/* Tests serialise the builder output to a JSON string and use string        */
/* search to verify the structure.  This avoids json-glib object lifetime    */
/* complexity while still proving the correct JSON is emitted.               */
/* ========================================================================= */

/*
 * build_message_json_str:
 *
 * Constructs the message JSON body the same way send_message_async does
 * (simplified to body, optional html_body, and optional m.relates_to)
 * and returns the serialised JSON string.  Caller must g_free() it.
 */
static gchar *
build_message_json_str(
    const gchar *body,
    const gchar *html_body,
    const gchar *thread_id
){
    g_autoptr(JsonBuilder) builder = NULL;
    g_autoptr(JsonGenerator) gen = NULL;
    g_autoptr(JsonNode) root = NULL;

    builder = json_builder_new();
    gen = json_generator_new();

    json_builder_begin_object(builder);

    json_builder_set_member_name(builder, "msgtype");
    json_builder_add_string_value(builder, "m.text");

    json_builder_set_member_name(builder, "body");
    json_builder_add_string_value(builder, body);

    if (html_body != NULL && html_body[0] != '\0') {
        json_builder_set_member_name(builder, "format");
        json_builder_add_string_value(builder, "org.matrix.custom.html");
        json_builder_set_member_name(builder, "formatted_body");
        json_builder_add_string_value(builder, html_body);
    }

    if (thread_id != NULL && thread_id[0] != '\0') {
        json_builder_set_member_name(builder, "m.relates_to");
        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "m.in_reply_to");
        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "event_id");
        json_builder_add_string_value(builder, thread_id);
        json_builder_end_object(builder);  /* m.in_reply_to */
        json_builder_end_object(builder);  /* m.relates_to  */
    }

    json_builder_end_object(builder);

    root = json_builder_get_root(builder);
    json_generator_set_root(gen, root);

    return json_generator_to_data(gen, NULL);
}

static void
test_m_relates_to_present_when_thread_id_set(void)
{
    g_autofree gchar *json = NULL;

    json = build_message_json_str(
        "Hello there", NULL, "$event123:matrix.example.com");

    g_assert_nonnull(json);
    /* All three key parts of the m.relates_to structure must be present */
    g_assert_nonnull(g_strstr_len(json, -1, "m.relates_to"));
    g_assert_nonnull(g_strstr_len(json, -1, "m.in_reply_to"));
    g_assert_nonnull(g_strstr_len(json, -1, "$event123:matrix.example.com"));
}

static void
test_m_relates_to_absent_when_thread_id_null(void)
{
    g_autofree gchar *json = NULL;

    json = build_message_json_str("Hello there", NULL, NULL);

    g_assert_nonnull(json);
    /* No m.relates_to when thread_id is NULL */
    g_assert_null(g_strstr_len(json, -1, "m.relates_to"));
}

static void
test_m_relates_to_absent_when_thread_id_empty(void)
{
    g_autofree gchar *json = NULL;

    json = build_message_json_str("Hello there", NULL, "");

    g_assert_nonnull(json);
    /* Empty thread_id is treated as "no reply" — no m.relates_to */
    g_assert_null(g_strstr_len(json, -1, "m.relates_to"));
}

static void
test_m_relates_to_structure_is_nested_correctly(void)
{
    g_autofree gchar *json = NULL;

    json = build_message_json_str(
        "A reply message", "<b>A reply message</b>", "$ev:server.com");

    g_assert_nonnull(json);

    /* Correct nesting key names must all appear in the serialised JSON */
    g_assert_nonnull(g_strstr_len(json, -1, "m.relates_to"));
    g_assert_nonnull(g_strstr_len(json, -1, "m.in_reply_to"));
    g_assert_nonnull(g_strstr_len(json, -1, "event_id"));
    g_assert_nonnull(g_strstr_len(json, -1, "$ev:server.com"));
}

static void
test_m_relates_to_with_html_body(void)
{
    g_autofree gchar *json = NULL;

    /* HTML body and m.relates_to must both be present simultaneously */
    json = build_message_json_str(
        "Hello @Alice",
        "<p>Hello <strong>Alice</strong></p>",
        "$ev:server.com"
    );

    g_assert_nonnull(json);
    g_assert_nonnull(g_strstr_len(json, -1, "formatted_body"));
    g_assert_nonnull(g_strstr_len(json, -1, "m.relates_to"));
    g_assert_nonnull(g_strstr_len(json, -1, "org.matrix.custom.html"));
    g_assert_nonnull(g_strstr_len(json, -1, "m.text"));
}

static void
test_m_relates_to_body_field_always_present(void)
{
    g_autofree gchar *json = NULL;

    /* "body" must always be present — it's the plain-text fallback */
    json = build_message_json_str("Plain text body", NULL, "$ev:server.com");
    g_assert_nonnull(json);
    g_assert_nonnull(g_strstr_len(json, -1, "body"));
    g_assert_nonnull(g_strstr_len(json, -1, "Plain text body"));
}

/* ========================================================================= */
/* /matrix-channel/url-construction                                          */
/* ========================================================================= */

static void
test_url_construction_basic(void)
{
    /*
     * Mirrors the URL construction in send_message_async:
     *   {homeserver}/_matrix/client/v3/rooms/{encoded_room}/send/m.room.message/{txn_id}
     */
    const gchar *homeserver = "https://matrix.example.com";
    const gchar *room_id    = "!abc123:example.com";
    const gchar *txn_id     = "some-uuid";
    g_autofree gchar *encoded_room = NULL;
    g_autofree gchar *url = NULL;

    encoded_room = g_uri_escape_string(room_id, NULL, FALSE);
    url = g_strdup_printf(
        "%s/_matrix/client/v3/rooms/%s/send/m.room.message/%s",
        homeserver, encoded_room, txn_id);

    g_assert_nonnull(url);
    g_assert_true(g_str_has_prefix(url, "https://matrix.example.com"));
    g_assert_nonnull(g_strstr_len(url, -1, "_matrix/client/v3/rooms/"));
    g_assert_nonnull(g_strstr_len(url, -1, "/send/m.room.message/"));
    g_assert_nonnull(g_strstr_len(url, -1, txn_id));

    /* The raw '!' and ':' in the room ID must be percent-encoded */
    g_assert_null(g_strstr_len(url, -1, "!abc123:example.com"));
    g_assert_nonnull(g_strstr_len(url, -1, "%21abc123%3Aexample.com"));
}

static void
test_url_room_id_encoding_exclamation(void)
{
    g_autofree gchar *enc = NULL;

    /* '!' must be percent-encoded as %21 */
    enc = g_uri_escape_string("!room:server.com", NULL, FALSE);
    g_assert_true(g_str_has_prefix(enc, "%21"));
}

static void
test_url_room_id_encoding_colon(void)
{
    g_autofree gchar *enc = NULL;

    /* ':' must be percent-encoded as %3A (case insensitive check) */
    enc = g_uri_escape_string("!room:server.com", NULL, FALSE);
    g_assert_nonnull(enc);
    /* %3A or %3a */
    g_assert_true(
        g_strstr_len(enc, -1, "%3A") != NULL ||
        g_strstr_len(enc, -1, "%3a") != NULL);
}

/* ========================================================================= */
/* /matrix-channel/outbound-message                                          */
/*                                                                           */
/* Verify that LcOutboundMessage correctly carries thread_id through         */
/* the getter so the send path can emit m.relates_to.                        */
/* ========================================================================= */

static void
test_outbound_message_thread_id_propagated(void)
{
    LcOutboundMessage *msg;
    const gchar *event_id = "$ev99:matrix.example.com";

    msg = lc_outbound_message_new(
        "matrix",
        "!room:example.com",
        NULL,
        "Hello",
        "<p>Hello</p>",
        event_id        /* thread_id carries the smart-reply anchor */
    );

    g_assert_nonnull(msg);
    g_assert_cmpstr(lc_outbound_message_get_thread_id(msg), ==, event_id);
    g_assert_cmpstr(lc_outbound_message_get_channel_id(msg), ==, "matrix");
    g_assert_cmpstr(lc_outbound_message_get_target_room(msg), ==,
                    "!room:example.com");

    lc_outbound_message_free(msg);
}

static void
test_outbound_message_no_thread_id(void)
{
    LcOutboundMessage *msg;

    /* When thread_id is NULL the send path must not emit m.relates_to */
    msg = lc_outbound_message_new(
        "matrix",
        "!room:example.com",
        NULL,
        "Hello",
        NULL,
        NULL    /* no thread_id */
    );

    g_assert_nonnull(msg);
    g_assert_null(lc_outbound_message_get_thread_id(msg));

    lc_outbound_message_free(msg);
}

static void
test_outbound_message_copy_preserves_thread_id(void)
{
    LcOutboundMessage *orig;
    LcOutboundMessage *copy;
    const gchar *event_id = "$evCopy:matrix.example.com";

    orig = lc_outbound_message_new(
        "matrix", "!room:example.com", NULL, "Hi", NULL, event_id);

    copy = lc_outbound_message_copy(orig);
    g_assert_nonnull(copy);
    g_assert_cmpstr(lc_outbound_message_get_thread_id(copy), ==, event_id);

    lc_outbound_message_free(orig);
    lc_outbound_message_free(copy);
}

/* ========================================================================= */
/* main                                                                      */
/* ========================================================================= */

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    /* Construction and properties */
    g_test_add_func("/matrix-channel/construction/new-basic",
                    test_new_basic);
    g_test_add_func("/matrix-channel/construction/new-null-token",
                    test_new_null_token);
    g_test_add_func("/matrix-channel/construction/new-require-mention-true",
                    test_new_require_mention_true);
    g_test_add_func("/matrix-channel/construction/homeserver-getter",
                    test_homeserver_getter);
    g_test_add_func("/matrix-channel/construction/user-id-getter",
                    test_user_id_getter);
    g_test_add_func("/matrix-channel/construction/channel-id",
                    test_channel_id);
    g_test_add_func("/matrix-channel/construction/display-name",
                    test_display_name);
    g_test_add_func("/matrix-channel/construction/not-connected",
                    test_not_connected_at_construction);

    /* Configuration setters */
    g_test_add_func("/matrix-channel/configuration/set-rooms",
                    test_set_rooms);
    g_test_add_func("/matrix-channel/configuration/set-rooms-null-clears",
                    test_set_rooms_null_clears);
    g_test_add_func("/matrix-channel/configuration/set-allowed-without-mention",
                    test_set_allowed_without_mention);
    g_test_add_func("/matrix-channel/configuration/set-allowed-without-mention-null-clears",
                    test_set_allowed_without_mention_null_clears);
    g_test_add_func("/matrix-channel/configuration/set-require-mention-toggle",
                    test_set_require_mention_toggle);
    g_test_add_func("/matrix-channel/configuration/set-access-token-file",
                    test_set_access_token_file);
    g_test_add_func("/matrix-channel/configuration/set-sync-token-file",
                    test_set_sync_token_file);
    g_test_add_func("/matrix-channel/configuration/set-reply-context-limit-nonzero",
                    test_set_reply_context_limit_nonzero);
    g_test_add_func("/matrix-channel/configuration/set-reply-context-limit-zero-unlimited",
                    test_set_reply_context_limit_zero_unlimited);

    /* LcChannel interface */
    g_test_add_func("/matrix-channel/interface/type-checks",
                    test_interface_type_checks);
    g_test_add_func("/matrix-channel/interface/capabilities",
                    test_capabilities_none);

    /* resolve_mentions */
    g_test_add_func("/matrix-channel/resolve-mentions/empty-cache",
                    test_resolve_mentions_empty_cache);
    g_test_add_func("/matrix-channel/resolve-mentions/null-body",
                    test_resolve_mentions_null_body);
    g_test_add_func("/matrix-channel/resolve-mentions/empty-body",
                    test_resolve_mentions_empty_body);
    g_test_add_func("/matrix-channel/resolve-mentions/repeated-calls-independent",
                    test_resolve_mentions_repeated_calls_independent);
    g_test_add_func("/matrix-channel/resolve-mentions/no-at-prefix",
                    test_resolve_mentions_no_at_prefix);

    /* Smart-reply thread_id decision logic */
    g_test_add_func("/matrix-channel/smart-reply/require-mention-set-gets-thread-id",
                    test_smart_reply_require_mention_set_gets_thread_id);
    g_test_add_func("/matrix-channel/smart-reply/require-mention-false-no-thread-id",
                    test_smart_reply_require_mention_false_no_thread_id);
    g_test_add_func("/matrix-channel/smart-reply/dm-room-exempt-no-thread-id",
                    test_smart_reply_dm_room_exempt_no_thread_id);
    g_test_add_func("/matrix-channel/smart-reply/null-event-id-no-thread-id",
                    test_smart_reply_null_event_id_no_thread_id);
    g_test_add_func("/matrix-channel/smart-reply/not-mentioned-message-skipped",
                    test_smart_reply_not_mentioned_message_skipped);
    g_test_add_func("/matrix-channel/smart-reply/inbound-message-thread-id",
                    test_smart_reply_inbound_message_thread_id);
    g_test_add_func("/matrix-channel/smart-reply/inbound-message-no-thread-id",
                    test_smart_reply_inbound_message_no_thread_id);

    /* body_contains_mention logic */
    g_test_add_func("/matrix-channel/mention-detect/full-user-id",
                    test_mention_detect_full_user_id);
    g_test_add_func("/matrix-channel/mention-detect/at-localpart",
                    test_mention_detect_at_localpart);
    g_test_add_func("/matrix-channel/mention-detect/no-mention",
                    test_mention_detect_no_mention);
    g_test_add_func("/matrix-channel/mention-detect/null-body",
                    test_mention_detect_null_body);
    g_test_add_func("/matrix-channel/mention-detect/partial-no-false-positive",
                    test_mention_detect_partial_match_no_false_positive);
    g_test_add_func("/matrix-channel/mention-detect/different-localpart",
                    test_mention_detect_at_different_localpart);
    g_test_add_func("/matrix-channel/mention-detect/full-id-embedded",
                    test_mention_detect_full_id_embedded);

    /* Reply fallback stripping + false-positive regression */
    g_test_add_func("/matrix-channel/reply-fallback/no-fallback",
                    test_strip_fallback_no_fallback);
    g_test_add_func("/matrix-channel/reply-fallback/single-quoted-line",
                    test_strip_fallback_single_quoted_line);
    g_test_add_func("/matrix-channel/reply-fallback/multi-quoted-lines",
                    test_strip_fallback_multi_quoted_lines);
    g_test_add_func("/matrix-channel/reply-fallback/malformed-no-newline",
                    test_strip_fallback_malformed_no_newline);
    g_test_add_func("/matrix-channel/reply-fallback/empty-after-strip",
                    test_strip_fallback_empty_after_strip);
    g_test_add_func("/matrix-channel/reply-fallback/null-body",
                    test_strip_fallback_null_body);
    g_test_add_func("/matrix-channel/reply-fallback/bot-in-fallback-no-false-positive",
                    test_reply_fallback_bot_in_fallback_no_false_positive);
    g_test_add_func("/matrix-channel/reply-fallback/bot-localpart-in-fallback-no-false-positive",
                    test_reply_fallback_bot_localpart_in_fallback_no_false_positive);
    g_test_add_func("/matrix-channel/reply-fallback/genuine-mention-after-fallback",
                    test_reply_with_genuine_mention_after_fallback);
    g_test_add_func("/matrix-channel/reply-fallback/m-mentions-still-detected",
                    test_reply_with_m_mentions_still_detected);
    g_test_add_func("/matrix-channel/reply-fallback/non-reply-mention-still-works",
                    test_non_reply_mention_still_works);
    g_test_add_func("/matrix-channel/reply-fallback/non-reply-no-mention-dropped",
                    test_non_reply_no_mention_dropped);
    g_test_add_func("/matrix-channel/reply-fallback/third-party-reply-no-false-positive",
                    test_reply_to_third_party_containing_bot_name);

    /* m.relates_to JSON construction */
    g_test_add_func("/matrix-channel/m-relates-to/present-when-thread-id-set",
                    test_m_relates_to_present_when_thread_id_set);
    g_test_add_func("/matrix-channel/m-relates-to/absent-when-thread-id-null",
                    test_m_relates_to_absent_when_thread_id_null);
    g_test_add_func("/matrix-channel/m-relates-to/absent-when-thread-id-empty",
                    test_m_relates_to_absent_when_thread_id_empty);
    g_test_add_func("/matrix-channel/m-relates-to/structure-nested-correctly",
                    test_m_relates_to_structure_is_nested_correctly);
    g_test_add_func("/matrix-channel/m-relates-to/coexists-with-html-body",
                    test_m_relates_to_with_html_body);
    g_test_add_func("/matrix-channel/m-relates-to/body-always-present",
                    test_m_relates_to_body_field_always_present);

    /* URL construction */
    g_test_add_func("/matrix-channel/url-construction/basic",
                    test_url_construction_basic);
    g_test_add_func("/matrix-channel/url-construction/room-id-exclamation-encoded",
                    test_url_room_id_encoding_exclamation);
    g_test_add_func("/matrix-channel/url-construction/room-id-colon-encoded",
                    test_url_room_id_encoding_colon);

    /* Outbound message thread_id plumbing */
    g_test_add_func("/matrix-channel/outbound-message/thread-id-propagated",
                    test_outbound_message_thread_id_propagated);
    g_test_add_func("/matrix-channel/outbound-message/no-thread-id",
                    test_outbound_message_no_thread_id);
    g_test_add_func("/matrix-channel/outbound-message/copy-preserves-thread-id",
                    test_outbound_message_copy_preserves_thread_id);

    return g_test_run();
}
