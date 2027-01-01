/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-message.c - Unit tests for LcInboundMessage and LcOutboundMessage
 */

#include "libreclaw.h"
#include "core/lc-message-private.h"

/* ========================================================================= */
/* LcInboundMessage tests                                                    */
/* ========================================================================= */

static void
on_hold_released(gpointer data)
{
    /* On the thread that made the hold, whoever let go of it last. */
    g_assert_true(g_main_context_is_owner(g_main_context_default()));
    (*(guint *)data)++;
}

static gpointer
free_message_on_a_worker(gpointer data)
{
    lc_inbound_message_free(data);
    return NULL;
}

/*
 * A hold ends with the last copy of its message, whatever became of the
 * body on the way, and is heard of on the loop even when that copy was a
 * worker's (VENTURE #1125).
 */
static void
test_inbound_message_hold(void)
{
    guint released = 0;
    LcMessageHold *hold = lc_message_hold_new("m-1", on_hold_released,
                                              &released);
    LcInboundMessage *msg = lc_inbound_message_new("matrix", "@a:x", NULL,
                                                   "!r:x", NULL, "hi", 0);
    LcInboundMessage *copy;
    LcInboundMessage *derived;

    g_assert_true(g_main_context_acquire(NULL));
    g_assert_null(lc_inbound_message_get_hold(msg));
    lc_inbound_message_set_hold(msg, hold);
    lc_message_hold_unref(hold);

    copy = lc_inbound_message_copy(msg);
    derived = lc_inbound_message_with_body(copy, "filtered");
    lc_inbound_message_free(msg);
    lc_inbound_message_free(copy);
    g_assert_cmpstr(lc_message_hold_get_id(
        lc_inbound_message_get_hold(derived)), ==, "m-1");
    g_assert_cmpuint(released, ==, 0);

    g_thread_join(g_thread_new("last-copy", free_message_on_a_worker,
                               derived));
    g_assert_cmpuint(released, ==, 0);
    while (g_main_context_iteration(NULL, FALSE))
        ;
    g_assert_cmpuint(released, ==, 1);

    /* On the loop itself there is nothing to wait for. */
    msg = lc_inbound_message_new("matrix", "@a:x", NULL, "!r:x", NULL, "hi",
                                 0);
    hold = lc_message_hold_new("m-2", on_hold_released, &released);
    lc_inbound_message_set_hold(msg, hold);
    lc_message_hold_unref(hold);
    lc_inbound_message_free(msg);
    g_assert_cmpuint(released, ==, 2);
    g_main_context_release(NULL);
}

/**
 * test_inbound_message_new:
 *
 * Verifies that lc_inbound_message_new() correctly stores every field
 * and that nullable fields (sender_name, room_id, thread_id) can be
 * %NULL. Also checks that passing 0 for timestamp causes the library
 * to fill in a reasonable (non-zero) current-time value.
 */
static void
test_inbound_message_new(void)
{
    LcInboundMessage *msg;
    LcInboundMessage *msg_nulls;

    /* create a message with all fields populated */
    msg = lc_inbound_message_new(
        "matrix",           /* channel_id  */
        "@alice:example.com", /* sender_id   */
        "Alice",            /* sender_name */
        "!room:example.com", /* room_id     */
        "$thread1",         /* thread_id   */
        "hello world",      /* body        */
        1700000000          /* timestamp   */
    );
    g_assert_nonnull(msg);

    g_assert_cmpstr(lc_inbound_message_get_channel_id(msg), ==, "matrix");
    g_assert_cmpstr(lc_inbound_message_get_sender_id(msg), ==, "@alice:example.com");
    g_assert_cmpstr(lc_inbound_message_get_sender_name(msg), ==, "Alice");
    g_assert_cmpstr(lc_inbound_message_get_room_id(msg), ==, "!room:example.com");
    g_assert_cmpstr(lc_inbound_message_get_thread_id(msg), ==, "$thread1");
    g_assert_cmpstr(lc_inbound_message_get_body(msg), ==, "hello world");
    g_assert_cmpint(lc_inbound_message_get_timestamp(msg), ==, 1700000000);

    lc_inbound_message_free(msg);

    /* create a message with NULL optional fields and timestamp = 0 */
    msg_nulls = lc_inbound_message_new(
        "local",            /* channel_id  */
        "user1",            /* sender_id   */
        NULL,               /* sender_name */
        NULL,               /* room_id     */
        NULL,               /* thread_id   */
        "test body",        /* body        */
        0                   /* timestamp   */
    );
    g_assert_nonnull(msg_nulls);

    g_assert_cmpstr(lc_inbound_message_get_channel_id(msg_nulls), ==, "local");
    g_assert_cmpstr(lc_inbound_message_get_sender_id(msg_nulls), ==, "user1");
    g_assert_null(lc_inbound_message_get_sender_name(msg_nulls));
    g_assert_null(lc_inbound_message_get_room_id(msg_nulls));
    g_assert_null(lc_inbound_message_get_thread_id(msg_nulls));
    g_assert_cmpstr(lc_inbound_message_get_body(msg_nulls), ==, "test body");

    /* timestamp should have been set to the current time (non-zero) */
    g_assert_cmpint(lc_inbound_message_get_timestamp(msg_nulls), >, 0);

    lc_inbound_message_free(msg_nulls);
}

