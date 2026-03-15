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

    return g_test_run();
}
