/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-channel-manager.c - Unit tests for LcChannelManager
 *
 * Uses the LcLocalChannel as a concrete LcChannel implementation for
 * exercising the channel manager's register, unregister, lookup, and
 * list functionality.
 */

#include "libreclaw.h"

/**
 * test_channel_manager_register:
 *
 * Registers a local channel and verifies it can be looked up by ID.
 */
static void
test_channel_manager_register(void)
{
    g_autoptr(LcChannelManager) mgr = NULL;
    LcLocalChannel *local;
    LcChannel *found;

    mgr = lc_channel_manager_new();
    g_assert_nonnull(mgr);

    local = lc_local_channel_new();
    g_assert_true(lc_channel_manager_register(mgr, LC_CHANNEL(local)));

    found = lc_channel_manager_get_channel(mgr, "local");
    g_assert_nonnull(found);
    g_assert_true(LC_IS_LOCAL_CHANNEL(found));

    g_object_unref(local);
}

/**
 * test_channel_manager_duplicate:
 *
 * Verifies that registering a channel with the same ID twice is
 * rejected (returns FALSE).
 */
static void
test_channel_manager_duplicate(void)
{
    g_autoptr(LcChannelManager) mgr = NULL;
    LcLocalChannel *local1;
    LcLocalChannel *local2;

    mgr = lc_channel_manager_new();

    local1 = lc_local_channel_new();
    local2 = lc_local_channel_new();

    g_assert_true(lc_channel_manager_register(mgr, LC_CHANNEL(local1)));

    /* duplicate registration emits a warning */
    g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                          "*already registered*");
    g_assert_false(lc_channel_manager_register(mgr, LC_CHANNEL(local2)));
    g_test_assert_expected_messages();

    g_object_unref(local1);
    g_object_unref(local2);
}

/**
 * test_channel_manager_unregister:
 *
 * Registers a channel, then removes it, and verifies the lookup
 * returns NULL afterwards.
 */
static void
test_channel_manager_unregister(void)
{
    g_autoptr(LcChannelManager) mgr = NULL;
    LcLocalChannel *local;

    mgr = lc_channel_manager_new();

    local = lc_local_channel_new();
    g_assert_true(lc_channel_manager_register(mgr, LC_CHANNEL(local)));
    g_assert_nonnull(lc_channel_manager_get_channel(mgr, "local"));

    g_assert_true(lc_channel_manager_unregister(mgr, "local"));
    g_assert_null(lc_channel_manager_get_channel(mgr, "local"));

    /* Second unregister should return FALSE */
    g_assert_false(lc_channel_manager_unregister(mgr, "local"));

    g_object_unref(local);
}

/**
 * test_channel_manager_list:
 *
 * Registers a channel and verifies the list_channels function
 * returns it.
 */
static void
test_channel_manager_list(void)
{
    g_autoptr(LcChannelManager) mgr = NULL;
    LcLocalChannel *local;
    GList *channels;

    mgr = lc_channel_manager_new();

    local = lc_local_channel_new();
    lc_channel_manager_register(mgr, LC_CHANNEL(local));

    channels = lc_channel_manager_list_channels(mgr);
    g_assert_nonnull(channels);
    g_assert_cmpuint(g_list_length(channels), ==, 1);
    g_assert_true(LC_IS_LOCAL_CHANNEL(channels->data));

    g_list_free(channels);
    g_object_unref(local);
}

/**
 * test_channel_manager_lookup_missing:
 *
 * Verifies that looking up a non-existent channel ID returns NULL.
 */
static void
test_channel_manager_lookup_missing(void)
{
    g_autoptr(LcChannelManager) mgr = NULL;

    mgr = lc_channel_manager_new();

    g_assert_null(lc_channel_manager_get_channel(mgr, "nonexistent"));
}

/* ========================================================================= */
/* main                                                                      */
/* ========================================================================= */

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/channel-manager/register",
                    test_channel_manager_register);
    g_test_add_func("/channel-manager/duplicate",
                    test_channel_manager_duplicate);
    g_test_add_func("/channel-manager/unregister",
                    test_channel_manager_unregister);
    g_test_add_func("/channel-manager/list",
                    test_channel_manager_list);
    g_test_add_func("/channel-manager/lookup-missing",
                    test_channel_manager_lookup_missing);

    return g_test_run();
}