/*
 * The per-turn model and the override flag ride every copy: the body
 * rewrite stages derive messages through lc_inbound_message_with_body(),
 * and a field a copy dropped would be a fix that reaches nobody.
 */
static void
test_inbound_model_and_overrides(void)
{
    LcInboundMessage *orig;
    LcInboundMessage *copy;
    LcInboundMessage *derived;

    orig = lc_inbound_message_new("clawtilla", "kudu", NULL, "!r", NULL,
                                  "hi", 0);

    /* defaults: no model, directives honoured, as every channel had */
    g_assert_null(lc_inbound_message_get_model(orig));
    g_assert_true(lc_inbound_message_get_overrides_allowed(orig));

    /* an empty model is no model */
    lc_inbound_message_set_model(orig, "");
    g_assert_null(lc_inbound_message_get_model(orig));

    lc_inbound_message_set_model(orig, "haiku");
    lc_inbound_message_set_overrides_allowed(orig, FALSE);

    copy = lc_inbound_message_copy(orig);
    derived = lc_inbound_message_with_body(orig, "rewritten");
    g_assert_cmpstr(lc_inbound_message_get_model(copy), ==, "haiku");
    g_assert_false(lc_inbound_message_get_overrides_allowed(copy));
    g_assert_cmpstr(lc_inbound_message_get_model(derived), ==, "haiku");
    g_assert_false(lc_inbound_message_get_overrides_allowed(derived));

    lc_inbound_message_free(derived);
    lc_inbound_message_free(copy);
    lc_inbound_message_free(orig);
}

/**
 * test_inbound_message_copy:
 *
 * Creates an inbound message, copies it, and confirms the copy has
 * identical field values but lives at a different memory address.
 */
static void
test_inbound_message_copy(void)
{
    LcInboundMessage *orig;
    LcInboundMessage *copy;

    orig = lc_inbound_message_new(
        "matrix", "@bob:example.com", "Bob",
        "!room:example.com", "$t1", "payload", 1700000000
    );
    g_assert_nonnull(orig);

    copy = lc_inbound_message_copy(orig);
    g_assert_nonnull(copy);

    /* must be a distinct allocation */
    g_assert_true(orig != copy);

    /* all fields must match */
    g_assert_cmpstr(lc_inbound_message_get_channel_id(copy), ==,
                    lc_inbound_message_get_channel_id(orig));
    g_assert_cmpstr(lc_inbound_message_get_sender_id(copy), ==,
                    lc_inbound_message_get_sender_id(orig));
    g_assert_cmpstr(lc_inbound_message_get_sender_name(copy), ==,
                    lc_inbound_message_get_sender_name(orig));
    g_assert_cmpstr(lc_inbound_message_get_room_id(copy), ==,
                    lc_inbound_message_get_room_id(orig));
    g_assert_cmpstr(lc_inbound_message_get_thread_id(copy), ==,
                    lc_inbound_message_get_thread_id(orig));
    g_assert_cmpstr(lc_inbound_message_get_body(copy), ==,
                    lc_inbound_message_get_body(orig));
    g_assert_cmpint(lc_inbound_message_get_timestamp(copy), ==,
                    lc_inbound_message_get_timestamp(orig));

    lc_inbound_message_free(orig);
    lc_inbound_message_free(copy);
}

