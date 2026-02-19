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
 * When the inbound message carries a thread_id, the resolved key
 * must append the thread as a fourth colon-separated component:
 * "channel:room:sender:thread".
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
                    "matrix:!room:example.com:@bob:example.com:$thread42");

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
 * In room mode with a thread, the key is "channel:room:thread"
 * (sender omitted).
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
    g_assert_cmpstr(key, ==, "matrix:!room:example.com:$thread99");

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

    return g_test_run();
}
