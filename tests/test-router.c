/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-router.c - Unit tests for LcRouter session key resolution
 */

#include "libreclaw.h"

/* ========================================================================= */
/* sender_room mode tests (default)                                          */
/* ========================================================================= */

/**
 * test_router_resolve_with_room:
 *
 * When the inbound message carries a room_id, the resolved key must
 * follow the "channel:room:sender" format.
 */
static void
test_router_resolve_with_room(void)
{
    g_autoptr(LcRouter) router = NULL;
    LcInboundMessage    *msg;
    g_autofree gchar    *key = NULL;

    router = lc_router_new(LC_ROUTING_MODE_SENDER_ROOM);
    g_assert_nonnull(router);

    msg = lc_inbound_message_new(
        "matrix",               /* channel_id  */
        "@alice:example.com",   /* sender_id   */
        "Alice",                /* sender_name */
        "!room:example.com",    /* room_id     */
        NULL,                   /* thread_id   */
        "hello",                /* body        */
        0                       /* timestamp   */
    );
    g_assert_nonnull(msg);

    key = lc_router_resolve_session_key(router, msg);
    g_assert_cmpstr(key, ==, "matrix:!room:example.com:@alice:example.com");

    lc_inbound_message_free(msg);
}

/**
 * test_router_resolve_without_room:
 *
 * When the inbound message has no room_id, the router must substitute
 * "dm" to produce "channel:dm:sender".
 */
static void
test_router_resolve_without_room(void)
{
    g_autoptr(LcRouter) router = NULL;
    LcInboundMessage    *msg;
    g_autofree gchar    *key = NULL;

    router = lc_router_new(LC_ROUTING_MODE_SENDER_ROOM);
    g_assert_nonnull(router);

    msg = lc_inbound_message_new(
        "local",    /* channel_id  */
        "user1",    /* sender_id   */
        NULL,       /* sender_name */
        NULL,       /* room_id     */
        NULL,       /* thread_id   */
        "hi",       /* body        */
        0           /* timestamp   */
    );
    g_assert_nonnull(msg);

    key = lc_router_resolve_session_key(router, msg);
    g_assert_cmpstr(key, ==, "local:dm:user1");

    lc_inbound_message_free(msg);
}

/**
 * test_router_resolve_with_thread:
 *
 * thread_id is used only for Matrix reply anchoring (m.in_reply_to),
 * NOT for session routing.  The session key must be the same with or
 * without a thread_id: "channel:room:sender".
 */
static void
test_router_resolve_with_thread(void)
{
    g_autoptr(LcRouter) router = NULL;
    LcInboundMessage    *msg;
    g_autofree gchar    *key = NULL;

    router = lc_router_new(LC_ROUTING_MODE_SENDER_ROOM);
    g_assert_nonnull(router);

    msg = lc_inbound_message_new(
        "matrix",               /* channel_id  */
        "@bob:example.com",     /* sender_id   */
        "Bob",                  /* sender_name */
        "!room:example.com",    /* room_id     */
        "$thread42",            /* thread_id   */
        "threaded message",     /* body        */
        0                       /* timestamp   */
    );
    g_assert_nonnull(msg);

    key = lc_router_resolve_session_key(router, msg);
    g_assert_cmpstr(key, ==,
                    "matrix:!room:example.com:@bob:example.com");

    lc_inbound_message_free(msg);
}

/* ========================================================================= */
/* room mode tests                                                           */
/* ========================================================================= */

/**
 * test_router_room_mode_with_room:
 *
 * In room mode, the session key must omit the sender so that all
 * users in the same room share one session: "channel:room".
 */