/* ========================================================================= */
/* LcOutboundMessage tests                                                   */
/* ========================================================================= */

/**
 * test_outbound_message_new:
 *
 * Verifies that lc_outbound_message_new() stores all fields correctly
 * and that nullable fields (html_body, thread_id) can be %NULL.
 */
static void
test_outbound_message_new(void)
{
    LcOutboundMessage *msg;
    LcOutboundMessage *msg_nulls;

    /* all fields populated */
    msg = lc_outbound_message_new(
        "matrix",               /* channel_id  */
        "!room:example.com",    /* target_room */
        "@user:example.com",    /* target_user */
        "plain text",           /* body        */
        "<b>plain text</b>",    /* html_body   */
        "$thread1"              /* thread_id   */
    );
    g_assert_nonnull(msg);

    g_assert_cmpstr(lc_outbound_message_get_channel_id(msg), ==, "matrix");
    g_assert_cmpstr(lc_outbound_message_get_target_room(msg), ==, "!room:example.com");
    g_assert_cmpstr(lc_outbound_message_get_target_user(msg), ==, "@user:example.com");
    g_assert_cmpstr(lc_outbound_message_get_body(msg), ==, "plain text");
    g_assert_cmpstr(lc_outbound_message_get_html_body(msg), ==, "<b>plain text</b>");
    g_assert_cmpstr(lc_outbound_message_get_thread_id(msg), ==, "$thread1");

    lc_outbound_message_free(msg);

    /* NULL optional fields */
    msg_nulls = lc_outbound_message_new(
        "local",    /* channel_id  */
        NULL,       /* target_room */
        NULL,       /* target_user */
        "hi",       /* body        */
        NULL,       /* html_body   */
        NULL        /* thread_id   */
    );
    g_assert_nonnull(msg_nulls);

    g_assert_cmpstr(lc_outbound_message_get_channel_id(msg_nulls), ==, "local");
    g_assert_null(lc_outbound_message_get_target_room(msg_nulls));
    g_assert_null(lc_outbound_message_get_target_user(msg_nulls));
    g_assert_cmpstr(lc_outbound_message_get_body(msg_nulls), ==, "hi");
    g_assert_null(lc_outbound_message_get_html_body(msg_nulls));
    g_assert_null(lc_outbound_message_get_thread_id(msg_nulls));

    lc_outbound_message_free(msg_nulls);
}

/**
 * test_outbound_message_mentions:
 *
 * Creates an outbound message, adds two user mentions, and checks
 * that the mentions array contains exactly the right entries.
 */
static void
test_outbound_message_mentions(void)
{
    LcOutboundMessage *msg;
    GPtrArray         *mentions;

    msg = lc_outbound_message_new(
        "matrix", "!room:example.com", NULL,
        "hey @fai @zach", NULL, NULL
    );
    g_assert_nonnull(msg);

    lc_outbound_message_add_mention(msg, "@fai:matrix.example.com");
    lc_outbound_message_add_mention(msg, "@zach:matrix.example.com");

    mentions = lc_outbound_message_get_mentions(msg);
    g_assert_nonnull(mentions);
    g_assert_cmpuint(mentions->len, ==, 2);
    g_assert_cmpstr(g_ptr_array_index(mentions, 0), ==, "@fai:matrix.example.com");
    g_assert_cmpstr(g_ptr_array_index(mentions, 1), ==, "@zach:matrix.example.com");

    lc_outbound_message_free(msg);
}

/**
 * test_outbound_message_copy:
 *
 * Creates an outbound message with mentions, copies it, and verifies
 * that the copy is independent and that mentions are duplicated.
 */
