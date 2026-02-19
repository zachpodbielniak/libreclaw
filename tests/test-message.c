/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-message.c - Unit tests for LcInboundMessage and LcOutboundMessage
 */

#include "libreclaw.h"

/* ========================================================================= */
/* LcInboundMessage tests                                                    */
/* ========================================================================= */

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

    lc_outbound_message_add_mention(msg, "@fai:matrix.mcgoaty.com");
    lc_outbound_message_add_mention(msg, "@zach:matrix.mcgoaty.com");

    mentions = lc_outbound_message_get_mentions(msg);
    g_assert_nonnull(mentions);
    g_assert_cmpuint(mentions->len, ==, 2);
    g_assert_cmpstr(g_ptr_array_index(mentions, 0), ==, "@fai:matrix.mcgoaty.com");
    g_assert_cmpstr(g_ptr_array_index(mentions, 1), ==, "@zach:matrix.mcgoaty.com");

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
/* main                                                                      */
/* ========================================================================= */

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/message/inbound/new", test_inbound_message_new);
    g_test_add_func("/message/inbound/copy", test_inbound_message_copy);
    g_test_add_func("/message/outbound/new", test_outbound_message_new);
    g_test_add_func("/message/outbound/mentions", test_outbound_message_mentions);
    g_test_add_func("/message/outbound/copy", test_outbound_message_copy);

    return g_test_run();
}