static void
test_router_room_mode_with_room(void)
{
    g_autoptr(LcRouter) router = NULL;
    LcInboundMessage    *msg;
    g_autofree gchar    *key = NULL;

    router = lc_router_new(LC_ROUTING_MODE_ROOM);
    g_assert_nonnull(router);

    msg = lc_inbound_message_new(
        "matrix",               /* channel_id  */
        "@alice:example.com",   /* sender_id   */
        "Alice",                /* sender_name */
        "!room:example.com",    /* room_id     */
        NULL,                   /* thread_id   */
        "hello from alice",     /* body        */
        0                       /* timestamp   */
    );
    g_assert_nonnull(msg);

    key = lc_router_resolve_session_key(router, msg);
    g_assert_cmpstr(key, ==, "matrix:!room:example.com");

    lc_inbound_message_free(msg);
}

/**
 * test_router_room_mode_with_thread:
 *
 * In room mode, thread_id must be ignored for routing.  The key
 * stays "channel:room" regardless of whether a thread_id is set.
 */
static void
test_router_room_mode_with_thread(void)
{
    g_autoptr(LcRouter) router = NULL;
    LcInboundMessage    *msg;
    g_autofree gchar    *key = NULL;

    router = lc_router_new(LC_ROUTING_MODE_ROOM);
    g_assert_nonnull(router);

    msg = lc_inbound_message_new(
        "matrix",               /* channel_id  */
        "@bob:example.com",     /* sender_id   */
        "Bob",                  /* sender_name */
        "!room:example.com",    /* room_id     */
        "$thread99",            /* thread_id   */
        "threaded in room mode",/* body        */
        0                       /* timestamp   */
    );
    g_assert_nonnull(msg);

    key = lc_router_resolve_session_key(router, msg);
    g_assert_cmpstr(key, ==, "matrix:!room:example.com");

    lc_inbound_message_free(msg);
}

/**
 * test_router_room_mode_dm_fallback:
 *
 * In room mode, DMs (no room_id) must still fall back to per-sender
 * routing because DMs are inherently per-user: "channel:dm:sender".
 */
static void
test_router_room_mode_dm_fallback(void)
{
    g_autoptr(LcRouter) router = NULL;
    LcInboundMessage    *msg;
    g_autofree gchar    *key = NULL;

    router = lc_router_new(LC_ROUTING_MODE_ROOM);
    g_assert_nonnull(router);

    msg = lc_inbound_message_new(
        "local",    /* channel_id  */
        "user1",    /* sender_id   */
        NULL,       /* sender_name */
        NULL,       /* room_id     */
        NULL,       /* thread_id   */
        "dm hello", /* body        */
        0           /* timestamp   */
    );
    g_assert_nonnull(msg);

    key = lc_router_resolve_session_key(router, msg);
    g_assert_cmpstr(key, ==, "local:dm:user1");

    lc_inbound_message_free(msg);
}

/* ========================================================================= */
/* edge case tests                                                           */
/* ========================================================================= */

/**
 * test_router_same_key_same_context:
 *
 * Two identical messages must resolve to the same session key.
 */
static void
test_router_same_key_same_context(void)
{
    g_autoptr(LcRouter) router = NULL;
    LcInboundMessage   *msg1;
    LcInboundMessage   *msg2;
    g_autofree gchar   *key1 = NULL;
    g_autofree gchar   *key2 = NULL;

    router = lc_router_new(LC_ROUTING_MODE_SENDER_ROOM);

    msg1 = lc_inbound_message_new("matrix", "@u:s.com", NULL,
                                   "!r:s.com", NULL, "a", 0);
    msg2 = lc_inbound_message_new("matrix", "@u:s.com", NULL,
                                   "!r:s.com", NULL, "b", 0);

    key1 = lc_router_resolve_session_key(router, msg1);
    key2 = lc_router_resolve_session_key(router, msg2);
    g_assert_cmpstr(key1, ==, key2);

    lc_inbound_message_free(msg1);
    lc_inbound_message_free(msg2);
}

/**
 * test_router_different_senders_different_keys:
 *
 * Different senders in the same room must produce different keys
 * in sender_room mode.
 */