static void
test_outbound_message_copy(void)
{
    LcOutboundMessage *orig;
    LcOutboundMessage *copy;
    GPtrArray         *orig_mentions;
    GPtrArray         *copy_mentions;

    orig = lc_outbound_message_new(
        "matrix", "!room:example.com", "@user:example.com",
        "body", "<b>body</b>", "$thread1"
    );
    g_assert_nonnull(orig);

    lc_outbound_message_add_mention(orig, "@alice:example.com");
    lc_outbound_message_add_mention(orig, "@bob:example.com");

    copy = lc_outbound_message_copy(orig);
    g_assert_nonnull(copy);
    g_assert_true(orig != copy);

    /* verify field values match */
    g_assert_cmpstr(lc_outbound_message_get_channel_id(copy), ==,
                    lc_outbound_message_get_channel_id(orig));
    g_assert_cmpstr(lc_outbound_message_get_target_room(copy), ==,
                    lc_outbound_message_get_target_room(orig));
    g_assert_cmpstr(lc_outbound_message_get_target_user(copy), ==,
                    lc_outbound_message_get_target_user(orig));
    g_assert_cmpstr(lc_outbound_message_get_body(copy), ==,
                    lc_outbound_message_get_body(orig));
    g_assert_cmpstr(lc_outbound_message_get_html_body(copy), ==,
                    lc_outbound_message_get_html_body(orig));
    g_assert_cmpstr(lc_outbound_message_get_thread_id(copy), ==,
                    lc_outbound_message_get_thread_id(orig));

    /* verify mentions were copied */
    orig_mentions = lc_outbound_message_get_mentions(orig);
    copy_mentions = lc_outbound_message_get_mentions(copy);
    g_assert_cmpuint(copy_mentions->len, ==, orig_mentions->len);
    g_assert_cmpstr(g_ptr_array_index(copy_mentions, 0), ==,
                    g_ptr_array_index(orig_mentions, 0));
    g_assert_cmpstr(g_ptr_array_index(copy_mentions, 1), ==,
                    g_ptr_array_index(orig_mentions, 1));

    /* mentions arrays must be independent pointers */
    g_assert_true(orig_mentions != copy_mentions);

    lc_outbound_message_free(orig);
    lc_outbound_message_free(copy);
}

/* ========================================================================= */
/* edge case tests                                                           */
/* ========================================================================= */

/**
 * test_inbound_message_unicode_body:
 *
 * Messages with multibyte UTF-8 characters must round-trip correctly.
 */
static void
test_inbound_message_unicode_body(void)
{
    LcInboundMessage *msg;
    LcInboundMessage *copy;
    const gchar *body = "\xf0\x9f\xa6\x9e hello w\xc3\xb6rld \xe4\xb8\xad\xe6\x96\x87";

    msg = lc_inbound_message_new("matrix", "@user:s.com", NULL,
                                  NULL, NULL, body, 0);
    g_assert_nonnull(msg);
    g_assert_cmpstr(lc_inbound_message_get_body(msg), ==, body);

    copy = lc_inbound_message_copy(msg);
    g_assert_cmpstr(lc_inbound_message_get_body(copy), ==, body);

    lc_inbound_message_free(msg);
    lc_inbound_message_free(copy);
}

/**
 * test_inbound_message_free_null:
 *
 * lc_inbound_message_free(NULL) must be a no-op.
 */
static void
test_inbound_message_free_null(void)
{
    lc_inbound_message_free(NULL);
}

/**
 * test_outbound_message_free_null:
 *
 * lc_outbound_message_free(NULL) must be a no-op.
 */
static void
test_outbound_message_free_null(void)
{
    lc_outbound_message_free(NULL);
}

/**
 * test_inbound_message_long_body:
 *
 * Very long message bodies must be stored and retrieved correctly
 * without truncation (the message type stores the full body;
 * truncation only happens in the message tracker preview).
 */
static void
test_inbound_message_long_body(void)
{
    LcInboundMessage *msg;
    g_autofree gchar *long_body = NULL;
    gsize len = 10000;
    gsize i;

    long_body = g_malloc(len + 1);
    for (i = 0; i < len; i++)
        long_body[i] = 'x';
    long_body[len] = '\0';

    msg = lc_inbound_message_new("local", "user1", NULL,
                                  NULL, NULL, long_body, 0);
    g_assert_nonnull(msg);
    g_assert_cmpuint(strlen(lc_inbound_message_get_body(msg)), ==, len);

    lc_inbound_message_free(msg);
}

/**
 * test_outbound_message_copy_no_mentions:
 *
 * Copying an outbound message with zero mentions must produce an
 * empty (not NULL) mentions array.
 */
static void
test_outbound_message_copy_no_mentions(void)
{
    LcOutboundMessage *orig;
    LcOutboundMessage *copy;
    GPtrArray *mentions;

    orig = lc_outbound_message_new("local", NULL, NULL,
                                    "body", NULL, NULL);
    g_assert_nonnull(orig);

    copy = lc_outbound_message_copy(orig);
    g_assert_nonnull(copy);

    mentions = lc_outbound_message_get_mentions(copy);
    g_assert_nonnull(mentions);
    g_assert_cmpuint(mentions->len, ==, 0);

    lc_outbound_message_free(orig);
    lc_outbound_message_free(copy);
}

/**
 * test_inbound_message_boxed_type:
 *
 * Verifies that the GType is registered and the type name is correct.
 */
static void
test_inbound_message_boxed_type(void)
{
    GType type;

    type = LC_TYPE_INBOUND_MESSAGE;
    g_assert_true(type != G_TYPE_INVALID);
    g_assert_cmpstr(g_type_name(type), ==, "LcInboundMessage");
}

/**
 * test_outbound_message_boxed_type:
 *
 * Verifies that the GType is registered and the type name is correct.
 */
static void
test_outbound_message_boxed_type(void)
{
    GType type;

    type = LC_TYPE_OUTBOUND_MESSAGE;
    g_assert_true(type != G_TYPE_INVALID);
    g_assert_cmpstr(g_type_name(type), ==, "LcOutboundMessage");
}

/**
 * test_inbound_message_empty_body:
 *
 * An empty string body must be stored as-is (not treated as NULL).
 */
static void
test_inbound_message_empty_body(void)
{
    LcInboundMessage *msg;

    /* Note: the constructor requires body != NULL, but empty is valid */
    msg = lc_inbound_message_new("local", "user1", NULL,
                                  NULL, NULL, "", 0);
    g_assert_nonnull(msg);
    g_assert_cmpstr(lc_inbound_message_get_body(msg), ==, "");
    g_assert_cmpuint(strlen(lc_inbound_message_get_body(msg)), ==, 0);

    lc_inbound_message_free(msg);
}

/* ========================================================================= */
/* main                                                                      */
/* ========================================================================= */

/*
 * A reply is one message unless something says otherwise.
 *
 * NULL rather than an empty array on purpose: every reply ever built
 * takes this path, and a caller that has to know "empty means one" is a
 * caller that will eventually get it wrong.
 */
static void
test_outbound_no_segments_by_default(void)
{
    g_autoptr(LcOutboundMessage) msg = lc_outbound_message_new(
        "matrix", "!room", NULL, "hello", NULL, NULL);

    g_assert_null(lc_outbound_message_get_segments(msg));
    g_assert_null(lc_outbound_message_get_segment_html(msg, 0));
}

/*
 * The parts a reply is made of, in order, with the body left alone.
 *
 * The body staying the whole thing joined is what keeps the API's HTTP
 * reply, the dashboard, the audit log and the byte counts working
 * unchanged -- only a channel, where a reply *is* a message, sends one
 * per part.
 */
static void
test_outbound_segments_round_trip(void)
{
    g_autoptr(LcOutboundMessage) msg = lc_outbound_message_new(
        "matrix", "!room", NULL, "first\nsecond", NULL, NULL);
    GPtrArray *segments;

    lc_outbound_message_add_segment(msg, "first", "<p>first</p>");
    lc_outbound_message_add_segment(msg, "second", "<p>second</p>");

    segments = lc_outbound_message_get_segments(msg);
    g_assert_nonnull(segments);
    g_assert_cmpuint(segments->len, ==, 2);
    g_assert_cmpstr(g_ptr_array_index(segments, 0), ==, "first");
    g_assert_cmpstr(g_ptr_array_index(segments, 1), ==, "second");

    g_assert_cmpstr(lc_outbound_message_get_segment_html(msg, 0), ==,
                    "<p>first</p>");
    g_assert_cmpstr(lc_outbound_message_get_segment_html(msg, 1), ==,
                    "<p>second</p>");

    /* Out of range is nothing, not a crash and not the last one. */
    g_assert_null(lc_outbound_message_get_segment_html(msg, 2));

    /* And the body is untouched. */
    g_assert_cmpstr(lc_outbound_message_get_body(msg), ==, "first\nsecond");
}