static void
test_router_different_senders_different_keys(void)
{
    g_autoptr(LcRouter) router = NULL;
    LcInboundMessage   *msg1;
    LcInboundMessage   *msg2;
    g_autofree gchar   *key1 = NULL;
    g_autofree gchar   *key2 = NULL;

    router = lc_router_new(LC_ROUTING_MODE_SENDER_ROOM);

    msg1 = lc_inbound_message_new("matrix", "@alice:s.com", NULL,
                                   "!r:s.com", NULL, "hi", 0);
    msg2 = lc_inbound_message_new("matrix", "@bob:s.com", NULL,
                                   "!r:s.com", NULL, "hi", 0);

    key1 = lc_router_resolve_session_key(router, msg1);
    key2 = lc_router_resolve_session_key(router, msg2);
    g_assert_cmpstr(key1, !=, key2);

    lc_inbound_message_free(msg1);
    lc_inbound_message_free(msg2);
}

/**
 * test_router_room_mode_same_room_same_key:
 *
 * In room mode, different senders in the same room must get the
 * same session key.
 */
static void
test_router_room_mode_same_room_same_key(void)
{
    g_autoptr(LcRouter) router = NULL;
    LcInboundMessage   *msg1;
    LcInboundMessage   *msg2;
    g_autofree gchar   *key1 = NULL;
    g_autofree gchar   *key2 = NULL;

    router = lc_router_new(LC_ROUTING_MODE_ROOM);

    msg1 = lc_inbound_message_new("matrix", "@alice:s.com", NULL,
                                   "!room:s.com", NULL, "hi", 0);
    msg2 = lc_inbound_message_new("matrix", "@bob:s.com", NULL,
                                   "!room:s.com", NULL, "hi", 0);

    key1 = lc_router_resolve_session_key(router, msg1);
    key2 = lc_router_resolve_session_key(router, msg2);
    g_assert_cmpstr(key1, ==, key2);

    lc_inbound_message_free(msg1);
    lc_inbound_message_free(msg2);
}

/**
 * test_router_special_chars_in_ids:
 *
 * Matrix IDs contain colons. Verify the router produces a key
 * that doesn't break when IDs already contain the separator.
 */
static void
test_router_special_chars_in_ids(void)
{
    g_autoptr(LcRouter) router = NULL;
    LcInboundMessage   *msg;
    g_autofree gchar   *key = NULL;

    router = lc_router_new(LC_ROUTING_MODE_SENDER_ROOM);

    msg = lc_inbound_message_new(
        "matrix",
        "@user:matrix.org",
        NULL,
        "!abc123:matrix.org",
        NULL,
        "hello",
        0);

    key = lc_router_resolve_session_key(router, msg);
    g_assert_nonnull(key);
    g_assert_true(strlen(key) > 0);
    /* Key should contain all components */
    g_assert_nonnull(strstr(key, "matrix"));
    g_assert_nonnull(strstr(key, "@user:matrix.org"));
    g_assert_nonnull(strstr(key, "!abc123:matrix.org"));

    lc_inbound_message_free(msg);
}

/**
 * test_router_empty_room_treated_as_dm:
 *
 * An empty-string room_id should be treated the same as NULL
 * (DM fallback).
 */
static void
test_router_empty_room_treated_as_dm(void)
{
    g_autoptr(LcRouter) router = NULL;
    LcInboundMessage   *msg;
    g_autofree gchar   *key = NULL;

    router = lc_router_new(LC_ROUTING_MODE_SENDER_ROOM);

    msg = lc_inbound_message_new("local", "user1", NULL,
                                  NULL, NULL, "hi", 0);

    key = lc_router_resolve_session_key(router, msg);
    g_assert_cmpstr(key, ==, "local:dm:user1");

    lc_inbound_message_free(msg);
}

/* ========================================================================= */
/* agent mode and session_peer                                               */
/* ========================================================================= */

/**
 * test_router_agent_mode_one_key_for_everything:
 *
 * Agent mode is the escape hatch from partitioned context: every room
 * and every sender on a channel resolves to the same key, DMs included,
 * so the agent is a single conversation.  Three messages that would be
 * three sessions under sender_room must be one.
 */