/*
 * A copy carries them.
 *
 * The filter chain replaces the message with whatever a plugin returns,
 * and a plugin that copies is the ordinary case -- so a copy that lost
 * the parts would silently turn two messages back into one on any fleet
 * with a filter installed.
 */
static void
test_outbound_segments_survive_a_copy(void)
{
    g_autoptr(LcOutboundMessage) msg = lc_outbound_message_new(
        "matrix", "!room", NULL, "a\nb", NULL, NULL);
    g_autoptr(LcOutboundMessage) copy = NULL;
    GPtrArray *segments;

    lc_outbound_message_add_segment(msg, "a", "<p>a</p>");
    lc_outbound_message_add_segment(msg, "b", NULL);

    copy = lc_outbound_message_copy(msg);

    segments = lc_outbound_message_get_segments(copy);
    g_assert_nonnull(segments);
    g_assert_cmpuint(segments->len, ==, 2);
    g_assert_cmpstr(g_ptr_array_index(segments, 1), ==, "b");
    g_assert_cmpstr(lc_outbound_message_get_segment_html(copy, 0), ==,
                    "<p>a</p>");
    g_assert_null(lc_outbound_message_get_segment_html(copy, 1));
}

/*
 * A part with no rendered form keeps its place.
 *
 * The two arrays are indexed together, so an absent HTML body has to
 * occupy a slot -- storing nothing would slide every later part's
 * markup onto the wrong text, which is the kind of wrong that looks
 * like a rendering bug a long way from here.
 */
static void
test_outbound_segment_html_is_optional(void)
{
    g_autoptr(LcOutboundMessage) msg = lc_outbound_message_new(
        "matrix", "!room", NULL, "a\nb\nc", NULL, NULL);

    lc_outbound_message_add_segment(msg, "a", NULL);
    lc_outbound_message_add_segment(msg, "b", "<p>b</p>");
    lc_outbound_message_add_segment(msg, "c", NULL);

    g_assert_null(lc_outbound_message_get_segment_html(msg, 0));
    g_assert_cmpstr(lc_outbound_message_get_segment_html(msg, 1), ==,
                    "<p>b</p>");
    g_assert_null(lc_outbound_message_get_segment_html(msg, 2));
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/message/inbound/new", test_inbound_message_new);
    g_test_add_func("/message/inbound/copy", test_inbound_message_copy);
    g_test_add_func("/message/inbound/hold", test_inbound_message_hold);
    g_test_add_func("/message/inbound/model-and-overrides",
                    test_inbound_model_and_overrides);
    g_test_add_func("/message/outbound/new", test_outbound_message_new);
    g_test_add_func("/message/outbound/mentions", test_outbound_message_mentions);
    g_test_add_func("/message/outbound/copy", test_outbound_message_copy);

    /* edge cases */
    g_test_add_func("/message/inbound/unicode-body",
                    test_inbound_message_unicode_body);
    g_test_add_func("/message/inbound/free-null",
                    test_inbound_message_free_null);
    g_test_add_func("/message/outbound/free-null",
                    test_outbound_message_free_null);
    g_test_add_func("/message/inbound/long-body",
                    test_inbound_message_long_body);
    g_test_add_func("/message/outbound/copy-no-mentions",
                    test_outbound_message_copy_no_mentions);
    g_test_add_func("/message/inbound/boxed-type",
                    test_inbound_message_boxed_type);
    g_test_add_func("/message/outbound/boxed-type",
                    test_outbound_message_boxed_type);
    g_test_add_func("/message/inbound/empty-body",
                    test_inbound_message_empty_body);
    g_test_add_func("/message/outbound/no-segments-by-default",
                    test_outbound_no_segments_by_default);
    g_test_add_func("/message/outbound/segments-round-trip",
                    test_outbound_segments_round_trip);
    g_test_add_func("/message/outbound/segments-survive-a-copy",
                    test_outbound_segments_survive_a_copy);
    g_test_add_func("/message/outbound/segment-html-is-optional",
                    test_outbound_segment_html_is_optional);

    return g_test_run();
}