static void
test_router_agent_mode_one_key_for_everything(void)
{
    g_autoptr(LcRouter) router = NULL;
    LcInboundMessage   *operator_msg;
    LcInboundMessage   *peer_msg;
    LcInboundMessage   *dm_msg;
    g_autofree gchar   *operator_key = NULL;
    g_autofree gchar   *peer_key = NULL;
    g_autofree gchar   *dm_key = NULL;

    router = lc_router_new(LC_ROUTING_MODE_AGENT);

    operator_msg = lc_inbound_message_new(
        "clawtilla", "user", NULL, "dm:chief:user", NULL, "hello", 0);
    peer_msg = lc_inbound_message_new(
        "clawtilla", "oryx", NULL, "dm:chief:oryx", NULL, "report", 0);
    dm_msg = lc_inbound_message_new(
        "clawtilla", "user", NULL, NULL, NULL, "no room at all", 0);

    operator_key = lc_router_resolve_session_key(router, operator_msg);
    peer_key     = lc_router_resolve_session_key(router, peer_msg);
    dm_key       = lc_router_resolve_session_key(router, dm_msg);

    g_assert_cmpstr(operator_key, ==, "clawtilla:agent");
    g_assert_cmpstr(peer_key, ==, operator_key);
    g_assert_cmpstr(dm_key, ==, operator_key);

    lc_inbound_message_free(operator_msg);
    lc_inbound_message_free(peer_msg);
    lc_inbound_message_free(dm_msg);
}

/**
 * test_router_agent_mode_separates_channels:
 *
 * "One session per agent" is really one per channel: two channels on
 * one process stay apart, so a Matrix room cannot land in the
 * clawtilla conversation.
 */
static void
test_router_agent_mode_separates_channels(void)
{
    g_autoptr(LcRouter) router = NULL;
    LcInboundMessage   *a;
    LcInboundMessage   *b;
    g_autofree gchar   *key_a = NULL;
    g_autofree gchar   *key_b = NULL;

    router = lc_router_new(LC_ROUTING_MODE_AGENT);

    a = lc_inbound_message_new("clawtilla", "user", NULL, "dm:chief:user",
                               NULL, "hi", 0);
    b = lc_inbound_message_new("matrix", "@user:example.com", NULL,
                               "!room:example.com", NULL, "hi", 0);

    key_a = lc_router_resolve_session_key(router, a);
    key_b = lc_router_resolve_session_key(router, b);

    g_assert_cmpstr(key_a, !=, key_b);

    lc_inbound_message_free(a);
    lc_inbound_message_free(b);
}

/**
 * test_router_session_peer_substitutes_for_the_sender:
 *
 * A system notice is *from* clawtilla but *about* a conversation.
 * Keyed on its literal sender it allocated a fresh session per room --
 * a context holding nothing but the notice.  With session_peer set,
 * the key must be exactly the one the conversation already has, and
 * the sender field must be untouched: guards and transcripts still see
 * who wrote it.
 */
static void
test_router_session_peer_substitutes_for_the_sender(void)
{
    g_autoptr(LcRouter) router = NULL;
    LcInboundMessage   *conversation;
    LcInboundMessage   *notice;
    g_autofree gchar   *conversation_key = NULL;
    g_autofree gchar   *notice_key = NULL;

    router = lc_router_new(LC_ROUTING_MODE_SENDER_ROOM);

    conversation = lc_inbound_message_new(
        "clawtilla", "user", NULL, "dm:chief:user", NULL, "do the thing", 0);

    notice = lc_inbound_message_new(
        "clawtilla", "clawtilla", NULL, "dm:chief:user", NULL,
        "[clawtilla] Task t1 is finished.", 0);
    lc_inbound_message_set_session_peer(notice, "user");

    conversation_key = lc_router_resolve_session_key(router, conversation);
    notice_key       = lc_router_resolve_session_key(router, notice);

    g_assert_cmpstr(notice_key, ==, conversation_key);
    g_assert_cmpstr(lc_inbound_message_get_sender_id(notice), ==,
                    "clawtilla");

    lc_inbound_message_free(conversation);
    lc_inbound_message_free(notice);
}

/**
 * test_router_session_peer_survives_a_copy:
 *
 * The app filters and copies inbound messages before resolving them
 * (pre_receive hooks rebuild the message), so a session_peer dropped
 * by lc_inbound_message_copy() would pass every direct router test and
 * still fragment in the product.
 */
static void
test_router_session_peer_survives_a_copy(void)
{
    LcInboundMessage *msg;
    LcInboundMessage *copy;

    msg = lc_inbound_message_new(
        "clawtilla", "clawtilla", NULL, "dm:chief:user", NULL, "notice", 0);
    lc_inbound_message_set_session_peer(msg, "user");

    copy = lc_inbound_message_copy(msg);

    g_assert_cmpstr(lc_inbound_message_get_session_peer(copy), ==, "user");

    lc_inbound_message_free(msg);
    lc_inbound_message_free(copy);
}

/**
 * test_router_session_peer_without_room_keys_the_dm:
 *
 * The DM fallback substitutes too: a notice with no room and a
 * session_peer joins that peer's DM session rather than the system's.
 */
static void
test_router_session_peer_without_room_keys_the_dm(void)
{
    g_autoptr(LcRouter) router = NULL;
    LcInboundMessage   *notice;
    g_autofree gchar   *key = NULL;

    router = lc_router_new(LC_ROUTING_MODE_SENDER_ROOM);

    notice = lc_inbound_message_new(
        "clawtilla", "clawtilla", NULL, NULL, NULL, "notice", 0);
    lc_inbound_message_set_session_peer(notice, "user");

    key = lc_router_resolve_session_key(router, notice);
    g_assert_cmpstr(key, ==, "clawtilla:dm:user");

    lc_inbound_message_free(notice);
}

/* ========================================================================= */
/* main                                                                      */
/* ========================================================================= */

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    /* sender_room mode (default) */
    g_test_add_func("/router/resolve-with-room",
                    test_router_resolve_with_room);
    g_test_add_func("/router/resolve-without-room",
                    test_router_resolve_without_room);
    g_test_add_func("/router/resolve-with-thread",
                    test_router_resolve_with_thread);

    /* room mode */
    g_test_add_func("/router/room-mode-with-room",
                    test_router_room_mode_with_room);
    g_test_add_func("/router/room-mode-with-thread",
                    test_router_room_mode_with_thread);
    g_test_add_func("/router/room-mode-dm-fallback",
                    test_router_room_mode_dm_fallback);

    /* edge cases */
    g_test_add_func("/router/same-key-same-context",
                    test_router_same_key_same_context);
    g_test_add_func("/router/different-senders-different-keys",
                    test_router_different_senders_different_keys);
    g_test_add_func("/router/room-mode-same-room-same-key",
                    test_router_room_mode_same_room_same_key);
    g_test_add_func("/router/special-chars-in-ids",
                    test_router_special_chars_in_ids);
    g_test_add_func("/router/empty-room-treated-as-dm",
                    test_router_empty_room_treated_as_dm);

    /* agent mode and session_peer */
    g_test_add_func("/router/agent-mode-one-key-for-everything",
                    test_router_agent_mode_one_key_for_everything);
    g_test_add_func("/router/agent-mode-separates-channels",
                    test_router_agent_mode_separates_channels);
    g_test_add_func("/router/session-peer-substitutes-for-the-sender",
                    test_router_session_peer_substitutes_for_the_sender);
    g_test_add_func("/router/session-peer-survives-a-copy",
                    test_router_session_peer_survives_a_copy);
    g_test_add_func("/router/session-peer-without-room-keys-the-dm",
                    test_router_session_peer_without_room_keys_the_dm);

    return g_test_run();
}
